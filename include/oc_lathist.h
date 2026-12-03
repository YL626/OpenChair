#ifndef OC_LATHIST_H
#define OC_LATHIST_H
/* oc_lathist: bounded-memory latency histogram (S10.3, #39; evaluation
 * instrumentation, not a graded mechanism by itself).
 *
 * ---- Resolution ----
 * Values are microseconds (nanosecond inputs are truncated to whole us).
 * Buckets 0..7 hold the values 0..7 exactly. Above that, every power-of-two
 * range [2^e, 2^(e+1)) for e = 3 .. OC_LATHIST_MAX_EXP-1 is split into
 * 2^OC_LATHIST_SUB_BITS = 8 equal sub-buckets, so a bucket is at most 1/8 =
 * 12.5 % as wide as its lower bound (values up to 15 us are exact). With
 * OC_LATHIST_MAX_EXP = 27 the binned range is 0 .. 2^27-1 us (about 134 s) in
 * OC_LATHIST_BUCKETS = 200 buckets of 64-bit counts (1.6 KiB, fixed).
 *
 * ---- Out-of-range values ----
 *  over  a value >= 2^OC_LATHIST_MAX_EXP us: counted, not binned; it ranks
 *        above every binned value. max_us stays exact.
 *  neg   a receive time earlier than the generation time (impossible on one
 *        CLOCK_MONOTONIC unless a stamp is wrong): counted, not binned, and
 *        excluded from percentiles and from min/max.
 *
 * ---- Percentiles ----
 * Nearest rank over the n - neg ranked observations: the q-quantile is the
 * smallest recorded value v with at least ceil(q * N) observations <= v. The
 * histogram returns the UPPER bound of the bucket holding that rank, clamped
 * to max_us. The result is never below the exact nearest-rank value and at
 * most 12.5 % (or 1 us below 16 us) above it: a conservative bound against
 * "p99 <= X" targets. If the rank falls among the overflow values the query
 * reports -ERANGE (the quantile is at least 2^OC_LATHIST_MAX_EXP us).
 *
 * Histograms with the same layout merge exactly by adding counts; the sparse
 * text form ("idx:count,...") exists for that (evaluation tools merge
 * interval histograms of one experiment phase).
 *
 * Not thread-safe; owned by one caller. No allocation. */
#include <stddef.h>
#include <stdint.h>

#define OC_LATHIST_SUB_BITS 3u
#define OC_LATHIST_SUB (1u << OC_LATHIST_SUB_BITS)
#define OC_LATHIST_MAX_EXP 27u
#define OC_LATHIST_BUCKETS (OC_LATHIST_SUB + (OC_LATHIST_MAX_EXP - OC_LATHIST_SUB_BITS) * OC_LATHIST_SUB)
#define OC_LATHIST_LIMIT_US (1ull << OC_LATHIST_MAX_EXP)   /* first overflow value */

struct oc_lathist {
    uint64_t count[OC_LATHIST_BUCKETS];
    uint64_t n;          /* every observation, incl. over and neg */
    uint64_t over;       /* >= OC_LATHIST_LIMIT_US, not binned */
    uint64_t neg;        /* receive before generation, not binned */
    uint64_t min_us;     /* over non-negative observations; valid if n > neg */
    uint64_t max_us;
    uint64_t sum_us;     /* saturating */
};

void oc_lathist_reset(struct oc_lathist *h);

/* Bucket index of a value in us (OC_LATHIST_BUCKETS for an overflow value). */
unsigned oc_lathist_bucket(uint64_t us);

/* Inclusive bounds of bucket idx (< OC_LATHIST_BUCKETS). */
uint64_t oc_lathist_bucket_lo(unsigned idx);
uint64_t oc_lathist_bucket_hi(unsigned idx);

void oc_lathist_add_us(struct oc_lathist *h, uint64_t us);
/* One sample-to-receiver latency: rx_ns - gen_ns (both CLOCK_MONOTONIC). */
void oc_lathist_add_ns(struct oc_lathist *h, uint64_t gen_ns, uint64_t rx_ns);

/* The num/den quantile (0 < num <= den) as described above.
 * Returns 0 and *out_us, -ENODATA if nothing is ranked, -ERANGE if the rank
 * is an overflow value, -EINVAL for bad arguments (incl. den > 1000000). */
int oc_lathist_quantile_us(const struct oc_lathist *h, uint64_t num, uint64_t den, uint64_t *out_us);

/* Writes nonzero buckets from index *pos on as "idx:count" separated by ','
 * into buf (always NUL-terminated if cap > 0), stopping before an entry that
 * would not fit. Advances *pos past what was written (OC_LATHIST_BUCKETS when
 * done). Returns the number of entries written, or -EINVAL (bad arguments, or
 * cap too small for even one entry while entries remain). */
int oc_lathist_format_sparse(const struct oc_lathist *h, unsigned *pos, char *buf, size_t cap);

#endif
