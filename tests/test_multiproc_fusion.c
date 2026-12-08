/* test_multiproc_fusion: S6.2 position-gated capture through the real hub
 * (issue #34). Three real processes (hub + light + distance readers) over the
 * S3 transport; the hub runs one oc_fusion attempt (--fusion-test-begin-ms).
 *
 * Everything is SIMULATED: the light reader plays the SYNTHETIC count-coded
 * test pattern (--sim-flash-pattern), the distance reader its usual 38-42 mm
 * wobble or, with --sim-move-after-ms, a 40/60 mm jump. The timing profile is
 * the arbitrary S5 test profile; the [2,3] pattern means nothing, and nothing
 * here is hardware or controller evidence.
 *
 *   F1  valid pattern, stable placement: ACCEPTED; raw capture still PASSes
 *   F2  distance reader SIGKILLed while CAPTURING: REJECTED DISTANCE_LOST
 *   F3  movement while CAPTURING: REJECTED POSITION (MOVING)
 *   F4a light connection lost while CAPTURING (reader reconnects): LIGHT_LOST,
 *       then readiness recovers
 *   F4b light reader SIGKILLed while CAPTURING: REJECTED LIGHT_LOST
 *   F5  (S7.2) two attempts persisted with --store-dir, history after restart
 *   F6  (S7.2) real EFBIG: the result is still reported, marked saved=0
 *
 * Under Valgrind (OC_TEST_UNDER_VALGRIND) timing-dependent outcomes are not
 * asserted: F1 only needs a terminal result, F2-F4 only "never ACCEPTED". */

#include "mp_harness.h"

static void show(const char *tag, const char *line)
{
    if (line[0] != '\0')
        printf("  %s %s\n", tag, line);
}

static const char *const FUS_HUB[] = {"--fusion-test-begin-ms", "1000", nullptr};

static struct child *light_flash(const char *const *more)
{
    const char *extra[6] = {"--sim-flash-pattern"};
    int n = 1;
    for (; more != nullptr && *more != nullptr && n < 5; more++)
        extra[n++] = *more;
    extra[n] = nullptr;
    return spawn_reader("light", "light", LIGHT_INST, "20", extra);
}

static struct child *dist(const char *const *extra)
{
    return spawn_reader("distance", "distance", DIST_INST, "50", extra);
}

static bool seen(const struct child *h, unsigned state)
{
    return (h->fus_states & (1u << state)) != 0;
}

/* FUSRESULT invariants that hold for every verdict. */
static void common_result_checks(const char *R)
{
    CHECK(kv_eq(R, "profile", "SYNTHETIC-TEST"));
    CHECK(kv_eq(R, "diagnosis", "NONE"));
    CHECK(U(R, "attempt") == 1);
}

static void stop3(struct child *a, struct child *b, struct child *c)
{
    if (a && child_alive(a)) CHECK(terminate(a, 5000) && exited_ok(a));
    if (b && child_alive(b)) CHECK(terminate(b, 5000) && exited_ok(b));
    if (c && child_alive(c)) CHECK(terminate(c, 5000) && exited_ok(c));
}

/* Waits until the attempt is CAPTURING and has then run for 3 s of REAL time
 * (mid-pattern, pulses already counted). The delay is deliberately not scaled
 * by OC_TEST_TIME_SCALE: the attempt itself runs on the real clock, so a scaled
 * delay can outlast it. Returns true if the fault can be injected during the
 * capture; otherwise the scenario fails in every mode (it would test nothing). */
static bool wait_capturing(struct child *hub)
{
    bool ok;
    WAIT_UNTIL(ok, seen(hub, 3) || hub->fus_result[0] != '\0', 20000);
    CHECK(ok);
    const uint64_t until = mono_ns() + 3000ull * 1000000ull;
    while (hub->fus_result[0] == '\0' && mono_ns() < until && !g_abort)
        pump(20);
    if (hub->fus_result[0] != '\0' || !seen(hub, 3)) {
        CHECK_MSG(false, "fault NOT injected during CAPTURING: %s", hub->fus_result);
        return false;
    }
    return true;
}

static void f1_valid_pattern(void)
{
    t_begin("F1 valid SYNTHETIC pattern with stable placement: ACCEPTED, raw capture unchanged");
    capdir_make();
    const char *hx[] = {"--fusion-test-begin-ms", "1000", "--capture-dir", g_capdir, "--capture-ms",
                        "30000", "--capture-fresh-ms", "1000", nullptr};
    struct child *hub = spawn_hub(hx);
    CHECK(hub != nullptr);
    if (hub == nullptr)
        return;
    bool ok;
    WAIT_UNTIL(ok, hub->ready[0] != '\0' && hub->store_recover[0] != '\0', 10000);
    CHECK(ok);
    struct child *l = light_flash(nullptr);
    struct child *d = dist(nullptr);
    CHECK(l != nullptr && d != nullptr);
    WAIT_UNTIL(ok, hub->fus_result[0] != '\0', 60000);
    CHECK(ok);
    show("F1", hub->fus_result);
    const char *R = hub->fus_result;
    common_result_checks(R);
    if (!g_valgrind) {
        CHECK(kv_eq(R, "verdict", "ACCEPTED") && kv_eq(R, "reason", "NONE"));
        CHECK(kv_eq(R, "origin", "SIMULATED"));
        CHECK(kv_eq(R, "pattern", "2,3"));
        CHECK(kv_eq(R, "pos", "STABLE"));
        CHECK(U(R, "max_spacing_ms") <= 400 && U(R, "covering") > 100);
        CHECK(U(R, "anchor_ms") <= U(R, "capture_ms"));
        CHECK(U(R, "candidate_ms") <= U(R, "close_ms") && U(R, "close_ms") <= U(R, "decided_ms"));
        CHECK(U(R, "mm_min") >= 38 && U(R, "mm_max") <= 42);
        CHECK(U(R, "light_inst") == LIGHT_INST && U(R, "dist_inst") == DIST_INST);
        CHECK(U(R, "cycles_agreed") == 2);
        CHECK(seen(hub, 2) && seen(hub, 3) && seen(hub, 5));   /* ARMING, CAPTURING, ACCEPTED */
    } else {
        CHECK(kv_eq(R, "verdict", "ACCEPTED") || kv_eq(R, "verdict", "REJECTED"));
    }
    /* readiness and quality keep being reported; the processing clock never went back */
    const unsigned n0 = hub->fus_stat_n;
    WAIT_UNTIL(ok, hub->fus_stat_n > n0, 5000);
    CHECK(ok);
    show("F1", hub->fus_stat);
    CHECK(U(hub->fus_stat, "clock_held") == 0 && U(hub->fus_stat, "errors") == 0);
    char verdict[32] = "";
    CHECK(kv_str(R, "verdict", verdict, sizeof verdict));
    CHECK(kv_eq(hub->fus_stat, "state", verdict));            /* the terminal result stays frozen */
    if (!g_valgrind)
        CHECK(U(hub->fus_stat, "ready") == 1 && kv_eq(hub->fus_stat, "not_ready", "-"));

    /* only this scenario's readers fed this hub */
    CHECK(U(hub->src[SRC_LIGHT], "conns") == 1 && U(hub->src[SRC_DIST], "conns") == 1);
    /* the raw capture runs alongside and is unchanged by fusion */
    WAIT_UNTIL(ok, hub->cap_result[0] != '\0' && hub->cap_lat[3][0] != '\0', 60000);
    CHECK(ok);
    show("F1", hub->cap_result);
    const char *C = hub->cap_result;
    CHECK(kv_eq(C, "verdict", "PASS") && kv_eq(C, "flags", "-") && kv_eq(C, "origin", "SIMULATED"));
    CHECK(U(C, "durable") == U(C, "appended") && U(C, "appended") > 0 && U(C, "uncertain") == 0);
    for (int s = SRC_LIGHT; s <= SRC_DIST; s++) {
        const char *L = hub->cap_src[s];
        CHECK(U(L, "accepted") > 0 && U(L, "accepted") == U(L, "ok"));
        CHECK(U(L, "ok") == U(L, "rb0") && U(L, "ok") == U(L, "rb1"));
    }
    for (int p = 0; p < 2; p++)
        CHECK(U(hub->cap_rb[p], "rc") == 0 && U(hub->cap_rb[p], "records") == U(C, "appended"));
    stop3(l, d, hub);
    CHECK(kv_eq(hub->summary, "exit", "0"));
    t_end();
}

static void f2_distance_reader_killed(void)
{
    t_begin("F2 distance reader SIGKILLed during capture: REJECTED DISTANCE_LOST");
    struct child *hub = spawn_hub(FUS_HUB);
    bool ok;
    WAIT_UNTIL(ok, hub != nullptr && hub->ready[0] != '\0', 10000);
    CHECK(ok);
    struct child *l = light_flash(nullptr);
    struct child *d = dist(nullptr);
    if (wait_capturing(hub)) {
        CHECK(kill(d->pid, SIGKILL) == 0);
        CHECK(reap_within(d, 5000) && killed_by(d, SIGKILL));
    }
    WAIT_UNTIL(ok, hub->fus_result[0] != '\0', 20000);
    CHECK(ok);
    show("F2", hub->fus_result);
    common_result_checks(hub->fus_result);
    CHECK(!kv_eq(hub->fus_result, "verdict", "ACCEPTED"));
    if (!g_valgrind) {
        CHECK(kv_eq(hub->fus_result, "verdict", "REJECTED"));
        CHECK(kv_eq(hub->fus_result, "reason", "DISTANCE_LOST"));
        CHECK(kv_eq(hub->fus_result, "pattern", "-"));
        CHECK(U(hub->fus_result, "decided_ms") >= 2500);     /* mid-capture, not at its start */
    }
    /* readiness reports the lost source; the hub and the light stream carry on */
    const unsigned n0 = hub->fus_stat_n;
    WAIT_UNTIL(ok, hub->fus_stat_n > n0 + 1, 5000);
    CHECK(ok);
    show("F2", hub->fus_stat);
    char nr[128];
    CHECK(kv_str(hub->fus_stat, "not_ready", nr, sizeof nr) && strstr(nr, "DISTANCE_DOWN") != nullptr);
    CHECK(strstr(nr, "PROVENANCE") == nullptr);
    CHECK(child_alive(hub) && kv_eq(hub->src[SRC_LIGHT], "state", "ACTIVE"));
    CHECK(U(hub->src[SRC_LIGHT], "conns") == 1 && U(hub->src[SRC_DIST], "conns") == 1);
    stop3(l, d, hub);           /* d too: if it was not killed it must not leak into the next scenario */
    t_end();
}

static void f3_movement(void)
{
    t_begin("F3 movement during capture: REJECTED POSITION (MOVING)");
    struct child *hub = spawn_hub(FUS_HUB);
    bool ok;
    WAIT_UNTIL(ok, hub != nullptr && hub->ready[0] != '\0', 10000);
    CHECK(ok);
    static const char *const mv[] = {"--sim-move-after-ms", "5000", nullptr};
    struct child *l = light_flash(nullptr);
    struct child *d = dist(mv);
    WAIT_UNTIL(ok, hub->fus_result[0] != '\0', 30000);
    CHECK(ok);
    show("F3", hub->fus_result);
    common_result_checks(hub->fus_result);
    CHECK(!kv_eq(hub->fus_result, "verdict", "ACCEPTED"));
    if (!g_valgrind) {
        CHECK(seen(hub, 3));                                   /* the capture had started */
        CHECK(kv_eq(hub->fus_result, "verdict", "REJECTED"));
        CHECK(kv_eq(hub->fus_result, "reason", "POSITION") && kv_eq(hub->fus_result, "detail", "MOVING"));
        CHECK(U(hub->fus_result, "decided_ms") >= 3000);     /* after the move, not at the start */
    }
    CHECK(U(hub->src[SRC_LIGHT], "conns") == 1 && U(hub->src[SRC_DIST], "conns") == 1);
    stop3(l, d, hub);
    t_end();
}

static void f4a_light_connection_lost(void)
{
    t_begin("F4a light connection lost during capture (reconnects): LIGHT_LOST, readiness recovers");
    struct child *hub = spawn_hub(FUS_HUB);
    bool ok;
    WAIT_UNTIL(ok, hub != nullptr && hub->ready[0] != '\0', 10000);
    CHECK(ok);
    static const char *const dc[] = {"--drop-conn-on-sigusr1", nullptr};
    struct child *l = light_flash(dc);
    struct child *d = dist(nullptr);
    if (wait_capturing(hub))
        CHECK(kill(l->pid, SIGUSR1) == 0);
    WAIT_UNTIL(ok, hub->fus_result[0] != '\0', 20000);
    CHECK(ok);
    show("F4a", hub->fus_result);
    common_result_checks(hub->fus_result);
    CHECK(!kv_eq(hub->fus_result, "verdict", "ACCEPTED"));
    if (!g_valgrind)
        CHECK(kv_eq(hub->fus_result, "verdict", "REJECTED") &&
              kv_eq(hub->fus_result, "reason", "LIGHT_LOST"));
    /* the same reader reconnects (same instance): live readiness comes back while
     * the rejected result stays frozen. Only a FUSSTAT read after the FUSRESULT
     * counts: the hub prints SRC before FUSSTAT in each tick, so a pre-rejection
     * FUSSTAT (state=CAPTURING, ready=1) could otherwise satisfy this wait (S10.2,
     * same fresh-status rule as F1/F2/F4b). */
    const unsigned n0 = hub->fus_stat_n;
    WAIT_UNTIL(ok, U(hub->src[SRC_LIGHT], "reconn") >= 1 && hub->fus_stat_n > n0 &&
                   U(hub->fus_stat, "ready") == 1, 15000);
    CHECK(ok);
    show("F4a", hub->fus_stat);
    CHECK(kv_eq(hub->fus_stat, "state", "REJECTED"));
    CHECK(child_alive(l));
    stop3(l, d, hub);
    t_end();
}

static void f4b_light_reader_killed(void)
{
    t_begin("F4b light reader SIGKILLed during capture: REJECTED LIGHT_LOST");
    struct child *hub = spawn_hub(FUS_HUB);
    bool ok;
    WAIT_UNTIL(ok, hub != nullptr && hub->ready[0] != '\0', 10000);
    CHECK(ok);
    struct child *l = light_flash(nullptr);
    struct child *d = dist(nullptr);
    if (wait_capturing(hub)) {
        CHECK(kill(l->pid, SIGKILL) == 0);
        CHECK(reap_within(l, 5000) && killed_by(l, SIGKILL));
    }
    WAIT_UNTIL(ok, hub->fus_result[0] != '\0', 20000);
    CHECK(ok);
    show("F4b", hub->fus_result);
    common_result_checks(hub->fus_result);
    CHECK(!kv_eq(hub->fus_result, "verdict", "ACCEPTED"));
    if (!g_valgrind)
        CHECK(kv_eq(hub->fus_result, "verdict", "REJECTED") &&
              kv_eq(hub->fus_result, "reason", "LIGHT_LOST"));
    const unsigned n0 = hub->fus_stat_n;
    WAIT_UNTIL(ok, hub->fus_stat_n > n0 + 1, 5000);
    CHECK(ok);
    char nr[128];
    CHECK(kv_str(hub->fus_stat, "not_ready", nr, sizeof nr) && strstr(nr, "LIGHT_DOWN") != nullptr);
    CHECK(child_alive(hub) && kv_eq(hub->src[SRC_DIST], "state", "ACTIVE"));
    CHECK(U(hub->src[SRC_LIGHT], "conns") == 1 && U(hub->src[SRC_DIST], "conns") == 1);
    stop3(l, d, hub);
    t_end();
}

/* S7.2: results persisted through the hub's own oc_store, read back after a restart. */
static void f5_results_persist_and_history(void)
{
    t_begin("F5 two attempts persisted with --store-dir; history read back after a hub restart");
    capdir_make();
    const char *hx[] = {"--fusion-test-begin-ms", "1000", "--fusion-test-attempts", "2",
                        "--store-dir", g_capdir, nullptr};
    struct child *hub = spawn_hub(hx);
    bool ok;
    WAIT_UNTIL(ok, hub != nullptr && hub->ready[0] != '\0' && hub->diaghist[0] != '\0', 10000);
    CHECK(ok);
    CHECK(U(hub->store_recover, "ev_kept") == 0);
    CHECK(U(hub->diaghist, "shown") == 0 && U(hub->diaghist, "valid") == 0);
    struct child *l = light_flash(nullptr);
    struct child *d = dist(nullptr);
    WAIT_UNTIL(ok, hub->diag_n >= 2, 90000);
    CHECK(ok);
    for (unsigned i = 0; i < 2 && i < hub->diag_n; i++) {
        const char *R = hub->diag[i];
        show("F5", R);
        CHECK(U(R, "attempt") == i + 1);
        CHECK(kv_eq(R, "method", "AUTO") && kv_eq(R, "diagnosis", "NO"));
        CHECK(kv_eq(R, "label", "SYNTHETIC-TEST") && kv_eq(R, "origin", "SIMULATED"));
        CHECK(kv_eq(R, "ctrl", "0xf001") && U(R, "rev") == 1 && kv_eq(R, "digest", "900c7cc7"));
        CHECK(U(R, "calibrated") == 0 && kv_eq(R, "def", "known"));
        CHECK(U(R, "saved") == 1 && U(R, "store_seq") == i && U(R, "store_err") == 0);
        if (!g_valgrind)
            CHECK(kv_eq(R, "outcome", "TEST_MATCH") && kv_eq(R, "pattern", "2,3") &&
                  kv_eq(R, "code", "SYN-2-3"));
    }
    stop3(l, d, hub);
    CHECK(kv_eq(hub->summary, "exit", "0"));
    CHECK(U(hub->store_close, "rc") == 0 && U(hub->store_close, "diag_saved") == 2 &&
          U(hub->store_close, "diag_unsaved") == 0);
    /* a new hub on the same store reads the history back, newest first */
    const char *hx2[] = {"--store-dir", g_capdir, nullptr};
    struct child *hub2 = spawn_hub(hx2);
    WAIT_UNTIL(ok, hub2 != nullptr && hub2->diaghist[0] != '\0' && hub2->diaghist_n >= 2, 10000);
    CHECK(ok);
    show("F5", hub2->diaghist);
    CHECK(U(hub2->diaghist, "rc") == 0 && U(hub2->diaghist, "shown") == 2 &&
          U(hub2->diaghist, "valid") == 2 && U(hub2->diaghist, "invalid") == 0);
    CHECK(U(hub2->store_recover, "ev_kept") == 2 && U(hub2->store_recover, "ev_torn") == 0);
    for (unsigned i = 0; i < 2; i++) {
        const char *E = hub2->diaghist_e[i];
        show("F5", E);
        CHECK(U(E, "attempt") == 2 - i && U(E, "store_seq") == 1 - i);
        CHECK(kv_eq(E, "method", "AUTO") && kv_eq(E, "origin", "SIMULATED"));
        CHECK(kv_eq(E, "ctrl", "0xf001") && U(E, "rev") == 1);
        if (!g_valgrind)
            CHECK(kv_eq(E, "outcome", "TEST_MATCH") && kv_eq(E, "resolved", "YES") &&
                  kv_eq(E, "code", "SYN-2-3"));
    }
    stop3(nullptr, nullptr, hub2);
    t_end();
}

/* S7.2: a storage failure never hides a result; it is shown and marked unsaved. */
static void f6_storage_failure_result_unsaved(void)
{
    t_begin("F6 storage failure (real EFBIG): result still reported, marked saved=0");
    capdir_make();
    const char *hx[] = {"--fusion-test-begin-ms", "1000", "--store-dir", g_capdir,
                        "--test-fsize-limit", "1", nullptr};
    struct child *hub = spawn_hub(hx);
    bool ok;
    WAIT_UNTIL(ok, hub != nullptr && hub->ready[0] != '\0', 10000);
    CHECK(ok);
    struct child *l = light_flash(nullptr);
    struct child *d = dist(nullptr);
    WAIT_UNTIL(ok, hub->diag_n >= 1, 60000);
    CHECK(ok);
    const char *R = hub->diag[0];
    show("F6", R);
    CHECK(U(R, "saved") == 0 && kv_eq(R, "store_seq", "-") && !kv_eq(R, "store_err", "0"));
    CHECK(kv_eq(R, "label", "SYNTHETIC-TEST") && kv_eq(R, "diagnosis", "NO"));
    if (!g_valgrind)
        CHECK(kv_eq(R, "outcome", "TEST_MATCH"));
    WAIT_UNTIL(ok, hub->store_fail[0] != '\0', 5000);
    CHECK(ok);
    show("F6", hub->store_fail);
    /* sensing continues */
    const unsigned n0 = hub->fus_stat_n;
    WAIT_UNTIL(ok, hub->fus_stat_n > n0 + 1, 5000);
    CHECK(ok && child_alive(hub) && kv_eq(hub->src[SRC_LIGHT], "state", "ACTIVE"));
    stop3(l, d, hub);
    CHECK(U(hub->store_close, "diag_unsaved") == 1 && U(hub->store_close, "diag_saved") == 0);
    t_end();
}

int main(void)
{
    harness_init(300);
    f1_valid_pattern();
    f2_distance_reader_killed();
    f3_movement();
    f4a_light_connection_lost();
    f4b_light_reader_killed();
    f5_results_persist_and_history();
    f6_storage_failure_result_unsaved();
    harness_teardown();
    return harness_finish("test_multiproc_fusion");
}
