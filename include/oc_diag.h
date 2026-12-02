#ifndef OC_DIAG_H
#define OC_DIAG_H

/* oc_diag: diagnostic decision for one capture or one manual entry (S7.1, #35).
 *
 * STATUS: [REVIEW]. Pure and deterministic; no I/O, clock or allocation. The
 * result is an in-memory record; its storage format is S7.2 (pending Kacper's
 * review of emitter values, record kind and payload).
 *
 * ---- Automatic (oc_diag_from_fusion) ----
 * Input: a TERMINAL oc_fusion result, the capture context the hub recorded
 * when the attempt began (controller id, table revision, digest of the
 * timing profile actually used, whether the device's optical/position
 * calibration is validated), and the controller definition used for lookup.
 * Outcome, first match wins:
 *   CANCELLED          fusion CANCELLED
 *   SENSOR_FAILURE     fusion REJECTED because a source was lost or silent,
 *                      or the distance sensor reported a fault/unavailable
 *   RETRY              any other fusion rejection (reason/detail kept)
 *   PROFILE_MISMATCH   ACCEPTED, but the definition differs from the one the
 *                      capture used (id, table_rev or profile digest), or the
 *                      definition has no capture profile (timing NONE)
 *   UNKNOWN_PATTERN    ACCEPTED, no exact table match (any provenance)
 *   DIAGNOSED          exact match AND origin LIVE AND doc DOCUMENTED AND
 *                      timing VALIDATED AND calibration validated
 *   TEST_MATCH         exact match with a SYNTHETIC definition (doc or timing)
 *                      or non-LIVE input: never a diagnosis
 *   UNVALIDATED_MATCH  exact match, LIVE, real definition, but documentation,
 *                      timing or calibration not yet validated: never a
 *                      diagnosis
 * Unknown, cancelled, failed and rejected captures keep their own outcome
 * whatever their provenance. Only DIAGNOSED may be presented as a diagnosis.
 *
 * ---- Manual (oc_diag_manual) ----
 * A code typed by the user. No sensor took part: method MANUAL, origin NONE,
 * no fusion data. Outcome MANUAL_DOCUMENTED (with the documented text) only
 * for a DOCUMENTED definition; MANUAL_UNKNOWN if the code is not in the
 * table; MANUAL_UNVERIFIED for a PROPOSED or SYNTHETIC definition (no text
 * is offered as documented). Manual results never claim sensor validation.
 *
 * ---- Guidance (#51) ----
 * One guidance value per result. Optical-quality advice is given only from a
 * snapshot no older than guidance_quality_max_age_ns; low contrast or
 * saturation is reported as "optical signal unreliable; shield LED or
 * reposition", never as "too much ambient light". */

#include <stdbool.h>
#include <stdint.h>

#include "oc_ctrl.h"
#include "oc_fusion.h"

enum oc_diag_method : uint8_t { OC_DIAG_AUTO = 1, OC_DIAG_MANUAL = 2 };

enum oc_diag_outcome : uint8_t {
    OC_DIAG_DIAGNOSED = 1,
    OC_DIAG_TEST_MATCH,
    OC_DIAG_UNVALIDATED_MATCH,
    OC_DIAG_UNKNOWN_PATTERN,
    OC_DIAG_RETRY,
    OC_DIAG_SENSOR_FAILURE,
    OC_DIAG_CANCELLED,
    OC_DIAG_PROFILE_MISMATCH,
    OC_DIAG_MANUAL_DOCUMENTED,
    OC_DIAG_MANUAL_UNKNOWN,
    OC_DIAG_MANUAL_UNVERIFIED,
    OC_DIAG_OUTCOME_COUNT
};

enum oc_diag_guidance : uint8_t {
    OC_GUIDE_NONE = 1,               /* nothing to advise */
    OC_GUIDE_HOLD_STEADY,            /* hold steady / reposition the sensor over the LED */
    OC_GUIDE_OPTICAL_UNRELIABLE,     /* optical signal unreliable; shield LED or reposition */
    OC_GUIDE_SENSOR_FAILURE,         /* a sensor failed; automatic reading unavailable */
    OC_GUIDE_RETRY,                  /* try again */
    OC_GUIDE_RETRY_OR_MANUAL,        /* pattern not recognised: retry or enter the code */
    OC_GUIDE_COUNT
};

/* Recorded by the caller when the attempt BEGINS (S7.2 hub). */
struct oc_diag_capture_ctx {
    uint16_t ctrl_id, table_rev;
    uint32_t profile_digest;        /* oc_ctrl_profile_digest of the profile in use */
    bool calibration_validated;     /* device optical/position thresholds validated
                                     * on hardware (all [MEASURE] today: false) */
    uint64_t session_id;
    uint32_t hub_instance;
};

struct oc_diag_cfg {
    struct oc_pulse_cfg pulse;              /* the capture's pulse configuration, used to
                                             * check the definition (default: oc_pulse_cfg_default) */
    uint64_t guidance_quality_max_age_ns;   /* 1 s [REVIEW] */
};

struct oc_diag_result {
    uint8_t method;                 /* enum oc_diag_method */
    uint8_t outcome;                /* enum oc_diag_outcome */
    uint8_t guidance;               /* enum oc_diag_guidance */
    uint8_t origin;                 /* AUTO: fusion origin; MANUAL: OC_ORIGIN_NONE */
    /* controller identity (both methods) */
    uint16_t ctrl_id, table_rev;
    uint8_t doc_status, timing_status;
    uint32_t profile_digest;        /* AUTO: the capture's; MANUAL: 0 */
    bool calibration_validated;
    /* code */
    bool have_pattern;
    struct oc_flash_pattern pattern;
    int16_t code_index;             /* index into the definition's table, -1 if none */
    /* capture identity and evidence (AUTO only; zero for MANUAL) */
    uint64_t session_id;
    uint32_t hub_instance, attempt;
    struct oc_fusion_key light, distance;
    uint8_t fusion_state, fusion_reason, fusion_detail, flash_reason;
    struct oc_pulse_quality quality;
    uint64_t quality_age_ns;        /* UINT64_MAX if no sample */
    uint8_t position_state;
    int32_t dist_min_mm, dist_max_mm;
    uint32_t dist_covering;
    uint64_t dist_max_spacing_ns;
    uint64_t t_request_ns, t_capture_ns, t_candidate_ns, t_decided_ns;
    uint64_t t_entered_ns;          /* MANUAL: caller time of entry */
};

void oc_diag_cfg_default(struct oc_diag_cfg *c);

/* -EINVAL (out unchanged) for NULL, a non-terminal fusion result, or a
 * definition that fails oc_ctrl_check. */
int oc_diag_from_fusion(const struct oc_diag_cfg *cfg, const struct oc_fusion_result *fr,
                        const struct oc_diag_capture_ctx *ctx, const struct oc_ctrl_def *d,
                        struct oc_diag_result *out);

/* -EINVAL (out unchanged) for NULL or an invalid definition. */
int oc_diag_manual(const struct oc_ctrl_def *d, const char *code_id, uint64_t now_ns,
                   struct oc_diag_result *out);

/* The code entry for a result, resolved against the registry by its own
 * (ctrl_id, table_rev) and checked against the stored pattern; NULL if none,
 * if that revision is unknown, or if the pattern differs. Never resolves
 * against another revision. */
const struct oc_ctrl_code *oc_diag_code(const struct oc_diag_result *r);

/* True only for DIAGNOSED (the single outcome that may be shown as a diagnosis). */
bool oc_diag_is_diagnosis(const struct oc_diag_result *r);

const char *oc_diag_outcome_name(uint8_t o);
const char *oc_diag_guidance_name(uint8_t g);

#endif
