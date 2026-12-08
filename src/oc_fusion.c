/* oc_fusion: position-gated diagnostic capture (S6.1, #34). Contract and
 * rules: include/oc_fusion.h. Pure and deterministic; fixed-size state. */
#include "oc_fusion.h"

#include <errno.h>
#include <string.h>

/* Placeholders [MEASURE]/[REVIEW]; see the header. */
#define DEF_ARM_TIMEOUT_NS 10000000000ull
#define DEF_MAX_ARRIVAL_NS 300000000ull
#define DEF_DIST_MAX_GAP_NS 400000000ull
#define DEF_OPTIC_SILENCE_NS 200000000ull
#define DEF_DRIFT_MM 8

static bool active(uint8_t s)
{
    return s == OC_FUS_ARMING || s == OC_FUS_CAPTURING || s == OC_FUS_CLOSING;
}

static bool capturing(uint8_t s)
{
    return s == OC_FUS_CAPTURING || s == OC_FUS_CLOSING;
}

static bool dur_ok(uint64_t d)
{
    return d >= 1 && d <= OC_FUSION_MAX_DURATION_NS;
}

static bool origin_ok(uint8_t o)
{
    return o == OC_ORIGIN_LIVE || o == OC_ORIGIN_SIMULATED || o == OC_ORIGIN_REPLAYED;
}

/* now - since > limit, for since <= now; false if since is later than now. */
static bool elapsed_gt(uint64_t now, uint64_t since, uint64_t limit)
{
    return now > since && now - since > limit;
}

void oc_fusion_cfg_default(struct oc_fusion_cfg *c)
{
    if (c == nullptr)
        return;
    memset(c, 0, sizeof *c);
    oc_flash_cfg_default(&c->flash);
    c->pos = (struct oc_position_cfg)OC_POSITION_CFG_DEFAULT;
    c->arm_timeout_ns = DEF_ARM_TIMEOUT_NS;
    c->max_arrival_age_ns = DEF_MAX_ARRIVAL_NS;
    c->dist_max_gap_ns = DEF_DIST_MAX_GAP_NS;
    c->optic_max_silence_ns = DEF_OPTIC_SILENCE_NS;
    c->capture_max_drift_mm = DEF_DRIFT_MM;
    c->required_origin = OC_ORIGIN_LIVE;
}

int oc_fusion_cfg_check(const struct oc_fusion_cfg *c)
{
    if (c == nullptr || oc_flash_cfg_check(&c->flash) != 0)
        return -EINVAL;
    const struct oc_position_cfg *p = &c->pos;
    if (p->min_mm < 0 || p->max_mm > OC_FUSION_DIST_MM_MAX || p->min_mm > p->max_mm ||
        p->max_spread_mm < 0 || p->window_n < 1 || p->window_n > OC_POSITION_WINDOW_MAX ||
        !dur_ok(p->max_age_ns))
        return -EINVAL;
    if (!dur_ok(c->arm_timeout_ns) || !dur_ok(c->max_arrival_age_ns) ||
        !dur_ok(c->dist_max_gap_ns) || !dur_ok(c->optic_max_silence_ns))
        return -EINVAL;
    if (c->capture_max_drift_mm < 0 || !origin_ok(c->required_origin))
        return -EINVAL;
    return 0;
}

static void result_reset(struct oc_fusion *f, uint32_t attempt)
{
    memset(&f->res, 0, sizeof f->res);
    f->res.state = f->state;
    f->res.attempt = attempt;
    f->res.origin = OC_ORIGIN_NONE;
}

int oc_fusion_init(struct oc_fusion *f, const struct oc_fusion_cfg *cfg)
{
    if (f == nullptr || oc_fusion_cfg_check(cfg) != 0)
        return -EINVAL;
    memset(f, 0, sizeof *f);
    f->cfg = *cfg;
    if (oc_flash_init(&f->flash, &cfg->flash, 0) != 0 ||
        oc_position_init(&f->pos, &cfg->pos) != 0) {
        memset(f, 0, sizeof *f);   /* cfg was checked, so unreachable; leave nothing half-set */
        return -EINVAL;
    }
    f->state = OC_FUS_IDLE;
    result_reset(f, 0);
    return 0;
}

/* Accepts now if it does not go backwards. */
static bool now_ok(const struct oc_fusion *f, uint64_t now)
{
    return !f->have_now || now >= f->last_now;
}

static void set_now(struct oc_fusion *f, uint64_t now)
{
    f->have_now = true;
    f->last_now = now;
}

static void window_reset(struct oc_fusion *f)
{
    oc_position_reset(&f->pos);
    f->stats.window_resets++;
}

static void finish(struct oc_fusion *f, uint8_t state, uint8_t reason, uint8_t detail,
                   uint64_t now)
{
    f->state = state;
    f->res.state = state;
    f->res.reason = reason;
    f->res.detail = detail;
    f->res.t_decided_ns = now;
    if (f->res.t_capture_ns != 0)
        f->res.flash = *oc_flash_result(&f->flash);
    if (state == OC_FUS_ACCEPTED)
        f->stats.accepted++;
    else if (state == OC_FUS_CANCELLED)
        f->stats.cancelled++;
    else if (reason < OC_FUR_COUNT)
        f->stats.rejected[reason]++;
}

static void reject(struct oc_fusion *f, uint8_t reason, uint8_t detail, uint64_t now)
{
    finish(f, OC_FUS_REJECTED, reason, detail, now);
}

int oc_fusion_begin(struct oc_fusion *f, uint64_t now_ns)
{
    if (f == nullptr || !now_ok(f, now_ns))
        return -EINVAL;
    if (active(f->state))
        return -EBUSY;
    set_now(f, now_ns);
    f->state = OC_FUS_ARMING;
    result_reset(f, f->res.attempt + 1u);
    f->res.t_request_ns = now_ns;
    f->cov_last_t = 0;
    window_reset(f);
    f->stats.attempts++;
    return 0;
}

int oc_fusion_cancel(struct oc_fusion *f, uint64_t now_ns)
{
    if (f == nullptr || !now_ok(f, now_ns))
        return -EINVAL;
    if (!active(f->state))
        return -EALREADY;
    set_now(f, now_ns);
    finish(f, OC_FUS_CANCELLED, OC_FUR_CANCELLED, 0, now_ns);
    return 0;
}

/* ---- readiness ---- */

static bool light_fresh(const struct oc_fusion *f, uint64_t now)
{
    return f->light.have_last && !elapsed_gt(now, f->light.last_t, f->cfg.optic_max_silence_ns);
}

static uint32_t not_ready(const struct oc_fusion *f, uint64_t now,
                          struct oc_position_verdict *pv)
{
    uint32_t m = 0;
    if (!f->light.up)
        m |= OC_FNR_LIGHT_DOWN;
    if (!f->dist.up)
        m |= OC_FNR_DISTANCE_DOWN;
    if (!light_fresh(f, now))
        m |= OC_FNR_LIGHT_STALE;
    else if (!f->light.last_valid)
        m |= OC_FNR_LIGHT_INVALID;
    (void)oc_position_eval(&f->pos, now, pv);
    if (pv->state != OC_POS_STABLE)
        m |= OC_FNR_POSITION;
    /* PROVENANCE reports a known wrong origin only. Missing data is already
     * reported by the bits above (a fresh light sample needs a key, a STABLE
     * window a distance key), so readiness still requires both. */
    const uint8_t want = f->cfg.required_origin;
    if ((f->light.key.valid && f->light.key.origin != want) ||
        (f->dist.key.valid && f->dist.key.origin != want) ||
        (pv->origin != OC_ORIGIN_NONE && pv->origin != want))
        m |= OC_FNR_PROVENANCE;
    if (f->light.key.valid && f->dist.key.valid &&
        f->light.key.session_id != f->dist.key.session_id)
        m |= OC_FNR_SESSION_MISMATCH;
    return m;
}

int oc_fusion_status(const struct oc_fusion *f, uint64_t now_ns, struct oc_fusion_status *out)
{
    if (f == nullptr || out == nullptr)
        return -EINVAL;
    memset(out, 0, sizeof *out);
    out->state = f->state;
    out->not_ready = not_ready(f, now_ns, &out->position);
    (void)oc_flash_quality(&f->flash, &out->optic);
    out->optic_age_ns = !f->light.have_last ? UINT64_MAX
                        : now_ns > f->light.last_t ? now_ns - f->light.last_t : 0;
    return 0;
}

/* ARMING -> CAPTURING if everything holds at `now` (header: ARMING). The
 * window holds only post-request samples, so its newest is the anchor. */
static void try_start(struct oc_fusion *f, uint64_t now)
{
    struct oc_position_verdict pv;
    if (f->state != OC_FUS_ARMING || not_ready(f, now, &pv) != 0 || !f->dist.have_last)
        return;
    if (f->light.last_t == UINT64_MAX)
        return;   /* t_optic = last + 1 would wrap; cannot start */
    const uint64_t anchor = f->dist.last_t;
    uint64_t t_optic = now;
    if (f->light.last_t >= t_optic)
        t_optic = f->light.last_t + 1u;
    if (oc_flash_begin(&f->flash, t_optic) != 0)
        return;   /* NULL only; unreachable */
    f->state = OC_FUS_CAPTURING;
    f->res.state = f->state;
    f->res.t_capture_ns = t_optic;
    f->res.t_anchor_ns = anchor;
    f->res.light = f->light.key;
    f->res.distance = f->dist.key;
    f->res.origin = f->light.key.origin;   /* == dist origin == required */
    f->res.position = pv;
    f->res.dist_covering = 1;
    f->res.dist_min_mm = f->res.dist_max_mm = f->dist_last_mm;
    f->cov_last_t = anchor;
}

/* Deadlines at the start of every call (header: Deadlines). */
static void check_deadlines(struct oc_fusion *f, uint64_t now)
{
    const struct oc_fusion_cfg *c = &f->cfg;
    if (f->state == OC_FUS_ARMING) {
        if (elapsed_gt(now, f->res.t_request_ns, c->arm_timeout_ns))
            reject(f, OC_FUR_ARM_TIMEOUT, 0, now);
        return;
    }
    if (!capturing(f->state))
        return;
    if (elapsed_gt(now, f->cov_last_t, c->dist_max_gap_ns + c->max_arrival_age_ns)) {
        reject(f, OC_FUR_DISTANCE_SILENT, 0, now);
        return;
    }
    if (f->state != OC_FUS_CAPTURING)
        return;
    if (elapsed_gt(now, f->light.last_t, c->optic_max_silence_ns)) {
        reject(f, OC_FUR_OPTICAL_SILENT, 0, now);
        return;
    }
    (void)oc_flash_tick(&f->flash, now);
    const struct oc_flash_result *fr = oc_flash_result(&f->flash);
    if (fr->verdict == OC_FLASH_REJECTED)
        reject(f, OC_FUR_OPTICAL, fr->reason, now);
}

/* ---- per-sample handling ---- */

static bool key_eq(const struct oc_fusion_key *a, const struct oc_fusion_key *b)
{
    return a->valid && b->valid && a->session_id == b->session_id &&
           a->instance == b->instance && a->generation == b->generation &&
           a->origin == b->origin;
}

/* Checks 1-3 of the header, common to both sources. Returns the rejection
 * reason or OC_FUR_NONE. Updates the source's key on an identity change. */
static uint8_t common_checks(struct oc_fusion *f, struct oc_fusion_src *src,
                             const struct oc_hub_sample_info *i, uint64_t now)
{
    const uint64_t t = i->sample->t_mono_ns;
    if (t > now) {
        f->stats.future_ts++;
        return OC_FUR_TIMESTAMP_INVALID;
    }
    if (now - t > f->cfg.max_arrival_age_ns) {
        f->stats.stale_backlog++;
        return OC_FUR_STALE_BACKLOG;
    }
    const struct oc_fusion_key k = {.valid = true, .session_id = i->session_id,
                                    .instance = i->instance, .generation = i->generation,
                                    .origin = i->origin};
    if (!key_eq(&src->key, &k)) {
        const bool had = src->key.valid;
        src->key = k;
        src->have_last = false;
        if (had) {
            f->stats.identity_changes++;
            return OC_FUR_IDENTITY_CHANGED;
        }
    }
    return OC_FUR_NONE;
}

static void accept(struct oc_fusion *f, uint64_t t_close, uint64_t now)
{
    f->res.t_close_ns = t_close;
    finish(f, OC_FUS_ACCEPTED, OC_FUR_NONE, 0, now);
}

static void on_light(struct oc_fusion *f, const struct oc_hub_sample_info *i, uint64_t now)
{
    const struct oc_sample *s = i->sample;
    const uint8_t r = common_checks(f, &f->light, i, now);
    if (r == OC_FUR_IDENTITY_CHANGED) {
        if (capturing(f->state))
            reject(f, r, OC_SOURCE_LIGHT, now);
        /* the new stream is still pushed: oc_pulse resets on the new key */
    } else if (r != OC_FUR_NONE) {
        f->light.last_valid = false;
        if (capturing(f->state))
            reject(f, r, OC_SOURCE_LIGHT, now);
        return;   /* not pushed; oc_pulse sees the seq gap next time */
    }
    const struct oc_optic_key k = {.session_id = i->session_id, .instance = i->instance,
                                   .origin = i->origin};
    if (oc_flash_push(&f->flash, &k, s) != 0) {
        /* inputs were validated by the caller path; treat as unusable */
        f->light.last_valid = false;
        if (capturing(f->state))
            reject(f, OC_FUR_OPTICAL, OC_FR_NONE, now);
        return;
    }
    f->light.have_last = true;
    f->light.last_t = s->t_mono_ns;
    f->light.last_valid =
        s->status == OC_ST_OK && s->value < f->cfg.flash.pulse.optical_sat_counts;

    if (f->state != OC_FUS_CAPTURING)
        return;
    const struct oc_flash_result *fr = oc_flash_result(&f->flash);
    if (fr->verdict == OC_FLASH_REJECTED) {
        reject(f, OC_FUR_OPTICAL, fr->reason, now);
    } else if (fr->verdict == OC_FLASH_CANDIDATE) {
        f->res.t_candidate_ns = fr->t_verdict_ns;
        if (f->cov_last_t >= fr->t_verdict_ns) {
            accept(f, f->cov_last_t, now);
        } else {
            f->state = OC_FUS_CLOSING;
            f->res.state = f->state;
        }
    }
}

/* Distance check 4 (continuity). Returns DISCONTINUITY or NONE. */
static uint8_t continuity_check(struct oc_fusion *f, const struct oc_hub_sample_info *i)
{
    const struct oc_sample *s = i->sample;
    if (i->gap != 0 || i->ts_backwards ||
        (f->dist.have_last && s->t_mono_ns < f->dist.last_t)) {
        f->stats.discontinuities++;
        return OC_FUR_DISTANCE_DISCONTINUITY;
    }
    return OC_FUR_NONE;
}

/* Distance check 5 (domain): an OK value oc_position cannot hold. */
static bool out_of_domain(const struct oc_sample *s)
{
    return s->status == OC_ST_OK && (s->value < 0 || s->value > OC_FUSION_DIST_MM_MAX);
}

/* Coverage rules for one pushed, checked distance sample (CAPTURING/CLOSING). */
static void cover(struct oc_fusion *f, const struct oc_sample *s, uint64_t now)
{
    const struct oc_fusion_cfg *c = &f->cfg;
    const uint64_t t = s->t_mono_ns;
    const uint64_t spacing = t - f->cov_last_t;    /* t >= cov_last_t: checked above */
    if (spacing > c->dist_max_gap_ns) {
        reject(f, OC_FUR_DISTANCE_COVERAGE_GAP, 0, now);
        return;
    }
    struct oc_position_verdict pv;
    (void)oc_position_eval(&f->pos, now, &pv);
    f->res.position = pv;
    if (pv.state != OC_POS_STABLE) {
        reject(f, OC_FUR_POSITION, pv.state, now);
        return;
    }
    if (s->value < f->res.dist_min_mm)
        f->res.dist_min_mm = s->value;
    if (s->value > f->res.dist_max_mm)
        f->res.dist_max_mm = s->value;
    if (spacing > f->res.dist_max_spacing_ns)
        f->res.dist_max_spacing_ns = spacing;
    f->res.dist_covering++;
    f->cov_last_t = t;
    /* both in 0..255, so the difference cannot overflow */
    if (f->res.dist_max_mm - f->res.dist_min_mm > c->capture_max_drift_mm) {
        reject(f, OC_FUR_POSITION_DRIFT, 0, now);
        return;
    }
    if (f->state == OC_FUS_CLOSING && t >= f->res.t_candidate_ns)
        accept(f, t, now);
}

/* Every state: a sample that fails a check is never pushed; an identity
 * change or discontinuity restarts the window with this sample. During a
 * capture the same conditions reject first; monitoring then continues.
 *
 * Domain (Stage 2A A1): check 5 runs on EVERY sample that would otherwise be
 * pushed, including the two restart paths (new identity, discontinuity), so
 * no out-of-domain value reaches oc_position_push. Simultaneous violations:
 * the terminal reason keeps the precedence identity > discontinuity > domain;
 * out_of_domain is still counted (once per sample); the sample is not pushed,
 * so the window restarts at the next in-domain sample of the stream. Samples
 * refused by checks 1-2 (timestamp, backlog) are not domain-checked: their
 * value is never looked at. */
static void on_distance(struct oc_fusion *f, const struct oc_hub_sample_info *i, uint64_t now)
{
    const struct oc_sample *s = i->sample;

    if (f->state == OC_FUS_ARMING && s->t_mono_ns < f->res.t_request_ns) {
        f->stats.pre_request_discarded++;
        return;
    }
    uint8_t r = common_checks(f, &f->dist, i, now);
    uint8_t detail = OC_SOURCE_DISTANCE;
    bool restart = false;   /* push this sample as the start of a new window */
    if (r == OC_FUR_IDENTITY_CHANGED) {
        restart = true;
    } else if (r == OC_FUR_NONE) {
        r = continuity_check(f, i);
        detail = 0;
        restart = r == OC_FUR_DISTANCE_DISCONTINUITY;
    }
    if ((r == OC_FUR_NONE || restart) && out_of_domain(s)) {
        f->stats.out_of_domain++;
        restart = false;                 /* reset, but never push this value */
        if (r == OC_FUR_NONE) {
            r = OC_FUR_DISTANCE_OUT_OF_DOMAIN;
            detail = 0;
        }
    }
    if (r != OC_FUR_NONE) {
        window_reset(f);
        if (capturing(f->state))
            reject(f, r, detail, now);
        if (!restart) {
            f->dist.have_last = false;
            return;
        }
    }
    if (oc_position_push(&f->pos, s) != 0) {
        /* Defensive only: every check oc_position applies was applied above.
         * Kept so a future mismatch fails closed (window reset, attempt
         * rejected) instead of using a rejected sample. */
        window_reset(f);
        f->dist.have_last = false;
        if (capturing(f->state))
            reject(f, OC_FUR_DISTANCE_DISCONTINUITY, 0, now);
        return;
    }
    f->dist.have_last = true;
    f->dist.last_t = s->t_mono_ns;
    f->dist_last_mm = s->status == OC_ST_OK ? s->value : 0;
    if (capturing(f->state))
        cover(f, s, now);
}

int oc_fusion_on_sample(struct oc_fusion *f, const struct oc_hub_sample_info *i,
                        uint64_t now_ns)
{
    if (f == nullptr || i == nullptr || i->sample == nullptr || !now_ok(f, now_ns))
        return -EINVAL;
    const struct oc_sample *s = i->sample;
    if (oc_sample_validate(s) != 0 || s->source != i->source || s->origin != i->origin ||
        (s->source != OC_SOURCE_LIGHT && s->source != OC_SOURCE_DISTANCE))
        return -EINVAL;
    set_now(f, now_ns);
    check_deadlines(f, now_ns);
    if (s->source == OC_SOURCE_LIGHT) {
        f->stats.light_samples++;
        on_light(f, i, now_ns);
    } else {
        f->stats.distance_samples++;
        on_distance(f, i, now_ns);
    }
    try_start(f, now_ns);
    return 0;
}

int oc_fusion_on_event(struct oc_fusion *f, const struct oc_hub_event *e, uint64_t now_ns)
{
    if (f == nullptr || e == nullptr || !now_ok(f, now_ns))
        return -EINVAL;
    set_now(f, now_ns);
    check_deadlines(f, now_ns);
    if (e->kind != OC_HUB_EV_SOURCE_UP && e->kind != OC_HUB_EV_SOURCE_DOWN)
        return 0;
    struct oc_fusion_src *src;
    uint8_t lost;
    if (e->source == OC_SOURCE_LIGHT) {
        src = &f->light;
        lost = OC_FUR_LIGHT_LOST;
    } else if (e->source == OC_SOURCE_DISTANCE) {
        src = &f->dist;
        lost = OC_FUR_DISTANCE_LOST;
    } else {
        return 0;
    }
    if (capturing(f->state))
        reject(f, lost, 0, now_ns);
    src->up = e->kind == OC_HUB_EV_SOURCE_UP;
    src->have_last = false;            /* freshness must come from the new connection */
    src->last_valid = false;
    if (src == &f->dist)
        window_reset(f);
    try_start(f, now_ns);
    return 0;
}

int oc_fusion_tick(struct oc_fusion *f, uint64_t now_ns)
{
    if (f == nullptr || !now_ok(f, now_ns))
        return -EINVAL;
    set_now(f, now_ns);
    check_deadlines(f, now_ns);
    try_start(f, now_ns);
    return 0;
}

const struct oc_fusion_result *oc_fusion_result(const struct oc_fusion *f)
{
    return f == nullptr ? nullptr : &f->res;
}

const struct oc_fusion_stats *oc_fusion_stats(const struct oc_fusion *f)
{
    return f == nullptr ? nullptr : &f->stats;
}

const char *oc_fusion_state_name(uint8_t state)
{
    static const char *const n[] = {"?", "IDLE", "ARMING", "CAPTURING", "CLOSING",
                                    "ACCEPTED", "REJECTED", "CANCELLED"};
    return state < sizeof n / sizeof n[0] ? n[state] : "?";
}

const char *oc_fusion_reason_name(uint8_t reason)
{
    static const char *const n[] = {
        "NONE", "CANCELLED", "ARM_TIMEOUT", "LIGHT_LOST", "DISTANCE_LOST", "POSITION",
        "POSITION_DRIFT", "DISTANCE_DISCONTINUITY", "DISTANCE_OUT_OF_DOMAIN",
        "DISTANCE_COVERAGE_GAP", "DISTANCE_SILENT", "OPTICAL_SILENT", "OPTICAL",
        "IDENTITY_CHANGED", "TIMESTAMP_INVALID", "STALE_BACKLOG"};
    static_assert(sizeof n / sizeof n[0] == OC_FUR_COUNT);
    return reason < sizeof n / sizeof n[0] ? n[reason] : "?";
}
