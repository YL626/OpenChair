/* oc_pulse: optical signal conditioning and pulse detection (S5.1, #33).
 * Contract, signal model, defaults and limitations: include/oc_pulse.h.
 *
 * Arithmetic: envelope values are Q8 int64 (counts * 256). Inputs are int32
 * ADC codes validated to the int16 range by the saturation check, so no
 * intermediate overflows. Division (not right shift) is used for the
 * exponential averages so negative differences round deterministically
 * toward zero. */

#include "oc_pulse.h"

#include <errno.h>
#include <string.h>

#define Q8(v) ((int64_t)(v) * 256)

static int32_t from_q8(int64_t v)
{
    return (int32_t)(v / 256);
}

static int64_t ema(int64_t a, int64_t target, uint8_t shift)
{
    return a + (target - a) / ((int64_t)1 << shift);
}

static bool origin_ok(uint8_t o)
{
    return o == OC_ORIGIN_LIVE || o == OC_ORIGIN_SIMULATED ||
           o == OC_ORIGIN_REPLAYED;
}

void oc_pulse_cfg_default(struct oc_pulse_cfg *c)
{
    if (c == NULL)
        return;
    *c = (struct oc_pulse_cfg){
        .nominal_period_ns = 20000000ull,   /* [MEASURE] light reader default */
        .max_dt_ns = 60000000ull,           /* [REVIEW] 3 periods */
        .max_high_ns = 5000000000ull,       /* [REVIEW] */
        .warmup_samples = 25,               /* [MEASURE] */
        .min_contrast = 200,                /* [MEASURE] */
        .optical_sat_counts = 24000,        /* [MEASURE] */
        .snr_min = 6,                       /* [REVIEW] */
        .on_pct = 60,                       /* [REVIEW] */
        .off_pct = 40,                      /* [REVIEW] */
        .fast_shift = 1,                    /* [REVIEW] */
        .hi_shift = 4,                      /* [REVIEW] */
        .lo_shift = 5,                      /* [REVIEW] */
        .decay_shift = 9,                   /* [REVIEW] */
        .median3 = true,                    /* [REVIEW] */
    };
}

int oc_pulse_cfg_check(const struct oc_pulse_cfg *c)
{
    if (c == NULL || c->nominal_period_ns == 0 ||
        c->max_dt_ns <= c->nominal_period_ns || c->max_high_ns <= c->max_dt_ns ||
        c->warmup_samples < 3 || c->warmup_samples > 100000 ||
        c->min_contrast <= 0 || c->optical_sat_counts < 1 ||
        c->optical_sat_counts > INT16_MAX || c->snr_min < 1 ||
        c->off_pct == 0 || c->off_pct >= c->on_pct || c->on_pct >= 100 ||
        c->fast_shift < 1 || c->fast_shift > c->hi_shift || c->hi_shift > 16 ||
        c->lo_shift < 1 || c->lo_shift > 16 || c->decay_shift < c->hi_shift ||
        c->decay_shift > 16)
        return -EINVAL;
    return 0;
}

/* Clears everything that belongs to one stream. cfg and stats survive. */
static void stream_clear(struct oc_pulse *p)
{
    struct oc_pulse_cfg cfg = p->cfg;
    struct oc_pulse_stats st = p->st;
    memset(p, 0, sizeof *p);
    p->cfg = cfg;
    p->st = st;
    p->state = OC_PULSE_WARMUP;
    p->level = OC_LVL_UNKNOWN;
    p->last_brk = OC_PULSE_BRK_NONE;
}

int oc_pulse_init(struct oc_pulse *p, const struct oc_pulse_cfg *cfg)
{
    struct oc_pulse_cfg c;
    if (p == NULL)
        return -EINVAL;
    if (cfg == NULL)
        oc_pulse_cfg_default(&c);
    else
        c = *cfg;
    if (oc_pulse_cfg_check(&c) != 0)
        return -EINVAL;
    memset(p, 0, sizeof *p);
    p->cfg = c;
    stream_clear(p);
    return 0;
}

static bool same_key(const struct oc_optic_key *a, const struct oc_optic_key *b)
{
    return a->session_id == b->session_id && a->instance == b->instance &&
           a->origin == b->origin;
}

/* Discards a pulse whose rise was observed. Any HIGH ends as UNKNOWN. */
static void abort_high(struct oc_pulse *p, struct oc_pulse_out *o)
{
    if (p->level == OC_LVL_HIGH && p->rise_seen) {
        o->events |= OC_PEV_ABORTED;
        p->st.aborted++;
    }
    p->rise_seen = false;
    p->level = OC_LVL_UNKNOWN;
}

static void do_break(struct oc_pulse *p, struct oc_pulse_out *o, uint8_t brk)
{
    o->events |= OC_PEV_BREAK;
    o->brk = brk;
    p->st.breaks[brk]++;
    p->last_brk = brk;
    p->nfilt = 0;
    p->have_prev = false;
    p->exc = false;
    abort_high(p, o);
}

static int64_t contrast_q(const struct oc_pulse *p)
{
    return p->hi_q - p->lo_q;
}

static bool gate_open(const struct oc_pulse *p)
{
    int64_t c = contrast_q(p);
    return c >= Q8(p->cfg.min_contrast) && c >= (int64_t)p->cfg.snr_min * p->noise_q;
}

static int64_t thr_q(const struct oc_pulse *p, uint8_t pct)
{
    return p->lo_q + contrast_q(p) * pct / 100;
}

/* Classification without hysteresis memory (used for the previous output
 * when the gate opens). */
static uint8_t classify(const struct oc_pulse *p, int32_t x)
{
    int64_t xq = Q8(x);
    if (xq >= thr_q(p, p->cfg.on_pct))
        return OC_LVL_HIGH;
    if (xq <= thr_q(p, p->cfg.off_pct))
        return OC_LVL_LOW;
    return OC_LVL_UNKNOWN;
}

static void enter_high(struct oc_pulse *p, uint64_t t, int32_t x, bool observed)
{
    p->level = OC_LVL_HIGH;
    p->rise_seen = observed;
    p->high_since = t;
    p->n_high = 1;
    p->peak = x;
}

static void warmup_step(struct oc_pulse *p, struct oc_pulse_out *o, int32_t x)
{
    if (p->warm_n == 0) {
        p->warm_min = x;
        p->warm_max = x;
        p->warm_sumdiff = 0;
        p->warm_ndiff = 0;
    } else {
        if (x < p->warm_min)
            p->warm_min = x;
        if (x > p->warm_max)
            p->warm_max = x;
    }
    if (p->warm_n > 0 && p->have_prev) {
        int64_t d = (int64_t)x - p->prev_x;
        p->warm_sumdiff += d < 0 ? -d : d;
        p->warm_ndiff++;
    }
    p->warm_n++;
    if (p->warm_n >= p->cfg.warmup_samples) {
        p->lo_q = Q8(p->warm_min);
        p->hi_q = Q8(p->warm_max);
        /* Mean absolute successive difference: insensitive to slow drift and
         * only mildly raised by the few edges of a flash. */
        p->noise_q = p->warm_ndiff == 0 ? Q8(p->warm_max - p->warm_min)
                                        : Q8(p->warm_sumdiff) / p->warm_ndiff;
        p->state = OC_PULSE_NO_CONTRAST;
        p->level = OC_LVL_UNKNOWN;
        p->exc = false;
        o->events |= OC_PEV_READY;
    }
}

static struct oc_pulse_edge make_edge(const struct oc_pulse *p, uint64_t t,
                                      uint64_t w2)
{
    return (struct oc_pulse_edge){
        .t_ns = t, .t_prev_ns = p->prev_t, .t_early_ns = p->prev_w0, .t_late_ns = w2};
}

/* Level transitions while the gate is open. Returns with the state changed to
 * WARMUP on STUCK_HIGH. */
static void transition(struct oc_pulse *p, struct oc_pulse_out *o, uint64_t t,
                       uint64_t w2, int32_t x)
{
    int64_t xq = Q8(x);
    int64_t on = thr_q(p, p->cfg.on_pct), off = thr_q(p, p->cfg.off_pct);

    switch (p->level) {
    case OC_LVL_LOW:
        if (xq >= on) {
            bool observed = p->have_prev;
            enter_high(p, t, x, observed);
            if (observed) {
                p->rise = make_edge(p, t, w2);
                o->events |= OC_PEV_RISE;
                o->rise = p->rise;
                p->st.rises++;
            }
        }
        break;
    case OC_LVL_HIGH:
        if (xq <= off) {
            if (p->rise_seen && p->have_prev) {
                o->events |= OC_PEV_PULSE;
                o->pulse = (struct oc_pulse_info){
                    .rise = p->rise,
                    .fall = make_edge(p, t, w2),
                    .n_high = p->n_high,
                    .peak = p->peak,
                };
                p->st.pulses++;
            } else {
                o->events |= OC_PEV_FALL_UNPAIRED;
                p->st.unpaired++;
            }
            p->rise_seen = false;
            p->level = OC_LVL_LOW;
        } else {
            p->n_high++;
            if (x > p->peak)
                p->peak = x;
            if (t - p->high_since > p->cfg.max_high_ns) {
                o->events |= OC_PEV_STUCK_HIGH;
                p->st.stuck++;
                abort_high(p, o);
                p->state = OC_PULSE_WARMUP;   /* re-learn levels */
                p->warm_n = 0;
            }
        }
        break;
    default:
        if (xq >= on)
            enter_high(p, t, x, false);
        else if (xq <= off)
            p->level = OC_LVL_LOW;
        break;
    }
}

static void track_dark(struct oc_pulse *p, int64_t xq)
{
    p->lo_q = ema(p->lo_q, xq, p->cfg.lo_shift);
    int64_t dev = xq >= p->lo_q ? xq - p->lo_q : p->lo_q - xq;
    p->noise_q = ema(p->noise_q, dev, p->cfg.lo_shift);
}

static void clamp_env(struct oc_pulse *p)
{
    if (p->hi_q < p->lo_q)
        p->hi_q = p->lo_q;
}

/* Gate closed. See header step 6. */
static void no_contrast_step(struct oc_pulse *p, struct oc_pulse_out *o,
                             uint64_t t, uint64_t w2, int32_t x)
{
    int64_t xq = Q8(x);
    int64_t jthr = Q8(p->cfg.min_contrast);
    int64_t nthr = (int64_t)p->cfg.snr_min * p->noise_q;
    if (nthr > jthr)
        jthr = nthr;

    if (!p->exc && p->have_prev && xq - Q8(p->prev_x) >= jthr) {
        p->exc = true;
        p->exc_base = p->prev_x;
        p->exc_since = t;
    } else if (p->exc && (xq <= Q8(p->exc_base) + jthr / 2 ||
                          t - p->exc_since > p->cfg.max_high_ns)) {
        p->exc = false;
    }

    if (p->exc) {
        bool onset = p->exc_since == t;
        if (xq > p->hi_q)
            p->hi_q = ema(p->hi_q, xq, p->cfg.fast_shift);
        if (onset && gate_open(p)) {
            p->state = OC_PULSE_ACTIVE;
            p->exc = false;
            o->events |= OC_PEV_CONTRAST_OK;
            /* Classify the output before the jump with the new thresholds so
             * the onset is an observed RISE. */
            p->level = classify(p, p->prev_x);
            if (p->level == OC_LVL_HIGH)
                enter_high(p, p->prev_t, p->prev_x, false);
            transition(p, o, t, w2, x);
        }
        return;
    }
    track_dark(p, xq);
    if (xq <= p->hi_q)
        p->hi_q = ema(p->hi_q, p->lo_q, p->cfg.decay_shift);
    clamp_env(p);
}

/* Gate open. See header steps 6-7. */
static void active_step(struct oc_pulse *p, struct oc_pulse_out *o, uint64_t t,
                        uint64_t w2, int32_t x)
{
    int64_t xq = Q8(x);
    if (xq > p->hi_q)
        p->hi_q = ema(p->hi_q, xq, p->cfg.fast_shift);
    if (!gate_open(p)) {
        p->state = OC_PULSE_NO_CONTRAST;
        p->exc = false;
        o->events |= OC_PEV_CONTRAST_LOST;
        abort_high(p, o);
        return;
    }
    int64_t on_q = thr_q(p, p->cfg.on_pct);
    transition(p, o, t, w2, x);
    if (p->state != OC_PULSE_ACTIVE)
        return;   /* STUCK_HIGH: warmup restarts */
    if (p->level == OC_LVL_HIGH) {
        if (xq < p->hi_q)
            p->hi_q = ema(p->hi_q, xq, p->cfg.hi_shift);
    } else {
        if (xq < on_q)
            track_dark(p, xq);
        if (xq <= p->hi_q)
            p->hi_q = ema(p->hi_q, p->lo_q, p->cfg.decay_shift);
    }
    clamp_env(p);
}

/* t: output time (middle sample); w0/w2: oldest/newest raw time in its
 * filter window (all equal without median3). */
static void process_output(struct oc_pulse *p, struct oc_pulse_out *o,
                           uint64_t t, uint64_t w0, uint64_t w2, int32_t x)
{
    p->st.outputs++;
    o->has_output = true;
    o->t_ns = t;
    o->t_w0_ns = w0;
    o->t_w2_ns = w2;
    o->value = x;
    p->last_x = x;

    if (p->state == OC_PULSE_WARMUP)
        warmup_step(p, o, x);
    else if (p->state == OC_PULSE_NO_CONTRAST)
        no_contrast_step(p, o, t, w2, x);
    else
        active_step(p, o, t, w2, x);

    p->prev_t = t;
    p->prev_w0 = w0;
    p->prev_x = x;
    p->have_prev = true;
}

static int32_t median3(const int32_t v[3])
{
    int32_t a = v[0], b = v[1], c = v[2];
    if ((a <= b && b <= c) || (c <= b && b <= a))
        return b;
    if ((b <= a && a <= c) || (c <= a && a <= b))
        return a;
    return c;
}

static void snapshot(const struct oc_pulse *p, struct oc_pulse_out *o)
{
    o->state = p->state;
    o->level = p->level;
    o->lo = from_q8(p->lo_q);
    o->hi = from_q8(p->hi_q);
}

int oc_pulse_push(struct oc_pulse *p, const struct oc_optic_key *key,
                  const struct oc_sample *s, struct oc_pulse_out *out)
{
    if (p == NULL || key == NULL || s == NULL || out == NULL)
        return -EINVAL;
    if (oc_sample_validate(s) != 0 || s->source != OC_SOURCE_LIGHT ||
        !origin_ok(key->origin) || key->origin != s->origin)
        return -EINVAL;

    struct oc_pulse_out o;
    memset(&o, 0, sizeof o);
    p->st.samples++;

    if (!p->have_key || !same_key(&p->key, key)) {
        if (p->have_key) {
            o.events |= OC_PEV_RESET;
            p->st.resets++;
            abort_high(p, &o);
        }
        stream_clear(p);
        p->key = *key;
        p->have_key = true;
    }
    p->last_brk = OC_PULSE_BRK_NONE;

    uint8_t brk = OC_PULSE_BRK_NONE;
    bool usable = true;
    if (s->status == OC_ST_SATURATED) {
        brk = OC_PULSE_BRK_ADC_CLIP;
        usable = false;
    } else if (s->status != OC_ST_OK) {
        brk = OC_PULSE_BRK_NON_OK;
        usable = false;
    } else if (s->value >= p->cfg.optical_sat_counts) {
        brk = OC_PULSE_BRK_OPTICAL_SAT;
        usable = false;
    } else if (p->have_last) {
        if (s->seq != (uint32_t)(p->last_seq + 1u))
            brk = OC_PULSE_BRK_SEQ;
        else if (s->t_mono_ns <= p->last_t)
            brk = OC_PULSE_BRK_TS_ORDER;
        else if (s->t_mono_ns - p->last_t > p->cfg.max_dt_ns)
            brk = OC_PULSE_BRK_TS_GAP;
    }
    if (brk != OC_PULSE_BRK_NONE)
        do_break(p, &o, brk);
    p->have_last = true;
    p->last_seq = s->seq;
    p->last_t = s->t_mono_ns;

    if (usable) {
        if (p->cfg.median3) {
            p->ft[0] = p->ft[1];
            p->ft[1] = p->ft[2];
            p->ft[2] = s->t_mono_ns;
            p->fv[0] = p->fv[1];
            p->fv[1] = p->fv[2];
            p->fv[2] = s->value;
            if (p->nfilt < 3)
                p->nfilt++;
            if (p->nfilt == 3)
                process_output(p, &o, p->ft[1], p->ft[0], p->ft[2], median3(p->fv));
        } else {
            process_output(p, &o, s->t_mono_ns, s->t_mono_ns, s->t_mono_ns, s->value);
        }
    }
    snapshot(p, &o);
    *out = o;
    return 0;
}

const struct oc_pulse_stats *oc_pulse_stats(const struct oc_pulse *p)
{
    return p == NULL ? NULL : &p->st;
}

int oc_pulse_quality(const struct oc_pulse *p, struct oc_pulse_quality *q)
{
    if (p == NULL || q == NULL)
        return -EINVAL;
    struct oc_pulse_quality r;
    memset(&r, 0, sizeof r);
    if (!p->have_key)
        r.flags |= OC_PQ_NO_STREAM;
    else
        r.origin = p->key.origin;
    r.state = p->state;
    r.level = p->level;
    r.last_brk = p->last_brk;
    r.last_t_ns = p->last_t;
    r.baseline = from_q8(p->lo_q);
    r.envelope_hi = from_q8(p->hi_q);
    r.contrast = r.envelope_hi - r.baseline;
    r.noise = from_q8(p->noise_q);
    r.last_value = p->last_x;
    if (p->state == OC_PULSE_WARMUP) {
        r.flags |= OC_PQ_WARMUP;
    } else {
        int64_t c = contrast_q(p);
        if (c < Q8(p->cfg.min_contrast))
            r.flags |= OC_PQ_CONTRAST_LOW;
        if (c < (int64_t)p->cfg.snr_min * p->noise_q)
            r.flags |= OC_PQ_SNR_LOW;
    }
    if (p->last_brk == OC_PULSE_BRK_ADC_CLIP || p->last_brk == OC_PULSE_BRK_OPTICAL_SAT)
        r.flags |= OC_PQ_SATURATED;
    if (p->last_brk != OC_PULSE_BRK_NONE)
        r.flags |= OC_PQ_DISCONTINUOUS;
    *q = r;
    return 0;
}
