/* Tests for oc_pulse (S5.1, include/oc_pulse.h).
 *
 * Every input is SYNTHETIC (tests/optic_synth.h): deterministic samples with
 * arbitrary test timings. Nothing here is a sensor measurement, a hardware
 * result or a wheelchair controller pattern. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_pulse.h"
#include "optic_synth.h"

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

#define MAXS 4096u
#define MAXP 128u

static struct oc_sample buf[MAXS];

static const struct oc_optic_key KEY = {
    .session_id = 0x1234u, .instance = 1u, .origin = OC_ORIGIN_SIMULATED};

/* ---- run log ---- */
struct runlog {
    int rc_fail;                 /* pushes that returned nonzero */
    size_t n_events[10];         /* per OC_PEV bit index */
    size_t n_brk[OC_PULSE_BRK_COUNT];
    struct oc_pulse_info pulses[MAXP];
    size_t np;
    uint64_t first_reset_t, first_stuck_t;
    uint64_t hash;
};

static void hash_u64(uint64_t *h, uint64_t v)
{
    for (int i = 0; i < 8; i++) {
        *h ^= (v >> (8 * i)) & 0xFFu;
        *h *= 0x100000001B3ull;
    }
}

static void log_out(struct runlog *lg, const struct oc_sample *s,
                    const struct oc_pulse_out *o)
{
    for (int b = 0; b < 10; b++)
        if (o->events & (1u << b))
            lg->n_events[b]++;
    if (o->events & OC_PEV_BREAK && o->brk < OC_PULSE_BRK_COUNT)
        lg->n_brk[o->brk]++;
    if (o->events & OC_PEV_PULSE && lg->np < MAXP)
        lg->pulses[lg->np++] = o->pulse;
    if (o->events & OC_PEV_RESET && lg->first_reset_t == 0)
        lg->first_reset_t = s->t_mono_ns;
    if (o->events & OC_PEV_STUCK_HIGH && lg->first_stuck_t == 0)
        lg->first_stuck_t = s->t_mono_ns;
    hash_u64(&lg->hash, o->events);
    hash_u64(&lg->hash, o->brk);
    hash_u64(&lg->hash, o->has_output);
    hash_u64(&lg->hash, o->t_ns);
    hash_u64(&lg->hash, (uint64_t)(int64_t)o->value);
    hash_u64(&lg->hash, o->state);
    hash_u64(&lg->hash, o->level);
    hash_u64(&lg->hash, (uint64_t)(int64_t)o->lo);
    hash_u64(&lg->hash, (uint64_t)(int64_t)o->hi);
    hash_u64(&lg->hash, o->pulse.rise.t_ns);
    hash_u64(&lg->hash, o->pulse.fall.t_ns);
}

#define EVI(bit) (__builtin_ctz(bit))
#define NEV(lg, bit) ((lg).n_events[EVI(bit)])

static void feed_keys(struct oc_pulse *p, const struct oc_optic_key *keys,
                      const struct oc_sample *s, size_t from, size_t to,
                      struct runlog *lg)
{
    for (size_t i = from; i < to; i++) {
        struct oc_pulse_out o;
        int rc = oc_pulse_push(p, keys != NULL ? &keys[i] : &KEY, &s[i], &o);
        if (rc != 0) {
            lg->rc_fail++;
            continue;
        }
        log_out(lg, &s[i], &o);
    }
}

static void feed(struct oc_pulse *p, const struct oc_sample *s, size_t n,
                 struct runlog *lg)
{
    feed_keys(p, NULL, s, 0, n, lg);
}

static void run_cfg(const struct oc_pulse_cfg *cfg, const struct oc_sample *s,
                    size_t n, struct runlog *lg, struct oc_pulse *pout)
{
    struct oc_pulse p;
    memset(lg, 0, sizeof *lg);
    lg->hash = 0xCBF29CE484222325ull;
    if (oc_pulse_init(&p, cfg) != 0) {
        lg->rc_fail = -1;
        return;
    }
    feed(&p, s, n, lg);
    if (pout != NULL)
        *pout = p;
}

static void run(const struct oc_sample *s, size_t n, struct runlog *lg)
{
    run_cfg(NULL, s, n, lg, NULL);
}

/* Every reported pulse must correspond to a true LED interval whose on time
 * lies in the rise's conservative bounds (t_early, t_late] and off time in
 * the fall's, and the nominal pair must lie inside the conservative pair.
 * Returns the number of pulses that do NOT satisfy this. */
static size_t false_pulses(const struct runlog *lg, const struct syn_led *l,
                           uint64_t t0)
{
    size_t bad = 0;
    for (size_t i = 0; i < lg->np; i++) {
        const struct oc_pulse_info *p = &lg->pulses[i];
        bool ok = false;
        for (size_t k = 0; k < l->n && !ok; k++) {
            uint64_t on = t0 + l->on_ns[k], off = t0 + l->off_ns[k];
            ok = on > p->rise.t_early_ns && on <= p->rise.t_late_ns &&
                 off > p->fall.t_early_ns && off <= p->fall.t_late_ns;
        }
        ok = ok && p->rise.t_early_ns <= p->rise.t_prev_ns &&
             p->rise.t_ns <= p->rise.t_late_ns &&
             p->fall.t_early_ns <= p->fall.t_prev_ns &&
             p->fall.t_ns <= p->fall.t_late_ns;
        if (!ok)
            bad++;
    }
    return bad;
}

/* Clean reference: 1 s dark, then 10 x (200 ms on, 300 ms off), 1 s dark. */
static size_t make_clean(struct syn_cfg *c, struct syn_led *l)
{
    *c = syn_cfg_clean();
    syn_led_clear(l);
    uint64_t end = syn_led_train(l, 1000 * SYN_MS, 200 * SYN_MS, 300 * SYN_MS, 10);
    return syn_render(c, l, end + 1000 * SYN_MS, buf, MAXS);
}

/* Index of the first sample at or after rel_ns. */
static size_t idx_at(const struct syn_cfg *c, size_t n, uint64_t rel_ns)
{
    for (size_t i = 0; i < n; i++)
        if (buf[i].t_mono_ns >= c->t0_ns + rel_ns)
            return i;
    return n;
}

static void remove_at(size_t *n, size_t i)
{
    memmove(&buf[i], &buf[i + 1], (*n - i - 1) * sizeof buf[0]);
    (*n)--;
}

/* ---------------------------------------------------------------- tests */

static void test_cfg(void)
{
    struct oc_pulse_cfg c;
    oc_pulse_cfg_default(&c);
    CHECK(oc_pulse_cfg_check(&c) == 0);
    CHECK(c.nominal_period_ns == 20 * SYN_MS);
    CHECK(c.max_dt_ns == 60 * SYN_MS);
    CHECK(c.warmup_samples == 25u && c.min_contrast == 200);
    CHECK(c.optical_sat_counts == 24000 && c.snr_min == 6);
    CHECK(c.on_pct == 60 && c.off_pct == 40 && c.median3);
    CHECK(oc_pulse_cfg_check(NULL) == -EINVAL);

    struct oc_pulse_cfg b;
#define BAD(field, val)                          \
    do {                                         \
        b = c;                                   \
        b.field = (val);                         \
        CHECK(oc_pulse_cfg_check(&b) == -EINVAL); \
    } while (0)
    BAD(nominal_period_ns, 0);
    BAD(max_dt_ns, c.nominal_period_ns);
    BAD(max_high_ns, c.max_dt_ns);
    BAD(warmup_samples, 2);
    BAD(warmup_samples, 100001);
    BAD(min_contrast, 0);
    BAD(optical_sat_counts, 0);
    BAD(optical_sat_counts, INT16_MAX + 1);
    BAD(snr_min, 0);
    BAD(off_pct, 0);
    BAD(on_pct, 100);
    BAD(off_pct, c.on_pct);
    BAD(fast_shift, 0);
    BAD(fast_shift, (uint8_t)(c.hi_shift + 1));
    BAD(hi_shift, 17);
    BAD(lo_shift, 0);
    BAD(lo_shift, 17);
    BAD(decay_shift, (uint8_t)(c.hi_shift - 1));
    BAD(decay_shift, 17);
#undef BAD

    /* init: NULL cfg -> defaults; bad cfg leaves the struct untouched. */
    struct oc_pulse p, q;
    CHECK(oc_pulse_init(&p, NULL) == 0);
    CHECK(p.cfg.min_contrast == 200);
    memset(&q, 0x5A, sizeof q);
    struct oc_pulse q0;
    memcpy(&q0, &q, sizeof q);   /* byte snapshot: untouched on error */
    b = c;
    b.snr_min = 0;
    CHECK(oc_pulse_init(&q, &b) == -EINVAL);
    CHECK(memcmp(&q, &q0, sizeof q) == 0);
    CHECK(oc_pulse_init(NULL, NULL) == -EINVAL);
}

static void test_invalid_input(void)
{
    struct oc_pulse p, p0;
    CHECK(oc_pulse_init(&p, NULL) == 0);
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    struct runlog lg = {0};
    feed(&p, buf, 40, &lg);   /* some state first */
    CHECK(lg.rc_fail == 0);
    memcpy(&p0, &p, sizeof p);   /* byte snapshot */

    struct oc_pulse_out o, o0;
    memset(&o, 0xA5, sizeof o);
    memcpy(&o0, &o, sizeof o);
    struct oc_sample s = buf[40];
    struct oc_optic_key k = KEY;

    CHECK(oc_pulse_push(NULL, &k, &s, &o) == -EINVAL);
    CHECK(oc_pulse_push(&p, NULL, &s, &o) == -EINVAL);
    CHECK(oc_pulse_push(&p, &k, NULL, &o) == -EINVAL);
    CHECK(oc_pulse_push(&p, &k, &s, NULL) == -EINVAL);

    struct oc_sample bad = s;
    bad.source = OC_SOURCE_DISTANCE;
    CHECK(oc_pulse_push(&p, &k, &bad, &o) == -EINVAL);
    bad = s;
    bad.status = OC_ST_NACK;   /* non-OK with nonzero value: invalid sample */
    CHECK(oc_pulse_push(&p, &k, &bad, &o) == -EINVAL);
    bad = s;
    bad.origin = OC_ORIGIN_MIXED;
    CHECK(oc_pulse_push(&p, &k, &bad, &o) == -EINVAL);

    struct oc_optic_key kb = k;
    kb.origin = OC_ORIGIN_MIXED;
    bad = s;
    bad.origin = OC_ORIGIN_MIXED;
    CHECK(oc_pulse_push(&p, &kb, &bad, &o) == -EINVAL);
    kb = k;
    kb.origin = OC_ORIGIN_LIVE;   /* key says LIVE, sample says SIMULATED */
    CHECK(oc_pulse_push(&p, &kb, &s, &o) == -EINVAL);
    kb.origin = OC_ORIGIN_REPLAYED;
    CHECK(oc_pulse_push(&p, &kb, &s, &o) == -EINVAL);

    CHECK(memcmp(&p, &p0, sizeof p) == 0);
    CHECK(memcmp(&o, &o0, sizeof o) == 0);

    /* and the same sample is accepted afterwards */
    CHECK(oc_pulse_push(&p, &k, &s, &o) == 0);
    (void)n;
}

static void test_clean_square(void)
{
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.rc_fail == 0);
    CHECK(lg.np == 10);
    CHECK(NEV(lg, OC_PEV_RISE) == 10);
    CHECK(NEV(lg, OC_PEV_PULSE) == 10);
    CHECK(NEV(lg, OC_PEV_READY) == 1);
    CHECK(NEV(lg, OC_PEV_BREAK) == 0);
    CHECK(NEV(lg, OC_PEV_ABORTED) == 0);
    CHECK(NEV(lg, OC_PEV_FALL_UNPAIRED) == 0);
    CHECK(NEV(lg, OC_PEV_RESET) == 0);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
    for (size_t i = 0; i < lg.np; i++) {
        const struct oc_pulse_info *p = &lg.pulses[i];
        CHECK(p->n_high == 10);
        CHECK(oc_pulse_dur_min_ns(p) == 180 * SYN_MS);
        CHECK(oc_pulse_dur_max_ns(p) == 220 * SYN_MS);
        CHECK(p->rise.t_ns - p->rise.t_prev_ns == 20 * SYN_MS);
        /* conservative: one more sample on each side (median window) */
        CHECK(p->rise.t_prev_ns - p->rise.t_early_ns == 20 * SYN_MS);
        CHECK(p->rise.t_late_ns - p->rise.t_ns == 20 * SYN_MS);
        CHECK(oc_pulse_dur_lo_ns(p) == 140 * SYN_MS);
        CHECK(oc_pulse_dur_hi_ns(p) == 260 * SYN_MS);
        CHECK(p->peak == 5000);
    }
    /* first edge exactly at the first lit sample (median3 adds no bias) */
    CHECK(lg.pulses[0].rise.t_ns == c.t0_ns + 1000 * SYN_MS);
    CHECK(lg.pulses[0].fall.t_ns == c.t0_ns + 1200 * SYN_MS);
}

static void test_noise_spikes_jitter(void)
{
    struct syn_cfg c;
    struct syn_led l;
    make_clean(&c, &l);
    c.noise = 150;
    c.jitter_ns = 3 * SYN_MS;
    c.spike_every = 37;
    c.spike_amp = 2500;   /* isolated single-sample spikes, removed by median */
    uint64_t end = l.off_ns[l.n - 1] + 300 * SYN_MS;
    size_t n = syn_render(&c, &l, end + 1000 * SYN_MS, buf, MAXS);
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.rc_fail == 0);
    CHECK(lg.np == 10);
    CHECK(NEV(lg, OC_PEV_RISE) == 10);   /* no hysteresis chatter */
    CHECK(NEV(lg, OC_PEV_FALL_UNPAIRED) == 0);
    CHECK(NEV(lg, OC_PEV_BREAK) == 0);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
}

static void test_spikes_without_median_are_pulses(void)
{
    /* The filter matters: with median3 off a lone spike in the dark is an
     * observed (false) pulse. Documents that the median is what removes it. */
    struct syn_cfg c;
    struct syn_led l;
    make_clean(&c, &l);
    c.spike_every = 101;
    c.spike_amp = 3000;
    size_t n = syn_render(&c, &l, l.off_ns[l.n - 1] + 1300 * SYN_MS, buf, MAXS);
    struct oc_pulse_cfg pc;
    oc_pulse_cfg_default(&pc);
    struct runlog on, off;
    run_cfg(&pc, buf, n, &on, NULL);
    pc.median3 = false;
    run_cfg(&pc, buf, n, &off, NULL);
    CHECK(on.rc_fail == 0 && off.rc_fail == 0);
    CHECK(false_pulses(&on, &l, c.t0_ns) == 0);
    CHECK(false_pulses(&off, &l, c.t0_ns) > 0);
}

static void test_ambient_ramp(void)
{
    struct syn_cfg c = syn_cfg_clean();
    struct syn_led l;
    syn_led_clear(&l);
    uint64_t end = syn_led_train(&l, 1000 * SYN_MS, 200 * SYN_MS, 800 * SYN_MS, 18);
    c.dark = 1000;
    c.ramp_per_s = 500;   /* 1000 -> ~10500 over the run */
    c.noise = 50;
    size_t n = syn_render(&c, &l, end + 500 * SYN_MS, buf, MAXS);
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.rc_fail == 0);
    CHECK(lg.np == 18);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
    CHECK(NEV(lg, OC_PEV_FALL_UNPAIRED) == 0);

    /* falling ambient */
    c.dark = 12000;
    c.ramp_per_s = -500;
    n = syn_render(&c, &l, end + 500 * SYN_MS, buf, MAXS);
    run(buf, n, &lg);
    CHECK(lg.np == 18);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
}

static void test_ambient_step_stuck_high(void)
{
    /* 4 flashes, then a persistent ambient step at 3.2 s while flashes keep
     * going. The step looks like a rise; it must end as STUCK_HIGH (aborted),
     * never as a pulse, and detection must recover afterwards. */
    struct syn_cfg c = syn_cfg_clean();
    struct syn_led l;
    syn_led_clear(&l);
    syn_led_train(&l, 1000 * SYN_MS, 200 * SYN_MS, 300 * SYN_MS, 4);
    uint64_t end = syn_led_train(&l, 3500 * SYN_MS, 200 * SYN_MS, 300 * SYN_MS, 30);
    c.step_at_ns = 3200 * SYN_MS;
    c.step_amp = 4000;
    size_t n = syn_render(&c, &l, end, buf, MAXS);
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.rc_fail == 0);
    CHECK(NEV(lg, OC_PEV_STUCK_HIGH) == 1);
    CHECK(NEV(lg, OC_PEV_ABORTED) >= 1);
    CHECK(NEV(lg, OC_PEV_READY) == 2);   /* warmup re-entered after STUCK */
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
    size_t before = 0, after = 0;
    for (size_t i = 0; i < lg.np; i++) {
        if (lg.pulses[i].fall.t_ns <= c.t0_ns + 3200 * SYN_MS)
            before++;
        if (lg.pulses[i].rise.t_ns > lg.first_stuck_t)
            after++;
    }
    CHECK(before == 4);
    /* re-learning takes a few cycles; the rest of the ~20 flashes after
     * STUCK must be found */
    CHECK(after >= 12);
    for (size_t i = 0; i < lg.np; i++)
        CHECK(oc_pulse_dur_max_ns(&lg.pulses[i]) < 5000 * SYN_MS);
}

static void test_led_on_too_long(void)
{
    struct syn_cfg c = syn_cfg_clean();
    struct syn_led l;
    syn_led_clear(&l);
    syn_led_add(&l, 1000 * SYN_MS, 7000 * SYN_MS);
    size_t n = syn_render(&c, &l, 8000 * SYN_MS, buf, MAXS);
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.np == 0);
    CHECK(NEV(lg, OC_PEV_RISE) == 1);
    CHECK(NEV(lg, OC_PEV_STUCK_HIGH) == 1);
    CHECK(NEV(lg, OC_PEV_ABORTED) == 1);
}

static void test_low_contrast_and_constant(void)
{
    struct syn_cfg c;
    struct syn_led l;
    struct runlog lg;
    struct oc_pulse p;
    struct oc_pulse_quality q;

    /* amplitude below min_contrast */
    make_clean(&c, &l);
    c.amp = 150;
    size_t n = syn_render(&c, &l, 7000 * SYN_MS, buf, MAXS);
    run_cfg(NULL, buf, n, &lg, &p);
    CHECK(lg.rc_fail == 0);
    CHECK(lg.np == 0 && NEV(lg, OC_PEV_RISE) == 0);
    CHECK(NEV(lg, OC_PEV_CONTRAST_OK) == 0);
    CHECK(oc_pulse_quality(&p, &q) == 0);
    CHECK(q.state == OC_PULSE_NO_CONTRAST);
    CHECK(q.flags & OC_PQ_CONTRAST_LOW);
    CHECK(!(q.flags & OC_PQ_WARMUP));

    /* amplitude above min_contrast but buried in noise (SNR gate) */
    make_clean(&c, &l);
    c.amp = 300;
    c.noise = 400;
    n = syn_render(&c, &l, 7000 * SYN_MS, buf, MAXS);
    run_cfg(NULL, buf, n, &lg, &p);
    CHECK(lg.np == 0);
    CHECK(oc_pulse_quality(&p, &q) == 0);
    CHECK(q.flags & (OC_PQ_SNR_LOW | OC_PQ_CONTRAST_LOW));

    /* constant dark, constant lit */
    syn_led_clear(&l);
    c = syn_cfg_clean();
    n = syn_render(&c, &l, 5000 * SYN_MS, buf, MAXS);
    run(buf, n, &lg);
    CHECK(lg.np == 0 && NEV(lg, OC_PEV_RISE) == 0);
    syn_led_add(&l, 0, 5000 * SYN_MS);
    n = syn_render(&c, &l, 5000 * SYN_MS, buf, MAXS);
    run(buf, n, &lg);
    CHECK(lg.np == 0 && NEV(lg, OC_PEV_RISE) == 0);
}

/* Break in the middle of pulse 3 (index 3, lit 2500..2700 ms). */
static void check_mid_pulse_break(const struct runlog *lg,
                                  const struct syn_led *l, uint64_t t0,
                                  uint8_t want_brk)
{
    CHECK(lg->rc_fail == 0);
    CHECK(lg->n_brk[want_brk] == 1);
    CHECK(NEV(*lg, OC_PEV_BREAK) == 1);
    CHECK(NEV(*lg, OC_PEV_ABORTED) == 1);
    CHECK(NEV(*lg, OC_PEV_FALL_UNPAIRED) == 1);   /* rest of pulse 3 */
    CHECK(lg->np == 9);
    CHECK(false_pulses(lg, l, t0) == 0);
    for (size_t i = 0; i < lg->np; i++)
        CHECK(lg->pulses[i].rise.t_ns != t0 + 2500 * SYN_MS);
}

static void test_status_breaks(void)
{
    static const struct {
        uint8_t st;
        uint8_t brk;
    } cases[] = {
        {OC_ST_NACK, OC_PULSE_BRK_NON_OK},     {OC_ST_TIMEOUT, OC_PULSE_BRK_NON_OK},
        {OC_ST_RANGE_ERR, OC_PULSE_BRK_NON_OK}, {OC_ST_STALE, OC_PULSE_BRK_NON_OK},
        {OC_ST_IO_ERR, OC_PULSE_BRK_NON_OK},   {OC_ST_SATURATED, OC_PULSE_BRK_ADC_CLIP},
    };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        struct syn_cfg c;
        struct syn_led l;
        size_t n = make_clean(&c, &l);
        size_t i = idx_at(&c, n, 2560 * SYN_MS);
        buf[i].status = cases[k].st;
        buf[i].value = 0;
        struct runlog lg;
        run(buf, n, &lg);
        check_mid_pulse_break(&lg, &l, c.t0_ns, cases[k].brk);
    }
}

static void test_optical_saturation(void)
{
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    size_t i = idx_at(&c, n, 2560 * SYN_MS);
    buf[i].value = 24000;   /* == threshold: saturated */
    struct oc_pulse p;
    struct runlog lg;
    memset(&lg, 0, sizeof lg);
    CHECK(oc_pulse_init(&p, NULL) == 0);
    feed(&p, buf, i + 1, &lg);
    struct oc_pulse_quality q;
    CHECK(oc_pulse_quality(&p, &q) == 0);
    CHECK(q.flags & OC_PQ_SATURATED);
    CHECK(q.flags & OC_PQ_DISCONTINUOUS);
    CHECK(q.last_brk == OC_PULSE_BRK_OPTICAL_SAT);
    feed_keys(&p, NULL, buf, i + 1, n, &lg);
}

static void test_optical_saturation_full(void)
{
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    size_t i = idx_at(&c, n, 2560 * SYN_MS);
    buf[i].value = 23999;   /* just below: not saturated */
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.np == 10 && NEV(lg, OC_PEV_BREAK) == 0);
    buf[i].value = 24000;
    run(buf, n, &lg);
    check_mid_pulse_break(&lg, &l, c.t0_ns, OC_PULSE_BRK_OPTICAL_SAT);
}

static void test_seq_gap_and_duplicate(void)
{
    struct syn_cfg c;
    struct syn_led l;
    struct runlog lg;

    /* drop the sample in the middle of pulse 3 */
    size_t n = make_clean(&c, &l);
    remove_at(&n, idx_at(&c, n, 2560 * SYN_MS));
    run(buf, n, &lg);
    check_mid_pulse_break(&lg, &l, c.t0_ns, OC_PULSE_BRK_SEQ);

    /* drop the first lit sample of pulse 3: the levels on both sides of the
     * gap differ, but no edge may be reported across it */
    n = make_clean(&c, &l);
    remove_at(&n, idx_at(&c, n, 2500 * SYN_MS));
    run(buf, n, &lg);
    CHECK(lg.n_brk[OC_PULSE_BRK_SEQ] == 1);
    CHECK(lg.np == 9);
    CHECK(NEV(lg, OC_PEV_RISE) == 9);
    CHECK(NEV(lg, OC_PEV_FALL_UNPAIRED) == 1);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);

    /* exact duplicate of a dark sample */
    n = make_clean(&c, &l);
    size_t i = idx_at(&c, n, 2300 * SYN_MS);
    memmove(&buf[i + 1], &buf[i], (n - i) * sizeof buf[0]);
    n++;
    run(buf, n, &lg);
    CHECK(lg.n_brk[OC_PULSE_BRK_SEQ] == 1);
    CHECK(lg.np == 10);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
}

static void test_seq_wrap(void)
{
    struct syn_cfg c;
    struct syn_led l;
    make_clean(&c, &l);
    c.seq0 = UINT32_MAX - 200u;   /* wraps in the middle of the run */
    size_t n = syn_render(&c, &l, 7000 * SYN_MS, buf, MAXS);
    CHECK(buf[0].seq > buf[n - 1].seq);
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.np == 10 && NEV(lg, OC_PEV_BREAK) == 0);
}

static void test_timestamp_breaks(void)
{
    struct syn_cfg c;
    struct syn_led l;
    struct runlog lg;
    size_t n, i;

    /* equal timestamp mid-pulse */
    n = make_clean(&c, &l);
    i = idx_at(&c, n, 2560 * SYN_MS);
    buf[i].t_mono_ns = buf[i - 1].t_mono_ns;
    run(buf, n, &lg);
    check_mid_pulse_break(&lg, &l, c.t0_ns, OC_PULSE_BRK_TS_ORDER);

    /* backwards timestamp mid-pulse */
    n = make_clean(&c, &l);
    i = idx_at(&c, n, 2560 * SYN_MS);
    buf[i].t_mono_ns = buf[i - 1].t_mono_ns - 1;
    run(buf, n, &lg);
    check_mid_pulse_break(&lg, &l, c.t0_ns, OC_PULSE_BRK_TS_ORDER);

    /* contiguous seq but a 100 ms stall at the rising edge of pulse 3 */
    n = make_clean(&c, &l);
    i = idx_at(&c, n, 2500 * SYN_MS);
    for (size_t k = i; k < n; k++)
        buf[k].t_mono_ns += 100 * SYN_MS;
    run(buf, n, &lg);
    CHECK(lg.n_brk[OC_PULSE_BRK_TS_GAP] == 1);
    CHECK(NEV(lg, OC_PEV_BREAK) == 1);
    CHECK(lg.np == 9);
    CHECK(NEV(lg, OC_PEV_FALL_UNPAIRED) == 1);

    /* an interval of exactly max_dt is not a gap */
    n = make_clean(&c, &l);
    i = idx_at(&c, n, 2300 * SYN_MS);
    for (size_t k = i; k < n; k++)
        buf[k].t_mono_ns += 40 * SYN_MS;   /* 20 + 40 = 60 ms */
    run(buf, n, &lg);
    CHECK(NEV(lg, OC_PEV_BREAK) == 0 && lg.np == 10);
}

static void test_no_edge_across_break_median_off(void)
{
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    remove_at(&n, idx_at(&c, n, 2500 * SYN_MS));
    struct oc_pulse_cfg pc;
    oc_pulse_cfg_default(&pc);
    pc.median3 = false;
    struct runlog lg;
    run_cfg(&pc, buf, n, &lg, NULL);
    CHECK(lg.rc_fail == 0);
    CHECK(lg.n_brk[OC_PULSE_BRK_SEQ] == 1);
    CHECK(lg.np == 9 && NEV(lg, OC_PEV_RISE) == 9);
    CHECK(NEV(lg, OC_PEV_FALL_UNPAIRED) == 1);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
    for (size_t i = 0; i < lg.np; i++) {   /* no filter: bounds coincide */
        CHECK(lg.pulses[i].rise.t_early_ns == lg.pulses[i].rise.t_prev_ns);
        CHECK(lg.pulses[i].fall.t_late_ns == lg.pulses[i].fall.t_ns);
        CHECK(oc_pulse_dur_lo_ns(&lg.pulses[i]) == oc_pulse_dur_min_ns(&lg.pulses[i]));
    }
}

static void test_non_ok_run_is_not_dark(void)
{
    /* A run of NACKs covering a whole dark interval and the next rise: every
     * failed sample is a BREAK; the flash after them is not paired with the
     * flash before them, and nothing is reported for the missing interval. */
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    size_t a = idx_at(&c, n, 2240 * SYN_MS), b = idx_at(&c, n, 2540 * SYN_MS);
    for (size_t k = a; k < b; k++) {
        buf[k].status = OC_ST_NACK;
        buf[k].value = 0;
    }
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.n_brk[OC_PULSE_BRK_NON_OK] == b - a);
    CHECK(lg.np == 9);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
}

static void test_reset_on_identity_change(void)
{
    static struct oc_optic_key keys[MAXS];
    for (int variant = 0; variant < 3; variant++) {
        struct syn_cfg c;
        struct syn_led l;
        size_t n = make_clean(&c, &l);
        size_t i = idx_at(&c, n, 3060 * SYN_MS);   /* mid pulse 4 */
        for (size_t k = 0; k < n; k++) {
            keys[k] = KEY;
            if (k >= i) {
                if (variant == 0)
                    keys[k].instance = 2;
                else if (variant == 1)
                    keys[k].session_id = 0x9999u;
                else {
                    keys[k].origin = OC_ORIGIN_REPLAYED;
                    buf[k].origin = OC_ORIGIN_REPLAYED;
                }
            }
        }
        struct oc_pulse p;
        struct runlog lg;
        memset(&lg, 0, sizeof lg);
        CHECK(oc_pulse_init(&p, NULL) == 0);
        feed_keys(&p, keys, buf, 0, n, &lg);
        CHECK(lg.rc_fail == 0);
        CHECK(NEV(lg, OC_PEV_RESET) == 1);
        CHECK(lg.first_reset_t == buf[i].t_mono_ns);
        CHECK(NEV(lg, OC_PEV_ABORTED) == 1);
        CHECK(NEV(lg, OC_PEV_READY) == 2);
        CHECK(NEV(lg, OC_PEV_BREAK) == 0);   /* a reset is not a seq break */
        CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
        for (size_t k = 0; k < lg.np; k++)   /* nothing spans the reset */
            CHECK(lg.pulses[k].fall.t_ns < lg.first_reset_t ||
                  lg.pulses[k].rise.t_prev_ns >= lg.first_reset_t);
        CHECK(oc_pulse_stats(&p)->resets == 1);
        struct oc_pulse_quality q;
        CHECK(oc_pulse_quality(&p, &q) == 0);
        CHECK(q.origin == (variant == 2 ? OC_ORIGIN_REPLAYED : OC_ORIGIN_SIMULATED));
    }
}

static void test_reset_restarts_seq_tracking(void)
{
    /* A new instance legitimately restarts seq at 0 and may reuse timestamps
     * ordering from its own clock reads: neither is a BREAK. */
    static struct oc_optic_key keys[MAXS];
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    size_t i = idx_at(&c, n, 4000 * SYN_MS);
    for (size_t k = 0; k < n; k++) {
        keys[k] = KEY;
        if (k >= i) {
            keys[k].instance = 7;
            buf[k].seq = (uint32_t)(k - i);
        }
    }
    struct oc_pulse p;
    struct runlog lg;
    memset(&lg, 0, sizeof lg);
    CHECK(oc_pulse_init(&p, NULL) == 0);
    feed_keys(&p, keys, buf, 0, n, &lg);
    CHECK(NEV(lg, OC_PEV_RESET) == 1 && NEV(lg, OC_PEV_BREAK) == 0);
}

static void test_first_flash_after_long_dark(void)
{
    /* One flash, 40 s of dark (hi decays, the gate closes), one flash. The
     * second flash re-opens the gate and must still be detected: losing the
     * first flash of a group would change a flash count. */
    struct syn_cfg c = syn_cfg_clean();
    struct syn_led l;
    syn_led_clear(&l);
    syn_led_add(&l, 1000 * SYN_MS, 1200 * SYN_MS);
    syn_led_add(&l, 41000 * SYN_MS, 41200 * SYN_MS);
    static struct oc_sample big[2200];
    size_t n = syn_render(&c, &l, 42000 * SYN_MS, big, 2200);
    struct runlog lg;
    run(big, n, &lg);
    CHECK(lg.rc_fail == 0);
    CHECK(NEV(lg, OC_PEV_CONTRAST_LOST) >= 1);
    CHECK(lg.np == 2);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
}

static void test_quality_view(void)
{
    struct oc_pulse p, p0;
    struct oc_pulse_quality q;
    CHECK(oc_pulse_init(&p, NULL) == 0);
    CHECK(oc_pulse_quality(NULL, &q) == -EINVAL);
    CHECK(oc_pulse_quality(&p, NULL) == -EINVAL);
    CHECK(oc_pulse_quality(&p, &q) == 0);
    CHECK(q.flags & OC_PQ_NO_STREAM);
    CHECK(q.flags & OC_PQ_WARMUP);
    CHECK(q.origin == 0 && q.contrast == 0);

    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    struct runlog lg = {0};
    feed(&p, buf, 10, &lg);
    CHECK(oc_pulse_quality(&p, &q) == 0);
    CHECK(!(q.flags & OC_PQ_NO_STREAM) && (q.flags & OC_PQ_WARMUP));
    CHECK(q.origin == OC_ORIGIN_SIMULATED);
    CHECK(q.last_t_ns == buf[9].t_mono_ns);

    feed_keys(&p, NULL, buf, 10, n, &lg);
    memcpy(&p0, &p, sizeof p);   /* byte snapshot: read-only call */
    CHECK(oc_pulse_quality(&p, &q) == 0);
    CHECK(memcmp(&p, &p0, sizeof p) == 0);   /* read-only */
    CHECK(q.flags == 0);
    CHECK(q.state == OC_PULSE_ACTIVE && q.level == OC_LVL_LOW);
    CHECK(q.baseline >= 1990 && q.baseline <= 2010);
    CHECK(q.contrast == q.envelope_hi - q.baseline);
    CHECK(q.contrast > 2000);
    CHECK(q.noise >= 0 && q.noise < 20);
    CHECK(q.last_value == 2000);
    CHECK(q.last_brk == OC_PULSE_BRK_NONE);
}

static void test_stats(void)
{
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    remove_at(&n, idx_at(&c, n, 2560 * SYN_MS));
    struct oc_pulse p;
    struct runlog lg;
    run_cfg(NULL, buf, n, &lg, &p);
    const struct oc_pulse_stats *st = oc_pulse_stats(&p);
    CHECK(st != NULL);
    CHECK(st->samples == n);
    CHECK(st->pulses == 9 && st->rises == 10 && st->aborted == 1);
    CHECK(st->unpaired == 1 && st->breaks[OC_PULSE_BRK_SEQ] == 1);
    CHECK(st->outputs == n - 2 - 2);   /* median refill at start and after break */
    CHECK(oc_pulse_stats(NULL) == NULL);
}

static void test_determinism(void)
{
    struct syn_cfg c;
    struct syn_led l;
    make_clean(&c, &l);
    c.noise = 120;
    c.jitter_ns = 4 * SYN_MS;
    c.ramp_per_s = 200;
    size_t n = syn_render(&c, &l, 7000 * SYN_MS, buf, MAXS);
    struct runlog a, b;
    run(buf, n, &a);
    run(buf, n, &b);
    CHECK(a.rc_fail == 0 && a.np == 10);
    CHECK(a.hash == b.hash);
    c.seed = 999u;   /* different noise: still the same pulses */
    n = syn_render(&c, &l, 7000 * SYN_MS, buf, MAXS);
    run(buf, n, &b);
    CHECK(b.np == 10 && false_pulses(&b, &l, c.t0_ns) == 0);
}

static void test_drift_alone_never_opens_gate(void)
{
    /* Slow and fast ambient ramps, no LED: no edges, never ACTIVE. */
    static const int32_t ramps[] = {20, 500, 3000, -500};
    for (size_t k = 0; k < sizeof ramps / sizeof ramps[0]; k++) {
        struct syn_cfg c = syn_cfg_clean();
        struct syn_led l;
        syn_led_clear(&l);
        c.dark = ramps[k] < 0 ? 12000 : 1000;
        c.ramp_per_s = ramps[k];
        c.noise = 50;
        size_t n = syn_render(&c, &l, 3000 * SYN_MS, buf, MAXS);
        struct runlog lg;
        run(buf, n, &lg);
        CHECK(lg.rc_fail == 0);
        CHECK(NEV(lg, OC_PEV_CONTRAST_OK) == 0);
        CHECK(NEV(lg, OC_PEV_RISE) == 0 && lg.np == 0);
        CHECK(NEV(lg, OC_PEV_STUCK_HIGH) == 0);
    }
}

static void test_extreme_ramp_no_false_pulse(void)
{
    /* 2000 counts/s under 3000-count flashes: lo may lag; flashes may be
     * missed, but every reported pulse must be a true flash. */
    struct syn_cfg c = syn_cfg_clean();
    struct syn_led l;
    syn_led_clear(&l);
    uint64_t end = syn_led_train(&l, 1000 * SYN_MS, 200 * SYN_MS, 800 * SYN_MS, 9);
    c.dark = 1000;
    c.ramp_per_s = 2000;
    c.noise = 50;
    size_t n = syn_render(&c, &l, end, buf, MAXS);
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.rc_fail == 0);
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
}

static void test_outlier_at_edge_conservative_bounds(void)
{
    /* One outlier on the first dark sample after pulse 0 makes the median
     * extend the pulse by one sample: the nominal fall interval misses the
     * true off time; the conservative one contains it. */
    struct syn_cfg c;
    struct syn_led l;
    size_t n = make_clean(&c, &l);
    size_t i = idx_at(&c, n, 1200 * SYN_MS);
    buf[i].value = 5000;
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.np == 10);
    const struct oc_pulse_info *p = &lg.pulses[0];
    uint64_t off = c.t0_ns + 1200 * SYN_MS;
    CHECK(!(off > p->fall.t_prev_ns && off <= p->fall.t_ns));   /* nominal misses */
    CHECK(off > p->fall.t_early_ns && off <= p->fall.t_late_ns); /* conservative holds */
    CHECK(false_pulses(&lg, &l, c.t0_ns) == 0);
}

static void test_ambient_flash_like_step_is_a_pulse(void)
{
    /* KNOWN LIMITATION, pinned: a 300 ms ambient excursion with LED-like
     * contrast is reported as a pulse. This module cannot tell it from a
     * flash; S5.2 timing/agreement and shrouding must deal with it. */
    struct syn_cfg c = syn_cfg_clean();
    struct syn_led l;
    syn_led_clear(&l);
    syn_led_add(&l, 1000 * SYN_MS, 1300 * SYN_MS);   /* stands for ambient light */
    size_t n = syn_render(&c, &l, 2000 * SYN_MS, buf, MAXS);
    struct runlog lg;
    run(buf, n, &lg);
    CHECK(lg.np == 1);
}

int main(void)
{
    RUN(test_cfg);
    RUN(test_invalid_input);
    RUN(test_clean_square);
    RUN(test_noise_spikes_jitter);
    RUN(test_spikes_without_median_are_pulses);
    RUN(test_ambient_ramp);
    RUN(test_ambient_step_stuck_high);
    RUN(test_led_on_too_long);
    RUN(test_low_contrast_and_constant);
    RUN(test_status_breaks);
    RUN(test_optical_saturation);
    RUN(test_optical_saturation_full);
    RUN(test_seq_gap_and_duplicate);
    RUN(test_seq_wrap);
    RUN(test_timestamp_breaks);
    RUN(test_no_edge_across_break_median_off);
    RUN(test_non_ok_run_is_not_dark);
    RUN(test_reset_on_identity_change);
    RUN(test_reset_restarts_seq_tracking);
    RUN(test_first_flash_after_long_dark);
    RUN(test_quality_view);
    RUN(test_stats);
    RUN(test_determinism);
    RUN(test_drift_alone_never_opens_gate);
    RUN(test_extreme_ramp_no_false_pulse);
    RUN(test_outlier_at_edge_conservative_bounds);
    RUN(test_ambient_flash_like_step_is_a_pulse);
    if (failures != 0) {
        fprintf(stderr, "test_pulse: %d FAILED\n", failures);
        return 1;
    }
    fprintf(stderr, "test_pulse: all passed\n");
    return 0;
}
