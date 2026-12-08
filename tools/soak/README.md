# Soak runner and verdict (S10.4, #43)

Tooling for the CS370 Section 3.4 unattended soak. Python 3 standard library
only; it runs beside the product and implements no graded mechanism. It
reuses `tools/eval` (`ocmon` for `/proc` samples, `ocinject` for pidfd fault
injection, `oclog` and `mech_e.analyze_trial` for the fallback log). The
measured system is the C supervisor, hub and readers.

**Status.** Host-tested with SIMULATED input only. Nothing here has run on
the Raspberry Pi. A SIMULATED or rehearsal run is never soak evidence. Under
the final integration acceptance gate (IMPLEMENTATION_NOTES section 27, E),
the graded run starts only after the final integrated build has passed
acceptance review.

| File | Role |
|---|---|
| `ocsoak.py` | `start` / `resume` / `stop`: launch, collect, monitor, inject, guard disk, stop, finalize |
| `soak_verdict.py` | offline checks over a finalized run directory; `make soakcheck RUN=...` |
| `buildinfo.sh` | `BUILDINFO` for `make release` |
| `smoke.py` | `make soak-smoke`: short SIMULATED process-level test (about 3 min) |
| `tests/` | `make test-soaktools` (deterministic; synthetic run directories) |
| `../../deploy/` | `openchair-run.sh` (the single launcher, with the instance lock), `openchair.env.example`, `openchair.service` |

## Modes

| | graded (`--graded`) | rehearsal (`--rehearsal`) |
|---|---|---|
| Input | `OC_INPUT=live` required | any (host: `sim`) |
| Plan | fixed: stop 48 h 30 min after `STARTUP_COMPLETE`; pass needs >= 48 h | `--duration-s` (default 1 h) |
| Faults | 8 h light SIGKILL, 20 h distance SIGKILL, 32 h light SIGSTOP, 40 h hub SIGKILL | default 10, 25, 40, 50 min (same kinds), or `--schedule comp:kind:s,...` |
| Build | identified clean build required (`BUILDINFO`: `dirty=0`, binary hash, checkout at the same commit with no modified tracked files) | recorded; problems reported |
| Storage rate | `--expected-bytes-per-hour` required (measured in a rehearsal) | default 8 MiB/h placeholder |
| UI | `OC_UI=pitft` or `pitft3` with `OC_UI_FB` and `OC_UI_GPIO` (physical PiTFT; `cli`/`cli3` refused); verdict `physical_ui` needs `UI_START mode=pitft*` for every hub instance and no `UI_FAIL`; headless only with `--headless-approved` | headless allowed (`physical_ui` REVIEW) |
| Rate basis | `--expected-rate-basis measured\|upper-bound` required (recorded in `run.json`; an estimate is never labelled measured) | - |
| Verdict | `PASS` / `FAIL` / `INCOMPLETE` / `REVIEW` | always `REHEARSAL-...` |

The course requires at least one injected fault. The four planned faults are
project-specific, stronger evidence. They are spaced far beyond the
supervisor's 10-minute restart window, so each is an isolated failure.

## Launch, identity and time

- The runner starts `deploy/openchair-run.sh` with `meta/openchair.env`. This is the given configuration with only `OC_LOG_DIR` replaced by `RUN/app-log`. Systemd uses the same launcher and configuration.
- **Instance lock.** The launcher takes a non-blocking `flock` on `OC_LOCK` and execs the supervisor, which inherits the locked descriptor. The lock is held for the supervisor's lifetime; children close every fd >= 4. A concurrent launch (systemd, or a second soak) exits 75 and nothing starts. `oc_store` itself has no lock.
- **No lifetime limit.** The launcher never passes `--lifetime-ms`, whose maximum of 24 h would end a 48 h run. The runner checks the command line and stops the supervisor with SIGTERM at the planned time.
- **Survives the runner.** The supervisor runs in its own session. Its stdout and stderr are appended directly to `raw/supervisor.{stdout,stderr}`, so a runner crash or hangup neither signals it nor blocks its output. Direct file output avoids pipe backpressure, but it does not remove disk I/O latency or failure.
- **Clock.** All durations use CLOCK_MONOTONIC of one boot. The graded duration is measured from the fallback log's `STARTUP_COMPLETE` to `SUPERVISOR_STOPPING`, never from runner launch.
- **Run identity.** `meta/run.json` (written once) records run ID, boot ID, build facts, binary and launcher hashes, host facts and the plan. Each runner generation (`gen`) writes a monitor header carrying the boot ID.
- **Signals.** Every signal to the supervisor or a child goes through a pidfd after the identity is re-checked. Without pidfd support the injector fails closed and `start` refuses the run.
- **Runner errors.** Each loop step (collection, faults, monitor, disk, heartbeat, stop) is guarded on its own. A failure is recorded as `RUNNER_ERROR` (best effort) and the loop continues, so the planned stop still happens; the verdict lists runner errors as REVIEW.

## Run directory

```
RUN/meta/run.json, openchair.env, BUILDINFO
RUN/raw/runner.jsonl      LAUNCH, STARTUP, DISK, RUNNER_HB, ATTACH, STOP, SIGNAL_SENT, SUPERVISOR_EXIT, DISK_FINAL, FINALIZED
RUN/raw/injections.jsonl  ATTEMPT, POSTPONED, SKIPPED + ocinject records
RUN/raw/monitor.jsonl     ocmon samples (+ one header per runner generation)
RUN/raw/flog/             hard links, one per fallback-log inode ever seen
RUN/raw/supervisor.stdout, supervisor.stderr   (UI_FAIL and every child report line)
RUN/app-log/              the supervisor's --log-dir
RUN/SHA256SUMS            written once at finalization over meta/, raw/, app-log/
RUN/derived/              verdict output only (regenerable)
RUN/runner.lock           one runner per run
```

## Evidence preservation and its limits

- **Rotation.** The fallback log rotates within 4 x 4 MiB and discards its oldest file. Every 5 s the runner `link(2)`s each managed name into `raw/flog/` and keeps one link per inode.
  - Linking by name means a rename between listing and linking cannot attach the wrong file. Whatever is linked is a real log inode, and duplicates are dropped by inode.
  - A link keeps the data after rotation discards the name.
  - The run directory and `app-log` must share one filesystem; this is checked at start.
- **Periodic collection does not guarantee capture.** If more rotations than the log keeps happen within 5 s (a log storm), an inode can be discarded unseen. This is detected, not prevented: the verdict requires contiguous sequence numbers from `LOG_OPEN` to `LOG_CLOSE`, and any gap makes the run INCOMPLETE.
- **Final collection.** After the supervisor exits, the runner collects again (the log is closed), records `DISK_FINAL` and `FINALIZED`, and writes `SHA256SUMS`. Raw files are never rewritten; the verdict writes only `derived/`.

## Resume and interruption

- **Reattachment.** `ocsoak.py resume RUN` reattaches only if the boot ID and the supervisor's PID and starttime are unchanged. It never relaunches. Otherwise:
  - a reboot is recorded as `DISCONTINUITY` and the run FAILS;
  - a supervisor that is already gone is recorded with an unavailable exit status.
- **Repeats.** An `ATTEMPT` record is written and fsynced before each injection, and a fault with an `ATTEMPT` is never injected again. An `ATTEMPT` with no outcome record is `FAULT_OUTCOME_UNKNOWN`, and the verdict reports it INCOMPLETE.
- **One runner per run.** `RUN/runner.lock` admits a single runner.
- **Stop.** STOP is recorded once; its SIGTERM is retried every 5 s until delivered. A delivered STOP is never sent again after a resume, because a second SIGTERM would force the supervisor's shutdown; a recorded but undelivered one is re-sent (`STOP_NOT_DELIVERED`). An operator stop (`ocsoak.py stop`) is shown as REVIEW.
- **Interrupted collection.** A `.tmp-` link left by a runner killed between link and rename is adopted at resume, never deleted.
- **Exit status.** A resumed runner is not the supervisor's parent, so it cannot observe the exit status. It records `source=unavailable`, never an invented value, and the verdict's orderly-end check is INCOMPLETE. In practice, an interrupted runner turns a graded run INCOMPLETE.

## Disk guard (risk mitigation, not a guarantee)

- **At start.** Free space must cover `reserve + 2 x expected_rate x planned_duration`. The graded rate is measured in a rehearsal and includes run directory and store growth.
- **Every 60 s.** The runner computes run-directory plus store consumption (each inode counted once), the growth rate over the last hour, and free space.
  - Free space below the projection plus reserve records `warn_projection`.
  - Growth above 10x the expected rate records `warn_rate`.
  - Free space below the reserve (default 1 GiB) stops the application in order (`STOP reason=DISK_GUARD`), and the verdict FAILS.
- **Limits.** A sudden storm between two checks can still reach ENOSPC. The fallback log's own bound (16 MiB) and the supervisor's routine-line drops limit how fast that can happen. The runner's own output is small: about 4 monitor records every 10 s and a few runner records per 5 minutes.

## Verdict criteria

Statuses: PASS, FAIL, INCOMPLETE (evidence missing or not continuous), REVIEW
(needs a human decision), WARN (performance only). Each verdict is the worst
of its checks (FAIL > INCOMPLETE > REVIEW > PASS). A missing observation is
never treated as a healthy one.

**Course requirements (CS370 3.4 and 12)**

| Check | Passes when |
|---|---|
| `evidence_integrity` | `SHA256SUMS` verifies; required raw files present; one run ID everywhere |
| `timestamped_startup` | `SUPERVISOR_START` and `STARTUP_COMPLETE` of the launched supervisor, with mono and wall time |
| `continuous_duration` | one boot ID, one supervisor session, no discontinuity; contiguous log sequence; `SUPERVISOR_STOPPING - STARTUP_COMPLETE >= 48 h` (rehearsal: its plan); the runner's STOP and the log agree within 5 s |
| `hourly_heartbeats` | for hub, light and distance, `HB_SUMMARY` coverage with lead, every gap and tail each <= 3600 s, measured from `STARTUP_COMPLETE` to `SUPERVISOR_STOPPING` |
| `process_liveness` | every `HB_SUMMARY` carries state, age, RSS and counters |
| `resident_memory` | children: `rss_kib` in every `HB_SUMMARY`; supervisor: `/proc` samples within 15 min of both ends |
| `cumulative_counts` | `HB_SUMMARY` counters never decrease within an instance (the hub's `c4` is status bits, exempt); `SUPERVISOR_COUNTERS` present |
| `injected_fault_recovered` | at least one delivered fault recovered by the workload's criterion (below; `mech_e` RECOVERED with `require_service`), with a visible `DEGRADED` between injection and recovery, a later `SYSTEM_STATE` showing every readiness token of the workload, and `STORE_RECOVER` for a hub fault |
| `orderly_end` | `SUPERVISOR_STOP exit=0 shutdown=clean failed=0`; no `SHUTDOWN_FORCED`; the last event is `LOG_CLOSE`; supervisor exit status 0 observed by `waitpid` (unavailable: INCOMPLETE) |

**Project acceptance (ours)**

| Check | Passes when |
|---|---|
| `graded_configuration` | graded mode, LIVE input, `STARTUP_COMPLETE origin=LIVE`, no build problems, binary unchanged at the end, physical UI or approved headless deviation, workload `fixed-target` |
| `storage_finalization` | Stage 2B: the supervisor's `STORAGE_FINAL status=closed` (or `open`) with `final_heartbeat=1` (a health summary) AND the hub's own `STORE_CLOSE rc=0 … inst=N` in `raw/supervisor.stdout` from the SAME hub instance N as `STORAGE_FINAL` (direct close evidence; a close by an earlier instance, or without `inst=`, does not count). FAIL: `status=failed`, `storage=failed`, any `STORE_FAIL`, a non-zero `rc` on any `STORE_CLOSE` line, or `n/a` with a configured store. INCOMPLETE (never a pass): no `STORAGE_FINAL`, `unconfirmed`, `final_heartbeat=0`, or no `STORE_CLOSE rc=0` from the final hub instance. Results refused at the evidence cap are reported as `diag_quota` in the detail (not a failure). Exit status 0 alone is never storage finalization (the hub exits 0 after a failed close) |
| `all_planned_faults` | every planned fault delivered exactly once and recovered as above. Duplicate, skipped, failed or not attempted: FAIL. Unknown outcome: INCOMPLETE |
| `no_unexplained_restarts` | every `SPAWN` during the run is a planned fault's replacement (otherwise REVIEW); no `RESTART_EXHAUSTED` |
| `monitor_coverage` | supervisor `/proc` samples cover both ends within 15 min; gaps over 5 min listed; a gap over 60 min: INCOMPLETE |
| `runner_continuity_and_disk` | no disk-guard stop (FAIL); no collector error or unknown fault outcome (INCOMPLETE); resumes, operator stops and runner errors listed (REVIEW) |

**Workload and recovery levels (Stage 2B).** Healthy operation never needs a
distance target: a working VL6180X with nothing in front of it gives NO_RANGE
samples (healthy hardware, no valid measurement; `reader_d=ok valid_d=0`), so
`SYSTEM_STATE ... complete` (which needs both measurements valid) is not a
health criterion. `SYSTEM_STATE` carries `service=ok|partial`: every process
ready, both pipelines up, both readers' hardware healthy on current-instance
evidence, storage ok or n/a. A run declares its unattended workload
(`--workload`, recorded in `meta/run.json`; `ocsoak.WORKLOADS`):

| Workload | Use | Fault injection waits for | Every fault must show |
|---|---|---|---|
| `fixed-target` | GRADED (default, required): a static, rigidly mounted matte target inside the placement window in front of the VL6180X; the light sensor in steady ambient light; no LED or controller; automatic LIVE diagnosis stays disabled | `service=ok valid_l=1 valid_d=1` on one line | service recovery AND valid-measurement recovery (`SENSOR_VALID`) of both readers |
| `no-target` | rehearsals only: nothing in front of the VL6180X | `service=ok valid_l=1` | service recovery; valid-measurement recovery of the light reader only. The distance reader's recovery is reported as `recovery_level=service`, never as valid-measurement recovery |

A run without a declared workload is held to `fixed-target`. Each fault row
records `recovery_required`, `recovery_level`, `valid_ms` and `service_ms`, so
hardware/service recovery and valid-measurement recovery are never confused.
Controlled Mechanism E experiments (`tools/eval/mech_e.py` defaults) keep
valid-measurement recovery as their only criterion.

**Performance targets and warnings** (never change the verdict): RSS against
DESIGN limits (readers 8 MiB, hub 32 MiB), CPU per sample, supervisor fd and
RSS growth, `HB_SUMMARY` gaps over twice the configured interval, measured
storage rate (`evidence_bytes_per_hour`), and the `UI_FAIL` count.

## Tests

- `make test-soaktools` (deterministic): Stage 2B readiness by workload (no target, `complete` without `service=ok`, whole-word tokens, settle window), service versus valid-measurement recovery, graded workload, and storage finalization (missing, unconfirmed, failed, no direct close, `n/a`); duration and heartbeat boundaries; monitor gaps and missing ends; unrecovered, undegraded, duplicate, skipped and unknown-outcome faults; unexpected restarts; altered or unfinalized evidence; sequence gaps; reboots, second sessions, resumes without exit status, unexpected exits, forced shutdown; build identity; rehearsal labelling. Runner side: rotation during collection, missed rotations detected as gaps, incremental parsing, schedule state, build identity, disk decisions, plan refusals, and real-process launcher and runner locks.
- `make soak-smoke` (SIMULATED processes, about 3 min): an uninterrupted run with a concurrent launch and a concurrent runner refused; a runner killed with SIGKILL and resumed with no repeated fault and an unavailable exit status.

## Not yet established (hardware-dependent)

- **Pi environment:** pidfd support, `flock`, `systemd-run`, file permissions for the service user, and SD-card write rate and latency on the Pi.
- **Measured storage rate:** the real rate with LIVE input and the final `OC_HB_LOG_MS` / `OC_CHILD_STAT_MS`.
- **Final soak configuration:** the physical UI configuration for the graded run, and network-down operation during a soak segment (DESIGN section 6).
