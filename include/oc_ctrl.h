#ifndef OC_CTRL_H
#define OC_CTRL_H

/* oc_ctrl: compiled-in controller definitions for flash-code lookup (S7.1, #35).
 *
 * STATUS: [REVIEW]. No definition in this registry permits an automatic LIVE
 * diagnosis: none is both DOCUMENTED and timing-VALIDATED (pinned by a test).
 *
 * A definition binds, under one (id, table_rev):
 *   - the source documentation (manufacturer, models, document, revision,
 *     where it came from) and its review status (doc_status);
 *   - the optical timing profile used to CAPTURE the pattern, with its own
 *     status (timing_status) and evidence reference. Documentation and timing
 *     are verified separately: a documented code table alone never enables
 *     automatic diagnosis, and a profile is never invented. If the
 *     documentation states no timing, the profile stays all zero (NONE) until
 *     it is measured on real hardware with known ground truth;
 *   - the code table: count patterns mapped to the documented code identifier
 *     and the documented text, with a page citation. Where one visible flash
 *     code covers several underlying faults, the entry is a CATEGORY and its
 *     text is the documented category only; no sub-code is guessed.
 * No repair advice, causes or meanings beyond the cited text are stored.
 *
 * Revisions are immutable: if a table changes, a new table_rev is added and
 * the old one stays in the registry, so a stored (id, table_rev) always
 * resolves to the meaning it was recorded with.
 *
 * Pure: no I/O, no allocation, no globals except the const registry. */

#include <stddef.h>
#include <stdint.h>

#include "oc_flash.h"

enum oc_ctrl_doc_status : uint8_t {
    OC_CTRL_DOC_SYNTHETIC = 1,   /* test fixture; no real controller */
    OC_CTRL_DOC_PROPOSED = 2,    /* transcribed from a cited source, awaiting team
                                  * review against the original document */
    OC_CTRL_DOC_DOCUMENTED = 3   /* transcription reviewed and approved by the team */
};

enum oc_ctrl_timing_status : uint8_t {
    OC_CTRL_TIMING_NONE = 1,      /* no profile: cannot be used to capture */
    OC_CTRL_TIMING_SYNTHETIC = 2, /* synthetic test profile; SIMULATED use only */
    OC_CTRL_TIMING_PROVISIONAL = 3, /* measured or documented, not yet validated */
    OC_CTRL_TIMING_VALIDATED = 4  /* validated on real hardware with ground truth */
};

enum oc_ctrl_code_kind : uint8_t {
    OC_CTRL_CODE_SPECIFIC = 1,   /* the visible pattern identifies one documented fault */
    OC_CTRL_CODE_CATEGORY = 2    /* the pattern names a documented category only */
};

struct oc_ctrl_source {
    const char *manufacturer;
    const char *models;          /* exact model / module applicability as documented */
    const char *document;        /* title */
    const char *revision;        /* issue / date */
    const char *origin_ref;      /* URL or physical copy, retrieval date, checksum */
    const char *led;             /* which indicator shows the code */
};

struct oc_ctrl_code {
    struct oc_flash_pattern pattern;
    uint8_t kind;                /* enum oc_ctrl_code_kind */
    const char *code_id;         /* the documented identifier, e.g. "3" */
    const char *text;            /* documented text only (category or meaning) */
    const char *note;            /* documented note, or NULL */
    const char *cite;            /* page / table reference; NULL only for SYNTHETIC */
};

struct oc_ctrl_def {
    uint16_t id;                 /* nonzero */
    uint16_t table_rev;          /* nonzero; immutable once released */
    const char *name;
    uint8_t doc_status;          /* enum oc_ctrl_doc_status */
    uint8_t timing_status;       /* enum oc_ctrl_timing_status */
    struct oc_ctrl_source src;
    struct oc_flash_profile profile;   /* all zero when timing_status is NONE */
    const char *timing_evidence; /* required for PROVISIONAL and VALIDATED */
    const struct oc_ctrl_code *codes;
    size_t n_codes;
};

#define OC_CTRL_ID_SHARK 1u          /* proposed, not approved (see docs/controllers/shark.md) */
#define OC_CTRL_ID_SYNTHETIC_TEST 0xF001u

/* The compiled-in registry: *n receives the number of definitions. */
const struct oc_ctrl_def *oc_ctrl_registry(size_t *n);

/* Exact (id, table_rev) or NULL. */
const struct oc_ctrl_def *oc_ctrl_find(uint16_t id, uint16_t table_rev);

/* 0 or -EINVAL. Checks: nonzero id/rev, known statuses, non-empty name;
 * non-SYNTHETIC documentation has every source field and a citation per code;
 * codes have valid, unique patterns, an identifier and text, a known kind;
 * timing NONE has an all-zero profile; any other timing status has a profile
 * that passes oc_flash_cfg_check with `pulse` (the capture's pulse
 * configuration) and admits every code pattern; PROVISIONAL and VALIDATED
 * name their evidence; SYNTHETIC timing only with SYNTHETIC documentation. */
int oc_ctrl_check(const struct oc_ctrl_def *d, const struct oc_pulse_cfg *pulse);

/* Exact pattern match: 0 and *out, or -ENOENT (unknown), -EINVAL (NULL). */
int oc_ctrl_lookup(const struct oc_ctrl_def *d, const struct oc_flash_pattern *p,
                   const struct oc_ctrl_code **out);

/* Exact code identifier match (manual entry): 0, -ENOENT or -EINVAL. */
int oc_ctrl_lookup_id(const struct oc_ctrl_def *d, const char *code_id,
                      const struct oc_ctrl_code **out);

/* Deterministic 32-bit FNV-1a digest of the profile's fields in a fixed
 * little-endian byte order; binds a capture to the exact profile it used. */
uint32_t oc_ctrl_profile_digest(const struct oc_flash_profile *p);

const char *oc_ctrl_doc_status_name(uint8_t s);
const char *oc_ctrl_timing_status_name(uint8_t s);

#endif
