#ifndef OC_RECOVERY_H
#define OC_RECOVERY_H

/* oc_recovery: the supervisor's per-child recovery policy and state machine
 * (S4 slice 5A, issue #16; DESIGN.md §2 Mechanism E, §3 failure table).
 *
 * PURE LOGIC: no system calls, no clock reads, no allocation. Every input
 * carries the caller's CLOCK_MONOTONIC time in nanoseconds, so behaviour is
 * deterministic and testable at exact deadline boundaries. The module never
 * spawns or signals anything: it returns an ACTION (spawn, or kill an OWNED
 * pid) that the supervisor executes and then reports back. Integration into
 * the supervisor is slice 5B (readers) and 5C (hub).
 *
 * ---- Policy (defaults; all [REVIEW] except where DESIGN.md fixes them) ----
 *   heartbeat period P          1000 ms (DESIGN: 1 Hz [TARGET])
 *   HANG                        no valid heartbeat for MORE than 3 x P after the
 *                               last one (DESIGN: 3 missed heartbeats): at
 *                               last + 3P the child is still alive, at
 *                               last + 3P + 1 ns it is hung. Applies from the
 *                               first valid heartbeat on, in every state.
 *   STARTUP GRACE               the first valid heartbeat must arrive within
 *                               5000 ms of a successful spawn (hang detection
 *                               cannot apply before there is a heartbeat).
 *   READY TIMEOUT               process readiness (heartbeat state READY or
 *                               DEGRADED) within 10000 ms of the spawn.
 *   KILL WAIT                   after SIGKILL, termination is expected within
 *                               1000 ms; otherwise KILL_PENDING (below).
 *   BACKOFF                     before the n-th consecutive restart:
 *                               min(1 s x 2^(n-1), 30 s) = 1, 2, 4, 8, 16, 30,
 *                               30 ... s (DESIGN: 1 s to 30 s). The level n
 *                               resets to 1 once the child has stayed process-
 *                               ready for 60 s (STABLE) [REVIEW].
 *   RESTART BUDGET              5 failures within any 10-minute window
 *                               (DESIGN: "after 5 failures in 10 minutes the
 *                               child stays down"): the failure that makes the
 *                               count reach 5 within the last 600 s puts the
 *                               child in EXHAUSTED and it is NOT restarted.
 *                               So at most 4 restarts happen per window.
 *
 * ---- Which failures count (exactly one count per incident) ----
 * Counted, at the moment of DETECTION:
 *   CRASH         the owned child exited (any status, including exit 0)
 *                 while the policy expected it to run
 *   CONTROL_EOF   its control channel closed while it was still alive
 *   HANG          no valid heartbeat for more than 3 x P
 *   NO_HEARTBEAT  no first heartbeat within the startup grace
 *   NOT_READY     no process readiness within the ready timeout
 *   SPAWN_FAILED  the spawn itself failed (exec failure, timeout, ...)
 *   FATAL         the child reported a fatal error / protocol error (5B)
 * NOT counted: exits while the supervisor is stopping; the later exit of a
 * child we already killed for a counted reason (the incident was counted
 * when detected); KILL_PENDING time; stale reports about older instances.
 *
 * ---- When the budget resets ----
 * It is a SLIDING window: each failure stops counting exactly 600 s after it
 * was detected (a failure detected at t counts while now < t + 600 s). There
 * is no other reset. EXHAUSTED is terminal for this supervisor run: the child
 * stays down until the supervisor itself is restarted (operator / systemd).
 * The backoff LEVEL (not the budget) resets after STABLE.
 *
 * ---- States ----
 *   IDLE          never started
 *   BACKOFF       waiting until restart_at; no process exists (the previous
 *                 one was reaped, or a spawn failed without creating one)
 *   STARTING      spawned (exec succeeded), no valid heartbeat yet
 *   UP            valid heartbeats, not yet process-ready (STARTING state)
 *   READY         process-ready (heartbeat READY or DEGRADED)
 *   KILLING       SIGKILL requested for a counted failure; awaiting the reap
 *   KILL_PENDING  not reaped within the kill wait (e.g. blocked in the
 *                 kernel); waits for the reap for as long as it takes
 *   EXHAUSTED     restart budget used up; stays down (terminal)
 *   STOPPING      the supervisor is stopping; nothing is restarted
 *   STOPPED       stopping, and the child is gone
 *
 * ---- Transitions (input -> action) ----
 *   IDLE      --start-->                 BACKOFF(restart_at = now)  -> SPAWN at once
 *   BACKOFF   --tick, now>=restart_at--> (action SPAWN; the caller reports)
 *             --spawned(pid,inst)-->     STARTING
 *             --spawn_failed(no pid)-->  count; BACKOFF(next delay) | EXHAUSTED
 *             --spawn_failed(pid)-->     count; KILL_PENDING(pid)   (oc_spawn_timed
 *                                        handed us an unconfirmed child)
 *   STARTING  --heartbeat-->             UP, or READY if the state is ready
 *             --tick, grace passed-->    count NO_HEARTBEAT; KILLING  -> KILL(pid)
 *   UP        --heartbeat ready-->       READY
 *             --tick, ready timeout-->   count NOT_READY; KILLING  -> KILL(pid)
 *   UP/READY  --tick, hang-->            count HANG; KILLING  -> KILL(pid)
 *   STARTING/UP/READY
 *             --control_eof-->           count CONTROL_EOF; KILLING -> KILL(pid)
 *             --fatal-->                 count FATAL; KILLING -> KILL(pid)
 *             --exited(pid)-->           count CRASH; BACKOFF(next) | EXHAUSTED
 *   KILLING   --exited(pid)-->           BACKOFF(next) | EXHAUSTED (no new count)
 *             --tick, kill wait passed-->KILL_PENDING
 *   KILL_PENDING --exited(pid)-->        BACKOFF(next) | EXHAUSTED (no new count)
 *   any live state --stop-->             STOPPING (-> KILL(pid) only via the
 *                                        caller's own teardown, not here)
 *   STOPPING  --exited(pid)-->           STOPPED
 *   EXHAUSTED/STOPPED: nothing happens any more (exits are still absorbed).
 * The next delay is computed when the failure is handled; restart_at is
 * measured from the moment the process is known to be GONE (reaped), so a
 * KILL_PENDING child delays its restart for as long as it stays unreaped.
 *
 * ---- Safety rules ----
 *   - NEVER REPLACE AN UNREAPED CHILD: SPAWN is only ever returned from
 *     BACKOFF, which is entered only after the owned pid was reaped, or after
 *     a spawn that created no process.
 *   - SIGNAL ONLY OWNED PIDS: the pid in a KILL action is always the one the
 *     caller reported from its own spawn result (spawned / spawn_failed). Pids
 *     carried in control messages never enter this module; an exit report for
 *     any other pid is ignored (counted as stale).
 *   - STALE INPUT: heartbeats and pipeline/sensor reports name an instance;
 *     anything for an instance other than the current one is ignored and
 *     counted, and changes nothing.
 *   - TIME: a `now` earlier than the latest time seen is treated as that
 *     latest time (deadlines never move backwards); deadline arithmetic
 *     saturates instead of wrapping; counters saturate.
 *
 * ---- Three separate claims (IMPLEMENTATION_NOTES §9f) ----
 *   proc_ready     process readiness: state READY (heartbeat READY/DEGRADED)
 *   pipeline       data-pipeline availability for a reader (hub SOURCE_UP +
 *                  FIRST_SAMPLE for the current instance), reported by 5B/5D
 *   sensor_valid   valid sensor data (hub SOURCE_VALID), reported by 5B/5D
 * All three are cleared whenever the child fails, is killed or restarts, so
 * no stale sensor or positioning validity survives a failure. pipeline and
 * sensor_valid can only be set while the child is process-ready, and
 * sensor_valid only while the pipeline is available.
 *
 * PROCESS HEALTH IS NOT SENSOR HEALTH. The restart budget and the STABLE
 * backoff reset follow process readiness only. A healthy reader that keeps
 * heartbeating while reporting a disconnected or failed sensor (heartbeat
 * DEGRADED, SENSOR_FAIL, SOURCE_DOWN) is process-ready: pipeline/sensor
 * reports only change the pipeline and sensor_valid claims, never count a
 * failure, never kill, and never block STABLE. Restarting a process cannot
 * reconnect a sensor; the reader's own retry loop and the honest degraded
 * report handle that (DESIGN.md §3).
 *
 * Ownership: the caller owns the struct; nothing is allocated. */

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#define OC_REC_MAX_FAILS 5u              /* budget: failures per window that exhaust */
#define OC_REC_WINDOW_MS 600000u         /* 10 minutes */

struct oc_rec_cfg {
    uint32_t heartbeat_ms;               /* P; 0 -> 1000 */
    uint32_t missed_heartbeats;          /* 0 -> 3 */
    uint32_t startup_grace_ms;           /* 0 -> 5000 */
    uint32_t ready_timeout_ms;           /* 0 -> 10000 */
    uint32_t kill_wait_ms;               /* 0 -> 1000 */
    uint32_t backoff_initial_ms;         /* 0 -> 1000 */
    uint32_t backoff_cap_ms;             /* 0 -> 30000 */
    uint32_t stable_ms;                  /* 0 -> 60000 */
};

enum oc_rec_state {
    OC_REC_IDLE = 0,
    OC_REC_BACKOFF,
    OC_REC_STARTING,
    OC_REC_UP,
    OC_REC_READY,
    OC_REC_KILLING,
    OC_REC_KILL_PENDING,
    OC_REC_EXHAUSTED,
    OC_REC_STOPPING,
    OC_REC_STOPPED
};

enum oc_rec_reason {
    OC_REC_R_NONE = 0,
    OC_REC_R_CRASH,
    OC_REC_R_CONTROL_EOF,
    OC_REC_R_HANG,
    OC_REC_R_NO_HEARTBEAT,
    OC_REC_R_NOT_READY,
    OC_REC_R_SPAWN_FAILED,
    OC_REC_R_FATAL,
    OC_REC_R_KILL_TIMEOUT,               /* KILLING -> KILL_PENDING (not a new failure) */
    OC_REC_R_STARTED,
    OC_REC_R_HEARTBEAT,
    OC_REC_R_READY,
    OC_REC_R_STABLE,
    OC_REC_R_REAPED,
    OC_REC_R_BACKOFF_DONE,
    OC_REC_R_STOP
};

enum oc_rec_action_kind {
    OC_REC_ACT_NONE = 0,
    OC_REC_ACT_SPAWN,                    /* spawn a new instance now, then report */
    OC_REC_ACT_KILL                      /* send SIGKILL to action.pid (an owned pid) */
};

/* What one input did. `changed` is true when the state changed; the caller
 * logs (from -> to, reason) and executes `act`. */
struct oc_rec_result {
    enum oc_rec_action_kind act;
    pid_t pid;                           /* KILL: the owned pid; else -1 */
    bool changed;
    enum oc_rec_state from, to;
    enum oc_rec_reason reason;
    bool counted;                        /* this input counted a failure */
    uint32_t fails_in_window;            /* after this input */
    uint64_t next_delay_ms;              /* BACKOFF entered: the delay chosen */
};

struct oc_rec_stats {
    uint64_t failures;                   /* every counted failure, saturating */
    uint64_t by_reason[OC_REC_R_FATAL + 1];
    uint64_t restarts;                   /* successful spawns after the first */
    uint64_t spawns;
    uint64_t stale_inputs;               /* wrong pid / instance, or not applicable */
    uint64_t clock_regressions;
};

struct oc_rec {
    struct oc_rec_cfg cfg;               /* defaults applied */
    enum oc_rec_state st;
    pid_t pid;                           /* owned pid while a process may exist, else -1 */
    uint32_t instance;                   /* current instance (valid once spawned) */
    bool have_instance;
    uint64_t now_max;                    /* latest time seen (monotonic clamp) */
    uint64_t spawn_ns, last_hb_ns, ready_ns, kill_ns, restart_at_ns;
    bool have_hb;
    uint32_t level;                      /* backoff level n for the next restart (1-based) */
    uint64_t fail_ns[OC_REC_MAX_FAILS];  /* detection times of the most recent failures (ring) */
    uint32_t fail_count;                 /* entries used in fail_ns (<= OC_REC_MAX_FAILS) */
    uint32_t fail_head;
    bool exhaust_after_reap;             /* the counted failure exhausted the budget; decide at reap */
    bool proc_ready, pipeline, sensor_valid;
    enum oc_rec_reason last_failure;
    struct oc_rec_stats st_;
};

/* Applies defaults (0 fields) and sets IDLE. */
void oc_rec_init(struct oc_rec *r, const struct oc_rec_cfg *cfg);

/* IDLE -> BACKOFF with restart_at = now (the caller then gets SPAWN from tick). */
struct oc_rec_result oc_rec_start(struct oc_rec *r, uint64_t now_ns);

/* Deadlines: backoff expiry (SPAWN), startup grace, ready timeout, hang, kill
 * wait, stability. Call whenever time passes; idempotent at a given time. */
struct oc_rec_result oc_rec_tick(struct oc_rec *r, uint64_t now_ns);

/* Reports of what the caller did / observed. pid is from the caller's own
 * spawn result (spawned / spawn_failed) or its own waitpid (exited). */
struct oc_rec_result oc_rec_spawned(struct oc_rec *r, uint64_t now_ns, pid_t pid, uint32_t instance);
struct oc_rec_result oc_rec_spawn_failed(struct oc_rec *r, uint64_t now_ns, pid_t unconfirmed_pid);
struct oc_rec_result oc_rec_exited(struct oc_rec *r, uint64_t now_ns, pid_t pid);

/* Control-channel observations (already decoded and identity-checked by the
 * caller; the instance is checked here against the current one). */
struct oc_rec_result oc_rec_heartbeat(struct oc_rec *r, uint64_t now_ns, uint32_t instance, bool ready_state);
/* (S4.5B) As oc_rec_heartbeat, with the heartbeat's GENERATION time sent_ns
 * (the child's CLOCK_MONOTONIC stamp; same clock as now_ns on one host). The
 * liveness time used for hang detection is sent_ns clamped to
 * [previous liveness time (or the spawn time), now_ns]: a heartbeat that sat
 * queued while the supervisor was blocked proves liveness only up to when it
 * was SENT, so queued heartbeats cannot mask a genuine hang; a future stamp
 * gains nothing. oc_rec_heartbeat(r, now, ...) == oc_rec_heartbeat_at(r, now,
 * UINT64_MAX, ...), i.e. liveness = the (monotonic-clamped) receipt time.
 * Readiness (ready_ns, STABLE) is measured from receipt. */
struct oc_rec_result oc_rec_heartbeat_at(struct oc_rec *r, uint64_t now_ns, uint64_t sent_ns, uint32_t instance,
                                         bool ready_state);
struct oc_rec_result oc_rec_control_eof(struct oc_rec *r, uint64_t now_ns);
struct oc_rec_result oc_rec_fatal(struct oc_rec *r, uint64_t now_ns, uint32_t instance);

/* Reader data claims from validated hub events (5B/5D). Ignored unless the
 * instance is current and the prerequisites hold (see header comment). */
struct oc_rec_result oc_rec_pipeline(struct oc_rec *r, uint64_t now_ns, uint32_t instance, bool up);
struct oc_rec_result oc_rec_sensor(struct oc_rec *r, uint64_t now_ns, uint32_t instance, bool valid);

/* The supervisor is stopping: no further restarts. */
struct oc_rec_result oc_rec_stop(struct oc_rec *r, uint64_t now_ns);

/* Earliest absolute time at which oc_rec_tick may act, or UINT64_MAX. */
uint64_t oc_rec_next_deadline(const struct oc_rec *r);

/* Failures counted within the window ending at now_ns. */
uint32_t oc_rec_fails_in_window(const struct oc_rec *r, uint64_t now_ns);

/* The delay for backoff level n (1-based): min(initial x 2^(n-1), cap). */
uint64_t oc_rec_backoff_ms(const struct oc_rec_cfg *cfg, uint32_t level);

/* True if a process may exist for this child (a pid is owned and unreaped). */
bool oc_rec_owns_process(const struct oc_rec *r);

const char *oc_rec_state_name(enum oc_rec_state s);
const char *oc_rec_reason_name(enum oc_rec_reason r);

#endif
