/* Tests for oc_flash (S5.2, include/oc_flash.h).
 *
 * Every input is SYNTHETIC (tests/optic_synth.h). The timing profile below is
 * an arbitrary TEST profile, not documentation of any wheelchair controller,
 * and the patterns have no diagnostic meaning. Nothing here is hardware
 * evidence. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_flash.h"
#include "optic_synth.h"
#include "same_fields.h"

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
#define MS SYN_MS

static struct oc_sample buf[MAXS];
static struct oc_optic_key keys[MAXS];

static const struct oc_optic_key KEY = {
    .session_id = 0x1234u, .instance = 1u, .origin = OC_ORIGIN_SIMULATED};

/* Synthetic TEST profile (not a controller): flash 100-400 ms, intra-group
 * dark 150-500 ms, group gap 900-1600 ms, cycle gap 2500-6000 ms. */
static struct oc_flash_cfg test_cfg(void)
{
    struct oc_flash_cfg c;
    oc_flash_cfg_default(&c);
    c.prof = (struct oc_flash_profile){
        .on_min_ns = 100 * MS, .on_max_ns = 400 * MS,
        .gap_min_ns = 150 * MS, .gap_max_ns = 500 * MS,
        .group_gap_min_ns = 900 * MS, .group_gap_max_ns = 1600 * MS,
        .cycle_gap_min_ns = 2500 * MS, .cycle_gap_max_ns = 6000 * MS,
        .max_groups = OC_FLASH_MAX_GROUPS, .max_flashes = OC_FLASH_MAX_FLASHES,
    };
    return c;
}

/* Signal timing used with that profile. */
#define ON (200 * MS)
#define GAP (300 * MS)
#define GGAP (1200 * MS)
#define CGAP (3000 * MS)

static const uint8_t P23[] = {2, 3};

/* Renders `cycles` repetitions of groups starting at start_ns (may be < 0). */
static size_t render(struct syn_cfg *c, struct syn_led *l, int64_t start_ns,
                     const uint8_t *g, size_t ng, unsigned cycles)
{
    syn_led_clear(l);
    int64_t end = syn_led_pattern(l, start_ns, g, ng, ON, GAP, GGAP, CGAP, cycles);
    return syn_render(c, l, (uint64_t)end, buf, MAXS);
}

static size_t render_clean(struct syn_cfg *c, struct syn_led *l, const uint8_t *g,
                           size_t ng, unsigned cycles)
{
    *c = syn_cfg_clean();
    return render(c, l, 1000 * MS, g, ng, cycles);
}

/* Feeds samples [from, to) with keys (NULL -> KEY). Counts nonzero returns. */
static int feed(struct oc_flash *f, const struct oc_optic_key *k, size_t from,
                size_t to)
{
    int bad = 0;
    for (size_t i = from; i < to; i++)
        if (oc_flash_push(f, k != NULL ? &k[i] : &KEY, &buf[i]) != 0)
            bad++;
    return bad;
}

static struct oc_flash_result run_cfg(const struct oc_flash_cfg *cfg, size_t n,
                                      const struct oc_optic_key *k)
{
    static struct oc_flash f;
    struct oc_flash_result r;
    memset(&r, 0, sizeof r);
    if (oc_flash_init(&f, cfg, buf[0].t_mono_ns) != 0)
        return r;
    if (feed(&f, k, 0, n) != 0)
        return r;
    return *oc_flash_result(&f);
}

static struct oc_flash_result run(size_t n)
{
    struct oc_flash_cfg c = test_cfg();
    return run_cfg(&c, n, NULL);
}

static bool pat_is(const struct oc_flash_pattern *p, const uint8_t *g, size_t ng)
{
    if (p->n_groups != ng)
        return false;
    for (size_t i = 0; i < ng; i++)
        if (p->groups[i] != g[i])
            return false;
    return true;
}

static uint32_t anomaly_total(const struct oc_flash_result *r)
{
    uint32_t s = 0;
    for (int i = 0; i < OC_FA_COUNT; i++)
        s += r->anomalies[i];
    return s;
}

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

/* Cycle k (0-based) of a clean P23 render starts at 1000 + k * 6100 ms. */
#define CYC(k) ((uint64_t)(1000 + (k) * 6100) * MS)

/* ---------------------------------------------------------------- tests */

static void test_config(void)
{
    struct oc_flash_cfg d;
    oc_flash_cfg_default(&d);
    CHECK(d.agree_cycles == 2 && d.min_samples == 3);
    CHECK(d.capture_max_ns == 60000 * MS);
    CHECK(oc_pulse_cfg_check(&d.pulse) == 0);
    CHECK(oc_flash_cfg_check(&d) == -EINVAL);   /* no built-in profile */
    CHECK(oc_flash_cfg_check(NULL) == -EINVAL);

    struct oc_flash_cfg c = test_cfg(), b;
    CHECK(oc_flash_cfg_check(&c) == 0);
#define BAD(stmt)                                \
    do {                                         \
        b = c;                                   \
        stmt;                                    \
        CHECK(oc_flash_cfg_check(&b) == -EINVAL); \
    } while (0)
    BAD(b.prof.on_min_ns = 0);
    BAD(b.prof.on_max_ns = b.prof.on_min_ns - 1);
    BAD(b.prof.gap_max_ns = b.prof.gap_min_ns - 1);
    BAD(b.prof.group_gap_min_ns = b.prof.gap_max_ns);        /* overlap */
    BAD(b.prof.group_gap_max_ns = b.prof.group_gap_min_ns - 1);
    BAD(b.prof.cycle_gap_min_ns = b.prof.group_gap_max_ns);  /* overlap */
    BAD(b.prof.cycle_gap_max_ns = b.prof.cycle_gap_min_ns - 1);
    BAD(b.prof.on_max_ns = b.pulse.max_high_ns);
    BAD(b.prof.on_min_ns = 59 * MS);    /* < 3 x 20 ms */
    BAD(b.prof.gap_min_ns = 59 * MS);
    BAD(b.min_samples = 6);             /* 6 x 20 > on_min 100 */
    BAD(b.min_samples = 1);
    BAD(b.prof.max_groups = 0);
    BAD(b.prof.max_groups = OC_FLASH_MAX_GROUPS + 1);
    BAD(b.prof.max_flashes = 0);
    BAD(b.prof.max_flashes = OC_FLASH_MAX_FLASHES + 1);
    BAD(b.agree_cycles = 1);
    BAD(b.agree_cycles = OC_FLASH_MAX_AGREE + 1);
    BAD(b.capture_max_ns = 0);
    BAD(b.capture_max_ns = OC_FLASH_CAPTURE_MAX_NS + 1);
    BAD(b.pulse.snr_min = 0);
#undef BAD
    b = c;
    b.prof.on_min_ns = 60 * MS;   /* exactly 3 x 20 ms */
    b.prof.gap_min_ns = 60 * MS;
    CHECK(oc_flash_cfg_check(&b) == 0);

    struct oc_flash f, f0;
    memset(&f, 0x5A, sizeof f);
    memcpy(&f0, &f, sizeof f);   /* byte snapshot: untouched on error */
    CHECK(oc_flash_init(&f, &d, 1) == -EINVAL);
    CHECK(memcmp(&f, &f0, sizeof f) == 0);
    CHECK(oc_flash_init(NULL, &c, 1) == -EINVAL);
    CHECK(oc_flash_init(&f, NULL, 1) == -EINVAL);
    CHECK(oc_flash_begin(NULL, 1) == -EINVAL);
    CHECK(oc_flash_tick(NULL, 1) == -EINVAL);
    CHECK(oc_flash_result(NULL) == NULL);
    CHECK(oc_flash_phase(NULL) == 0);
}

static void test_invalid_push(void)
{
    struct oc_flash_cfg c = test_cfg();
    struct oc_flash f, f0;
    struct syn_cfg s;
    struct syn_led l;
    render_clean(&s, &l, P23, 2, 1);
    CHECK(oc_flash_init(&f, &c, buf[0].t_mono_ns) == 0);
    CHECK(feed(&f, NULL, 0, 30) == 0);
    memcpy(&f0, &f, sizeof f);   /* byte snapshot: untouched on error */
    struct oc_optic_key k = KEY;
    k.origin = OC_ORIGIN_LIVE;   /* key/sample origin mismatch */
    CHECK(oc_flash_push(&f, &k, &buf[30]) == -EINVAL);
    CHECK(oc_flash_push(NULL, &KEY, &buf[30]) == -EINVAL);
    CHECK(oc_flash_push(&f, NULL, &buf[30]) == -EINVAL);
    CHECK(oc_flash_push(&f, &KEY, NULL) == -EINVAL);
    struct oc_sample bad = buf[30];
    bad.source = OC_SOURCE_DISTANCE;
    CHECK(oc_flash_push(&f, &KEY, &bad) == -EINVAL);
    CHECK(memcmp(&f, &f0, sizeof f) == 0);
    CHECK(oc_flash_result(&f)->verdict == OC_FLASH_PENDING);
}

static void test_clean_candidate_and_frozen(void)
{
    struct syn_cfg s;
    struct syn_led l;
    size_t n = render_clean(&s, &l, P23, 2, 4);
    struct oc_flash_cfg c = test_cfg();
    static struct oc_flash f;
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    CHECK(oc_flash_phase(&f) == OC_FP_SEEK);

    /* until the end of cycle 2's trailing gap */
    size_t cut = idx_at(&s, n, CYC(3));
    CHECK(feed(&f, NULL, 0, cut) == 0);
    const struct oc_flash_result *r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_CANDIDATE);
    CHECK(r->reason == OC_FR_NONE);
    CHECK(pat_is(&r->pattern, P23, 2));
    CHECK(r->cycles_agreed == 2 && r->cycles_complete == 2);
    CHECK(anomaly_total(r) == 0);
    CHECK(r->key_bound && r->key.session_id == KEY.session_id &&
          r->key.instance == KEY.instance && r->key.origin == OC_ORIGIN_SIMULATED);
    CHECK(r->t_start_ns == s.t0_ns);
    CHECK(r->t_first_cycle_ns == s.t0_ns + CYC(1));
    /* verdict when cycle 2's trailing dark is certainly >= 2500 ms */
    CHECK(r->t_verdict_ns > s.t0_ns + CYC(2) + 3100 * MS + 2500 * MS);
    CHECK(r->t_verdict_ns < s.t0_ns + CYC(3));
    CHECK(r->on.lo == 140 * MS && r->on.hi == 260 * MS);
    CHECK(r->gap.lo == 240 * MS && r->gap.hi == 360 * MS);
    CHECK(r->group_gap.lo == 1140 * MS && r->group_gap.hi == 1260 * MS);
    CHECK(r->cycle_gap.lo == 2940 * MS && r->cycle_gap.hi == 3060 * MS);
    CHECK(r->quality.flags == 0 && r->quality.origin == OC_ORIGIN_SIMULATED);

    /* frozen: more data, a NACK, a far tick */
    struct oc_flash_result r0;
    memcpy(&r0, r, sizeof r0);   /* byte snapshot (padding included): the frozen result must not change */
    CHECK(feed(&f, NULL, cut, n) == 0);
    struct oc_sample nack = buf[n - 1];
    nack.seq++;
    nack.t_mono_ns += 20 * MS;
    nack.status = OC_ST_NACK;
    nack.value = 0;
    CHECK(oc_flash_push(&f, &KEY, &nack) == 0);
    CHECK(oc_flash_tick(&f, s.t0_ns + 1000000 * MS) == 0);
    CHECK(memcmp(oc_flash_result(&f), &r0, sizeof r0) == 0);
}

static void test_pattern_shapes(void)
{
    static const uint8_t p1[] = {1}, p5[] = {5}, p314[] = {3, 1, 4},
                         p16[] = {16}, p8x1[] = {1, 1, 1, 1, 1, 1, 1, 1};
    static const struct {
        const uint8_t *g;
        size_t ng;
    } cases[] = {{p1, 1}, {p5, 1}, {p314, 3}, {p16, 1}, {p8x1, 8}};
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        struct syn_cfg s;
        struct syn_led l;
        size_t n = render_clean(&s, &l, cases[k].g, cases[k].ng, 4);
        struct oc_flash_result r = run(n);
        CHECK(r.verdict == OC_FLASH_CANDIDATE);
        CHECK(pat_is(&r.pattern, cases[k].g, cases[k].ng));
    }
}

static void test_limits_exceeded(void)
{
    struct syn_cfg s;
    struct syn_led l;
    static const uint8_t p5[] = {5}, p111[] = {1, 1, 1};
    struct oc_flash_cfg c = test_cfg();

    c.prof.max_flashes = 4;
    size_t n = render_clean(&s, &l, p5, 1, 6);
    struct oc_flash_result r = run_cfg(&c, n, NULL);
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_TOO_MANY_FLASHES] >= 3);
    CHECK(r.cycles_complete == 0);

    c = test_cfg();
    c.prof.max_groups = 2;
    n = render_clean(&s, &l, p111, 3, 6);
    r = run_cfg(&c, n, NULL);
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_TOO_MANY_GROUPS] >= 3);
}

static void test_phase_offsets(void)
{
    /* Start the capture anywhere in the cycle, including mid-flash and
     * mid-group: the partial first cycle is never counted, so the result is
     * always the full pattern and never a conflict. */
    for (int64_t off = 0; off < 6100; off += 290) {
        struct syn_cfg s = syn_cfg_clean();
        struct syn_led l;
        size_t n = render(&s, &l, -off * (int64_t)MS, P23, 2, 5);
        struct oc_flash_result r = run(n);
        if (r.verdict != OC_FLASH_CANDIDATE || !pat_is(&r.pattern, P23, 2))
            fprintf(stderr, "  offset %lld ms: verdict %u reason %u\n",
                    (long long)off, r.verdict, r.reason);
        CHECK(r.verdict == OC_FLASH_CANDIDATE);
        CHECK(pat_is(&r.pattern, P23, 2));
    }
}

static void test_partial_first_cycle_never_counts(void)
{
    /* Starts in group 2 of a cycle (a partial "[2]"), then exactly one full
     * cycle and its gap. One complete cycle is not agreement. */
    struct syn_cfg s = syn_cfg_clean();
    struct syn_led l;
    size_t n = render(&s, &l, -(int64_t)(1300 * MS), P23, 2, 2);
    static struct oc_flash f;
    struct oc_flash_cfg c = test_cfg();
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    CHECK(feed(&f, NULL, 0, n) == 0);
    CHECK(oc_flash_result(&f)->verdict == OC_FLASH_PENDING);
    CHECK(oc_flash_result(&f)->cycles_complete == 1);
    CHECK(oc_flash_tick(&f, s.t0_ns + c.capture_max_ns) == 0);
    const struct oc_flash_result *r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_REJECTED);
    CHECK(r->reason == OC_FR_TIMEOUT_NO_AGREEMENT);
    CHECK(pat_is(&r->pattern, P23, 2));   /* the reference, not a candidate */
}

static void test_noise_jitter_ambient(void)
{
    struct syn_cfg s;
    struct syn_led l;
    size_t n = render_clean(&s, &l, P23, 2, 4);
    s.noise = 100;
    s.jitter_ns = 3 * MS;
    s.ramp_per_s = 100;
    s.spike_every = 53;
    s.spike_amp = 2000;
    n = syn_render(&s, &l, CYC(4), buf, MAXS);
    struct oc_flash_result r = run(n);
    CHECK(r.verdict == OC_FLASH_CANDIDATE);
    CHECK(pat_is(&r.pattern, P23, 2));
}

/* Renders P23 with one timing parameter replaced. */
static struct oc_flash_result run_timing(uint64_t on, uint64_t gap,
                                         uint64_t ggap, uint64_t cgap,
                                         unsigned cycles)
{
    struct syn_cfg s = syn_cfg_clean();
    struct syn_led l;
    syn_led_clear(&l);
    int64_t end = syn_led_pattern(&l, 1000 * MS, P23, 2, on, gap, ggap, cgap, cycles);
    size_t n = syn_render(&s, &l, (uint64_t)end, buf, MAXS);
    return run(n);
}

static void test_uncertainty_boundaries(void)
{
    /* Clean 20 ms sampling with median3: conservative intervals are the true
     * value +/- 60 ms. A value is accepted only if the whole interval fits. */
    struct oc_flash_result r;

    r = run_timing(ON, 440 * MS, GGAP, CGAP, 4);   /* [380, 500] fits */
    CHECK(r.verdict == OC_FLASH_CANDIDATE && pat_is(&r.pattern, P23, 2));
    r = run_timing(ON, 460 * MS, GGAP, CGAP, 4);   /* [400, 520] straddles 500 */
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_GAP_AMBIGUOUS] > 0);
    CHECK(r.cycles_complete == 0);

    r = run_timing(340 * MS, GAP, GGAP, CGAP, 4);  /* [280, 400] fits */
    CHECK(r.verdict == OC_FLASH_CANDIDATE);
    r = run_timing(360 * MS, GAP, GGAP, CGAP, 4);  /* [300, 420] straddles 400 */
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_PULSE_AMBIGUOUS] > 0);

    r = run_timing(ON, GAP, 700 * MS, CGAP, 4);    /* between gap classes */
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_GAP_AMBIGUOUS] > 0);

    r = run_timing(ON, GAP, 1540 * MS, CGAP, 4);   /* [1480, 1600] fits */
    CHECK(r.verdict == OC_FLASH_CANDIDATE);
    r = run_timing(ON, GAP, 1560 * MS, CGAP, 4);   /* [1500, 1620] straddles */
    CHECK(r.verdict != OC_FLASH_CANDIDATE);

    /* cycle gap just above cycle_gap_min but uncertain: [2480, 2600] */
    r = run_timing(ON, GAP, GGAP, 2540 * MS, 5);
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_GAP_AMBIGUOUS] > 0);
    r = run_timing(ON, GAP, GGAP, 2560 * MS, 5);   /* [2500, 2620]: certain */
    CHECK(r.verdict == OC_FLASH_CANDIDATE);

    /* cycle gap near cycle_gap_max: consecutive only if wholly inside */
    r = run_timing(ON, GAP, GGAP, 5940 * MS, 4);   /* [5880, 6000] */
    CHECK(r.verdict == OC_FLASH_CANDIDATE);
    r = run_timing(ON, GAP, GGAP, 5960 * MS, 4);   /* [5900, 6020] */
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_OVERLONG_CYCLE_GAP] > 0);
    CHECK(r.reason == OC_FR_TIMEOUT_NO_AGREEMENT || r.verdict == OC_FLASH_PENDING);

    /* flash wholly out of band */
    r = run_timing(500 * MS, GAP, GGAP, CGAP, 4);  /* [440, 560] */
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_PULSE_RANGE] > 0);
}

/* Builds cycles from explicit patterns (each followed by CGAP). */
static size_t render_seq(struct syn_cfg *s, struct syn_led *l,
                         const uint8_t *const *pats, const size_t *nps, size_t k)
{
    *s = syn_cfg_clean();
    syn_led_clear(l);
    int64_t t = 1000 * MS;
    for (size_t i = 0; i < k; i++)
        t = syn_led_pattern(l, t, pats[i], nps[i], ON, GAP, GGAP, CGAP, 1);
    return syn_render(s, l, (uint64_t)t, buf, MAXS);
}

static void test_conflict(void)
{
    static const uint8_t p24[] = {2, 4}, p22[] = {2, 2}, p33[] = {3, 3};
    struct syn_cfg s;
    struct syn_led l;

    /* partial-unverified, ref [2,3], then [2,4] */
    const uint8_t *a[] = {P23, P23, p24, P23};
    size_t na[] = {2, 2, 2, 2};
    size_t n = render_seq(&s, &l, a, na, 4);
    struct oc_flash_result r = run(n);
    CHECK(r.verdict == OC_FLASH_REJECTED && r.reason == OC_FR_CONFLICT);
    CHECK(pat_is(&r.pattern, P23, 2));
    CHECK(pat_is(&r.conflict, p24, 2));
    CHECK(r.cycles_complete == 2);

    /* a missed flash in cycle 3 is not corrected: [2,3] vs [2,2] */
    const uint8_t *b[] = {P23, P23, p22, P23, P23};
    size_t nb[] = {2, 2, 2, 2, 2};
    n = render_seq(&s, &l, b, nb, 5);
    r = run(n);
    CHECK(r.verdict == OC_FLASH_REJECTED && r.reason == OC_FR_CONFLICT);
    CHECK(pat_is(&r.conflict, p22, 2));

    /* conflict across an anomaly: [2,3], garbled cycle, [3,3] */
    const uint8_t *cpat[] = {P23, P23, P23, p33};
    size_t nc[] = {2, 2, 2, 2};
    n = render_seq(&s, &l, cpat, nc, 4);
    /* garble cycle index 2: its first flash lasts 450 ms (out of band) */
    for (size_t i = 0; i < l.n; i++)
        if (l.on_ns[i] == CYC(2))
            l.off_ns[i] = CYC(2) + 450 * MS;
    n = syn_render(&s, &l, CYC(4) + 1500 * MS, buf, MAXS);   /* [3,3] + its gap */
    r = run(n);
    CHECK(r.anomalies[OC_FA_PULSE_AMBIGUOUS] > 0);   /* [390, 510] vs on_max 400 */
    CHECK(r.verdict == OC_FLASH_REJECTED && r.reason == OC_FR_CONFLICT);
    CHECK(pat_is(&r.conflict, p33, 2));
}

static void test_missing_samples(void)
{
    static const uint64_t where[] = {
        500,                      /* lead dark, before any flash */
        6100 + 1000 + 100,        /* inside a flash of cycle 1 */
        6100 + 1000 + 3100 + 1500 /* inside cycle 1's trailing gap */
    };
    for (size_t k = 0; k < sizeof where / sizeof where[0]; k++) {
        struct syn_cfg s;
        struct syn_led l;
        size_t n = render_clean(&s, &l, P23, 2, 4);
        remove_at(&n, idx_at(&s, n, where[k] * MS));
        struct oc_flash_result r = run(n);
        CHECK(r.verdict == OC_FLASH_REJECTED);
        CHECK(r.reason == OC_FR_DISCONTINUITY && r.brk == OC_PULSE_BRK_SEQ);
    }
    /* timestamp stall (contiguous seq) inside a cycle gap */
    struct syn_cfg s;
    struct syn_led l;
    size_t n = render_clean(&s, &l, P23, 2, 4);
    size_t i = idx_at(&s, n, CYC(1) + 4500 * MS);
    for (size_t k = i; k < n; k++)
        buf[k].t_mono_ns += 200 * MS;
    struct oc_flash_result r = run(n);
    CHECK(r.reason == OC_FR_DISCONTINUITY && r.brk == OC_PULSE_BRK_TS_GAP);
}

static void test_invalid_statuses(void)
{
    static const struct {
        uint8_t st;
        int32_t value;
        uint8_t brk;
    } cases[] = {
        {OC_ST_NACK, 0, OC_PULSE_BRK_NON_OK},     {OC_ST_TIMEOUT, 0, OC_PULSE_BRK_NON_OK},
        {OC_ST_IO_ERR, 0, OC_PULSE_BRK_NON_OK},   {OC_ST_STALE, 0, OC_PULSE_BRK_NON_OK},
        {OC_ST_SATURATED, 0, OC_PULSE_BRK_ADC_CLIP}, {OC_ST_OK, 24000, OC_PULSE_BRK_OPTICAL_SAT},
    };
    for (size_t k = 0; k < sizeof cases / sizeof cases[0]; k++) {
        struct syn_cfg s;
        struct syn_led l;
        size_t n = render_clean(&s, &l, P23, 2, 4);
        size_t i = idx_at(&s, n, CYC(2) + 50 * MS);
        buf[i].status = cases[k].st;
        buf[i].value = cases[k].value;
        struct oc_flash_result r = run(n);
        CHECK(r.verdict == OC_FLASH_REJECTED && r.reason == OC_FR_DISCONTINUITY);
        CHECK(r.brk == cases[k].brk);
        CHECK(r.cycles_complete <= 1);
    }
}

static void test_identity(void)
{
    for (int variant = 0; variant < 3; variant++) {
        struct syn_cfg s;
        struct syn_led l;
        size_t n = render_clean(&s, &l, P23, 2, 4);
        size_t i = idx_at(&s, n, CYC(2) + 600 * MS);
        for (size_t k = 0; k < n; k++) {
            keys[k] = KEY;
            if (k >= i) {
                if (variant == 0)
                    keys[k].instance = 2;
                else if (variant == 1)
                    keys[k].session_id = 0x777u;
                else {
                    keys[k].origin = OC_ORIGIN_REPLAYED;
                    buf[k].origin = OC_ORIGIN_REPLAYED;
                }
            }
        }
        struct oc_flash_cfg c = test_cfg();
        struct oc_flash_result r = run_cfg(&c, n, keys);
        CHECK(r.verdict == OC_FLASH_REJECTED && r.reason == OC_FR_IDENTITY_CHANGED);
        CHECK(r.key.instance == KEY.instance && r.key.origin == OC_ORIGIN_SIMULATED);
    }
}

static void test_initial_binding_is_not_a_change(void)
{
    /* The detector saw stream A before the attempt; the attempt then begins
     * on stream B (a restarted reader). Binding B is not an identity change. */
    struct syn_cfg s;
    struct syn_led l;
    size_t n = render_clean(&s, &l, P23, 2, 5);
    size_t i = idx_at(&s, n, 5000 * MS);
    struct oc_optic_key b = KEY;
    b.instance = 9;
    for (size_t k = 0; k < n; k++) {
        keys[k] = k < i ? KEY : b;
        if (k >= i)
            buf[k].seq = (uint32_t)(k - i);   /* new instance restarts seq */
    }
    static struct oc_flash f;
    struct oc_flash_cfg c = test_cfg();
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    CHECK(feed(&f, keys, 0, i) == 0);
    CHECK(oc_flash_begin(&f, buf[i].t_mono_ns) == 0);
    CHECK(feed(&f, keys, i, n) == 0);
    const struct oc_flash_result *r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_CANDIDATE);
    CHECK(r->key.instance == 9);
    CHECK(pat_is(&r->pattern, P23, 2));
}

static void test_undersampling_runtime(void)
{
    /* Samples actually arrive every 40 ms although the profile was checked
     * against a 20 ms nominal period with min_samples 6. */
    struct oc_flash_cfg c = test_cfg();
    c.min_samples = 6;
    c.prof.on_min_ns = 120 * MS;
    c.prof.gap_min_ns = 120 * MS;
    c.prof.gap_max_ns = 600 * MS;
    CHECK(oc_flash_cfg_check(&c) == 0);

    struct syn_cfg s = syn_cfg_clean();
    s.period_ns = 40 * MS;
    struct syn_led l;
    syn_led_clear(&l);
    int64_t end = syn_led_pattern(&l, 1000 * MS, P23, 2, 200 * MS, 400 * MS,
                                  GGAP, CGAP, 4);   /* 5 HIGH outputs per flash */
    size_t n = syn_render(&s, &l, (uint64_t)end, buf, MAXS);
    struct oc_flash_result r = run_cfg(&c, n, NULL);
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_UNDERSAMPLED_ON] > 0);

    syn_led_clear(&l);   /* 260 ms flashes (>= 6 outputs), 200 ms gaps: 5 LOW */
    end = syn_led_pattern(&l, 1000 * MS, P23, 2, 260 * MS, 200 * MS, GGAP, CGAP, 4);
    n = syn_render(&s, &l, (uint64_t)end, buf, MAXS);
    r = run_cfg(&c, n, NULL);
    CHECK(r.verdict != OC_FLASH_CANDIDATE);
    CHECK(r.anomalies[OC_FA_UNDERSAMPLED_DARK] > 0);
}

static void test_aliasing_limitation_pinned(void)
{
    /* KNOWN LIMITATION, pinned: a 15 ms flash that falls between 20 ms
     * samples in every cycle (phase-locked) leaves no sample. The cycles
     * then agree on a WRONG count ([2,2] instead of [2,3]). Runtime
     * resolution checks cannot see a flash that produced no sample; only a
     * profile with on_min/gap_min well above the sampling period and real
     * timing variation make this unlikely. */
    struct syn_cfg s = syn_cfg_clean();
    struct syn_led l;
    syn_led_clear(&l);
    static const uint8_t p22[] = {2, 2};
    for (unsigned k = 0; k < 4; k++) {
        uint64_t c0 = CYC(k);
        syn_led_pattern(&l, (int64_t)c0, P23, 2, ON, GAP, GGAP, CGAP, 1);
        /* replace the last flash of group 2 by a 15 ms flash between samples */
        for (size_t i = 0; i < l.n; i++)
            if (l.on_ns[i] == c0 + 2900 * MS) {
                l.on_ns[i] = c0 + 2902 * MS;
                l.off_ns[i] = c0 + 2917 * MS;
            }
    }
    size_t n = syn_render(&s, &l, CYC(4), buf, MAXS);
    struct oc_flash_result r = run(n);
    CHECK(r.verdict == OC_FLASH_CANDIDATE);
    CHECK(pat_is(&r.pattern, p22, 2));   /* wrong, and not detectable here */
}

static void test_timeouts(void)
{
    struct oc_flash_cfg c = test_cfg();
    static struct oc_flash f;
    struct syn_cfg s;
    struct syn_led l;
    const struct oc_flash_result *r;

    /* no samples at all */
    CHECK(oc_flash_init(&f, &c, 1000 * MS) == 0);
    CHECK(oc_flash_tick(&f, 1000 * MS + c.capture_max_ns - 1) == 0);
    CHECK(oc_flash_result(&f)->verdict == OC_FLASH_PENDING);
    CHECK(oc_flash_tick(&f, 1000 * MS + c.capture_max_ns) == 0);
    r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_REJECTED && r->reason == OC_FR_TIMEOUT_NO_SIGNAL);
    CHECK(r->t_verdict_ns == 1000 * MS + c.capture_max_ns);
    CHECK(!r->key_bound);
    CHECK(r->quality.flags & OC_PQ_NO_STREAM);

    /* dark-only samples reach the timeout by their own timestamps */
    c.capture_max_ns = 10000 * MS;
    s = syn_cfg_clean();
    syn_led_clear(&l);
    size_t n = syn_render(&s, &l, 12000 * MS, buf, MAXS);
    struct oc_flash_result rr = run_cfg(&c, n, NULL);
    CHECK(rr.verdict == OC_FLASH_REJECTED && rr.reason == OC_FR_TIMEOUT_NO_SIGNAL);
    CHECK(rr.t_verdict_ns >= s.t0_ns + 10000 * MS && rr.t_verdict_ns < s.t0_ns + 10040 * MS);

    /* continuous flashing, no cycle gap: never a boundary */
    syn_led_clear(&l);
    syn_led_train(&l, 1000 * MS, ON, GAP, 30);
    n = syn_render(&s, &l, 12000 * MS, buf, MAXS);
    rr = run_cfg(&c, n, NULL);
    CHECK(rr.reason == OC_FR_TIMEOUT_NO_BOUNDARY && rr.pulses_seen > 0);

    /* boundary seen, capture ends inside cycle 2 */
    c.capture_max_ns = 12000 * MS;
    n = render_clean(&s, &l, P23, 2, 3);
    rr = run_cfg(&c, n, NULL);
    CHECK(rr.reason == OC_FR_TIMEOUT_INCOMPLETE && rr.cycles_complete == 0);
}

static void test_tick_never_establishes_darkness(void)
{
    /* Feed through cycle 2's last flash plus 1 s of dark, then nothing.
     * Ticks advance far past cycle_gap_min: no cycle may complete. */
    struct syn_cfg s;
    struct syn_led l;
    size_t n = render_clean(&s, &l, P23, 2, 4);
    size_t cut = idx_at(&s, n, CYC(1) + 3100 * MS + 1000 * MS);
    struct oc_flash_cfg c = test_cfg();
    static struct oc_flash f;
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    CHECK(feed(&f, NULL, 0, cut) == 0);
    CHECK(oc_flash_phase(&f) == OC_FP_IN_CYCLE);
    for (uint64_t t = buf[cut - 1].t_mono_ns; t < s.t0_ns + c.capture_max_ns;
         t += 500 * MS)
        CHECK(oc_flash_tick(&f, t) == 0);
    CHECK(oc_flash_result(&f)->cycles_complete == 0);
    CHECK(oc_flash_result(&f)->verdict == OC_FLASH_PENDING);
    CHECK(oc_flash_tick(&f, s.t0_ns + c.capture_max_ns) == 0);
    CHECK(oc_flash_result(&f)->reason == OC_FR_TIMEOUT_INCOMPLETE);
}

static void test_new_attempt_after_verdict(void)
{
    struct syn_cfg s;
    struct syn_led l;
    size_t n = render_clean(&s, &l, P23, 2, 8);
    struct oc_flash_cfg c = test_cfg();
    static struct oc_flash f;
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    size_t cut = idx_at(&s, n, CYC(3));
    CHECK(feed(&f, NULL, 0, cut) == 0);
    CHECK(oc_flash_result(&f)->verdict == OC_FLASH_CANDIDATE);
    CHECK(oc_flash_begin(&f, buf[cut].t_mono_ns) == 0);
    CHECK(oc_flash_result(&f)->verdict == OC_FLASH_PENDING);
    CHECK(oc_flash_phase(&f) == OC_FP_SEEK);
    CHECK(feed(&f, NULL, cut, n) == 0);   /* same stream: no spurious break */
    const struct oc_flash_result *r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_CANDIDATE && pat_is(&r->pattern, P23, 2));
    CHECK(r->t_start_ns == buf[cut].t_mono_ns);
}

static void test_provenance(void)
{
    static const uint8_t origins[] = {OC_ORIGIN_LIVE, OC_ORIGIN_SIMULATED,
                                      OC_ORIGIN_REPLAYED};
    for (size_t k = 0; k < 3; k++) {
        struct syn_cfg s;
        struct syn_led l;
        render_clean(&s, &l, P23, 2, 4);
        s.origin = origins[k];   /* labels only: still synthetic data */
        size_t n = syn_render(&s, &l, CYC(4), buf, MAXS);
        for (size_t i = 0; i < n; i++) {
            keys[i] = KEY;
            keys[i].origin = origins[k];
        }
        struct oc_flash_cfg c = test_cfg();
        struct oc_flash_result r = run_cfg(&c, n, keys);
        CHECK(r.verdict == OC_FLASH_CANDIDATE);
        CHECK(r.key.origin == origins[k] && r.quality.origin == origins[k]);
    }
}

static void test_quality_low_contrast(void)
{
    struct syn_cfg s;
    struct syn_led l;
    render_clean(&s, &l, P23, 2, 4);
    s.amp = 150;   /* below min_contrast */
    size_t n = syn_render(&s, &l, CYC(4), buf, MAXS);
    struct oc_flash_cfg c = test_cfg();
    c.capture_max_ns = 20000 * MS;
    static struct oc_flash f;
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    CHECK(feed(&f, NULL, 0, n) == 0);
    const struct oc_flash_result *r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_REJECTED && r->reason == OC_FR_TIMEOUT_NO_SIGNAL);
    CHECK(r->quality.flags & OC_PQ_CONTRAST_LOW);
    struct oc_pulse_quality q;
    CHECK(oc_flash_quality(&f, &q) == 0);
    CHECK(q.flags & OC_PQ_CONTRAST_LOW);
    CHECK(oc_flash_quality(NULL, &q) == -EINVAL);
    CHECK(oc_flash_quality(&f, NULL) == -EINVAL);
}

static void test_precedence(void)
{
    /* Median off: a timestamp jump of 2 s inside cycle index 2's trailing
     * gap (the cycle that would give agreement) is a
     * BREAK whose own sample is a LOW output that would push the observed
     * dark past cycle_gap_min. The break must win: no cycle completes. */
    struct syn_cfg s;
    struct syn_led l;
    size_t n = render_clean(&s, &l, P23, 2, 4);
    size_t i = idx_at(&s, n, CYC(2) + 3100 * MS + 1000 * MS);
    for (size_t k = i; k < n; k++)
        buf[k].t_mono_ns += 2000 * MS;
    struct oc_flash_cfg c = test_cfg();
    c.pulse.median3 = false;
    struct oc_flash_result r = run_cfg(&c, n, NULL);
    CHECK(r.reason == OC_FR_DISCONTINUITY && r.brk == OC_PULSE_BRK_TS_GAP);
    CHECK(r.cycles_complete == 1);   /* cycle 1 only; cycle 2 never completes */

    /* identity change on the sample that would complete cycle 2 */
    n = render_clean(&s, &l, P23, 2, 4);
    struct oc_flash_cfg c2 = test_cfg();
    static struct oc_flash f;
    CHECK(oc_flash_init(&f, &c2, s.t0_ns) == 0);
    size_t k;
    for (k = 0; k < n; k++) {
        CHECK(oc_flash_push(&f, &KEY, &buf[k]) == 0);
        if (oc_flash_result(&f)->cycles_complete == 1)
            break;
    }
    /* cycle 1 just completed on sample k; rebuild: change identity there */
    for (size_t j = 0; j < n; j++) {
        keys[j] = KEY;
        if (j >= k)
            keys[j].instance = 5;
    }
    r = run_cfg(&c2, n, keys);
    CHECK(r.reason == OC_FR_IDENTITY_CHANGED);
    CHECK(r.cycles_complete == 0);
}

static void test_determinism(void)
{
    struct syn_cfg s;
    struct syn_led l;
    render_clean(&s, &l, P23, 2, 4);
    s.noise = 120;
    s.jitter_ns = 4 * MS;
    size_t n = syn_render(&s, &l, CYC(4), buf, MAXS);
    struct oc_flash_result a = run(n), b = run(n);
    CHECK(a.verdict == OC_FLASH_CANDIDATE);
    CHECK(same_flash_result(&a, &b));   /* two runs: value equality, not padding bytes */
}

static void test_memory_bounded(void)
{
    /* All state is in the fixed-size struct; this documents its size. */
    CHECK(sizeof(struct oc_flash) < 4096);
    fprintf(stderr, "  sizeof(struct oc_flash) = %zu\n", sizeof(struct oc_flash));
}

static void test_begin_excludes_pre_attempt_measurements(void)
{
    struct syn_cfg s;
    struct syn_led l;
    struct oc_flash_cfg c = test_cfg();
    static struct oc_flash f;
    const struct oc_flash_result *r;

    /* (a) begin 2 s into cycle 1's trailing gap. Counting the 2 s of dark
     * before begin would give a boundary 0.5 s later and make cycle 2 the
     * reference. It must not: cycle 2 is unverified, cycle 3 is the first
     * counted cycle. Detector continuity (no warmup, no break) is kept. */
    size_t n = render_clean(&s, &l, P23, 2, 6);
    size_t b = idx_at(&s, n, CYC(1) + 3100 * MS + 2000 * MS);
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    CHECK(feed(&f, NULL, 0, b) == 0);
    CHECK(oc_flash_begin(&f, buf[b].t_mono_ns) == 0);
    CHECK(feed(&f, NULL, b, idx_at(&s, n, CYC(2) + 100 * MS)) == 0);
    CHECK(oc_flash_phase(&f) == OC_FP_SEEK);
    CHECK(feed(&f, NULL, idx_at(&s, n, CYC(2) + 100 * MS), n) == 0);
    r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_CANDIDATE && pat_is(&r->pattern, P23, 2));
    CHECK(r->t_first_cycle_ns == s.t0_ns + CYC(3));
    CHECK(r->pulses_seen == 3 * 5);   /* cycles 2, 3, 4 only */

    /* (b) late delivery: begin at cycle 2's first flash, then samples
     * timestamped BEFORE t_start arrive (cycle 1's last flash and its whole
     * 3 s gap). They feed the detector but must not establish the boundary
     * before cycle 2, bind the stream or count as pulses. */
    n = render_clean(&s, &l, P23, 2, 6);
    size_t late = idx_at(&s, n, CYC(1) + 2800 * MS);
    size_t start = idx_at(&s, n, CYC(2));
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    CHECK(feed(&f, NULL, 0, late) == 0);
    CHECK(oc_flash_begin(&f, buf[start].t_mono_ns) == 0);
    CHECK(feed(&f, NULL, late, start) == 0);   /* all before t_start */
    r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_PENDING);
    CHECK(!r->key_bound && r->pulses_seen == 0);
    CHECK(oc_flash_phase(&f) == OC_FP_SEEK);
    CHECK(feed(&f, NULL, start, n) == 0);
    r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_CANDIDATE);
    CHECK(r->t_first_cycle_ns == s.t0_ns + CYC(3));
}

static void test_quality_snapshot_age(void)
{
    /* The snapshot is the detector state at the verdict, not proof of a
     * fresh sensor: quality_age_ns makes its age explicit. */
    struct syn_cfg s;
    struct syn_led l;
    size_t n = render_clean(&s, &l, P23, 2, 1);
    struct oc_flash_cfg c = test_cfg();
    static struct oc_flash f;
    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);
    CHECK(feed(&f, NULL, 0, 50) == 0);           /* 1 s of samples, then silence */
    CHECK(oc_flash_tick(&f, s.t0_ns + c.capture_max_ns) == 0);
    const struct oc_flash_result *r = oc_flash_result(&f);
    CHECK(r->verdict == OC_FLASH_REJECTED);
    CHECK(r->quality.last_t_ns == buf[49].t_mono_ns);
    CHECK(r->quality_age_ns == s.t0_ns + c.capture_max_ns - buf[49].t_mono_ns);
    CHECK(r->quality_age_ns > 58000 * MS);

    CHECK(oc_flash_init(&f, &c, s.t0_ns) == 0);  /* never a sample */
    CHECK(oc_flash_tick(&f, s.t0_ns + c.capture_max_ns) == 0);
    CHECK(oc_flash_result(&f)->quality_age_ns == UINT64_MAX);

    n = render_clean(&s, &l, P23, 2, 4);         /* sample-driven verdict: age 0 */
    struct oc_flash_result rr = run(n);
    CHECK(rr.verdict == OC_FLASH_CANDIDATE && rr.quality_age_ns == 0);
}

int main(void)
{
    RUN(test_config);
    RUN(test_invalid_push);
    RUN(test_clean_candidate_and_frozen);
    RUN(test_pattern_shapes);
    RUN(test_limits_exceeded);
    RUN(test_phase_offsets);
    RUN(test_partial_first_cycle_never_counts);
    RUN(test_noise_jitter_ambient);
    RUN(test_uncertainty_boundaries);
    RUN(test_conflict);
    RUN(test_missing_samples);
    RUN(test_invalid_statuses);
    RUN(test_identity);
    RUN(test_initial_binding_is_not_a_change);
    RUN(test_undersampling_runtime);
    RUN(test_aliasing_limitation_pinned);
    RUN(test_timeouts);
    RUN(test_tick_never_establishes_darkness);
    RUN(test_new_attempt_after_verdict);
    RUN(test_provenance);
    RUN(test_quality_low_contrast);
    RUN(test_precedence);
    RUN(test_determinism);
    RUN(test_memory_bounded);
    RUN(test_begin_excludes_pre_attempt_measurements);
    RUN(test_quality_snapshot_age);
    if (failures != 0) {
        fprintf(stderr, "test_flash: %d FAILED\n", failures);
        return 1;
    }
    fprintf(stderr, "test_flash: all passed\n");
    return 0;
}
