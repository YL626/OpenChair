#define _GNU_SOURCE

#include "oc_role_hub.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

#include "oc_backoff.h"
#include "oc_capture.h"
#include "oc_clock.h"
#include "oc_diag_store.h"
#include "oc_dsess.h"
#include "oc_fusion.h"
#include "oc_hub.h"
#include "oc_hub_ui.h"
#include "oc_lathist.h"
#include "oc_role_ctl.h"
#include "oc_runlog.h"
#include "oc_sim_source.h"

#define MS_NS 1000000ull
#define FUSION_TICK_MS 50u   /* oc_fusion deadlines are checked at least this often */

/* S7.2: --fusion-test-begin-ms uses the registry's SYNTHETIC TEST definition
 * (oc_ctrl.c), never a copy here, so the capture profile and the lookup table
 * are one (id, table_rev). It is not controller documentation; oc_dsess
 * refuses it for anything but SIMULATED input. The SIMULATED flash generator
 * (oc_sim_source) must sit well inside its bands (checked at start-up). */
#define DIAG_HISTORY_LINES 8u
#define STORE_TICK_MS 100u   /* oc_store_tick at least this often */

static bool inside(uint64_t v, uint64_t lo, uint64_t hi)
{
    const uint64_t margin = 60 * MS_NS;   /* conservative edge bounds at 20 ms sampling */
    return v > lo + margin && v + margin < hi;
}

static bool generator_fits(const struct oc_flash_profile *p)
{
    return inside(OC_SIM_FLASH_ON_NS, p->on_min_ns, p->on_max_ns) &&
           inside(OC_SIM_FLASH_GAP_NS, p->gap_min_ns, p->gap_max_ns) &&
           inside(OC_SIM_FLASH_GROUP_GAP_NS, p->group_gap_min_ns, p->group_gap_max_ns) &&
           inside(OC_SIM_FLASH_CYCLE_GAP_NS, p->cycle_gap_min_ns, p->cycle_gap_max_ns);
}

/* Per-source callback-side checks. Independent of the hub's own tracker: they
 * count what the sample callback actually saw. */
struct src_acc {
    uint64_t cb_samples;        /* on_sample calls */
    uint64_t check_fail;        /* origin / timestamp sanity failures */
    uint64_t origin_bad;        /* origin != the session's input mode */
};

/* S10.3 (#39): sample-to-hub latency (hub_rx_ns - sample t_mono_ns, both
 * CLOCK_MONOTONIC) of every delivered sample, one interval histogram per
 * source. An interval holds ONE (instance, generation); it is reported and
 * reset at each periodic STAT tick, when the identity changes, and at orderly
 * exit, as one SAMPLAT line plus SAMPLATB bucket lines (oc_lathist sparse
 * form). iv counts reported intervals per source over the process lifetime,
 * so a dropped routine line shows as an iv gap (and in log_dropped). Fixed
 * memory; one bucket increment per sample; no per-sample output. */
struct lat_acc {
    struct oc_lathist h;
    uint32_t inst, gen;
    uint64_t iv;                /* intervals reported so far */
    uint64_t first_rx_ns, last_rx_ns;
};

struct hub_run {
    uint8_t origin;             /* enum oc_origin every sample must carry (from --input) */
    bool cap_store_open;        /* S4.5D: this process opened and recovered the BOUNDED CAPTURE's store
                                 * and it is still open (STORE_OK evidence); cleared when the capture
                                 * closes it (R1). The persistent store's state is separate (store,
                                 * store_errno below); one hub has at most one of the two (the parser
                                 * makes --capture-dir and --store-dir mutually exclusive). */
    const char *origin_name;
    struct oc_runlog log;
    struct src_acc acc[OC_SOURCE_DISTANCE + 1];
    struct lat_acc lat[OC_SOURCE_DISTANCE + 1];   /* S10.3 */
    uint64_t backoffs;          /* accept-error backoffs entered */
    uint64_t iter;              /* main-loop iterations */
    struct oc_capture *cap;     /* M3-A capture, or NULL */
    bool cap_reported;          /* final CAPRESULT lines emitted */
    bool store_fail_reported;
    int cap_report_rc;          /* nonzero if a critical capture report was not delivered */
    /* S4 supervised mode (oc_role_ctl.h); ctl.enabled is false otherwise */
    struct oc_role_ctl ctl;
    struct oc_clock *clk;
    struct oc_hub *hub;         /* for the AUTHORIZE handler (never called from a hub callback) */
    uint64_t session_id;
    uint64_t lost[OC_SOURCE_DISTANCE + 1];   /* sequence gaps summed over every instance */
    bool last_ok[OC_SOURCE_DISTANCE + 1];    /* latest accepted sample on the connection was OK */
    /* S4.5D: VALID heartbeat bits: latest accepted sample OK AND passed the checks, and when */
    bool last_good[OC_SOURCE_DISTANCE + 1];
    uint64_t good_ns[OC_SOURCE_DISTANCE + 1];
    /* S6.2: position-gated capture (oc_fusion), only with --fusion-test-begin-ms */
    bool fus_on;
    struct oc_dsess ds;         /* S7.2: owns the oc_fusion, bound to one controller definition */
    uint32_t fus_attempts_left; /* test attempts still to begin */
    uint64_t fus_begin_delay_ns;
    uint64_t fus_last_now;      /* last processing time given to oc_fusion (CLOCK_MONOTONIC) */
    uint64_t fus_clock_held;    /* calls that reused fus_last_now: clock unreadable or earlier */
    uint64_t fus_errors;        /* nonzero oc_fusion returns (should stay 0) */
    uint64_t fus_begin_at;      /* pending test trigger, 0 = none */
    uint64_t fus_next_tick;
    uint8_t fus_seen_state;     /* last state reported in a FUSION line */
    bool fus_reported;          /* FUSRESULT emitted for the current attempt */
    int fus_report_rc;          /* nonzero if a CRITICAL FUSRESULT/DIAGRESULT was not delivered */
    /* S7.2: hub-owned result store (--store-dir); NULL without it or if it could not open */
    struct oc_store *store;
    int store_errno;            /* Stage 2A A2: the persistent store's first failure (failed open of a
                                 * requested store, FAILED during the run, or a failed close), latched;
                                 * 0 if none. Survives the store's close for the final heartbeat. */
    uint64_t store_next_tick;
    bool store_fail_noted;
    bool store_cap_noted;       /* Stage 2B: STORE_CAPACITY warned (once per hub instance) */
    uint64_t diag_saved, diag_unsaved;
    uint64_t diag_quota;        /* Stage 2B: results refused with -EDQUOT (evidence cap; store still OK) */
    uint64_t append_ns_last, append_ns_max;   /* forced-sync oc_diag_append (host measurement) */
    /* S9.2: user interface (--ui); fus_on then means "a session is bound" */
    bool ui_on;
    struct oc_hub_ui ui;
    int ui_in_fd, ui_out_fd;    /* S10.1: dedicated endpoints this process opened and owns, -1 none */
    struct oc_fbdev ui_fb;      /* Stage 2C: physical display, owned (closed by ui_close_endpoints) */
    struct oc_gpio_btn ui_gpio; /* Stage 2C: physical buttons, owned; fd -1 none */
    const struct oc_role_opts *opts;
    struct oc_diag_hist_entry hist[OC_APP_RING];   /* start-up readback, newest first */
    size_t n_hist;
    uint64_t hist_scan_ns;
};

static struct oc_fusion *FUS(struct hub_run *h)
{
    return oc_dsess_fusion(&h->ds);
}

/* Processing time for oc_fusion: the actual CLOCK_MONOTONIC reading, held at the
 * previous value only if it would go backwards (the hub reuses an old stamp when
 * the clock cannot be read), because oc_fusion rejects a decreasing `now`. */
static uint64_t fus_time(struct hub_run *h, uint64_t t)
{
    if (t < h->fus_last_now) {
        h->fus_clock_held++;
        t = h->fus_last_now;
    }
    h->fus_last_now = t;
    return t;
}

static uint64_t ev_now(struct hub_run *h)
{
    uint64_t t = 0;
    if (h->clk != nullptr)
        (void)h->clk->now_ns(h->clk->ctx, &t);
    return t;
}

static const char *src_name(unsigned s)
{
    return s == OC_SOURCE_LIGHT ? "light" : s == OC_SOURCE_DISTANCE ? "distance" : "unknown";
}

static const char *state_name(enum oc_hub_src_state s)
{
    switch (s) {
    case OC_HUB_SRC_UNAUTHORIZED: return "UNAUTHORIZED";
    case OC_HUB_SRC_AWAITING: return "AWAITING";
    case OC_HUB_SRC_ACTIVE: return "ACTIVE";
    case OC_HUB_SRC_DISCONNECTED: return "DISCONNECTED";
    }
    return "?";
}

static const char *close_name(enum oc_hub_close_reason r)
{
    static const char *const N[] = {"?", "EOF", "RESET", "BYE", "ABUSE", "VERSION",
                                    "SUPERSEDED", "SHUTDOWN", "ERROR", "PRE_HELLO",
                                    "BAD_HELLO", "ACK_FAILED", "SHED"};
    return (unsigned)r < sizeof N / sizeof N[0] ? N[r] : "?";
}

static void pct_str(const struct oc_lathist *l, uint64_t num, uint64_t den, char *out, size_t cap)
{
    uint64_t v = 0;
    const int rc = oc_lathist_quantile_us(l, num, den, &v);
    if (rc == 0)
        snprintf(out, cap, "%llu", (unsigned long long)v);
    else
        snprintf(out, cap, "%s", rc == -ERANGE ? "over" : "-");
}

/* Reports and resets one source's latency interval (no-op when empty).
 * Routine lines: a full pipe drops them (counted in log_dropped); the parser
 * detects that from iv and parts. */
static void lat_flush(struct hub_run *h, unsigned src, const char *why)
{
    struct lat_acc *a = &h->lat[src];
    if (a->h.n == 0)
        return;
    enum { PAYLOAD = 340 };
    static_assert(PAYLOAD + 130 < OC_RUNLOG_MAX, "SAMPLATB line must fit the runlog bound");
    char b[PAYLOAD];
    unsigned parts = 0;
    for (unsigned pos = 0; pos < OC_LATHIST_BUCKETS;) {
        if (oc_lathist_format_sparse(&a->h, &pos, b, sizeof b) < 0)
            break;
        if (b[0] != '\0')
            parts++;
    }
    a->iv++;
    char p50[24], p95[24], p99[24];
    pct_str(&a->h, 50, 100, p50, sizeof p50);
    pct_str(&a->h, 95, 100, p95, sizeof p95);
    pct_str(&a->h, 99, 100, p99, sizeof p99);
    const bool ranked = a->h.n > a->h.neg;
    (void)oc_runlog_line(&h->log,
                         "SAMPLAT src=%s inst=%u gen=%u iv=%llu why=%s first_rx_us=%llu last_rx_us=%llu "
                         "n=%llu neg=%llu over=%llu min_us=%llu p50_us=%s p95_us=%s p99_us=%s max_us=%llu "
                         "sum_us=%llu parts=%u hub_inst=%u",
                         src_name(src), a->inst, a->gen, (unsigned long long)a->iv, why,
                         (unsigned long long)(a->first_rx_ns / 1000u), (unsigned long long)(a->last_rx_ns / 1000u),
                         (unsigned long long)a->h.n, (unsigned long long)a->h.neg,
                         (unsigned long long)a->h.over, (unsigned long long)(ranked ? a->h.min_us : 0), p50,
                         p95, p99, (unsigned long long)a->h.max_us, (unsigned long long)a->h.sum_us, parts,
                         h->opts->instance);
    unsigned k = 0;
    for (unsigned pos = 0; pos < OC_LATHIST_BUCKETS;) {
        if (oc_lathist_format_sparse(&a->h, &pos, b, sizeof b) < 0 || b[0] == '\0')
            break;
        (void)oc_runlog_line(&h->log, "SAMPLATB src=%s inst=%u gen=%u iv=%llu hub_inst=%u part=%u/%u b=%s",
                             src_name(src), a->inst, a->gen, (unsigned long long)a->iv, h->opts->instance, ++k,
                             parts, b);
    }
    oc_lathist_reset(&a->h);
}

static void lat_record(struct hub_run *h, const struct oc_hub_sample_info *i)
{
    struct lat_acc *a = &h->lat[i->source];
    if (a->h.n > 0 && (a->inst != i->instance || a->gen != i->generation))
        lat_flush(h, i->source, "identity");
    if (a->h.n == 0) {
        a->inst = i->instance;
        a->gen = i->generation;
        a->first_rx_ns = i->hub_rx_ns;
    }
    a->last_rx_ns = i->hub_rx_ns;
    oc_lathist_add_ns(&a->h, i->sample->t_mono_ns, i->hub_rx_ns);
}

static void on_sample(void *ctx, const struct oc_hub_sample_info *i)
{
    struct hub_run *h = ctx;
    if (h->cap != nullptr)
        oc_capture_on_sample(h->cap, i);       /* persists inside the window; times itself */
    if (i->source > OC_SOURCE_DISTANCE || i->source == 0)
        return;
    struct src_acc *a = &h->acc[i->source];
    a->cb_samples++;
    lat_record(h, i);
    bool bad = false;
    if (i->origin != h->origin || i->sample->origin != h->origin) {
        a->origin_bad++;
        bad = true;
    }
    if (i->sample->t_mono_ns > i->hub_rx_ns ||
        i->hub_rx_ns - i->sample->t_mono_ns > OC_HUB_ROLE_MAX_SAMPLE_AGE_NS)
        bad = true;
    if (bad)
        a->check_fail++;
    if (!i->first_of_instance)
        h->lost[i->source] += i->gap;        /* a first sample's gap is the unobserved prefix */
    if (h->ctl.enabled) {
        /* Pipeline evidence (FIRST_SAMPLE) and sensor evidence (SOURCE_VALID) are separate. */
        const uint8_t stv = i->sample->status;
        if (i->first_on_connection) {
            (void)oc_role_ctl_event(&h->ctl, i->hub_rx_ns, OC_CTL_EV_FIRST_SAMPLE, 0,
                                    (uint64_t)i->source | ((uint64_t)stv << 8), i->instance);
            h->last_ok[i->source] = false;
        }
        if (stv == OC_ST_OK && !h->last_ok[i->source])
            (void)oc_role_ctl_event(&h->ctl, i->hub_rx_ns, OC_CTL_EV_SOURCE_VALID, 0, i->source,
                                    i->instance);
        h->last_ok[i->source] = stv == OC_ST_OK;
    }
    h->last_good[i->source] = i->sample->status == OC_ST_OK && !bad;   /* hub-side validity evidence */
    if (h->last_good[i->source])
        h->good_ns[i->source] = i->hub_rx_ns;
    /* S6.2: the accepted sample as delivered (generation time t_mono_ns, identity,
     * gap, ts_backwards) with the hub's receive time as processing time. */
    if (h->fus_on && oc_fusion_on_sample(FUS(h), i, fus_time(h, i->hub_rx_ns)) != 0)
        h->fus_errors++;
}

static void on_event(void *ctx, const struct oc_hub_event *e)
{
    struct hub_run *h = ctx;
    if (h->cap != nullptr)
        oc_capture_on_event(h->cap, e);
    if (h->fus_on) {
        uint64_t t = 0;
        if (h->clk == nullptr || h->clk->now_ns(h->clk->ctx, &t) != 0)
            t = 0;                                   /* held below; the event is never dropped */
        if (oc_fusion_on_event(FUS(h), e, fus_time(h, t)) != 0)
            h->fus_errors++;
    }
    switch (e->kind) {
    case OC_HUB_EV_SOURCE_UP:
        (void)oc_runlog_line(&h->log, "EVENT ev=SOURCE_UP src=%s inst=%u gen=%u reconnect=%d reset=%d",
                             src_name(e->source), e->instance, e->generation, e->reconnect, e->reset);
        (void)oc_role_ctl_event(&h->ctl, ev_now(h), OC_CTL_EV_SOURCE_UP, 0, e->source, e->instance);
        break;
    case OC_HUB_EV_SOURCE_DOWN:
        if (e->source >= OC_SOURCE_LIGHT && e->source <= OC_SOURCE_DISTANCE)
            h->last_good[e->source] = false;   /* validity belongs to the closed connection */
        (void)oc_runlog_line(&h->log, "EVENT ev=SOURCE_DOWN src=%s inst=%u gen=%u reason=%s",
                             src_name(e->source), e->instance, e->generation, close_name(e->reason));
        (void)oc_role_ctl_event(&h->ctl, ev_now(h), OC_CTL_EV_SOURCE_DOWN, 0,
                                (uint64_t)e->source | ((uint64_t)e->reason << 8), e->instance);
        break;
    case OC_HUB_EV_CONN_REJECTED:
        (void)oc_runlog_line(&h->log, "EVENT ev=CONN_REJECTED src=%s reject=%u",
                             src_name(e->source), e->reject);
        break;
    case OC_HUB_EV_CONN_CLOSED:
        (void)oc_runlog_line(&h->log, "EVENT ev=CONN_CLOSED reason=%s", close_name(e->reason));
        break;
    case OC_HUB_EV_HELLO_TIMEOUT:
        (void)oc_runlog_line(&h->log, "EVENT ev=HELLO_TIMEOUT");
        break;
    case OC_HUB_EV_DEGRADED_CHANGED:
        (void)oc_runlog_line(&h->log, "EVENT ev=DEGRADED_CHANGED degraded=%d", e->degraded);
        break;
    }
}

static int fmt_src(struct hub_run *h, const struct oc_hub *hub, unsigned src, bool critical)
{
    struct oc_hub_source_status st;
    int rc = oc_hub_source_status(hub, (uint8_t)src, &st);
    if (rc != 0)
        return rc;
    uint64_t other = 0;
    for (unsigned k = 0; k <= OC_ST_IO_ERR; k++)
        if (k != OC_ST_OK)
            other += st.status_count[k];
    const struct src_acc *a = &h->acc[src];
    const char *fmt =
        "SRC src=%s state=%s avail=%d authorized=%d inst=%u gen=%u accepted=%llu lost=%llu "
        "unobs=%llu dup=%llu regr=%llu ts_back=%llu last_seq=%u st_ok=%llu st_other=%llu "
        "ident_mismatch=%llu conns=%llu reconn=%llu resets=%llu cb_samples=%llu "
        "check_fail=%llu origin_bad=%llu hub_inst=%u";
#define SRC_ARGS                                                                              \
    src_name(src), state_name(st.state), st.available, st.authorized, st.instance,           \
        st.generation, (unsigned long long)st.seq.accepted, (unsigned long long)st.seq.lost, \
        (unsigned long long)st.seq.unobserved_prefix, (unsigned long long)st.seq.duplicates, \
        (unsigned long long)st.seq.regressions, (unsigned long long)st.seq.ts_backwards,     \
        st.seq.last, (unsigned long long)st.status_count[OC_ST_OK], (unsigned long long)other, \
        (unsigned long long)st.identity_mismatches, (unsigned long long)st.connections,      \
        (unsigned long long)st.reconnects, (unsigned long long)st.resets,                    \
        (unsigned long long)a->cb_samples, (unsigned long long)a->check_fail,                \
        (unsigned long long)a->origin_bad, h->opts->instance
    if (critical)
        return oc_runlog_critical(&h->log, OC_HUB_ROLE_CRITICAL_MS, fmt, SRC_ARGS);
    (void)oc_runlog_line(&h->log, fmt, SRC_ARGS);
#undef SRC_ARGS
    return 0;
}

static void fmt_hub_stat(struct hub_run *h, const struct oc_hub *hub, const char *tag)
{
    struct oc_hub_stats s;
    oc_hub_stats(hub, &s);
    (void)oc_runlog_line(
        &h->log,
        "%s role=hub origin=%s degraded=%d iter=%llu accept_errors=%llu backoffs=%llu "
        "conns_accepted=%llu shed=%llu hello_timeouts=%llu datagrams=%llu malformed=%llu "
        "abusive_closes=%llu log_dropped=%llu",
        tag, h->origin_name, oc_hub_degraded(hub), (unsigned long long)h->iter, (unsigned long long)s.accept_errors,
        (unsigned long long)h->backoffs, (unsigned long long)s.conns_accepted,
        (unsigned long long)s.shed, (unsigned long long)s.hello_timeouts,
        (unsigned long long)s.datagrams, (unsigned long long)s.malformed,
        (unsigned long long)s.abusive_closes, (unsigned long long)h->log.dropped);
}

static void emit_capture_progress(struct hub_run *h);
static void emit_fusion_status(struct hub_run *h);

static void ui_stat(struct hub_run *h, const char *tag);

static void emit_periodic(struct hub_run *h, const struct oc_hub *hub)
{
    fmt_hub_stat(h, hub, "STAT");
    (void)fmt_src(h, hub, OC_SOURCE_LIGHT, false);
    (void)fmt_src(h, hub, OC_SOURCE_DISTANCE, false);
    lat_flush(h, OC_SOURCE_LIGHT, "period");
    lat_flush(h, OC_SOURCE_DISTANCE, "period");
    emit_capture_progress(h);
    emit_fusion_status(h);
    ui_stat(h, "STAT");
}


/* ---------- capture reporting (M3-A) ---------- */

static const char *cap_state_name(enum oc_capture_state s)
{
    switch (s) {
    case OC_CAP_ARMED: return "ARMED";
    case OC_CAP_RUNNING: return "RUNNING";
    case OC_CAP_ENDED: return "ENDED";
    case OC_CAP_DONE: return "DONE";
    }
    return "?";
}

static unsigned long long us(uint64_t ns)
{
    return (unsigned long long)(ns / 1000u);
}

/* Routine progress line while a capture exists and its store is open. */
static void emit_capture_progress(struct hub_run *h)
{
    if (h->cap == nullptr || oc_capture_state(h->cap) == OC_CAP_DONE)
        return;
    struct oc_store_status s;
    memset(&s, 0, sizeof s);
    const bool have = oc_capture_store_status(h->cap, &s) == 0;
    const struct oc_capture_src *L = oc_capture_src(h->cap, OC_SOURCE_LIGHT);
    const struct oc_capture_src *D = oc_capture_src(h->cap, OC_SOURCE_DISTANCE);
    const struct oc_capture_result *r = oc_capture_result(h->cap);
    char fl[160];
    oc_capture_flags_str(oc_capture_flags(h->cap), fl, sizeof fl);
    const struct oc_store_stream_status *t = &s.stream[OC_STREAM_TRACE];
    (void)oc_runlog_line(
        &h->log,
        "CAPTURE state=%s flags=%s origin=%s have_seq=%d first_store_seq=%llu last_store_seq=%llu "
        "appended=%llu store=%s buffered=%llu written=%llu durable=%llu uncertain=%llu has_durable=%d "
        "durable_seq=%llu l_acc=%llu l_ok=%llu l_fail=%llu l_ns=%llu d_acc=%llu d_ok=%llu d_fail=%llu "
        "d_ns=%llu tick_fail=%llu",
        cap_state_name(oc_capture_state(h->cap)), fl, h->origin_name, r->have_store_seq,
        (unsigned long long)r->first_store_seq, (unsigned long long)r->last_store_seq,
        (unsigned long long)r->records_appended, have ? (s.state == OC_STORE_OK ? "OK" : "FAILED") : "CLOSED",
        (unsigned long long)t->buffered, (unsigned long long)t->written, (unsigned long long)t->durable,
        (unsigned long long)t->uncertain, t->has_durable, (unsigned long long)t->durable_seq,
        (unsigned long long)L->accepted_window, (unsigned long long)L->append_ok,
        (unsigned long long)L->append_fail, (unsigned long long)L->accepted_not_stored,
        (unsigned long long)D->accepted_window, (unsigned long long)D->append_ok,
        (unsigned long long)D->append_fail, (unsigned long long)D->accepted_not_stored,
        (unsigned long long)r->tick_fail);
}

#define CRIT(h, ...)                                                                      \
    do {                                                                                  \
        int crc_ = oc_runlog_critical(&(h)->log, OC_HUB_ROLE_CRITICAL_MS, __VA_ARGS__);   \
        if (crc_ != 0 && (h)->cap_report_rc == 0)                                         \
            (h)->cap_report_rc = crc_;                                                    \
    } while (0)

static void report_rb(struct hub_run *h, const char *name, const struct oc_cap_rb *rb)
{
    CRIT(h,
         "CAPRB pass=%s done=%d rc=%d records=%llu decode_err=%llu foreign=%llu order_err=%llu "
         "contiguous=%d first_seen=%llu last_seen=%llu l_samples=%llu l_prov=%d d_samples=%llu d_prov=%d",
         name, rb->done, rb->rc, (unsigned long long)rb->records, (unsigned long long)rb->decode_errors,
         (unsigned long long)rb->foreign_records, (unsigned long long)rb->order_errors,
         rb->store_seq_contiguous, (unsigned long long)rb->first_store_seq_seen,
         (unsigned long long)rb->last_store_seq_seen,
         (unsigned long long)rb->src[OC_SOURCE_LIGHT].samples, rb->src[OC_SOURCE_LIGHT].provenance_ok,
         (unsigned long long)rb->src[OC_SOURCE_DISTANCE].samples, rb->src[OC_SOURCE_DISTANCE].provenance_ok);
}

static void lat_line(struct hub_run *h, const char *what, const struct oc_lat *l)
{
    CRIT(h, "CAPLAT what=%s n=%llu max_us=%llu total_us=%llu gt1ms=%llu gt10ms=%llu gt100ms=%llu", what,
         (unsigned long long)l->n, us(l->max_ns), us(l->total_ns), (unsigned long long)l->over_1ms,
         (unsigned long long)l->over_10ms, (unsigned long long)l->over_100ms);
}

static void note_store_failure(struct hub_run *h);

/* Storage health has two separately owned sources; the parser makes them
 * mutually exclusive (one store per hub), but each keeps its own predicate:
 *  - the bounded M3-A capture's store (--capture-dir), owned by h->cap
 *    (R1, #50: latched failure, failed open, close, reopen, read-back);
 *  - the persistent diagnostic-result store (--store-dir, S7.2), owned by
 *    h->store: its oc_store state is FAILED.
 * Each returns 0 or a positive errno. */
static int cap_store_fault(const struct hub_run *h)
{
    return h->cap != nullptr ? oc_capture_storage_fault(h->cap) : 0;
}

static int diag_store_fault(const struct hub_run *h)
{
    if (h->store_errno != 0)
        return h->store_errno;          /* latched: open, run-time or close failure */
    struct oc_store_status hs;
    if (h->store == nullptr)
        return 0;
    if (oc_store_status(h->store, &hs) != 0)
        return EIO;                     /* status unreadable: fail closed, never claim health */
    if (hs.state != OC_STORE_FAILED)
        return 0;
    return hs.last_errno > 0 ? hs.last_errno : EIO;
}

/* R1: the ONE storage-health predicate behind the STORE_FAILED heartbeat bit
 * and the DEGRADED hub state. The STORE_FAIL event stays per owner:
 * note_store_failure() for the capture store, store_service() for the
 * persistent store. */
static int hub_store_fault(const struct hub_run *h)
{
    const int ce = cap_store_fault(h);
    return ce != 0 ? ce : diag_store_fault(h);
}

/* STORE_OK evidence: the owning store is open, recovered and not failed.
 * Health only, never a durability claim. A closed store (bounded capture
 * finished, or the persistent store closed at shutdown) makes no claim. */
static bool hub_store_ok(const struct hub_run *h)
{
    return hub_store_fault(h) == 0 && ((h->cap != nullptr && h->cap_store_open) || h->store != nullptr);
}

/* Finishes the capture (sync, verify, close, reopen, verify) and emits the
 * CRITICAL result lines. A line that cannot be delivered is surfaced through
 * h->cap_report_rc (the process then exits 4). */
static void finish_and_report(struct hub_run *h)
{
    if (h->cap == nullptr || h->cap_reported)
        return;
    struct oc_capture_result r;
    (void)oc_capture_finish(h->cap, &r);
    h->cap_reported = true;
    h->cap_store_open = false;          /* R1: finish always releases the store; STORE_OK no longer holds */
    char fl[160];
    oc_capture_flags_str(r.flags, fl, sizeof fl);
    const struct oc_store_stream_status *t = &r.status.stream[OC_STREAM_TRACE];
    CRIT(h,
         "CAPRESULT verdict=%s flags=%s origin=%s window_ms=%llu have_seq=%d first_store_seq=%llu "
         "last_store_seq=%llu appended=%llu store_failed=%d store_errno=%d tick_fail=%llu sync_fail=%llu "
         "sync_rc=%d close_rc=%d reopen_rc=%d reopen_done=%d status_valid=%d store=%s buffered=%llu "
         "written=%llu durable=%llu uncertain=%llu durable_seq=%llu finish_ms=%llu",
         r.verdict == OC_CAP_PASS ? "PASS" : "FAIL", fl, h->origin_name, (unsigned long long)(r.window_ns / 1000000u),
         r.have_store_seq, (unsigned long long)r.first_store_seq, (unsigned long long)r.last_store_seq,
         (unsigned long long)r.records_appended, r.store_failed, r.store_errno,
         (unsigned long long)r.tick_fail, (unsigned long long)r.sync_fail, r.sync_rc, r.close_rc,
         r.reopen_rc, r.reopen_done, r.status_valid, r.status.state == OC_STORE_OK ? "OK" : "FAILED",
         (unsigned long long)t->buffered, (unsigned long long)t->written, (unsigned long long)t->durable,
         (unsigned long long)t->uncertain, (unsigned long long)t->durable_seq,
         (unsigned long long)(r.finish_ns / 1000000u));
    for (unsigned s = OC_SOURCE_LIGHT; s <= OC_SOURCE_DISTANCE; s++) {
        const struct oc_capture_src *x = &r.src[s];
        CRIT(h,
             "CAPSRC src=%s pre=%llu accepted=%llu ok=%llu fail=%llu not_stored=%llu post=%llu "
             "non_ok=%llu gaps=%llu ts_back=%llu went_down=%d inst_changed=%d inst=%u first_seq=%u "
             "last_seq=%u last_store_seq=%llu rb0=%llu rb1=%llu",
             src_name(s), (unsigned long long)x->pre_window, (unsigned long long)x->accepted_window,
             (unsigned long long)x->append_ok, (unsigned long long)x->append_fail,
             (unsigned long long)x->accepted_not_stored, (unsigned long long)x->post_window,
             (unsigned long long)x->non_ok, (unsigned long long)x->gaps,
             (unsigned long long)x->ts_backwards, x->went_down, x->instance_changed, x->instance,
             x->first_seq, x->last_seq, (unsigned long long)x->last_store_seq,
             (unsigned long long)r.rb[0].src[s].samples, (unsigned long long)r.rb[1].src[s].samples);
    }
    report_rb(h, "sync", &r.rb[0]);
    report_rb(h, "reopen", &r.rb[1]);
    const struct oc_store_stream_report *o = &r.rec_open.stream[OC_STREAM_TRACE];
    const struct oc_store_stream_report *p = &r.rec_reopen.stream[OC_STREAM_TRACE];
    CRIT(h,
         "CAPSTORE open_kept=%llu open_torn=%llu open_damaged=%u open_removed=%u open_gaps=%llu "
         "open_next_seq=%llu reopen_kept=%llu reopen_torn=%llu reopen_damaged=%u reopen_removed=%u "
         "reopen_gaps=%llu reopen_next_seq=%llu",
         (unsigned long long)o->records_kept, (unsigned long long)o->torn_bytes, o->damaged_segments,
         o->removed_segments, (unsigned long long)o->seq_gaps, (unsigned long long)o->next_seq,
         (unsigned long long)p->records_kept, (unsigned long long)p->torn_bytes, p->damaged_segments,
         p->removed_segments, (unsigned long long)p->seq_gaps, (unsigned long long)p->next_seq);
    lat_line(h, "callback", &r.lat_cb);
    lat_line(h, "append", &r.lat_append);
    lat_line(h, "tick", &r.lat_tick);
    lat_line(h, "sync", &r.lat_sync);
    if (r.verdict != OC_CAP_PASS)
        fprintf(stderr, "openchair: hub: capture FAILED (%s); %s data\n", fl,
                h->origin == OC_ORIGIN_LIVE ? "LIVE" : "SIMULATED, not M3 evidence either way");
    note_store_failure(h);              /* R1: a close / reopen / read-back failure, also during shutdown */
}

/* Once per hub instance: surface a storage failure the moment it is seen
 * (latched in the window, or found by finish at close / reopen / read-back). */
static void note_store_failure(struct hub_run *h)
{
    const int se = cap_store_fault(h);  /* capture store only: h->cap is dereferenced below */
    if (se == 0 || h->store_fail_reported)
        return;
    h->store_fail_reported = true;
    char fl[160];
    oc_capture_flags_str(oc_capture_flags(h->cap), fl, sizeof fl);
    CRIT(h, "STORE_FAIL origin=%s flags=%s errno=%d (sensing continues; nothing is retried or reported durable)",
         h->origin_name, fl, se);
    (void)oc_role_ctl_event(&h->ctl, ev_now(h), OC_CTL_EV_STORE_FAIL, 0,
                            se <= (int)OC_CTL_MAX_ERRNO ? (uint64_t)se : (uint64_t)EIO, 0);
    fprintf(stderr, "openchair: hub: storage failed (%s); samples are no longer being stored\n", fl);
}

static void emit_store_recover(struct hub_run *h, const char *dir, const struct oc_store_report *r, int rc)
{
    if (rc != 0) {
        const bool cap = h->cap != nullptr;
        CRIT(h, "STORE_OPEN_FAILED dir=%s rc=%d (%s; sensing continues)", dir, rc,
             cap ? "capture cannot run" : "results are shown unsaved");
        fprintf(stderr, "openchair: hub: oc_store_open(%s) failed (%d); %s\n", dir, rc,
                cap ? "capture disabled" : "results will not be saved");
        return;
    }
    const struct oc_store_stream_report *t = &r->stream[OC_STREAM_TRACE];
    const struct oc_store_stream_report *e = &r->stream[OC_STREAM_EVIDENCE];
    CRIT(h,
         "STORE_RECOVER dir=%s trace_kept=%llu trace_torn=%llu trace_damaged=%u trace_removed=%u "
         "trace_gaps=%llu trace_next_seq=%llu ev_kept=%llu ev_torn=%llu ev_next_seq=%llu",
         dir, (unsigned long long)t->records_kept, (unsigned long long)t->torn_bytes, t->damaged_segments,
         t->removed_segments, (unsigned long long)t->seq_gaps, (unsigned long long)t->next_seq,
         (unsigned long long)e->records_kept, (unsigned long long)e->torn_bytes,
         (unsigned long long)e->next_seq);
    /* arg1: segments damaged or removed (bits 0..31) | torn bytes (bits 32..63), saturated. */
    uint64_t segs = (uint64_t)t->damaged_segments + t->removed_segments + e->damaged_segments + e->removed_segments;
    uint64_t torn = t->torn_bytes + e->torn_bytes;
    if (segs > UINT32_MAX)
        segs = UINT32_MAX;
    if (torn > UINT32_MAX)
        torn = UINT32_MAX;
    (void)oc_role_ctl_event(&h->ctl, ev_now(h), OC_CTL_EV_STORE_RECOVER, 0,
                            t->records_kept + e->records_kept, segs | (torn << 32));
}

/* ---------- S6.2 position-gated capture reporting ---------- */

static const char *flash_reason_name(uint8_t r)
{
    static const char *const N[] = {"NONE", "DISCONTINUITY", "IDENTITY_CHANGED", "CONFLICT",
                                    "TIMEOUT_NO_SIGNAL", "TIMEOUT_NO_BOUNDARY",
                                    "TIMEOUT_INCOMPLETE", "TIMEOUT_NO_AGREEMENT"};
    return r < sizeof N / sizeof N[0] ? N[r] : "?";
}

/* Human-readable meaning of result.detail for the given reason. */
static const char *fus_detail_name(uint8_t reason, uint8_t detail)
{
    switch (reason) {
    case OC_FUR_POSITION: return oc_position_state_name(detail);
    case OC_FUR_OPTICAL: return flash_reason_name(detail);
    case OC_FUR_IDENTITY_CHANGED:
    case OC_FUR_TIMESTAMP_INVALID:
    case OC_FUR_STALE_BACKLOG: return src_name(detail);
    default: return "-";
    }
}

static void bits_str(uint32_t v, const char *const *names, size_t n, char *out, size_t cap)
{
    size_t len = 0;
    out[0] = '\0';
    for (size_t k = 0; k < n && cap > 0; k++) {
        if ((v & (1u << k)) == 0)
            continue;
        int w = snprintf(out + len, cap - len, "%s%s", len ? "|" : "", names[k]);
        if (w < 0 || (size_t)w >= cap - len)
            break;
        len += (size_t)w;
    }
    if (len == 0)
        snprintf(out, cap, "-");
}

static void ms_rel(char *out, size_t cap, uint64_t t, uint64_t base)
{
    if (t == 0 || t < base)
        snprintf(out, cap, "-");
    else
        snprintf(out, cap, "%llu", (unsigned long long)((t - base) / MS_NS));
}

/* Periodic FUSSTAT: live readiness and the #51 optical quality view. These are
 * measurements, not causes; nothing here says "too much ambient light". */
static void emit_fusion_status(struct hub_run *h)
{
    if (!h->fus_on)
        return;
    static const char *const NR[] = {"LIGHT_DOWN", "DISTANCE_DOWN", "LIGHT_STALE", "LIGHT_INVALID",
                                     "POSITION", "PROVENANCE", "SESSION_MISMATCH"};
    static const char *const PQ[] = {"WARMUP", "CONTRAST_LOW", "SNR_LOW", "SATURATED",
                                     "DISCONTINUOUS", "NO_STREAM"};
    struct oc_fusion_status st;
    if (oc_fusion_status(FUS(h), h->fus_last_now, &st) != 0)
        return;
    char nr[128], pq[96], age[24];
    bits_str(st.not_ready, NR, sizeof NR / sizeof NR[0], nr, sizeof nr);
    bits_str(st.optic.flags, PQ, sizeof PQ / sizeof PQ[0], pq, sizeof pq);
    if (st.optic_age_ns == UINT64_MAX)
        snprintf(age, sizeof age, "-");
    else
        snprintf(age, sizeof age, "%llu", (unsigned long long)(st.optic_age_ns / MS_NS));
    (void)oc_runlog_line(
        &h->log,
        "FUSSTAT state=%s attempt=%u ready=%d not_ready=%s pos=%s pos_n=%u pos_median_mm=%d "
        "pos_spread_mm=%d optic_flags=%s optic_baseline=%d optic_contrast=%d optic_noise=%d "
        "optic_age_ms=%s clock_held=%llu errors=%llu profile=SYNTHETIC-TEST",
        oc_fusion_state_name(st.state), oc_fusion_result(FUS(h))->attempt, st.not_ready == 0, nr,
        oc_position_state_name(st.position.state), st.position.n, st.position.median_mm,
        st.position.spread_mm, pq, st.optic.baseline, st.optic.contrast, st.optic.noise, age,
        (unsigned long long)h->fus_clock_held, (unsigned long long)h->fus_errors);
}

/* FUSION on every observed state change (from the loop, so intermediate states
 * reached inside one dispatch may be skipped); one CRITICAL FUSRESULT per
 * terminal attempt. The result is a position-validated candidate COUNT PATTERN
 * from a SYNTHETIC test profile: never a controller code or a diagnosis. */
static void fusion_report(struct hub_run *h)
{
    if (!h->fus_on)
        return;
    const struct oc_fusion_result *r = oc_fusion_result(FUS(h));
    if (r->state != h->fus_seen_state) {
        h->fus_seen_state = r->state;
        (void)oc_runlog_line(&h->log, "FUSION attempt=%u state=%s reason=%s detail=%s",
                             r->attempt, oc_fusion_state_name(r->state),
                             oc_fusion_reason_name(r->reason), fus_detail_name(r->reason, r->detail));
    }
    const bool terminal = r->state == OC_FUS_ACCEPTED || r->state == OC_FUS_REJECTED ||
                          r->state == OC_FUS_CANCELLED;
    if (!terminal || h->fus_reported)
        return;
    h->fus_reported = true;
    char pat[64] = "-";
    if (r->state == OC_FUS_ACCEPTED) {
        size_t len = 0;
        for (uint8_t g = 0; g < r->flash.pattern.n_groups && g < OC_FLASH_MAX_GROUPS; g++) {
            int w = snprintf(pat + len, sizeof pat - len, "%s%u", g ? "," : "", r->flash.pattern.groups[g]);
            if (w < 0 || (size_t)w >= sizeof pat - len)
                break;
            len += (size_t)w;
        }
    }
    char tc[24], ta[24], tv[24], tcl[24], td[24];
    const uint64_t b = r->t_request_ns;
    ms_rel(tc, sizeof tc, r->t_capture_ns, b);
    ms_rel(ta, sizeof ta, r->t_anchor_ns, b);
    ms_rel(tv, sizeof tv, r->t_candidate_ns, b);
    ms_rel(tcl, sizeof tcl, r->t_close_ns, b);
    ms_rel(td, sizeof td, r->t_decided_ns, b);
    int frc = oc_runlog_critical(
        &h->log, OC_HUB_ROLE_CRITICAL_MS,
         "FUSRESULT attempt=%u verdict=%s reason=%s detail=%s origin=%s profile=SYNTHETIC-TEST "
         "diagnosis=NONE pattern=%s capture_ms=%s anchor_ms=%s candidate_ms=%s close_ms=%s "
         "decided_ms=%s covering=%u max_spacing_ms=%llu mm_min=%d mm_max=%d pos=%s flash_verdict=%u "
         "flash_reason=%s cycles_agreed=%u pulses=%u light_inst=%u dist_inst=%u",
         r->attempt, oc_fusion_state_name(r->state), oc_fusion_reason_name(r->reason),
         fus_detail_name(r->reason, r->detail), oc_role_origin_name(r->origin), pat, tc, ta, tv, tcl,
         td, r->dist_covering, (unsigned long long)(r->dist_max_spacing_ns / MS_NS), r->dist_min_mm,
         r->dist_max_mm, oc_position_state_name(r->position.state), r->flash.verdict,
         flash_reason_name(r->flash.reason), r->flash.cycles_agreed, r->flash.pulses_seen,
         r->light.instance, r->distance.instance);
    if (frc != 0 && h->fus_report_rc == 0)
        h->fus_report_rc = frc;     /* separate from the capture's report status */
}

/* Stage 2B (Kacper's PR #61 review, item 3): the evidence stream reached its
 * max_segments cap, so oc_store refused the result with -EDQUOT before any
 * I/O. That is capacity exhaustion, not a store failure: the store stays OK
 * and open, nothing is rotated or deleted (evidence is protected), STORE_FAIL
 * is not latched and no durability is claimed for the refused result. Every
 * refused result is still reported (DIAGRESULT saved=0 store_err=-122) and
 * shown [UNSAVED]; this warning is written once per hub instance, so a full
 * store cannot flood the log. The hub has no fallback-log channel of its own
 * (the control protocol has no capacity event), so the warning is in the
 * hub's run log. */
static void note_store_capacity(struct hub_run *h)
{
    h->diag_quota++;
    if (h->store_cap_noted)
        return;
    h->store_cap_noted = true;
    int frc = oc_runlog_critical(&h->log, OC_HUB_ROLE_CRITICAL_MS,
                                 "STORE_CAPACITY origin=%s errno=%d stream=evidence (segment cap reached; "
                                 "this and later results are shown UNSAVED; nothing is rotated or deleted; "
                                 "the store stays open and is not failed; warned once per hub instance)",
                                 h->origin_name, EDQUOT);
    if (frc != 0 && h->fus_report_rc == 0)
        h->fus_report_rc = frc;
}

/* S7.2: persist (if a store is open and healthy) and report one diagnostic
 * result. A result is always reported, saved or not; nothing is retried. */
static void diag_report(struct hub_run *h, const struct oc_diag_result *r, bool *saved_out,
                        uint64_t *seq_out)
{
    int saved = 0, serr = 0;
    uint64_t seq = 0, append_ns = 0;
    struct oc_store_status ss;
    if (h->store != nullptr && oc_store_status(h->store, &ss) == 0 && ss.state == OC_STORE_OK) {
        const uint64_t t0 = ev_now(h);
        serr = oc_diag_append(h->store, r, &seq);   /* OC_STORE_FORCE_SYNC: durable on 0 */
        const uint64_t t1 = ev_now(h);
        append_ns = t1 >= t0 ? t1 - t0 : 0;
        h->append_ns_last = append_ns;
        if (append_ns > h->append_ns_max)
            h->append_ns_max = append_ns;
        saved = serr == 0;
        if (serr == -EDQUOT)
            note_store_capacity(h);
    } else {
        const int se = diag_store_fault(h);   /* 0: no store requested (not a failure) */
        serr = se != 0 ? -se : 0;
    }
    if (saved)
        h->diag_saved++;
    else
        h->diag_unsaved++;
    const struct oc_ctrl_def *d = oc_ctrl_find(r->ctrl_id, r->table_rev);
    const bool synth = r->doc_status == OC_CTRL_DOC_SYNTHETIC || r->timing_status == OC_CTRL_TIMING_SYNTHETIC;
    const struct oc_ctrl_code *c = oc_diag_code(r);
    char pat[64] = "-", sq[24] = "-";
    if (r->have_pattern) {
        size_t len = 0;
        for (uint8_t g = 0; g < r->pattern.n_groups && g < OC_FLASH_MAX_GROUPS; g++) {
            int w = snprintf(pat + len, sizeof pat - len, "%s%u", g ? "," : "", r->pattern.groups[g]);
            if (w < 0 || (size_t)w >= sizeof pat - len)
                break;
            len += (size_t)w;
        }
    }
    if (saved)
        snprintf(sq, sizeof sq, "%llu", (unsigned long long)seq);
    int frc = oc_runlog_critical(
        &h->log, OC_HUB_ROLE_CRITICAL_MS,
        "DIAGRESULT attempt=%u method=%s outcome=%s diagnosis=%s guidance=%s origin=%s ctrl=0x%04x "
        "rev=%u def=%s doc=%s timing=%s digest=%08x calibrated=%d pattern=%s code=%s kind=%s "
        "label=%s saved=%d store_seq=%s store_err=%d append_us=%llu",
        r->attempt, r->method == OC_DIAG_AUTO ? "AUTO" : "MANUAL", oc_diag_outcome_name(r->outcome),
        oc_diag_is_diagnosis(r) ? "YES" : "NO", oc_diag_guidance_name(r->guidance),
        oc_role_origin_name(r->origin), r->ctrl_id, r->table_rev, d != nullptr ? "known" : "UNKNOWN-REV",
        oc_ctrl_doc_status_name(r->doc_status), oc_ctrl_timing_status_name(r->timing_status),
        r->profile_digest, r->calibration_validated, pat, c != nullptr ? c->code_id : "-",
        c == nullptr ? "-" : c->kind == OC_CTRL_CODE_CATEGORY ? "CATEGORY" : "SPECIFIC",
        synth ? "SYNTHETIC-TEST" : r->origin != OC_ORIGIN_LIVE ? "NON-LIVE" : "-", saved, sq, serr,
        (unsigned long long)(append_ns / 1000u));
    if (frc != 0 && h->fus_report_rc == 0)
        h->fus_report_rc = frc;
    if (saved_out != nullptr)
        *saved_out = saved != 0;
    if (seq_out != nullptr)
        *seq_out = saved ? seq : 0;
}

/* Start-up history readback (bounded) from the hub's own store. */
static int emit_history(struct hub_run *h)
{
    /* One scan at start-up, before the loop: it is the only history scan. With
     * --ui the newest OC_APP_RING results also fill the UI's cache. */
    struct oc_diag_hist_entry *e = h->hist;
    struct oc_diag_hist info;
    memset(&info, 0, sizeof info);
    const size_t cap = h->opts != nullptr && h->opts->ui != OC_UI_OFF ? OC_APP_RING : DIAG_HISTORY_LINES;
    const uint64_t t0 = ev_now(h);
    int rc = oc_diag_history(h->store, e, cap, &info);
    const uint64_t t1 = ev_now(h);
    h->hist_scan_ns = t1 >= t0 ? t1 - t0 : 0;
    h->n_hist = rc == 0 ? info.n : 0;
    const size_t shown = h->n_hist < DIAG_HISTORY_LINES ? h->n_hist : DIAG_HISTORY_LINES;
    int frc = oc_runlog_critical(&h->log, OC_HUB_ROLE_CRITICAL_MS,
                                 "DIAGHIST rc=%d shown=%zu valid=%llu invalid=%llu records=%llu cached=%zu "
                                 "scan_us=%llu", rc, shown, (unsigned long long)info.results_valid,
                                 (unsigned long long)info.results_invalid,
                                 (unsigned long long)info.records_seen, h->n_hist,
                                 (unsigned long long)(h->hist_scan_ns / 1000u));
    for (size_t i = 0; rc == 0 && frc == 0 && i < shown; i++) {
        const struct oc_diag_result *r = &e[i].result;
        const struct oc_ctrl_code *c = oc_diag_code(r);
        frc = oc_runlog_critical(
            &h->log, OC_HUB_ROLE_CRITICAL_MS,
            "DIAGHIST_ENTRY i=%zu store_seq=%llu attempt=%u method=%s outcome=%s origin=%s "
            "ctrl=0x%04x rev=%u resolved=%s code=%s session=%llx hub_inst=%u",
            i, (unsigned long long)e[i].store_seq, r->attempt,
            r->method == OC_DIAG_AUTO ? "AUTO" : "MANUAL", oc_diag_outcome_name(r->outcome),
            oc_role_origin_name(r->origin), r->ctrl_id, r->table_rev, c != nullptr ? "YES" : "NO",
            c != nullptr ? c->code_id : "-", (unsigned long long)r->session_id, r->hub_instance);
    }
    return frc;
}

/* Stage 2A A2: once per hub instance, the persistent store's first failure
 * (a requested store that did not open, FAILED during the run, or a failed
 * close at shutdown) is latched in store_errno and reported as STORE_FAIL
 * with its real errno. Results stay visible, unsaved; sensing continues. */
static void note_diag_store_failure(struct hub_run *h, uint64_t t)
{
    const int se = diag_store_fault(h);
    if (se == 0 || h->store_fail_noted)
        return;
    h->store_errno = se;
    h->store_fail_noted = true;
    int frc = oc_runlog_critical(&h->log, OC_HUB_ROLE_CRITICAL_MS,
                                 "STORE_FAIL origin=%s errno=%d (results are shown unsaved; "
                                 "sensing continues; nothing is retried)",
                                 h->origin_name, se);
    (void)oc_role_ctl_event(&h->ctl, t, OC_CTL_EV_STORE_FAIL, 0,
                            se <= (int)OC_CTL_MAX_ERRNO ? (uint64_t)se : (uint64_t)EIO, 0);
    if (frc != 0 && h->fus_report_rc == 0)
        h->fus_report_rc = frc;
}

/* Batching tick for the hub-owned store; reports a failure once. */
static void store_service(struct hub_run *h, struct oc_clock *clk)
{
    if (h->store == nullptr)
        return;
    uint64_t t = 0;
    if (clk->now_ns(clk->ctx, &t) != 0 || t < h->store_next_tick)
        return;
    (void)oc_store_tick(h->store, t);
    h->store_next_tick = t + (uint64_t)STORE_TICK_MS * MS_NS;
    note_diag_store_failure(h, t);
}

/* Test trigger and deadline tick, from the loop with a fresh clock reading. */
static void fusion_service(struct hub_run *h, struct oc_clock *clk)
{
    if (!h->fus_on)
        return;
    uint64_t t = 0;
    if (clk->now_ns(clk->ctx, &t) != 0)
        t = 0;                                       /* held at the last value */
    t = fus_time(h, t);
    if (h->fus_begin_at != 0 && t >= h->fus_begin_at) {
        h->fus_begin_at = 0;
        h->fus_reported = false;
        int rc = oc_dsess_begin(&h->ds, t);
        if (h->fus_attempts_left > 0)
            h->fus_attempts_left--;
        (void)oc_runlog_line(&h->log, "EVENT ev=FUSION_BEGIN rc=%d ctrl=0x%04x rev=%u profile=SYNTHETIC-TEST",
                             rc, h->ds.cfg.def->id, h->ds.cfg.def->table_rev);
        if (rc != 0)
            h->fus_errors++;
    }
    if (oc_fusion_tick(FUS(h), t) != 0)
        h->fus_errors++;
    h->fus_next_tick = t + (uint64_t)FUSION_TICK_MS * MS_NS;
    fusion_report(h);
    struct oc_diag_result dr;
    int prc = oc_dsess_poll(&h->ds, &dr);
    if (prc < 0) {
        h->fus_errors++;
    } else if (prc == 1) {
        bool saved = false;
        uint64_t seq = 0;
        diag_report(h, &dr, &saved, &seq);
        if (h->ui_on)
            oc_hub_ui_result(&h->ui, &dr, saved, seq);   /* once: persisted above, listed here */
        if (h->fus_attempts_left > 0)
            h->fus_begin_at = t + h->fus_begin_delay_ns;   /* next test attempt */
    }
}

/* ---------- S9.2: user interface (--ui) ---------- */

static bool fus_active(struct hub_run *h)
{
    if (!h->fus_on)
        return false;
    const uint8_t st = oc_fusion_result(FUS(h))->state;
    return st == OC_FUS_ARMING || st == OC_FUS_CAPTURING || st == OC_FUS_CLOSING;
}

/* SELECT_CTRL: (re)bind the hub's one capture session. oc_dsess_init decides
 * what may be captured (controller documentation, timing, input origin); the
 * hub adds only the existing SIMULATED-generator check. A fresh oc_fusion
 * learns the sources that are already up from the hub's own status. */
static int ui_bind(void *ctx, const struct oc_ctrl_def *def)
{
    struct hub_run *h = ctx;
    int rc;
    if (fus_active(h)) {
        rc = -EBUSY;                                 /* never rebind under a running attempt */
    } else if (def == nullptr) {
        rc = -EINVAL;
    } else if (h->origin == OC_ORIGIN_SIMULATED && def->timing_status != OC_CTRL_TIMING_NONE &&
               !generator_fits(&def->profile)) {
        rc = -EINVAL;
    } else {
        struct oc_dsess_cfg dc;
        memset(&dc, 0, sizeof dc);
        dc.def = def;
        oc_fusion_cfg_default(&dc.fusion);
        oc_diag_cfg_default(&dc.diag);
        dc.input_origin = h->origin;
        dc.calibration_validated = false;            /* every device threshold is [MEASURE] */
        dc.session_id = h->session_id;
        dc.hub_instance = h->opts->instance;
        rc = oc_dsess_init(&h->ds, &dc);             /* s untouched on error */
    }
    if (rc == 0) {
        h->fus_on = true;
        h->fus_seen_state = OC_FUS_IDLE;
        h->fus_reported = false;
        h->fus_next_tick = 0;
        const uint64_t t = fus_time(h, ev_now(h));
        for (unsigned s = OC_SOURCE_LIGHT; s <= OC_SOURCE_DISTANCE; s++) {
            struct oc_hub_source_status ss;
            if (oc_hub_source_status(h->hub, (uint8_t)s, &ss) != 0 || !ss.available)
                continue;
            const struct oc_hub_event e = {.kind = OC_HUB_EV_SOURCE_UP, .source = (uint8_t)s,
                                           .instance = ss.instance, .generation = ss.generation};
            if (oc_fusion_on_event(FUS(h), &e, t) != 0)
                h->fus_errors++;
        }
    } else if (rc != -EBUSY) {
        h->fus_on = false;                           /* the old binding no longer matches the selection */
    }
    (void)oc_runlog_line(&h->log, "EVENT ev=UI_BIND ctrl=0x%04x rev=%u doc=%s timing=%s rc=%d bound=%d",
                         def != nullptr ? def->id : 0u, def != nullptr ? def->table_rev : 0u,
                         def != nullptr ? oc_ctrl_doc_status_name(def->doc_status) : "-",
                         def != nullptr ? oc_ctrl_timing_status_name(def->timing_status) : "-", rc, h->fus_on);
    return rc;
}

static int ui_begin(void *ctx, uint64_t now, uint32_t *attempt)
{
    struct hub_run *h = ctx;
    const int rc = h->fus_on ? oc_dsess_begin(&h->ds, fus_time(h, now)) : -ENODEV;
    if (rc == 0) {
        h->fus_reported = false;
        *attempt = oc_fusion_result(FUS(h))->attempt;
    }
    (void)oc_runlog_line(&h->log, "EVENT ev=FUSION_BEGIN trigger=UI rc=%d attempt=%u ctrl=0x%04x rev=%u", rc,
                         rc == 0 ? *attempt : 0u, h->fus_on ? h->ds.cfg.def->id : 0u,
                         h->fus_on ? h->ds.cfg.def->table_rev : 0u);
    return rc;
}

static int ui_cancel(void *ctx, uint64_t now)
{
    struct hub_run *h = ctx;
    const int rc = h->fus_on ? oc_dsess_cancel(&h->ds, fus_time(h, now)) : -EALREADY;
    (void)oc_runlog_line(&h->log, "EVENT ev=FUSION_CANCEL trigger=UI rc=%d attempt=%u", rc,
                         h->fus_on ? oc_fusion_result(FUS(h))->attempt : 0u);
    return rc;
}

static uint32_t ui_attempt(void *ctx)
{
    struct hub_run *h = ctx;
    return h->fus_on ? oc_fusion_result(FUS(h))->attempt : 0u;
}

static bool ui_report(void *ctx, const struct oc_diag_result *r, uint64_t *store_seq)
{
    struct hub_run *h = ctx;
    bool saved = false;
    diag_report(h, r, &saved, store_seq);            /* the same persistence and DIAGRESULT as AUTO */
    return saved;
}

/* The hub state the UI shows: the same evidence as the heartbeat VALID bits
 * and FUSSTAT, never recomputed. */
static void ui_view(struct hub_run *h, uint64_t now, struct oc_app_view *v)
{
    memset(v, 0, sizeof *v);
    for (unsigned s = OC_SOURCE_LIGHT; s <= OC_SOURCE_DISTANCE; s++) {
        struct oc_hub_source_status ss;
        const bool up = oc_hub_source_status(h->hub, (uint8_t)s, &ss) == 0 && ss.available;
        const bool valid = up && h->last_good[s] && now >= h->good_ns[s] &&
                           now - h->good_ns[s] <= OC_HUB_ROLE_VALID_FRESH_NS;
        if (s == OC_SOURCE_LIGHT) {
            v->light_up = up;
            v->light_valid = valid;
        } else {
            v->distance_up = up;
            v->distance_valid = valid;
        }
    }
    struct oc_store_status ss;
    if (h->store == nullptr)
        v->store = h->store_errno != 0 ? OC_APP_STORE_FAILED : OC_APP_STORE_NONE;   /* A2: requested, failed */
    else
        v->store = oc_store_status(h->store, &ss) == 0 && ss.state == OC_STORE_OK ? OC_APP_STORE_OK
                                                                               : OC_APP_STORE_FAILED;
    v->have_fusion = h->fus_on;
    if (h->fus_on) {
        if (oc_fusion_status(FUS(h), h->fus_last_now, &v->fs) != 0)
            v->have_fusion = false;
        v->fus_attempt = oc_fusion_result(FUS(h))->attempt;
    }
}

/* S10.1 (#42): opens one dedicated UI endpoint. The hub's own open file
 * description (so O_NONBLOCK never leaks into the supervisor's inherited
 * stdio), close-on-exec, never a controlling terminal. Only FIFOs are accepted
 * for now: SCREEN lines are shorter than PIPE_BUF, so a nonblocking write is
 * all or nothing and a consumer never sees a torn line. Terminals, the PiTFT
 * and GPIO devices are later backends, chosen on the hardware. A screen FIFO
 * without a reader fails with ENXIO. Returns the descriptor or -errno. */
static int open_ui_endpoint(const char *path, int acc)
{
    const int fd = open(path, acc | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
    if (fd < 0)
        return -errno;
    struct stat st;
    if (fstat(fd, &st) != 0) {
        const int e = -errno;
        close(fd);
        return e;
    }
    if (!S_ISFIFO(st.st_mode)) {
        close(fd);
        return -EINVAL;
    }
    return fd;
}

static void ui_close_endpoints(struct hub_run *h)
{
    if (h->ui_in_fd >= 0)
        close(h->ui_in_fd);
    if (h->ui_out_fd >= 0)
        close(h->ui_out_fd);
    h->ui_in_fd = h->ui_out_fd = -1;
    oc_fbdev_close(&h->ui_fb);         /* Stage 2C: idempotent; the screen keeps its last frame */
    oc_gpio_btn_close(&h->ui_gpio);    /* releases the lines */
}

/* Stage 2C: opens the PiTFT framebuffer and the button lines (--ui pitft|pitft3).
 * 0, or a negative errno with *why naming the device that failed. Both are
 * left closed on error. */
static int ui_open_pitft(struct hub_run *h, const struct oc_role_opts *o, const char **why)
{
    struct oc_gpio_btn_cfg gc;
    const char *perr = nullptr;
    if (oc_gpio_btn_parse(o->ui_gpio, &gc, &perr) != 0) {
        *why = "gpio_config";
        return -EINVAL;
    }
    int rc = oc_fbdev_open(&h->ui_fb, o->ui_fb, OC_DISP_DEFAULT_COLS, OC_DISP_DEFAULT_ROWS);
    if (rc != 0) {
        h->ui_fb.fd = -1;
        *why = "fb";
        return rc;
    }
    rc = oc_gpio_btn_open(&h->ui_gpio, &gc);
    if (rc != 0) {
        h->ui_gpio.fd = -1;
        oc_fbdev_close(&h->ui_fb);
        *why = "gpio";
        return rc;
    }
    char fbd[200], gd[160];
    if (oc_fb_layout_describe(&h->ui_fb.L, fbd, sizeof fbd) != 0)
        snprintf(fbd, sizeof fbd, "fb_describe=failed");
    if (oc_gpio_btn_describe(&h->ui_gpio.cfg, gd, sizeof gd) != 0)
        snprintf(gd, sizeof gd, "gpio_describe=failed");
    (void)oc_runlog_line(&h->log, "UI_DEVICES fb=%.80s %s cell=%ux%u scale=%u activate_rc=%d unblank_rc=%d gpio=%s",
                         o->ui_fb, fbd, h->ui_fb.cell_w, h->ui_fb.cell_h, h->ui_fb.sx, h->ui_fb.activate_rc,
                         h->ui_fb.unblank_rc, gd);
    return 0;
}

static void ui_stat(struct hub_run *h, const char *tag)
{
    if (!h->ui_on)
        return;
    const struct oc_hub_ui_stats *s = &h->ui.st;
    const struct oc_app_stats *a = &h->ui.app.st;
    (void)oc_runlog_line(
        &h->log,
        "UISTAT tag=%s ui=%s origin=%s screen=%u headless=%d passes=%llu svc_us_max=%llu svc_us_mean=%llu "
        "svc_hist=%llu/%llu/%llu/%llu/%llu flushes=%llu frames=%llu screen_lines=%llu screen_dropped=%llu "
        "resyncs=%llu append_us_last=%llu append_us_max=%llu hist_scan_us=%llu cached=%zu",
        tag, oc_ui_kind_name(h->opts->ui), h->origin_name, h->ui.app.screen, oc_app_headless(&h->ui.app),
        (unsigned long long)s->passes,
        (unsigned long long)(s->svc_ns_max / 1000u),
        (unsigned long long)(s->passes != 0 ? s->svc_ns_sum / s->passes / 1000u : 0u),
        (unsigned long long)s->svc_hist[0], (unsigned long long)s->svc_hist[1],
        (unsigned long long)s->svc_hist[2], (unsigned long long)s->svc_hist[3],
        (unsigned long long)s->svc_hist[4], (unsigned long long)h->ui.d.flushes,
        (unsigned long long)s->frames, (unsigned long long)s->screen_lines,
        (unsigned long long)s->screen_dropped, (unsigned long long)s->resyncs,
        (unsigned long long)(h->append_ns_last / 1000u), (unsigned long long)(h->append_ns_max / 1000u),
        (unsigned long long)(h->hist_scan_ns / 1000u), h->n_hist);
    (void)oc_runlog_line(
        &h->log,
        "UIINPUT tag=%s keys=%llu keys_ignored=%llu input_dropped=%llu discarded_overflow=%llu "
        "discarded_stale=%llu discarded_transition=%llu cmds=%llu acks_ignored=%llu timeouts=%llu "
        "not_current=%llu ring=%zu in_eof=%d in_err=%d out_err=%d stale_input=%llu discarding=%d",
        tag, (unsigned long long)s->keys, (unsigned long long)s->keys_ignored,
        (unsigned long long)h->ui.in.st.dropped, (unsigned long long)a->discarded_overflow,
        (unsigned long long)a->discarded_stale, (unsigned long long)a->discarded_transition,
        (unsigned long long)s->cmds, (unsigned long long)a->acks_ignored, (unsigned long long)a->timeouts,
        (unsigned long long)a->results_not_current, h->ui.app.ring_n, s->in_eof, s->in_err, s->out_err,
        (unsigned long long)s->stale_discarded, h->ui.discarding);
}

/* One UI pass from the loop: keys, commands, screen. Never blocks: input and
 * SCREEN output are nonblocking and bounded per pass. */
static void ui_service(struct hub_run *h, struct oc_clock *clk, bool in_ready)
{
    if (!h->ui_on)
        return;
    uint64_t t = 0;
    if (clk->now_ns(clk->ctx, &t) != 0)
        t = 0;                                       /* held at the last value */
    t = fus_time(h, t);
    struct oc_app_view v;
    ui_view(h, t, &v);
    const int rc = oc_hub_ui_service(&h->ui, t, &v, in_ready);
    if (rc != 0)
        (void)oc_runlog_line(&h->log,
                             "UI_FAIL reason=%s rc=%d in_eof=%d (UI headless; a capture started "
                             "from the UI is cancelled; sensing and storage continue)",
                             h->ui.st.out_err != 0 ? "display" : "input", rc, h->ui.st.in_eof);
}

/* ---------- supervised mode (S4) ---------- */

static void hub_counters(struct hub_run *h, const struct oc_hub *hub, uint64_t c5[5])
{
    struct oc_hub_stats st;
    oc_hub_stats(hub, &st);
    c5[0] = h->acc[OC_SOURCE_LIGHT].cb_samples;
    c5[1] = h->acc[OC_SOURCE_DISTANCE].cb_samples;
    c5[2] = h->lost[OC_SOURCE_LIGHT] + h->lost[OC_SOURCE_DISTANCE];
    c5[3] = st.malformed + st.oversized + st.violations;
    c5[4] = 0;
    for (unsigned s = OC_SOURCE_LIGHT; s <= OC_SOURCE_DISTANCE; s++) {
        struct oc_hub_source_status ss;
        if (oc_hub_source_status(hub, (uint8_t)s, &ss) == 0 && ss.available)
            c5[4] |= s == OC_SOURCE_LIGHT ? OC_CTL_HUB_LIGHT_ACTIVE : OC_CTL_HUB_DISTANCE_ACTIVE;
    }
    /* R1: failed (sticky for this hub instance; either store) / open and not failed / neither:
     * no claim (store closed after a clean bounded capture, or never opened). Health, not durability. */
    if (hub_store_fault(h) != 0)
        c5[4] |= OC_CTL_HUB_STORE_FAILED;
    else if (hub_store_ok(h))
        c5[4] |= OC_CTL_HUB_STORE_OK;       /* level evidence: a lost STORE_RECOVER is reconciled */
    const uint64_t now = ev_now(h);
    for (unsigned s = OC_SOURCE_LIGHT; s <= OC_SOURCE_DISTANCE; s++) {
        struct oc_hub_source_status ss;
        if (oc_hub_source_status(hub, (uint8_t)s, &ss) == 0 && ss.available && h->last_good[s] &&
            now >= h->good_ns[s] && now - h->good_ns[s] <= OC_HUB_ROLE_VALID_FRESH_NS)
            c5[4] |= s == OC_SOURCE_LIGHT ? OC_CTL_HUB_LIGHT_VALID : OC_CTL_HUB_DISTANCE_VALID;
    }
}

static uint8_t hub_state(struct hub_run *h, const struct oc_hub *hub)
{
    return oc_hub_degraded(hub) || hub_store_fault(h) != 0 ? OC_CTL_STATE_DEGRADED : OC_CTL_STATE_READY;
}

static const char *auth_name(uint8_t r)
{
    static const char *const N[] = {"?", "APPLIED", "ALREADY", "STALE", "SESSION_MISMATCH", "ERROR",
                                    "ORIGIN_MISMATCH"};
    return r < sizeof N / sizeof N[0] ? N[r] : "?";
}

/* AUTHORIZE -> checks (session, configured origin), then oc_hub_authorize ->
 * AUTHORIZE_ACK echoing source, instance, session and auth_seq. Runs from the
 * loop, never from a hub callback. */
static void on_ctl_msg(void *ctx, const struct oc_ctl_msg *m)
{
    struct hub_run *h = ctx;
    if (m->type != OC_CTL_AUTHORIZE || h->hub == nullptr)
        return;
    const struct oc_ctl_authorize *a = &m->u.auth;
    struct oc_ctl_msg r = {.type = OC_CTL_AUTHORIZE_ACK};
    r.u.ack = (struct oc_ctl_authorize_ack){.source = a->source, .instance = a->instance,
                                            .session_id = a->session_id, .auth_seq = a->auth_seq};
    if (a->session_id != h->session_id) {
        r.u.ack.result = OC_CTL_AUTH_SESSION_MISMATCH;
    } else if (a->origin != h->origin) {
        r.u.ack.result = OC_CTL_AUTH_ORIGIN_MISMATCH;      /* never reconfigures the hub */
    } else {
        struct oc_hub_source_status ss;
        if (oc_hub_source_status(h->hub, a->source, &ss) == 0 && ss.authorized &&
            ss.authorized_instance == a->instance) {
            r.u.ack.result = OC_CTL_AUTH_ALREADY;
        } else {
            int rc = oc_hub_authorize(h->hub, a->source, a->instance);
            if (rc == 0) {
                r.u.ack.result = OC_CTL_AUTH_APPLIED;
            } else if (rc == -ESTALE) {
                r.u.ack.result = OC_CTL_AUTH_STALE;
            } else {
                r.u.ack.result = OC_CTL_AUTH_ERROR;
                r.u.ack.err = -rc > 0 && -rc <= (int)OC_CTL_MAX_ERRNO ? (uint32_t)-rc : EIO;
            }
        }
    }
    int src = oc_role_ctl_send(&h->ctl, &r);
    (void)oc_runlog_line(&h->log, "EVENT ev=AUTHORIZE src=%s inst=%u auth_seq=%u result=%s ack_send=%d",
                         src_name(a->source), a->instance, a->auth_seq, auth_name(r.u.ack.result), src);
}

static int timeout_until(uint64_t now, uint64_t deadline)
{
    if (deadline <= now)
        return 0;
    uint64_t ms = (deadline - now + MS_NS - 1) / MS_NS;
    return ms > 1000 ? 1000 : (int)ms;
}

/* Testing control: after every descriptor the hub needs (listener, signalfd,
 * stdout) exists, lower RLIMIT_NOFILE so that only `headroom` more can be
 * opened. Exhaustion then hits accept() only, never start-up or logging. */
static int apply_fd_headroom(int headroom, struct rlimit *saved)
{
    int probe = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 0);     /* lowest free descriptor */
    if (probe < 0)
        return -errno;
    close(probe);
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0)
        return -errno;
    rlim_t want = (rlim_t)probe + (rlim_t)headroom;
    if (want > rl.rlim_max)
        want = rl.rlim_max;
    *saved = rl;
    rl.rlim_cur = want;
    if (setrlimit(RLIMIT_NOFILE, &rl) != 0)
        return -errno;
    return 0;
}

static int hub_loop(struct hub_run *h, struct oc_hub *hub, const struct oc_role_opts *o, int sfd,
                    struct oc_clock *clk)
{
    struct oc_backoff abo;
    oc_backoff_init(&abo, OC_HUB_ROLE_ACCEPT_BACKOFF_INITIAL_MS, OC_HUB_ROLE_ACCEPT_BACKOFF_CAP_MS);
    uint64_t now = 0, backoff_until = 0;
    bool in_backoff = false;
    uint64_t seen_errors = 0, seen_accepted = 0;
    if (clk->now_ns(clk->ctx, &now) != 0)
        return OC_ROLE_EXIT_RUNTIME;
    uint64_t next_stat = now + (uint64_t)o->stat_ms * MS_NS;
    uint64_t next_cap_tick = now;
    uint64_t end_ns = o->lifetime_ms != 0 ? now + o->lifetime_ms * MS_NS : 0;
    bool stop = false;
    if (h->fus_on) {
        h->fus_begin_delay_ns = (uint64_t)o->fusion_test_begin_ms * MS_NS;
        h->fus_begin_at = now + h->fus_begin_delay_ns;
        h->fus_attempts_left = o->fusion_test_attempts != 0 ? o->fusion_test_attempts : 1;
        h->fus_next_tick = now;
    }
    h->store_next_tick = now;

    while (!stop) {
        if (clk->now_ns(clk->ctx, &now) != 0)
            return OC_ROLE_EXIT_RUNTIME;
        if (end_ns != 0 && now >= end_ns)
            break;
        if (in_backoff && now >= backoff_until)
            in_backoff = false;
        h->iter++;

        uint64_t dl = UINT64_MAX;
        if (o->stat_ms != 0)
            dl = next_stat;
        if (end_ns != 0 && end_ns < dl)
            dl = end_ns;
        if (in_backoff && backoff_until < dl)
            dl = backoff_until;
        if (h->cap != nullptr && !h->cap_reported && next_cap_tick < dl)
            dl = next_cap_tick;             /* oc_store_tick is due even if no sample arrives */
        if (oc_role_ctl_next_ns(&h->ctl) < dl)
            dl = oc_role_ctl_next_ns(&h->ctl);
        if (h->fus_on && h->fus_next_tick < dl)
            dl = h->fus_next_tick;          /* oc_fusion deadlines and the test trigger */
        if (h->store != nullptr && h->store_next_tick < dl)
            dl = h->store_next_tick;        /* oc_store_tick cadence */
        if (h->ui_on && oc_hub_ui_next_ns(&h->ui, now) < dl)
            dl = oc_hub_ui_next_ns(&h->ui, now);   /* live redraw, resync, ack timeouts */
        int tmo = dl == UINT64_MAX ? 1000 : timeout_until(now, dl);

        struct pollfd fds[3 + OC_HUB_MAX_POLLFDS];
        fds[0] = (struct pollfd){.fd = sfd, .events = POLLIN};
        size_t n = oc_hub_poll_setup(hub, fds + 1, OC_HUB_MAX_POLLFDS, &tmo);
        if (n == 0)
            return OC_ROLE_EXIT_RUNTIME;
        if (in_backoff)
            fds[1].fd = -1;              /* listener entry: poll ignores it until the backoff ends */
        /* Control channel last (-1 when unsupervised or finished: poll ignores it). */
        fds[n + 1] = (struct pollfd){.fd = oc_role_ctl_fd(&h->ctl), .events = POLLIN};
        /* UI keys last (-1 without a UI, after EOF or once headless: poll ignores it). */
        fds[n + 2] = (struct pollfd){.fd = h->ui_on ? oc_hub_ui_in_fd(&h->ui) : -1, .events = POLLIN};

        int prc = poll(fds, (nfds_t)(n + 3), tmo);
        if (prc < 0) {
            if (errno == EINTR)
                continue;
            fprintf(stderr, "openchair: hub: poll failed: %s\n", strerror(errno));
            return OC_ROLE_EXIT_RUNTIME;
        }
        if (fds[0].revents != 0) {
            int sigs[8];
            int ns = oc_signalfd_drain(sfd, sigs, 8);
            if (ns < 0) {
                fprintf(stderr, "openchair: hub: signalfd read failed (%d)\n", ns);
                return OC_ROLE_EXIT_RUNTIME;
            }
            for (int i = 0; i < ns; i++)
                if (sigs[i] == SIGTERM || sigs[i] == SIGINT)
                    stop = true;
        }
        if (h->cap != nullptr && !h->cap_reported) {
            uint64_t t_poll = 0;
            if (clk->now_ns(clk->ctx, &t_poll) == 0)
                oc_capture_clock(h->cap, t_poll);      /* close an expired window BEFORE this dispatch's events/samples */
        }
        int drc = oc_hub_dispatch(hub, fds + 1, n);
        if (drc < 0 && drc != -EINTR) {
            fprintf(stderr, "openchair: hub: dispatch failed (%d)\n", drc);
            return OC_ROLE_EXIT_RUNTIME;
        }

        struct oc_hub_stats st;
        oc_hub_stats(hub, &st);
        if (st.accept_errors != seen_errors) {
            seen_errors = st.accept_errors;
            h->backoffs++;
            uint32_t d = oc_backoff_next(&abo);
            in_backoff = true;
            backoff_until = now + (uint64_t)d * MS_NS;
            (void)oc_runlog_line(&h->log, "EVENT ev=ACCEPT_BACKOFF delay_ms=%u accept_errors=%llu",
                                 d, (unsigned long long)st.accept_errors);
        } else if (st.conns_accepted != seen_accepted) {
            oc_backoff_reset(&abo);
        }
        seen_accepted = st.conns_accepted;

        if (h->cap != nullptr && !h->cap_reported) {
            uint64_t tnow = now;
            if (clk->now_ns(clk->ctx, &tnow) == 0 && tnow >= next_cap_tick) {
                (void)oc_capture_tick(h->cap, tnow);
                next_cap_tick = tnow + (uint64_t)OC_CAPTURE_TICK_MS * MS_NS;
            }
            note_store_failure(h);
            if (oc_capture_state(h->cap) == OC_CAP_ENDED) {
                finish_and_report(h);       /* sync + read-back may take a while; reported as finish_ms */
                if (h->cap_report_rc != 0)
                    return OC_ROLE_EXIT_RUNTIME;
            }
        }
        fusion_service(h, clk);
        store_service(h, clk);
        ui_service(h, clk, fds[n + 2].fd >= 0 && fds[n + 2].revents != 0);
        if (h->fus_report_rc != 0)
            return OC_ROLE_EXIT_RUNTIME;    /* a CRITICAL FUSRESULT was not delivered */
        if (o->stat_ms != 0 && now >= next_stat) {
            emit_periodic(h, hub);
            next_stat = now + (uint64_t)o->stat_ms * MS_NS;
        }
        if (h->ctl.enabled) {
            if (fds[n + 1].fd >= 0 && fds[n + 1].revents != 0) {
                enum oc_role_ctl_stop cs = oc_role_ctl_service(&h->ctl, on_ctl_msg, h);
                if (cs != OC_ROLE_CTL_RUN) {
                    (void)oc_runlog_line(&h->log, "EVENT ev=CONTROL_STOP reason=%s", oc_role_ctl_stop_name(cs));
                    return cs == OC_ROLE_CTL_STOP_FATAL ? OC_ROLE_EXIT_RUNTIME : OC_ROLE_EXIT_OK;
                }
            }
            uint64_t c5[5], tnow = now;
            (void)clk->now_ns(clk->ctx, &tnow);
            hub_counters(h, hub, c5);
            oc_role_ctl_tick(&h->ctl, tnow, hub_state(h, hub), c5);
        }
    }
    return OC_ROLE_EXIT_OK;
}

int oc_role_hub_run(const struct oc_role_opts *o)
{
    static struct hub_run h;            /* large with the UI; one per process */
    memset(&h, 0, sizeof h);
    h.ui_in_fd = h.ui_out_fd = -1;
    h.ui_fb.fd = -1;
    h.ui_gpio.fd = -1;
    h.opts = o;
    h.origin = oc_role_input_origin(o->input);
    h.origin_name = oc_role_origin_name(h.origin);
    if (h.origin == 0) {
        fputs("openchair: hub: no input mode\n", stderr);
        return OC_ROLE_EXIT_CONFIG;
    }
    struct oc_clock clk;
    oc_clock_system(&clk);
    if (oc_runlog_init(&h.log, STDOUT_FILENO) != 0) {
        fputs("openchair: hub: stdout unusable\n", stderr);
        return OC_ROLE_EXIT_RUNTIME;
    }
    char path[108];
    int rc = oc_role_socket_path(o, path, sizeof path);
    if (rc != 0) {
        fprintf(stderr, "openchair: hub: bad runtime dir (%d)\n", rc);
        return OC_ROLE_EXIT_CONFIG;
    }
    int sigs[2] = {SIGTERM, SIGINT};
    int sfd = oc_signalfd_open(sigs, 2);
    if (sfd < 0) {
        fprintf(stderr, "openchair: hub: signalfd failed (%d)\n", sfd);
        return OC_ROLE_EXIT_RUNTIME;
    }
    h.clk = &clk;
    h.session_id = o->session_id;
    {
        uint64_t t0 = 0;
        (void)clk.now_ns(clk.ctx, &t0);
        rc = oc_role_ctl_open(&h.ctl, o, t0);
        if (rc != 0) {
            fprintf(stderr, "openchair: hub: --supervised but fd 3 is not a control socket (%d)\n", rc);
            close(sfd);
            return OC_ROLE_EXIT_CONFIG;
        }
    }

    struct oc_hub_cfg cfg = {.socket_path = path,
                             .session_id = o->session_id,
                             .uid = (uint32_t)geteuid(),
                             .check_pid = true,
                             .hello_timeout_ms = (int)o->hello_timeout_ms,
                             .on_sample = on_sample,
                             .on_event = on_event,
                             .ctx = &h};
    cfg.origin[OC_SOURCE_LIGHT] = h.origin;
    cfg.origin[OC_SOURCE_DISTANCE] = h.origin;
    cfg.initial[OC_SOURCE_LIGHT].authorized = o->have_light_instance;
    cfg.initial[OC_SOURCE_LIGHT].instance = o->light_instance;
    cfg.initial[OC_SOURCE_DISTANCE].authorized = o->have_distance_instance;
    cfg.initial[OC_SOURCE_DISTANCE].instance = o->distance_instance;

    int code = OC_ROLE_EXIT_OK;
    if (o->capture_dir != nullptr) {
        /* Persistent evidence must never share a tree with the runtime (socket) directory. */
        char rc_dir[PATH_MAX], rd_dir[PATH_MAX];
        if (realpath(o->capture_dir, rc_dir) == nullptr || realpath(o->runtime_dir, rd_dir) == nullptr) {
            fprintf(stderr, "openchair: hub: --capture-dir and --runtime-dir must both exist\n");
            oc_role_ctl_close(&h.ctl);
            close(sfd);
            return OC_ROLE_EXIT_CONFIG;
        }
        if (oc_role_paths_overlap(rc_dir, rd_dir)) {
            fprintf(stderr, "openchair: hub: capture dir %s overlaps runtime dir %s\n", rc_dir, rd_dir);
            oc_role_ctl_close(&h.ctl);
            close(sfd);
            return OC_ROLE_EXIT_CONFIG;
        }
        const struct oc_capture_cfg ccfg = {.dir = rc_dir,
                                            .duration_ms = o->capture_ms,
                                            .arm_timeout_ms = o->capture_arm_timeout_ms,
                                            .fresh_ms = o->capture_fresh_ms,
                                            .expected_origin = h.origin,
                                            .trace_segment_bytes = o->capture_segment_bytes,
                                            .trace_segments = o->capture_trace_segments};
        struct oc_store_report srep;
        memset(&srep, 0, sizeof srep);
        rc = oc_capture_new(&ccfg, &h.cap, &srep);
        if (h.cap == nullptr) {
            fprintf(stderr, "openchair: hub: capture setup failed (%d)\n", rc);
            oc_role_ctl_close(&h.ctl);
            close(sfd);
            return rc == -EINVAL || rc == -ENAMETOOLONG ? OC_ROLE_EXIT_CONFIG : OC_ROLE_EXIT_RUNTIME;
        }
        emit_store_recover(&h, rc_dir, &srep, rc);      /* STORE_RECOVER or STORE_OPEN_FAILED */
        h.cap_store_open = rc == 0;
        if (o->test_fsize_limit != 0 && rc == 0) {
            /* Testing control: real EFBIG from the kernel. SIGXFSZ must not kill the hub. */
            struct sigaction ign = {.sa_handler = SIG_IGN};
            sigemptyset(&ign.sa_mask);
            struct rlimit rl;
            if (sigaction(SIGXFSZ, &ign, nullptr) != 0 || getrlimit(RLIMIT_FSIZE, &rl) != 0) {
                fprintf(stderr, "openchair: hub: cannot prepare the fsize test limit\n");
                code = OC_ROLE_EXIT_RUNTIME;
            } else {
                rl.rlim_cur = (rlim_t)o->test_fsize_limit;
                if (setrlimit(RLIMIT_FSIZE, &rl) != 0)
                    code = OC_ROLE_EXIT_RUNTIME;
            }
        }
    }

    if (o->store_dir != nullptr) {
        /* S7.2: the hub's own result store. The parser excludes --capture-dir, so this
         * process is the only opener of the directory. */
        char sd[PATH_MAX], rd_dir[PATH_MAX];
        if (realpath(o->store_dir, sd) == nullptr || realpath(o->runtime_dir, rd_dir) == nullptr ||
            oc_role_paths_overlap(sd, rd_dir)) {
            fprintf(stderr, "openchair: hub: --store-dir must exist and be separate from the "
                            "runtime dir\n");
            oc_role_ctl_close(&h.ctl);
            close(sfd);
            return OC_ROLE_EXIT_CONFIG;
        }
        const struct oc_store_cfg scfg = {
            .dir = sd,
            .stream = {[OC_STREAM_EVIDENCE] = {4u << 20, 16}, [OC_STREAM_TRACE] = {2u << 20, 16}},
            .batch_records = 32, .batch_ms = 500};
        struct oc_store_report srep;
        memset(&srep, 0, sizeof srep);
        rc = oc_store_open(&scfg, &h.store, &srep);
        if (rc != 0) {
            h.store = nullptr;             /* results are then shown unsaved */
            h.store_errno = rc < 0 ? -rc : EIO;   /* A2: requested and not open: FAILED, real errno */
        }
        emit_store_recover(&h, sd, &srep, rc);
        note_diag_store_failure(&h, ev_now(&h));   /* STORE_FAIL; no-op if it opened */
        if (h.store != nullptr && emit_history(&h) != 0)
            code = OC_ROLE_EXIT_RUNTIME;
        if (h.store != nullptr && o->test_fsize_limit != 0 && code == OC_ROLE_EXIT_OK) {
            /* Testing control: a real EFBIG from the kernel; SIGXFSZ must not kill the hub. */
            struct sigaction ign = {.sa_handler = SIG_IGN};
            sigemptyset(&ign.sa_mask);
            struct rlimit rl;
            if (sigaction(SIGXFSZ, &ign, nullptr) != 0 || getrlimit(RLIMIT_FSIZE, &rl) != 0) {
                code = OC_ROLE_EXIT_RUNTIME;
            } else {
                rl.rlim_cur = (rlim_t)o->test_fsize_limit;
                if (setrlimit(RLIMIT_FSIZE, &rl) != 0)
                    code = OC_ROLE_EXIT_RUNTIME;
            }
        }
    }

    if (code == OC_ROLE_EXIT_OK && o->fusion_test_begin_ms != 0) {
        /* Defence in depth: the parser already refuses this outside --input sim. */
        const struct oc_ctrl_def *def = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
        struct oc_dsess_cfg dc;
        memset(&dc, 0, sizeof dc);
        dc.def = def;
        oc_fusion_cfg_default(&dc.fusion);
        oc_diag_cfg_default(&dc.diag);
        dc.input_origin = h.origin;
        dc.calibration_validated = false;      /* every device threshold is [MEASURE] */
        dc.session_id = o->session_id;
        dc.hub_instance = o->instance;
        rc = def != nullptr && generator_fits(&def->profile) && h.origin == OC_ORIGIN_SIMULATED &&
                     !o->supervised
                 ? oc_dsess_init(&h.ds, &dc)
                 : -EINVAL;
        if (rc != 0) {
            fprintf(stderr, "openchair: hub: fusion test setup refused (%d): SIMULATED and "
                            "--unsupervised-test only\n", rc);
            oc_role_ctl_close(&h.ctl);
            oc_capture_free(h.cap);
            (void)oc_store_close(h.store);
            close(sfd);
            return OC_ROLE_EXIT_CONFIG;
        }
        h.fus_on = true;
        h.fus_seen_state = OC_FUS_IDLE;
    }

    static struct oc_hub hub;            /* large; zero-initialized, one per process */
    if (o->supervised) {
        /* Authorization arrives only as AUTHORIZE over fd 3. */
        cfg.initial[OC_SOURCE_LIGHT].authorized = false;
        cfg.initial[OC_SOURCE_DISTANCE].authorized = false;
    }
    rc = oc_hub_init(&hub, &cfg);
    h.hub = &hub;
    if (rc != 0) {
        fprintf(stderr, "openchair: hub: oc_hub_init failed (%d)\n", rc);
        (void)oc_role_ctl_event(&h.ctl, ev_now(&h), OC_CTL_EV_FATAL, 0,
                                rc == -EINVAL || rc == -ENAMETOOLONG ? OC_ROLE_EXIT_CONFIG : OC_ROLE_EXIT_RUNTIME,
                                -rc > 0 && -rc <= (int)OC_CTL_MAX_ERRNO ? (uint64_t)-rc : 0);
        oc_role_ctl_close(&h.ctl);
        oc_capture_free(h.cap);
        (void)oc_store_close(h.store);
        close(sfd);
        return rc == -EINVAL || rc == -ENAMETOOLONG ? OC_ROLE_EXIT_CONFIG : OC_ROLE_EXIT_RUNTIME;
    }

    if (code == OC_ROLE_EXIT_OK && o->ui != OC_UI_OFF) {
        /* S9.2: the UI runs in this loop. If it cannot start, the hub runs headless.
         * S10.1: with --ui-in/--ui-out (always under the supervisor) on endpoints this
         * process opens and owns; otherwise on stdin/stderr. */
        int in_fd = STDIN_FILENO, out_fd = STDERR_FILENO;
        const char *why = nullptr;
        rc = 0;
        if (oc_ui_is_pitft(o->ui)) {
            rc = ui_open_pitft(&h, o, &why);
            if (rc != 0)
                (void)oc_runlog_line(&h.log, "UI_FAIL reason=open device=%s errno=%d (running headless)", why,
                                     -rc);
        } else if (o->ui_in != nullptr) {
            rc = open_ui_endpoint(o->ui_in, O_RDONLY);
            if (rc >= 0) {
                h.ui_in_fd = rc;
                rc = open_ui_endpoint(o->ui_out, O_WRONLY);
                if (rc >= 0)
                    h.ui_out_fd = rc;
                else
                    why = "out";
            } else {
                why = "in";
            }
            if (rc < 0) {
                (void)oc_runlog_line(&h.log, "UI_FAIL reason=open endpoint=%s errno=%d (running headless)", why,
                                     -rc);
                ui_close_endpoints(&h);
            } else {
                in_fd = h.ui_in_fd;
                out_fd = h.ui_out_fd;
                rc = 0;
            }
        }
        if (rc == 0) {
            size_t nd = 0;
            const struct oc_ctrl_def *reg = oc_ctrl_registry(&nd);
            const uint8_t mode = o->ui == OC_UI_PITFT    ? OC_HUB_UI_PITFT
                                 : o->ui == OC_UI_PITFT3 ? OC_HUB_UI_PITFT3
                                 : o->ui == OC_UI_CLI3   ? OC_HUB_UI_CLI3
                                                         : OC_HUB_UI_CLI;
            const bool phys = oc_ui_is_pitft(o->ui);
            const struct oc_hub_ui_cfg uc = {
                .mode = mode, .origin = h.origin,
                .session_id = o->session_id, .in_fd = phys ? -1 : in_fd, .screen_fd = phys ? -1 : out_fd,
                .fb = phys ? &h.ui_fb : nullptr, .gpio = phys ? &h.ui_gpio : nullptr, .defs = reg,
                .n_defs = nd,
                .ops = {.ctx = &h, .bind = ui_bind, .begin = ui_begin, .cancel = ui_cancel,
                        .attempt = ui_attempt, .report = ui_report},
                .hist = h.hist, .n_hist = h.n_hist};
            rc = oc_hub_ui_init(&h.ui, &uc);
            h.ui_on = rc == 0;
            if (h.ui_on)
                (void)oc_runlog_line(&h.log,
                                     "UI_START mode=%s keys=%.120s screen=%.120s cols=%u rows=%u cached=%zu stale=%llu "
                                     "stale_capped=%d",
                                     oc_ui_kind_name(o->ui),
                                     phys ? o->ui_gpio : o->ui_in != nullptr ? o->ui_in : "stdin",
                                     phys ? o->ui_fb : o->ui_out != nullptr ? o->ui_out : "stderr", h.ui.d.cols, h.ui.d.rows, h.n_hist,
                                     (unsigned long long)h.ui.st.stale_discarded, h.ui.st.discard_capped);
            else {
                (void)oc_runlog_line(&h.log, "UI_FAIL reason=init rc=%d (running headless)", rc);
                ui_close_endpoints(&h);
            }
        }
    }

    struct rlimit saved_nofile;
    bool limit_lowered = false;
    if (o->fd_headroom >= 0) {
        rc = apply_fd_headroom(o->fd_headroom, &saved_nofile);
        limit_lowered = rc == 0;
        if (rc != 0) {
            fprintf(stderr, "openchair: hub: fd headroom failed (%d)\n", rc);
            code = OC_ROLE_EXIT_RUNTIME;
        }
    }
    if (code == OC_ROLE_EXIT_OK) {
        char li[16] = "none", di[16] = "none";
        if (o->have_light_instance)
            snprintf(li, sizeof li, "%u", o->light_instance);
        if (o->have_distance_instance)
            snprintf(di, sizeof di, "%u", o->distance_instance);
        if (o->supervised)
            rc = oc_runlog_critical(&h.log, OC_HUB_ROLE_CRITICAL_MS,
                                    "READY role=hub origin=%s pid=%d socket=%s authz=SUPERVISOR "
                                    "session=%llx inst=%u",
                                    h.origin_name, (int)getpid(), path, (unsigned long long)o->session_id,
                                    o->instance);
        else
            rc = oc_runlog_critical(&h.log, OC_HUB_ROLE_CRITICAL_MS,
                                    "READY role=hub origin=%s pid=%d socket=%s "
                                    "authz=TEST-CONFIG-NOT-SUPERVISOR session=%llx light_inst=%s "
                                    "dist_inst=%s",
                                    h.origin_name, (int)getpid(), path, (unsigned long long)o->session_id, li, di);
        if (rc == 0)
            (void)oc_role_ctl_event(&h.ctl, ev_now(&h), OC_CTL_EV_READY, 0, 0, 0);
        if (rc != 0) {
            fprintf(stderr, "openchair: hub: READY not delivered (%d)\n", rc);
            code = OC_ROLE_EXIT_RUNTIME;
        }
    }
    if (code == OC_ROLE_EXIT_OK)
        code = hub_loop(&h, &hub, o, sfd, &clk);

    finish_and_report(&h);                /* no-op unless a capture exists and was not yet reported */
    fusion_report(&h);                    /* a terminal fusion result reached in the last dispatch */
    if (h.fus_report_rc != 0) {
        fprintf(stderr, "openchair: hub: FUSRESULT not delivered (%d)\n", h.fus_report_rc);
        if (code == OC_ROLE_EXIT_OK)
            code = OC_ROLE_EXIT_RUNTIME;
    }
    if (h.cap_report_rc != 0) {
        fprintf(stderr, "openchair: hub: capture report not delivered (%d)\n", h.cap_report_rc);
        if (code == OC_ROLE_EXIT_OK)
            code = OC_ROLE_EXIT_RUNTIME;
    }
    if (limit_lowered)                   /* give back the descriptors needed for orderly exit work */
        (void)setrlimit(RLIMIT_NOFILE, &saved_nofile);

    /* Final snapshot BEFORE shutdown (shutdown marks every source down). */
    lat_flush(&h, OC_SOURCE_LIGHT, "final");
    lat_flush(&h, OC_SOURCE_DISTANCE, "final");
    for (unsigned s = OC_SOURCE_LIGHT; s <= OC_SOURCE_DISTANCE; s++) {
        rc = fmt_src(&h, &hub, s, true);
        if (rc != 0) {
            fprintf(stderr, "openchair: hub: final SRC not delivered (%d)\n", rc);
            if (code == OC_ROLE_EXIT_OK)
                code = OC_ROLE_EXIT_RUNTIME;
        }
    }
    emit_fusion_status(&h);
    fmt_hub_stat(&h, &hub, "FINAL");
    oc_hub_shutdown(&hub);
    rc = oc_runlog_critical(&h.log, OC_HUB_ROLE_CRITICAL_MS,
                            "SUMMARY role=hub origin=%s exit=%d log_dropped=%llu", h.origin_name, code,
                            (unsigned long long)h.log.dropped);
    if (rc != 0) {
        fprintf(stderr, "openchair: hub: SUMMARY not delivered (%d)\n", rc);
        if (code == OC_ROLE_EXIT_OK)
            code = OC_ROLE_EXIT_RUNTIME;
    }
    if (h.store != nullptr) {
        /* Stage 2A A2/A3: closed BEFORE the final heartbeat, so a close failure reaches the
         * supervisor twice: as STORE_FAIL and in the final STOPPING heartbeat's status bits
         * (STORE_FAILED). A clean close leaves no claim (neither bit). */
        int crc = oc_store_close(h.store);     /* syncs and seals; frees either way */
        h.store = nullptr;
        if (crc != 0 && h.store_errno == 0)
            h.store_errno = crc < 0 ? -crc : EIO;
        (void)oc_runlog_critical(&h.log, OC_HUB_ROLE_CRITICAL_MS,
                                 "STORE_CLOSE rc=%d diag_saved=%llu diag_unsaved=%llu diag_quota=%llu inst=%u",
                                 crc, (unsigned long long)h.diag_saved, (unsigned long long)h.diag_unsaved,
                                 (unsigned long long)h.diag_quota, h.opts->instance);
        note_diag_store_failure(&h, ev_now(&h));
    }
    if (h.ctl.enabled) {
        uint64_t c5[5] = {0};
        hub_counters(&h, &hub, c5);
        oc_role_ctl_heartbeat_now(&h.ctl, ev_now(&h), OC_CTL_STATE_STOPPING, c5);
        if (code != OC_ROLE_EXIT_OK)
            (void)oc_role_ctl_event(&h.ctl, ev_now(&h), OC_CTL_EV_FATAL, 0, (uint64_t)code, 0);
    }
    ui_stat(&h, "FINAL");
    oc_hub_ui_close(&h.ui);               /* restores stdin's flags (no-op on owned endpoints) */
    ui_close_endpoints(&h);
    oc_role_ctl_close(&h.ctl);
    close(sfd);
    oc_capture_free(h.cap);
    oc_runlog_restore(&h.log);
    return code;
}
