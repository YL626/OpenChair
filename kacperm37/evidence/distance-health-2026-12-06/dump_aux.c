/* Analysis tool (not part of the product): dumps every sample of a COPY of an
 * oc_store capture directory as CSV: session,inst,source,seq,t_ns,status,value,aux */
#include <inttypes.h>
#include <stdio.h>
#include "oc_capture_fmt.h"
#include "oc_store.h"
static int visit(const struct oc_record_view *r, void *ctx)
{
    (void)ctx;
    if (r->type != OC_REC_SAMPLES) return 0;
    struct oc_cap_batch b;
    if (oc_cap_decode(r->payload, r->len, &r->prov, &b) != 0) return 0;
    for (size_t i = 0; i < b.count; i++)
        printf("%016" PRIx64 ",%u,%u,%u,%" PRIu64 ",%u,%d,%u\n", r->prov.session_id, r->prov.instance, b.source,
               b.sample[i].seq, b.sample[i].t_mono_ns, b.sample[i].status, b.sample[i].value, b.sample[i].aux);
    return 0;
}
int main(int argc, char **argv)
{
    if (argc != 2) return 2;
    struct oc_store_cfg cfg = {.dir = argv[1], .stream = {[OC_STREAM_EVIDENCE] = {4u << 20, 16}, [OC_STREAM_TRACE] = {2u << 20, 16}}, .batch_records = 32, .batch_ms = 500};
    struct oc_store *st = NULL;
    if (oc_store_open(&cfg, &st, NULL) != 0) return 1;
    int rc = oc_store_read(st, OC_STREAM_TRACE, 0, visit, NULL);
    (void)oc_store_close(st);
    return rc != 0;
}
