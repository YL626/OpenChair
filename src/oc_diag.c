/* oc_diag: diagnostic decision (S7.1, #35). Contract: include/oc_diag.h. */
#include "oc_diag.h"

#include <errno.h>
#include <string.h>

void oc_diag_cfg_default(struct oc_diag_cfg *c)
{
    if (c == nullptr)
        return;
    memset(c, 0, sizeof *c);
    oc_pulse_cfg_default(&c->pulse);
    c->guidance_quality_max_age_ns = 1000000000ull;   /* [REVIEW] */
}

static bool terminal(uint8_t s)
{
    return s == OC_FUS_ACCEPTED || s == OC_FUS_REJECTED || s == OC_FUS_CANCELLED;
}

/* A source was lost or silent, or the distance sensor itself reported a fault. */
static bool sensor_failure(uint8_t reason, uint8_t detail)
{
    switch (reason) {
    case OC_FUR_LIGHT_LOST:
    case OC_FUR_DISTANCE_LOST:
    case OC_FUR_OPTICAL_SILENT:
    case OC_FUR_DISTANCE_SILENT:
        return true;
    case OC_FUR_POSITION:
        return detail == OC_POS_FAULT || detail == OC_POS_UNAVAILABLE;
    default:
        return false;
    }
}

/* #51: advice for a rejection. Optical-quality advice only from a fresh
 * snapshot; its flags are measurements, never "ambient light". */
static uint8_t rejection_guidance(const struct oc_diag_cfg *cfg, const struct oc_diag_result *r)
{
    if (sensor_failure(r->fusion_reason, r->fusion_detail))
        return OC_GUIDE_SENSOR_FAILURE;
    if (r->fusion_reason == OC_FUR_POSITION_DRIFT || r->fusion_reason == OC_FUR_POSITION)
        return OC_GUIDE_HOLD_STEADY;
    const bool fresh = r->quality_age_ns <= cfg->guidance_quality_max_age_ns;
    const uint32_t bad = OC_PQ_CONTRAST_LOW | OC_PQ_SNR_LOW | OC_PQ_SATURATED;
    if ((r->fusion_reason == OC_FUR_OPTICAL || r->fusion_reason == OC_FUR_ARM_TIMEOUT) && fresh &&
        (r->quality.flags & bad) != 0)
        return OC_GUIDE_OPTICAL_UNRELIABLE;
    return OC_GUIDE_RETRY;
}

static void common_identity(struct oc_diag_result *o, const struct oc_ctrl_def *d)
{
    o->ctrl_id = d->id;
    o->table_rev = d->table_rev;
    o->doc_status = d->doc_status;
    o->timing_status = d->timing_status;
    o->code_index = -1;
}

int oc_diag_from_fusion(const struct oc_diag_cfg *cfg, const struct oc_fusion_result *fr,
                        const struct oc_diag_capture_ctx *ctx, const struct oc_ctrl_def *d,
                        struct oc_diag_result *out)
{
    if (cfg == nullptr || fr == nullptr || ctx == nullptr || d == nullptr || out == nullptr ||
        !terminal(fr->state) || oc_ctrl_check(d, &cfg->pulse) != 0)
        return -EINVAL;
    struct oc_diag_result o;
    memset(&o, 0, sizeof o);           /* deterministic, padding included */
    o.method = OC_DIAG_AUTO;
    o.origin = fr->origin;
    common_identity(&o, d);
    o.profile_digest = ctx->profile_digest;
    o.calibration_validated = ctx->calibration_validated;
    o.session_id = ctx->session_id;
    o.hub_instance = ctx->hub_instance;
    o.attempt = fr->attempt;
    o.light = fr->light;
    o.distance = fr->distance;
    o.fusion_state = fr->state;
    o.fusion_reason = fr->reason;
    o.fusion_detail = fr->detail;
    o.flash_reason = fr->flash.reason;
    if (fr->t_capture_ns != 0) {
        o.quality = fr->flash.quality;
        o.quality_age_ns = fr->flash.quality_age_ns;
    } else {
        o.quality_age_ns = UINT64_MAX;   /* no capture ran: there is no optical snapshot */
    }
    o.position_state = fr->position.state;
    o.dist_min_mm = fr->dist_min_mm;
    o.dist_max_mm = fr->dist_max_mm;
    o.dist_covering = fr->dist_covering;
    o.dist_max_spacing_ns = fr->dist_max_spacing_ns;
    o.t_request_ns = fr->t_request_ns;
    o.t_capture_ns = fr->t_capture_ns;
    o.t_candidate_ns = fr->t_candidate_ns;
    o.t_decided_ns = fr->t_decided_ns;

    if (fr->state == OC_FUS_CANCELLED) {
        o.outcome = OC_DIAG_CANCELLED;
        o.guidance = OC_GUIDE_NONE;
    } else if (fr->state == OC_FUS_REJECTED) {
        o.outcome = sensor_failure(fr->reason, fr->detail) ? OC_DIAG_SENSOR_FAILURE : OC_DIAG_RETRY;
        o.guidance = rejection_guidance(cfg, &o);
    } else {
        o.have_pattern = true;
        o.pattern = fr->flash.pattern;
        const bool same_def = ctx->ctrl_id == d->id && ctx->table_rev == d->table_rev &&
                              d->timing_status != OC_CTRL_TIMING_NONE &&
                              ctx->profile_digest == oc_ctrl_profile_digest(&d->profile);
        const struct oc_ctrl_code *c = nullptr;
        if (!same_def) {
            o.outcome = OC_DIAG_PROFILE_MISMATCH;
            o.guidance = OC_GUIDE_RETRY;
        } else if (oc_ctrl_lookup(d, &o.pattern, &c) != 0) {
            o.outcome = OC_DIAG_UNKNOWN_PATTERN;
            o.guidance = OC_GUIDE_RETRY_OR_MANUAL;
        } else {
            o.code_index = (int16_t)(c - d->codes);
            o.guidance = OC_GUIDE_NONE;
            const bool synthetic = d->doc_status == OC_CTRL_DOC_SYNTHETIC ||
                                   d->timing_status == OC_CTRL_TIMING_SYNTHETIC;
            if (synthetic || fr->origin != OC_ORIGIN_LIVE)
                o.outcome = OC_DIAG_TEST_MATCH;
            else if (d->doc_status == OC_CTRL_DOC_DOCUMENTED &&
                     d->timing_status == OC_CTRL_TIMING_VALIDATED && ctx->calibration_validated)
                o.outcome = OC_DIAG_DIAGNOSED;
            else
                o.outcome = OC_DIAG_UNVALIDATED_MATCH;
        }
    }
    *out = o;
    return 0;
}

int oc_diag_manual(const struct oc_ctrl_def *d, const char *code_id, uint64_t now_ns,
                   struct oc_diag_result *out)
{
    struct oc_pulse_cfg pc;
    oc_pulse_cfg_default(&pc);
    if (d == nullptr || code_id == nullptr || out == nullptr || oc_ctrl_check(d, &pc) != 0)
        return -EINVAL;
    struct oc_diag_result o;
    memset(&o, 0, sizeof o);
    o.method = OC_DIAG_MANUAL;
    o.origin = OC_ORIGIN_NONE;         /* no sensor took part */
    common_identity(&o, d);
    o.quality_age_ns = UINT64_MAX;
    o.t_entered_ns = now_ns;
    o.guidance = OC_GUIDE_NONE;
    const struct oc_ctrl_code *c = nullptr;
    if (oc_ctrl_lookup_id(d, code_id, &c) != 0) {
        o.outcome = OC_DIAG_MANUAL_UNKNOWN;
    } else if (d->doc_status == OC_CTRL_DOC_DOCUMENTED) {
        o.outcome = OC_DIAG_MANUAL_DOCUMENTED;
        o.code_index = (int16_t)(c - d->codes);
        o.have_pattern = true;
        o.pattern = c->pattern;
    } else {
        o.outcome = OC_DIAG_MANUAL_UNVERIFIED;   /* no text offered as documented */
    }
    *out = o;
    return 0;
}

const struct oc_ctrl_code *oc_diag_code(const struct oc_diag_result *r)
{
    if (r == nullptr || r->code_index < 0)
        return nullptr;
    const struct oc_ctrl_def *d = oc_ctrl_find(r->ctrl_id, r->table_rev);
    if (d == nullptr || (size_t)r->code_index >= d->n_codes || !r->have_pattern)
        return nullptr;
    /* the stored pattern must be the one this entry documents (a stored result
     * read back from disk is checked, never trusted by index alone) */
    const struct oc_ctrl_code *c = &d->codes[r->code_index];
    if (c->pattern.n_groups != r->pattern.n_groups)
        return nullptr;
    for (uint8_t g = 0; g < c->pattern.n_groups && g < OC_FLASH_MAX_GROUPS; g++)
        if (c->pattern.groups[g] != r->pattern.groups[g])
            return nullptr;
    return c;
}

bool oc_diag_is_diagnosis(const struct oc_diag_result *r)
{
    return r != nullptr && r->method == OC_DIAG_AUTO && r->outcome == OC_DIAG_DIAGNOSED;
}

const char *oc_diag_outcome_name(uint8_t o)
{
    static const char *const n[] = {"?", "DIAGNOSED", "TEST_MATCH", "UNVALIDATED_MATCH",
                                    "UNKNOWN_PATTERN", "RETRY", "SENSOR_FAILURE", "CANCELLED",
                                    "PROFILE_MISMATCH", "MANUAL_DOCUMENTED", "MANUAL_UNKNOWN",
                                    "MANUAL_UNVERIFIED"};
    static_assert(sizeof n / sizeof n[0] == OC_DIAG_OUTCOME_COUNT);
    return o < sizeof n / sizeof n[0] ? n[o] : "?";
}

const char *oc_diag_guidance_name(uint8_t g)
{
    static const char *const n[] = {"?", "NONE", "HOLD_STEADY", "OPTICAL_UNRELIABLE",
                                    "SENSOR_FAILURE", "RETRY", "RETRY_OR_MANUAL"};
    static_assert(sizeof n / sizeof n[0] == OC_GUIDE_COUNT);
    return g < sizeof n / sizeof n[0] ? n[g] : "?";
}
