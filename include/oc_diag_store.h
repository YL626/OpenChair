#ifndef OC_DIAG_STORE_H
#define OC_DIAG_STORE_H

/* oc_diag_store: persist diagnostic results through oc_store and read them
 * back (S7.2, #35). Uses only the public oc_store API on a store the caller
 * already owns (the hub, single writer); it never opens a store itself, so no
 * second concurrent opener exists.
 *
 * Append: one OC_REC_RESULT record in OC_STREAM_EVIDENCE with
 * OC_STORE_FORCE_SYNC, so 0 means durable. Any error means the result is NOT
 * saved; the caller must still show it, marked unsaved. Nothing is retried.
 *
 * History: oc_store_read over the evidence stream (written records only;
 * buffered ones are invisible). RESULT records that fail decode or the
 * provenance cross-check are counted as invalid and never returned; other
 * record types are skipped. The newest `cap` valid results are kept in a
 * caller-provided array (bounded memory) and returned newest first. Reading
 * scans the whole evidence stream (bounded by its 64 MiB cap); it is meant for
 * a history view, not for every sample. */

#include <stddef.h>
#include <stdint.h>

#include "oc_diag_fmt.h"
#include "oc_store.h"

#define OC_DIAG_HIST_MAX 64u

struct oc_diag_hist_entry {
    uint64_t store_seq;               /* evidence record seq */
    struct oc_prov prov;
    struct oc_diag_result result;
};

struct oc_diag_hist {
    size_t n;                         /* entries filled, newest first */
    uint64_t records_seen;            /* evidence records visited */
    uint64_t results_valid;           /* valid RESULT records (may exceed n) */
    uint64_t results_invalid;         /* RESULT records rejected by decode / provenance */
};

/* 0 (durable; *seq_out set if non-NULL), -EINVAL for NULL or an unencodable
 * result, or the oc_store error. */
int oc_diag_append(struct oc_store *st, const struct oc_diag_result *r, uint64_t *seq_out);

/* Fills out[0..cap) newest first; cap 1..OC_DIAG_HIST_MAX. 0 or a negative
 * errno (-EINVAL for bad arguments, else the oc_store_read error). */
int oc_diag_history(struct oc_store *st, struct oc_diag_hist_entry *out, size_t cap,
                    struct oc_diag_hist *info);

#endif
