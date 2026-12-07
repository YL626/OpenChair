/* Tests for oc_fusion (S6.1, include/oc_fusion.h).
 *
 * Every input is SYNTHETIC: optical samples come from tests/optic_synth.h, the
 * distance stream is a constant placement with a small deterministic wobble.
 * The flash timing profile is the arbitrary S5 TEST profile, not
 * documentation of any wheelchair controller; the patterns have no diagnostic
 * meaning, and the distance thresholds are placeholders. Nothing here is
 * hardware evidence.
 *
 * The harness plays the hub: it delivers each sample with an explicit
 * processing time `now` = timestamp + per-source latency, merged in arrival
 * order, and fills `gap`/`ts_backwards` the way oc_hub does. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_fusion.h"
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

#define MS SYN_MS
#define MAXL 2048u
#define MAXD 512u

/* Synthetic TEST flash profile (from test_flash.c; not a controller). */
#define ON (200 * MS)
#define GAP (300 * MS)
#define GGAP (1200 * MS)
#define CGAP (3000 * MS)
static const uint8_t P23[] = {2, 3};

/* Distance stream: 100 ms period starting at 0.505 s (offset from the 20 ms
 * light grid so arrival times never tie), 40 mm with a -1/0/+1 wobble. */
#define D_T0 (505 * MS)
#define D_PERIOD (100 * MS)
#define D_N 265u
#define T_REQ (1000 * MS)
#define SESSION 0x77u

static struct oc_sample L[MAXL], D[MAXD];

struct stream {
    struct oc_sample *s;
    size_t n, i;
    uint64_t lat;                  /* arrival latency */
    uint64_t session;
    uint32_t instance, generation;
    bool paused;
    /* hub-side tracking (gap / ts_backwards) */
    bool have;
    uint32_t last_seq;
    uint64_t last_t;
};

struct scen {
    struct oc_fusion f;
    struct stream sl, sd;
    uint64_t now;                  /* last now passed to fusion */
};

static struct scen X;

static void enter_closing(uint64_t lat_d);
static void check_no_rejected_push(void);

static struct oc_fusion_cfg fcfg(void)
{
    struct oc_fusion_cfg c;
    oc_fusion_cfg_default(&c);
    c.flash.prof = (struct oc_flash_profile){
        .on_min_ns = 100 * MS, .on_max_ns = 400 * MS,
        .gap_min_ns = 150 * MS, .gap_max_ns = 500 * MS,
        .group_gap_min_ns = 900 * MS, .group_gap_max_ns = 1600 * MS,
        .cycle_gap_min_ns = 2500 * MS, .cycle_gap_max_ns = 6000 * MS,
        .max_groups = OC_FLASH_MAX_GROUPS, .max_flashes = OC_FLASH_MAX_FLASHES,
    };
    c.required_origin = OC_ORIGIN_SIMULATED;
    return c;
}

static int32_t wob(size_t k)
{
    return (int32_t)(k % 3u) - 1;
}

static size_t render_light(void)
{
    struct syn_cfg c = syn_cfg_clean();      /* t0 1 s, 20 ms, SIMULATED */
    static struct syn_led led;
    syn_led_clear(&led);
    int64_t end = syn_led_pattern(&led, 1000 * (int64_t)MS, P23, 2, ON, GAP, GGAP, CGAP, 4);
    return syn_render(&c, &led, (uint64_t)end, L, MAXL);
}

static size_t render_dist(int32_t mm)
{
    for (size_t k = 0; k < D_N; k++)
        D[k] = (struct oc_sample){.t_mono_ns = D_T0 + k * D_PERIOD, .seq = (uint32_t)k,
                                  .source = OC_SOURCE_DISTANCE,
                                  .origin = OC_ORIGIN_SIMULATED, .status = OC_ST_OK,
                                  .value = mm + wob(k)};
    return D_N;
}

static size_t d_idx(uint64_t t)
{
    return (size_t)((t - D_T0) / D_PERIOD);
}

static size_t l_idx(uint64_t t)
{
    return (size_t)((t - 1000 * MS) / (20 * MS));
}

static void ev(uint8_t kind, uint8_t source, uint64_t now)
{
    struct oc_hub_event e = {.kind = (enum oc_hub_event_kind)kind, .source = source};
    CHECK(oc_fusion_on_event(&X.f, &e, now) == 0);
    X.now = now;
}

/* Like oc_hub: delivered samples get gap and ts_backwards; nothing is
 * filtered here (the tests create duplicates only on purpose). */
static int deliver_at(struct stream *st, uint64_t now)
{
    const struct oc_sample *s = &st->s[st->i++];
    struct oc_hub_sample_info in = {
        .sample = s, .session_id = st->session, .instance = st->instance,
        .generation = st->generation, .source = s->source, .origin = s->origin,
    };
    if (!st->have) {
        in.first_of_instance = true;
        in.gap = s->seq;
    } else {
        in.gap = s->seq - (st->last_seq + 1u);
        in.ts_backwards = s->t_mono_ns < st->last_t;
    }
    st->have = true;
    st->last_seq = s->seq;
    if (!in.ts_backwards)
        st->last_t = s->t_mono_ns;
    in.hub_rx_ns = now;
    X.now = now;
    return oc_fusion_on_sample(&X.f, &in, now);
}

static uint64_t arrival(const struct stream *st)
{
    if (st->paused || st->i >= st->n)
        return UINT64_MAX;
    return st->s[st->i].t_mono_ns + st->lat;
}

/* Delivers the next sample in arrival order. Returns its arrival time, or 0
 * when both streams are exhausted or paused. */
static uint64_t step(void)
{
    uint64_t a = arrival(&X.sl), b = arrival(&X.sd);
    if (a == UINT64_MAX && b == UINT64_MAX)
        return 0;
    struct stream *st = a <= b ? &X.sl : &X.sd;
    uint64_t t = a <= b ? a : b;
    if (t < X.now)
        t = X.now;          /* processing time never goes backwards */
    CHECK(deliver_at(st, t) == 0);
    return t;
}

/* Delivers everything arriving at or before `until`. */
static void run_until(uint64_t until)
{
    for (;;) {
        uint64_t a = arrival(&X.sl), b = arrival(&X.sd);
        uint64_t m = a < b ? a : b;
        if (m == UINT64_MAX || m > until)
            return;
        (void)step();
    }
}

static void run_all(void)
{
    while (step() != 0) {
    }
}

/* Null-safe accessors (so a stubbed module fails cleanly instead of crashing). */
static const struct oc_fusion_result *R(void)
{
    static const struct oc_fusion_result zero;
    const struct oc_fusion_result *r = oc_fusion_result(&X.f);
    return r != nullptr ? r : &zero;
}

static const struct oc_fusion_stats *S(void)
{
    static const struct oc_fusion_stats zero;
    const struct oc_fusion_stats *r = oc_fusion_stats(&X.f);
    return r != nullptr ? r : &zero;
}

static uint8_t st(void)
{
    return R()->state;
}

/* Runs until the state differs from `s` or the streams end. */
static void run_while(uint8_t s)
{
    while (st() == s && step() != 0) {
    }
}

/* Tick that also advances the harness clock. */
static int tick(uint64_t now)
{
    if (now > X.now)
        X.now = now;
    return oc_fusion_tick(&X.f, now);
}

static void scen_init_cfg(uint64_t lat_l, uint64_t lat_d, const struct oc_fusion_cfg *c)
{
    memset(&X, 0, sizeof X);
    X.sl = (struct stream){.s = L, .n = render_light(), .lat = lat_l, .session = SESSION,
                           .instance = 1, .generation = 1};
    X.sd = (struct stream){.s = D, .n = render_dist(40), .lat = lat_d, .session = SESSION,
                           .instance = 1, .generation = 1};
    CHECK(oc_fusion_init(&X.f, c) == 0);
    ev(OC_HUB_EV_SOURCE_UP, OC_SOURCE_LIGHT, 1);
    ev(OC_HUB_EV_SOURCE_UP, OC_SOURCE_DISTANCE, 1);
}

static void scen_init(uint64_t lat_l, uint64_t lat_d)
{
    struct oc_fusion_cfg c = fcfg();
    scen_init_cfg(lat_l, lat_d, &c);
}

/* Delivers what arrives up to T_REQ, then begins. */
static void begin_at_req(void)
{
    run_until(T_REQ);
    CHECK(oc_fusion_begin(&X.f, T_REQ) == 0);
    X.now = T_REQ;
}

static void run_to_capturing(void)
{
    begin_at_req();
    run_while(OC_FUS_ARMING);
    CHECK(st() == OC_FUS_CAPTURING);
}

static void expect_reject(uint8_t reason, uint8_t detail)
{
    CHECK(R()->state == OC_FUS_REJECTED);
    CHECK(R()->reason == reason);
    if (R()->reason != reason)
        fprintf(stderr, "  got reason %s detail %u\n", oc_fusion_reason_name(R()->reason),
                R()->detail);
    CHECK(R()->detail == detail);
}

/* ---------------------------------------------------------------- tests */

static void test_cfg(void)
{
    struct oc_fusion_cfg d;
    oc_fusion_cfg_default(&d);
    CHECK(oc_fusion_cfg_check(&d) == -EINVAL);          /* no default profile */
    CHECK(d.required_origin == OC_ORIGIN_LIVE);
    struct oc_fusion_cfg c = fcfg();
    CHECK(oc_fusion_cfg_check(&c) == 0);
    CHECK(oc_fusion_cfg_check(nullptr) == -EINVAL);

#define BAD(stmt)                                       \
    do {                                                \
        struct oc_fusion_cfg b = fcfg();                \
        stmt;                                           \
        CHECK(oc_fusion_cfg_check(&b) == -EINVAL);      \
    } while (0)
    BAD(b.arm_timeout_ns = 0);
    BAD(b.arm_timeout_ns = OC_FUSION_MAX_DURATION_NS + 1);
    BAD(b.max_arrival_age_ns = 0);
    BAD(b.max_arrival_age_ns = UINT64_MAX);
    BAD(b.dist_max_gap_ns = 0);
    BAD(b.optic_max_silence_ns = 0);
    BAD(b.capture_max_drift_mm = -1);
    BAD(b.required_origin = 0);
    BAD(b.required_origin = OC_ORIGIN_MIXED);
    BAD(b.required_origin = OC_ORIGIN_NONE);
    BAD(b.pos.min_mm = 130);                            /* > max_mm */
    BAD(b.pos.min_mm = -1);
    BAD(b.pos.max_mm = OC_FUSION_DIST_MM_MAX + 1);
    BAD(b.pos.window_n = 0);
    BAD(b.pos.max_age_ns = 0);
    BAD(b.flash.agree_cycles = 1);
#undef BAD
    struct oc_fusion_cfg ok = fcfg();
    ok.arm_timeout_ns = OC_FUSION_MAX_DURATION_NS;
    CHECK(oc_fusion_cfg_check(&ok) == 0);

    /* init with a bad cfg leaves f untouched */
    static struct oc_fusion f, copy;
    memset(&f, 0xA5, sizeof f);
    memcpy(&copy, &f, sizeof f);
    CHECK(oc_fusion_init(&f, &d) == -EINVAL);
    CHECK(oc_fusion_init(nullptr, &c) == -EINVAL);
    CHECK(oc_fusion_init(&f, nullptr) == -EINVAL);
    CHECK(memcmp(&f, &copy, sizeof f) == 0);
}

static void test_input_validation(void)
{
    scen_init(MS, MS);
    struct oc_sample s = D[0];
    struct oc_hub_sample_info in = {.sample = &s, .session_id = SESSION, .instance = 1,
                                    .generation = 1, .source = OC_SOURCE_DISTANCE,
                                    .origin = OC_ORIGIN_SIMULATED};
    const uint64_t now = s.t_mono_ns + MS;
    struct oc_fusion_stats before;
    memcpy(&before, S(), sizeof before);   /* byte snapshot: untouched on error */

    CHECK(oc_fusion_on_sample(nullptr, &in, now) == -EINVAL);
    CHECK(oc_fusion_on_sample(&X.f, nullptr, now) == -EINVAL);
    struct oc_hub_sample_info b = in;
    b.sample = nullptr;
    CHECK(oc_fusion_on_sample(&X.f, &b, now) == -EINVAL);
    b = in;
    b.source = OC_SOURCE_LIGHT;                          /* disagrees with sample */
    CHECK(oc_fusion_on_sample(&X.f, &b, now) == -EINVAL);
    b = in;
    b.origin = OC_ORIGIN_LIVE;
    CHECK(oc_fusion_on_sample(&X.f, &b, now) == -EINVAL);
    struct oc_sample bad = s;
    bad.status = OC_ST_NACK;                             /* non-OK with value != 0 */
    b = in;
    b.sample = &bad;
    CHECK(oc_fusion_on_sample(&X.f, &b, now) == -EINVAL);
    bad = s;
    bad.source = 3;
    b.source = 3;
    CHECK(oc_fusion_on_sample(&X.f, &b, now) == -EINVAL);
    CHECK(memcmp(&before, S(), sizeof before) == 0);

    /* now must not go backwards across calls */
    CHECK(oc_fusion_tick(&X.f, 500 * MS) == 0);
    CHECK(oc_fusion_on_sample(&X.f, &in, 499 * MS) == -EINVAL);
    CHECK(oc_fusion_begin(&X.f, 499 * MS) == -EINVAL);
    CHECK(oc_fusion_tick(&X.f, 499 * MS) == -EINVAL);
    CHECK(R()->state == OC_FUS_IDLE);
    CHECK(oc_fusion_on_sample(&X.f, &in, 506 * MS) == 0);
    CHECK(S()->distance_samples == 1);

    struct oc_fusion_status stt;
    CHECK(oc_fusion_status(nullptr, now, &stt) == -EINVAL);
    CHECK(oc_fusion_status(&X.f, now, nullptr) == -EINVAL);
    CHECK(oc_fusion_on_event(&X.f, nullptr, now) == -EINVAL);
    CHECK(oc_fusion_result(nullptr) == nullptr);
    CHECK(strcmp(oc_fusion_state_name(OC_FUS_CLOSING), "CLOSING") == 0);
    CHECK(strcmp(oc_fusion_reason_name(OC_FUR_POSITION_DRIFT), "POSITION_DRIFT") == 0);
    CHECK(strcmp(oc_fusion_reason_name(200), "?") == 0);
}

/* Distance arrives ahead of light: coverage already reaches t_v when the
 * candidate appears, so acceptance is immediate (no CLOSING). */
static void test_accept_distance_ahead(void)
{
    scen_init(150 * MS, MS);
    run_to_capturing();
    bool saw_closing = false;
    while (st() == OC_FUS_CAPTURING || st() == OC_FUS_CLOSING) {
        if (st() == OC_FUS_CLOSING)
            saw_closing = true;
        if (step() == 0)
            break;
    }
    const struct oc_fusion_result *r = R();
    CHECK(r->state == OC_FUS_ACCEPTED);
    CHECK(r->reason == OC_FUR_NONE);
    CHECK(!saw_closing);
    CHECK(r->origin == OC_ORIGIN_SIMULATED);
    CHECK(r->attempt == 1);
    CHECK(r->flash.verdict == OC_FLASH_CANDIDATE);
    CHECK(r->flash.pattern.n_groups == 2 && r->flash.pattern.groups[0] == 2 &&
          r->flash.pattern.groups[1] == 3);
    CHECK(r->t_request_ns == T_REQ);
    CHECK(r->t_anchor_ns >= T_REQ);
    CHECK(r->t_anchor_ns <= r->t_capture_ns);
    CHECK(r->flash.t_start_ns == r->t_capture_ns);
    CHECK(r->t_candidate_ns == r->flash.t_verdict_ns && r->t_candidate_ns > r->t_capture_ns);
    CHECK(r->t_close_ns >= r->t_candidate_ns);
    CHECK(r->dist_max_spacing_ns == D_PERIOD);
    CHECK(r->dist_covering > 150);
    CHECK(r->dist_min_mm == 39 && r->dist_max_mm == 41);
    CHECK(r->light.instance == 1 && r->distance.instance == 1 &&
          r->light.session_id == SESSION && r->distance.origin == OC_ORIGIN_SIMULATED);
    CHECK(r->position.state == OC_POS_STABLE);
    CHECK(S()->accepted == 1);

    /* Frozen: later samples, a source loss and ticks change nothing. */
    struct oc_fusion_result copy;
    memcpy(&copy, r, sizeof copy);   /* byte snapshot: the frozen result must not change */
    run_all();
    ev(OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_DISTANCE, X.now + MS);
    CHECK(tick(X.now + 60000 * MS) == 0);
    CHECK(memcmp(&copy, R(), sizeof copy) == 0);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK(s.state == OC_FUS_ACCEPTED);
    CHECK((s.not_ready & OC_FNR_DISTANCE_DOWN) != 0);
}

/* Light arrives ahead of distance: the candidate waits in CLOSING until a
 * distance sample with t >= t_v arrives. */
static void test_accept_distance_after(void)
{
    scen_init(MS, 250 * MS);
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    CHECK(st() == OC_FUS_CLOSING);
    CHECK(R()->t_candidate_ns != 0);
    const uint64_t tv = R()->t_candidate_ns;
    /* every covering sample so far predates the candidate */
    CHECK(X.sd.last_t < tv);
    run_while(OC_FUS_CLOSING);
    CHECK(st() == OC_FUS_ACCEPTED);
    CHECK(R()->t_close_ns >= tv);
    CHECK(R()->t_close_ns < tv + D_PERIOD + 1);   /* the first sample at/after t_v */
    CHECK(R()->flash.pattern.n_groups == 2);
}

/* The anchor and the whole validating window come after the request; late
 * pre-request samples are discarded. */
static void test_anchor_after_request(void)
{
    scen_init(MS, 150 * MS);    /* D at 0.905 s arrives at 1.055 s, after begin */
    begin_at_req();
    CHECK(st() == OC_FUS_ARMING);
    run_while(OC_FUS_ARMING);
    CHECK(st() == OC_FUS_CAPTURING);
    CHECK(S()->pre_request_discarded >= 1);
    /* the 5th distance sample at or after T_REQ: 1.005 .. 1.405 s */
    CHECK(R()->t_anchor_ns == D_T0 + 9 * D_PERIOD);
    CHECK(R()->t_anchor_ns >= T_REQ);
    CHECK(R()->position.n == 5);
}

/* Light already processed before the transition never counts. */
static void test_no_retroactive_optical(void)
{
    scen_init(150 * MS, MS);
    begin_at_req();
    uint64_t max_light_t = 0, now_at = 0;
    while (st() == OC_FUS_ARMING) {
        size_t li = X.sl.i;
        uint64_t t = step();
        if (t == 0)
            break;
        if (st() == OC_FUS_ARMING && X.sl.i != li)
            max_light_t = L[li].t_mono_ns;
        now_at = t;
    }
    CHECK(st() == OC_FUS_CAPTURING);
    CHECK(R()->t_capture_ns > max_light_t);
    CHECK(R()->t_capture_ns >= now_at);
    CHECK(R()->flash.t_start_ns == R()->t_capture_ns || R()->flash.t_start_ns == 0);
    /* light generated between anchor and transition is still in flight (150 ms) and
     * will be delivered with t < t_capture: excluded by oc_flash */
    CHECK(R()->t_anchor_ns < R()->t_capture_ns);
    run_all();
    CHECK(st() == OC_FUS_ACCEPTED);
    CHECK(R()->flash.t_start_ns == R()->t_capture_ns);
}

static void test_arming_requires_optical(void)
{
    /* (a) no light at all: never starts, then ARM_TIMEOUT */
    scen_init(MS, MS);
    X.sl.paused = true;
    begin_at_req();
    run_until(5000 * MS);
    CHECK(st() == OC_FUS_ARMING);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK((s.not_ready & OC_FNR_LIGHT_STALE) != 0);
    CHECK(s.optic_age_ns == UINT64_MAX);
    CHECK(s.position.state == OC_POS_STABLE);
    CHECK(tick(T_REQ + 10000 * MS) == 0);
    CHECK(st() == OC_FUS_ARMING);                       /* exactly at the limit */
    CHECK(tick(T_REQ + 10000 * MS + 1) == 0);
    expect_reject(OC_FUR_ARM_TIMEOUT, 0);

    /* (b) saturated light: not ready (invalid optical sample) */
    scen_init(MS, MS);
    for (size_t k = 0; k < X.sl.n; k++)
        L[k].value = 30000;
    begin_at_req();
    run_until(3000 * MS);
    CHECK(st() == OC_FUS_ARMING);
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK((s.not_ready & OC_FNR_LIGHT_INVALID) != 0);

    /* (c) non-OK light status: not ready */
    scen_init(MS, MS);
    for (size_t k = 0; k < X.sl.n; k++) {
        L[k].status = OC_ST_TIMEOUT;
        L[k].value = 0;
    }
    begin_at_req();
    run_until(3000 * MS);
    CHECK(st() == OC_FUS_ARMING);

    /* (d) a valid but contrast-less optical stream may start the capture */
    scen_init(MS, MS);
    for (size_t k = 0; k < X.sl.n; k++)
        L[k].value = 2000;
    run_to_capturing();
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK(s.not_ready == 0);
}

static void reject_from_d(size_t at, int32_t value, uint8_t status, uint32_t aux,
                          uint8_t reason, uint8_t detail)
{
    scen_init(MS, MS);
    for (size_t k = at; k < D_N; k++) {
        D[k].status = status;
        D[k].value = status == OC_ST_OK ? value + wob(k) * (value > 50 ? 10 : 0) : 0;
        D[k].aux = aux;
    }
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    expect_reject(reason, detail);
    CHECK(R()->t_decided_ns == D[at].t_mono_ns + MS);
}

static void test_position_rejections(void)
{
    const size_t at = d_idx(10000 * MS);
    reject_from_d(at, 60, OC_ST_OK, 0, OC_FUR_POSITION, OC_POS_MOVING);
    reject_from_d(at, 0, OC_ST_RANGE_ERR, 0xB0u, OC_FUR_POSITION, OC_POS_NO_TARGET);
    reject_from_d(at, 0, OC_ST_RANGE_ERR, 0x10u, OC_FUR_POSITION, OC_POS_FAULT);
    reject_from_d(at, 0, OC_ST_NACK, 0, OC_FUR_POSITION, OC_POS_UNAVAILABLE);

    /* out of range is visible as not-ready and blocks the start */
    scen_init(MS, MS);
    for (size_t k = 0; k < D_N; k++)
        D[k].value = 130 + wob(k);
    begin_at_req();
    run_until(4000 * MS);
    CHECK(st() == OC_FUS_ARMING);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK(s.position.state == OC_POS_OUT_OF_RANGE);
    CHECK((s.not_ready & OC_FNR_POSITION) != 0);
}

/* A slow drift passes every sliding window but not the capture-wide bound. */
static void test_slow_drift(void)
{
    scen_init(MS, MS);
    const size_t at = d_idx(5000 * MS);
    for (size_t k = at; k < D_N; k++)
        D[k].value = 40 + wob(k) + (int32_t)((k - at) / 5u);
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_POSITION_DRIFT, 0);
    CHECK(R()->position.state == OC_POS_STABLE);       /* the window alone says stable */
    CHECK(R()->dist_max_mm - R()->dist_min_mm == 9);
}

static void test_distance_discontinuity(void)
{
    const size_t at = d_idx(10000 * MS);
    /* lost sample: the hub reports a gap */
    scen_init(MS, MS);
    memmove(&D[at], &D[at + 1], (D_N - at - 1) * sizeof D[0]);
    X.sd.n--;
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_DISTANCE_DISCONTINUITY, 0);
    CHECK(R()->t_decided_ns == D[at].t_mono_ns + MS);

    /* timestamp going backwards */
    scen_init(MS, MS);
    D[at].t_mono_ns = D[at - 1].t_mono_ns - 1;
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_DISTANCE_DISCONTINUITY, 0);
}

static void test_coverage_spacing_boundary(void)
{
    struct oc_fusion_cfg c = fcfg();
    c.dist_max_gap_ns = D_PERIOD;                    /* spacing == limit passes */
    scen_init_cfg(MS, MS, &c);
    begin_at_req();
    run_all();
    CHECK(st() == OC_FUS_ACCEPTED);
    CHECK(R()->dist_max_spacing_ns == D_PERIOD);

    scen_init_cfg(MS, MS, &c);
    D[d_idx(10000 * MS)].t_mono_ns += 1;              /* one spacing of limit + 1 ns */
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_DISTANCE_COVERAGE_GAP, 0);
}

static void test_out_of_domain(void)
{
    const size_t at = d_idx(10000 * MS);
    const int32_t vals[] = {OC_FUSION_DIST_MM_MAX + 1, -1, INT32_MAX, INT32_MIN};
    for (size_t v = 0; v < 4; v++) {
        scen_init(MS, MS);
        D[at].value = vals[v];
        run_to_capturing();
        run_while(OC_FUS_CAPTURING);
        expect_reject(OC_FUR_DISTANCE_OUT_OF_DOMAIN, 0);
        CHECK(S()->out_of_domain == 1);
        check_no_rejected_push();
    }
    /* 255 is in domain (but out of the placement range: MOVING, not domain) */
    scen_init(MS, MS);
    D[at].value = OC_FUSION_DIST_MM_MAX;
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_POSITION, OC_POS_MOVING);

    /* IDLE: extremes are never pushed; the window restarts (no overflow) */
    scen_init(MS, MS);
    D[3].value = INT32_MAX;
    D[4].value = INT32_MIN;
    D[5].value = INT32_MAX;
    run_until(D[5].t_mono_ns + MS);
    CHECK(st() == OC_FUS_IDLE);
    CHECK(S()->out_of_domain == 3);
    check_no_rejected_push();
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK(s.position.n == 0);
    CHECK((s.not_ready & OC_FNR_POSITION) != 0);
    run_until(D[10].t_mono_ns + MS);
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK(s.position.state == OC_POS_STABLE && s.position.spread_mm <= 2);

    /* ARMING: an invalid value restarts stabilisation (anchor moves later) */
    scen_init(MS, MS);
    D[d_idx(1200 * MS)].value = 300;
    run_to_capturing();
    CHECK(R()->t_anchor_ns == D[d_idx(1200 * MS)].t_mono_ns + 5 * D_PERIOD);

    /* terminal: counted, result unchanged */
    scen_init(MS, MS);
    D[D_N - 1].value = INT32_MIN;
    begin_at_req();
    run_all();
    CHECK(st() == OC_FUS_ACCEPTED);
    CHECK(S()->out_of_domain == 1);
    check_no_rejected_push();
}

/* Pauses distance and delivers light up to `until` only. */
/* Stage 2A A1 helpers. The next distance sample starts a new reader instance
 * (seq restarts at 0) and carries `value`. Returns its index. */
static size_t dist_new_instance(int32_t value)
{
    X.sd.instance++;
    X.sd.generation++;
    X.sd.have = false;
    const size_t first = X.sd.i;
    for (size_t k = first; k < X.sd.n; k++)
        D[k].seq = (uint32_t)(k - first);
    D[first].value = value;
    return first;
}

/* The next distance sample is lost (the hub reports a gap); the sample after
 * the gap carries `value`. Returns its index. */
static size_t dist_gap(int32_t value)
{
    const size_t at = X.sd.i;
    memmove(&D[at], &D[at + 1], (X.sd.n - at - 1) * sizeof D[0]);
    X.sd.n--;
    D[at].value = value;
    return at;
}

/* Every sample that reaches oc_position_push passed the domain check: the
 * position gate never had to reject one (its count survives window resets). */
static void check_no_rejected_push(void)
{
    CHECK(X.f.pos.rejected == 0);
    if (X.f.pos.rejected != 0)
        fprintf(stderr, "  oc_position rejected %u pushed sample(s)\n", X.f.pos.rejected);
}

/* Stage 2A A1: the domain check also guards the restart paths (a new reader
 * instance, a discontinuity), in every state. Simultaneous violations keep the
 * existing precedence (identity, then discontinuity, then domain) for the
 * terminal reason, are counted once in out_of_domain, and the sample is never
 * pushed, so the window restarts at the next in-domain sample. */
static void test_out_of_domain_restart_paths(void)
{
    struct oc_fusion_status s;

    /* IDLE, new instance whose first sample is out of domain */
    scen_init(MS, MS);
    run_until(3000 * MS);
    size_t at = dist_new_instance(300);
    run_until(D[at].t_mono_ns + MS);
    CHECK(st() == OC_FUS_IDLE);
    CHECK(S()->identity_changes == 1 && S()->out_of_domain == 1);
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0 && s.position.n == 0);
    check_no_rejected_push();
    run_until(D[at + 6].t_mono_ns + MS);              /* restarts on the new instance */
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0 && s.position.state == OC_POS_STABLE);
    check_no_rejected_push();

    /* IDLE, discontinuity whose post-gap sample is out of domain */
    scen_init(MS, MS);
    run_until(3000 * MS);
    at = dist_gap(-1);
    run_until(D[at].t_mono_ns + MS);
    CHECK(S()->discontinuities == 1 && S()->out_of_domain == 1);
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0 && s.position.n == 0);
    check_no_rejected_push();

    /* ARMING: both restart paths delay the anchor and never push the value */
    scen_init(MS, MS);
    begin_at_req();
    run_until(1250 * MS);
    at = dist_new_instance(INT32_MAX);
    run_while(OC_FUS_ARMING);
    CHECK(st() == OC_FUS_CAPTURING);
    CHECK(R()->t_anchor_ns == D[at + 5].t_mono_ns);   /* window starts after the bad one */
    CHECK(S()->out_of_domain == 1);
    check_no_rejected_push();

    scen_init(MS, MS);
    begin_at_req();
    run_until(1250 * MS);
    at = dist_gap(INT32_MIN);
    run_while(OC_FUS_ARMING);
    CHECK(st() == OC_FUS_CAPTURING);
    CHECK(R()->t_anchor_ns == D[at + 5].t_mono_ns);
    CHECK(S()->discontinuities == 1 && S()->out_of_domain == 1);
    check_no_rejected_push();

    /* CAPTURING: identity keeps precedence over the domain violation */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(8000 * MS);
    at = dist_new_instance(OC_FUSION_DIST_MM_MAX + 1);
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_IDENTITY_CHANGED, OC_SOURCE_DISTANCE);
    CHECK(R()->t_decided_ns == D[at].t_mono_ns + MS);
    CHECK(S()->identity_changes == 1 && S()->out_of_domain == 1);
    CHECK(S()->rejected[OC_FUR_IDENTITY_CHANGED] == 1 &&
          S()->rejected[OC_FUR_DISTANCE_DISCONTINUITY] == 0);
    check_no_rejected_push();

    /* CAPTURING: discontinuity (gap) keeps precedence */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(8000 * MS);
    at = dist_gap(300);
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_DISTANCE_DISCONTINUITY, 0);
    CHECK(R()->t_decided_ns == D[at].t_mono_ns + MS);
    CHECK(S()->discontinuities == 1 && S()->out_of_domain == 1);
    check_no_rejected_push();

    /* CAPTURING: discontinuity (time going backwards) with an out-of-domain value */
    scen_init(MS, MS);
    at = d_idx(10000 * MS);
    D[at].t_mono_ns = D[at - 1].t_mono_ns - 1;
    D[at].value = 256;
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_DISTANCE_DISCONTINUITY, 0);
    CHECK(S()->discontinuities == 1 && S()->out_of_domain == 1);
    check_no_rejected_push();

    /* CLOSING: a new distance instance with an out-of-domain first sample */
    enter_closing(250 * MS);
    at = dist_new_instance(-5);
    run_while(OC_FUS_CLOSING);
    expect_reject(OC_FUR_IDENTITY_CHANGED, OC_SOURCE_DISTANCE);
    CHECK(S()->out_of_domain == 1);
    check_no_rejected_push();

    /* terminal: the frozen result is unchanged; monitoring counts once */
    scen_init(MS, MS);
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    run_while(OC_FUS_CLOSING);
    CHECK(st() == OC_FUS_ACCEPTED);
    const struct oc_fusion_result frozen = *R();
    (void)dist_new_instance(INT32_MIN);
    run_until(X.now + 10 * D_PERIOD);
    at = dist_gap(300);
    run_all();
    CHECK(st() == OC_FUS_ACCEPTED && R()->reason == OC_FUR_NONE);
    CHECK(R()->t_decided_ns == frozen.t_decided_ns && R()->attempt == frozen.attempt &&
          R()->dist_covering == frozen.dist_covering);
    CHECK(S()->identity_changes == 1 && S()->discontinuities == 1 && S()->out_of_domain == 2);
    check_no_rejected_push();
}

static void run_light_until(uint64_t until)
{
    X.sd.paused = true;
    run_until(until);
    X.sd.paused = false;
}

static void test_future_timestamps(void)
{
    /* distance in capture */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(10000 * MS);
    size_t i = X.sd.i;
    run_light_until(D[i].t_mono_ns - MS);
    CHECK(deliver_at(&X.sd, D[i].t_mono_ns - 1) == 0);
    expect_reject(OC_FUR_TIMESTAMP_INVALID, OC_SOURCE_DISTANCE);
    CHECK(S()->future_ts == 1);

    /* light in capture */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(10000 * MS);
    i = X.sl.i;
    CHECK(deliver_at(&X.sl, L[i].t_mono_ns - 1) == 0);
    expect_reject(OC_FUR_TIMESTAMP_INVALID, OC_SOURCE_LIGHT);

    /* IDLE: not pushed, window restarts */
    scen_init(MS, MS);
    run_until(D[6].t_mono_ns + MS);
    i = X.sd.i;
    CHECK(deliver_at(&X.sd, D[i].t_mono_ns - 1) == 0);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK(s.position.n == 0);
    CHECK(st() == OC_FUS_IDLE);
    CHECK(S()->future_ts == 1);
}

static void test_stale_backlog(void)
{
    /* exactly max_arrival_age (300 ms) is accepted */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(10000 * MS);
    size_t i = X.sd.i;
    run_light_until(D[i].t_mono_ns + 300 * MS);
    CHECK(deliver_at(&X.sd, D[i].t_mono_ns + 300 * MS) == 0);
    CHECK(st() == OC_FUS_CAPTURING);
    /* one ns more is a stale backlog */
    i = X.sd.i;
    run_light_until(D[i].t_mono_ns + 300 * MS + 1);
    CHECK(deliver_at(&X.sd, D[i].t_mono_ns + 300 * MS + 1) == 0);
    expect_reject(OC_FUR_STALE_BACKLOG, OC_SOURCE_DISTANCE);
    CHECK(S()->stale_backlog == 1);

    /* stale light in capture. With optic_max_silence <= max_arrival_age a
     * stale light sample is always preceded by OPTICAL_SILENT, so this case
     * needs a longer silence limit to reach the backlog check. */
    struct oc_fusion_cfg c = fcfg();
    c.optic_max_silence_ns = 500 * MS;
    scen_init_cfg(MS, MS, &c);
    run_to_capturing();
    run_until(10000 * MS);
    i = X.sl.i;
    CHECK(deliver_at(&X.sl, L[i].t_mono_ns + 300 * MS + 1) == 0);
    expect_reject(OC_FUR_STALE_BACKLOG, OC_SOURCE_LIGHT);

    /* ARMING: a stale backlog of distance samples never validates placement */
    scen_init(MS, 400 * MS);
    begin_at_req();
    run_until(6000 * MS);
    CHECK(st() == OC_FUS_ARMING);
    CHECK(S()->stale_backlog > 20);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK((s.not_ready & OC_FNR_POSITION) != 0);
}

static void test_distance_silence(void)
{
    /* CAPTURING: no more distance; light keeps arriving */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(10000 * MS);
    const uint64_t last = X.sd.last_t;
    const uint64_t lim = last + 400 * MS + 300 * MS;
    run_light_until(lim);
    CHECK(st() == OC_FUS_CAPTURING);
    CHECK(tick(lim) == 0);
    CHECK(st() == OC_FUS_CAPTURING);
    run_light_until(lim + 20 * MS);                   /* the next light sample triggers it */
    expect_reject(OC_FUR_DISTANCE_SILENT, 0);
    CHECK(R()->t_decided_ns > lim && R()->t_decided_ns <= lim + 20 * MS);

    /* CLOSING: tick alone rejects */
    scen_init(MS, 250 * MS);
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    CHECK(st() == OC_FUS_CLOSING);
    const uint64_t l2 = X.sd.last_t + 700 * MS;
    CHECK(tick(l2) == 0);
    CHECK(st() == OC_FUS_CLOSING);
    CHECK(tick(l2 + 1) == 0);
    expect_reject(OC_FUR_DISTANCE_SILENT, 0);
    CHECK(R()->t_candidate_ns != 0);
}

static void test_optical_silence(void)
{
    scen_init(MS, MS);
    run_to_capturing();
    run_until(10000 * MS);
    const uint64_t lim = X.sl.last_t + 200 * MS;
    X.sl.paused = true;
    CHECK(tick(lim) == 0);
    CHECK(st() == OC_FUS_CAPTURING);
    run_until(lim + 100 * MS);                        /* next distance sample triggers it */
    expect_reject(OC_FUR_OPTICAL_SILENT, 0);
}

/* A late distance sample with t < t_v can still reject a waiting candidate. */
static void test_late_bad_sample_in_closing(void)
{
    scen_init(MS, 250 * MS);
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    CHECK(st() == OC_FUS_CLOSING);
    CHECK(D[X.sd.i].t_mono_ns < R()->t_candidate_ns);
    D[X.sd.i].value = 80;
    run_while(OC_FUS_CLOSING);
    expect_reject(OC_FUR_POSITION, OC_POS_MOVING);
    CHECK(R()->t_candidate_ns != 0 && R()->flash.verdict == OC_FLASH_CANDIDATE);
}

static void test_source_events(void)
{
    /* light lost during CAPTURING */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(8000 * MS);
    ev(OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_LIGHT, X.now);
    expect_reject(OC_FUR_LIGHT_LOST, 0);

    /* distance lost during CLOSING */
    scen_init(MS, 250 * MS);
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    CHECK(st() == OC_FUS_CLOSING);
    ev(OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_DISTANCE, X.now);
    expect_reject(OC_FUR_DISTANCE_LOST, 0);

    /* SOURCE_UP during CAPTURING also ends the attempt */
    scen_init(MS, MS);
    run_to_capturing();
    ev(OC_HUB_EV_SOURCE_UP, OC_SOURCE_DISTANCE, X.now);
    expect_reject(OC_FUR_DISTANCE_LOST, 0);

    /* distance down and back during ARMING: restabilise after the reconnect */
    scen_init(MS, MS);
    begin_at_req();
    run_until(1250 * MS);
    CHECK(st() == OC_FUS_ARMING);
    ev(OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_DISTANCE, X.now);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK((s.not_ready & OC_FNR_DISTANCE_DOWN) != 0);
    CHECK(s.position.n == 0);
    X.sd.paused = true;
    run_until(1600 * MS);
    CHECK(st() == OC_FUS_ARMING);
    /* reconnect, same instance; the hub sees the gap */
    ev(OC_HUB_EV_SOURCE_UP, OC_SOURCE_DISTANCE, 1600 * MS);
    X.sd.i = d_idx(1700 * MS);
    X.sd.paused = false;
    run_while(OC_FUS_ARMING);
    CHECK(st() == OC_FUS_CAPTURING);
    CHECK(R()->t_anchor_ns == D[d_idx(1700 * MS)].t_mono_ns + 4 * D_PERIOD);
}

static void test_identity_during_arming(void)
{
    /* new distance instance mid-arming: the window never mixes instances */
    scen_init(MS, MS);
    begin_at_req();
    run_until(1250 * MS);                     /* 3 post-request samples */
    CHECK(st() == OC_FUS_ARMING);
    X.sd.instance = 2;
    X.sd.generation = 2;
    X.sd.have = false;
    const size_t first2 = X.sd.i;
    for (size_t k = first2; k < D_N; k++)
        D[k].seq = (uint32_t)(k - first2);
    run_while(OC_FUS_ARMING);
    CHECK(st() == OC_FUS_CAPTURING);
    CHECK(R()->distance.instance == 2 && R()->distance.generation == 2);
    CHECK(R()->t_anchor_ns == D[first2 + 4].t_mono_ns);
    CHECK(S()->identity_changes == 1);

    /* light and distance in different sessions: never ready */
    scen_init(MS, MS);
    X.sl.session = SESSION + 1;
    begin_at_req();
    run_until(4000 * MS);
    CHECK(st() == OC_FUS_ARMING);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK((s.not_ready & OC_FNR_SESSION_MISMATCH) != 0);

    /* distance origin changes to REPLAYED: window restarts, provenance blocks */
    scen_init(MS, MS);
    begin_at_req();
    run_until(1250 * MS);
    for (size_t k = X.sd.i; k < D_N; k++)
        D[k].origin = OC_ORIGIN_REPLAYED;
    run_until(4000 * MS);
    CHECK(st() == OC_FUS_ARMING);
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK((s.not_ready & OC_FNR_PROVENANCE) != 0);
    CHECK(s.position.origin == OC_ORIGIN_REPLAYED);   /* never MIXED */
}

static void test_identity_during_capture(void)
{
    /* distance instance */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(8000 * MS);
    X.sd.instance = 2;
    X.sd.generation = 2;
    X.sd.have = false;
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_IDENTITY_CHANGED, OC_SOURCE_DISTANCE);

    /* generation alone (same instance number) */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(8000 * MS);
    X.sd.generation = 2;
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_IDENTITY_CHANGED, OC_SOURCE_DISTANCE);

    /* light instance */
    scen_init(MS, MS);
    run_to_capturing();
    run_until(8000 * MS);
    X.sl.instance = 2;
    X.sl.generation = 2;
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_IDENTITY_CHANGED, OC_SOURCE_LIGHT);
}

static void test_provenance(void)
{
    struct oc_fusion_cfg c = fcfg();
    c.required_origin = OC_ORIGIN_LIVE;          /* SIMULATED streams never qualify */
    scen_init_cfg(MS, MS, &c);
    begin_at_req();
    run_until(5000 * MS);
    CHECK(st() == OC_FUS_ARMING);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK((s.not_ready & OC_FNR_PROVENANCE) != 0);
    run_all();
    CHECK(tick(X.now + 20000 * MS) == 0);
    expect_reject(OC_FUR_ARM_TIMEOUT, 0);
    CHECK(R()->origin == OC_ORIGIN_NONE);
    CHECK(S()->accepted == 0);

    /* mixed: SIMULATED light, REPLAYED distance */
    scen_init(MS, MS);
    for (size_t k = 0; k < D_N; k++)
        D[k].origin = OC_ORIGIN_REPLAYED;
    begin_at_req();
    run_until(5000 * MS);
    CHECK(st() == OC_FUS_ARMING);
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK((s.not_ready & OC_FNR_PROVENANCE) != 0);
}

static void test_optical_rejection_passthrough(void)
{
    scen_init(MS, MS);
    const size_t at = l_idx(9000 * MS);
    memmove(&L[at], &L[at + 1], (X.sl.n - at - 1) * sizeof L[0]);
    X.sl.n--;
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    expect_reject(OC_FUR_OPTICAL, OC_FR_DISCONTINUITY);
    CHECK(R()->flash.verdict == OC_FLASH_REJECTED);
}

/* Light ahead of distance by 250 ms: the candidate always waits in CLOSING. */
static void enter_closing(uint64_t lat_d)
{
    scen_init(MS, lat_d);
    run_to_capturing();
    run_while(OC_FUS_CAPTURING);
    CHECK(st() == OC_FUS_CLOSING);
}

/* S6.2 review: a frozen optical candidate must not hide a relevant fault that
 * arrives while fusion is still CLOSING. */
static void test_closing_faults(void)
{
    enter_closing(250 * MS);                                 /* light source lost */
    ev(OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_LIGHT, X.now);
    expect_reject(OC_FUR_LIGHT_LOST, 0);
    CHECK(R()->flash.verdict == OC_FLASH_CANDIDATE && R()->t_candidate_ns != 0);

    enter_closing(250 * MS);                                 /* light restart (UP) */
    ev(OC_HUB_EV_SOURCE_UP, OC_SOURCE_LIGHT, X.now);
    expect_reject(OC_FUR_LIGHT_LOST, 0);

    enter_closing(250 * MS);                                 /* new light instance */
    X.sl.instance = 2;
    X.sl.generation = 2;
    X.sl.have = false;
    run_while(OC_FUS_CLOSING);
    expect_reject(OC_FUR_IDENTITY_CHANGED, OC_SOURCE_LIGHT);

    enter_closing(250 * MS);                                 /* future light timestamp */
    size_t i = X.sl.i;
    CHECK(L[i].t_mono_ns - 1 >= X.now);
    CHECK(deliver_at(&X.sl, L[i].t_mono_ns - 1) == 0);
    expect_reject(OC_FUR_TIMESTAMP_INVALID, OC_SOURCE_LIGHT);

    enter_closing(250 * MS);                                 /* distance gap */
    i = X.sd.i;
    memmove(&D[i], &D[i + 1], (X.sd.n - i - 1) * sizeof D[0]);
    X.sd.n--;
    run_while(OC_FUS_CLOSING);
    expect_reject(OC_FUR_DISTANCE_DISCONTINUITY, 0);

    /* Pinned [REVIEW]: light samples AFTER t_v are not evidence for the frozen
     * pattern (per-source order means every light sample up to t_v was already
     * delivered and checked), so a lost light sample after the candidate does
     * not reject; source loss, restart, identity and timestamp faults do. */
    enter_closing(250 * MS);
    i = X.sl.i;
    CHECK(L[i].t_mono_ns > R()->t_candidate_ns);
    memmove(&L[i], &L[i + 1], (X.sl.n - i - 1) * sizeof L[0]);
    X.sl.n--;
    run_while(OC_FUS_CLOSING);
    CHECK(st() == OC_FUS_ACCEPTED);
}

/* S6.2 review: CLOSING needs no separate timeout; distance silence and
 * freshness bound it. */
static void test_closing_bounded(void)
{
    const uint64_t bound = 400 * MS + 300 * MS;              /* dist_max_gap + max_arrival_age */
    const uint64_t lats[] = {60 * MS, 150 * MS, 250 * MS, 299 * MS};
    for (size_t k = 0; k < 4; k++) {
        enter_closing(lats[k]);
        const uint64_t entry = X.now, last_cov = X.sd.last_t;
        run_while(OC_FUS_CLOSING);
        CHECK(st() == OC_FUS_ACCEPTED);
        CHECK(R()->t_decided_ns - entry <= bound);
        CHECK(R()->t_decided_ns - last_cov <= bound);
    }
    /* distance stalls: rejected at the first call past last covering t + bound */
    enter_closing(250 * MS);
    const uint64_t last_cov = X.sd.last_t;
    X.sd.paused = true;
    X.sl.paused = true;
    for (uint64_t t = X.now; st() == OC_FUS_CLOSING && t < X.now + 5000 * MS; t += 10 * MS)
        CHECK(tick(t) == 0);
    expect_reject(OC_FUR_DISTANCE_SILENT, 0);
    CHECK(R()->t_decided_ns > last_cov + bound && R()->t_decided_ns <= last_cov + bound + 10 * MS);
    /* distance keeps arriving but too late to be fresh: stale backlog */
    enter_closing(250 * MS);
    X.sd.lat = 301 * MS;
    run_while(OC_FUS_CLOSING);
    expect_reject(OC_FUR_STALE_BACKLOG, OC_SOURCE_DISTANCE);
}

/* Readiness bits name the actual cause: lost sources are not "provenance". */
static void test_readiness_bits(void)
{
    scen_init(MS, MS);
    run_until(2000 * MS);
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK(s.state == OC_FUS_IDLE && s.not_ready == 0);
    ev(OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_LIGHT, X.now);
    ev(OC_HUB_EV_SOURCE_DOWN, OC_SOURCE_DISTANCE, X.now);
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    const uint32_t want = OC_FNR_LIGHT_DOWN | OC_FNR_DISTANCE_DOWN | OC_FNR_LIGHT_STALE | OC_FNR_POSITION;
    CHECK(s.not_ready == want);
    CHECK((s.not_ready & OC_FNR_PROVENANCE) == 0);
}

static void test_cancel_and_begin(void)
{
    scen_init(MS, MS);
    CHECK(oc_fusion_cancel(&X.f, 2 * MS) == -EALREADY);
    begin_at_req();
    CHECK(oc_fusion_begin(&X.f, X.now) == -EBUSY);
    CHECK(oc_fusion_cancel(&X.f, X.now) == 0);
    CHECK(st() == OC_FUS_CANCELLED && R()->reason == OC_FUR_CANCELLED);
    CHECK(oc_fusion_cancel(&X.f, X.now) == -EALREADY);

    CHECK(oc_fusion_begin(&X.f, X.now) == 0);
    CHECK(R()->attempt == 2);
    run_while(OC_FUS_ARMING);
    CHECK(st() == OC_FUS_CAPTURING);
    CHECK(oc_fusion_begin(&X.f, X.now) == -EBUSY);
    CHECK(oc_fusion_cancel(&X.f, X.now) == 0);
    CHECK(st() == OC_FUS_CANCELLED);
    CHECK(S()->cancelled == 2);
}

/* Terminal results stay frozen while live readiness changes underneath. */
static void test_frozen_result_live_status(void)
{
    scen_init(MS, MS);
    for (size_t k = 240; k < D_N; k++)
        D[k].value = 40 + (k % 2 ? 20 : 0);            /* moving after ~24.5 s */
    begin_at_req();
    run_all();
    CHECK(st() == OC_FUS_ACCEPTED);
    struct oc_fusion_result copy;
    memcpy(&copy, R(), sizeof copy);   /* byte snapshot: frozen */
    struct oc_fusion_status s;
    CHECK(oc_fusion_status(&X.f, X.now, &s) == 0);
    CHECK(s.position.state == OC_POS_MOVING);
    CHECK((s.not_ready & OC_FNR_POSITION) != 0);
    CHECK((s.not_ready & OC_FNR_LIGHT_STALE) != 0);    /* light ended at ~25.4 s */
    CHECK(s.optic_age_ns != UINT64_MAX && s.optic_age_ns > 200 * MS);
    CHECK(memcmp(&copy, R(), sizeof copy) == 0);

    /* a new attempt clears the result */
    CHECK(oc_fusion_begin(&X.f, X.now) == 0);
    CHECK(R()->state == OC_FUS_ARMING && R()->attempt == 2);
    CHECK(R()->t_candidate_ns == 0 && R()->t_capture_ns == 0 && R()->dist_covering == 0);
}

static void test_determinism(void)
{
    static struct oc_fusion_result a;
    scen_init(150 * MS, 250 * MS);
    begin_at_req();
    run_all();
    memcpy(&a, R(), sizeof a);
    scen_init(150 * MS, 250 * MS);
    begin_at_req();
    run_all();
    CHECK(a.state == OC_FUS_ACCEPTED);
    CHECK(same_fusion_result(&a, R()));   /* two runs: value equality, not padding bytes */
}

static void test_memory_bounded(void)
{
    fprintf(stderr, "  sizeof(struct oc_fusion) = %zu\n", sizeof(struct oc_fusion));
    CHECK(sizeof(struct oc_fusion) < 8192);
}

int main(void)
{
    RUN(test_cfg);
    RUN(test_input_validation);
    RUN(test_accept_distance_ahead);
    RUN(test_accept_distance_after);
    RUN(test_anchor_after_request);
    RUN(test_no_retroactive_optical);
    RUN(test_arming_requires_optical);
    RUN(test_position_rejections);
    RUN(test_slow_drift);
    RUN(test_distance_discontinuity);
    RUN(test_coverage_spacing_boundary);
    RUN(test_out_of_domain);
    RUN(test_out_of_domain_restart_paths);
    RUN(test_future_timestamps);
    RUN(test_stale_backlog);
    RUN(test_distance_silence);
    RUN(test_optical_silence);
    RUN(test_late_bad_sample_in_closing);
    RUN(test_source_events);
    RUN(test_identity_during_arming);
    RUN(test_identity_during_capture);
    RUN(test_provenance);
    RUN(test_optical_rejection_passthrough);
    RUN(test_closing_faults);
    RUN(test_closing_bounded);
    RUN(test_readiness_bits);
    RUN(test_cancel_and_begin);
    RUN(test_frozen_result_live_status);
    RUN(test_determinism);
    RUN(test_memory_bounded);
    if (failures != 0) {
        fprintf(stderr, "test_fusion: %d failure(s) [SYNTHETIC]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_fusion: all passed [SYNTHETIC]\n");
    return 0;
}
