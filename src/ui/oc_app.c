/* oc_app: diagnostic UI state machine (include/oc_app.h). */

#include "oc_app.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

enum app_act : uint8_t { ACT_NONE = 0, ACT_START, ACT_MANUAL, ACT_CANCEL, ACT_DONE, ACT_RETRY };
static const char *const ACT_LABEL[] = {"", "Start", "Manual lookup", "Cancel", "Done", "Retry"};

static const char *const MAIN_ITEMS[] = {"Diagnose", "Manual lookup", "History", "Status", "Controller"};
#define N_MAIN 5u

#define NS_PER_S 1000000000ull

/* ---------- small helpers ---------- */

static uint8_t rows(const struct oc_app *a)
{
    return a->cfg.disp->rows;
}

static const struct oc_ctrl_def *sel(const struct oc_app *a)
{
    return a->sel_def >= 0 ? &a->cfg.defs[a->sel_def] : nullptr;
}

static bool synthetic(const struct oc_ctrl_def *d)
{
    return d->doc_status == OC_CTRL_DOC_SYNTHETIC || d->timing_status == OC_CTRL_TIMING_SYNTHETIC;
}

/* SYNTHETIC definitions are offered only where oc_dsess could accept them. */
static bool visible(const struct oc_app *a, const struct oc_ctrl_def *d)
{
    return !synthetic(d) || a->cfg.input_origin == OC_ORIGIN_SIMULATED;
}

static bool busy(const struct oc_app *a)
{
    return a->pending.kind != OC_APP_CMD_NONE || a->inflight.kind != OC_APP_CMD_NONE;
}

static bool sel_ok(const struct oc_app *a)
{
    return a->sel_acked && a->sel_rc == 0;
}

static bool pattern_eq(const struct oc_flash_pattern *x, const struct oc_flash_pattern *y)
{
    if (x->n_groups != y->n_groups || x->n_groups > OC_FLASH_MAX_GROUPS)
        return false;
    for (unsigned i = 0; i < x->n_groups; i++)
        if (x->groups[i] != y->groups[i])
            return false;
    return true;
}

/* The code entry of a result, resolved against the app's own definitions by
 * the result's (id, table_rev) and checked against its pattern. */
static const struct oc_ctrl_code *code_of(const struct oc_app *a, const struct oc_diag_result *r)
{
    if (r->code_index < 0 || !r->have_pattern)
        return nullptr;
    for (size_t i = 0; i < a->cfg.n_defs; i++) {
        const struct oc_ctrl_def *d = &a->cfg.defs[i];
        if (d->id != r->ctrl_id || d->table_rev != r->table_rev)
            continue;
        if ((size_t)r->code_index >= d->n_codes)
            return nullptr;
        const struct oc_ctrl_code *c = &d->codes[r->code_index];
        return pattern_eq(&c->pattern, &r->pattern) ? c : nullptr;
    }
    return nullptr;
}

static void pattern_str(const struct oc_flash_pattern *p, char *buf, size_t cap)
{
    size_t n = 0;
    buf[0] = '\0';
    for (unsigned i = 0; i < p->n_groups && i < OC_FLASH_MAX_GROUPS && n < cap; i++) {
        const int w = snprintf(buf + n, cap - n, i == 0 ? "%u" : "-%u", (unsigned)p->groups[i]);
        if (w < 0)
            break;
        n += (size_t)w;
    }
}

/* Provenance tag of a result: MAN for manual entry, else the capture origin. */
static const char *prov_tag(const struct oc_diag_result *r)
{
    if (r->method == OC_DIAG_MANUAL)
        return "MAN";
    return r->origin == OC_ORIGIN_NONE ? "AUTO" : oc_app_origin_tag(r->origin);
}

/* ---------- commands ---------- */

static bool queue(struct oc_app *a, uint8_t kind, const struct oc_ctrl_def *def, uint16_t idx)
{
    if (a->pending.kind != OC_APP_CMD_NONE)
        return false;
    a->pending = (struct oc_app_cmd){.kind = kind, .seq = a->next_seq, .def = def, .code_index = idx};
    if (kind == OC_APP_CMD_CANCEL && a->attempt_active)
        a->pending.attempt = a->att_attempt;            /* never a newer attempt */
    a->next_seq = a->next_seq == UINT32_MAX ? 1u : a->next_seq + 1u;
    return true;
}

static bool cancel_queued(const struct oc_app *a)
{
    return a->pending.kind == OC_APP_CMD_CANCEL || a->inflight.kind == OC_APP_CMD_CANCEL;
}

/* ---------- screens ---------- */

static void act_list(struct oc_app *a, const uint8_t *acts, uint8_t n, bool back_item)
{
    if (n != 0)
        memcpy(a->acts, acts, n);   /* acts may be NULL when n == 0 */
    a->n_acts = n;
    const unsigned total = n + (back_item ? 1u : 0u);
    const unsigned cap = rows(a) - 3u;
    (void)oc_ui_list_init(&a->list, n, back_item, (uint8_t)(total < cap ? total : cap));
}

static void set_screen(struct oc_app *a, uint8_t s)
{
    const bool nb = !oc_input_has_back(a->cfg.in);
    const uint8_t lv = (uint8_t)(rows(a) - 2u);
    a->screen = s;
    a->gen++;
    a->notice = nullptr;
    a->n_acts = 0;
    a->list = (struct oc_ui_list){0};
    switch (s) {
    case OC_SCR_MAIN:
        (void)oc_ui_list_init(&a->list, N_MAIN, false, lv);
        break;
    case OC_SCR_CTRL: {
        uint16_t n = 0, cur = 0;
        for (size_t i = 0; i < a->cfg.n_defs; i++)
            if (visible(a, &a->cfg.defs[i])) {
                if ((int)i == a->sel_def)
                    cur = n;
                a->list_map[n++] = (uint16_t)i;
            }
        (void)oc_ui_list_init(&a->list, n, nb, lv);
        while (a->list.cursor != cur)
            (void)oc_ui_list_key(&a->list, OC_BTN_DOWN, &(uint16_t){0});
        break;
    }
    case OC_SCR_MANUAL:
        (void)oc_ui_list_init(&a->list, (uint16_t)sel(a)->n_codes, nb, lv);
        break;
    case OC_SCR_HISTORY:
        (void)oc_ui_list_init(&a->list, (uint16_t)a->ring_n, nb || a->ring_n == 0, lv);
        break;
    case OC_SCR_DIAG_READY:
        act_list(a, (const uint8_t[]){ACT_START}, 1, nb);
        break;
    case OC_SCR_DIAG_UNAVAIL:
        act_list(a, (const uint8_t[]){ACT_MANUAL}, 1, nb);
        break;
    case OC_SCR_DIAG_ACTIVE:
        act_list(a, (const uint8_t[]){ACT_CANCEL}, 1, false);
        break;
    case OC_SCR_RESULT: {
        const bool retry = a->current.r.method == OC_DIAG_AUTO && sel_ok(a);
        if (retry)
            act_list(a, (const uint8_t[]){ACT_DONE, ACT_RETRY, ACT_MANUAL}, 3, false);
        else
            act_list(a, (const uint8_t[]){ACT_DONE, ACT_MANUAL}, 2, false);
        break;
    }
    case OC_SCR_HIST_DETAIL:
    case OC_SCR_STATUS:
    case OC_SCR_MESSAGE:
        act_list(a, nullptr, 0, true);
        break;
    default:                     /* CANCELLING, MANUAL_WAIT, HEADLESS: no selectable items */
        break;
    }
}

static bool headless(const struct oc_app *a)
{
    return a->screen == OC_SCR_HEADLESS;
}

static void message(struct oc_app *a, const char *text)
{
    if (headless(a))
        return;
    a->message = text;
    set_screen(a, OC_SCR_MESSAGE);
}

static void enter_diag(struct oc_app *a)
{
    set_screen(a, a->sel_acked && a->sel_rc != 0 ? OC_SCR_DIAG_UNAVAIL : OC_SCR_DIAG_READY);
}

static void start(struct oc_app *a)
{
    if (!sel_ok(a)) {
        a->notice = a->sel_acked ? "Not available." : "Checking. Wait.";
        return;
    }
    if (busy(a) || a->attempt_active) {
        a->notice = "Busy. Try again.";
        return;
    }
    (void)queue(a, OC_APP_CMD_BEGIN, nullptr, 0);
    a->have_current = false;
    a->att_attempt = 0;
    set_screen(a, OC_SCR_DIAG_ACTIVE);
}

static void cancel(struct oc_app *a)
{
    if (a->attempt_active) {
        if (!cancel_queued(a) && !queue(a, OC_APP_CMD_CANCEL, nullptr, 0)) {
            a->notice = "Busy. Try again.";
            return;
        }
        set_screen(a, OC_SCR_DIAG_CANCELLING);
    } else if (a->pending.kind == OC_APP_CMD_BEGIN) {
        a->pending.kind = OC_APP_CMD_NONE;           /* never sent */
        set_screen(a, OC_SCR_DIAG_READY);
        a->notice = "Cancelled.";
    } else if (a->inflight.kind == OC_APP_CMD_BEGIN) {
        a->cancel_after_begin = true;
        set_screen(a, OC_SCR_DIAG_CANCELLING);
    }
}

static void choose_ctrl(struct oc_app *a, uint16_t def_index)
{
    if (busy(a) || a->attempt_active) {
        a->notice = "Busy. Try again.";
        return;
    }
    a->sel_def = def_index;
    a->sel_acked = false;
    a->sel_rc = 0;
    a->have_current = false;
    (void)queue(a, OC_APP_CMD_SELECT_CTRL, sel(a), 0);
    set_screen(a, OC_SCR_MAIN);
}

static void manual(struct oc_app *a, uint16_t idx)
{
    if (busy(a)) {
        a->notice = "Busy. Try again.";
        return;
    }
    (void)queue(a, OC_APP_CMD_MANUAL, sel(a), idx);
    a->manual_seq = a->pending.seq;
    a->have_current = false;
    set_screen(a, OC_SCR_MANUAL_WAIT);
}

static void done(struct oc_app *a)
{
    a->have_current = false;          /* a result is never shown again as current */
    set_screen(a, OC_SCR_MAIN);
}

static void on_key(struct oc_app *a, uint8_t b)
{
    a->notice = nullptr;
    if (a->list.n_items == 0 && !a->list.back_item)
        return;                       /* waiting screens: no actions */
    uint16_t i = 0;
    const enum oc_ui_act act = oc_ui_list_key(&a->list, b, &i);
    if (act == OC_UI_NONE)
        return;
    const bool back = act == OC_UI_BACK;
    const uint8_t ac = !back && i < a->n_acts ? a->acts[i] : ACT_NONE;
    switch (a->screen) {
    case OC_SCR_MAIN:
        if (back)
            break;
        if (i == 0)
            enter_diag(a);
        else if (i == 1)
            set_screen(a, OC_SCR_MANUAL);
        else
            set_screen(a, i == 2 ? OC_SCR_HISTORY : i == 3 ? OC_SCR_STATUS : OC_SCR_CTRL);
        break;
    case OC_SCR_CTRL:
        if (back)
            set_screen(a, OC_SCR_MAIN);
        else
            choose_ctrl(a, a->list_map[i]);
        break;
    case OC_SCR_MANUAL:
        if (back)
            set_screen(a, OC_SCR_MAIN);
        else
            manual(a, i);
        break;
    case OC_SCR_HISTORY:
        if (back) {
            set_screen(a, OC_SCR_MAIN);
        } else {
            a->detail = i;
            set_screen(a, OC_SCR_HIST_DETAIL);
        }
        break;
    case OC_SCR_HIST_DETAIL:
        set_screen(a, OC_SCR_HISTORY);
        break;
    case OC_SCR_STATUS:
    case OC_SCR_MESSAGE:
        set_screen(a, OC_SCR_MAIN);
        break;
    case OC_SCR_DIAG_READY:
        if (back)
            set_screen(a, OC_SCR_MAIN);
        else
            start(a);
        break;
    case OC_SCR_DIAG_UNAVAIL:
        set_screen(a, back ? OC_SCR_MAIN : OC_SCR_MANUAL);
        break;
    case OC_SCR_DIAG_ACTIVE:
        cancel(a);                    /* BACK or the only item, Cancel */
        break;
    case OC_SCR_RESULT:
        if (back || ac == ACT_DONE)
            done(a);
        else if (ac == ACT_RETRY)
            start(a);
        else if (ac == ACT_MANUAL) {
            a->have_current = false;
            set_screen(a, OC_SCR_MANUAL);
        }
        break;
    default:
        break;
    }
}

/* ---------- rendering ---------- */

static const char *label(void *ctx, uint16_t i)
{
    struct oc_app *a = ctx;
    const size_t cap = sizeof a->lbl;
    switch (a->screen) {
    case OC_SCR_MAIN:
        return i < N_MAIN ? MAIN_ITEMS[i] : nullptr;
    case OC_SCR_CTRL: {
        const struct oc_ctrl_def *d = &a->cfg.defs[a->list_map[i]];
        if (synthetic(d))
            snprintf(a->lbl, cap, "[TEST] %s", d->name);
        else
            snprintf(a->lbl, cap, "%s %s", oc_ctrl_doc_status_name(d->doc_status), d->name);
        return a->lbl;
    }
    case OC_SCR_MANUAL: {
        const struct oc_ctrl_def *d = sel(a);
        const struct oc_ctrl_code *c = &d->codes[i];
        if (d->doc_status == OC_CTRL_DOC_DOCUMENTED)
            snprintf(a->lbl, cap, "%s %s", c->code_id, c->text);
        else
            snprintf(a->lbl, cap, "Code %s", c->code_id);   /* no meaning before approval */
        return a->lbl;
    }
    case OC_SCR_HISTORY: {
        const struct oc_app_entry *e = &a->ring[i];
        const struct oc_ctrl_code *c = code_of(a, &e->r);
        char what[24];
        if (c != nullptr)
            snprintf(what, sizeof what, "%s", c->code_id);
        else
            snprintf(what, sizeof what, "%s", oc_diag_outcome_name(e->r.outcome));
        if (e->saved)
            snprintf(a->lbl, cap, "#%llu %s %s", (unsigned long long)e->store_seq, prov_tag(&e->r), what);
        else
            snprintf(a->lbl, cap, "-- %s unsaved %s", prov_tag(&e->r), what);
        return a->lbl;
    }
    default:
        return i < a->n_acts ? ACT_LABEL[a->acts[i]] : nullptr;
    }
}

static void title(struct oc_app *a, const char *t)
{
    struct oc_disp *d = a->cfg.disp;
    char tag[16], line[OC_DISP_MAX_COLS + 1];
    snprintf(tag, sizeof tag, "[%s]", oc_app_origin_tag(a->cfg.input_origin));
    const int room = (int)d->cols - (int)strlen(tag) - 1;
    snprintf(line, sizeof line, "%-*.*s %s", room, room, t, tag);
    (void)oc_disp_line(d, 0, OC_DISP_TITLE, line);
}

static void footer(struct oc_app *a, const char *text)
{
    struct oc_disp *d = a->cfg.disp;
    if (a->notice != nullptr) {
        char line[OC_DISP_MAX_COLS + 1];
        snprintf(line, sizeof line, "! %s", a->notice);
        (void)oc_disp_line(d, (uint8_t)(rows(a) - 1u), OC_DISP_ALERT, line);
    } else {
        (void)oc_disp_line(d, (uint8_t)(rows(a) - 1u), OC_DISP_NORMAL, text != nullptr ? text : "");
    }
}

/* Body rows 1.. above the action list; the list sits just above the footer. */
static void body_and_actions(struct oc_app *a, const char *text)
{
    struct oc_disp *d = a->cfg.disp;
    const bool has_list = a->list.n_items != 0 || a->list.back_item;
    const uint8_t vis = has_list ? a->list.visible : 0;
    const uint8_t first_act = (uint8_t)(rows(a) - 1u - vis);
    (void)oc_disp_wrap(d, 1, (uint8_t)(first_act - 1u), text, nullptr);
    if (has_list)
        (void)oc_ui_list_render(&a->list, d, first_act, label, a);
}

static void result_text(const struct oc_app *a, const struct oc_app_entry *e, bool detail, char *buf,
                        size_t cap)
{
    const struct oc_diag_result *r = &e->r;
    const struct oc_ctrl_code *c = code_of(a, r);
    const bool meaning = c != nullptr && (r->outcome == OC_DIAG_DIAGNOSED || r->outcome == OC_DIAG_MANUAL_DOCUMENTED);
    char pat[32] = "";
    if (r->have_pattern)
        pattern_str(&r->pattern, pat, sizeof pat);
    size_t n = 0;
#define ADD(...)                                                        \
    do {                                                                \
        if (n < cap) {                                                  \
            const int w_ = snprintf(buf + n, cap - n, __VA_ARGS__);     \
            n = w_ < 0 ? cap : n + (size_t)w_;                          \
        }                                                               \
    } while (0)
    buf[0] = '\0';
    if (detail)
        ADD("%s\n", e->saved ? "Saved." : "Not saved; lost at restart.");
    if (meaning) {
        ADD("Code %s: %s\n%s\n(not a root cause)\n%s\n", c->code_id, c->text,
            c->kind == OC_CTRL_CODE_CATEGORY ? "Category only" : "Documented fault",
            c->cite != nullptr ? c->cite : "");
    } else {
        ADD("%s\n", oc_app_outcome_text(r->outcome));
        if (pat[0] != '\0')
            ADD("Pattern %s\n", pat);
    }
    if (r->method == OC_DIAG_AUTO)
        ADD("Auto %s, try %u\n", r->origin == OC_ORIGIN_NONE ? "(no data)" : oc_app_origin_tag(r->origin),
            (unsigned)r->attempt);
    if (detail) {
        const struct oc_ctrl_def *d = nullptr;
        for (size_t i = 0; i < a->cfg.n_defs && d == nullptr; i++)
            if (a->cfg.defs[i].id == r->ctrl_id && a->cfg.defs[i].table_rev == r->table_rev)
                d = &a->cfg.defs[i];
        ADD("%s rev %u\n", d != nullptr ? d->name : "Unknown table", (unsigned)r->table_rev);
    }
    const char *g = oc_app_result_guide_text(r->guidance);
    if (g[0] != '\0')
        ADD("%s\n", g);
#undef ADD
}

static void render(struct oc_app *a)
{
    char buf[320], foot[OC_DISP_MAX_COLS + 1] = "";
    const struct oc_ctrl_def *d = sel(a);
    switch (a->screen) {
    case OC_SCR_MAIN:
        title(a, "OpenChair");
        (void)oc_ui_list_render(&a->list, a->cfg.disp, 1, label, a);
        snprintf(foot, sizeof foot, "Ctrl: %s", d->name);
        break;
    case OC_SCR_CTRL:
        title(a, "Controller");
        (void)oc_ui_list_render(&a->list, a->cfg.disp, 1, label, a);
        break;
    case OC_SCR_MANUAL:
        title(a, "Manual lookup");
        (void)oc_ui_list_render(&a->list, a->cfg.disp, 1, label, a);
        snprintf(foot, sizeof foot, "Table: %s", oc_ctrl_doc_status_name(d->doc_status));
        break;
    case OC_SCR_HISTORY:
        title(a, "History");
        (void)oc_ui_list_render(&a->list, a->cfg.disp, 1, label, a);
        snprintf(foot, sizeof foot, "%s", a->ring_n == 0 ? "No results yet" : "Newest first");
        break;
    case OC_SCR_DIAG_READY: {
        bool ok = false;
        const char *g = a->sel_acked ? oc_app_guidance_text(&a->view, &ok) : "Checking controller...";
        title(a, "Diagnose");
        snprintf(buf, sizeof buf, "%s\n%s", d->name, g);
        body_and_actions(a, buf);
        snprintf(foot, sizeof foot, "%s", ok ? "[OK] Ready" : "[!] Not ready");
        break;
    }
    case OC_SCR_DIAG_UNAVAIL:
        title(a, "Diagnose");
        if (a->sel_rc == -ETIMEDOUT)
            snprintf(buf, sizeof buf, "No response.\nAutomatic reading unavailable.");
        else
            snprintf(buf, sizeof buf, "Automatic reading unavailable for this controller.\nDoc: %s\nTiming: %s",
                     oc_ctrl_doc_status_name(d->doc_status), oc_ctrl_timing_status_name(d->timing_status));
        body_and_actions(a, buf);
        break;
    case OC_SCR_DIAG_ACTIVE: {
        title(a, "Capture");
        if (!a->attempt_active) {
            snprintf(buf, sizeof buf, "Starting...");
        } else {
            const char *st = "Working...";
            if (a->view.have_fusion && a->view.fus_attempt == a->att_attempt) {
                if (a->view.fs.state == OC_FUS_ARMING)
                    st = "Waiting for position.";
                else if (a->view.fs.state == OC_FUS_CAPTURING)
                    st = "Capturing. Hold still.";
                else if (a->view.fs.state == OC_FUS_CLOSING)
                    st = "Finishing. Hold still.";
            }
            const unsigned long long secs = a->now >= a->att_t ? (a->now - a->att_t) / NS_PER_S : 0;
            snprintf(buf, sizeof buf, "%s\nTry %u, %llus\n%s", st, (unsigned)a->att_attempt, secs,
                     oc_app_guidance_text(&a->view, nullptr));
        }
        body_and_actions(a, buf);
        snprintf(foot, sizeof foot, "%s", oc_input_has_back(a->cfg.in) ? "BACK: cancel" : "");
        break;
    }
    case OC_SCR_DIAG_CANCELLING:
        title(a, "Capture");
        body_and_actions(a, "Cancelling...");
        break;
    case OC_SCR_MANUAL_WAIT:
        title(a, "Manual lookup");
        body_and_actions(a, "Looking up...");
        break;
    case OC_SCR_RESULT:
        title(a, a->current.r.method == OC_DIAG_MANUAL ? "MANUAL ENTRY" : "Result");
        result_text(a, &a->current, false, buf, sizeof buf);
        body_and_actions(a, buf);
        if (a->current.saved)
            snprintf(foot, sizeof foot, "[SAVED #%llu]", (unsigned long long)a->current.store_seq);
        else
            snprintf(foot, sizeof foot, "[UNSAVED] session only");
        break;
    case OC_SCR_HIST_DETAIL:
        title(a, "History");
        if (a->detail >= 0 && (size_t)a->detail < a->ring_n)
            result_text(a, &a->ring[a->detail], true, buf, sizeof buf);
        else
            snprintf(buf, sizeof buf, "Entry no longer available.");
        body_and_actions(a, buf);
        if (a->detail >= 0 && (size_t)a->detail < a->ring_n && a->ring[a->detail].saved)
            snprintf(foot, sizeof foot, "#%llu", (unsigned long long)a->ring[a->detail].store_seq);
        break;
    case OC_SCR_STATUS: {
        const struct oc_app_view *v = &a->view;
        title(a, "Status");
        snprintf(buf, sizeof buf, "Light: %s\nDistance: %s\nStore: %s\nCtrl: %s\nAuto: %s",
                 !v->light_up ? "[FAIL] off" : v->light_valid ? "[OK]" : "[!] stale",
                 !v->distance_up ? "[FAIL] off" : v->distance_valid ? "[OK]" : "[!] stale",
                 v->store == OC_APP_STORE_OK ? "[OK]" : v->store == OC_APP_STORE_FAILED ? "[FAIL]" : "none",
                 d->name, sel_ok(a) ? "available" : a->sel_acked ? "unavailable" : "checking");
        body_and_actions(a, buf);
        break;
    }
    case OC_SCR_MESSAGE:
        title(a, "Notice");
        body_and_actions(a, a->message != nullptr ? a->message : "");
        break;
    default:
        return;
    }
    footer(a, foot);
}

/* ---------- failure, timeouts, input ---------- */

/* Display or input failed: cancel any capture the user can no longer control,
 * then stop drawing and reading input. */
static int fail(struct oc_app *a, int err, bool input)
{
    if (a->pending.kind == OC_APP_CMD_BEGIN)
        a->pending.kind = OC_APP_CMD_NONE;               /* never sent */
    if (a->attempt_active && !cancel_queued(a))
        (void)queue(a, OC_APP_CMD_CANCEL, nullptr, 0);
    else if (a->inflight.kind == OC_APP_CMD_BEGIN)
        a->cancel_after_begin = true;
    if (input)
        a->in_failed = true;
    else
        a->disp_failed = true;
    a->screen = OC_SCR_HEADLESS;
    a->gen++;
    if (input && !a->disp_failed) {                      /* say so once, if the screen works */
        struct oc_disp *d = a->cfg.disp;
        oc_disp_clear(d);
        title(a, "OpenChair");
        (void)oc_disp_wrap(d, 1, (uint8_t)(rows(a) - 1u), "Buttons failed. UI stopped. Sensing continues.",
                           nullptr);
        if (oc_disp_flush(d) != 0)
            a->disp_failed = true;
    }
    return err < 0 ? err : -EIO;
}

static void check_timeout(struct oc_app *a)
{
    if (a->inflight.kind == OC_APP_CMD_NONE || a->now < a->inflight_since ||
        a->now - a->inflight_since < a->cfg.ack_timeout_ns)
        return;
    const struct oc_app_cmd c = a->inflight;
    a->inflight.kind = OC_APP_CMD_NONE;
    a->st.timeouts++;
    switch (c.kind) {
    case OC_APP_CMD_SELECT_CTRL:
        if (c.def == sel(a)) {
            a->sel_acked = true;
            a->sel_rc = -ETIMEDOUT;
        }
        message(a, "No response from the capture system.");
        break;
    case OC_APP_CMD_BEGIN:
        a->cancel_after_begin = false;
        (void)queue(a, OC_APP_CMD_CANCEL, nullptr, 0);    /* it may have started */
        message(a, "No response. Capture cancelled.");
        break;
    case OC_APP_CMD_CANCEL:
        a->attempt_active = false;                        /* a late result stays history only */
        message(a, "No response to cancel.");
        break;
    case OC_APP_CMD_MANUAL:
        a->manual_seq = 0;
        message(a, "No response to lookup.");
        break;
    default:
        break;
    }
}

static void process_input(struct oc_app *a)
{
    struct oc_input *in = a->cfg.in;
    uint8_t b;
    if (in->st.dropped != a->last_dropped) {             /* overflow: the batch is ambiguous */
        a->last_dropped = in->st.dropped;
        while (oc_input_next(in, &b))
            a->st.discarded_overflow++;
        a->notice = "Keys lost, retry";
        return;
    }
    const bool stale = a->gen != a->shown_gen;           /* pressed against an older screen */
    bool discard = stale;
    while (oc_input_next(in, &b)) {
        if (discard) {
            if (stale)
                a->st.discarded_stale++;
            else
                a->st.discarded_transition++;
            continue;
        }
        a->st.events++;
        const uint32_t g = a->gen;
        on_key(a, b);
        if (a->gen != g)
            discard = true;                              /* the rest was meant for the old screen */
    }
}

/* ---------- public API ---------- */

int oc_app_init(struct oc_app *a, const struct oc_app_cfg *cfg)
{
    if (a == nullptr || cfg == nullptr || cfg->defs == nullptr || cfg->disp == nullptr ||
        cfg->in == nullptr || cfg->n_defs == 0 || cfg->n_defs > OC_APP_MAX_DEFS ||
        cfg->disp->cols < OC_APP_MIN_COLS || cfg->disp->rows < OC_APP_MIN_ROWS)
        return -EINVAL;
    int def = -1;
    for (size_t pass = 0; pass < 2 && def < 0; pass++)
        for (size_t i = 0; i < cfg->n_defs && def < 0; i++) {
            const struct oc_ctrl_def *d = &cfg->defs[i];
            const bool vis = !synthetic(d) || cfg->input_origin == OC_ORIGIN_SIMULATED;
            if (vis && (pass == 1 || !synthetic(d)))
                def = (int)i;
        }
    if (def < 0)
        return -EINVAL;
    memset(a, 0, sizeof *a);
    a->cfg = *cfg;
    if (a->cfg.ack_timeout_ns == 0)
        a->cfg.ack_timeout_ns = OC_APP_ACK_TIMEOUT_DEFAULT_NS;
    a->next_seq = 1;
    a->sel_def = def;
    a->detail = -1;
    a->last_dropped = cfg->in->st.dropped;
    set_screen(a, OC_SCR_MAIN);
    (void)queue(a, OC_APP_CMD_SELECT_CTRL, sel(a), 0);
    return 0;
}

int oc_app_history_load(struct oc_app *a, const struct oc_diag_hist_entry *e, size_t n)
{
    if (a == nullptr || (e == nullptr && n != 0) || a->ring_n != 0)
        return -EINVAL;
    for (size_t i = 0; i < n && i < OC_APP_RING; i++)
        a->ring[i] = (struct oc_app_entry){.r = e[i].result, .saved = true, .store_seq = e[i].store_seq};
    a->ring_n = n < OC_APP_RING ? n : OC_APP_RING;
    return 0;
}

bool oc_app_take_cmd(struct oc_app *a, uint64_t now_ns, struct oc_app_cmd *out)
{
    if (a == nullptr || out == nullptr || a->pending.kind == OC_APP_CMD_NONE ||
        a->inflight.kind != OC_APP_CMD_NONE)
        return false;
    a->inflight = a->pending;
    a->pending.kind = OC_APP_CMD_NONE;
    a->inflight_since = now_ns;
    a->st.cmds++;
    *out = a->inflight;
    return true;
}

int oc_app_ack(struct oc_app *a, uint32_t seq, int rc, uint64_t session_id, uint32_t attempt)
{
    if (a == nullptr)
        return -EINVAL;
    if (seq == 0 || a->inflight.kind == OC_APP_CMD_NONE || a->inflight.seq != seq) {
        a->st.acks_ignored++;
        return -ESRCH;
    }
    const struct oc_app_cmd c = a->inflight;
    a->inflight.kind = OC_APP_CMD_NONE;
    switch (c.kind) {
    case OC_APP_CMD_SELECT_CTRL:
        if (c.def != sel(a))
            break;                                       /* superseded selection */
        a->sel_acked = true;
        a->sel_rc = rc;
        if (a->screen == OC_SCR_DIAG_READY && rc != 0)
            set_screen(a, OC_SCR_DIAG_UNAVAIL);
        break;
    case OC_APP_CMD_BEGIN:
        if (rc == 0) {
            a->attempt_active = true;
            a->att_session = session_id;
            a->att_attempt = attempt;
            a->att_t = a->now;
            if (a->cancel_after_begin) {
                a->cancel_after_begin = false;
                (void)queue(a, OC_APP_CMD_CANCEL, nullptr, 0);
            }
        } else {
            a->cancel_after_begin = false;
            message(a, "Capture not started. Try again.");
        }
        break;
    case OC_APP_CMD_CANCEL:
        if (rc != 0 && rc != -EALREADY && rc != -ESTALE)
            message(a, "Cancel failed.");
        break;                                           /* otherwise wait for the result */
    case OC_APP_CMD_MANUAL:
        a->manual_seq = 0;
        if (a->screen == OC_SCR_MANUAL_WAIT)
            message(a, "Lookup failed.");
        break;
    default:
        break;
    }
    return 0;
}

int oc_app_result(struct oc_app *a, const struct oc_app_result_in *res)
{
    if (a == nullptr || res == nullptr)
        return -EINVAL;
    const size_t keep = a->ring_n < OC_APP_RING ? a->ring_n : OC_APP_RING - 1u;
    memmove(&a->ring[1], &a->ring[0], keep * sizeof a->ring[0]);
    a->ring[0] = (struct oc_app_entry){.r = res->r, .saved = res->saved,
                                       .store_seq = res->saved ? res->store_seq : 0};
    a->ring_n = keep + 1u;
    if (a->detail >= 0)
        a->detail++;                                     /* the shown entry moved down */
    const struct oc_diag_result *r = &res->r;
    if (r->method == OC_DIAG_MANUAL && a->inflight.kind == OC_APP_CMD_MANUAL && res->cmd_seq == a->inflight.seq)
        a->inflight.kind = OC_APP_CMD_NONE;              /* the result answers the command */
    const struct oc_ctrl_def *d = sel(a);
    const bool same_ctrl = d != nullptr && r->ctrl_id == d->id && r->table_rev == d->table_rev;
    bool current = false;
    if (r->method == OC_DIAG_MANUAL) {
        current = same_ctrl && res->cmd_seq != 0 && res->cmd_seq == a->manual_seq;
        if (current)
            a->manual_seq = 0;
    } else if (r->method == OC_DIAG_AUTO) {
        current = same_ctrl && a->attempt_active && r->session_id == a->att_session &&
                  r->attempt == a->att_attempt;
        if (current)
            a->attempt_active = false;
    }
    if (!current) {
        a->st.results_not_current++;
        if (a->screen == OC_SCR_HISTORY)
            set_screen(a, OC_SCR_HISTORY);               /* refresh the list */
        return 0;
    }
    a->have_current = true;
    a->current = a->ring[0];
    a->current_t = a->now;
    if (headless(a))
        return 0;
    if (a->screen == OC_SCR_MANUAL_WAIT || a->screen == OC_SCR_DIAG_ACTIVE ||
        a->screen == OC_SCR_DIAG_CANCELLING)
        set_screen(a, OC_SCR_RESULT);
    else if (a->screen == OC_SCR_HISTORY)
        set_screen(a, OC_SCR_HISTORY);
    else
        a->notice = "New result in History.";
    return 0;
}

int oc_app_step(struct oc_app *a, uint64_t now_ns, const struct oc_app_view *v)
{
    if (a == nullptr || v == nullptr)
        return -EINVAL;
    a->now = now_ns;
    a->view = *v;
    check_timeout(a);
    if (headless(a)) {
        /* Nobody can cancel by hand any more: keep asking until it is queued. */
        if (a->attempt_active && !cancel_queued(a))
            (void)queue(a, OC_APP_CMD_CANCEL, nullptr, 0);
        return 0;
    }
    struct oc_input *in = a->cfg.in;
    if (in->failed)
        return fail(a, in->last_err, true);
    (void)oc_input_tick(in, now_ns);                     /* -ERANGE: stale time, nothing settles */
    if (in->failed)
        return fail(a, in->last_err, true);
    process_input(a);
    render(a);
    const int rc = oc_disp_flush(a->cfg.disp);
    if (rc != 0)
        return fail(a, rc, false);
    a->shown_gen = a->gen;
    return 0;
}

bool oc_app_headless(const struct oc_app *a)
{
    return a == nullptr || headless(a);
}
