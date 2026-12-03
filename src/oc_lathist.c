/* oc_lathist: bounded latency histogram (see include/oc_lathist.h). */
#include "oc_lathist.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>

static_assert(OC_LATHIST_BUCKETS == 200u, "layout is part of the evaluation tools' contract");

void oc_lathist_reset(struct oc_lathist *h)
{
    if (h != nullptr)
        memset(h, 0, sizeof *h);
}

unsigned oc_lathist_bucket(uint64_t us)
{
    if (us < OC_LATHIST_SUB)
        return (unsigned)us;
    if (us >= OC_LATHIST_LIMIT_US)
        return OC_LATHIST_BUCKETS;
    const unsigned e = 63u - (unsigned)__builtin_clzll(us);          /* 3 .. MAX_EXP-1 */
    const unsigned sub = (unsigned)(us >> (e - OC_LATHIST_SUB_BITS)) & (OC_LATHIST_SUB - 1u);
    return OC_LATHIST_SUB + (e - OC_LATHIST_SUB_BITS) * OC_LATHIST_SUB + sub;
}

uint64_t oc_lathist_bucket_lo(unsigned idx)
{
    if (idx < OC_LATHIST_SUB)
        return idx;
    const unsigned k = idx - OC_LATHIST_SUB;
    const unsigned shift = k / OC_LATHIST_SUB;                        /* e - SUB_BITS */
    return (uint64_t)(OC_LATHIST_SUB + k % OC_LATHIST_SUB) << shift;
}

uint64_t oc_lathist_bucket_hi(unsigned idx)
{
    if (idx < OC_LATHIST_SUB)
        return idx;
    const unsigned shift = (idx - OC_LATHIST_SUB) / OC_LATHIST_SUB;
    return oc_lathist_bucket_lo(idx) + (1ull << shift) - 1u;
}

void oc_lathist_add_us(struct oc_lathist *h, uint64_t us)
{
    if (h == nullptr)
        return;
    if (h->n == h->neg || us < h->min_us)
        h->min_us = us;
    if (us > h->max_us)
        h->max_us = us;
    h->n++;
    h->sum_us = us > UINT64_MAX - h->sum_us ? UINT64_MAX : h->sum_us + us;
    const unsigned b = oc_lathist_bucket(us);
    if (b == OC_LATHIST_BUCKETS)
        h->over++;
    else
        h->count[b]++;
}

void oc_lathist_add_ns(struct oc_lathist *h, uint64_t gen_ns, uint64_t rx_ns)
{
    if (h == nullptr)
        return;
    if (rx_ns < gen_ns) {
        h->n++;
        h->neg++;
        return;
    }
    oc_lathist_add_us(h, (rx_ns - gen_ns) / 1000u);
}

int oc_lathist_quantile_us(const struct oc_lathist *h, uint64_t num, uint64_t den, uint64_t *out_us)
{
    if (h == nullptr || out_us == nullptr || num == 0 || den == 0 || num > den || den > 1000000u)
        return -EINVAL;
    const uint64_t ranked = h->n - h->neg;
    if (ranked == 0)
        return -ENODATA;
    /* rank = ceil(num * ranked / den), split so nothing overflows (den <= 1e6) */
    const uint64_t rank = ranked / den * num + ((ranked % den) * num + den - 1u) / den;
    uint64_t cum = 0;
    for (unsigned i = 0; i < OC_LATHIST_BUCKETS; i++) {
        cum += h->count[i];
        if (cum >= rank) {
            const uint64_t hi = oc_lathist_bucket_hi(i);
            *out_us = hi < h->max_us ? hi : h->max_us;
            return 0;
        }
    }
    return -ERANGE;                       /* the rank is among the overflow values */
}

int oc_lathist_format_sparse(const struct oc_lathist *h, unsigned *pos, char *buf, size_t cap)
{
    if (h == nullptr || pos == nullptr || buf == nullptr || cap == 0)
        return -EINVAL;
    buf[0] = '\0';
    size_t used = 0;
    int wrote = 0;
    unsigned i = *pos;
    for (; i < OC_LATHIST_BUCKETS; i++) {
        if (h->count[i] == 0)
            continue;
        char e[48];
        const int len = snprintf(e, sizeof e, "%s%u:%llu", wrote > 0 ? "," : "", i,
                                 (unsigned long long)h->count[i]);
        if (len < 0 || (size_t)len >= cap - used)
            break;
        memcpy(buf + used, e, (size_t)len + 1u);
        used += (size_t)len;
        wrote++;
    }
    *pos = i;
    if (wrote == 0 && i < OC_LATHIST_BUCKETS)
        return -EINVAL;                   /* not even one entry fits */
    return wrote;
}
