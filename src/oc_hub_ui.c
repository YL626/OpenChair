/* oc_hub_ui: the UI inside the hub (include/oc_hub_ui.h). */

#define _GNU_SOURCE

#include "oc_hub_ui.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static uint64_t mono_ns(void)
{
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
        return 0;
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t all_rows(const struct oc_disp *d)
{
    return (1u << d->rows) - 1u;
}

/* SCREEN backend: routine (nonblocking) lines only. */
static int screen_flush(void *ctx, const struct oc_disp *d, uint32_t rows)
{
    static const char MAP[OC_DISP_ATTR_COUNT] = {'.', 'I', 'T', 'A'};
    struct oc_hub_ui *u = ctx;
    const unsigned long long f = (unsigned long long)u->frame++;
    for (unsigned r = 0; r < d->rows; r++) {
        if ((rows & (1u << r)) == 0)
            continue;
        char m[OC_DISP_MAX_COLS + 1];
        for (unsigned c = 0; c < d->cols; c++)
            m[c] = d->attr[r][c] < OC_DISP_ATTR_COUNT ? MAP[d->attr[r][c]] : '?';
        m[d->cols] = '\0';
        const int rc = oc_runlog_line(&u->scr, "SCREEN f=%llu r=%02u |%.*s| %s", f, r, (int)d->cols,
                                      d->ch[r], m);
        if (rc == -EAGAIN || rc == -EMSGSIZE) {
            u->st.screen_dropped++;
            u->resync = true;          /* resend the whole screen on a later pass */
            return 0;
        }
        if (rc != 0) {
            u->st.out_err = rc;        /* consumer gone: a display failure */
            return rc;
        }
        u->st.screen_lines++;
    }
    const int rc = oc_runlog_line(&u->scr, "SCREEN_END f=%llu", f);
    if (rc == -EAGAIN || rc == -EMSGSIZE) {
        u->st.screen_dropped++;
        u->resync = true;
        return 0;
    }
    if (rc != 0) {
        u->st.out_err = rc;
        return rc;
    }
    u->st.frames++;
    return 0;
}

static bool is_phys(uint8_t mode)
{
    return mode == OC_HUB_UI_PITFT || mode == OC_HUB_UI_PITFT3;
}

/* Stage 2C: framebuffer backend wrapper (counts frames, records the error). */
static int fb_flush(void *ctx, const struct oc_disp *d, uint32_t rows)
{
    struct oc_hub_ui *u = ctx;
    const int rc = oc_fbdev_flush(u->cfg.fb, d, rows);
    if (rc != 0) {
        u->st.out_err = rc;
        return rc;
    }
    u->frame++;
    u->st.frames++;
    return 0;
}

static int init_phys(struct oc_hub_ui *u, const struct oc_hub_ui_cfg *cfg)
{
    if (cfg->fb == nullptr || cfg->gpio == nullptr || !cfg->fb->active || oc_gpio_btn_fd(cfg->gpio) < 0)
        return -EINVAL;
    const uint8_t want = cfg->mode == OC_HUB_UI_PITFT3 ? OC_INPUT_MASK_3 : OC_INPUT_MASK_4;
    if (cfg->gpio->cfg.present_mask != want)
        return -EINVAL;                /* BACK configured iff the 4-button mode */
    memset(u, 0, sizeof *u);
    u->cfg = *cfg;
    const uint8_t cols = cfg->cols != 0 ? cfg->cols : OC_DISP_DEFAULT_COLS;
    const uint8_t rows = cfg->rows != 0 ? cfg->rows : OC_DISP_DEFAULT_ROWS;
    if ((uint32_t)cols * cfg->fb->cell_w > cfg->fb->L.xres || (uint32_t)rows * cfg->fb->cell_h > cfg->fb->L.yres)
        return -EINVAL;                /* the display was opened for another grid */
    const struct oc_disp_backend be = {.ctx = u, .flush = fb_flush};
    struct oc_input_cfg ic;
    oc_input_cfg_default(&ic, want);   /* physical debounce: OC_INPUT_DEBOUNCE_DEFAULT_NS */
    int rc = oc_disp_init(&u->d, cols, rows, &be);
    if (rc == 0)
        rc = oc_input_init(&u->in, &ic);
    const struct oc_app_cfg ac = {.defs = cfg->defs, .n_defs = cfg->n_defs, .input_origin = cfg->origin,
                                  .disp = &u->d, .in = &u->in};
    if (rc == 0)
        rc = oc_app_init(&u->app, &ac);
    if (rc == 0)
        rc = oc_app_history_load(&u->app, cfg->hist, cfg->n_hist);
    if (rc != 0)
        return rc;
    u->active = true;
    u->in_open = true;
    return 0;
}

/* S10.1: reads and discards pending input, at most `max` bytes. Returns true
 * when the discard is over: the input read empty (EAGAIN), or EOF / a read
 * error, which are not handled here but by the next normal read (a pipe or
 * FIFO keeps reporting EOF and stays poll-ready; a failing descriptor keeps
 * failing). Returns false when the bound was reached first. */
static bool discard_pending(struct oc_hub_ui *u, size_t max)
{
    char buf[OC_HUB_UI_READ_MAX];
    size_t done = 0;
    while (done < max) {
        const size_t want = max - done < sizeof buf ? max - done : sizeof buf;
        const ssize_t n = read(u->cfg.in_fd, buf, want);
        if (n > 0) {
            done += (size_t)n;
            u->st.stale_discarded += (uint64_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR)
            continue;
        return true;                   /* EAGAIN (empty), EOF or an error: stop discarding */
    }
    return false;                      /* bound reached: more may be pending */
}

int oc_hub_ui_init(struct oc_hub_ui *u, const struct oc_hub_ui_cfg *cfg)
{
    if (u != nullptr && cfg != nullptr && is_phys(cfg->mode)) {
        if (cfg->ops.bind == nullptr || cfg->ops.begin == nullptr || cfg->ops.cancel == nullptr ||
            cfg->ops.attempt == nullptr || cfg->ops.report == nullptr)
            return -EINVAL;
        return init_phys(u, cfg);
    }
    if (u == nullptr || cfg == nullptr || cfg->screen_fd < 0 || cfg->in_fd < 0 || cfg->screen_fd == cfg->in_fd ||
        (cfg->mode != OC_HUB_UI_CLI && cfg->mode != OC_HUB_UI_CLI3) || cfg->ops.bind == nullptr ||
        cfg->ops.begin == nullptr || cfg->ops.cancel == nullptr || cfg->ops.attempt == nullptr ||
        cfg->ops.report == nullptr)
        return -EINVAL;
    const int ifl = fcntl(cfg->in_fd, F_GETFL);
    if (ifl < 0)
        return -errno;
    memset(u, 0, sizeof *u);
    u->cfg = *cfg;
    const uint8_t cols = cfg->cols != 0 ? cfg->cols : OC_DISP_DEFAULT_COLS;
    const uint8_t rows = cfg->rows != 0 ? cfg->rows : OC_DISP_DEFAULT_ROWS;
    const struct oc_disp_backend be = {.ctx = u, .flush = screen_flush};
    struct oc_input_cfg ic;
    oc_input_cfg_default(&ic, cfg->mode == OC_HUB_UI_CLI3 ? OC_INPUT_MASK_3 : OC_INPUT_MASK_4);
    ic.debounce_ns = OC_HUB_UI_DEBOUNCE_NS;
    int rc = oc_disp_init(&u->d, cols, rows, &be);
    if (rc == 0)
        rc = oc_input_init(&u->in, &ic);
    const struct oc_app_cfg ac = {.defs = cfg->defs, .n_defs = cfg->n_defs, .input_origin = cfg->origin,
                                  .disp = &u->d, .in = &u->in};
    if (rc == 0)
        rc = oc_app_init(&u->app, &ac);
    if (rc == 0)
        rc = oc_app_history_load(&u->app, cfg->hist, cfg->n_hist);
    if (rc != 0)
        return rc;
    rc = oc_runlog_init(&u->scr, cfg->screen_fd);   /* sets O_NONBLOCK, keeps the old flags */
    if (rc != 0)
        return rc;
    const int sfl = fcntl(cfg->screen_fd, F_GETFL);
    if (sfl < 0 || (sfl & O_NONBLOCK) == 0) {
        oc_runlog_restore(&u->scr);
        return -EINVAL;                /* SCREEN output could block the hub */
    }
    if ((ifl & O_NONBLOCK) == 0 && fcntl(cfg->in_fd, F_SETFL, ifl | O_NONBLOCK) != 0) {
        const int e = -errno;
        oc_runlog_restore(&u->scr);
        return e;
    }
    u->in_flags_orig = ifl;
    u->active = true;
    u->in_open = true;
    /* Input typed before this UI existed (e.g. while a previous hub was down)
     * was pressed against no screen of ours: discard it, bounded. */
    u->discarding = !discard_pending(u, OC_HUB_UI_DISCARD_MAX);
    u->st.discard_capped = u->discarding;
    return 0;
}

int oc_hub_ui_in_fd(const struct oc_hub_ui *u)
{
    if (u == nullptr || !u->in_open || oc_app_headless(&u->app))
        return -1;
    return is_phys(u->cfg.mode) ? oc_gpio_btn_fd(u->cfg.gpio) : u->cfg.in_fd;
}

uint64_t oc_hub_ui_next_ns(const struct oc_hub_ui *u, uint64_t now_ns)
{
    if (u == nullptr)
        return UINT64_MAX;
    const bool work = !oc_app_headless(&u->app) || u->discarding || u->app.pending.kind != OC_APP_CMD_NONE ||
                      u->app.inflight.kind != OC_APP_CMD_NONE;
    if (!work)
        return UINT64_MAX;
    uint64_t dl = now_ns + OC_HUB_UI_REFRESH_NS;
    if (is_phys(u->cfg.mode) && !oc_app_headless(&u->app)) {
        const uint64_t s = oc_input_settle_deadline(&u->in);   /* a press must not wait for the refresh tick */
        if (s < dl)
            dl = s;
    }
    return dl;
}

static void key(struct oc_hub_ui *u, char ch)
{
    int b;
    switch (ch) {
    case 'u': case 'k': b = OC_BTN_UP; break;
    case 'd': case 'j': b = OC_BTN_DOWN; break;
    case 'b': case 'h': b = OC_BTN_BACK; break;
    case 'e': case 'l': b = OC_BTN_ENTER; break;
    case ' ': case '\n': case '\r': case '\t': return;
    default: b = -1; break;
    }
    if (b >= 0 && oc_input_inject(&u->in, (uint8_t)b) == 0)
        u->st.keys++;
    else
        u->st.keys_ignored++;
}

static void read_keys(struct oc_hub_ui *u)
{
    if (!u->in_open)
        return;
    char buf[OC_HUB_UI_READ_MAX];
    const ssize_t n = read(u->cfg.in_fd, buf, sizeof buf);
    if (n > 0) {
        for (ssize_t i = 0; i < n; i++)
            key(u, buf[i]);
        return;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        return;
    /* EOF or an error: the interaction path is gone. */
    if (n == 0)
        u->st.in_eof = true;
    else
        u->st.in_err = -errno;
    u->in_open = false;
    oc_input_fault(&u->in, n == 0 ? -ENODATA : u->st.in_err);
}

/* Stage 2C: one bounded GPIO pass; an error is an input failure. */
static void read_buttons(struct oc_hub_ui *u, uint64_t now)
{
    if (!u->in_open || u->in.failed)
        return;
    const int rc = oc_gpio_btn_service(u->cfg.gpio, &u->in, now);
    if (rc == 0)
        return;
    u->st.in_err = rc;
    u->in_open = false;
    oc_input_fault(&u->in, rc);
}

static void exec(struct oc_hub_ui *u, const struct oc_app_cmd *c, uint64_t now)
{
    const struct oc_hub_ui_ops *o = &u->cfg.ops;
    u->st.cmds++;
    switch (c->kind) {
    case OC_APP_CMD_SELECT_CTRL:
        (void)oc_app_ack(&u->app, c->seq, o->bind(o->ctx, c->def), 0, 0);
        break;
    case OC_APP_CMD_BEGIN: {
        uint32_t att = 0;
        const int rc = o->begin(o->ctx, now, &att);
        (void)oc_app_ack(&u->app, c->seq, rc, u->cfg.session_id, att);
        break;
    }
    case OC_APP_CMD_CANCEL: {
        int rc;
        if (c->attempt != 0 && c->attempt != o->attempt(o->ctx))
            rc = -ESTALE;              /* never cancel a newer attempt */
        else
            rc = o->cancel(o->ctx, now);
        (void)oc_app_ack(&u->app, c->seq, rc, 0, 0);
        break;
    }
    case OC_APP_CMD_MANUAL: {
        struct oc_diag_result r;
        const int rc = c->def != nullptr && c->code_index < c->def->n_codes
                           ? oc_diag_manual(c->def, c->def->codes[c->code_index].code_id, now, &r)
                           : -EINVAL;
        if (rc != 0) {
            (void)oc_app_ack(&u->app, c->seq, rc, 0, 0);
            break;
        }
        uint64_t seq = 0;
        const bool saved = o->report(o->ctx, &r, &seq);
        const struct oc_app_result_in in = {.r = r, .cmd_seq = c->seq, .saved = saved, .store_seq = seq};
        (void)oc_app_result(&u->app, &in);
        break;
    }
    default:
        break;
    }
}

static void run_cmds(struct oc_hub_ui *u, uint64_t now)
{
    struct oc_app_cmd c;
    for (unsigned k = 0; k < 4 && oc_app_take_cmd(&u->app, now, &c); k++)
        exec(u, &c, now);
}

int oc_hub_ui_service(struct oc_hub_ui *u, uint64_t now_ns, const struct oc_app_view *v, bool in_ready)
{
    if (u == nullptr || v == nullptr)
        return -EINVAL;
    const uint64_t t0 = mono_ns();
    if (is_phys(u->cfg.mode)) {
        if (!oc_app_headless(&u->app))
            read_buttons(u, now_ns);   /* every pass: values are sampled, edges drained */
    } else if (u->discarding && u->in_open)   /* without a readiness hint too: the end is EAGAIN */
        u->discarding = !discard_pending(u, OC_HUB_UI_DISCARD_PASS);
    else if (in_ready)
        read_keys(u);
    run_cmds(u, now_ns);
    const int rc = oc_app_step(&u->app, now_ns, v);
    if (u->resync && !oc_app_headless(&u->app) && now_ns >= u->next_resync_ns) {
        u->d.dirty = all_rows(&u->d);    /* resend everything on a later pass */
        u->resync = false;
        u->next_resync_ns = now_ns + OC_HUB_UI_REFRESH_NS;
        u->st.resyncs++;
    }
    run_cmds(u, now_ns);              /* e.g. the CANCEL a UI failure just queued */
    const uint64_t dt = mono_ns() - t0;
    u->st.passes++;
    u->st.svc_ns_sum += dt;
    if (dt > u->st.svc_ns_max)
        u->st.svc_ns_max = dt;
    const unsigned b = dt < 100000u ? 0 : dt < 1000000u ? 1 : dt < 10000000u ? 2 : dt < 100000000u ? 3 : 4;
    u->st.svc_hist[b]++;
    if (rc < 0 && !u->fail_reported) {
        u->fail_reported = true;
        return rc;
    }
    return 0;
}

void oc_hub_ui_result(struct oc_hub_ui *u, const struct oc_diag_result *r, bool saved, uint64_t store_seq)
{
    if (u == nullptr || r == nullptr)
        return;
    const struct oc_app_result_in in = {.r = *r, .saved = saved, .store_seq = store_seq};
    (void)oc_app_result(&u->app, &in);
}

void oc_hub_ui_close(struct oc_hub_ui *u)
{
    if (u == nullptr || !u->active)
        return;
    if (is_phys(u->cfg.mode)) {        /* fb and gpio belong to the caller */
        u->active = false;
        u->in_open = false;
        return;
    }
    (void)fcntl(u->cfg.in_fd, F_SETFL, u->in_flags_orig);   /* best effort, as oc_runlog_restore */
    oc_runlog_restore(&u->scr);
    u->active = false;
    u->in_open = false;
}
