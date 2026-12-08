#ifndef OC_ROLE_SUPERVISOR_H
#define OC_ROLE_SUPERVISOR_H

/* oc_role_supervisor: `openchair --role supervisor` (S4 slice 4C, issue #16;
 * DESIGN.md §1-§2 Mechanism E, IMPLEMENTATION_NOTES.md §9g).
 *
 * The supervisor starts the hub and both readers as separate processes
 * (oc_spawn_timed, control channel on each child's fd 3), authorizes the
 * readers at the hub over the control channel before they exist, watches
 * every child (waitpid via SIGCHLD, control EOF, heartbeats, events) and
 * records lifecycle evidence in its fallback log (oc_fallback_log).
 *
 * STATUS: S4 complete (slices 1-6; host-tested, SIMULATED). After
 * STARTUP_COMPLETE a failed reader or hub is restarted under oc_recovery, each
 * child with its own backoff and budget ("Reader recovery", "Hub recovery");
 * claims are reconciled from heartbeat level state (IMPLEMENTATION_NOTES §9k);
 * shutdown is orderly with bounded escalation ("Orderly shutdown"); children
 * stop when the supervisor dies ("Supervisor death"). Not here: the
 * supervisor's own restarter (DESIGN.md [REVIEW]).
 *
 * S10.1 (#42): --store-dir and --ui/--ui-in/--ui-out are passed unchanged to
 * every hub instance (the argv is built per spawn), so a replacement hub gets
 * the same store and UI. The hub opens the UI endpoints itself; no child ever
 * uses the supervisor's inherited stdio for the UI. A replacement opens the
 * store only after the previous hub was reaped (oc_recovery: SPAWN only after
 * the reap; a KILL_PENDING hub is never replaced).
 *
 * ---- Startup sequence (each step has a CLOCK_MONOTONIC deadline) ----
 *  1. Draw a nonzero random 64-bit session id (getrandom). Allocate the
 *     reader instances (light, distance) and then the hub's from a per-session
 *     counter: reader identities exist before anything is authorized.
 *  2. Spawn the hub (`--role hub --supervised --instance H`, no test
 *     authorization flags) with oc_spawn_timed(--spawn-timeout-ms). Spawn
 *     success is logged as SPAWN, never as readiness.
 *  3. Wait for HUB PROCESS READINESS: a HEARTBEAT with state READY/DEGRADED
 *     that passes the identity check (session, instance, spawn pid), within
 *     --startup-timeout-ms.
 *  4. Send AUTHORIZE(light, L) and AUTHORIZE(distance, D) with fresh auth_seq
 *     values; re-send an unacknowledged one every 500 ms with the SAME
 *     auth_seq; deadline --ack-timeout-ms. An ACK is applied only if it
 *     passes decode (direction, role), the session check, and matches the
 *     pending request exactly (source, instance, auth_seq); anything else is
 *     logged (ACK_UNMATCHED) and ignored. APPLIED / ALREADY authorizes; any
 *     other result fails startup.
 *  5. Spawn each reader only after ITS matching successful ACK.
 *  6. Wait (--startup-timeout-ms from the last reader spawn) for both readers'
 *     process readiness AND both sources' DATA-PIPELINE recovery (the hub's
 *     SOURCE_UP then FIRST_SAMPLE for the current reader instance). Then
 *     STARTUP_COMPLETE. Sensor validity (SOURCE_VALID) is logged separately
 *     (SENSOR_VALID) and is not required: a LIVE session without working
 *     sensors starts DEGRADED rather than pretending.
 * Any missed deadline, child death, spawn failure, rejected authorization or
 * protocol error during startup is STARTUP_FAILED: every child launched so
 * far is torn down and reaped (see Teardown) and the supervisor exits 4.
 *
 * ---- Reader recovery (S4.5B; IMPLEMENTATION_NOTES §9i) ----
 * Each reader has a struct oc_rec, the single source of restart decisions.
 * The supervisor feeds it once per observation: the reap (oc_rec_exited),
 * control EOF still alive after OC_SUP_EOF_GRACE_MS (oc_rec_control_eof),
 * validated heartbeats (oc_rec_heartbeat; READY/DEGRADED = process-ready), a
 * live reader's FATAL or protocol error (oc_rec_fatal), and time
 * (oc_rec_tick). It executes the actions:
 *   KILL  -> SIGKILL of the reader's OWN unreaped spawn pid only (control
 *            channel closed first); KILL_PENDING is logged and the reader is
 *            never replaced before its reap.
 *   SPAWN -> one replacement attempt at a time: a FRESH instance from the
 *            session counter, AUTHORIZE (fresh auth_seq, re-sent every
 *            OC_SUP_AUTH_RESEND_MS), and the spawn only after the MATCHING
 *            successful ACK. Hub unavailable or silent: deferred, not counted
 *            (RESTART_DEFERRED once); a rejection blocks the reader (hub fault,
 *            not counted) until 5C.
 * Hub reports are kept as per-instance facts and pushed into the policy's
 * pipeline / sensor claims (any arrival order); old-instance events are stale.
 * Process, pipeline and sensor recovery are logged separately (RECOVERED
 * level=process|pipeline|sensor). teardown() stops every policy first, so no
 * exit during shutdown is counted or restarted. The initial startup stays
 * fail-fast: the policy acts only from STARTUP_COMPLETE on.
 *
 * ---- Hub recovery (S4.5C; IMPLEMENTATION_NOTES §9j) ----
 * A counted hub failure voids both sources' pipeline/sensor claims and the
 * storage claim, and marks every surviving reader for re-authorization (same
 * pid and instance). The replacement hub gets a fresh instance; once it is
 * process-ready each pending authorization is sent with a FRESH auth_seq and
 * must be ACKed (matching source, instance, auth_seq) within --ack-timeout-ms.
 * A refusal or a missed deadline is a counted failure of the HUB, never of a
 * reader. Readers that reconnect before authorization are rejected NOT_READY
 * and retry. EXHAUSTED or KILL_PENDING readers are simply not re-authorized.
 * SYSTEM_STATE reports hub/reader readiness, per-source pipeline and sensor
 * claims and storage (n/a, unknown, ok, failed) separately.
 *
 * ---- Bounded waiting ----
 * The loop is one poll() on [signalfd(SIGTERM, SIGINT, SIGCHLD), each live
 * control channel] with a timeout computed from the nearest deadline. A
 * spawn WAITS at most spawn_timeout + 100 + OC_SPAWN_KILL_WAIT_MS ms
 * (oc_spawn_timed; a child that cannot be confirmed dead is tracked as
 * KILL_PENDING and reaped later, never replaced). These are bounds on waiting,
 * NOT an unconditional latency bound: every fallback-log line is written and
 * fdatasync'ed synchronously (oc_fallback_log.h "Blocking"; latency on the
 * Pi's SD card unmeasured [MEASURE]), and system calls such as fork can block
 * in the kernel.
 *
 * ---- Message validation (before any state changes) ----
 * Decode (oc_ctl_chan): framing, version, direction, roles. Then identity
 * (oc_ctl_identity_check): session, the child's current instance, its spawn
 * pid. Then state: messages from a child that is not RUNNING are ignored;
 * hub events naming a reader instance other than the current one are logged
 * as stale and do not change the source's state; heartbeats with a repeated
 * or older hb_seq are ignored, gaps are counted.
 *
 * ---- Logging policy ----
 * Lifecycle evidence goes to the fallback log (synced per line): start,
 * instances, spawns, readiness, authorizations, pipeline/sensor events,
 * child exits (pid, status), degradation, stop. Routine heartbeats are NOT
 * written individually: they update memory, and one HB_SUMMARY line per child
 * is written every --hb-log-ms (default 60000). The log's rate limit is set
 * to two classes (S4.5D). ROUTINE lines (heartbeat summaries, SYSTEM_STATE,
 * sensor/source events, rejected or stale messages, reconciliation notes):
 * 10 events/s, burst 64. CRITICAL lines (failure, kill, KILL_PENDING,
 * EXHAUSTED, recovery, re-authorization, startup, shutdown): their own bucket,
 * 5 events/s, burst 128, and they may borrow routine tokens; a routine flood
 * can never take critical tokens. Critical volume is bounded by the restart
 * budgets (at most 5 counted failures per child per 10 minutes, about 15 lines
 * each). Suppressed events are counted per class (SUPPRESSED critical=,
 * LOG_CLOSE suppressed_critical=). [REVIEW] values.
 * stdout (oc_runlog): STARTUP_COMPLETE / STARTUP_FAILED and SUMMARY
 * (critical), STAT (routine, every --stat-ms).
 *
 * ---- Orderly shutdown (S4.6; SIGTERM/SIGINT, --lifetime-ms, startup failure) ----
 * Every restart policy is stopped first (no exit during shutdown is counted or
 * restarted). Then readers, then the hub:
 *   1. SHUTDOWN (reason NORMAL, grace_ms = --teardown-ms) to each running child,
 *      channel kept open and drained (final reports); a SHUTDOWN that cannot be
 *      sent falls back to control EOF. The hub, stopped last, has read the
 *      readers' BYEs, then finishes its capture and closes the store.
 *   2. Wait up to the grace for the exits; a second SIGTERM/SIGINT ends the
 *      grace at once (SHUTDOWN_FORCED).
 *   3. Still alive (unresponsive, SIGSTOPped, ignoring the request, or already
 *      killed by the policy): SIGKILL (a stopped process cannot ignore it), then
 *      up to OC_SPAWN_KILL_WAIT_MS.
 *   4. Still alive after that (blocked in the kernel): KILL_PENDING, left
 *      unreaped at exit (init adopts it). User space cannot always terminate a
 *      process; this is reported, never claimed as stopped.
 * Outcome (SUPERVISOR_STOP and SUMMARY), every child sampled once when
 * teardown starts: shutdown=clean (each exited 0 by itself, or died of the
 * SIGTERM sent as its stop request because its channel was already closed),
 * unclean (some exited non-zero or died of a signal we did not send),
 * forced (some needed SIGKILL; all reaped) or incomplete (something left
 * KILL_PENDING; exit 4).
 * `degraded=` in SUPERVISOR_STOP / SUMMARY / STAT is HISTORICAL: "degraded at
 * any point in this run" (set by every DEGRADED cause, never cleared). It is
 * not current health; that is the per-child state and SYSTEM_STATE. Note
 * (PR #50 review R2): today a distance reader's SENSOR_FAIL also covers a
 * VL6180X "no target", so one lift-off sets it; the distance hardware-health
 * classifier is a required consolidation task (IMPLEMENTATION_NOTES 9o).
 *
 * ---- Supervisor death (S4.6) ----
 * Children notice an unexpected supervisor death (even SIGKILL) by control EOF
 * (the kernel closes the socketpair) and, for a child not reading its channel,
 * by the parent-death signal SIGTERM set in oc_spawn; both lead to an orderly
 * stop. A SIGSTOPped child cannot act on either until it is continued.
 *
 * ---- Signals ----
 * SIGTERM, SIGINT and SIGCHLD are blocked and read from a signalfd; SIGPIPE
 * is blocked for the supervisor's own writes (oc_signalfd_open) and every
 * socket send uses MSG_NOSIGNAL; the fallback log protects its own stderr
 * writes (oc_fallback_log.h "SIGPIPE"). SIGCHLD is reset to SIG_DFL at start
 * (an inherited SIG_IGN would make the kernel reap children behind our back,
 * which oc_spawn forbids). Nothing else reaps children.
 *
 * Exit codes: 0 stopped on request (even if DEGRADED: the SUMMARY says so;
 * shutdown clean, unclean or forced), 2 usage, 3 configuration (log directory
 * unusable), 4 startup failure, runtime failure, or an incomplete shutdown
 * (a child left KILL_PENDING). */

#include <stddef.h>
#include <stdint.h>

#include "oc_role.h"

#define OC_SUP_STARTUP_TIMEOUT_MS 10000u
#define OC_SUP_ACK_TIMEOUT_MS 2000u
#define OC_SUP_SPAWN_TIMEOUT_MS 2000u
#define OC_SUP_TEARDOWN_MS 3000u
#define OC_SUP_HB_LOG_MS 60000u
#define OC_SUP_AUTH_RESEND_MS 500u
#define OC_SUP_EOF_GRACE_MS 200u   /* control EOF -> wait this long for the exit status */
#define OC_SUP_LOG_BURST 64u    /* routine class (S4.5D: back from 256) */
#define OC_SUP_LOG_CRIT_BURST 128u   /* S4.5D critical class [REVIEW] */
#define OC_SUP_LOG_CRIT_RATE 5u      /* S4.5D critical class, per second [REVIEW] */
#define OC_SUP_CRITICAL_MS 500

/* C2 (S10.1-S10.3 review R3): smallest nonzero --child-stat-ms. Evaluation and
 * soak runs require a nonzero value (tools/eval/README.md, tools/soak). */
#define OC_SUP_CHILD_STAT_MIN_MS 100u

struct oc_sup_opts {
    enum oc_input_mode input;
    const char *runtime_dir;            /* absolute; passed to the children */
    const char *log_dir;                /* absolute; fallback log directory */
    const char *capture_dir;            /* optional, passed to the hub */
    uint32_t capture_ms, capture_arm_timeout_ms;
    const char *i2c_dev;                /* optional, passed to LIVE readers */
    const char *child_exe;              /* testing: exec this instead of /proc/self/exe */
    uint64_t lifetime_ms;               /* 0 = until SIGTERM/SIGINT */
    uint32_t stat_ms;                   /* 0 = no STAT lines */
    uint32_t child_stat_ms;             /* S10.3: --stat-ms passed to every child (0 = none; else >= 100, C2) */
    uint32_t heartbeat_ms;              /* children's heartbeat period */
    uint32_t startup_timeout_ms, ack_timeout_ms, spawn_timeout_ms, teardown_ms, hb_log_ms;
    /* S4.5B reader recovery policy (oc_recovery.h); 0 = the policy default.
     * [REVIEW] tuning values; the tests shorten them. */
    uint32_t restart_backoff_ms, restart_backoff_cap_ms, restart_grace_ms, restart_ready_ms;
    /* S10.1 (#42): forwarded unchanged to every hub instance (so they survive
     * hub recovery). store_dir: the hub's result store (excludes capture_dir).
     * ui: enum oc_ui_kind; with a UI, ui_in and ui_out are required: the hub
     * opens these dedicated endpoints itself and never uses the supervisor's
     * inherited stdio for the UI. */
    const char *store_dir;
    uint8_t ui;
    const char *ui_in, *ui_out;
    /* Stage 2C: with ui pitft|pitft3, ui_fb and ui_gpio are required instead
     * of ui_in/ui_out and forwarded unchanged to every hub instance. */
    const char *ui_fb, *ui_gpio;
};

/* Parses `openchair --role supervisor ...`. 0 or -EINVAL with a message. */
int oc_sup_parse(int argc, char **argv, struct oc_sup_opts *o, char *err, size_t errcap);

/* Entry point from oc_role_main for argv[2] == "supervisor". */
int oc_role_supervisor_main(int argc, char **argv);

int oc_supervisor_run(const struct oc_sup_opts *o);

#endif
