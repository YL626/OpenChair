/* oc_flash: flash-pattern recognition over oc_pulse output (S5.2, #33).
 * Contract, pattern class, precedence and limitations: include/oc_flash.h. */

#include "oc_flash.h"

#include <errno.h>
#include <string.h>

void oc_flash_cfg_default(struct oc_flash_cfg *c)
{
    if (c == NULL)
        return;
    memset(c, 0, sizeof *c);
    oc_pulse_cfg_default(&c->pulse);
    c->capture_max_ns = OC_FLASH_DEFAULT_CAPTURE_NS;
    c->agree_cycles = OC_FLASH_DEFAULT_AGREE;
    c->min_samples = OC_FLASH_DEFAULT_MIN_SAMPLES;
    /* c->prof stays zero: there is no built-in controller profile. */
}

int oc_flash_cfg_check(const struct oc_flash_cfg *c)
{
    if (c == NULL || oc_pulse_cfg_check(&c->pulse) != 0)
        return -EINVAL;
    const struct oc_flash_profile *p = &c->prof;
    if (p->on_min_ns == 0 || p->on_min_ns > p->on_max_ns ||
        p->gap_min_ns == 0 || p->gap_min_ns > p->gap_max_ns ||
        p->gap_max_ns >= p->group_gap_min_ns ||
        p->group_gap_min_ns > p->group_gap_max_ns ||
        p->group_gap_max_ns >= p->cycle_gap_min_ns ||
        p->cycle_gap_min_ns > p->cycle_gap_max_ns ||
        p->on_max_ns >= c->pulse.max_high_ns)
        return -EINVAL;
    if (c->min_samples < 2)
        return -EINVAL;
    uint64_t res = (uint64_t)c->min_samples * c->pulse.nominal_period_ns;
    if (p->on_min_ns < res || p->gap_min_ns < res)
        return -EINVAL;
    if (p->max_groups < 1 || p->max_groups > OC_FLASH_MAX_GROUPS ||
        p->max_flashes < 1 || p->max_flashes > OC_FLASH_MAX_FLASHES ||
        c->agree_cycles < 2 || c->agree_cycles > OC_FLASH_MAX_AGREE ||
        c->capture_max_ns == 0 || c->capture_max_ns > OC_FLASH_CAPTURE_MAX_NS)
        return -EINVAL;
    return 0;
}

static void range_reset(struct oc_flash_range *r)
{
    r->lo = UINT64_MAX;
    r->hi = 0;
}

static void range_add(struct oc_flash_range *r, uint64_t lo, uint64_t hi)
{
    if (lo < r->lo)
        r->lo = lo;
    if (hi > r->hi)
        r->hi = hi;
}

static void attempt_reset(struct oc_flash *f, uint64_t t_start_ns)
{
    memset(&f->res, 0, sizeof f->res);
    f->res.verdict = OC_FLASH_PENDING;
    f->res.t_start_ns = t_start_ns;
    range_reset(&f->res.on);
    range_reset(&f->res.gap);
    range_reset(&f->res.group_gap);
    range_reset(&f->res.cycle_gap);
    f->phase = OC_FP_SEEK;
    f->dark_valid = false;
    f->dark_from = f->dark_from_early = 0;
    f->dark_n = 0;
    memset(&f->cur, 0, sizeof f->cur);
    f->cur_first_rise = 0;
    f->have_ref = false;
    memset(&f->ref, 0, sizeof f->ref);
    f->run = 0;
    f->run_first_rise = 0;
    f->synced_ever = false;
    f->boundary_after_cycle = false;
    f->cur_consecutive = false;
}

int oc_flash_init(struct oc_flash *f, const struct oc_flash_cfg *cfg,
                  uint64_t t_start_ns)
{
    if (f == NULL || oc_flash_cfg_check(cfg) != 0)
        return -EINVAL;
    memset(f, 0, sizeof *f);
    f->cfg = *cfg;
    if (oc_pulse_init(&f->pulse, &cfg->pulse) != 0)
        return -EINVAL;   /* unreachable: cfg checked above */
    attempt_reset(f, t_start_ns);
    return 0;
}

int oc_flash_begin(struct oc_flash *f, uint64_t t_start_ns)
{
    if (f == NULL)
        return -EINVAL;
    attempt_reset(f, t_start_ns);
    return 0;
}

static bool same_key(const struct oc_optic_key *a, const struct oc_optic_key *b)
{
    return a->session_id == b->session_id && a->instance == b->instance &&
           a->origin == b->origin;
}

static bool pattern_eq(const struct oc_flash_pattern *a,
                       const struct oc_flash_pattern *b)
{
    if (a->n_groups != b->n_groups)
        return false;
    for (uint8_t i = 0; i < a->n_groups; i++)
        if (a->groups[i] != b->groups[i])
            return false;
    return true;
}

static void finish(struct oc_flash *f, uint8_t verdict, uint8_t reason,
                   uint64_t t_ns)
{
    f->res.verdict = verdict;
    f->res.reason = reason;
    f->res.t_verdict_ns = t_ns;
    (void)oc_pulse_quality(&f->pulse, &f->res.quality);
    if (f->res.quality.flags & OC_PQ_NO_STREAM)
        f->res.quality_age_ns = UINT64_MAX;
    else
        f->res.quality_age_ns = t_ns > f->res.quality.last_t_ns
                                    ? t_ns - f->res.quality.last_t_ns : 0;
}

static uint8_t timeout_reason(const struct oc_flash *f)
{
    if (f->res.pulses_seen == 0)
        return OC_FR_TIMEOUT_NO_SIGNAL;
    if (!f->synced_ever)
        return OC_FR_TIMEOUT_NO_BOUNDARY;
    if (f->res.cycles_complete == 0)
        return OC_FR_TIMEOUT_INCOMPLETE;
    return OC_FR_TIMEOUT_NO_AGREEMENT;
}

/* true if the attempt timed out at now_ns (verdict set). */
static bool check_timeout(struct oc_flash *f, uint64_t now_ns)
{
    if (f->res.verdict != OC_FLASH_PENDING || now_ns < f->res.t_start_ns ||
        now_ns - f->res.t_start_ns < f->cfg.capture_max_ns)
        return false;
    finish(f, OC_FLASH_REJECTED, timeout_reason(f), now_ns);
    return true;
}

/* Discards the cycle in progress and the agreeing run; a new boundary is
 * required. The reference pattern is kept for conflict detection. */
static void anomaly(struct oc_flash *f, uint8_t a)
{
    f->res.anomalies[a]++;
    f->res.last_anomaly = a;
    f->phase = OC_FP_SEEK;
    f->run = 0;
    f->res.cycles_agreed = 0;
    memset(&f->cur, 0, sizeof f->cur);
}

static void count_only(struct oc_flash *f, uint8_t a)
{
    f->res.anomalies[a]++;
    f->res.last_anomaly = a;
}

/* OC_FA_NONE if the flash is countable. Resolution first, then range. */
static uint8_t pulse_check(const struct oc_flash *f, const struct oc_pulse_info *p)
{
    const struct oc_flash_profile *pr = &f->cfg.prof;
    if (p->n_high < f->cfg.min_samples)
        return OC_FA_UNDERSAMPLED_ON;
    uint64_t lo = oc_pulse_dur_lo_ns(p), hi = oc_pulse_dur_hi_ns(p);
    if (lo >= pr->on_min_ns && hi <= pr->on_max_ns)
        return OC_FA_NONE;
    if (hi < pr->on_min_ns || lo > pr->on_max_ns)
        return OC_FA_PULSE_RANGE;
    return OC_FA_PULSE_AMBIGUOUS;
}

enum gap_class { GAP_INTRA, GAP_GROUP, GAP_AMBIG };

static enum gap_class gap_classify(const struct oc_flash *f, uint64_t lo,
                                   uint64_t hi)
{
    const struct oc_flash_profile *pr = &f->cfg.prof;
    if (lo >= pr->gap_min_ns && hi <= pr->gap_max_ns)
        return GAP_INTRA;
    if (lo >= pr->group_gap_min_ns && hi <= pr->group_gap_max_ns)
        return GAP_GROUP;
    return GAP_AMBIG;
}

static void cycle_complete(struct oc_flash *f, uint64_t t_ns)
{
    f->res.cycles_complete++;
    if (!f->have_ref) {
        f->ref = f->cur;
        f->have_ref = true;
        f->res.pattern = f->cur;
        f->run = 1;
        f->run_first_rise = f->cur_first_rise;
    } else if (pattern_eq(&f->cur, &f->ref)) {
        if (f->run > 0 && f->cur_consecutive) {
            f->run++;
        } else {
            f->run = 1;
            f->run_first_rise = f->cur_first_rise;
        }
    } else {
        f->res.conflict = f->cur;
        f->res.cycles_agreed = f->run;
        finish(f, OC_FLASH_REJECTED, OC_FR_CONFLICT, t_ns);
        return;
    }
    f->res.cycles_agreed = f->run;
    if (f->run >= f->cfg.agree_cycles) {
        f->res.pattern = f->ref;
        f->res.t_first_cycle_ns = f->run_first_rise;
        finish(f, OC_FLASH_CANDIDATE, OC_FR_NONE, t_ns);
    }
}

/* An ACTIVE, LOW output while dark is being tracked. */
static void dark_output(struct oc_flash *f, const struct oc_pulse_out *o,
                        uint64_t t_ns)
{
    f->dark_n++;
    uint64_t lo = o->t_w0_ns > f->dark_from ? o->t_w0_ns - f->dark_from : 0;
    if (lo < f->cfg.prof.cycle_gap_min_ns || f->dark_n < f->cfg.min_samples)
        return;
    if (f->phase == OC_FP_SEEK) {
        f->phase = OC_FP_SYNCED;
        f->synced_ever = true;
        f->boundary_after_cycle = false;
    } else if (f->phase == OC_FP_IN_CYCLE) {
        cycle_complete(f, t_ns);
        if (f->res.verdict != OC_FLASH_PENDING)
            return;
        f->phase = OC_FP_SYNCED;
        f->boundary_after_cycle = true;
    }
}

static void dark_from_fall(struct oc_flash *f, uint64_t late, uint64_t early)
{
    f->dark_valid = true;
    f->dark_from = late;
    f->dark_from_early = early;
    f->dark_n = 1;   /* the fall output itself is LOW */
}

static void first_flash(struct oc_flash *f, const struct oc_pulse_info *p,
                        uint64_t glo, uint64_t ghi)
{
    const struct oc_flash_profile *pr = &f->cfg.prof;
    range_add(&f->res.cycle_gap, glo, ghi);
    f->cur_consecutive = false;
    if (f->boundary_after_cycle) {
        if (glo >= pr->cycle_gap_min_ns && ghi <= pr->cycle_gap_max_ns) {
            f->cur_consecutive = true;
        } else {
            count_only(f, OC_FA_OVERLONG_CYCLE_GAP);
            f->run = 0;
            f->res.cycles_agreed = 0;
        }
    }
    memset(&f->cur, 0, sizeof f->cur);
    f->cur.n_groups = 1;
    f->cur.groups[0] = 1;
    f->cur_first_rise = p->rise.t_ns;
    f->phase = OC_FP_IN_CYCLE;
}

static void next_flash(struct oc_flash *f, uint64_t glo, uint64_t ghi,
                       uint32_t gap_n)
{
    const struct oc_flash_profile *pr = &f->cfg.prof;
    if (gap_n < f->cfg.min_samples) {
        anomaly(f, OC_FA_UNDERSAMPLED_DARK);
        return;
    }
    switch (gap_classify(f, glo, ghi)) {
    case GAP_INTRA:
        if (f->cur.groups[f->cur.n_groups - 1] >= pr->max_flashes) {
            anomaly(f, OC_FA_TOO_MANY_FLASHES);
            return;
        }
        f->cur.groups[f->cur.n_groups - 1]++;
        range_add(&f->res.gap, glo, ghi);
        break;
    case GAP_GROUP:
        if (f->cur.n_groups >= pr->max_groups) {
            anomaly(f, OC_FA_TOO_MANY_GROUPS);
            return;
        }
        f->cur.groups[f->cur.n_groups++] = 1;
        range_add(&f->res.group_gap, glo, ghi);
        break;
    default:
        anomaly(f, OC_FA_GAP_AMBIGUOUS);
        break;
    }
}

static void on_pulse(struct oc_flash *f, const struct oc_pulse_info *p)
{
    f->res.pulses_seen++;
    bool gap_known = f->dark_valid;
    uint32_t gap_n = f->dark_n;
    uint64_t glo = p->rise.t_early_ns > f->dark_from
                       ? p->rise.t_early_ns - f->dark_from : 0;
    uint64_t ghi = gap_known && p->rise.t_late_ns > f->dark_from_early
                       ? p->rise.t_late_ns - f->dark_from_early : 0;

    if (f->phase == OC_FP_SEEK) {
        /* Evidence only: a dark interval that may or may not have been a
         * cycle gap explains why no boundary was observed. */
        if (gap_known && glo < f->cfg.prof.cycle_gap_min_ns &&
            ghi >= f->cfg.prof.cycle_gap_min_ns)
            count_only(f, OC_FA_GAP_AMBIGUOUS);
    } else {
        uint8_t a = pulse_check(f, p);
        if (a != OC_FA_NONE)
            anomaly(f, a);
        else if (!gap_known)
            anomaly(f, OC_FA_DARK_UNOBSERVED);
        else if (f->phase == OC_FP_SYNCED)
            first_flash(f, p, glo, ghi);
        else
            next_flash(f, glo, ghi, gap_n);
        if (a == OC_FA_NONE && f->phase == OC_FP_IN_CYCLE)
            range_add(&f->res.on, oc_pulse_dur_lo_ns(p), oc_pulse_dur_hi_ns(p));
    }
    dark_from_fall(f, p->fall.t_late_ns, p->fall.t_early_ns);
}

/* Applies one oc_pulse output (precedence 3-5 of the header). */
static void process(struct oc_flash *f, const struct oc_pulse_out *o,
                    bool binding, uint64_t t_ns)
{
    uint32_t ev = o->events;
    if (binding)
        ev &= ~(uint32_t)(OC_PEV_RESET | OC_PEV_ABORTED);   /* previous stream */

    if (ev & (OC_PEV_STUCK_HIGH | OC_PEV_CONTRAST_LOST | OC_PEV_ABORTED)) {
        f->dark_valid = false;
        anomaly(f, (ev & OC_PEV_STUCK_HIGH) ? OC_FA_STUCK_HIGH
                   : (ev & OC_PEV_CONTRAST_LOST) ? OC_FA_CONTRAST_LOST
                                                  : OC_FA_ABORTED);
        return;
    }
    if (ev & OC_PEV_FALL_UNPAIRED) {
        if (f->phase != OC_FP_SEEK)
            anomaly(f, OC_FA_UNPAIRED);
        dark_from_fall(f, o->t_w2_ns, o->t_w0_ns);
        return;
    }
    if (ev & OC_PEV_PULSE) {
        on_pulse(f, &o->pulse);
        return;
    }
    if (!o->has_output)
        return;
    if (o->state == OC_PULSE_ACTIVE && o->level == OC_LVL_LOW) {
        if (f->dark_valid)
            dark_output(f, o, t_ns);
    } else if (!(o->state == OC_PULSE_ACTIVE && o->level == OC_LVL_HIGH)) {
        f->dark_valid = false;   /* not observed dark (warmup, no contrast) */
    }
}

int oc_flash_push(struct oc_flash *f, const struct oc_optic_key *key,
                  const struct oc_sample *s)
{
    if (f == NULL || key == NULL || s == NULL)
        return -EINVAL;
    bool pending = f->res.verdict == OC_FLASH_PENDING;
    bool binding = pending && !f->res.key_bound;
    bool changed = pending && f->res.key_bound && !same_key(&f->res.key, key);

    struct oc_pulse_out o;
    int rc = oc_pulse_push(&f->pulse, key, s, &o);
    if (rc != 0)
        return rc;   /* nothing changed */
    if (!pending)
        return 0;    /* frozen until the next begin */
    if (s->t_mono_ns < f->res.t_start_ns)
        return 0;    /* measured before the attempt: detector continuity and
                      * calibration only; never binds, rejects or counts */

    if (binding) {
        f->res.key = *key;
        f->res.key_bound = true;
    }
    if (check_timeout(f, s->t_mono_ns))
        return 0;
    if (changed) {
        finish(f, OC_FLASH_REJECTED, OC_FR_IDENTITY_CHANGED, s->t_mono_ns);
        return 0;
    }
    if (o.events & OC_PEV_BREAK) {
        f->res.brk = o.brk;
        finish(f, OC_FLASH_REJECTED, OC_FR_DISCONTINUITY, s->t_mono_ns);
        return 0;
    }
    process(f, &o, binding, s->t_mono_ns);
    return 0;
}

int oc_flash_tick(struct oc_flash *f, uint64_t now_ns)
{
    if (f == NULL)
        return -EINVAL;
    (void)check_timeout(f, now_ns);
    return 0;
}

const struct oc_flash_result *oc_flash_result(const struct oc_flash *f)
{
    return f == NULL ? NULL : &f->res;
}

uint8_t oc_flash_phase(const struct oc_flash *f)
{
    return f == NULL ? 0 : f->phase;
}

int oc_flash_quality(const struct oc_flash *f, struct oc_pulse_quality *q)
{
    if (f == NULL)
        return -EINVAL;
    return oc_pulse_quality(&f->pulse, q);
}
