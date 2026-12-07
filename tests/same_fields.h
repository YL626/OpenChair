/* Field-by-field value equality for test assertions (Stage 2A A5).
 *
 * Why: these structs contain padding, whose bytes are unspecified. Two
 * separately produced objects with equal fields can differ there, so memcmp
 * over the whole struct may pass on one compiler/architecture and fail on
 * another (it did for oc_sample on the Pi, PR #58). Use these comparators
 * whenever two INDEPENDENTLY PRODUCED values must be equal. An "output left
 * untouched" check is different: it compares an object with a byte snapshot
 * of itself taken with memcpy, and memcmp is right there.
 *
 * Arrays of integer elements have no padding and are compared with memcmp.
 * When a field is added to one of these structs, add it here too. Test-only;
 * not part of openchair. */
#ifndef OC_TEST_SAME_FIELDS_H
#define OC_TEST_SAME_FIELDS_H

#include <stdbool.h>
#include <string.h>

#include "oc_diag.h"
#include "oc_flash.h"
#include "oc_fusion.h"
#include "oc_position.h"
#include "oc_pulse.h"

static inline bool same_flash_pattern(const struct oc_flash_pattern *a, const struct oc_flash_pattern *b)
{
    return a->n_groups == b->n_groups && memcmp(a->groups, b->groups, sizeof a->groups) == 0;
}

static inline bool same_optic_key(const struct oc_optic_key *a, const struct oc_optic_key *b)
{
    return a->session_id == b->session_id && a->instance == b->instance && a->origin == b->origin;
}

static inline bool same_flash_range(const struct oc_flash_range *a, const struct oc_flash_range *b)
{
    return a->lo == b->lo && a->hi == b->hi;
}

static inline bool same_pulse_quality(const struct oc_pulse_quality *a, const struct oc_pulse_quality *b)
{
    return a->flags == b->flags && a->state == b->state && a->level == b->level &&
           a->last_brk == b->last_brk && a->origin == b->origin && a->last_t_ns == b->last_t_ns &&
           a->baseline == b->baseline && a->envelope_hi == b->envelope_hi &&
           a->contrast == b->contrast && a->noise == b->noise && a->last_value == b->last_value;
}

static inline bool same_flash_result(const struct oc_flash_result *a, const struct oc_flash_result *b)
{
    return a->verdict == b->verdict && a->reason == b->reason && a->brk == b->brk &&
           a->last_anomaly == b->last_anomaly && a->key_bound == b->key_bound &&
           same_optic_key(&a->key, &b->key) && same_flash_pattern(&a->pattern, &b->pattern) &&
           same_flash_pattern(&a->conflict, &b->conflict) && a->cycles_agreed == b->cycles_agreed &&
           a->cycles_complete == b->cycles_complete && a->pulses_seen == b->pulses_seen &&
           memcmp(a->anomalies, b->anomalies, sizeof a->anomalies) == 0 &&
           a->t_start_ns == b->t_start_ns && a->t_verdict_ns == b->t_verdict_ns &&
           a->t_first_cycle_ns == b->t_first_cycle_ns && same_flash_range(&a->on, &b->on) &&
           same_flash_range(&a->gap, &b->gap) && same_flash_range(&a->group_gap, &b->group_gap) &&
           same_flash_range(&a->cycle_gap, &b->cycle_gap) &&
           same_pulse_quality(&a->quality, &b->quality) && a->quality_age_ns == b->quality_age_ns;
}

static inline bool same_flash_profile(const struct oc_flash_profile *a, const struct oc_flash_profile *b)
{
    return a->on_min_ns == b->on_min_ns && a->on_max_ns == b->on_max_ns &&
           a->gap_min_ns == b->gap_min_ns && a->gap_max_ns == b->gap_max_ns &&
           a->group_gap_min_ns == b->group_gap_min_ns && a->group_gap_max_ns == b->group_gap_max_ns &&
           a->cycle_gap_min_ns == b->cycle_gap_min_ns && a->cycle_gap_max_ns == b->cycle_gap_max_ns &&
           a->max_groups == b->max_groups && a->max_flashes == b->max_flashes;
}

static inline bool same_position_verdict(const struct oc_position_verdict *a,
                                         const struct oc_position_verdict *b)
{
    return a->state == b->state && a->origin == b->origin && a->last_status == b->last_status &&
           a->range_error == b->range_error && a->input_rejected == b->input_rejected &&
           a->n == b->n && a->median_mm == b->median_mm && a->spread_mm == b->spread_mm &&
           a->age_ns == b->age_ns;
}

static inline bool same_fusion_key(const struct oc_fusion_key *a, const struct oc_fusion_key *b)
{
    return a->valid == b->valid && a->session_id == b->session_id && a->instance == b->instance &&
           a->generation == b->generation && a->origin == b->origin;
}

static inline bool same_fusion_result(const struct oc_fusion_result *a, const struct oc_fusion_result *b)
{
    return a->state == b->state && a->reason == b->reason && a->detail == b->detail &&
           a->origin == b->origin && a->attempt == b->attempt && a->t_request_ns == b->t_request_ns &&
           a->t_capture_ns == b->t_capture_ns && a->t_anchor_ns == b->t_anchor_ns &&
           a->t_candidate_ns == b->t_candidate_ns && a->t_close_ns == b->t_close_ns &&
           a->t_decided_ns == b->t_decided_ns && same_fusion_key(&a->light, &b->light) &&
           same_fusion_key(&a->distance, &b->distance) && a->dist_covering == b->dist_covering &&
           a->dist_max_spacing_ns == b->dist_max_spacing_ns && a->dist_min_mm == b->dist_min_mm &&
           a->dist_max_mm == b->dist_max_mm && same_position_verdict(&a->position, &b->position) &&
           same_flash_result(&a->flash, &b->flash);
}

static inline bool same_diag_result(const struct oc_diag_result *a, const struct oc_diag_result *b)
{
    return a->method == b->method && a->outcome == b->outcome && a->guidance == b->guidance &&
           a->origin == b->origin && a->ctrl_id == b->ctrl_id && a->table_rev == b->table_rev &&
           a->doc_status == b->doc_status && a->timing_status == b->timing_status &&
           a->profile_digest == b->profile_digest &&
           a->calibration_validated == b->calibration_validated &&
           a->have_pattern == b->have_pattern && same_flash_pattern(&a->pattern, &b->pattern) &&
           a->code_index == b->code_index && a->session_id == b->session_id &&
           a->hub_instance == b->hub_instance && a->attempt == b->attempt &&
           same_fusion_key(&a->light, &b->light) && same_fusion_key(&a->distance, &b->distance) &&
           a->fusion_state == b->fusion_state && a->fusion_reason == b->fusion_reason &&
           a->fusion_detail == b->fusion_detail && a->flash_reason == b->flash_reason &&
           same_pulse_quality(&a->quality, &b->quality) && a->quality_age_ns == b->quality_age_ns &&
           a->position_state == b->position_state && a->dist_min_mm == b->dist_min_mm &&
           a->dist_max_mm == b->dist_max_mm && a->dist_covering == b->dist_covering &&
           a->dist_max_spacing_ns == b->dist_max_spacing_ns && a->t_request_ns == b->t_request_ns &&
           a->t_capture_ns == b->t_capture_ns && a->t_candidate_ns == b->t_candidate_ns &&
           a->t_decided_ns == b->t_decided_ns && a->t_entered_ns == b->t_entered_ns;
}

#endif
