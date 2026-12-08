/* Tests for oc_dsess (S7.2, include/oc_dsess.h): the in-hub diagnostic
 * lifecycle. Inputs are SYNTHETIC (tests/optic_synth.h light, a steady
 * distance stream) and the definitions are the registry's SYNTHETIC/PROPOSED
 * entries or labelled TEST FIXTURES. Nothing here is hardware evidence. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_dsess.h"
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
#define SESSION 0x77u

static const struct oc_ctrl_code FIX_CODES[] = {
    {{.n_groups = 2, .groups = {2, 3}}, OC_CTRL_CODE_SPECIFIC, "A", "fixture text", nullptr, "fixture p.1"},
};

/* TEST FIXTURE ONLY: a documented + validated definition to exercise the LIVE rule. */
static struct oc_ctrl_def fix(uint8_t doc, uint8_t timing)
{
    const struct oc_ctrl_def *s = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    return (struct oc_ctrl_def){
        .id = 0x7001, .table_rev = 1, .name = "fixture", .doc_status = doc, .timing_status = timing,
        .src = {"TEST FIXTURE", "none", "none", "none", "tests/test_dsess.c", "none"},
        .profile = s != nullptr ? s->profile : (struct oc_flash_profile){0},
        .timing_evidence = "fixture evidence", .codes = FIX_CODES, .n_codes = 1};
}

static struct oc_dsess_cfg base_cfg(const struct oc_ctrl_def *d, uint8_t origin, bool calib)
{
    struct oc_dsess_cfg c;
    memset(&c, 0, sizeof c);
    c.def = d;
    oc_fusion_cfg_default(&c.fusion);
    oc_diag_cfg_default(&c.diag);
    c.input_origin = origin;
    c.calibration_validated = calib;
    c.session_id = SESSION;
    c.hub_instance = 5;
    return c;
}

static struct oc_dsess S;

static void test_init_rules(void)
{
    const struct oc_ctrl_def *syn = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    const struct oc_ctrl_def *sh = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    CHECK(syn != nullptr && sh != nullptr);
    if (syn == nullptr || sh == nullptr)
        return;
    struct oc_dsess_cfg c;
    memset(&S, 0xAB, sizeof S);
    static struct oc_dsess before;
    memcpy(&before, &S, sizeof S);   /* byte snapshot: untouched on every refusal */
#define RC(def, org, cal, want)                         \
    do {                                                \
        c = base_cfg((def), (org), (cal));              \
        CHECK(oc_dsess_init(&S, &c) == (want));         \
    } while (0)
    RC(sh, OC_ORIGIN_SIMULATED, false, -EPERM);         /* PROPOSED, no capture profile */
    RC(sh, OC_ORIGIN_LIVE, true, -EPERM);
    RC(syn, OC_ORIGIN_LIVE, true, -EPERM);              /* synthetic never meets LIVE */
    RC(syn, OC_ORIGIN_REPLAYED, false, -EPERM);
    const struct oc_ctrl_def dv = fix(OC_CTRL_DOC_DOCUMENTED, OC_CTRL_TIMING_VALIDATED);
    const struct oc_ctrl_def dp = fix(OC_CTRL_DOC_DOCUMENTED, OC_CTRL_TIMING_PROVISIONAL);
    const struct oc_ctrl_def pv = fix(OC_CTRL_DOC_PROPOSED, OC_CTRL_TIMING_VALIDATED);
    RC(&dv, OC_ORIGIN_LIVE, false, -EPERM);             /* calibration not validated */
    RC(&dp, OC_ORIGIN_LIVE, true, -EPERM);              /* timing not validated */
    RC(&pv, OC_ORIGIN_LIVE, true, -EPERM);              /* table not approved */
    RC(syn, 0, false, -EINVAL);
    RC(syn, OC_ORIGIN_MIXED, false, -EINVAL);
    CHECK(memcmp(&S, &before, sizeof S) == 0);          /* untouched on every refusal */
    CHECK(oc_dsess_init(nullptr, &c) == -EINVAL);
    CHECK(oc_dsess_init(&S, nullptr) == -EINVAL);
    c = base_cfg(nullptr, OC_ORIGIN_SIMULATED, false);
    CHECK(oc_dsess_init(&S, &c) == -EINVAL);
    struct oc_ctrl_def broken = fix(OC_CTRL_DOC_DOCUMENTED, OC_CTRL_TIMING_VALIDATED);
    broken.n_codes = 0;
    RC(&broken, OC_ORIGIN_LIVE, true, -EINVAL);
    /* allowed: synthetic + SIMULATED; and (fixture only) fully validated LIVE */
    RC(syn, OC_ORIGIN_SIMULATED, false, 0);
    CHECK(same_flash_profile(&S.fus.cfg.flash.prof, &syn->profile));   /* copied value */
    CHECK(S.fus.cfg.required_origin == OC_ORIGIN_SIMULATED);
    RC(&dv, OC_ORIGIN_LIVE, true, 0);
    CHECK(S.fus.cfg.required_origin == OC_ORIGIN_LIVE);
#undef RC
}

static void test_lifecycle_cancel_timeout_repeat(void)
{
    const struct oc_ctrl_def *syn = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    struct oc_dsess_cfg c = base_cfg(syn, OC_ORIGIN_SIMULATED, false);
    CHECK(oc_dsess_init(&S, &c) == 0);
    struct oc_diag_result r;
    CHECK(oc_dsess_poll(&S, &r) == 0);                      /* nothing begun */
    CHECK(oc_dsess_cancel(&S, 10) == -EALREADY);
    CHECK(oc_dsess_begin(&S, 100 * MS) == 0);
    CHECK(oc_dsess_begin(&S, 101 * MS) == -EBUSY);
    CHECK(oc_dsess_poll(&S, &r) == 0);                      /* still ARMING */
    CHECK(oc_dsess_cancel(&S, 200 * MS) == 0);
    CHECK(oc_dsess_poll(&S, &r) == 1);
    CHECK(r.outcome == OC_DIAG_CANCELLED && r.attempt == 1 && r.method == OC_DIAG_AUTO);
    CHECK(r.ctrl_id == syn->id && r.table_rev == syn->table_rev &&
          r.profile_digest == oc_ctrl_profile_digest(&syn->profile));
    CHECK(r.session_id == SESSION && r.hub_instance == 5 && !r.calibration_validated);
    CHECK(oc_dsess_poll(&S, &r) == 0);                      /* reported exactly once */

    /* second attempt: no sensors at all -> arming timeout -> RETRY, no optical evidence */
    CHECK(oc_dsess_begin(&S, 300 * MS) == 0);
    CHECK(oc_fusion_tick(oc_dsess_fusion(&S), 300 * MS + c.fusion.arm_timeout_ns + 1) == 0);
    CHECK(oc_dsess_poll(&S, &r) == 1);
    CHECK(r.outcome == OC_DIAG_RETRY && r.fusion_reason == OC_FUR_ARM_TIMEOUT && r.attempt == 2);
    CHECK(r.quality_age_ns == UINT64_MAX && r.guidance == OC_GUIDE_RETRY);
    CHECK(oc_dsess_poll(&S, &r) == 0);
    CHECK(oc_dsess_begin(&S, 20000 * MS) == 0);             /* third attempt allowed */
    CHECK(oc_fusion_result(oc_dsess_fusion(&S))->attempt == 3);
    CHECK(oc_dsess_poll(nullptr, &r) == -EINVAL && oc_dsess_poll(&S, nullptr) == -EINVAL);
    CHECK(oc_dsess_begin(nullptr, 1) == -EINVAL && oc_dsess_cancel(nullptr, 1) == -EINVAL);
    CHECK(oc_dsess_fusion(nullptr) == nullptr);
}

/* ---- a compact SIMULATED capture through the session (in process) ---- */

static struct oc_sample L[2048], D[600];

static int feed(struct oc_dsess *s, struct oc_sample *x, uint32_t inst, uint64_t now)
{
    const struct oc_hub_sample_info in = {.sample = x, .session_id = SESSION, .instance = inst,
                                          .generation = 1, .source = x->source,
                                          .origin = x->origin, .hub_rx_ns = now};
    return oc_fusion_on_sample(oc_dsess_fusion(s), &in, now);
}

/* Runs one attempt over freshly rendered streams starting at t0; returns 1 if
 * a result was polled. The light shows `groups` repeatedly. */
static int run_attempt(struct oc_dsess *s, uint64_t t0, const uint8_t *groups, size_t ng,
                       struct oc_diag_result *r)
{
    struct syn_cfg c = syn_cfg_clean();
    c.t0_ns = t0;
    static struct syn_led led;
    syn_led_clear(&led);
    int64_t end = syn_led_pattern(&led, 1000 * (int64_t)MS, groups, ng, 200 * MS, 300 * MS,
                                  1200 * MS, 3000 * MS, 4);
    size_t nl = syn_render(&c, &led, (uint64_t)end, L, 2048);
    static uint32_t lseq, dseq;
    for (size_t k = 0; k < nl; k++)
        L[k].seq = lseq++;
    const size_t nd = (size_t)((uint64_t)end / (100 * MS)) + 1;
    for (size_t k = 0; k < nd && k < 600; k++)
        D[k] = (struct oc_sample){.t_mono_ns = t0 + 5 * MS + k * 100 * MS, .seq = dseq++,
                                  .source = OC_SOURCE_DISTANCE, .origin = OC_ORIGIN_SIMULATED,
                                  .status = OC_ST_OK, .value = 40 + (int32_t)(k % 3) - 1};
    if (oc_dsess_begin(s, t0) != 0)
        return -1;
    size_t i = 0, j = 0;
    while (i < nl || j < nd) {
        const bool light = j >= nd || (i < nl && L[i].t_mono_ns <= D[j].t_mono_ns);
        struct oc_sample *x = light ? &L[i++] : &D[j++];
        if (feed(s, x, light ? 7 : 9, x->t_mono_ns + MS) != 0)
            return -1;
        if (oc_dsess_poll(s, r) == 1)
            return 1;
    }
    return 0;
}

static void test_accepted_capture_and_repeat(void)
{
    const struct oc_ctrl_def *syn = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    struct oc_dsess_cfg c = base_cfg(syn, OC_ORIGIN_SIMULATED, false);
    CHECK(oc_dsess_init(&S, &c) == 0);
    const struct oc_hub_event up[2] = {{.kind = OC_HUB_EV_SOURCE_UP, .source = OC_SOURCE_LIGHT},
                                       {.kind = OC_HUB_EV_SOURCE_UP, .source = OC_SOURCE_DISTANCE}};
    CHECK(oc_fusion_on_event(oc_dsess_fusion(&S), &up[0], 1) == 0);
    CHECK(oc_fusion_on_event(oc_dsess_fusion(&S), &up[1], 1) == 0);
    static const uint8_t P23[] = {2, 3}, P4[] = {4};
    struct oc_diag_result r;
    CHECK(run_attempt(&S, 1000 * MS, P23, 2, &r) == 1);
    CHECK(r.outcome == OC_DIAG_TEST_MATCH && r.attempt == 1 && !oc_diag_is_diagnosis(&r));
    CHECK(r.origin == OC_ORIGIN_SIMULATED && r.fusion_state == OC_FUS_ACCEPTED);
    CHECK(r.pattern.n_groups == 2 && r.pattern.groups[0] == 2 && r.pattern.groups[1] == 3);
    CHECK(oc_diag_code(&r) == &syn->codes[0]);
    CHECK(r.profile_digest == oc_ctrl_profile_digest(&syn->profile));
    CHECK(r.light.instance == 7 && r.distance.instance == 9);
    /* a second attempt on the continuing streams: an unlisted pattern stays UNKNOWN */
    CHECK(run_attempt(&S, 40000 * MS, P4, 1, &r) == 1);
    CHECK(r.attempt == 2 && r.outcome == OC_DIAG_UNKNOWN_PATTERN && r.code_index == -1);
    CHECK(r.guidance == OC_GUIDE_RETRY_OR_MANUAL);
}

static void test_manual_through_session(void)
{
    const struct oc_ctrl_def *syn = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    struct oc_dsess_cfg c = base_cfg(syn, OC_ORIGIN_SIMULATED, false);
    CHECK(oc_dsess_init(&S, &c) == 0);
    struct oc_diag_result r;
    CHECK(oc_dsess_manual(&S, "SYN-2-3", 555, &r) == 0);
    CHECK(r.method == OC_DIAG_MANUAL && r.origin == OC_ORIGIN_NONE && r.fusion_state == 0);
    CHECK(r.outcome == OC_DIAG_MANUAL_UNVERIFIED);           /* synthetic table: no documented text */
    CHECK(r.session_id == SESSION && r.hub_instance == 5 && r.t_entered_ns == 555);
    CHECK(oc_dsess_manual(&S, "nope", 556, &r) == 0 && r.outcome == OC_DIAG_MANUAL_UNKNOWN);
    CHECK(oc_dsess_manual(nullptr, "x", 1, &r) == -EINVAL);
    CHECK(oc_dsess_poll(&S, &r) == 0);                       /* manual entry is not an attempt */
}

int main(void)
{
    RUN(test_init_rules);
    RUN(test_lifecycle_cancel_timeout_repeat);
    RUN(test_accepted_capture_and_repeat);
    RUN(test_manual_through_session);
    if (failures != 0) {
        fprintf(stderr, "test_dsess: %d failure(s) [SYNTHETIC]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_dsess: all passed [SYNTHETIC]\n");
    return 0;
}
