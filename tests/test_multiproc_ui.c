/* test_multiproc_ui: S9.2 UI inside the real hub (issue #37, #51). Real
 * processes (hub + SIMULATED readers) over the S3 transport; the hub runs
 * --ui cli: keys are written to its stdin, its screen arrives as SCREEN lines.
 *
 *   U1  SIM automatic capture from the UI (SYNTHETIC test controller): saved
 *       result, then History shows it with its store seq
 *   U2  SHARK (PROPOSED): automatic capture unavailable (oc_dsess's own
 *       verdict), manual lookup with no meaning shown, saved MANUAL result
 *   U2L the same hub with --input live: [LIVE], no [TEST] controller, no
 *       automatic capture (no hardware is read: no readers are started)
 *   U3  storage failure (real EFBIG): manual result shown [UNSAVED], marked
 *       saved=0, sensing continues
 *   U4  light reader killed: Status shows the failure, a new reader recovers it
 *   U5  key input closed (EOF) during a UI capture: capture cancelled first,
 *       UI_FAIL, the hub keeps sensing
 *   U6  display on its own pipe (the hub's stderr): first stalled full, then
 *       closed during a UI capture. The report channel (stdout) is never
 *       affected: SCREEN lines are dropped and counted, then UI_FAIL
 *       reason=display cancels the capture, and the hub keeps sensing and
 *       exits cleanly with every CRITICAL line delivered
 *
 * Every key is sent only after the screen it is meant for has been shown
 * (the UI discards presses made against a screen it has since replaced).
 * Everything is SIMULATED; the SYNTHETIC [2,3] pattern means nothing; nothing
 * here is hardware or controller evidence. Under Valgrind
 * (OC_TEST_UNDER_VALGRIND) timing-dependent outcomes are not asserted. */

#include "mp_harness.h"

static int g_keys_w = -1;
static int g_display_fd = -1;                     /* U6: the hub's stderr (display) write end */

static void show(const char *tag, const char *line)
{
    if (line[0] != '\0')
        printf("  %s %s\n", tag, line);
}

static bool screen_has(const struct child *h, const char *s)
{
    for (unsigned r = 0; r < 16; r++) {
        const char *bar = strchr(h->scr[r], '|');
        const char *end = bar != nullptr ? strchr(bar + 1, '|') : nullptr;
        if (bar != nullptr && end != nullptr && memmem(bar + 1, (size_t)(end - bar - 1), s, strlen(s)) != nullptr)
            return true;
    }
    return false;
}

static void dump_screen(const struct child *h)
{
    for (unsigned r = 0; r < 10; r++)
        if (h->scr[r][0] != '\0')
            printf("    %s\n", h->scr[r]);
}

/* Writes one key and waits until `expect` is on screen. */
static bool key(struct child *h, char k, const char *expect, int ms)
{
    if (write(g_keys_w, &k, 1) != 1)
        return false;
    bool ok;
    WAIT_UNTIL(ok, screen_has(h, expect), ms);
    if (!ok) {
        CHECK_MSG(false, "after key '%c' expected \"%s\" on screen", k, expect);
        dump_screen(h);
    }
    return ok;
}

static struct child *ui_hub(const char *mode, const char *const *more)
{
    int p[2];
    if (pipe2(p, O_CLOEXEC) != 0)
        return nullptr;
    const char *extra[12] = {"--ui", mode};
    int n = 2;
    for (; more != nullptr && *more != nullptr && n < 11; more++)
        extra[n++] = *more;
    extra[n] = nullptr;
    g_child_stdin = p[0];
    g_child_stderr_merge = g_display_fd < 0;      /* SCREEN (stderr) into the captured output */
    g_child_stderr = g_display_fd;
    struct child *h = spawn_hub(extra);
    g_child_stdin = -1;
    g_child_stderr_merge = false;
    g_child_stderr = -1;
    close(p[0]);
    if (h == nullptr) {
        close(p[1]);
        return nullptr;
    }
    g_keys_w = p[1];
    bool ok;
    if (g_display_fd >= 0)
        WAIT_UNTIL(ok, h->ui_start[0] != '\0' && h->ui_bind_n >= 1, 10000);   /* screen not visible */
    else
        WAIT_UNTIL(ok, h->ui_start[0] != '\0' && screen_has(h, "> Diagnose") && h->ui_bind_n >= 1, 10000);
    CHECK(ok);
    show("UI", h->ui_start);
    return h;
}

static void close_keys(void)
{
    if (g_keys_w >= 0)
        close(g_keys_w);
    g_keys_w = -1;
}

static struct child *light_flash(void)
{
    const char *extra[] = {"--sim-flash-pattern", nullptr};
    return spawn_reader("light", "light", LIGHT_INST, "20", extra);
}

static struct child *dist(void)
{
    return spawn_reader("distance", "distance", DIST_INST, "50", nullptr);
}

static void stop_all(struct child *h, struct child *l, struct child *d)
{
    if (l && child_alive(l)) CHECK(terminate(l, 5000) && exited_ok(l));
    if (d && child_alive(d)) CHECK(terminate(d, 5000) && exited_ok(d));
    if (h && child_alive(h)) CHECK(terminate(h, 5000) && exited_ok(h));
    close_keys();
}

/* MAIN -> Controller -> the SYNTHETIC test entry -> MAIN, bound. */
static bool select_synthetic(struct child *h)
{
    if (!key(h, 'u', "> Controller", 5000) || !key(h, 'e', "[TEST]", 5000))
        return false;
    if (!screen_has(h, "> [TEST]") && !key(h, 'd', "> [TEST]", 5000))
        return false;
    const unsigned b0 = h->ui_bind_n;
    if (!key(h, 'e', "> Diagnose", 5000))
        return false;
    bool ok;
    WAIT_UNTIL(ok, h->ui_bind_n > b0 && kv_eq(h->ui_bind, "rc", "0") && kv_eq(h->ui_bind, "bound", "1"), 5000);
    CHECK(ok);
    show("U", h->ui_bind);
    return ok;
}

static void u1_auto_capture_saved_history(void)
{
    t_begin("U1 SIM capture from the UI: saved result, then History");
    capdir_make();
    const char *more[] = {"--store-dir", g_capdir, nullptr};
    struct child *h = ui_hub("cli", more);
    if (h == nullptr)
        return;
    struct child *l = light_flash();
    struct child *d = dist();
    CHECK(l != nullptr && d != nullptr);
    if (select_synthetic(h) && key(h, 'e', "Start", 5000) && key(h, 'e', "Capture", 5000)) {
        bool ok;
        WAIT_UNTIL(ok, h->diag_n >= 1, 60000);
        CHECK(ok);
        show("U1", h->diag_last);
        const char *R = h->diag_last;
        CHECK(h->ui_begin_n == 1);
        CHECK(kv_eq(R, "method", "AUTO") && kv_eq(R, "origin", "SIMULATED") && kv_eq(R, "diagnosis", "NO"));
        CHECK(kv_eq(R, "label", "SYNTHETIC-TEST") && U(R, "saved") == 1);
        if (!g_valgrind)
            CHECK(kv_eq(R, "outcome", "TEST_MATCH") && kv_eq(R, "pattern", "2,3"));
        char want[32];
        snprintf(want, sizeof want, "[SAVED #%llu]", (unsigned long long)U(R, "store_seq"));
        WAIT_UNTIL(ok, screen_has(h, want) && screen_has(h, "Result"), 5000);
        CHECK(ok);
        if (!g_valgrind)
            CHECK(screen_has(h, "[TEST] Pattern"));
        dump_screen(h);
        char hist[32];
        snprintf(hist, sizeof hist, "#%llu SIM", (unsigned long long)U(R, "store_seq"));
        if (key(h, 'e', "> Diagnose", 5000) && key(h, 'd', "> Manual", 5000) && key(h, 'd', "> History", 5000))
            CHECK(key(h, 'e', hist, 5000));
        CHECK(h->diag_n == 1);                     /* persisted and listed once */
    }
    stop_all(h, l, d);
    show("U1", h->ui_stat);
    show("U1", h->ui_input);
    CHECK(U(h->store_close, "diag_saved") == 1);
    t_end();
}

static void u2_shark_manual(void)
{
    t_begin("U2 SHARK: automatic capture unavailable, manual lookup without meaning, saved");
    capdir_make();
    const char *more[] = {"--store-dir", g_capdir, nullptr};
    struct child *h = ui_hub("cli3", more);          /* three buttons */
    if (h == nullptr)
        return;
    show("U2", h->ui_bind);
    CHECK(U(h->ui_bind, "ctrl") == 0 || kv_eq(h->ui_bind, "doc", "PROPOSED"));
    CHECK(kv_eq(h->ui_bind, "bound", "0") && !kv_eq(h->ui_bind, "rc", "0"));
    if (key(h, 'e', "unavailable", 5000)) {
        CHECK(screen_has(h, "PROPOSED"));
        if (key(h, 'e', "Code 1", 5000) && key(h, 'd', "> Code 2", 5000) && key(h, 'd', "> Code 3", 5000) &&
            key(h, 'e', "MANUAL ENTRY", 5000)) {
            dump_screen(h);
            CHECK(screen_has(h, "not approved") && !screen_has(h, "Motor"));
            bool ok;
            WAIT_UNTIL(ok, h->diag_n >= 1, 5000);
            CHECK(ok);
            const char *R = h->diag_last;
            show("U2", R);
            CHECK(kv_eq(R, "method", "MANUAL") && kv_eq(R, "outcome", "MANUAL_UNVERIFIED"));
            CHECK(kv_eq(R, "doc", "PROPOSED") && kv_eq(R, "code", "-") && U(R, "saved") == 1);
            CHECK(screen_has(h, "[SAVED #"));
        }
    }
    CHECK(h->ui_begin_n == 0);                     /* nothing was ever captured */
    stop_all(h, nullptr, nullptr);
    t_end();
}

static void u2l_live_hub(void)
{
    t_begin("U2L --input live hub: [LIVE], no [TEST] controller, automatic capture unavailable");
    const char *a = g_input_a, *b = g_input_b;
    g_input_a = "--input";
    g_input_b = "live";
    struct child *h = ui_hub("cli", nullptr);
    g_input_a = a;
    g_input_b = b;
    if (h == nullptr)
        return;
    CHECK(screen_has(h, "[LIVE]"));
    if (key(h, 'u', "> Controller", 5000) && key(h, 'e', "> PROPOSED", 5000)) {
        dump_screen(h);
        CHECK(!screen_has(h, "[TEST]"));
        CHECK(key(h, 'b', "> Diagnose", 5000));
        CHECK(key(h, 'e', "unavailable", 5000));
    }
    CHECK(h->ui_begin_n == 0 && kv_eq(h->ui_bind, "bound", "0"));
    stop_all(h, nullptr, nullptr);
    t_end();
}

static void u3_storage_failure(void)
{
    t_begin("U3 storage failure (real EFBIG): manual result shown UNSAVED, sensing continues");
    capdir_make();
    const char *more[] = {"--store-dir", g_capdir, "--test-fsize-limit", "1", nullptr};
    struct child *h = ui_hub("cli", more);
    if (h == nullptr)
        return;
    struct child *l = light_flash();
    struct child *d = dist();
    bool ok;
    WAIT_UNTIL(ok, kv_eq(h->src[SRC_LIGHT], "state", "ACTIVE") && kv_eq(h->src[SRC_DIST], "state", "ACTIVE"),
               10000);
    CHECK(ok);
    if (key(h, 'd', "> Manual", 5000) && key(h, 'e', "Code 1", 5000) && key(h, 'e', "[UNSAVED]", 5000)) {
        dump_screen(h);
        WAIT_UNTIL(ok, h->diag_n >= 1 && h->store_fail[0] != '\0', 5000);
        CHECK(ok);
        show("U3", h->diag_last);
        show("U3", h->store_fail);
        CHECK(U(h->diag_last, "saved") == 0 && kv_eq(h->diag_last, "store_seq", "-"));
        if (key(h, 'e', "> Diagnose", 5000) && key(h, 'u', "> Controller", 5000) &&
            key(h, 'u', "> Status", 5000))
            CHECK(key(h, 'e', "Store: [FAIL]", 5000));
        const unsigned s0 = h->src_n[SRC_LIGHT];
        const uint64_t n0 = U(h->src[SRC_LIGHT], "accepted");
        WAIT_UNTIL(ok, h->src_n[SRC_LIGHT] > s0 + 2 && U(h->src[SRC_LIGHT], "accepted") > n0, 5000);
        CHECK(ok && child_alive(h));               /* sensing continues */
    }
    stop_all(h, l, d);
    CHECK(U(h->store_close, "diag_unsaved") == 1 && U(h->store_close, "diag_saved") == 0);
    t_end();
}

static void u4_reader_failure_status(void)
{
    t_begin("U4 light reader killed: Status shows the failure, a new reader recovers it");
    struct child *h = ui_hub("cli", nullptr);
    if (h == nullptr)
        return;
    struct child *l = light_flash();
    struct child *d = dist();
    if (key(h, 'u', "> Controller", 5000) && key(h, 'u', "> Status", 5000) && key(h, 'e', "Distance", 5000)) {
        bool ok;
        WAIT_UNTIL(ok, screen_has(h, "Light: [OK]") && screen_has(h, "Distance: [OK]"), 10000);
        CHECK(ok);
        dump_screen(h);
        CHECK(l != nullptr && kill(l->pid, SIGKILL) == 0);
        WAIT_UNTIL(ok, screen_has(h, "Light: [FAIL]"), 10000);
        CHECK(ok);
        dump_screen(h);
        CHECK(reap_within(l, 5000) && killed_by(l, SIGKILL));
        struct child *l2 = light_flash();
        WAIT_UNTIL(ok, screen_has(h, "Light: [OK]"), 15000);
        CHECK(ok);
        dump_screen(h);
        stop_all(h, l2, d);
    } else {
        stop_all(h, l, d);
    }
    t_end();
}

static void u5_input_eof_during_capture(void)
{
    t_begin("U5 key input closed during a UI capture: cancelled first, UI_FAIL, sensing continues");
    struct child *h = ui_hub("cli", nullptr);
    if (h == nullptr)
        return;
    struct child *l = light_flash();
    struct child *d = dist();
    if (select_synthetic(h) && key(h, 'e', "Start", 5000) && key(h, 'e', "Capture", 5000)) {
        close_keys();                              /* the interaction path is gone */
        bool ok;
        WAIT_UNTIL(ok, h->ui_fail[0] != '\0' && h->ui_cancel_n >= 1 && h->diag_n >= 1, 10000);
        CHECK(ok);
        show("U5", h->ui_fail);
        show("U5", h->diag_last);
        CHECK(kv_eq(h->ui_fail, "reason", "input") && U(h->ui_fail, "in_eof") == 1);
        CHECK(kv_eq(h->diag_last, "method", "AUTO"));
        if (!g_valgrind)
            CHECK(kv_eq(h->diag_last, "outcome", "CANCELLED"));
        CHECK(screen_has(h, "Buttons failed"));
        const unsigned s0 = h->src_n[SRC_LIGHT];
        WAIT_UNTIL(ok, h->src_n[SRC_LIGHT] > s0 + 2, 5000);
        CHECK(ok && child_alive(h));
    }
    stop_all(h, l, d);
    show("U5", h->ui_input);
    t_end();
}

/* Blind key for U6 (the screen goes to a pipe nobody reads): send, then give
 * the hub several passes before the next key. */
static void blind_key(char k)
{
    CHECK(write(g_keys_w, &k, 1) == 1);
    const uint64_t until = mono_ns() + 400ull * 1000000ull;   /* pump() returns on any output */
    while (mono_ns() < until && !g_abort)
        pump(50);
}

static void u6_display_stalled_then_gone(void)
{
    t_begin("U6 display pipe stalled, then closed during a UI capture: report channel unaffected");
    int dp[2];
    CHECK(pipe2(dp, O_CLOEXEC) == 0);
    CHECK(fcntl(dp[1], F_SETPIPE_SZ, 4096) >= 0);
    static char junk[512];
    memset(junk, 'x', sizeof junk);
    CHECK(fcntl(dp[1], F_SETFL, O_NONBLOCK) == 0);
    while (write(dp[1], junk, sizeof junk) > 0) {      /* full before the hub writes anything */
    }
    CHECK(fcntl(dp[1], F_SETFL, 0) == 0);              /* the hub must make it nonblocking itself */
    g_display_fd = dp[1];
    struct child *h = ui_hub("cli", nullptr);
    g_display_fd = -1;
    close(dp[1]);
    if (h == nullptr) {
        close(dp[0]);
        return;
    }
    struct child *l = light_flash();
    struct child *d = dist();
    blind_key('u');                                    /* Controller */
    blind_key('e');                                    /* list, cursor on SHARK */
    blind_key('d');                                    /* [TEST] */
    const unsigned b0 = h->ui_bind_n;
    blind_key('e');
    bool ok;
    WAIT_UNTIL(ok, h->ui_bind_n > b0 && kv_eq(h->ui_bind, "bound", "1"), 5000);
    CHECK(ok);
    blind_key('e');                                    /* Diagnose */
    blind_key('e');                                    /* Start */
    WAIT_UNTIL(ok, h->ui_begin_n == 1, 5000);
    CHECK(ok);
    WAIT_UNTIL(ok, U(h->ui_stat, "screen_dropped") > 0, 5000);
    CHECK(ok);
    show("U6", h->ui_stat);
    const unsigned s0 = h->src_n[SRC_LIGHT];
    WAIT_UNTIL(ok, h->src_n[SRC_LIGHT] > s0 + 3, 5000);   /* stdout reports keep flowing */
    CHECK(ok && h->ui_fail[0] == '\0');
    close(dp[0]);                                      /* the display consumer goes away */
    WAIT_UNTIL(ok, h->ui_fail[0] != '\0' && h->ui_cancel_n >= 1 && h->diag_n >= 1, 10000);
    CHECK(ok);
    show("U6", h->ui_fail);
    show("U6", h->diag_last);
    CHECK(kv_eq(h->ui_fail, "reason", "display"));
    CHECK(kv_eq(h->diag_last, "method", "AUTO"));
    if (!g_valgrind)
        CHECK(kv_eq(h->diag_last, "outcome", "CANCELLED"));
    const unsigned s1 = h->src_n[SRC_LIGHT];
    WAIT_UNTIL(ok, h->src_n[SRC_LIGHT] > s1 + 3, 5000);
    CHECK(ok && child_alive(h));
    stop_all(h, l, d);
    CHECK(h->summary[0] != '\0' && kv_eq(h->summary, "exit", "0"));   /* CRITICAL lines delivered */
    show("U6", h->ui_input);
    t_end();
}

int main(void)
{
    signal(SIGPIPE, SIG_IGN);                      /* a closed key pipe must not kill the harness */
    harness_init(300);
    u1_auto_capture_saved_history();
    u2_shark_manual();
    u2l_live_hub();
    u3_storage_failure();
    u4_reader_failure_status();
    u5_input_eof_during_capture();
    u6_display_stalled_then_gone();
    harness_teardown();
    return harness_finish("test_multiproc_ui");
}
