/* Tests for oc_app (S9.1, include/oc_app.h): the diagnostic UI state machine.
 *
 * A small fake hub executes the app's commands against the REAL oc_dsess
 * (SYNTHETIC test profile, SIMULATED input; SHARK is refused by oc_dsess
 * itself) and the REAL oc_diag_manual; "saving" is a flag, no store. AUTO
 * results that need a decoded pattern are derived from a real oc_dsess result
 * template. Buttons go through a real oc_input with scripted levels. The
 * DOCUMENTED definition below is a TEST FIXTURE, not a controller.
 * Host-only; nothing here is hardware or controller evidence. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_app.h"
#include "oc_dsess.h"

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
#define DB OC_INPUT_DEBOUNCE_DEFAULT_NS
#define SESSION 0x55u

/* ---------- fixtures ---------- */

static const struct oc_ctrl_code DOC_CODES[] = {
    {{.n_groups = 1, .groups = {2}}, OC_CTRL_CODE_CATEGORY, "2", "Fixture category two", nullptr, "fixture p.2"},
    {{.n_groups = 1, .groups = {4}}, OC_CTRL_CODE_CATEGORY, "4", "Fixture category four", nullptr, "fixture p.4"},
    {{.n_groups = 1, .groups = {5}}, OC_CTRL_CODE_SPECIFIC, "5", "Fixture fault five", nullptr, "fixture p.5"},
};

static const struct oc_ctrl_def DOC_DEFS[] = {{
    .id = 0x7101, .table_rev = 3, .name = "DOCFIX", .doc_status = OC_CTRL_DOC_DOCUMENTED,
    .timing_status = OC_CTRL_TIMING_NONE,
    .src = {"TEST FIXTURE", "none", "none", "none", "tests/test_app.c", "none"},
    .codes = DOC_CODES, .n_codes = 3}};

/* ---------- display backend ---------- */

struct mem_be {
    unsigned calls;
    bool fail;
};

static int mem_flush(void *ctx, const struct oc_disp *d, uint32_t rows)
{
    (void)d;
    (void)rows;
    struct mem_be *m = ctx;
    m->calls++;
    return m->fail ? -EIO : 0;
}

/* ---------- fake hub ---------- */

struct hub {
    struct oc_dsess ds;
    bool ds_ok;
    bool store_ok;            /* results saved? */
    uint64_t seq;             /* store seq counter */
    bool hold_acks;           /* take commands but never ack */
    int begin_rc;             /* forced BEGIN failure, 0 = real */
    unsigned n_cmd[5];
    struct oc_app_cmd last;
};

struct rig {
    struct oc_disp d;
    struct mem_be be;
    struct oc_input in;
    struct oc_app a;
    struct hub h;
    uint64_t t;
    uint8_t origin;
};

static struct rig R;

static void view_of(struct rig *r, struct oc_app_view *v)
{
    memset(v, 0, sizeof *v);
    v->light_up = v->light_valid = v->distance_up = v->distance_valid = true;
    v->store = r->h.store_ok ? OC_APP_STORE_OK : OC_APP_STORE_FAILED;
    v->have_fusion = r->h.ds_ok;
    if (r->h.ds_ok) {
        CHECK(oc_fusion_status(oc_dsess_fusion(&r->h.ds), r->t, &v->fs) == 0);
        v->fus_attempt = oc_fusion_result(oc_dsess_fusion(&r->h.ds))->attempt;
    }
}

static void deliver(struct rig *r, const struct oc_diag_result *dr, uint32_t cmd_seq)
{
    struct oc_app_result_in in = {.r = *dr, .cmd_seq = cmd_seq, .saved = r->h.store_ok};
    if (r->h.store_ok)
        in.store_seq = ++r->h.seq;
    else
        in.store_seq = 0xDEADu;   /* meaningless when unsaved: must never be shown or kept */
    CHECK(oc_app_result(&r->a, &in) == 0);
}

/* Executes at most one command, then polls the session (as S9.2's hub will). */
static void hub_service(struct rig *r)
{
    struct oc_app_cmd c;
    if (oc_app_take_cmd(&r->a, r->t, &c)) {
        r->h.last = c;
        r->h.n_cmd[c.kind]++;
        if (!r->h.hold_acks) {
            int rc = 0;
            switch (c.kind) {
            case OC_APP_CMD_SELECT_CTRL: {
                struct oc_dsess_cfg dc;
                memset(&dc, 0, sizeof dc);
                dc.def = c.def;
                oc_fusion_cfg_default(&dc.fusion);
                oc_diag_cfg_default(&dc.diag);
                dc.input_origin = r->origin;
                dc.session_id = SESSION;
                dc.hub_instance = 1;
                rc = oc_dsess_init(&r->h.ds, &dc);
                r->h.ds_ok = rc == 0;
                CHECK(oc_app_ack(&r->a, c.seq, rc, 0, 0) == 0);
                break;
            }
            case OC_APP_CMD_BEGIN:
                rc = r->h.begin_rc != 0 ? r->h.begin_rc : oc_dsess_begin(&r->h.ds, r->t);
                CHECK(oc_app_ack(&r->a, c.seq, rc, SESSION,
                                 rc == 0 ? oc_fusion_result(oc_dsess_fusion(&r->h.ds))->attempt : 0) == 0);
                break;
            case OC_APP_CMD_CANCEL:
                if (c.attempt != 0 && c.attempt != oc_fusion_result(oc_dsess_fusion(&r->h.ds))->attempt)
                    rc = -ESTALE;
                else
                    rc = oc_dsess_cancel(&r->h.ds, r->t);
                CHECK(oc_app_ack(&r->a, c.seq, rc, 0, 0) == 0);
                break;
            case OC_APP_CMD_MANUAL: {
                struct oc_diag_result dr;
                rc = oc_diag_manual(c.def, c.def->codes[c.code_index].code_id, r->t, &dr);
                if (rc == 0)
                    deliver(r, &dr, c.seq);
                else
                    CHECK(oc_app_ack(&r->a, c.seq, rc, 0, 0) == 0);
                break;
            }
            default:
                CHECK(false);
            }
        }
    }
    if (r->h.ds_ok) {
        struct oc_diag_result dr;
        if (oc_dsess_poll(&r->h.ds, &dr) == 1)
            deliver(r, &dr, 0);
    }
}

static int step(struct rig *r)
{
    hub_service(r);
    struct oc_app_view v;
    view_of(r, &v);
    return oc_app_step(&r->a, r->t, &v);
}

static void advance(struct rig *r, uint64_t dt)
{
    r->t += dt;
    if (r->h.ds_ok)
        CHECK(oc_fusion_tick(oc_dsess_fusion(&r->h.ds), r->t) == 0);
}

static void setup_defs(const struct oc_ctrl_def *defs, size_t n, uint8_t origin, uint8_t mask,
                       uint8_t cols, uint8_t rows)
{
    memset(&R, 0, sizeof R);
    R.origin = origin;
    R.h.store_ok = true;
    R.t = 1000 * MS;
    struct oc_disp_backend be = {.ctx = &R.be, .flush = mem_flush};
    CHECK(oc_disp_init(&R.d, cols, rows, &be) == 0);
    struct oc_input_cfg ic;
    oc_input_cfg_default(&ic, mask);
    CHECK(oc_input_init(&R.in, &ic) == 0);
    for (uint8_t b = 0; b < OC_BTN_COUNT; b++)
        if (mask & OC_BTN_BIT(b))
            CHECK(oc_input_level(&R.in, b, false, R.t) == 0);
    const struct oc_app_cfg ac = {.defs = defs, .n_defs = n, .input_origin = origin,
                                  .disp = &R.d, .in = &R.in};
    CHECK(oc_app_init(&R.a, &ac) == 0);
    for (int i = 0; i < 3; i++) {      /* settle the arming release, SELECT ack, first paint */
        advance(&R, DB);
        CHECK(step(&R) == 0);
    }
}

static void setup(uint8_t origin, uint8_t mask)
{
    size_t n;
    const struct oc_ctrl_def *reg = oc_ctrl_registry(&n);
    setup_defs(reg, n, origin, mask, OC_DISP_DEFAULT_COLS, OC_DISP_DEFAULT_ROWS);
}

/* Queue one debounced press of b without stepping the app. */
static void press_only(struct rig *r, uint8_t b)
{
    CHECK(oc_input_level(&r->in, b, true, r->t) == 0);
    r->t += DB;
    CHECK(oc_input_level(&r->in, b, false, r->t) == 0);   /* settles the press */
    r->t += DB;
    CHECK(oc_input_tick(&r->in, r->t) == 0);              /* settles the release */
}

/* Press, then step twice (the press, then the hub's command). */
static void key(struct rig *r, uint8_t b)
{
    press_only(r, b);
    CHECK(step(r) == 0);
    advance(r, MS);
    CHECK(step(r) == 0);
}

static bool on_screen(const struct rig *r, const char *s)
{
    char row[OC_DISP_MAX_COLS + 1];
    for (uint8_t i = 0; i < r->d.rows; i++)
        if (oc_disp_row_text(&r->d, i, row, sizeof row) == 0 && strstr(row, s) != nullptr)
            return true;
    return false;
}

static void dump(const struct rig *r)
{
    char row[OC_DISP_MAX_COLS + 1];
    for (uint8_t i = 0; i < r->d.rows; i++)
        if (oc_disp_row_text(&r->d, i, row, sizeof row) == 0)
            fprintf(stderr, "  |%s|\n", row);
}

#define SEE(s)                                                                   \
    do {                                                                         \
        if (!on_screen(&R, s)) {                                                 \
            fprintf(stderr, "FAIL %s:%d: \"%s\" not on screen\n", __FILE__, __LINE__, s); \
            dump(&R);                                                            \
            failures++;                                                          \
        }                                                                        \
    } while (0)

/* Main menu order: Diagnose, Manual lookup, History, Status, Controller. */
static void menu(struct rig *r, unsigned idx)
{
    CHECK(r->a.screen == OC_SCR_MAIN);
    while (r->a.list.cursor != idx)
        key(r, OC_BTN_DOWN);
    key(r, OC_BTN_ENTER);
}

static void back(struct rig *r)
{
    if (oc_input_has_back(&r->in)) {
        key(r, OC_BTN_BACK);
        return;
    }
    while (r->a.list.cursor != r->a.list.n_items)   /* the "< Back" item */
        key(r, OC_BTN_DOWN);
    key(r, OC_BTN_ENTER);
}

static void select_ctrl(struct rig *r, uint16_t id)
{
    menu(r, 4);
    CHECK(r->a.screen == OC_SCR_CTRL);
    for (unsigned guard = 0; guard < 20; guard++) {
        if (r->a.list.cursor < r->a.list.n_items &&
            r->a.cfg.defs[r->a.list_map[r->a.list.cursor]].id == id)
            break;
        key(r, OC_BTN_DOWN);
    }
    key(r, OC_BTN_ENTER);
    CHECK(r->a.screen == OC_SCR_MAIN);
    CHECK(r->a.cfg.defs[r->a.sel_def].id == id);
}

/* ---------- tests ---------- */

static void test_init(void)
{
    size_t n;
    const struct oc_ctrl_def *reg = oc_ctrl_registry(&n);
    struct oc_disp d;
    struct mem_be m = {0};
    struct oc_disp_backend be = {.ctx = &m, .flush = mem_flush};
    struct oc_input in;
    struct oc_input_cfg ic;
    oc_input_cfg_default(&ic, OC_INPUT_MASK_3);
    CHECK(oc_input_init(&in, &ic) == 0);
    struct oc_app a;
    CHECK(oc_disp_init(&d, 15, 10, &be) == 0);
    struct oc_app_cfg c = {.defs = reg, .n_defs = n, .input_origin = OC_ORIGIN_SIMULATED, .disp = &d, .in = &in};
    CHECK(oc_app_init(&a, &c) == -EINVAL);                 /* too narrow */
    CHECK(oc_disp_init(&d, 20, 5, &be) == 0);
    CHECK(oc_app_init(&a, &c) == -EINVAL);                 /* too short */
    CHECK(oc_disp_init(&d, 20, 10, &be) == 0);
    c.n_defs = 0;
    CHECK(oc_app_init(&a, &c) == -EINVAL);
    c.n_defs = n;
    c.in = nullptr;
    CHECK(oc_app_init(&a, &c) == -EINVAL);
    c.in = &in;
    CHECK(oc_app_init(nullptr, &c) == -EINVAL);
    /* only SYNTHETIC visible with LIVE input -> nothing to show */
    const struct oc_ctrl_def *syn = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    struct oc_app_cfg cs = {.defs = syn, .n_defs = 1, .input_origin = OC_ORIGIN_LIVE, .disp = &d, .in = &in};
    CHECK(oc_app_init(&a, &cs) == -EINVAL);
    /* default controller: first non-SYNTHETIC (SHARK), SELECT queued */
    CHECK(oc_app_init(&a, &c) == 0);
    CHECK(a.cfg.defs[a.sel_def].id == OC_CTRL_ID_SHARK);
    struct oc_app_cmd cmd;
    CHECK(oc_app_take_cmd(&a, 0, &cmd) && cmd.kind == OC_APP_CMD_SELECT_CTRL && cmd.def->id == OC_CTRL_ID_SHARK);
    CHECK(!oc_app_take_cmd(&a, 0, &cmd));                  /* handed out once */
    CHECK(oc_app_ack(&a, cmd.seq + 1, 0, 0, 0) == -ESRCH); /* wrong seq ignored */
    CHECK(a.st.acks_ignored == 1);
}

static void test_navigation_modes(void)
{
    for (int mode = 0; mode < 2; mode++) {
        setup(OC_ORIGIN_SIMULATED, mode == 0 ? OC_INPUT_MASK_3 : OC_INPUT_MASK_4);
        CHECK(R.a.screen == OC_SCR_MAIN);
        SEE("[SIM]");
        SEE("> Diagnose");
        key(&R, OC_BTN_UP);                                /* wraps to the last item */
        SEE("> Controller");
        CHECK(R.a.list.cursor == 4);
        key(&R, OC_BTN_DOWN);
        CHECK(R.a.list.cursor == 0);
        if (mode == 1) {
            key(&R, OC_BTN_BACK);                          /* BACK at the root: no-op */
            CHECK(R.a.screen == OC_SCR_MAIN && R.a.list.cursor == 0);
        }
        menu(&R, 3);
        CHECK(R.a.screen == OC_SCR_STATUS);
        SEE("Light");
        if (mode == 0)
            SEE("< Back");
        back(&R);
        CHECK(R.a.screen == OC_SCR_MAIN);
        menu(&R, 2);
        CHECK(R.a.screen == OC_SCR_HISTORY);
        SEE("No results");
        back(&R);
        CHECK(R.a.screen == OC_SCR_MAIN);
    }
}

static void test_controller_list_filter(void)
{
    setup(OC_ORIGIN_SIMULATED, OC_INPUT_MASK_4);
    menu(&R, 4);
    SEE("[TEST]");
    SEE("PROPOSED");
    back(&R);
    setup(OC_ORIGIN_LIVE, OC_INPUT_MASK_4);
    menu(&R, 4);
    CHECK(!on_screen(&R, "[TEST]"));
    CHECK(!on_screen(&R, "SYNTHETIC"));
    SEE("[LIVE]");
    setup(OC_ORIGIN_REPLAYED, OC_INPUT_MASK_4);
    SEE("[REPLAY]");
    menu(&R, 4);
    CHECK(!on_screen(&R, "[TEST]"));                       /* oc_dsess allows SYNTHETIC with SIMULATED only */
}

static void test_shark_unavailable_and_manual_proposed(void)
{
    setup(OC_ORIGIN_SIMULATED, OC_INPUT_MASK_3);
    CHECK(R.a.sel_acked && R.a.sel_rc == -EPERM);          /* oc_dsess's own verdict */
    menu(&R, 0);
    CHECK(R.a.screen == OC_SCR_DIAG_UNAVAIL);
    SEE("unavailable");
    SEE("PROPOSED");
    key(&R, OC_BTN_ENTER);                                 /* "Manual lookup" */
    CHECK(R.a.screen == OC_SCR_MANUAL);
    const struct oc_ctrl_def *sh = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    CHECK(R.a.list.n_items == sh->n_codes && R.a.list.back_item);   /* from the registry */
    SEE("Code 1");
    CHECK(!on_screen(&R, "User"));                         /* no meaning for a PROPOSED table */
    key(&R, OC_BTN_DOWN);
    key(&R, OC_BTN_DOWN);
    key(&R, OC_BTN_ENTER);                                 /* code "3" */
    CHECK(R.h.last.kind == OC_APP_CMD_MANUAL && R.h.last.code_index == 2);
    CHECK(R.a.screen == OC_SCR_RESULT);
    CHECK(R.a.have_current && R.a.current.r.outcome == OC_DIAG_MANUAL_UNVERIFIED);
    SEE("MANUAL");
    SEE("not approved");
    CHECK(!on_screen(&R, "Motor"));
    SEE("SAVED #1");
    CHECK(R.a.ring_n == 1 && R.a.ring[0].saved && R.a.ring[0].store_seq == 1);
    key(&R, OC_BTN_ENTER);                                 /* Done */
    CHECK(R.a.screen == OC_SCR_MAIN);
}

static void test_manual_documented_unsaved(void)
{
    setup_defs(DOC_DEFS, 1, OC_ORIGIN_LIVE, OC_INPUT_MASK_4, OC_DISP_DEFAULT_COLS, OC_DISP_DEFAULT_ROWS);
    R.h.store_ok = false;
    menu(&R, 1);
    CHECK(R.a.screen == OC_SCR_MANUAL && R.a.list.n_items == 3 && !R.a.list.back_item);
    SEE("2 Fixture");
    key(&R, OC_BTN_DOWN);
    key(&R, OC_BTN_ENTER);                                 /* code "4" */
    CHECK(R.a.current.r.outcome == OC_DIAG_MANUAL_DOCUMENTED);
    SEE("MANUAL ENTRY");
    SEE("Fixture");
    SEE("root cause");
    SEE("fixture p.4");
    SEE("UNSAVED");
    CHECK(!R.a.ring[0].saved && R.a.ring[0].store_seq == 0);
    key(&R, OC_BTN_BACK);                                  /* BACK = Done */
    menu(&R, 2);
    SEE("unsaved");
    CHECK(!on_screen(&R, "#"));                            /* no fabricated store seq */
    key(&R, OC_BTN_ENTER);
    CHECK(R.a.screen == OC_SCR_HIST_DETAIL);
    SEE("Not saved");
    SEE("restart");
    key(&R, OC_BTN_BACK);
    CHECK(R.a.screen == OC_SCR_HISTORY);
}

static void start_synthetic(uint8_t mask)
{
    setup(OC_ORIGIN_SIMULATED, mask);
    select_ctrl(&R, OC_CTRL_ID_SYNTHETIC_TEST);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.sel_acked && R.a.sel_rc == 0);
    menu(&R, 0);
    CHECK(R.a.screen == OC_SCR_DIAG_READY);
}

static void test_auto_cancel_retry_four(void)
{
    start_synthetic(OC_INPUT_MASK_4);
    SEE("Start");
    key(&R, OC_BTN_ENTER);                                 /* Start -> BEGIN acked */
    CHECK(R.h.n_cmd[OC_APP_CMD_BEGIN] == 1);
    CHECK(R.a.screen == OC_SCR_DIAG_ACTIVE && R.a.attempt_active && R.a.att_attempt == 1);
    SEE("Waiting");                                        /* ARMING */
    SEE("> Cancel");
    key(&R, OC_BTN_UP);                                    /* nothing to move to */
    CHECK(R.a.screen == OC_SCR_DIAG_ACTIVE);
    key(&R, OC_BTN_BACK);                                  /* four buttons: BACK cancels */
    CHECK(R.h.n_cmd[OC_APP_CMD_CANCEL] == 1);
    CHECK(R.h.last.kind == OC_APP_CMD_CANCEL && R.h.last.attempt == 1);   /* targets its attempt */
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_RESULT && R.a.current.r.outcome == OC_DIAG_CANCELLED);
    SEE("Cancelled");
    SEE("SIM");
    /* Retry: new attempt, then the arming timeout gives RETRY with guidance */
    key(&R, OC_BTN_DOWN);
    key(&R, OC_BTN_ENTER);
    CHECK(R.a.screen == OC_SCR_DIAG_ACTIVE && R.a.att_attempt == 2 && !R.a.have_current);
    struct oc_fusion_cfg fc;
    oc_fusion_cfg_default(&fc);
    advance(&R, fc.arm_timeout_ns + MS);
    CHECK(step(&R) == 0);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_RESULT && R.a.current.r.outcome == OC_DIAG_RETRY && R.a.current.r.attempt == 2);
    SEE("No reliable");
    CHECK(R.a.ring_n == 2);
}

static void test_auto_cancel_three(void)
{
    start_synthetic(OC_INPUT_MASK_3);
    key(&R, OC_BTN_ENTER);                                 /* Start (cursor on it) */
    CHECK(R.a.screen == OC_SCR_DIAG_ACTIVE && R.a.attempt_active);
    key(&R, OC_BTN_DOWN);                                  /* no other item */
    key(&R, OC_BTN_ENTER);                                 /* the only item: Cancel */
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_RESULT && R.a.current.r.outcome == OC_DIAG_CANCELLED);
}

static void test_begin_failed_and_not_active_before_ack(void)
{
    start_synthetic(OC_INPUT_MASK_4);
    R.h.hold_acks = true;
    key(&R, OC_BTN_ENTER);                                 /* BEGIN taken, no ack */
    CHECK(R.a.screen == OC_SCR_DIAG_ACTIVE && !R.a.attempt_active);
    SEE("Starting");
    CHECK(!on_screen(&R, "Waiting") && !on_screen(&R, "Capturing"));
    /* the ack finally reports failure */
    CHECK(oc_app_ack(&R.a, R.h.last.seq, -EBUSY, SESSION, 0) == 0);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_MESSAGE && !R.a.attempt_active);
    SEE("not started");
    R.h.hold_acks = false;
    key(&R, OC_BTN_BACK);
    CHECK(R.a.screen == OC_SCR_MAIN);
    /* forced failure through the hub path */
    menu(&R, 0);
    R.h.begin_rc = -EIO;
    key(&R, OC_BTN_ENTER);
    CHECK(R.a.screen == OC_SCR_MESSAGE && !R.a.attempt_active);
}

static void test_ack_timeout_and_late_ack(void)
{
    start_synthetic(OC_INPUT_MASK_4);
    R.h.hold_acks = true;
    key(&R, OC_BTN_ENTER);
    const uint32_t seq = R.h.last.seq;
    advance(&R, OC_APP_ACK_TIMEOUT_DEFAULT_NS + MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_MESSAGE && R.a.st.timeouts == 1);
    SEE("No response");
    CHECK(R.a.pending.kind == OC_APP_CMD_CANCEL && R.a.pending.attempt == 0);   /* unknown attempt */
    CHECK(oc_app_ack(&R.a, seq, 0, SESSION, 1) == -ESRCH); /* late ack ignored */
    CHECK(!R.a.attempt_active);
}

/* A CANCEL refused as stale (the executor's attempt moved on) is not an error:
 * the app keeps waiting for its own attempt's result. */
static void test_cancel_stale_ack(void)
{
    start_synthetic(OC_INPUT_MASK_4);
    key(&R, OC_BTN_ENTER);
    CHECK(R.a.attempt_active && R.a.att_attempt == 1);
    R.h.hold_acks = true;
    key(&R, OC_BTN_BACK);
    CHECK(R.a.screen == OC_SCR_DIAG_CANCELLING && R.h.last.attempt == 1);
    CHECK(oc_app_ack(&R.a, R.h.last.seq, -ESTALE, 0, 0) == 0);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_DIAG_CANCELLING && !on_screen(&R, "failed"));
    R.h.hold_acks = false;
    CHECK(oc_dsess_cancel(&R.h.ds, R.t) == 0);             /* the attempt ends by itself */
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_RESULT && R.a.current.r.attempt == 1);
}

static void test_stale_results_never_current(void)
{
    start_synthetic(OC_INPUT_MASK_4);
    key(&R, OC_BTN_ENTER);
    CHECK(R.a.attempt_active && R.a.att_attempt == 1);
    struct oc_diag_result old;
    memset(&old, 0, sizeof old);
    old.method = OC_DIAG_AUTO;
    old.outcome = OC_DIAG_TEST_MATCH;
    old.origin = OC_ORIGIN_SIMULATED;
    old.ctrl_id = OC_CTRL_ID_SYNTHETIC_TEST;
    old.table_rev = 1;
    old.session_id = SESSION;
    old.attempt = 7;                                       /* not the active attempt */
    deliver(&R, &old, 0);
    CHECK(!R.a.have_current && R.a.screen == OC_SCR_DIAG_ACTIVE);
    old.attempt = 1;
    old.ctrl_id = OC_CTRL_ID_SHARK;                        /* other controller */
    deliver(&R, &old, 0);
    old.ctrl_id = OC_CTRL_ID_SYNTHETIC_TEST;
    old.session_id = SESSION + 1;                          /* other session */
    deliver(&R, &old, 0);
    struct oc_diag_result man;
    CHECK(oc_diag_manual(&DOC_DEFS[0], "2", R.t, &man) == 0);
    deliver(&R, &man, 999);                                /* MANUAL nobody asked for */
    CHECK(!R.a.have_current && R.a.st.results_not_current == 4 && R.a.ring_n == 4);
    /* the matching one is current */
    old.session_id = SESSION;
    deliver(&R, &old, 0);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.have_current && R.a.screen == OC_SCR_RESULT);
    SEE("TEST");
    SEE("Not a diagnosis");
    /* selecting another controller drops the current result */
    key(&R, OC_BTN_ENTER);                                 /* Done */
    select_ctrl(&R, OC_CTRL_ID_SHARK);
    CHECK(!R.a.have_current && !R.a.attempt_active);
}

static void test_queued_enter_across_transitions(void)
{
    start_synthetic(OC_INPUT_MASK_4);
    /* two ENTERs in one batch: the first starts, the second is not applied to the new screen */
    press_only(&R, OC_BTN_ENTER);
    press_only(&R, OC_BTN_ENTER);
    CHECK(step(&R) == 0);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.h.n_cmd[OC_APP_CMD_BEGIN] == 1 && R.h.n_cmd[OC_APP_CMD_CANCEL] == 0);
    CHECK(R.a.st.discarded_transition == 1 && R.a.attempt_active);
    /* a press queued while a result replaces the capture screen is not applied to the result */
    press_only(&R, OC_BTN_BACK);                           /* cancel -> CANCELLING, CANCEL queued */
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_DIAG_CANCELLING);
    press_only(&R, OC_BTN_DOWN);
    press_only(&R, OC_BTN_ENTER);                          /* would be "Retry" on the result screen */
    CHECK(step(&R) == 0);                                  /* hub delivers CANCELLED -> RESULT, batch is stale */
    CHECK(R.a.screen == OC_SCR_RESULT && R.h.n_cmd[OC_APP_CMD_BEGIN] == 1);
    CHECK(R.a.st.discarded_stale >= 1);
    /* the result screen defaults to Done, not Retry */
    SEE("> Done");
}

static void test_overflow_discards_batch(void)
{
    setup(OC_ORIGIN_SIMULATED, OC_INPUT_MASK_4);
    for (unsigned i = 0; i < OC_INPUT_QCAP; i++)
        press_only(&R, OC_BTN_DOWN);
    press_only(&R, OC_BTN_ENTER);                          /* dropped by oc_input */
    CHECK(R.in.st.dropped == 1);
    CHECK(step(&R) == 0);
    CHECK(R.a.screen == OC_SCR_MAIN && R.a.list.cursor == 0);   /* nothing applied */
    CHECK(R.a.st.discarded_overflow == OC_INPUT_QCAP);
    SEE("Keys lost");
    key(&R, OC_BTN_DOWN);                                  /* next batch works normally */
    CHECK(R.a.list.cursor == 1);
    CHECK(!on_screen(&R, "Keys lost"));
}

static void test_ui_failure_cancels_capture(void)
{
    /* display failure during an active capture */
    start_synthetic(OC_INPUT_MASK_4);
    key(&R, OC_BTN_ENTER);
    CHECK(R.a.attempt_active);
    R.be.fail = true;
    R.d.dirty = 1;                                         /* force a flush */
    CHECK(step(&R) == -EIO);
    CHECK(oc_app_headless(&R.a) && R.a.pending.kind == OC_APP_CMD_CANCEL);
    CHECK(step(&R) == 0);                                  /* reported once; hub takes CANCEL */
    CHECK(R.h.n_cmd[OC_APP_CMD_CANCEL] == 1);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    CHECK(R.a.ring_n == 1 && R.a.ring[0].r.outcome == OC_DIAG_CANCELLED);   /* still recorded */
    /* input failure during an active capture */
    start_synthetic(OC_INPUT_MASK_3);
    key(&R, OC_BTN_ENTER);
    CHECK(R.a.attempt_active);
    oc_input_fault(&R.in, -EIO);
    CHECK(step(&R) == -EIO);
    CHECK(oc_app_headless(&R.a) && R.a.pending.kind == OC_APP_CMD_CANCEL);
    SEE("Buttons failed");
    /* failure while BEGIN is in flight: cancel follows the ack */
    start_synthetic(OC_INPUT_MASK_4);
    R.h.hold_acks = true;
    key(&R, OC_BTN_ENTER);
    const uint32_t seq = R.h.last.seq;
    oc_input_fault(&R.in, -EIO);
    CHECK(step(&R) == -EIO);
    CHECK(R.a.pending.kind == OC_APP_CMD_NONE && R.a.cancel_after_begin);
    CHECK(oc_dsess_begin(&R.h.ds, R.t) == 0);
    CHECK(oc_app_ack(&R.a, seq, 0, SESSION, 1) == 0);
    CHECK(R.a.pending.kind == OC_APP_CMD_CANCEL);
    /* failure with no capture: headless, no command */
    setup(OC_ORIGIN_SIMULATED, OC_INPUT_MASK_4);
    oc_input_fault(&R.in, -EIO);
    CHECK(step(&R) == -EIO && R.a.pending.kind == OC_APP_CMD_NONE);
}

static void test_history_ring(void)
{
    setup_defs(DOC_DEFS, 1, OC_ORIGIN_SIMULATED, OC_INPUT_MASK_4, OC_DISP_DEFAULT_COLS, OC_DISP_DEFAULT_ROWS);
    /* fresh app for load-before-results */
    struct oc_diag_hist_entry e[2];
    memset(e, 0, sizeof e);
    CHECK(oc_diag_manual(&DOC_DEFS[0], "5", 1, &e[0].result) == 0);
    e[0].store_seq = 41;
    CHECK(oc_diag_manual(&DOC_DEFS[0], "2", 1, &e[1].result) == 0);
    e[1].store_seq = 40;
    const struct oc_app_cfg ac = {.defs = DOC_DEFS, .n_defs = 1, .input_origin = OC_ORIGIN_SIMULATED,
                                  .disp = &R.d, .in = &R.in};
    CHECK(oc_app_init(&R.a, &ac) == 0);
    CHECK(oc_app_history_load(&R.a, e, 2) == 0);
    CHECK(R.a.ring_n == 2 && R.a.ring[0].store_seq == 41 && R.a.ring[0].saved);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    advance(&R, MS);
    CHECK(step(&R) == 0);
    menu(&R, 2);
    SEE("#41");
    SEE("#40");
    back(&R);
    /* bound: 20 more results keep the newest 16 */
    for (unsigned i = 0; i < 20; i++) {
        struct oc_diag_result dr;
        CHECK(oc_diag_manual(&DOC_DEFS[0], "4", R.t, &dr) == 0);
        R.h.store_ok = (i % 2) == 0;
        deliver(&R, &dr, 0);
    }
    CHECK(R.a.ring_n == OC_APP_RING);
    CHECK(R.a.ring[0].saved == false && R.a.ring[1].saved && R.a.ring[1].store_seq == 10);
    CHECK(oc_app_history_load(&R.a, e, 2) == -EINVAL);    /* only before results */
}

static void test_guidance_text(void)
{
    struct oc_app_view v;
    memset(&v, 0, sizeof v);
    bool ok = true;
    v.have_fusion = true;
    v.fs.not_ready = OC_FNR_LIGHT_DOWN | OC_FNR_POSITION;
    CHECK(strstr(oc_app_guidance_text(&v, &ok), "Light sensor offline") != nullptr && !ok);
    v.fs.not_ready = OC_FNR_POSITION;
    v.fs.position.state = OC_POS_MOVING;
    CHECK(strstr(oc_app_guidance_text(&v, &ok), "steady") != nullptr);
    v.fs.position.state = OC_POS_OUT_OF_RANGE;
    CHECK(strstr(oc_app_guidance_text(&v, &ok), "Reposition") != nullptr);
    v.fs.not_ready = OC_FNR_LIGHT_INVALID;
    v.fs.optic.flags = OC_PQ_SATURATED;
    CHECK(strstr(oc_app_guidance_text(&v, &ok), "saturated") != nullptr);
    v.fs.not_ready = 0;
    v.fs.optic.flags = OC_PQ_CONTRAST_LOW;
    CHECK(strstr(oc_app_guidance_text(&v, &ok), "shield") != nullptr && !ok);
    v.fs.optic.flags = 0;
    CHECK(strstr(oc_app_guidance_text(&v, &ok), "Ready") != nullptr && ok);
    /* no combination ever says "closer" or names ambient light as a cause */
    for (uint32_t nr = 0; nr < (1u << 7); nr++)
        for (uint32_t pq = 0; pq < (1u << 6); pq++)
            for (uint8_t ps = OC_POS_UNAVAILABLE; ps <= OC_POS_STABLE; ps += 3) {
                v.fs.not_ready = nr;
                v.fs.optic.flags = pq;
                v.fs.position.state = ps;
                const char *s = oc_app_guidance_text(&v, &ok);
                CHECK(s != nullptr && strstr(s, "closer") == nullptr && strstr(s, "mbient") == nullptr);
            }
    for (uint8_t g = 0; g <= OC_GUIDE_COUNT; g++) {
        const char *s = oc_app_result_guide_text(g);
        CHECK(s != nullptr && strstr(s, "closer") == nullptr && strstr(s, "mbient") == nullptr);
    }
    CHECK(strcmp(oc_app_origin_tag(OC_ORIGIN_REPLAYED), "REPLAY") == 0);
    CHECK(strcmp(oc_app_origin_tag(OC_ORIGIN_NONE), "MAN") == 0);
    CHECK(strcmp(oc_app_origin_tag(0), "?") == 0);
    for (uint8_t o = 0; o <= OC_DIAG_OUTCOME_COUNT; o++)
        CHECK(oc_app_outcome_text(o) != nullptr);
}

static void test_guidance_on_ready_screen(void)
{
    start_synthetic(OC_INPUT_MASK_4);
    /* no samples at all: the real fusion status reports sensors down */
    SEE("offline");
}

static void test_grid_sizes(void)
{
    size_t n;
    const struct oc_ctrl_def *reg = oc_ctrl_registry(&n);
    const uint8_t sz[][2] = {{OC_APP_MIN_COLS, OC_APP_MIN_ROWS}, {OC_DISP_MAX_COLS, OC_DISP_MAX_ROWS}, {26, 8}};
    for (unsigned k = 0; k < 3; k++) {
        setup_defs(reg, n, OC_ORIGIN_SIMULATED, OC_INPUT_MASK_3, sz[k][0], sz[k][1]);
        SEE("Diagnose");
        menu(&R, 0);
        CHECK(R.a.screen == OC_SCR_DIAG_UNAVAIL);
        key(&R, OC_BTN_ENTER);
        CHECK(R.a.screen == OC_SCR_MANUAL);
        key(&R, OC_BTN_ENTER);
        CHECK(R.a.screen == OC_SCR_RESULT);
        SEE("Done");
        key(&R, OC_BTN_ENTER);
        CHECK(R.a.screen == OC_SCR_MAIN);
    }
}

int main(void)
{
    RUN(test_init);
    RUN(test_navigation_modes);
    RUN(test_controller_list_filter);
    RUN(test_shark_unavailable_and_manual_proposed);
    RUN(test_manual_documented_unsaved);
    RUN(test_auto_cancel_retry_four);
    RUN(test_auto_cancel_three);
    RUN(test_begin_failed_and_not_active_before_ack);
    RUN(test_ack_timeout_and_late_ack);
    RUN(test_cancel_stale_ack);
    RUN(test_stale_results_never_current);
    RUN(test_queued_enter_across_transitions);
    RUN(test_overflow_discards_batch);
    RUN(test_ui_failure_cancels_capture);
    RUN(test_history_ring);
    RUN(test_guidance_text);
    RUN(test_guidance_on_ready_screen);
    RUN(test_grid_sizes);
    if (failures != 0) {
        fprintf(stderr, "test_app: %d failure(s) [SIMULATED, test fixtures]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_app: all passed [SIMULATED, test fixtures]\n");
    return 0;
}
