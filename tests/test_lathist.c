/* test_lathist: oc_lathist layout, percentile bound, out-of-range values and
 * the sparse text form used by the evaluation tools (S10.3, #39). */
#include "test_util.h"

#include "oc_lathist.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

/* exact nearest rank: smallest v with at least ceil(q*N) values <= v */
static uint64_t exact_rank(const uint64_t *sorted, size_t n, uint64_t num, uint64_t den)
{
    const uint64_t rank = (num * n + den - 1) / den;
    return sorted[rank - 1];
}

static void test_layout(void)
{
    CHECK(OC_LATHIST_BUCKETS == 200);
    for (uint64_t v = 0; v < 16; v++) {                        /* exact below 16 us */
        const unsigned b = oc_lathist_bucket(v);
        CHECK(oc_lathist_bucket_lo(b) == v && oc_lathist_bucket_hi(b) == v);
    }
    CHECK(oc_lathist_bucket(16) == oc_lathist_bucket(17));
    CHECK(oc_lathist_bucket(17) != oc_lathist_bucket(18));
    CHECK(oc_lathist_bucket_lo(0) == 0);
    for (unsigned i = 0; i < OC_LATHIST_BUCKETS; i++) {
        const uint64_t lo = oc_lathist_bucket_lo(i), hi = oc_lathist_bucket_hi(i);
        CHECK(lo <= hi);
        CHECK(oc_lathist_bucket(lo) == i && oc_lathist_bucket(hi) == i);
        if (i + 1 < OC_LATHIST_BUCKETS)
            CHECK(oc_lathist_bucket_lo(i + 1) == hi + 1);     /* contiguous, no gaps */
        if (lo >= 16)
            CHECK((hi - lo + 1) * 8 <= lo);                   /* width <= 12.5 % of lo */
    }
    CHECK(oc_lathist_bucket_hi(OC_LATHIST_BUCKETS - 1) == OC_LATHIST_LIMIT_US - 1);
    CHECK(oc_lathist_bucket(OC_LATHIST_LIMIT_US - 1) == OC_LATHIST_BUCKETS - 1);
    CHECK(oc_lathist_bucket(OC_LATHIST_LIMIT_US) == OC_LATHIST_BUCKETS);
    CHECK(oc_lathist_bucket(UINT64_MAX) == OC_LATHIST_BUCKETS);
}

static void test_quantile_bound_against_exact(void)
{
    enum { N = 20000 };
    static uint64_t v[N];
    struct oc_lathist h;
    oc_lathist_reset(&h);
    uint64_t x = 12345;
    for (size_t i = 0; i < N; i++) {
        x = x * 6364136223846793005ull + 1442695040888963407ull;   /* deterministic LCG */
        const unsigned shift = (unsigned)(x >> 60);                 /* 0..15: spread over octaves */
        v[i] = (x >> 20) % (1ull << (shift + 4));
        oc_lathist_add_us(&h, v[i]);
    }
    qsort(v, N, sizeof v[0], cmp_u64);
    CHECK(h.n == N && h.min_us == v[0] && h.max_us == v[N - 1]);
    static const uint64_t q[][2] = {{1, 100}, {50, 100}, {95, 100}, {99, 100}, {999, 1000}, {1, 1}};
    for (size_t k = 0; k < sizeof q / sizeof q[0]; k++) {
        uint64_t got = 0;
        CHECK(oc_lathist_quantile_us(&h, q[k][0], q[k][1], &got) == 0);
        const uint64_t ex = exact_rank(v, N, q[k][0], q[k][1]);
        CHECK(got >= ex);                                   /* never optimistic */
        CHECK(ex < 16 ? got == ex : got - ex <= ex / 8);     /* at most one bucket width */
    }
    uint64_t p100 = 0;
    CHECK(oc_lathist_quantile_us(&h, 1, 1, &p100) == 0 && p100 == v[N - 1]);  /* clamped to max */
}

static void test_small_exact_cases(void)
{
    struct oc_lathist h;
    oc_lathist_reset(&h);
    for (uint64_t i = 1; i <= 10; i++)
        oc_lathist_add_us(&h, i);                            /* 1..10, all exact buckets */
    uint64_t r = 0;
    CHECK(oc_lathist_quantile_us(&h, 50, 100, &r) == 0 && r == 5);
    CHECK(oc_lathist_quantile_us(&h, 95, 100, &r) == 0 && r == 10);   /* ceil(9.5) = 10th */
    CHECK(oc_lathist_quantile_us(&h, 1, 10, &r) == 0 && r == 1);
    CHECK(oc_lathist_quantile_us(&h, 11, 100, &r) == 0 && r == 2);    /* ceil(1.1) = 2nd */
    CHECK(h.sum_us == 55);
}

static void test_neg_over_empty_args(void)
{
    struct oc_lathist h;
    oc_lathist_reset(&h);
    uint64_t r = 7;
    CHECK(oc_lathist_quantile_us(&h, 1, 2, &r) == -ENODATA && r == 7);
    oc_lathist_add_ns(&h, 5000, 1000);                       /* receive before generation */
    CHECK(h.n == 1 && h.neg == 1 && h.max_us == 0);
    CHECK(oc_lathist_quantile_us(&h, 1, 2, &r) == -ENODATA);
    oc_lathist_add_ns(&h, 1000, 1000 + 40999);               /* 40.999 us -> 40 us (truncated) */
    CHECK(h.min_us == 40 && h.max_us == 40);
    CHECK(oc_lathist_quantile_us(&h, 1, 1, &r) == 0 && r == 40);      /* neg excluded */
    oc_lathist_add_us(&h, OC_LATHIST_LIMIT_US + 5);          /* overflow: counted, not binned */
    oc_lathist_add_us(&h, OC_LATHIST_LIMIT_US * 2);
    CHECK(h.over == 2 && h.max_us == OC_LATHIST_LIMIT_US * 2 && h.n == 4);
    CHECK(oc_lathist_quantile_us(&h, 1, 3, &r) == 0 && r == 43);      /* rank 1 of 3: bucket 40..43 */
    CHECK(oc_lathist_quantile_us(&h, 1, 2, &r) == -ERANGE);           /* rank 2 is an overflow */
    CHECK(oc_lathist_quantile_us(&h, 0, 2, &r) == -EINVAL);
    CHECK(oc_lathist_quantile_us(&h, 3, 2, &r) == -EINVAL);
    CHECK(oc_lathist_quantile_us(&h, 1, 2000000, &r) == -EINVAL);
    CHECK(oc_lathist_quantile_us(nullptr, 1, 2, &r) == -EINVAL);
    CHECK(oc_lathist_quantile_us(&h, 1, 2, nullptr) == -EINVAL);
    oc_lathist_add_us(nullptr, 1);                           /* tolerated */
    oc_lathist_add_ns(nullptr, 1, 2);
    oc_lathist_reset(nullptr);
    oc_lathist_reset(&h);
    CHECK(h.n == 0 && h.over == 0 && h.neg == 0 && h.max_us == 0);
}

/* the sparse form, written in chunks, reproduces every nonzero bucket exactly once */
static void test_sparse_chunks(void)
{
    struct oc_lathist h;
    oc_lathist_reset(&h);
    for (unsigned i = 0; i < OC_LATHIST_BUCKETS; i += 3)
        for (unsigned k = 0; k <= i % 5; k++)
            oc_lathist_add_us(&h, oc_lathist_bucket_lo(i));
    uint64_t back[OC_LATHIST_BUCKETS] = {0};
    unsigned pos = 0;
    int chunks = 0;
    char buf[64];
    while (pos < OC_LATHIST_BUCKETS) {
        const int w = oc_lathist_format_sparse(&h, &pos, buf, sizeof buf);
        if (w < 0) {
            CHECK(w >= 0);
            break;
        }
        CHECK(strlen(buf) < sizeof buf);
        chunks++;
        for (char *t = strtok(buf, ","); t != nullptr; t = strtok(nullptr, ",")) {
            unsigned idx = 0;
            unsigned long long c = 0;
            CHECK(sscanf(t, "%u:%llu", &idx, &c) == 2 && idx < OC_LATHIST_BUCKETS);
            if (idx < OC_LATHIST_BUCKETS) {
                CHECK(back[idx] == 0);                        /* never repeated */
                back[idx] += c;
            }
        }
    }
    CHECK(chunks > 1);
    CHECK(memcmp(back, h.count, sizeof back) == 0);
    pos = 0;
    char tiny[3];
    CHECK(oc_lathist_format_sparse(&h, &pos, tiny, sizeof tiny) == -EINVAL);   /* "0:1" needs 4 */
    struct oc_lathist z;
    oc_lathist_reset(&z);
    pos = 0;
    CHECK(oc_lathist_format_sparse(&z, &pos, buf, sizeof buf) == 0 && buf[0] == '\0' &&
          pos == OC_LATHIST_BUCKETS);
    CHECK(oc_lathist_format_sparse(nullptr, &pos, buf, sizeof buf) == -EINVAL);
}

int main(void)
{
    RUN(test_layout);
    RUN(test_quantile_bound_against_exact);
    RUN(test_small_exact_cases);
    RUN(test_neg_over_empty_args);
    RUN(test_sparse_chunks);
    return tu_finish("test_lathist");
}
