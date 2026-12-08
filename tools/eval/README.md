# Mechanism E evaluation tools (S10.3, #39)

Host-side experiment tooling for DESIGN.md §6 (Mechanism E rows). Python 3,
standard library only. Nothing here runs in the product and no graded
mechanism lives here: the measured behaviour is the C supervisor, hub and
readers; these scripts only inject faults, sample `/proc` and parse logs.
The only C additions are the hub's latency reporting (`oc_lathist`, SAMPLAT
lines) and the supervisor's `--child-stat-ms` option.

**Evidence class.** Output produced on a development host with `--simulate`
is HOST-GENERATED, SIMULATED. It shows the tools and the software path work.
It is not Raspberry Pi evidence; final numbers must be produced on the Pi
(`origin=LIVE` for hardware input).

## Files

| File | Role | Reusable by soak tooling |
|---|---|---|
| `oclog.py` | Fallback-log parser (de-duplication, conflicts, seq gaps), `TAG k=v` parser, exact nearest-rank percentiles, `LatHist` (mirror of `oc_lathist`), SAMPLAT interval collection and validation | yes |
| `ocmon.py` | External `/proc` monitor: supervisor + children, CPU ticks, RSS, fds, threads, role/instance; JSON lines | yes |
| `ocinject.py` | Crash (`SIGKILL`) / hang (`SIGSTOP`) injector with injection records | yes |
| `mech_e.py` | Analyzer: trial timelines, latency, sample accounting, resources, DESIGN targets -> `summary.json` + `summary.txt` | yes |
| `mech_e_demo.py` | Small host demonstration (not the campaign) | no |
| `tests/` | `make test-evaltools` | |

## Clock and identity

Every timestamp is CLOCK_MONOTONIC: the fallback log's `mono=`, the hub's
`hub_rx_ns` and the readers' `t_mono_ns`, `ocmon` and `ocinject`
(`time.clock_gettime_ns(CLOCK_MONOTONIC)`). They are comparable only on one
machine and boot. Wall time is never used for durations.

- Log events: identity is (sess, seq). Exact duplicates (a line written to the file and to stderr) are dropped and counted. A different line with the same identity is reported as a conflict. Missing seq numbers are reported as gaps, and a missing start of the log as `missing_prefix`.
- Processes: identity is (pid, starttime from `/proc/<pid>/stat`), so a recycled PID is a different process. CPU is computed only between samples of one identity.
- Reader and hub instances: the supervisor's instance numbers (`inst=` in the log, `--instance` in argv). Each hub report line carries `hub_inst` (0 when unsupervised), because counters and `iv` restart in a replacement hub.
- Supervisor sessions (C3): instance numbers restart in every supervisor run, so stdout keys also carry the session. Child report lines have no session field; a line belongs to the session of the latest `READY ... session=` line before it ("-" before any).

## Fault trials (`mech_e.analyze_trial`)

An injection record holds:

- `id`, `kind`, `comp`;
- `pid`, `starttime`, `inst` (from the target's `--instance`);
- `mono_ns`, read immediately **before** the signal.

The target must be the root's only live (not stopped, not zombie) child with that role; otherwise nothing is signalled.

The signal is sent through a pidfd (C4). After `pidfd_open` the target's starttime, parent, state and role are read again, and with `--root-starttime` the root's identity too; any mismatch, or a host without `pidfd_open` / `pidfd_send_signal`, fails closed (`ok=false` with the reason). Pi support is still to be checked.

| Stage | Event | Meaning |
|---|---|---|
| detect | crash: first `CONTROL_EOF`, `CHILD_EXIT` or `RECOVERY_STATE reason=CRASH\|CONTROL_EOF` of the target instance; hang: `RECOVERY_STATE reason=HANG\|NO_HEARTBEAT` or `CHILD_KILLED reason=HANG\|NO_HEARTBEAT` | supervisor noticed |
| spawn | `SPAWN` of a new instance of the component | process started, **not** recovery |
| ready | `CHILD_READY` of the replacement | process readiness |
| first_sample | `PIPELINE_UP` of the replacement (hub fault: first `PIPELINE_UP` of either reader after the new hub's SPAWN) | data reaches the hub |
| valid | `SENSOR_VALID` of the replacement (hub fault: **both** readers after the new hub's SPAWN) | valid-measurement recovery: by default the only stage counted as recovery |
| service | (Stage 2B) the first `SYSTEM_STATE ... service=ok` after the replacement's first sample (hub fault: after both readers' `PIPELINE_UP`) | hardware/service recovery (processes, pipelines, reader hardware health, storage); says nothing about measurement validity. Always measured (`service_ms`); counted only when a caller passes `require_service=True` (the soak verdict), which also names the readers whose valid recovery is required (`expect_valid`). Each trial records `recovery_level` |

**Policy backoff.** `policy_backoff_ms` and `fails_in_window` come from the old instance's `RECOVERY_STATE to=BACKOFF`.

- The backoff doubles with failures in the policy window (1, 2, 4, 8 s), so repeated faults on one child are not independent trials.
- `valid_minus_backoff_ms` is the time to valid service beyond the policy's own delay. For a hang it includes the heartbeat detection time.

**Trial status.**

| Status | Meaning |
|---|---|
| `RECOVERED` | reached `valid` |
| `NOT_DETECTED` | no detect event in the window |
| `NOT_RECOVERED` | detected but no `valid`; `last_stage` says how far it got |
| `INJECTION_FAILED` | the signal was not delivered |
| `INCONSISTENT` | see below |

`INCONSISTENT` is reported when:

- the PID does not match the instance's SPAWN;
- the instance is unknown in the log;
- the target exited before the injection;
- a hang target exited before any hang detection;
- stages are out of order.

**Targets (C1).** Target rows are computed from the trials, separately for *isolated* (`fails_in_window == 1`) and *repeated* failures; trials with no observed BACKOFF (e.g. NOT_DETECTED, INCONSISTENT, INJECTION_FAILED) are *unclassified* and count against both. A row is met only if it has trials, every trial reached the stage its metric needs, none is unclassified, and the statistic is within the limit; otherwise `reason` says why (`no_trials`, `excluded_trials`, `no_data`, `over_limit`). The value over eligible trials is shown but is conditional. Detection and recovery are separate rows.

A trial's window ends at the next injection on the same component, or after 60 s. Events without `mono` cannot be used for timing. Nothing missing is filled in: distributions are computed over `RECOVERED` trials only, and `detect` also over `NOT_RECOVERED`. All other trials are counted and listed.

## Sample-to-hub latency (hub `SAMPLAT` / `SAMPLATB`)

The latency is `hub_rx_ns - t_mono_ns` for every sample delivered to the hub callback. `t_mono_ns` is taken when the reader's read returned, and `hub_rx_ns` when the hub read the datagram (per sample).

- **What it includes:** reader formatting and send, the socket queue, and the hub's scheduling. It excludes the sensor's own conversion time.
- **Memory:** one interval histogram per source in the hub (`struct oc_lathist`, 200 × 64-bit counts). The cost per sample is one bucket increment; nothing is written per sample.
- **Reporting:** an interval holds one (instance, generation). It is reported and reset:
  - at each periodic tick (`--stat-ms`; under the supervisor `--child-stat-ms`, default 0 = only at identity changes and exit). **Evaluation and soak runs must set a nonzero value** (100..60000; 1..99 is refused, C2): with 0 a SIGKILLed hub loses its whole interval, not one tick;
  - when a sample of a new identity arrives (`why=identity`);
  - at orderly exit (`why=final`).
  - A killed hub loses its open interval; that is at most one tick of samples.
- **Line format:**
  ```
  SAMPLAT src= inst= gen= iv= why= first_rx_us= last_rx_us= n= neg= over= min_us= p50_us= p95_us= p99_us= max_us= sum_us= parts= hub_inst=
  SAMPLATB src= inst= gen= iv= hub_inst= part=k/N b=idx:count,...
  ```
  - `iv` counts intervals per source within one hub process. A missing `iv` or part means a routine line was dropped (a full pipe; also counted in the hub's `log_dropped`).

**Resolution, overflow and percentiles** (`include/oc_lathist.h`):

- **Units and resolution:** values are whole microseconds (truncated). They are exact from 0 to 15 µs. Above that, each power of two is split into 8 buckets, so a bucket is at most 12.5 % of its lower bound. For example, 40–43 µs is one bucket.
- **Overflow:** values ≥ 2^27 µs (about 134 s) are counted as `over`. They rank above every binned value, and the maximum stays exact.
- **Negative values:** a receive time before the generation time is counted as `neg`. It is excluded from percentiles, min and max.
- **Percentile rule:** nearest rank (the smallest v with at least ⌈q·N⌉ values ≤ v). The hub and `LatHist` both report the upper bound of the rank's bucket, clamped to the maximum. The result is **never below** the exact value and at most one bucket width above it, which is conservative for "p99 ≤ X" targets. If the rank falls among the overflow values the result is `over`.
- **Merging:** histograms merge exactly by adding counts. The analyzer merges complete intervals lying wholly inside a phase window (`--window name:from_us:to_us`); intervals straddling the window edge are excluded and counted.
- **Validation:** every interval is checked before use:
  - all parts are present;
  - identities agree;
  - bucket counts + `neg` + `over` equal `n`;
  - the C percentiles equal the Python ones on the same buckets.
  - Failures are excluded and reported, never merged.

## Sample accounting

Per reader instance, the analyzer compares the reader's last `STAT`, or its final `SUMMARY`, with the hub's `SRC` lines (the last per hub process, source, instance and generation). Each loss class is reported separately:

- **Hub sequence loss (`hub_seq_lost`):** numbers skipped inside a stream.
- **Reader drops while disconnected (`drop_disconnected`):** for example during a hub outage. These are expected.
- **Backpressure and send-failure drops:** real losses.
- **`unaccounted` = sent − delivered:** counters are as of each process's last line. A killed reader's or hub's final interval (≤ one tick) is missing, so this is an estimate at that resolution and can be negative.

The hub's `unobs` (numbers before an instance's first sample at that hub) is shown per stream; on its own it is not loss.

## Resources (`ocmon`)

The monitor samples every 0.5 s by default: utime and stime (CPU percentage at `SC_CLK_TCK` resolution, normally 10 ms ticks), VmRSS, the number of entries in `/proc/<pid>/fd`, and the thread count.

- **Supervisor:** fd and RSS growth are computed over the steady window, from `STARTUP_COMPLETE` to `SUPERVISOR_STOPPING`. Before that window the supervisor is still opening its children's channels.
- **Children:** compared by their maximum fd count per process. A final sample taken during shutdown can only be lower.

## Usage

```
make                                   # build/plain/openchair
make test-evaltools                    # unit tests (no processes started)
python3 tools/eval/mech_e_demo.py --exe build/plain/openchair --out OUTDIR \
    --crashes-per-reader 3 --hangs-per-reader 1 --hub-crashes 1 --idle-s 10 --load-s 10 --load-procs 4
python3 tools/eval/mech_e.py --flog OUT/raw/log/fallback.log* --stdout OUT/raw/supervisor.stdout \
    --injections OUT/raw/injections.jsonl --monitor OUT/raw/monitor.jsonl \
    --window idle:FROM_US:TO_US --out-json summary.json --out-text summary.txt
```

These scripts read only our own logs. Run them without `python3 -I`, because `-I` removes the script's directory from `sys.path`.

The demo keeps each child below the restart budget: at most 4 faults per child, since 5 failures in 10 minutes leave the child down (`RESTART_EXHAUSTED`). The supervisor's runtime directory is created under `/tmp`, because AF_UNIX socket paths are limited to 108 bytes.

## Not in this slice

- The full 100-restart campaign and the ≥ 30-trial runs.
- The single-process baseline.
- The soak runner and systemd.
- The accuracy harness.
- Mechanism D evaluation (Kacper's).
