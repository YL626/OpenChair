/* Unit tests for the recovery policy (include/oc_recovery.h), S4 slice 5A.
 * Deterministic: every input carries an explicit monotonic time; no process,
 * clock or signal is involved. Pids are plain numbers chosen by the test. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "oc_recovery.h"

static int failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                     \
        }                                                                   \
    } while (0)

#define RUN(test)                          \
    do {                                   \
        fprintf(stderr, "== %s\n", #test); \
        test();                            \
    } while (0)

#define MS 1000000ull
#define S (1000ull * MS)
#define T0 (100ull * S)   /* arbitrary nonzero start time */

static struct oc_rec fresh(void)
{
    struct oc_rec r;
    oc_rec_init(&r, NULL);
    return r;
}

/* start -> SPAWN -> spawned(pid, inst) -> heartbeat ready. Returns the time. */
static uint64_t bring_up(struct oc_rec *r, uint64_t t, pid_t pid, uint32_t inst)
{
    if (r->st == OC_REC_IDLE)
        (void)oc_rec_start(r, t);
    struct oc_rec_result x = oc_rec_tick(r, t);
    CHECK(x.act == OC_REC_ACT_SPAWN);
    x = oc_rec_spawned(r, t, pid, inst);
    CHECK(x.to == OC_REC_STARTING);
    x = oc_rec_heartbeat(r, t + 10 * MS, inst, true);
    CHECK(x.to == OC_REC_READY && r->proc_ready);
    return t + 10 * MS;
}

/* ---- scenarios ---- */

static void t_defaults_and_backoff_sequence(void)
{
    struct oc_rec r = fresh();
    CHECK(r.cfg.heartbeat_ms == 1000 && r.cfg.missed_heartbeats == 3 && r.cfg.startup_grace_ms == 5000 &&
          r.cfg.ready_timeout_ms == 10000 && r.cfg.kill_wait_ms == 1000 && r.cfg.backoff_initial_ms == 1000 &&
          r.cfg.backoff_cap_ms == 30000 && r.cfg.stable_ms == 60000);
    CHECK(r.st == OC_REC_IDLE && r.pid == -1 && !oc_rec_owns_process(&r));
    const uint64_t want[] = {1000, 2000, 4000, 8000, 16000, 30000, 30000, 30000};
    for (uint32_t n = 1; n <= 8; n++)
        CHECK(oc_rec_backoff_ms(&r.cfg, n) == want[n - 1]);
    CHECK(oc_rec_backoff_ms(&r.cfg, 0) == 1000);           /* level 0 treated as 1 */
    CHECK(oc_rec_backoff_ms(&r.cfg, 64) == 30000);         /* no shift overflow */
    CHECK(oc_rec_backoff_ms(&r.cfg, UINT32_MAX) == 30000);
    CHECK(oc_rec_next_deadline(&r) == UINT64_MAX);
    CHECK(strcmp(oc_rec_state_name(OC_REC_KILL_PENDING), "KILL_PENDING") == 0);
    CHECK(strcmp(oc_rec_reason_name(OC_REC_R_HANG), "HANG") == 0);
}

static void t_start_spawn_ready(void)
{
    struct oc_rec r = fresh();
    struct oc_rec_result x = oc_rec_start(&r, T0);
    CHECK(x.changed && x.from == OC_REC_IDLE && x.to == OC_REC_BACKOFF && x.act == OC_REC_ACT_NONE);
    CHECK(oc_rec_next_deadline(&r) == T0);
    x = oc_rec_tick(&r, T0);
    CHECK(x.act == OC_REC_ACT_SPAWN && !x.changed);
    x = oc_rec_tick(&r, T0);                                /* idempotent until reported */
    CHECK(x.act == OC_REC_ACT_SPAWN);
    x = oc_rec_spawned(&r, T0, 4242, 7);
    CHECK(x.to == OC_REC_STARTING && r.pid == 4242 && r.instance == 7 && oc_rec_owns_process(&r));
    CHECK(r.st_.spawns == 1 && r.st_.restarts == 0);
    CHECK(!r.proc_ready);
    x = oc_rec_heartbeat(&r, T0 + 100 * MS, 7, false);      /* STARTING state */
    CHECK(x.to == OC_REC_UP && !r.proc_ready);
    x = oc_rec_heartbeat(&r, T0 + 200 * MS, 7, true);
    CHECK(x.to == OC_REC_READY && x.reason == OC_REC_R_READY && r.proc_ready);
    x = oc_rec_tick(&r, T0 + 300 * MS);
    CHECK(x.act == OC_REC_ACT_NONE && !x.changed);
}

/* Startup grace: exactly at spawn + 5 s still waiting; 1 ns later NO_HEARTBEAT. */
static void t_startup_grace_boundary(void)
{
    struct oc_rec r = fresh();
    (void)oc_rec_start(&r, T0);
    (void)oc_rec_tick(&r, T0);
    (void)oc_rec_spawned(&r, T0, 100, 1);
    CHECK(oc_rec_next_deadline(&r) == T0 + 5 * S + 1);
    struct oc_rec_result x = oc_rec_tick(&r, T0 + 5 * S);
    CHECK(x.act == OC_REC_ACT_NONE && r.st == OC_REC_STARTING);
    x = oc_rec_tick(&r, T0 + 5 * S + 1);
    CHECK(x.act == OC_REC_ACT_KILL && x.pid == 100 && x.counted && x.reason == OC_REC_R_NO_HEARTBEAT);
    CHECK(r.st == OC_REC_KILLING && !r.proc_ready);
    CHECK(r.st_.by_reason[OC_REC_R_NO_HEARTBEAT] == 1 && x.fails_in_window == 1);
}

/* Hang: alive at last + 3 s, hung at last + 3 s + 1 ns; a heartbeat moves it. */
static void t_hang_boundary(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 200, 1);
    CHECK(oc_rec_next_deadline(&r) == t + 3 * S + 1);
    CHECK(oc_rec_tick(&r, t + 3 * S).act == OC_REC_ACT_NONE);
    (void)oc_rec_heartbeat(&r, t + 3 * S, 1, true);         /* just in time */
    CHECK(oc_rec_tick(&r, t + 6 * S).act == OC_REC_ACT_NONE);
    struct oc_rec_result x = oc_rec_tick(&r, t + 6 * S + 1);
    CHECK(x.act == OC_REC_ACT_KILL && x.pid == 200 && x.reason == OC_REC_R_HANG && x.counted);
    CHECK(r.st == OC_REC_KILLING);
    /* A heartbeat from the killed child changes nothing. */
    x = oc_rec_heartbeat(&r, t + 6 * S + 2, 1, true);
    CHECK(!x.changed && r.st == OC_REC_KILLING && !r.proc_ready);
    /* Hang also applies to a child that heartbeats but never becomes ready. */
    struct oc_rec u = fresh();
    (void)oc_rec_start(&u, T0);
    (void)oc_rec_tick(&u, T0);
    (void)oc_rec_spawned(&u, T0, 201, 1);
    (void)oc_rec_heartbeat(&u, T0 + 1 * S, 1, false);
    x = oc_rec_tick(&u, T0 + 4 * S + 1);
    CHECK(x.act == OC_REC_ACT_KILL && x.reason == OC_REC_R_HANG);
}

static void t_ready_timeout_boundary(void)
{
    struct oc_rec r = fresh();
    (void)oc_rec_start(&r, T0);
    (void)oc_rec_tick(&r, T0);
    (void)oc_rec_spawned(&r, T0, 300, 1);
    /* Heartbeats every second, never ready. */
    for (uint64_t k = 1; k <= 10; k++)
        (void)oc_rec_heartbeat(&r, T0 + k * S, 1, false);
    CHECK(oc_rec_tick(&r, T0 + 10 * S).act == OC_REC_ACT_NONE);
    struct oc_rec_result x = oc_rec_tick(&r, T0 + 10 * S + 1);
    CHECK(x.act == OC_REC_ACT_KILL && x.pid == 300 && x.reason == OC_REC_R_NOT_READY);
}

/* Crashes: exponential backoff measured from the reap; SPAWN exactly at
 * restart_at; never earlier. */
static void t_crash_backoff_sequence(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 400, 1);
    const uint64_t delays[] = {1000, 2000, 4000, 8000};
    for (int i = 0; i < 4; i++) {
        t += 1 * S;
        struct oc_rec_result x = oc_rec_exited(&r, t, r.pid);
        CHECK(x.counted && x.reason == OC_REC_R_CRASH && x.to == OC_REC_BACKOFF);
        CHECK(x.next_delay_ms == delays[i]);
        CHECK(!oc_rec_owns_process(&r) && r.pid == -1);
        CHECK(oc_rec_next_deadline(&r) == t + delays[i] * MS);
        CHECK(oc_rec_tick(&r, t + delays[i] * MS - 1).act == OC_REC_ACT_NONE);
        t += delays[i] * MS;
        CHECK(oc_rec_tick(&r, t).act == OC_REC_ACT_SPAWN);
        x = oc_rec_spawned(&r, t, 401 + i, 2 + (uint32_t)i);
        CHECK(x.to == OC_REC_STARTING);
        (void)oc_rec_heartbeat(&r, t + 10 * MS, 2 + (uint32_t)i, true);
        t += 10 * MS;
    }
    CHECK(r.st_.restarts == 4 && r.st_.spawns == 5 && r.st_.failures == 4);
}

/* The budget: the 5th failure within 600 s exhausts; a failure that is exactly
 * 600 s old no longer counts. */
static void t_budget_window_boundary(void)
{
    for (int variant = 0; variant < 2; variant++) {
        struct oc_rec r = fresh();
        uint64_t first = 0, t = T0;
        for (int i = 0; i < 4; i++) {
            t = bring_up(&r, t, 500 + i, 1 + (uint32_t)i);
            if (i == 0)
                first = t + 1;
            struct oc_rec_result x = oc_rec_exited(&r, t + 1, r.pid);
            CHECK(x.to == OC_REC_BACKOFF && x.fails_in_window == (uint32_t)i + 1);
            t = oc_rec_next_deadline(&r);
        }
        /* 5th failure at first + 600 s - 1 ns (variant 0) or exactly + 600 s (variant 1). */
        uint64_t t5 = first + 600 * S - (variant == 0 ? 1 : 0);
        CHECK(t5 > t);
        (void)oc_rec_tick(&r, t5 - 20 * MS);
        (void)oc_rec_spawned(&r, t5 - 20 * MS, 600, 9);
        (void)oc_rec_heartbeat(&r, t5 - 10 * MS, 9, true);
        struct oc_rec_result x = oc_rec_exited(&r, t5, 600);
        if (variant == 0) {
            CHECK(x.to == OC_REC_EXHAUSTED && x.fails_in_window == 5);
            CHECK(oc_rec_next_deadline(&r) == UINT64_MAX);
            CHECK(oc_rec_tick(&r, t5 + 3600 * S).act == OC_REC_ACT_NONE);   /* stays down */
        } else {
            CHECK(x.to == OC_REC_BACKOFF && x.fails_in_window == 4);         /* oldest expired */
        }
    }
}

/* Restart storm: a child that dies at once every time is spawned exactly 5
 * times (initial + 4 restarts) and then stays down. */
static void t_restart_storm(void)
{
    struct oc_rec r = fresh();
    (void)oc_rec_start(&r, T0);
    uint64_t t = T0;
    int spawns = 0;
    for (int guard = 0; guard < 100 && r.st != OC_REC_EXHAUSTED; guard++) {
        struct oc_rec_result x = oc_rec_tick(&r, t);
        if (x.act == OC_REC_ACT_SPAWN) {
            spawns++;
            (void)oc_rec_spawned(&r, t, 700 + spawns, (uint32_t)spawns);
            (void)oc_rec_exited(&r, t + 1 * MS, 700 + spawns);
        }
        uint64_t d = oc_rec_next_deadline(&r);
        t = d == UINT64_MAX ? t + 1 * S : d;
    }
    CHECK(r.st == OC_REC_EXHAUSTED && spawns == 5 && r.st_.restarts == 4 && r.st_.failures == 5);
    CHECK(r.last_failure == OC_REC_R_CRASH);
    fprintf(stderr, "  storm: %d spawns, exhausted after %llu ms\n", spawns,
            (unsigned long long)((t - T0) / MS));
}

/* Stable for 60 s resets the backoff level; 1 ns earlier it does not. */
static void t_stable_resets_backoff(void)
{
    for (int variant = 0; variant < 2; variant++) {
        struct oc_rec r = fresh();
        uint64_t t = bring_up(&r, T0, 800, 1);
        (void)oc_rec_exited(&r, t + 1, 800);                  /* level 1 used: 1 s */
        t = oc_rec_next_deadline(&r);
        (void)oc_rec_tick(&r, t);
        (void)oc_rec_spawned(&r, t, 801, 2);
        (void)oc_rec_heartbeat(&r, t, 2, true);               /* ready at t */
        uint64_t ready = t;
        uint64_t check = ready + 60 * S - (variant == 0 ? 1 : 0);
        for (uint64_t k = 1; ready + k * S < check; k++)
            (void)oc_rec_heartbeat(&r, ready + k * S, 2, true);
        (void)oc_rec_heartbeat(&r, check, 2, true);
        (void)oc_rec_tick(&r, check);
        struct oc_rec_result x = oc_rec_exited(&r, check, 801);
        CHECK(x.next_delay_ms == (variant == 0 ? 2000u : 1000u));
    }
}

/* Control EOF while alive: one counted failure, KILL the owned pid, the later
 * exit is not counted again. */
static void t_control_eof_then_reap(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 900, 1);
    struct oc_rec_result x = oc_rec_control_eof(&r, t + 1 * S);
    CHECK(x.act == OC_REC_ACT_KILL && x.pid == 900 && x.counted && x.reason == OC_REC_R_CONTROL_EOF);
    CHECK(r.st == OC_REC_KILLING && !r.proc_ready && oc_rec_owns_process(&r));
    x = oc_rec_control_eof(&r, t + 1 * S + 5);                /* repeated: nothing more */
    CHECK(!x.counted && x.act == OC_REC_ACT_NONE);
    x = oc_rec_exited(&r, t + 1 * S + 10 * MS, 900);
    CHECK(!x.counted && x.to == OC_REC_BACKOFF && x.next_delay_ms == 1000);
    CHECK(r.st_.failures == 1 && r.st_.by_reason[OC_REC_R_CONTROL_EOF] == 1);
    /* FATAL works the same way. */
    struct oc_rec f = fresh();
    t = bring_up(&f, T0, 901, 3);
    CHECK(oc_rec_fatal(&f, t, 2).act == OC_REC_ACT_NONE);     /* stale instance */
    x = oc_rec_fatal(&f, t, 3);
    CHECK(x.act == OC_REC_ACT_KILL && x.pid == 901 && x.reason == OC_REC_R_FATAL);
}

/* Delayed termination: KILLING for the kill wait, then KILL_PENDING; no
 * replacement however long it takes; restart is timed from the reap. */
static void t_delayed_termination(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 1000, 1);
    struct oc_rec_result x = oc_rec_tick(&r, t + 3 * S + 1);   /* hang */
    CHECK(x.act == OC_REC_ACT_KILL && x.pid == 1000);
    uint64_t k = t + 3 * S + 1;
    CHECK(oc_rec_next_deadline(&r) == k + 1 * S + 1);
    CHECK(oc_rec_tick(&r, k + 1 * S).act == OC_REC_ACT_NONE && r.st == OC_REC_KILLING);
    x = oc_rec_tick(&r, k + 1 * S + 1);
    CHECK(x.changed && x.to == OC_REC_KILL_PENDING && x.reason == OC_REC_R_KILL_TIMEOUT && !x.counted);
    CHECK(x.act == OC_REC_ACT_NONE);                           /* no repeated signals */
    for (uint64_t h = 1; h <= 24; h++)
        CHECK(oc_rec_tick(&r, k + h * 3600 * S).act == OC_REC_ACT_NONE);   /* never replaced */
    CHECK(oc_rec_owns_process(&r) && r.st_.spawns == 1);
    uint64_t reap = k + 25 * 3600 * S;
    x = oc_rec_exited(&r, reap, 1000);
    CHECK(x.to == OC_REC_BACKOFF && !x.counted && r.st_.failures == 1);
    CHECK(oc_rec_next_deadline(&r) == reap + 1 * S);
}

/* Spawn failures: counted; with an unconfirmed pid handed over, nothing is
 * spawned until that pid is reaped. */
static void t_spawn_failures(void)
{
    struct oc_rec r = fresh();
    (void)oc_rec_start(&r, T0);
    CHECK(oc_rec_tick(&r, T0).act == OC_REC_ACT_SPAWN);
    struct oc_rec_result x = oc_rec_spawn_failed(&r, T0, -1);
    CHECK(x.counted && x.reason == OC_REC_R_SPAWN_FAILED && x.to == OC_REC_BACKOFF && x.next_delay_ms == 1000);
    CHECK(oc_rec_tick(&r, T0 + 1 * S).act == OC_REC_ACT_SPAWN);
    x = oc_rec_spawn_failed(&r, T0 + 1 * S, 1111);
    CHECK(x.counted && x.to == OC_REC_KILL_PENDING && r.pid == 1111 && oc_rec_owns_process(&r));
    CHECK(oc_rec_tick(&r, T0 + 3600 * S).act == OC_REC_ACT_NONE);
    x = oc_rec_exited(&r, T0 + 3600 * S, 1111);
    CHECK(x.to == OC_REC_BACKOFF && !x.counted && x.next_delay_ms == 2000);
    /* A spawn report while not expecting one is stale. */
    uint64_t s0 = r.st_.stale_inputs;
    x = oc_rec_spawned(&r, T0 + 3600 * S, 5, 5);
    CHECK(!x.changed && r.st_.stale_inputs == s0 + 1 && r.pid == -1);
}

/* Stale inputs never change state; the KILL pid is always the owned one. */
static void t_stale_inputs(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 1200, 4);
    uint64_t s0 = r.st_.stale_inputs;
    struct oc_rec_result x = oc_rec_exited(&r, t, 9999);       /* not our pid */
    CHECK(!x.changed && r.st == OC_REC_READY && r.st_.stale_inputs == s0 + 1);
    x = oc_rec_heartbeat(&r, t + 1, 3, true);                  /* older instance */
    CHECK(!x.changed && r.st_.stale_inputs == s0 + 2);
    CHECK(oc_rec_tick(&r, t + 3 * S + 1).pid == 1200);         /* hang counted from the real hb */
    x = oc_rec_pipeline(&r, t + 3 * S + 2, 4, true);           /* killed: no claims */
    CHECK(!r.pipeline);
    /* Exits for other pids during KILLING are ignored; the owned one is waited for. */
    x = oc_rec_exited(&r, t + 3 * S + 3, 1201);
    CHECK(!x.changed && r.st == OC_REC_KILLING);
    /* Heartbeats in IDLE / BACKOFF are stale. */
    struct oc_rec b = fresh();
    s0 = b.st_.stale_inputs;
    CHECK(!oc_rec_heartbeat(&b, T0, 1, true).changed && b.st_.stale_inputs == s0 + 1);
    CHECK(!oc_rec_exited(&b, T0, 5).changed);
    CHECK(!oc_rec_control_eof(&b, T0).counted);
}

/* Three separate claims, cleared together on failure. */
static void t_three_claims(void)
{
    struct oc_rec r = fresh();
    (void)oc_rec_start(&r, T0);
    (void)oc_rec_tick(&r, T0);
    (void)oc_rec_spawned(&r, T0, 1300, 5);
    (void)oc_rec_pipeline(&r, T0, 5, true);                    /* not ready yet: ignored */
    CHECK(!r.pipeline);
    (void)oc_rec_heartbeat(&r, T0 + 1, 5, true);
    (void)oc_rec_sensor(&r, T0 + 2, 5, true);                  /* no pipeline: ignored */
    CHECK(r.proc_ready && !r.pipeline && !r.sensor_valid);
    (void)oc_rec_pipeline(&r, T0 + 3, 5, true);
    CHECK(r.pipeline && !r.sensor_valid);
    (void)oc_rec_sensor(&r, T0 + 4, 4, true);                  /* stale instance */
    CHECK(!r.sensor_valid);
    (void)oc_rec_sensor(&r, T0 + 5, 5, true);
    CHECK(r.sensor_valid);
    (void)oc_rec_sensor(&r, T0 + 6, 5, false);                 /* SENSOR_FAIL */
    CHECK(r.pipeline && !r.sensor_valid);
    (void)oc_rec_sensor(&r, T0 + 7, 5, true);
    (void)oc_rec_pipeline(&r, T0 + 8, 5, false);               /* SOURCE_DOWN clears both */
    CHECK(!r.pipeline && !r.sensor_valid && r.proc_ready);
    (void)oc_rec_pipeline(&r, T0 + 9, 5, true);
    (void)oc_rec_sensor(&r, T0 + 10, 5, true);
    (void)oc_rec_exited(&r, T0 + 11, 1300);                    /* crash clears everything */
    CHECK(!r.proc_ready && !r.pipeline && !r.sensor_valid);
}

/* A healthy reader reporting a failed or disconnected sensor stays process-
 * ready: no failure is counted, nothing is killed, and STABLE still resets the
 * backoff level after 60 s of process readiness. */
static void t_sensor_failure_not_counted(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 1500, 1);
    (void)oc_rec_exited(&r, t + 1, 1500);                     /* one crash: level 2 */
    CHECK(oc_rec_fails_in_window(&r, t + 1) == 1);
    t = oc_rec_next_deadline(&r);
    (void)oc_rec_tick(&r, t);
    (void)oc_rec_spawned(&r, t, 1501, 2);
    (void)oc_rec_heartbeat(&r, t, 2, true);                   /* DEGRADED counts as ready */
    uint64_t ready = t;
    uint64_t failures0 = r.st_.failures;
    for (uint64_t k = 1; k <= 61; k++) {
        uint64_t now = ready + k * S;
        struct oc_rec_result a = oc_rec_heartbeat(&r, now, 2, true);
        struct oc_rec_result b = oc_rec_sensor(&r, now, 2, false);       /* SENSOR_FAIL */
        struct oc_rec_result c = oc_rec_pipeline(&r, now, 2, (k % 2) == 0); /* flapping */
        struct oc_rec_result d = oc_rec_tick(&r, now);
        CHECK(!a.counted && !b.counted && !c.counted && !d.counted);
        CHECK(a.act == OC_REC_ACT_NONE && b.act == OC_REC_ACT_NONE);
        CHECK(c.act == OC_REC_ACT_NONE && d.act == OC_REC_ACT_NONE);
        CHECK(r.st == OC_REC_READY && r.proc_ready && !r.sensor_valid);
    }
    CHECK(r.st_.failures == failures0);
    CHECK(r.level == 1);                                      /* STABLE despite the sensor */
}

/* Generation time vs receipt time: a heartbeat read late proves liveness only
 * up to when it was sent; future stamps are clamped to receipt; liveness never
 * moves backwards. */
static void t_heartbeat_generation_time(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 1600, 1);                    /* liveness t */
    /* queued: sent at t + 100 ms, read only at t + 2 s (supervisor was blocked) */
    struct oc_rec_result x = oc_rec_heartbeat_at(&r, t + 2 * S, t + 100 * MS, 1, true);
    CHECK(r.last_hb_ns == t + 100 * MS && !x.counted);
    x = oc_rec_tick(&r, t + 2 * S);                            /* > 3 s? no: 1.9 s since sent */
    CHECK(x.act == OC_REC_ACT_NONE && r.st == OC_REC_READY);
    x = oc_rec_tick(&r, t + 100 * MS + 3 * S);                 /* exactly 3 P after SENT: alive */
    CHECK(x.act == OC_REC_ACT_NONE);
    x = oc_rec_tick(&r, t + 100 * MS + 3 * S + 1);             /* receipt time would say alive until t+5 s */
    CHECK(x.act == OC_REC_ACT_KILL && x.reason == OC_REC_R_HANG);

    r = fresh();
    t = bring_up(&r, T0, 1601, 1);
    (void)oc_rec_heartbeat_at(&r, t + S, t + 50 * S, 1, true);  /* future stamp -> receipt */
    CHECK(r.last_hb_ns == t + S);
    (void)oc_rec_heartbeat_at(&r, t + 2 * S, t + 500 * MS, 1, true);   /* older than liveness: kept */
    CHECK(r.last_hb_ns == t + S);
    (void)oc_rec_heartbeat_at(&r, t + 3 * S, t + 2500 * MS, 1, true);
    CHECK(r.last_hb_ns == t + 2500 * MS);

    r = fresh();                                               /* first heartbeat: floor is the spawn */
    (void)oc_rec_start(&r, T0);
    (void)oc_rec_tick(&r, T0);
    (void)oc_rec_spawned(&r, T0 + 10 * MS, 1602, 1);
    (void)oc_rec_heartbeat_at(&r, T0 + S, T0, 1, false);
    CHECK(r.st == OC_REC_UP && r.last_hb_ns == T0 + 10 * MS);
}

static void t_stop(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 1400, 1);
    struct oc_rec_result x = oc_rec_stop(&r, t);
    CHECK(x.to == OC_REC_STOPPING && oc_rec_owns_process(&r) && !r.proc_ready);
    CHECK(oc_rec_tick(&r, t + 10 * S).act == OC_REC_ACT_NONE);  /* no hang kill, no restart */
    x = oc_rec_exited(&r, t + 10 * S, 1400);
    CHECK(x.to == OC_REC_STOPPED && !x.counted && r.st_.failures == 0);
    CHECK(oc_rec_tick(&r, t + 100 * S).act == OC_REC_ACT_NONE);
    /* Stopping during backoff: never spawns again. */
    struct oc_rec b = fresh();
    t = bring_up(&b, T0, 1401, 1);
    (void)oc_rec_exited(&b, t, 1401);
    x = oc_rec_stop(&b, t);
    CHECK(x.to == OC_REC_STOPPED && !oc_rec_owns_process(&b));
    CHECK(oc_rec_tick(&b, t + 3600 * S).act == OC_REC_ACT_NONE);
    /* Stopping a KILL_PENDING child keeps it owned until reaped. */
    struct oc_rec k = fresh();
    t = bring_up(&k, T0, 1402, 1);
    (void)oc_rec_control_eof(&k, t);
    (void)oc_rec_tick(&k, t + 2 * S);
    CHECK(k.st == OC_REC_KILL_PENDING);
    x = oc_rec_stop(&k, t + 2 * S);
    CHECK(x.to == OC_REC_STOPPING && k.pid == 1402);
    CHECK(oc_rec_exited(&k, t + 3 * S, 1402).to == OC_REC_STOPPED);
}

/* The hang that is the 5th failure: kill first, EXHAUSTED only after the reap. */
static void t_exhausted_after_kill(void)
{
    struct oc_rec r = fresh();
    uint64_t t = T0;
    for (int i = 0; i < 4; i++) {
        t = bring_up(&r, t, 1500 + i, 1 + (uint32_t)i);
        (void)oc_rec_exited(&r, t + 1, r.pid);
        t = oc_rec_next_deadline(&r);
    }
    t = bring_up(&r, t, 1600, 9);
    struct oc_rec_result x = oc_rec_tick(&r, t + 3 * S + 1);
    CHECK(x.act == OC_REC_ACT_KILL && x.pid == 1600 && x.fails_in_window == 5 && r.st == OC_REC_KILLING);
    x = oc_rec_exited(&r, t + 3 * S + 5 * MS, 1600);
    CHECK(x.to == OC_REC_EXHAUSTED && !x.counted);
    CHECK(!oc_rec_owns_process(&r) && oc_rec_next_deadline(&r) == UINT64_MAX);
    x = oc_rec_exited(&r, t + 4 * S, 1600);                    /* absorbed */
    CHECK(!x.changed);
}

/* Time going backwards never fires a deadline early; saturating arithmetic. */
static void t_clock_and_counters(void)
{
    struct oc_rec r = fresh();
    uint64_t t = bring_up(&r, T0, 1700, 1);
    (void)oc_rec_tick(&r, t + 2 * S);
    struct oc_rec_result x = oc_rec_tick(&r, t);               /* earlier than seen */
    CHECK(x.act == OC_REC_ACT_NONE && r.st_.clock_regressions == 1);
    x = oc_rec_heartbeat(&r, t, 1, true);                      /* clamped to t + 2 s */
    CHECK(r.last_hb_ns == t + 2 * S);
    CHECK(oc_rec_tick(&r, t + 5 * S).act == OC_REC_ACT_NONE);   /* hang counted from t + 2 s */
    CHECK(oc_rec_tick(&r, t + 5 * S + 1).act == OC_REC_ACT_KILL);
    /* Saturation near the end of time. */
    struct oc_rec e = fresh();
    uint64_t end = UINT64_MAX - 2 * S;
    (void)oc_rec_start(&e, end);
    (void)oc_rec_tick(&e, end);
    (void)oc_rec_spawned(&e, end, 1800, 1);
    CHECK(oc_rec_next_deadline(&e) == UINT64_MAX);             /* end + 5 s saturates */
    CHECK(oc_rec_tick(&e, UINT64_MAX - 1).act == OC_REC_ACT_NONE);
    e.st_.failures = UINT64_MAX;
    e.st_.by_reason[OC_REC_R_CRASH] = UINT64_MAX;
    e.st_.spawns = UINT64_MAX;
    x = oc_rec_exited(&e, UINT64_MAX - 1, 1800);
    CHECK(x.counted && e.st_.failures == UINT64_MAX && e.st_.by_reason[OC_REC_R_CRASH] == UINT64_MAX);
    CHECK(oc_rec_next_deadline(&e) == UINT64_MAX);             /* restart_at saturates */
    /* Backoff level does not grow without bound. */
    struct oc_rec l = fresh();
    l.level = UINT32_MAX;
    t = bring_up(&l, T0, 1900, 1);
    x = oc_rec_exited(&l, t, 1900);
    CHECK(x.next_delay_ms == 30000 && l.level == UINT32_MAX);
}

int main(void)
{
    RUN(t_defaults_and_backoff_sequence);
    RUN(t_start_spawn_ready);
    RUN(t_startup_grace_boundary);
    RUN(t_hang_boundary);
    RUN(t_ready_timeout_boundary);
    RUN(t_crash_backoff_sequence);
    RUN(t_budget_window_boundary);
    RUN(t_restart_storm);
    RUN(t_stable_resets_backoff);
    RUN(t_control_eof_then_reap);
    RUN(t_delayed_termination);
    RUN(t_spawn_failures);
    RUN(t_stale_inputs);
    RUN(t_three_claims);
    RUN(t_sensor_failure_not_counted);
    RUN(t_heartbeat_generation_time);
    RUN(t_stop);
    RUN(t_exhausted_after_kill);
    RUN(t_clock_and_counters);
    if (failures != 0) {
        fprintf(stderr, "test_recovery: %d check(s) failed\n", failures);
        return 1;
    }
    printf("test_recovery: all passed\n");
    return 0;
}
