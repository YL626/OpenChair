#ifndef OC_EMITTER_H
#define OC_EMITTER_H

/* oc_prov.emitter values (oc_store.h, struct oc_prov): which process or module
 * produced a stored record. One table, so two record formats can never reuse a
 * number. The numbers are part of the on-disk format and never change:
 *
 *   1  OC_EMIT_LIGHT_READER     sensor-sample records, source LIGHT    (oc_capture_fmt.h)
 *   2  OC_EMIT_DISTANCE_READER  sensor-sample records, source DISTANCE (oc_capture_fmt.h)
 *   3  OC_EMIT_HUB_DIAG         automatic diagnostic result            (oc_diag_fmt.h)
 *   4  OC_EMIT_MANUAL_ENTRY     manual diagnostic entry                (oc_diag_fmt.h)
 *
 * Values 1-2 come from the capture format (S5); 3-4 from the diagnostic-result
 * format v1 (S7.2), approved by Kacper in his PR #61 review. Which
 * provenance kind and origin go with each emitter is specified, and checked on
 * decode, by the format that uses it. Centralized at Stage 2B (no value
 * changed); depends on nothing, so any format header may include it. */

#include <stdint.h>

enum oc_emitter : uint8_t {
    OC_EMIT_LIGHT_READER = 1,
    OC_EMIT_DISTANCE_READER = 2,
    OC_EMIT_HUB_DIAG = 3,
    OC_EMIT_MANUAL_ENTRY = 4
};

#endif
