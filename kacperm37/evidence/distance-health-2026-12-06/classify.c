/* Scratch: runs oc_distance_health over LIVE distance samples.
 * mode "probe": distance_probe CSV (status names, aux hex).
 * mode "store": dump_aux CSV from a COPY of the capture store
 *               (session,inst,source,seq,t_ns,status,value,aux). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "oc_distance.h"

static int status_num(const char *n)
{
    static const struct { const char *n; int v; } t[] = {
        {"OK", OC_ST_OK}, {"SATURATED", OC_ST_SATURATED}, {"NACK", OC_ST_NACK},
        {"TIMEOUT", OC_ST_TIMEOUT}, {"RANGE_ERR", OC_ST_RANGE_ERR}, {"STALE", OC_ST_STALE},
        {"IO_ERR", OC_ST_IO_ERR}};
    for (size_t i = 0; i < sizeof t / sizeof t[0]; i++)
        if (strcmp(n, t[i].n) == 0)
            return t[i].v;
    return -1;
}

int main(int argc, char **argv)
{
    if (argc != 3)
        return 2;
    const int store = strcmp(argv[1], "store") == 0;
    FILE *f = fopen(argv[2], "r");
    if (f == NULL) { perror(argv[2]); return 2; }
    char line[512];
    unsigned long n = 0, h[5] = {0}, bad = 0, code_count[16] = {0};
    while (fgets(line, sizeof line, f)) {
        if (line[0] == '#' || strncmp(line, "t_mono_ns", 9) == 0)
            continue;
        char *fld[16]; int k = 0;
        for (char *p = strtok(line, ",\n"); p && k < 16; p = strtok(NULL, ",\n"))
            fld[k++] = p;
        struct oc_sample s = {.origin = OC_ORIGIN_LIVE};
        if (store) {
            if (k < 8 || atoi(fld[2]) != OC_SOURCE_DISTANCE) continue;
            s.source = OC_SOURCE_DISTANCE; s.status = (uint8_t)atoi(fld[5]);
            s.value = atoi(fld[6]); s.aux = (uint32_t)strtoul(fld[7], NULL, 10);
        } else {
            if (k < 7 || strcmp(fld[2], "DISTANCE") != 0) continue;
            s.source = OC_SOURCE_DISTANCE; s.status = (uint8_t)status_num(fld[4]);
            s.value = atoi(fld[5]); s.aux = (uint32_t)strtoul(fld[6], NULL, 16);
        }
        uint8_t health = 0;
        n++;
        if (oc_distance_health(&s, &health) != 0) { bad++; continue; }
        h[health]++;
        if (s.status == OC_ST_RANGE_ERR) code_count[(s.aux >> 4) & 15]++;
    }
    fclose(f);
    printf("%s: n=%lu MEASURED=%lu NO_RANGE=%lu FAULT=%lu rejected=%lu", argv[2], n,
           h[OC_DIST_HEALTH_MEASURED], h[OC_DIST_HEALTH_NO_RANGE], h[OC_DIST_HEALTH_FAULT], bad);
    for (int c = 0; c < 16; c++)
        if (code_count[c]) printf(" range_err[%d]=%lu", c, code_count[c]);
    printf("\n");
    return 0;
}
