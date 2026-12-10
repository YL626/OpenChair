# OpenChair Evaluation Report (M5)

**Status (2026-12-09).** Final report. The graded 48-hour LIVE soak is complete and verified (§2). The rows marked **MISSING** in §8 are required measurements that do not exist. They are not passes.

**Evidence labels.** Each result carries one label.

| Label | Meaning |
|---|---|
| **LIVE** | Real ALS-PT19/ADS1115 and VL6180X on the Raspberry Pi, with raw files in this repository |
| **LIVE-REPORTED** | Run on the Pi and reported in a transcript or in IMPLEMENTATION_NOTES; the raw files are still on the Pi |
| **SIMULATED** | Host (x86_64 WSL2) processes with simulated readers |
| **SYNTHETIC** | Generated signals fed directly to the analysis code |

Host results never count as Pi evidence. "Notes §N" means `docs/IMPLEMENTATION_NOTES.md`. "Soak" means the graded run in `evidence/soak-g1-graded-48h/` (abbreviated `g1/` below).

## 1. Setup

| Item | Value |
|---|---|
| Device | Raspberry Pi 3 Model B Plus Rev 1.4, Debian 13 (trixie), Linux 6.18.50+rpt-rpi-v8, aarch64, GCC 14.2.0 (`g1/meta/run.json`) |
| Sensors | ALS-PT19 → ADS1115 A0 (I2C `0x48`), period 20 ms (50 samples/s). VL6180X (I2C `0x29`), period 150 ms (6.67 samples/s). Both on `/dev/i2c-1` |
| UI | PiTFT 2.2" `/dev/fb1` (`ili9341drmfb`, 320×240), buttons on `gpiochip0` lines 17/22/23/27 |
| Graded application | `dbec8f546b90c47b5dce30cc88bc59e1a8d39d79` (PR #61). Built with `make release`: `-std=c23 -Wall -Wextra -Werror -pedantic -O0 -g`, `dirty=0`, binary SHA-256 `542f02cc…a7b25f`. The binary was unchanged at the end of the soak |
| Verdict tooling | `cf7fa301f6d99c08e9f29b04ea6979391a98411b` (PR #63, evaluator hotfix, tools only; §6.6) |
| Soak workload | `fixed-target`: a static target in front of the VL6180X, steady room light, no LED, no added CPU load. Heartbeat summaries and child statistics every 60 s. External `/proc` monitor every 10 s |

## 2. 48-hour unattended soak (course §3.4): LIVE

**Method.** `tools/soak/ocsoak.py` launched the frozen release on the Pi, sampled `/proc` for every process every 10 s, delivered four scheduled faults through a pidfd, and stopped the run with SIGTERM after 48.5 h. Integrity: `sha256sum -c SHA256SUMS` returns 10/10 OK, and the transfer archive hash matches. `soak_verdict.py` at `cf7fa30`, rerun on a copy with `derived/` removed, reproduced `VERDICT`, `summary.json` and `summary.txt` **byte-for-byte** (`analysis/soakcheck-rerun.txt`).

**Verdict: PASS.** The evaluator keeps course requirements and our own acceptance criteria apart.

| Course requirement (§3.4, §12) | Result | Measured evidence |
|---|---|---|
| ≥ 48 continuous hours | PASS | `STARTUP_COMPLETE` 2026-12-07 18:12:40.972 MST to `SUPERVISOR_STOPPING` 2026-12-09 18:42:41.141 MST = **174,600.2 s (48 h 30 min)**. One boot ID, one log session, 0 log-sequence gaps over 8,902 lines |
| Timestamped startup | PASS | `fallback.log` seq 1 `SUPERVISOR_START` and seq 32 `STARTUP_COMPLETE … sensors_valid=1` (wall and monotonic time) |
| Hourly heartbeat with liveness, RSS and cumulative counts | PASS | `HB_SUMMARY`: hub 2,908, light 2,909, distance 2,908 (every 60 s). Max gap: 60.1 s light, 120.0 s hub and distance (§2.3). Each summary carries state, `rss_kib` and the cumulative counters |
| Injected fault: detection, degradation, recovery in the log | PASS | 4 of 4 faults RECOVERED (§5) |
| Orderly end | PASS | `SUPERVISOR_STOP exit=0 shutdown=clean exited=3 killed=0 failed=0`, `LOG_CLOSE lost_lines=0`, runner `SUPERVISOR_EXIT returncode=0` |

| Project acceptance (ours; beyond the course) | Result |
|---|---|
| Graded configuration: LIVE input, physical PiTFT, binary unchanged, not headless | PASS |
| Physical UI restarted with the hub | PASS: 2 `UI_START mode=pitft` for 2 hub instances, `activate_rc=0 unblank_rc=0`, 0 `UI_FAIL`. Software evidence only; no photo was taken after the restart |
| Storage finalization | PASS: `STORE_CLOSE rc=0 inst=7` matches `STORAGE_FINAL status=closed final_heartbeat=1`. **The store held 0 records throughout** (§6.2) |
| Every planned fault delivered and recovered (valid measurement + full service) | PASS (4/4) |
| No unexplained restarts; restart budget never exhausted | PASS: 4 restarts = 4 injections |
| Monitor coverage, runner continuity, disk guard | PASS: 17,354 samples, max gap 10.2 s. 0 runner errors, 0 operator actions |
| Heartbeat regularity (performance, not a gate) | **WARN**: two summary gaps of 120 s (§2.3) |

### 2.1 Resource footprint (whole soak, per process instance, `/proc` every 10 s)

CPU % is the change in `utime+stime` per 10 s interval, as a share of one core. The 10-min range is the spread of 10-minute means. Plots: `analysis/cpu.svg` and `analysis/rss.svg`, with one series per instance and the faults marked.

| Process (instance, pid) | Lifetime | CPU mean | CPU 10-min range | CPU 10 s max | RSS KiB min/max | RSS growth | fds | threads |
|---|---|---|---|---|---|---|---|---|
| supervisor (938) | 0–48.5 h | 0.048 % | 0.043–0.053 | 0.30 | 1788 / 1788 | 0 | 10 | 1 |
| hub (3, 941) | 0–40.0 h | 0.922 % | 0.910–0.936 | 1.10 | 1836 / 1836 | 0 | 16 | 1 |
| hub (7, 3410) | 40.0–48.5 h | 0.922 % | 0.916–0.929 | 1.09 | 1836 / 1836 | 0 | 16 | 1 |
| light (1, 946) | 0–8.0 h | 1.163 % | 1.154–1.167 | 1.29 | 1728 / 1728 | 0 | 8 | 1 |
| light (4, 1475) | 8.0–32.0 h | 1.153 % | 1.138–1.168 | 1.29 | 1716 / 1716 | 0 | 8 | 1 |
| light (6, 2872) | 32.0–48.5 h | 1.173 % | 1.165–1.177 | 1.29 | 1724 / 1724 | 0 | 8 | 1 |
| distance (2, 947) | 0–20.0 h | 0.390 % | 0.383–0.401 | 0.50 | 1716 / 1716 | 0 | 8 | 1 |
| distance (5, 2257) | 20.0–48.5 h | 0.398 % | 0.393–0.403 | 0.60 | 1728 / 1728 | 0 | 8 | 1 |

- **Steady state.** The four live processes together use about **2.5 % of one core**. No instance's RSS or descriptor count changed across 48.5 h (min = max), and each replacement started with the same fd count as the process it replaced.
- **Against DESIGN §6.** Every value is within target: readers ≤ 3 % and hub ≤ 10 % CPU; readers ≤ 8 MiB and hub ≤ 32 MiB RSS; growth ≤ 1 MiB/24 h.
- **Limits.** These figures are idle CPU only. The 10 s sampling cannot resolve short spikes, and RSS counts shared pages in every process.

### 2.2 Disk growth and logs

The run directory grew from 14,388 to **24,613,864 bytes**: **507,205 bytes/h** (about 0.48 MiB/h, 11.6 MiB/day). The planning bound was 8 MiB/h. Free space at the end was 25.54 GB, and the disk guard never triggered. `fallback.log` reached 2.46 MB with 0 rotations, 0 suppressed lines and 0 lost lines.

### 2.3 Anomalies, all explained from the raw files

- **Two 120 s `HB_SUMMARY` gaps (the WARN).** Distance f2 was killed at mono 74951.93 s, 0.16 s before the 60 s summary tick (≈74952.09). Its replacement spawned at 74952.98. The hub f4 kill (146952.55) and its replacement (146953.58) straddle the tick at ≈146953.16 in the same way. `hb_summary()` skips a child that is not running (`src/oc_role_supervisor.c:1721–1735`), so one summary line was not written. The 1 Hz control heartbeats continued (`hb_gaps=0`). Both gaps are well inside the hourly requirement.
- **`stale_events=3`.** These are `STALE_INSTANCE_EVENT SOURCE_DOWN` messages from the hub about the instance that had just been killed (f1, f2, f3). They were ignored by design.
- **19 light-reader period overruns** (instance 4: 8, instance 6: 11; 0 for distance) out of 8.72 M light samples. These are scheduling overruns, not losses. The latency maxima in §3 are of the same order.
- **`degraded=1` in `SUPERVISOR_STOP`.** This records that degradation happened at some point in the run. Every component's final policy state was READY.

## 3. Latency (sample-to-hub, `hub_rx − reader t_mono`)

Each value is the upper bound of an `oc_lathist` bucket, so it is never below the exact value. The figures cover all 5,819 one-minute intervals of the soak (`analysis/mech_e.txt`), with 0 incomplete intervals and 0 negative samples.

| Condition | Source | n | p50 | p95 | p99 | max | Label |
|---|---|---|---|---|---|---|---|
| Idle CPU, 48.5 h | light | 8,726,682 | 71 µs | 79 µs | 119 µs | 35.2 ms | LIVE |
| Idle CPU, 48.5 h | distance | 1,163,585 | 71 µs | 87 µs | 127 µs | 2.7 ms | LIVE |
| Idle, 1 h rehearsal | both | — | — | — | 71 µs | — | SIMULATED (Notes §31) |
| **Loaded CPU** | both | — | — | — | — | — | **MISSING on the Pi** (§8) |

The idle LIVE p99 meets the DESIGN target of ≤ 5 ms with a wide margin. The single 35 ms light maximum is not attributed to a cause; the logs do not identify one. Latency excludes the sensors' own conversion time. **The course requires idle and loaded distributions. The loaded half does not exist on the Pi.**

## 4. Domain metric: sustained LIVE sample rate with drop accounting

**Why this metric.** A capture window is accepted only when every sample in it reached the hub, because the hub rejects any window that spans a `seq` gap. Diagnostic accuracy on a real controller cannot be measured, because no controller timing profile is verified (§7).

**Method.** For each reader instance, `mech_e.py` compares the reader's own counters (last `STAT`/`SUMMARY`) with the hub's `SRC` lines, which give delivered samples and sequence gaps.

| Source | Delivered to the hub | Achieved rate | Hub `seq` lost | Invalid (non-OK / hw_fault / st_other) | Dropped: disconnected / send fail / backpressure | Overruns |
|---|---|---|---|---|---|---|
| light (inst 1, 4, 6) | 8,726,563 | 49.98 /s (nominal 50) | **0** | 0 / 0 / 0 | 76 / 1 / 0 | 19 |
| distance (inst 2, 5) | 1,163,585 | 6.664 /s (nominal 6.667) | **0** | 0 / 0 / 0 | 11 / 0 / 0 | 0 |

- **Losses.** The 88 dropped samples all occurred during the f4 hub outage. Readers count samples they could not send while no hub was listening (`unsent_disc`). 76 light samples are about 1.5 s at 50/s, which matches the measured hub outage (detect to `PIPELINE_UP` ≈ 1.54 s). This match is an inference from timing. The two reader crashes also lose the samples the dead process had not yet taken.
- **Gap-free delivery.** No `SRC` line in the run reports a sequence gap, duplicate, regression or backwards timestamp.
- **Accounting resolution.** Reader counters are reported every 60 s. For a killed instance, its last `STAT` is up to 60 s older than the hub's count, so per-instance "unaccounted" values run from −2,844 to +2,986 and total −2,101 (the hub counted more than the readers had reported). Exact zero loss across abrupt kills is therefore **not** claimed. What is claimed is zero sequence gaps at the hub, plus the explicitly counted losses above.
- **Against DESIGN §6** (0 unexplained in 1 h idle): met. The loaded target (≤ 0.1 % loss, all accounted) is MISSING.

**Secondary, SYNTHETIC (unchanged; `bench/accuracy/ACCURACY.md`).** The production `oc_dsess` pipeline was fed generated count-coded LED and distance streams. Seeds 370–371: 274/274 correct, 0 incorrect acceptances, 0 unsafe outputs. Review battery (seeds 100–159): 8,218/8,220 correct, 2 false rejections at band edges, **0 unsafe outputs in 10,320**. This is not real-world or controller accuracy. The DESIGN target (≥ 200 physical captures under ≥ 3 conditions) was not evaluated.

## 5. Fault injection

### 5.1 The four soak faults (LIVE, pidfd-targeted at the current instance)

Every time is in ms from the moment of injection, on `CLOCK_MONOTONIC`, and includes the policy backoff of 1,000 ms.

- **Detect:** crash: `CHILD_EXIT`/`CONTROL_EOF`; hang: `RECOVERY_STATE reason=HANG`.
- **Replace:** `SPAWN` of the new instance.
- **Ready:** `CHILD_READY`.
- **Valid:** the hub's `SENSOR_VALID` for the replacement (for f4, the slower of the two readers).
- **Service:** the first `SYSTEM_STATE service=ok`.

| Fault (planned h) | Injection | Detect | Replace | Ready | Valid | Service | Degraded visible | Other effects |
|---|---|---|---|---|---|---|---|---|
| f1 light crash (8) | SIGKILL pid 946 | 1.0 | 1,038 | 1,068 | 1,101 | 3,054 | yes | distance and hub uninterrupted |
| f2 distance crash (20) | SIGKILL pid 947 | 0.9 | 1,050 | 1,081 | 1,251 | 3,067 | yes | light and hub uninterrupted |
| f3 light hang (32) | SIGSTOP pid 1475 | 2,410 | 4,006 | 4,427 | 4,311 | 5,811 | yes | killed by policy (`CHILD_KILLED reason=HANG`) |
| f4 hub crash (40) | SIGKILL pid 941 | 1.6 | 1,036 | 1,286 | 1,669 | 2,460 | yes | readers kept their pid/instance and were reauthorized; `STORE_RECOVER`; PiTFT `UI_START` again |

- **Against DESIGN §6.** Crash detection p99 ≤ 100 ms: met (max 1.6 ms). First valid sample p95 ≤ 5 s: met (max 1.67 s for crashes, 4.31 s for the hang). Hang detected within 3.5 s: met (2.41 s).
- **Trial count.** There is **one trial per kind**; the DESIGN calls for ≥ 30. So these are point measurements, not distributions.
- **Ordering.** In f3, `SENSOR_VALID` was logged before `CHILD_READY`. That is the asynchronous ordering described in §6.6.

**Log excerpt, f1** (`g1/app-log/fallback.log`, seq 1475–1499, abbreviated):

```
mono=31753.947 ev=CONTROL_EOF   comp=light inst=1 pid=946 rc=2
mono=31753.957 ev=CHILD_EXIT    comp=light inst=1 pid=946 status=signal:9 ready=1
mono=31753.964 ev=DEGRADED      comp=light inst=1 reason=child_exit restart=policy
mono=31753.978 ev=SYSTEM_STATE  light=BACKOFF valid_l=0 valid_d=1 service=partial
mono=31754.965 ev=RESTART_AUTHORIZE comp=light inst=4 old_instance=1
mono=31754.984 ev=SPAWN         comp=light inst=4 pid=1475
mono=31755.047 ev=SENSOR_VALID  comp=light inst=4 sensor recovery: OK sample accepted by the hub
mono=31757.000 ev=SYSTEM_STATE  hub=READY light=READY distance=READY valid_l=1 valid_d=1 service=ok
```

The injection itself is at `injections.jsonl` `mono_ns=31753946256125`.

### 5.2 Coverage of the DESIGN failure table

| Failure mode | Injection | Result | Label |
|---|---|---|---|
| Reader crash | SIGKILL | Detected, degraded, recovered (f1, f2; 1 h rehearsal; smoke `s1`) | LIVE (soak) + SIMULATED |
| Reader hang | SIGSTOP | Detected in 2.41 s, killed, recovered (f3) | LIVE + SIMULATED |
| Hub crash, including UI and store | SIGKILL | Recovered in 2.46 s; store reopened; UI restarted (f4) | LIVE + SIMULATED |
| Hub hang; supervisor death | SIGSTOP; kill the supervisor | Killed and restarted; children exit on control EOF | SIMULATED (`make test-supervisor`) |
| ADS1115 / VL6180X failure | Fake I2C bus: NACK, timeout, `EIO`, silent reset | non-OK samples, `SENSOR_FAIL`, `service=partial`, manual entry stays available | SIMULATED; **no physical disconnect on the Pi** |
| IPC malformed / protocol | Invalid datagrams and control messages | Dropped and counted; `PROTOCOL_VIOLATION` | SIMULATED |
| Unrecognized flash pattern; invalid positioning | Generated patterns, movement | UNKNOWN/RETRY/MANUAL; capture rejected with `POSITION` | SYNTHETIC / SIMULATED |
| Storage write failure; corruption | `EIO`/`ENOSPC`/`EFBIG`; truncation and bit flips | `STORE_FAIL`, sensing continues; torn tail truncated, damaged segment reported | SIMULATED / SYNTHETIC |
| Display failure | Nonexistent framebuffer | `UI_FAIL`, headless operation continues | SIMULATED |
| Shared I2C bus hang; power loss | none | **not tested** | — |

13 of 16 rows have been exercised, mostly on the host. On the Pi, only the crash, hang and hub rows have run. The ≥ 3 repeats per row the DESIGN calls for are met only by the host suites.

## 6. Mechanism comparisons

### 6.1 Mechanism E: processes vs. one threaded process (SIMULATED, host; `tools/eval/BASELINE.md`)

**Method.** Same reader backend, same recovery policy, same report formats. Trials alternated between the two designs with a seeded fault phase: 5 isolated trials per kind, plus one repeated run.

| Measure | Multiprocess | Threaded baseline |
|---|---|---|
| Process-fatal light fault | light valid again in 1.03 s; distance and hub never interrupted | everything died; after an external restart, light valid in 1.02 s, distance had a 1.05 s outage, hub state lost |
| Cooperative hang | detected in 2.1–2.9 s | detected in 2.2–3.0 s; one thread abandoned per hang |
| Repeated crashes (backoff 1, 2, 4 s) | distance unaffected | distance interrupted every time |
| Sample-to-hub p99 / max | 59–63 µs / 0.4 ms | 43–47 µs / about 2 ms |
| CPU, all processes | 0.41 % ± 0.074 | 0.33 % ± 0.019, **difference not resolved** (the earlier "22 %" claim is withdrawn, Notes §34) |
| Private memory / descriptors | 488 KiB / 32 | 528 KiB / 3 |

**Conclusion.** Process isolation contains process-fatal faults without an external restarter. The soak confirms this on LIVE hardware: during f1–f3 the other reader's samples kept arriving with zero sequence gaps, and during f4 both readers survived the hub's death. Isolation costs descriptors and some latency headroom. **The comparison itself exists only on the host, at idle, with 5 trials. The Pi idle/loaded comparison is MISSING.**

### 6.2 Mechanism D: `oc_store` batching, fsync and crash consistency (owner Kacper)

**Design.** Append-only CRC-32-framed segments. Results, faults and heartbeats are force-synced. Other records sync in batches of 32 records or every 500 ms. A failed sync puts the store in FAILED for good. Recovery truncates only a torn tail.

**Existing results.** Host, SYNTHETIC records (`docs/oc_store_tests.md`):
- **Truncation and bit flips.** Truncation at every byte offset of the last two records and the header, and a single bit flip at every byte of a record: every corrupt record was rejected.
- **Injected I/O failures.** `EIO`/`ENOSPC`/short write/directory-fsync failures, plus real `EFBIG`/`EACCES`: the store went to FAILED and never gave a durable acknowledgement afterwards.
- **SIGKILL mid-write.** 38 kills per run, 20/20 runs: every acknowledged record was present and byte-exact.
- **Forced-sync append latency.** Median 1.057 ms on ext4 vs. 2 µs on tmpfs (SIMULATED).
- **Pi.** After a hub SIGKILL on the Pi, recovery kept 883 records with 0 torn (LIVE, `evidence/m3/…/06b0`).

**What the soak adds.** Only clean open, recover and close on the Pi, through a hub crash: `STORE_RECOVER torn_bytes=0` and `STORE_CLOSE rc=0`. The store held **0 records** because the fixed-target workload stores nothing. SIGKILL tests do not exercise fsync: completed writes survive in the page cache.

**MISSING (required by course §3.2 D).**
- (a) Per-record vs. batched vs. no-fsync append latency, throughput and syncs per record on the Pi's SD card.
- (b) Recovery after real mid-write power cuts (≥ 3, each reported).

### 6.3 Memory-checker records on the final code (host)

- **`make memcheck`:** EXIT=0.
- **ASan `test_supervisor` alone:** EXIT=0 (`YL626/evidence/integration-stage2c/06`, `14`). The full `make asan` hit the 300 s suite timeout while a Valgrind campaign ran concurrently (record 05, EXIT=2). It was not rerun as a whole.
- **`make memcheck-supervisor`** (record 15):
  - **Exit status.** The run **exited 2 and is not a pass**.
  - **Functional failures.** Two checks in `e_replacement_startup_failures` failed (`test_supervisor.c:1017`, `:1022`): `CHILD_KILLED`/`RECOVERY_STATE` with the expected reason was not seen.
  - **Valgrind errors.** Because the test failed, `make` stopped before its own scan of the per-process Valgrind logs. Those 392 logs survive from the same session (`/tmp/oc-sup-fPrEDh`, 2026-12-07 17:02–17:19) and are archived as record `15b`.
    - 319 report `ERROR SUMMARY: 0 errors`.
    - 0 report any errors.
    - 73 have no summary line. Valgrind writes no summary for a process killed with SIGKILL, which these tests do routinely; this is an inference.
  - **Explanation (inferred, not measured).** The fake child missed an unscaled 500 ms grace under Valgrind, so it was killed as NO_HEARTBEAT instead of NOT_READY. A rerun with that grace scaled has not been done.

### 6.4 Evaluator hotfix and the original rehearsal verdict

- **What happened.** The 12-minute LIVE smoke `s1` (release `dbec8f5`) received **REHEARSAL-FAIL**. Course checks passed, but f1 (light crash) was rated INCONSISTENT with `order_valid_before_ready`. The application had recovered: detect 0.93 ms, valid 1,182.5 ms, service 2,130.1 ms.
- **Cause.** The fault was in the evaluator. `CHILD_READY` (the replacement's first heartbeat, on the supervisor's control channel) and `SENSOR_VALID` (the hub's report on its own channel) are not ordered relative to each other.
- **Fix (PR #63, `cf7fa30`).** The ordering rule was removed, and a replacement must now reach `CHILD_READY` to count as recovered, which is stricter than before. Fail-first tests and post-fix runs: records 16–18.
- **Preserved.** The original verdict stays on the Pi as `derived.orig-REHEARSAL-FAIL`. It is a recorded failure of the rehearsal tooling and is **not** rewritten as a pass.
- **Graded soak.** The soak was judged only by `cf7fa30`. In the soak, f3 shows the same ordering (valid at 4,311 ms, ready at 4,427 ms).

## 7. Limitations

- **Diagnosis.** Automatic LIVE diagnosis is disabled. The SHARK table is PROPOSED with no timing profile. No wheelchair, LED emulator or real flash pattern has been captured, so accuracy is SYNTHETIC only.
- **Soak scope.** The soak ran one static workload at idle CPU: no LED, no captures, no stored records, no loaded period. It shows that the system survives and recovers. It does not show diagnostic behaviour or storage durability. There was one trial per fault kind. The 8 h soak and the 1 h LIVE rehearsal were not run; the rehearsal removal was approved (Notes §39.4), and **no approval covers the 8 h run**.
- **Hardware.**
  - No physical sensor disconnect has been done; a safe procedure is undecided.
  - Shared-bus hang and power loss are untested.
  - The distance runs were hand-held, not a calibration.
  - Optical gain, rate and shroud are not finalized.
  - The LIVE distance rate (6.67/s) is below the M2 target of 10–20/s.
- **Measurement.** Latency excludes sensor conversion. The 10 s `/proc` sampling hides spikes. Sample accounting across kills is accurate only to the 60 s reporting interval. The Mechanism E comparison is host-only.
- **Process.** These checks were deferred, not passed: the mutation campaign, the extra F4a Valgrind run, the independent Stage 2C review and the systemd install. Several Pi results (Stage 2C UI checklist, smoke `s1`, release smoke) are still LIVE-REPORTED.
- **Power.** Mains supply only; no battery has been chosen or measured.

## 8. Course §9 checklist and missing measurements

| §9 requirement | Status |
|---|---|
| Latency distributions, idle **and loaded** | Idle: LIVE (§3). **Loaded: MISSING** (needs a Pi run with CPU load: `tools/eval/mech_e.py --window`) |
| CPU and RSS per process, steady state and whole soak, plotted | Done, LIVE (§2.1, plots) |
| One domain metric | Done: sustained rate with drop accounting, LIVE (§4) |
| Fault injection per failure-table row with log excerpts | Partial: LIVE crash/hang/hub with excerpts; other rows SIMULATED; 3 rows untested (§5.2) |
| Mechanism E comparison | Host only (§6.1). **Pi idle/loaded: MISSING** |
| Mechanism D comparison (batching/fsync, power-cut recovery) | **MISSING on the Pi** (§6.2, owner Kacper) |
| Honest limitations, closing DESIGN §5 constraints | §7 |

**Conclusion.** On LIVE hardware, the frozen build ran 48.5 h unattended. CPU was flat at about 2.5 % of one core, with zero RSS or descriptor growth in any process. It detected all four injected faults (crashes in ≤ 1.6 ms, the hang in 2.4 s) and restored full service in 2.5–5.8 s each time, with no sequence gaps at the hub. Mechanism E is demonstrated on LIVE hardware; its comparison experiment is host-only. Mechanism D's required Pi experiments, and every loaded-CPU measurement, are still missing.
