/* Tests for oc_hub_ui (S9.2, include/oc_hub_ui.h): the CLI front end and the
 * command executor, with REAL pipes for keys and SCREEN output and a REAL
 * oc_dsess (SYNTHETIC test profile, SIMULATED) behind fake hub callbacks.
 * Covers key mapping, output backpressure and resync, a disconnected
 * consumer, input EOF during a capture, cancellation identity, failed starts
 * and exactly-once result delivery. Host-only; no hardware. */

#define _GNU_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "oc_dsess.h"
#include "oc_hub_ui.h"

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

#define RUN(test)                          \
    do {                                   \
        fprintf(stderr, "== %s\n", #test); \
        test();                            \
    } while (0)

#define MS 1000000ull
#define SESSION 0x99u

/* ---------- fake hub over a real oc_dsess ---------- */

struct fake {
    struct oc_dsess ds;
    bool ds_on;
    int begin_rc;              /* forced BEGIN failure, 0 = real */
    uint32_t attempt_shift;    /* reported attempt = real + shift (a "newer" attempt) */
    unsigned binds, begins, cancels, reports;
    uint64_t seq;
};

static int f_bind(void *ctx, const struct oc_ctrl_def *def)
{
    struct fake *f = ctx;
    f->binds++;
    struct oc_dsess_cfg dc;
    memset(&dc, 0, sizeof dc);
    dc.def = def;
    oc_fusion_cfg_default(&dc.fusion);
    oc_diag_cfg_default(&dc.diag);
    dc.input_origin = OC_ORIGIN_SIMULATED;
    dc.session_id = SESSION;
    dc.hub_instance = 1;
    const int rc = oc_dsess_init(&f->ds, &dc);
    f->ds_on = rc == 0;
    return rc;
}

static int f_begin(void *ctx, uint64_t now, uint32_t *att)
{
    struct fake *f = ctx;
    f->begins++;
    if (f->begin_rc != 0)
        return f->begin_rc;
    const int rc = oc_dsess_begin(&f->ds, now);
    *att = oc_fusion_result(oc_dsess_fusion(&f->ds))->attempt;
    return rc;
}

static int f_cancel(void *ctx, uint64_t now)
{
    struct fake *f = ctx;
    f->cancels++;
    return oc_dsess_cancel(&f->ds, now);
}

static uint32_t f_attempt(void *ctx)
{
    struct fake *f = ctx;
    return f->ds_on ? oc_fusion_result(oc_dsess_fusion(&f->ds))->attempt + f->attempt_shift : 0;
}

static bool f_report(void *ctx, const struct oc_diag_result *r, uint64_t *seq)
{
    (void)r;
    struct fake *f = ctx;
    f->reports++;
    *seq = ++f->seq;
    return true;
}

/* ---------- rig ---------- */

struct rig {
    struct fake f;
    struct oc_hub_ui u;
    int in_r, in_w, out_r, out_w;
    uint64_t t;
    char rows[OC_DISP_MAX_ROWS][OC_DISP_MAX_COLS + 1];
    unsigned ends;
};

static struct rig R;
static bool g_hold_out;
static char acc[1 << 16];
static size_t len;

/* S10.1: `pre` (may be NULL) is written to the key pipe BEFORE init: input
 * that was pending when the UI started (e.g. typed while the previous hub
 * was down). */
static void rig_open_pre(uint8_t mode, const char *pre, size_t pre_n);

static void rig_open(uint8_t mode)
{
    rig_open_pre(mode, nullptr, 0);
}

static void rig_open_pre(uint8_t mode, const char *pre, size_t pre_n)
{
    memset(&R, 0, sizeof R);
    g_hold_out = false;
    len = 0;
    int pi[2], po[2];
    CHECK(pipe2(pi, O_CLOEXEC) == 0 && pipe2(po, O_CLOEXEC) == 0);
    R.in_r = pi[0];
    R.in_w = pi[1];
    R.out_r = po[0];
    R.out_w = po[1];
    CHECK(fcntl(R.out_r, F_SETFL, O_NONBLOCK) == 0);
    if (pre != nullptr) {
        CHECK(fcntl(R.in_r, F_SETPIPE_SZ, 1 << 16) >= 0);
        CHECK(write(R.in_w, pre, pre_n) == (ssize_t)pre_n);
    }
    R.t = 1000 * MS;
    size_t n;
    const struct oc_ctrl_def *reg = oc_ctrl_registry(&n);
    const struct oc_hub_ui_cfg c = {
        .mode = mode, .origin = OC_ORIGIN_SIMULATED, .session_id = SESSION, .in_fd = R.in_r, .screen_fd = R.out_w,
        .defs = reg, .n_defs = n,
        .ops = {.ctx = &R.f, .bind = f_bind, .begin = f_begin, .cancel = f_cancel, .attempt = f_attempt,
                .report = f_report}};
    CHECK(oc_hub_ui_init(&R.u, &c) == 0);
}

static void rig_close(void)
{
    oc_hub_ui_close(&R.u);
    int fds[] = {R.in_r, R.in_w, R.out_r, R.out_w};
    for (unsigned i = 0; i < 4; i++)
        if (fds[i] >= 0)
            close(fds[i]);
}

/* Parses SCREEN lines from the output pipe into R.rows (unless held, to
 * keep the pipe full). */
static void drain_out(void)
{
    if (g_hold_out || R.out_r < 0)
        return;
    for (;;) {
        ssize_t n = read(R.out_r, acc + len, sizeof acc - 1 - len);
        if (n <= 0)
            break;
        len += (size_t)n;
    }
    acc[len] = '\0';
    char *p = acc, *nl;
    while ((nl = strchr(p, '\n')) != nullptr) {
        *nl = '\0';
        unsigned r;
        char *bar;
        if (sscanf(p, "SCREEN f=%*u r=%u", &r) == 1 && r < OC_DISP_MAX_ROWS && (bar = strchr(p, '|')) != nullptr) {
            char *end = strchr(bar + 1, '|');
            if (end != nullptr) {
                size_t k = (size_t)(end - bar - 1);
                if (k > OC_DISP_MAX_COLS)
                    k = OC_DISP_MAX_COLS;
                memcpy(R.rows[r], bar + 1, k);
                R.rows[r][k] = '\0';
            }
        } else if (strncmp(p, "SCREEN_END ", 11) == 0) {
            R.ends++;
        }
        p = nl + 1;
    }
    len = strlen(p);
    memmove(acc, p, len);
}

static bool shown(const char *s)
{
    for (unsigned i = 0; i < OC_DISP_MAX_ROWS; i++)
        if (strstr(R.rows[i], s) != nullptr)
            return true;
    return false;
}

static void view(struct oc_app_view *v)
{
    memset(v, 0, sizeof *v);
    v->light_up = v->light_valid = v->distance_up = v->distance_valid = true;
    v->store = OC_APP_STORE_OK;
    v->have_fusion = R.f.ds_on;
    if (R.f.ds_on) {
        (void)oc_fusion_status(oc_dsess_fusion(&R.f.ds), R.t, &v->fs);
        v->fus_attempt = oc_fusion_result(oc_dsess_fusion(&R.f.ds))->attempt;
    }
}

/* One hub pass: poll the session for a result (as the hub does), then the UI. */
static int pass(bool in_ready)
{
    R.t += 10 * MS;
    if (R.f.ds_on) {
        struct oc_diag_result r;
        if (oc_dsess_poll(&R.f.ds, &r) == 1) {
            uint64_t seq = 0;
            const bool saved = f_report(&R.f, &r, &seq);
            oc_hub_ui_result(&R.u, &r, saved, seq);
        }
    }
    struct oc_app_view v;
    view(&v);
    const int rc = oc_hub_ui_service(&R.u, R.t, &v, in_ready);
    drain_out();
    return rc;
}

static void keys(const char *s)
{
    CHECK(write(R.in_w, s, strlen(s)) == (ssize_t)strlen(s));
    CHECK(pass(true) == 0);
    CHECK(pass(false) == 0);
}

/* Main menu: Diagnose, Manual lookup, History, Status, Controller. Select the
 * SYNTHETIC test controller and open Diagnose. */
static void to_synthetic_ready(void)
{
    CHECK(pass(false) == 0);                       /* SELECT(SHARK) executed, first paint */
    CHECK(pass(false) == 0);
    keys("u");                                     /* Controller (wraps) */
    keys("e");
    for (unsigned g = 0; g < 8 && !shown("> [TEST]"); g++)
        keys("d");
    keys("e");                                     /* SELECT(SYNTHETIC) */
    CHECK(R.f.ds_on);
    keys("e");                                     /* cursor is on Diagnose */
    CHECK(R.u.app.screen == OC_SCR_DIAG_READY);
}

/* ---------- tests ---------- */

static void test_init_checks(void)
{
    struct oc_hub_ui u;
    int p[2];
    CHECK(pipe(p) == 0);
    size_t n;
    const struct oc_ctrl_def *reg = oc_ctrl_registry(&n);
    struct fake f = {0};
    struct oc_hub_ui_cfg c = {
        .mode = OC_HUB_UI_CLI, .origin = OC_ORIGIN_SIMULATED, .in_fd = p[0], .screen_fd = p[0], .defs = reg,
        .n_defs = n,
        .ops = {.ctx = &f, .bind = f_bind, .begin = f_begin, .cancel = f_cancel, .attempt = f_attempt,
                .report = f_report}};
    CHECK(oc_hub_ui_init(&u, &c) == -EINVAL);          /* keys and screen on one descriptor */
    c.screen_fd = p[1];
    c.mode = OC_HUB_UI_OFF;
    CHECK(oc_hub_ui_init(&u, &c) == -EINVAL);
    c.mode = OC_HUB_UI_CLI;
    c.ops.report = nullptr;
    CHECK(oc_hub_ui_init(&u, &c) == -EINVAL);
    c.ops.report = f_report;
    const int before = fcntl(p[0], F_GETFL), sbefore = fcntl(p[1], F_GETFL);
    CHECK((before & O_NONBLOCK) == 0 && (sbefore & O_NONBLOCK) == 0);
    CHECK(oc_hub_ui_init(&u, &c) == 0);
    CHECK((fcntl(p[0], F_GETFL) & O_NONBLOCK) != 0);   /* input made nonblocking */
    CHECK((fcntl(p[1], F_GETFL) & O_NONBLOCK) != 0);   /* screen output made (and verified) nonblocking */
    oc_hub_ui_close(&u);
    CHECK(fcntl(p[0], F_GETFL) == before && fcntl(p[1], F_GETFL) == sbefore);   /* both restored */
    oc_hub_ui_close(&u);                               /* idempotent */
    close(p[0]);
    close(p[1]);
}

static void test_keys_and_three_button(void)
{
    rig_open(OC_HUB_UI_CLI3);
    CHECK(pass(false) == 0);
    CHECK(pass(false) == 0);
    CHECK(shown("> Diagnose") && R.ends >= 1);
    keys("dj \n");
    CHECK(R.u.app.list.cursor == 2 && shown("> History"));
    keys("bx");                                    /* no BACK in three-button mode; x unknown */
    CHECK(R.u.st.keys_ignored == 2 && R.u.app.screen == OC_SCR_MAIN);
    keys("e");
    CHECK(R.u.app.screen == OC_SCR_HISTORY && shown("< Back"));
    keys("e");                                     /* the "< Back" item */
    CHECK(R.u.app.screen == OC_SCR_MAIN);
    rig_close();
}

static void test_output_backpressure(void)
{
    rig_open(OC_HUB_UI_CLI);
    CHECK(pass(false) == 0);
    CHECK(pass(false) == 0);
    /* fill the output pipe completely */
    CHECK(fcntl(R.out_w, F_SETPIPE_SZ, 4096) >= 0);
    static char junk[512];
    memset(junk, 'x', sizeof junk);
    junk[sizeof junk - 1] = '\n';
    g_hold_out = true;
    while (write(R.out_w, junk, sizeof junk) > 0) {
    }
    const uint64_t dropped0 = R.u.st.screen_dropped;
    CHECK(write(R.in_w, "d", 1) == 1);
    CHECK(pass(true) == 0);                        /* must not block */
    CHECK(R.u.st.screen_dropped > dropped0 && R.u.st.svc_ns_max < 50 * MS);
    CHECK(R.u.app.list.cursor == 1);               /* the UI state still advanced */
    CHECK(pass(false) == 0);                       /* still full: dropped again, no stall */
    /* consumer catches up: the whole screen is resent */
    char sink[8192];
    while (read(R.out_r, sink, sizeof sink) > 0) {
    }
    g_hold_out = false;
    len = 0;
    memset(R.rows, 0, sizeof R.rows);
    const uint64_t resyncs = R.u.st.resyncs;
    R.t += OC_HUB_UI_REFRESH_NS;                   /* resends are rate-limited to the refresh cadence */
    CHECK(pass(false) == 0);                       /* marks the screen for resend */
    CHECK(pass(false) == 0);                       /* resends it */
    CHECK(R.u.st.resyncs >= resyncs);
    for (unsigned r = 0; r < OC_DISP_DEFAULT_ROWS; r++)
        CHECK(R.rows[r][0] != '\0');               /* every row arrived again */
    CHECK(shown("> Manual lookup"));
    rig_close();
}

static void test_consumer_gone_during_capture(void)
{
    rig_open(OC_HUB_UI_CLI);
    to_synthetic_ready();
    keys("e");                                     /* Start */
    CHECK(R.u.app.attempt_active && R.f.begins == 1);
    close(R.out_r);
    R.out_r = -1;
    R.u.d.dirty = 1;                               /* force a write */
    int rc = pass(false);
    CHECK(rc == -EPIPE && oc_app_headless(&R.u.app));
    CHECK(R.f.cancels == 1);                       /* cancelled in the same pass */
    CHECK(pass(false) == 0);                       /* reported once */
    CHECK(R.u.app.ring_n == 1 && R.u.app.ring[0].r.outcome == OC_DIAG_CANCELLED);
    rig_close();
}

static void test_input_eof_during_capture(void)
{
    rig_open(OC_HUB_UI_CLI);
    to_synthetic_ready();
    keys("e");
    CHECK(R.u.app.attempt_active);
    close(R.in_w);
    R.in_w = -1;
    CHECK(pass(true) == -ENODATA);
    CHECK(R.u.st.in_eof && oc_hub_ui_in_fd(&R.u) == -1);
    CHECK(R.f.cancels == 1);
    CHECK(shown("Buttons failed"));
    CHECK(pass(false) == 0 && R.u.app.ring_n == 1);
    rig_close();
}

static void test_cancel_identity(void)
{
    rig_open(OC_HUB_UI_CLI);
    to_synthetic_ready();
    keys("e");
    CHECK(R.u.app.att_attempt == 1);
    R.f.attempt_shift = 1;                         /* the executor's current attempt is now "2" */
    keys("b");
    CHECK(R.f.cancels == 0);                       /* a CANCEL for attempt 1 never touches 2 */
    CHECK(R.u.app.screen == OC_SCR_DIAG_CANCELLING && !shown("failed"));
    R.f.attempt_shift = 0;
    rig_close();
}

static void test_begin_failure(void)
{
    rig_open(OC_HUB_UI_CLI);
    to_synthetic_ready();
    R.f.begin_rc = -EBUSY;
    keys("e");
    CHECK(R.f.begins == 1 && !R.u.app.attempt_active);
    CHECK(R.u.app.screen == OC_SCR_MESSAGE && shown("not started"));
    rig_close();
}

static void test_results_exactly_once(void)
{
    rig_open(OC_HUB_UI_CLI);
    to_synthetic_ready();
    keys("e");                                     /* Start */
    keys("b");                                     /* Cancel -> CANCELLED (AUTO, via the hub path) */
    CHECK(R.u.app.screen == OC_SCR_RESULT && R.f.reports == 1);
    keys("e");                                     /* Done */
    keys("de");                                    /* Manual lookup */
    keys("e");                                     /* first code: MANUAL via ops.report */
    CHECK(R.f.reports == 2 && R.u.app.screen == OC_SCR_RESULT);
    CHECK(R.u.app.ring_n == 2 && R.u.app.ring[0].store_seq == 2 && R.u.app.ring[1].store_seq == 1);
    for (unsigned i = 0; i < 5; i++)
        CHECK(pass(false) == 0);
    CHECK(R.f.reports == 2 && R.u.app.ring_n == 2);   /* nothing reported or listed twice */
    rig_close();
}

/* S10.1: input pending when the UI starts is discarded before navigation is
 * enabled; it never becomes a key, a command or a capture. */
static void test_stale_input_discarded(void)
{
    rig_open_pre(OC_HUB_UI_CLI, "ueeee\nde", 8);
    CHECK(R.u.st.stale_discarded == 8 && !R.u.st.discard_capped && !R.u.discarding);
    CHECK(pass(false) == 0);
    CHECK(pass(true) == 0);                        /* nothing left to read */
    CHECK(R.u.st.keys == 0 && R.u.st.keys_ignored == 0);
    CHECK(R.u.app.screen == OC_SCR_MAIN && R.u.app.list.cursor == 0 && shown("> Diagnose"));
    CHECK(R.f.begins == 0 && R.f.reports == 0 && !R.u.app.attempt_active);
    keys("d");                                     /* navigation works afterwards */
    CHECK(R.u.st.keys == 1 && R.u.app.list.cursor == 1);
    rig_close();
}

/* Bounded: more pending input than OC_HUB_UI_DISCARD_MAX does not delay init;
 * the rest is discarded in later passes (nonblocking, bounded per pass) until
 * the input reads empty, and only then are keys accepted. */
static void test_stale_input_bounded(void)
{
    static char big[3 * OC_HUB_UI_DISCARD_MAX];
    memset(big, 'e', sizeof big);
    rig_open_pre(OC_HUB_UI_CLI, big, sizeof big);
    CHECK(R.u.st.stale_discarded == OC_HUB_UI_DISCARD_MAX && R.u.st.discard_capped && R.u.discarding);
    unsigned passes = 0;
    while (R.u.discarding && passes < 64) {
        CHECK(pass(passes % 2 == 0) == 0);         /* also without a readiness hint */
        passes++;
    }
    CHECK(!R.u.discarding && passes > 1);          /* more than one pass: bounded per pass */
    CHECK(R.u.st.stale_discarded == sizeof big);
    CHECK(R.u.st.keys == 0 && R.f.begins == 0 && R.f.reports == 0 && R.u.app.screen == OC_SCR_MAIN);
    keys("d");
    CHECK(R.u.st.keys == 1 && R.u.app.list.cursor == 1);
    rig_close();
}

/* EOF while discarding is not swallowed: the normal path reports it. */
static void test_stale_input_then_eof(void)
{
    rig_open_pre(OC_HUB_UI_CLI, "eee", 3);
    CHECK(R.u.st.stale_discarded == 3);
    close(R.in_w);
    R.in_w = -1;
    CHECK(pass(true) == -ENODATA && R.u.st.in_eof && R.u.st.keys == 0);
    rig_close();
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);                      /* EPIPE as an error, as in the hub */
    RUN(test_init_checks);
    RUN(test_keys_and_three_button);
    RUN(test_output_backpressure);
    RUN(test_consumer_gone_during_capture);
    RUN(test_input_eof_during_capture);
    RUN(test_cancel_identity);
    RUN(test_begin_failure);
    RUN(test_results_exactly_once);
    RUN(test_stale_input_discarded);
    RUN(test_stale_input_bounded);
    RUN(test_stale_input_then_eof);
    if (failures != 0) {
        fprintf(stderr, "test_hub_ui: %d failure(s) [SIMULATED, host-only]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_hub_ui: all passed [SIMULATED, host-only]\n");
    return 0;
}
