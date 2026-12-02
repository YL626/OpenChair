/* oc_diag_store: result persistence and bounded history (S7.2, #35).
 * Contract: include/oc_diag_store.h. */
#include "oc_diag_store.h"

#include <errno.h>
#include <string.h>

int oc_diag_append(struct oc_store *st, const struct oc_diag_result *r, uint64_t *seq_out)
{
    if (st == nullptr || r == nullptr)
        return -EINVAL;
    uint8_t buf[OC_DIAG_FMT_SIZE];
    struct oc_prov prov;
    int rc = oc_diag_encode(r, buf, sizeof buf);
    if (rc < 0)
        return rc;
    rc = oc_diag_prov(r, &prov);
    if (rc != 0)
        return rc;
    return oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_RESULT, &prov, buf, sizeof buf,
                           OC_STORE_FORCE_SYNC, seq_out);
}

struct hist_ctx {
    struct oc_diag_hist_entry *ring;   /* caller's array used as a ring while scanning */
    size_t cap, head, n;
    struct oc_diag_hist *info;
};

static int visit(const struct oc_record_view *rec, void *vctx)
{
    struct hist_ctx *h = vctx;
    h->info->records_seen++;
    if (rec->type != OC_REC_RESULT)
        return 0;
    struct oc_diag_result r;
    if (oc_diag_decode(rec->payload, rec->len, &rec->prov, &r) != 0) {
        h->info->results_invalid++;
        return 0;
    }
    h->info->results_valid++;
    h->ring[h->head] = (struct oc_diag_hist_entry){.store_seq = rec->seq, .prov = rec->prov,
                                                   .result = r};
    h->head = (h->head + 1) % h->cap;
    if (h->n < h->cap)
        h->n++;
    return 0;
}

int oc_diag_history(struct oc_store *st, struct oc_diag_hist_entry *out, size_t cap,
                    struct oc_diag_hist *info)
{
    if (st == nullptr || out == nullptr || info == nullptr || cap < 1 || cap > OC_DIAG_HIST_MAX)
        return -EINVAL;
    memset(info, 0, sizeof *info);
    struct hist_ctx h = {.ring = out, .cap = cap, .info = info};
    int rc = oc_store_read(st, OC_STREAM_EVIDENCE, 0, visit, &h);
    if (rc != 0 && rc != -ENODATA) {
        info->n = 0;
        return rc;
    }
    /* Reorder the ring in place to newest first: oldest kept entry is at
     * head when the ring wrapped, else at 0. Bounded by OC_DIAG_HIST_MAX. */
    struct oc_diag_hist_entry tmp[OC_DIAG_HIST_MAX];
    const size_t first = h.n == cap ? h.head : 0;
    for (size_t i = 0; i < h.n; i++)
        tmp[i] = out[(first + h.n - 1 - i) % cap];
    for (size_t i = 0; i < h.n; i++)
        out[i] = tmp[i];
    info->n = h.n;
    return 0;
}
