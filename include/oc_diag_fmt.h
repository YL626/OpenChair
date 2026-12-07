#ifndef OC_DIAG_FMT_H
#define OC_DIAG_FMT_H

/* oc_diag_fmt: on-disk payload of one diagnostic result (S7.2, #35).
 *
 * STATUS: APPROVED (format v1). Kacper, the oc_store owner, approved the
 * emitter values, the record kind used for manual entry and this payload
 * layout in his PR #61 review (IMPLEMENTATION_NOTES section 38). They use
 * only existing oc_store features: one
 * OC_REC_RESULT record in OC_STREAM_EVIDENCE, appended with
 * OC_STORE_FORCE_SYNC (DESIGN.md section 4: results force a sync).
 *
 * Provenance (struct oc_prov) per method:
 *   AUTO    kind DERIVED, origin = the capture's origin (LIVE / SIMULATED /
 *           REPLAYED / MIXED), emitter OC_EMIT_HUB_DIAG
 *   MANUAL  kind SYSTEM, origin NONE (no sensor took part), emitter
 *           OC_EMIT_MANUAL_ENTRY
 *   both    session_id = the supervisor session, instance = the hub's own
 *           instance, flags 0
 * The payload repeats method and origin; decode cross-checks them against
 * the provenance, so a manual entry can never read as a sensor result.
 *
 * Payload v1: OC_DIAG_FMT_SIZE bytes, little-endian, written and read with
 * explicit shifts (never a struct copy); every reserved byte is 0.
 *   0   u8  fmt (1)              1   u8  method        2  u8 outcome
 *   3   u8  guidance             4   u8  origin        5  u8 doc_status
 *   6   u8  timing_status        7   u8  flags (bit0 calibration_validated,
 *                                                       bit1 have_pattern)
 *   8   u16 ctrl_id              10  u16 table_rev     12 u32 profile_digest
 *   16  i16 code_index (-1 none) 18  u8  n_groups      19 u8[8] groups
 *   27  u8  fusion_state         28  u8  fusion_reason 29 u8 fusion_detail
 *   30  u8  flash_reason         31  u8  position_state
 *   32  u64 session_id           40  u32 hub_instance  44 u32 attempt
 *   48  light key (20 B)         68  distance key (20 B):
 *         +0 u64 session, +8 u32 instance, +12 u32 generation,
 *         +16 u8 origin, +17 u8 valid, +18 u16 reserved
 *   88  quality (36 B): +0 u32 flags, +4 u8 state, +5 u8 level, +6 u8 last_brk,
 *         +7 u8 origin, +8 u64 last_t_ns, +16 i32 baseline, +20 i32 envelope_hi,
 *         +24 i32 contrast, +28 i32 noise, +32 i32 last_value
 *   124 u64 quality_age_ns       132 i32 dist_min_mm   136 i32 dist_max_mm
 *   140 u32 dist_covering        144 u64 dist_max_spacing_ns
 *   152 u64 t_request_ns  160 u64 t_capture_ns  168 u64 t_candidate_ns
 *   176 u64 t_decided_ns  184 u64 t_entered_ns
 *
 * The code is stored as (ctrl_id, table_rev, code_index, pattern), never as
 * text: the meaning is resolved later against exactly that table revision
 * (oc_diag_code), so a stored result cannot silently acquire another table's
 * meaning. Times are CLOCK_MONOTONIC; wall time is untrusted (DESIGN.md). */

#include <stddef.h>
#include <stdint.h>

#include "oc_diag.h"
#include "oc_emitter.h"
#include "oc_store.h"

#define OC_DIAG_FMT_VERSION 1u
#define OC_DIAG_FMT_SIZE 192u

/* oc_prov.emitter values OC_EMIT_HUB_DIAG (3) and OC_EMIT_MANUAL_ENTRY (4),
 * defined with every other emitter in oc_emitter.h (distinct from the sensor
 * readers' 1 and 2). */

/* Provenance for r. -EINVAL for NULL or an unknown method. */
int oc_diag_prov(const struct oc_diag_result *r, struct oc_prov *out);

/* Encodes r into out[0..OC_DIAG_FMT_SIZE). -EINVAL for NULL or a result that
 * would not decode (unknown enums, inconsistent pattern), -ENOSPC if cap is
 * too small. Returns the size on success. */
int oc_diag_encode(const struct oc_diag_result *r, uint8_t *out, size_t cap);

/* Decodes and validates one payload and cross-checks it with its provenance
 * (prov may be NULL to skip that check). -EMSGSIZE wrong length,
 * -EPROTONOSUPPORT unknown fmt, -EBADMSG anything malformed; out unchanged
 * on error. */
int oc_diag_decode(const void *payload, size_t len, const struct oc_prov *prov,
                   struct oc_diag_result *out);

#endif
