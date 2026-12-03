/* bench_hist: HOST-ONLY measurement for S9.2 (not a test, not Pi evidence).
 *
 * Fills the evidence stream of a fresh oc_store (the hub's --store-dir
 * configuration: 16 x 4 MiB evidence segments) with SIMULATED diagnostic
 * RESULT records until the ring is full and has rotated, reopens it, and
 * times what the hub does once at start-up:
 *   - oc_store_open (recovery of a full stream),
 *   - oc_diag_history(cap = OC_APP_RING), the only history scan (5 runs),
 *   - one forced-sync oc_diag_append (5 runs).
 * Usage: bench_hist [records [base_dir]]. Built with the same flags as openchair. The numbers describe
 * this host only; the Pi's SD card must be measured separately [MEASURE]. */

#define _GNU_SOURCE

#include <errno.h>
#include <ftw.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "oc_app.h"
#include "oc_ctrl.h"
#include "oc_diag.h"
#include "oc_diag_fmt.h"
#include "oc_diag_store.h"
#include "oc_store.h"

static uint64_t mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int rm_cb(const char *p, const struct stat *sb, int flag, struct FTW *ftw)
{
    (void)sb;
    (void)flag;
    (void)ftw;
    return remove(p);
}

static int cmp_u64(const void *a, const void *b)
{
    const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return x < y ? -1 : x > y;
}

static const struct oc_store_cfg *cfg_for(const char *dir)
{
    static struct oc_store_cfg c;
    c = (struct oc_store_cfg){.dir = dir,
                              .stream = {[OC_STREAM_EVIDENCE] = {4u << 20, 16}, [OC_STREAM_TRACE] = {2u << 20, 16}},
                              .batch_records = 32, .batch_ms = 500};
    return &c;
}

int main(int argc, char **argv)
{
    const unsigned long records = argc > 1 ? strtoul(argv[1], nullptr, 10) : 400000ul;
    const char *base = argc > 2 ? argv[2] : "/tmp";      /* /tmp may be tmpfs: fsync is then free */
    char dir[512];
    if (snprintf(dir, sizeof dir, "%s/oc-bench-hist-XXXXXX", base) >= (int)sizeof dir) {
        fprintf(stderr, "base dir too long\n");
        return 1;
    }
    if (mkdtemp(dir) == nullptr) {
        perror("mkdtemp");
        return 1;
    }
    int code = 1;
    struct oc_store *st = nullptr;
    struct oc_store_report rep;
    if (oc_store_open(cfg_for(dir), &st, &rep) != 0)
        goto out;
    struct oc_diag_result r;
    if (oc_diag_manual(oc_ctrl_find(OC_CTRL_ID_SHARK, 1), "3", 1, &r) != 0)
        goto out;
    uint8_t buf[OC_DIAG_FMT_SIZE];
    struct oc_prov prov;
    if (oc_diag_encode(&r, buf, sizeof buf) < 0 || oc_diag_prov(&r, &prov) != 0)
        goto out;
    const uint64_t f0 = mono_ns();
    for (unsigned long i = 0; i < records; i++) {
        r.t_entered_ns = i;
        if (oc_store_append(st, OC_STREAM_EVIDENCE, OC_REC_RESULT, &prov, buf, sizeof buf, 0, nullptr) != 0) {
            fprintf(stderr, "append %lu failed\n", i);
            goto out;
        }
        if ((i & 1023u) == 0)
            (void)oc_store_tick(st, mono_ns());
    }
    const uint64_t f1 = mono_ns();
    if (oc_store_close(st) != 0) {
        st = nullptr;
        goto out;
    }
    st = nullptr;

    const uint64_t o0 = mono_ns();
    if (oc_store_open(cfg_for(dir), &st, &rep) != 0)
        goto out;
    const uint64_t o1 = mono_ns();
    uint64_t scan[5], app[5];
    struct oc_diag_hist info;
    static struct oc_diag_hist_entry e[OC_APP_RING];
    for (int k = 0; k < 5; k++) {
        const uint64_t t0 = mono_ns();
        if (oc_diag_history(st, e, OC_APP_RING, &info) != 0)
            goto out;
        scan[k] = mono_ns() - t0;
    }
    for (int k = 0; k < 5; k++) {
        const uint64_t t0 = mono_ns();
        if (oc_diag_append(st, &r, nullptr) != 0)
            goto out;
        app[k] = mono_ns() - t0;
    }
    qsort(scan, 5, sizeof scan[0], cmp_u64);
    qsort(app, 5, sizeof app[0], cmp_u64);
    printf("BENCH host_only=1 build=plain(-O0, as openchair) dir=%s appended=%lu fill_ms=%llu\n", base, records,
           (unsigned long long)((f1 - f0) / 1000000u));
    printf("BENCH reopen_ms=%llu records_kept=%llu\n", (unsigned long long)((o1 - o0) / 1000000u),
           (unsigned long long)rep.stream[OC_STREAM_EVIDENCE].records_kept);
    printf("BENCH history_scan records_seen=%llu valid=%llu cached=%zu ms_min=%.2f ms_median=%.2f ms_max=%.2f\n",
           (unsigned long long)info.records_seen, (unsigned long long)info.results_valid, info.n,
           scan[0] / 1e6, scan[2] / 1e6, scan[4] / 1e6);
    printf("BENCH forced_sync_append us_min=%.0f us_median=%.0f us_max=%.0f\n", app[0] / 1e3, app[2] / 1e3,
           app[4] / 1e3);
    code = 0;
out:
    if (st != nullptr)
        (void)oc_store_close(st);
    if (nftw(dir, rm_cb, 8, FTW_DEPTH | FTW_PHYS) != 0)
        fprintf(stderr, "cleanup of %s failed\n", dir);
    if (code != 0)
        fprintf(stderr, "bench_hist failed\n");
    return code;
}
