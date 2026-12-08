/* Tests for oc_diag (S7.1, include/oc_diag.h).
 *
 * Fusion results are built by hand. Controller definitions are TEST FIXTURES
 * (or the shipped registry's SYNTHETIC/PROPOSED entries); none of them is a
 * verified controller, and nothing here is hardware evidence. The fixture
 * that reaches DIAGNOSED exists only to exercise that path. */

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_diag.h"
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

#define MS 1000000ull
#define PAT1(a) {.n_groups = 1, .groups = {(a)}}
#define PAT2(a, b) {.n_groups = 2, .groups = {(a), (b)}}

static struct oc_diag_cfg CFG;

static const struct oc_flash_profile TEST_PROF = {
    .on_min_ns = 100 * MS, .on_max_ns = 400 * MS,
    .gap_min_ns = 150 * MS, .gap_max_ns = 500 * MS,
    .group_gap_min_ns = 900 * MS, .group_gap_max_ns = 1600 * MS,
    .cycle_gap_min_ns = 2500 * MS, .cycle_gap_max_ns = 6000 * MS,
    .max_groups = OC_FLASH_MAX_GROUPS, .max_flashes = OC_FLASH_MAX_FLASHES,
};

static const struct oc_ctrl_code FIX_CODES[] = {
    {PAT2(2, 3), OC_CTRL_CODE_SPECIFIC, "A", "fixture text A", nullptr, "fixture p.1"},
    {PAT1(4), OC_CTRL_CODE_CATEGORY, "B", "fixture category B", nullptr, "fixture p.2"},
};

/* TEST FIXTURE ONLY: documented + validated so that DIAGNOSED can be tested. */
static struct oc_ctrl_def fix(void)
{
    return (struct oc_ctrl_def){
        .id = 0x7001, .table_rev = 3, .name = "fixture",
        .doc_status = OC_CTRL_DOC_DOCUMENTED, .timing_status = OC_CTRL_TIMING_VALIDATED,
        .src = {"TEST FIXTURE", "none", "none", "none", "tests/test_diag.c", "none"},
        .profile = TEST_PROF, .timing_evidence = "fixture evidence",
        .codes = FIX_CODES, .n_codes = 2};
}

static struct oc_diag_capture_ctx ctx_for(const struct oc_ctrl_def *d)
{
    return (struct oc_diag_capture_ctx){
        .ctrl_id = d->id, .table_rev = d->table_rev,
        .profile_digest = oc_ctrl_profile_digest(&d->profile),
        .calibration_validated = true, .session_id = 0xABCDu, .hub_instance = 4};
}

static struct oc_fusion_result accepted(uint8_t origin, struct oc_flash_pattern p)
{
    struct oc_fusion_result r;
    memset(&r, 0, sizeof r);
    r.state = OC_FUS_ACCEPTED;
    r.origin = origin;
    r.attempt = 7;
    r.t_request_ns = 1000 * MS;
    r.t_capture_ns = 1250 * MS;
    r.t_anchor_ns = 1200 * MS;
    r.t_candidate_ns = 20000 * MS;
    r.t_close_ns = 20050 * MS;
    r.t_decided_ns = 20051 * MS;
    r.light = (struct oc_fusion_key){true, 0xABCDu, 7, 1, origin};
    r.distance = (struct oc_fusion_key){true, 0xABCDu, 9, 1, origin};
    r.dist_covering = 380;
    r.dist_max_spacing_ns = 50 * MS;
    r.dist_min_mm = 38;
    r.dist_max_mm = 42;
    r.position.state = OC_POS_STABLE;
    r.flash.verdict = OC_FLASH_CANDIDATE;
    r.flash.pattern = p;
    r.flash.quality.contrast = 2900;
    r.flash.quality.last_t_ns = 20000 * MS;
    r.flash.quality_age_ns = 0;
    return r;
}

static struct oc_fusion_result rejected(uint8_t reason, uint8_t detail, uint32_t qflags,
                                        uint64_t qage)
{
    struct oc_fusion_result r = accepted(OC_ORIGIN_LIVE, (struct oc_flash_pattern)PAT1(4));
    r.state = OC_FUS_REJECTED;
    r.reason = reason;
    r.detail = detail;
    r.flash.verdict = OC_FLASH_PENDING;
    r.flash.pattern = (struct oc_flash_pattern){0};
    r.flash.quality.flags = qflags;
    r.flash.quality_age_ns = qage;
    return r;
}

static struct oc_diag_result decide(const struct oc_fusion_result *fr,
                                    const struct oc_diag_capture_ctx *x, const struct oc_ctrl_def *d,
                                    int want_rc)
{
    struct oc_diag_result o;
    memset(&o, 0xEE, sizeof o);
    int rc = oc_diag_from_fusion(&CFG, fr, x, d, &o);
    CHECK(rc == want_rc);
    return o;
}

static void test_diagnosed_requires_everything(void)
{
    const struct oc_ctrl_def d = fix();
    const struct oc_diag_capture_ctx x = ctx_for(&d);
    struct oc_fusion_result fr = accepted(OC_ORIGIN_LIVE, (struct oc_flash_pattern)PAT2(2, 3));
    struct oc_diag_result o = decide(&fr, &x, &d, 0);
    CHECK(o.method == OC_DIAG_AUTO && o.outcome == OC_DIAG_DIAGNOSED);
    CHECK(oc_diag_is_diagnosis(&o));
    CHECK(o.code_index == 0 && o.have_pattern && o.pattern.n_groups == 2);
    CHECK(o.guidance == OC_GUIDE_NONE);

    /* remove one requirement at a time: never DIAGNOSED */
    struct oc_diag_capture_ctx nc = x;
    nc.calibration_validated = false;
    o = decide(&fr, &nc, &d, 0);
    CHECK(o.outcome == OC_DIAG_UNVALIDATED_MATCH && !oc_diag_is_diagnosis(&o));
    CHECK(o.code_index == 0);

    struct oc_ctrl_def dp = fix();
    dp.timing_status = OC_CTRL_TIMING_PROVISIONAL;              /* documented, timing not validated */
    o = decide(&fr, &x, &dp, 0);
    CHECK(o.outcome == OC_DIAG_UNVALIDATED_MATCH);

    struct oc_ctrl_def dd = fix();
    dd.doc_status = OC_CTRL_DOC_PROPOSED;                       /* table not yet reviewed */
    o = decide(&fr, &x, &dd, 0);
    CHECK(o.outcome == OC_DIAG_UNVALIDATED_MATCH);

    for (uint8_t org = OC_ORIGIN_SIMULATED; org <= OC_ORIGIN_MIXED; org++) {
        struct oc_fusion_result f2 = accepted(org, (struct oc_flash_pattern)PAT2(2, 3));
        o = decide(&f2, &x, &d, 0);
        CHECK(o.outcome == OC_DIAG_TEST_MATCH && !oc_diag_is_diagnosis(&o));   /* non-LIVE */
        CHECK(o.origin == org);
    }
}

static void test_synthetic_definition_never_diagnoses(void)
{
    const struct oc_ctrl_def *s = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    CHECK(s != nullptr);
    if (s == nullptr)
        return;
    const struct oc_diag_capture_ctx x = ctx_for(s);
    struct oc_fusion_result fr = accepted(OC_ORIGIN_LIVE, (struct oc_flash_pattern)PAT2(2, 3));
    struct oc_diag_result o = decide(&fr, &x, s, 0);
    CHECK(o.outcome == OC_DIAG_TEST_MATCH);              /* even with LIVE input */
    CHECK(o.doc_status == OC_CTRL_DOC_SYNTHETIC && o.timing_status == OC_CTRL_TIMING_SYNTHETIC);
    CHECK(oc_diag_code(&o) != nullptr && strcmp(oc_diag_code(&o)->code_id, s->codes[o.code_index].code_id) == 0);
    fr.origin = OC_ORIGIN_SIMULATED;
    o = decide(&fr, &x, s, 0);
    CHECK(o.outcome == OC_DIAG_TEST_MATCH);
}

static void test_unknown_keeps_outcome(void)
{
    const struct oc_ctrl_def d = fix();
    const struct oc_diag_capture_ctx x = ctx_for(&d);
    for (uint8_t org = OC_ORIGIN_LIVE; org <= OC_ORIGIN_MIXED; org++) {
        struct oc_fusion_result fr = accepted(org, (struct oc_flash_pattern)PAT2(3, 2));
        struct oc_diag_result o = decide(&fr, &x, &d, 0);
        CHECK(o.outcome == OC_DIAG_UNKNOWN_PATTERN);     /* never TEST_MATCH, whatever origin */
        CHECK(o.code_index == -1 && o.have_pattern);
        CHECK(o.guidance == OC_GUIDE_RETRY_OR_MANUAL);
        CHECK(oc_diag_code(&o) == nullptr);
    }
}

static void test_profile_binding(void)
{
    const struct oc_ctrl_def d = fix();
    struct oc_fusion_result fr = accepted(OC_ORIGIN_LIVE, (struct oc_flash_pattern)PAT2(2, 3));
    struct oc_diag_capture_ctx x = ctx_for(&d);
    x.ctrl_id++;
    CHECK(decide(&fr, &x, &d, 0).outcome == OC_DIAG_PROFILE_MISMATCH);
    x = ctx_for(&d);
    x.table_rev++;
    CHECK(decide(&fr, &x, &d, 0).outcome == OC_DIAG_PROFILE_MISMATCH);
    x = ctx_for(&d);
    x.profile_digest ^= 1u;
    struct oc_diag_result o = decide(&fr, &x, &d, 0);
    CHECK(o.outcome == OC_DIAG_PROFILE_MISMATCH && o.code_index == -1);
    CHECK(o.profile_digest == x.profile_digest);             /* records what the capture used */
    /* a definition without a capture profile (SHARK today) can never accept a capture */
    const struct oc_ctrl_def *sh = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    if (sh != nullptr) {
        struct oc_diag_capture_ctx xs = ctx_for(sh);
        struct oc_fusion_result f3 = accepted(OC_ORIGIN_LIVE, (struct oc_flash_pattern)PAT1(3));
        CHECK(decide(&f3, &xs, sh, 0).outcome == OC_DIAG_PROFILE_MISMATCH);
    }
}

static void test_cancel_and_rejections(void)
{
    const struct oc_ctrl_def d = fix();
    const struct oc_diag_capture_ctx x = ctx_for(&d);
    struct oc_fusion_result fr = accepted(OC_ORIGIN_SIMULATED, (struct oc_flash_pattern){0});
    fr.state = OC_FUS_CANCELLED;
    fr.reason = OC_FUR_CANCELLED;
    struct oc_diag_result o = decide(&fr, &x, &d, 0);
    CHECK(o.outcome == OC_DIAG_CANCELLED && o.guidance == OC_GUIDE_NONE && !o.have_pattern);

    const uint64_t fresh = 100 * MS, stale = 1001 * MS;
    struct {
        uint8_t reason, detail;
        uint32_t qflags;
        uint64_t qage;
        uint8_t outcome, guidance;
    } T[] = {
        {OC_FUR_LIGHT_LOST, 0, 0, fresh, OC_DIAG_SENSOR_FAILURE, OC_GUIDE_SENSOR_FAILURE},
        {OC_FUR_DISTANCE_LOST, 0, 0, fresh, OC_DIAG_SENSOR_FAILURE, OC_GUIDE_SENSOR_FAILURE},
        {OC_FUR_OPTICAL_SILENT, 0, 0, fresh, OC_DIAG_SENSOR_FAILURE, OC_GUIDE_SENSOR_FAILURE},
        {OC_FUR_DISTANCE_SILENT, 0, 0, fresh, OC_DIAG_SENSOR_FAILURE, OC_GUIDE_SENSOR_FAILURE},
        {OC_FUR_POSITION, OC_POS_FAULT, 0, fresh, OC_DIAG_SENSOR_FAILURE, OC_GUIDE_SENSOR_FAILURE},
        {OC_FUR_POSITION, OC_POS_UNAVAILABLE, 0, fresh, OC_DIAG_SENSOR_FAILURE, OC_GUIDE_SENSOR_FAILURE},
        {OC_FUR_POSITION, OC_POS_MOVING, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_HOLD_STEADY},
        {OC_FUR_POSITION, OC_POS_OUT_OF_RANGE, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_HOLD_STEADY},
        {OC_FUR_POSITION, OC_POS_NO_TARGET, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_HOLD_STEADY},
        {OC_FUR_POSITION, OC_POS_SETTLING, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_HOLD_STEADY},
        {OC_FUR_POSITION_DRIFT, 0, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_HOLD_STEADY},
        {OC_FUR_DISTANCE_COVERAGE_GAP, 0, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        {OC_FUR_DISTANCE_DISCONTINUITY, 0, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        {OC_FUR_DISTANCE_OUT_OF_DOMAIN, 0, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        {OC_FUR_IDENTITY_CHANGED, OC_SOURCE_LIGHT, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        {OC_FUR_TIMESTAMP_INVALID, OC_SOURCE_DISTANCE, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        {OC_FUR_STALE_BACKLOG, OC_SOURCE_LIGHT, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        /* #51: optical advice only from a FRESH snapshot, never "ambient light" */
        {OC_FUR_OPTICAL, OC_FR_TIMEOUT_NO_SIGNAL, OC_PQ_CONTRAST_LOW, fresh, OC_DIAG_RETRY,
         OC_GUIDE_OPTICAL_UNRELIABLE},
        {OC_FUR_OPTICAL, OC_FR_DISCONTINUITY, OC_PQ_SATURATED, fresh, OC_DIAG_RETRY,
         OC_GUIDE_OPTICAL_UNRELIABLE},
        {OC_FUR_OPTICAL, OC_FR_TIMEOUT_NO_SIGNAL, OC_PQ_SNR_LOW, fresh, OC_DIAG_RETRY,
         OC_GUIDE_OPTICAL_UNRELIABLE},
        {OC_FUR_OPTICAL, OC_FR_TIMEOUT_NO_SIGNAL, OC_PQ_CONTRAST_LOW, stale, OC_DIAG_RETRY,
         OC_GUIDE_RETRY},
        {OC_FUR_OPTICAL, OC_FR_CONFLICT, OC_PQ_SATURATED, UINT64_MAX, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        {OC_FUR_OPTICAL, OC_FR_CONFLICT, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        {OC_FUR_ARM_TIMEOUT, 0, OC_PQ_CONTRAST_LOW, fresh, OC_DIAG_RETRY, OC_GUIDE_OPTICAL_UNRELIABLE},
        {OC_FUR_ARM_TIMEOUT, 0, 0, fresh, OC_DIAG_RETRY, OC_GUIDE_RETRY},
        /* exactly at the freshness limit is still fresh */
        {OC_FUR_OPTICAL, OC_FR_TIMEOUT_NO_SIGNAL, OC_PQ_CONTRAST_LOW, 1000 * MS, OC_DIAG_RETRY,
         OC_GUIDE_OPTICAL_UNRELIABLE},
    };
    for (size_t i = 0; i < sizeof T / sizeof T[0]; i++) {
        struct oc_fusion_result r = rejected(T[i].reason, T[i].detail, T[i].qflags, T[i].qage);
        o = decide(&r, &x, &d, 0);
        if (o.outcome != T[i].outcome || o.guidance != T[i].guidance)
            fprintf(stderr, "  case %zu: got %s/%s\n", i, oc_diag_outcome_name(o.outcome),
                    oc_diag_guidance_name(o.guidance));
        CHECK(o.outcome == T[i].outcome && o.guidance == T[i].guidance);
        CHECK(o.fusion_reason == T[i].reason && o.fusion_detail == T[i].detail);
        CHECK(o.code_index == -1 && !o.have_pattern && !oc_diag_is_diagnosis(&o));
        /* a rejected SIMULATED capture keeps its outcome too */
        r.origin = OC_ORIGIN_SIMULATED;
        CHECK(decide(&r, &x, &d, 0).outcome == T[i].outcome);
    }
    /* no capture ran (arming timed out): oc_fusion copies no optical snapshot, so a
     * zeroed snapshot must never be read as fresh quality evidence */
    struct oc_fusion_result arm = rejected(OC_FUR_ARM_TIMEOUT, 0, OC_PQ_CONTRAST_LOW, 0);
    arm.t_capture_ns = 0;
    o = decide(&arm, &x, &d, 0);
    CHECK(o.outcome == OC_DIAG_RETRY && o.guidance == OC_GUIDE_RETRY);
    CHECK(o.quality_age_ns == UINT64_MAX && o.quality.flags == 0);
}

static void test_identity_preserved(void)
{
    const struct oc_ctrl_def d = fix();
    const struct oc_diag_capture_ctx x = ctx_for(&d);
    struct oc_fusion_result fr = accepted(OC_ORIGIN_LIVE, (struct oc_flash_pattern)PAT1(4));
    fr.flash.quality.flags = OC_PQ_SNR_LOW;
    fr.flash.quality_age_ns = 17 * MS;
    fr.flash.reason = OC_FR_NONE;
    struct oc_diag_result o = decide(&fr, &x, &d, 0);
    CHECK(o.outcome == OC_DIAG_DIAGNOSED && o.code_index == 1);
    CHECK(d.codes[o.code_index].kind == OC_CTRL_CODE_CATEGORY);   /* category reported as such */
    CHECK(o.ctrl_id == d.id && o.table_rev == d.table_rev);
    CHECK(o.doc_status == d.doc_status && o.timing_status == d.timing_status);
    CHECK(o.profile_digest == x.profile_digest && o.calibration_validated);
    CHECK(o.session_id == 0xABCDu && o.hub_instance == 4 && o.attempt == 7);
    CHECK(o.light.instance == 7 && o.distance.instance == 9 && o.light.origin == OC_ORIGIN_LIVE);
    CHECK(o.fusion_state == OC_FUS_ACCEPTED && o.fusion_reason == OC_FUR_NONE);
    CHECK(o.t_request_ns == 1000 * MS && o.t_capture_ns == 1250 * MS &&
          o.t_candidate_ns == 20000 * MS && o.t_decided_ns == 20051 * MS);
    CHECK(o.quality.contrast == 2900 && o.quality.flags == OC_PQ_SNR_LOW &&
          o.quality_age_ns == 17 * MS);
    CHECK(o.position_state == OC_POS_STABLE && o.dist_min_mm == 38 && o.dist_max_mm == 42 &&
          o.dist_covering == 380 && o.dist_max_spacing_ns == 50 * MS);
    CHECK(o.t_entered_ns == 0);
}

static void test_invalid_inputs(void)
{
    const struct oc_ctrl_def d = fix();
    const struct oc_diag_capture_ctx x = ctx_for(&d);
    struct oc_fusion_result fr = accepted(OC_ORIGIN_LIVE, (struct oc_flash_pattern)PAT2(2, 3));
    struct oc_diag_result o, before;
    memset(&o, 0x5A, sizeof o);
    memcpy(&before, &o, sizeof o);   /* byte snapshot: untouched on error */
    for (uint8_t s = OC_FUS_IDLE; s <= OC_FUS_CLOSING; s++) {     /* non-terminal */
        fr.state = s;
        CHECK(oc_diag_from_fusion(&CFG, &fr, &x, &d, &o) == -EINVAL);
    }
    fr.state = 99;
    CHECK(oc_diag_from_fusion(&CFG, &fr, &x, &d, &o) == -EINVAL);
    fr.state = OC_FUS_ACCEPTED;
    CHECK(oc_diag_from_fusion(nullptr, &fr, &x, &d, &o) == -EINVAL);
    CHECK(oc_diag_from_fusion(&CFG, nullptr, &x, &d, &o) == -EINVAL);
    CHECK(oc_diag_from_fusion(&CFG, &fr, nullptr, &d, &o) == -EINVAL);
    CHECK(oc_diag_from_fusion(&CFG, &fr, &x, nullptr, &o) == -EINVAL);
    CHECK(oc_diag_from_fusion(&CFG, &fr, &x, &d, nullptr) == -EINVAL);
    struct oc_ctrl_def bad = fix();
    bad.n_codes = 0;
    CHECK(oc_diag_from_fusion(&CFG, &fr, &x, &bad, &o) == -EINVAL);
    CHECK(memcmp(&o, &before, sizeof o) == 0);
    CHECK(oc_diag_manual(nullptr, "A", 1, &o) == -EINVAL);
    CHECK(oc_diag_manual(&d, nullptr, 1, &o) == -EINVAL);
    CHECK(oc_diag_manual(&d, "A", 1, nullptr) == -EINVAL);
    CHECK(oc_diag_manual(&bad, "A", 1, &o) == -EINVAL);
    CHECK(memcmp(&o, &before, sizeof o) == 0);
    CHECK(oc_diag_code(nullptr) == nullptr);
    CHECK(!oc_diag_is_diagnosis(nullptr));
}

static void test_manual(void)
{
    const struct oc_ctrl_def d = fix();
    struct oc_diag_result o;
    CHECK(oc_diag_manual(&d, "B", 5555, &o) == 0);
    CHECK(o.method == OC_DIAG_MANUAL && o.outcome == OC_DIAG_MANUAL_DOCUMENTED);
    CHECK(o.code_index == 1 && o.have_pattern && o.pattern.groups[0] == 4);
    CHECK(o.origin == OC_ORIGIN_NONE && !oc_diag_is_diagnosis(&o));     /* no sensor validation */
    CHECK(o.t_entered_ns == 5555 && o.t_request_ns == 0 && o.t_decided_ns == 0);
    CHECK(o.session_id == 0 && o.attempt == 0 && !o.light.valid && !o.distance.valid);
    CHECK(o.fusion_state == 0 && o.profile_digest == 0 && !o.calibration_validated);
    CHECK(o.quality_age_ns == UINT64_MAX);
    CHECK(o.ctrl_id == d.id && o.table_rev == d.table_rev);

    CHECK(oc_diag_manual(&d, "Z", 1, &o) == 0);
    CHECK(o.outcome == OC_DIAG_MANUAL_UNKNOWN && o.code_index == -1 && !o.have_pattern);

    /* a PROPOSED transcription offers no text as documented */
    const struct oc_ctrl_def *sh = oc_ctrl_find(OC_CTRL_ID_SHARK, 1);
    if (sh != nullptr) {
        CHECK(oc_diag_manual(sh, "3", 1, &o) == 0);
        CHECK(o.outcome == OC_DIAG_MANUAL_UNVERIFIED && o.code_index == -1);
        CHECK(oc_diag_code(&o) == nullptr);
        CHECK(o.doc_status == OC_CTRL_DOC_PROPOSED);
        CHECK(oc_diag_manual(sh, "12", 1, &o) == 0 && o.outcome == OC_DIAG_MANUAL_UNKNOWN);
    }
    const struct oc_ctrl_def *s = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    if (s != nullptr) {
        CHECK(oc_diag_manual(s, s->codes[0].code_id, 1, &o) == 0);
        CHECK(o.outcome == OC_DIAG_MANUAL_UNVERIFIED);
    }
}

/* A stored (id, rev) resolves only against that exact revision. */
static void test_revision_identity(void)
{
    const struct oc_ctrl_def *s = oc_ctrl_find(OC_CTRL_ID_SYNTHETIC_TEST, 1);
    CHECK(s != nullptr);
    if (s == nullptr)
        return;
    const struct oc_diag_capture_ctx x = ctx_for(s);
    struct oc_fusion_result fr = accepted(OC_ORIGIN_SIMULATED, s->codes[0].pattern);
    struct oc_diag_result o = decide(&fr, &x, s, 0);
    CHECK(o.outcome == OC_DIAG_TEST_MATCH && oc_diag_code(&o) == &s->codes[0]);
    o.table_rev = 2;
    CHECK(oc_diag_code(&o) == nullptr);
    o.table_rev = 1;
    o.code_index = (int16_t)s->n_codes;                 /* out of range */
    CHECK(oc_diag_code(&o) == nullptr);
    o.code_index = -1;
    CHECK(oc_diag_code(&o) == nullptr);
}

static void test_determinism_and_names(void)
{
    const struct oc_ctrl_def d = fix();
    const struct oc_diag_capture_ctx x = ctx_for(&d);
    struct oc_fusion_result fr = accepted(OC_ORIGIN_LIVE, (struct oc_flash_pattern)PAT2(2, 3));
    struct oc_diag_result a = decide(&fr, &x, &d, 0), b = decide(&fr, &x, &d, 0);
    CHECK(same_diag_result(&a, &b));                     /* two calls: value equality */
    CHECK(strcmp(oc_diag_outcome_name(OC_DIAG_UNVALIDATED_MATCH), "UNVALIDATED_MATCH") == 0);
    CHECK(strcmp(oc_diag_outcome_name(OC_DIAG_MANUAL_UNVERIFIED), "MANUAL_UNVERIFIED") == 0);
    CHECK(strcmp(oc_diag_outcome_name(0), "?") == 0);
    CHECK(strcmp(oc_diag_guidance_name(OC_GUIDE_OPTICAL_UNRELIABLE), "OPTICAL_UNRELIABLE") == 0);
    CHECK(strcmp(oc_diag_guidance_name(200), "?") == 0);
    struct oc_diag_cfg c;
    oc_diag_cfg_default(&c);
    CHECK(c.guidance_quality_max_age_ns == 1000 * MS);
}

int main(void)
{
    oc_diag_cfg_default(&CFG);
    RUN(test_diagnosed_requires_everything);
    RUN(test_synthetic_definition_never_diagnoses);
    RUN(test_unknown_keeps_outcome);
    RUN(test_profile_binding);
    RUN(test_cancel_and_rejections);
    RUN(test_identity_preserved);
    RUN(test_invalid_inputs);
    RUN(test_manual);
    RUN(test_revision_identity);
    RUN(test_determinism_and_names);
    if (failures != 0) {
        fprintf(stderr, "test_diag: %d failure(s) [SYNTHETIC fixtures]\n", failures);
        return 1;
    }
    fprintf(stderr, "test_diag: all passed [SYNTHETIC fixtures]\n");
    return 0;
}
