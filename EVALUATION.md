# OpenChair Evaluation Report (M5, DRAFT)

**Status: draft written during the graded 48-hour soak (2026-12-09).** Sections 1–5 and 7 use evidence that already exists. Section 6 and every `⟨PENDING: …⟩` field wait for the finished soak and the remaining Pi experiments listed in section 8. Nothing in this draft claims the soak passed.

**Evidence labels.** Every result carries exactly one label:

| Label | Meaning |
|---|---|
| **LIVE** | Real ALS-PT19/ADS1115 and VL6180X on the Raspberry Pi; raw files are in the repository |
| **LIVE-REPORTED** | Run on the Pi by a partner and reported in a session transcript or in IMPLEMENTATION_NOTES; the raw files are still on the Pi and must be imported (section 8, step 2) before this label can become LIVE |
| **PI-SIM** | The real binary on the Pi with SIMULATED reader input (pending) |
| **SIMULATED** | Host (x86_64 WSL2) processes with simulated readers |
| **SYNTHETIC** | Generated signals fed directly to the analysis code; no process or sensor involved |

Host results never count as Pi or hardware evidence. "Notes §N" refers to `docs/IMPLEMENTATION_NOTES.md`.

## 1. Experimental setup

| Item | Value | Source |
|---|---|---|
| Computer | Raspberry Pi 3 Model B+ | `evidence/m3/pi-2026-12-03/README.md` |
| OS | Debian 13.7 (Trixie), Linux 6.18.50+rpt-rpi-v8, aarch64, GCC 14.2.0, glibc 2.41 | Notes §38.12 (LIVE-REPORTED); kernel/arch also in `evidence/m3/.../meta.txt` |
| Optical sensor | ALS-PT19 → ADS1115 A0, I2C `0x48`, `/dev/i2c-1`; ±4.096 V, 128 SPS (unverified starting defaults); light reader period 20 ms (50 samples/s) | `docs/light_probe.md`, `src/oc_role.c` |
| Positioning sensor | VL6180X, I2C `0x29`, same bus; LIVE period 150 ms (about 6.7 samples/s); one range takes p50 15.7 ms, p99 15.8 ms | `evidence/m3/pi-2026-12-03` step 3r |
| Display and input | PiTFT 2.2" (#2315) as `/dev/fb1` (`ili9341drmfb`, 320×240, RGB565, stride 640) via `dtoverlay=pitft22,rotate=90,drm`; buttons on `gpiochip0` lines 17/22/23/27 = UP/DOWN/ENTER/BACK, active-low with pull-up | Notes §39.2 (LIVE-REPORTED) |
| Graded application build | Merge `dbec8f546b90c47b5dce30cc88bc59e1a8d39d79` (PR #61), `make release`, `-std=c23 -Wall -Wextra -Werror -pedantic -O0 -g` (the tested plain flags), `BUILDINFO dirty=0` | Notes §39.7 (LIVE-REPORTED) |
| Evaluator revision | `cf7fa301f6d99c08e9f29b04ea6979391a98411b` (PR #63, `tools/eval/mech_e.py` only; the release binary and the soak runner are unchanged) | Notes §39.7 |
| Soak configuration | `OC_INPUT=live`, `OC_UI=pitft`, `OC_HB_LOG_MS=60000`, `OC_CHILD_STAT_MS=60000`, workload `fixed-target` (a static target in front of the VL6180X, steady room light, no LED), `--expected-bytes-per-hour 8388608 --expected-rate-basis upper-bound` | Stage 2C session transcript `e948409e` |
| Host (SIMULATED/SYNTHETIC rows) | WSL2 Ubuntu x86_64, GCC 15.2.0, `-O0 -g` | README |

## 2. Mechanism E: multiprocess isolation and supervision

**Method.** Four processes from one executable: a supervisor, a light reader, a distance reader, and the hub. Readers send 28-byte `oc_sample` datagrams to the hub over `AF_UNIX SOCK_SEQPACKET`. Each child has a control socket on fd 3 to the supervisor, with 1 Hz heartbeats.

- **Detection.** A crash is detected through `waitpid` and control-socket EOF. A hang is detected after 3 missed heartbeats.
- **Recovery.** Backoff from 1 s to 30 s; a child stays down after 5 failures in 10 minutes.
- **Faults.** Injected through a pidfd (`tools/eval/ocinject.py`): `SIGKILL` for crashes, `SIGSTOP` for hangs.
- **Timing.** Every stage is measured on `CLOCK_MONOTONIC` from the injection: detect → spawn → ready → first sample → valid measurement (`SENSOR_VALID`) → full service (`SYSTEM_STATE service=ok`).
- **Policy backoff.** It is included in every recovery time and never subtracted.
- **Latency.** Sample-to-hub latency is `hub_rx_ns − t_mono_ns`, collected in the hub's bounded histogram (`oc_lathist`, nearest-rank percentiles that are never below the exact value). It excludes the sensor's own conversion time.

### 2.1 Comparison experiment: processes vs. threads (SIMULATED, host)

The threaded baseline (`bench/baseline/oc_baseline`, experiment only) is a single process that reuses the same reader backend, the same `oc_recovery` policy and the same report formats. Trials alternate MP and BL with a seeded fault phase, 5 isolated trials per kind plus one repeated run per kind (`tools/eval/BASELINE.md`, `YL626/evidence/s10-5-baseline/`).

| Measure | Multiprocess (MP) | Threaded (BL) |
|---|---|---|
| Process-fatal light fault | light valid again after 1.03 s; distance and hub never interrupted | everything died; after an external restart light was valid in 1.02 s, distance had a 1.05 s outage, hub state and session were lost |
| Hang (cooperative stall) | detected in 2.1–2.9 s | detected in 2.2–3.0 s (same heartbeat rule); one thread abandoned per hang |
| Repeated crashes (backoff 1, 2, 4 s) | distance unaffected | distance interrupted every time (2.05 s, 4.05 s outages) |
| Sample-to-hub p99 / max | 59–63 µs / 0.4 ms | 43–47 µs / about 2 ms |
| CPU, steady state, all processes | 0.41 % ± 0.074 | 0.33 % ± 0.019 |
| Summed RSS / private memory | 9.3 MiB / 488 KiB | 2.4 MiB / 528 KiB |
| Descriptors | 32 | 3 |

**Conclusion (host only).** Process isolation contains process-fatal faults: the other sensor and the hub keep running, and no external restarter is needed. Hang detection is equivalent when the threaded design has a watchdog. Isolation costs more descriptors and a higher (still sub-0.1 ms) p99 latency. **The CPU difference is not resolved** at 100 Hz tick resolution; an earlier "about 22 % more CPU" claim was withdrawn after review (Notes §34). Summed RSS counts shared pages once per process, so private memory is the fair comparison.

**Limitations.** Host x86_64, idle CPU only, few trials, a cooperative stall instead of a real uninterruptible I2C hang, a Python restarter for the baseline, and no hub-fault comparison. **Pending:** the same comparison on the Pi, idle and loaded (section 8, step 4): `⟨PENDING: PI-SIM baseline-compare idle and loaded tables⟩`.

### 2.2 Recovery and latency results so far

| Run | Label | Result |
|---|---|---|
| 1 h rehearsal, host (Notes §31) | SIMULATED | Reader crash: detected in 0.2–0.3 ms, valid in 1.03–1.06 s. Light hang: detected in 2.6 s, valid in 3.6 s. Hub crash: detected in 1.1 ms, valid in 1.5 s, with store recovery. p99 latency 71 µs. RSS 2.3–2.5 MiB per process. Mean CPU ≤ 0.18 % per process. Supervisor fds constant at 10 |
| Release smoke on the Pi, `dbec8f5` (Notes §39.7) | LIVE-REPORTED | Hub `SIGKILL`: service and both valid readings back in about 3.904 s; the replacement hub restarted the PiTFT UI with no `UI_FAIL`; clean exit 0 |
| 12-min LIVE runner smoke `s1` (Notes §39.7; timings from transcript `e948409e`) | LIVE-REPORTED | f2 distance crash, f3 light hang and f4 hub crash RECOVERED. f1 light crash: detected in 0.93 ms, valid in 1182.5 ms, service in 2130.1 ms, but rated INCONSISTENT by the evaluator (section 5.1) |
| M3 unsupervised kill on the Pi (`evidence/m3/.../06b`) | LIVE | `kill -9` of the distance reader: the light reader stored all 1500 samples; the capture correctly FAILED with `SOURCE_LOST,SOURCE_STALLED` |
| Graded soak, 4 isolated faults | LIVE | `⟨PENDING: per-fault detect / valid / service times⟩` |
| Pi latency, idle and loaded | PI-SIM | `⟨PENDING: p50/p95/p99/max per source, idle vs. 4 busy loops⟩` |
| Soak latency, LIVE idle | LIVE | `⟨PENDING: p50/p95/p99/max per source over 48 h⟩` |

DESIGN §6 targets, kept as written: p99 ≤ 5 ms idle and ≤ 20 ms loaded; crash detection p99 ≤ 100 ms; first valid sample p95 ≤ 5 s; hang detected within 3.5 s; 30 or more trials per kind; descriptor set {0,1,2,3} after exec and no growth over 100 restarts. **None is met yet on the Pi**: trial counts are below 30, and no Pi distribution exists. The 100-restart descriptor campaign was not run. The host suites check the post-exec descriptor set (`make test-spawn`, `test-supervisor`).

## 3. Mechanism D: custom storage (`oc_store`, owner Kacper)

**Design** (DESIGN.md §4, `docs/oc_store.md`). Append-only segment files with CRC-32 frames (36 bytes of framing plus the payload), contiguous record seqs and sealed-segment footers. Results, faults and heartbeats force a sync; other records sync after 32 records or 500 ms. A failed sync puts the store in FAILED and the descriptor is never retried. Recovery truncates only the newest segment's torn tail, keeps a damaged sealed segment and reports it, and never fabricates a record.

**Existing results** (`docs/oc_store_tests.md`; host only, SYNTHETIC records):

| Test group | Result |
|---|---|
| Truncation at every byte offset of the last two records and of the header; one bit flipped at every byte of a record | Every corrupt record rejected; valid prefix kept |
| Injected `EIO`/`ENOSPC`/short write/`EINTR`/directory-fsync failure (`-Wl,--wrap`), real `EFBIG` and `EACCES` | FAILED state; no durable acknowledgement after a failed sync; descriptor count unchanged |
| `SIGKILL` at random points (20 force-sync, 10 batched, 8 repeated rounds per run) | Every acknowledged record present and byte-exact; 20/20 repeated runs passed (tmpfs); also passes on btrfs with real `fdatasync` (about 33 s vs. 3 s) |
| Hub `SIGKILL` mid-capture on the Pi (`evidence/m3/.../06b0`) | LIVE: next open recovered 883 records with `torn=0 damaged=0` |
| Forced-sync append, `make bench-hist` (`YL626/evidence/s9-2-hub/bench-hist.txt`) | SIMULATED host: median 1.057 ms on ext4 (WSL2) vs. 2 µs on tmpfs; 290,000-record history scan in about 0.6 s |

**What the kill tests prove and do not prove.** `SIGKILL` ends the process, not the kernel: every completed `write()` still reaches the file through the page cache. These tests would pass with no fsync at all. They show recovery is consistent after process death. They **do not** show power-loss durability, that the SD card honours flush, or that sector writes are not reordered.

**Pending, required (Kacper; section 8, step 5):**
- (a) **Batching and fsync discipline on the Pi's SD card.** Compare per-record, batched (32 records / 500 ms) and no fsync: append latency distribution, throughput, syncs per record and CPU. `⟨PENDING⟩`
- (b) **Recovery after a real mid-write power cut.** At least 3 cuts on a disposable or backed-up card, each reported individually: records acknowledged before the cut against records recovered, torn and damaged counts, and any corrupt record accepted. `⟨PENDING⟩`

DESIGN §6 targets, kept as written:
- `append` p99 ≤ 1 ms; ≥ 10× fewer syncs than per-record; recovery ≤ 5 s.
- (a)+(b) ≥ 1,000 trials: 0 corrupt records accepted, all durable records recovered, no durable ack after a failed sync.
- (c) ≥ 3 cuts, each reported individually; supports but never proves crash consistency.

**Achieved so far.** 38 kill trials per run (20 + 10 + 8), repeated over 20 runs on tmpfs; every acknowledged record was recovered. Separately, the truncation and bit-flip sweeps cover every byte offset of the tested records, and the per-offset trial count is not tabulated. All of this is host-only, so (a)+(b) is not yet shown against the 1,000-trial target on the Pi. (c): 0 power cuts.

## 4. Domain metric: sustained LIVE sample delivery with drop accounting

**Why this metric.** It is the metric the product can honestly be measured on today. A diagnosis is only trustworthy if every sample in a capture window reached the hub: the hub rejects any capture that spans a `seq` gap. Real diagnostic accuracy cannot be measured. No controller timing profile is verified, so automatic LIVE diagnosis is disabled (section 7).

**Method.** For each reader instance, compare the reader's own counters (`STAT`/`SUMMARY`: sent, backpressure drops, drops while disconnected) with the hub's `SRC` lines (delivered, sequence gaps). `tools/eval/mech_e.py` does this over the soak's raw stdout. Each loss class is reported separately. The last report interval of a killed process (at most 60 s in the soak) is lost, so `unaccounted` is an estimate at that resolution.

| Run | Label | Result |
|---|---|---|
| M3 two-sensor capture, card at 60 mm (`evidence/m3/.../06a2`) | LIVE | light 1500 OK, distance 200 OK, 0 non-OK; 1700 records stored and read back twice |
| Two preliminary supervised runs (transcript `e948409e`) | LIVE-REPORTED | 6,789 samples, 0 sequence losses |
| 1 h rehearsal (Notes §31) | SIMULATED | 0.10 % unaccounted (263 samples), attributed to the abrupt kills and the shutdown: zero loss is **not** claimed |
| Graded soak, 48 h | LIVE | `⟨PENDING: per source: expected at 50/s and 6.7/s, sent, delivered, hub_seq_lost, drop_disconnected, backpressure, unaccounted, overruns; achieved rate per hour⟩` |

DESIGN §6 target, kept as written: 0 unexplained in 1 h idle; ≤ 0.1% loaded, all accounted.

**Why this qualifies.** The course lists "sustained sample rate with drop accounting" as an acceptable domain metric. The DESIGN §6 domain target (≥ 200 captures, ≥ 3 brightness/ambient/distance conditions: ≥ 95% correct, wrong-code ≤ 1%; UNKNOWN on bad input counts as correct rejection) could not be evaluated physically. Section 4.1 reports it on SYNTHETIC input only.

### 4.1 Secondary: decoder accuracy and safety (SYNTHETIC)

The production `oc_dsess` pipeline, fed by `bench/accuracy` with generated count-coded LED and distance streams. The ground truth is fixed by the documented contracts, never by the decoder (`bench/accuracy/ACCURACY.md`).

| Seeds | Scored trials | Correct | Incorrect acceptance | False rejection | Unsafe outputs |
|---|---|---|---|---|---|
| 370, 371 | 274 | 274 | 0 / 170 | 0 / 104 | 0 / 344 |
| 100–159 (review battery) | 8220 | 8218 | 0 / 5100 | 2 / 3120 | 0 / 10320 |

- **Band edges.** The effective acceptance window is narrower than the nominal bands. For on-time, 160–340 ms is accepted against a band of 100–400 ms. The effective minimum flash gap is about 220 ms against 150 ms nominal, which caused the 2 false rejections. No edge trial produced a wrong pattern.
- **Speed.** An accept takes 18.7–20.3 s (p50). Some rejections take the full 60 s capture.
- **Scope.** These are constructed software scenarios with a synthetic profile. They are **not** real-world or controller-specific diagnostic accuracy. The DESIGN target (≥ 200 captures under ≥ 3 physical conditions, ≥ 95 % correct) was **not** evaluated physically.

### 4.2 Sensor cooperation evidence

| Behaviour | Label | Evidence |
|---|---|---|
| Placement verdicts from real VL6180X data | LIVE | STABLE 192–196/200 at 30/60/100 mm; OUT_OF_RANGE at 150 mm; a moving target gave MOVING 41, STABLE 47, NO_TARGET 8 (`evidence/m3/.../03r`, `04a`); hand-held, not a calibration |
| No target is healthy hardware, not a fault | LIVE data, host replay | 3,639 samples classified, 0 FAULT, 320 NO_RANGE (`kacperm37/evidence/distance-health-2026-12-06`) |
| A capture is rejected on movement, a lost distance stream or a seq gap | SIMULATED / SYNTHETIC | `make test-fusion-mp`, `test-fusion`; accuracy harness positioning families |
| PiTFT Status follows target removal within seconds | LIVE-REPORTED | Notes §39.2, UI checklist 9/9 |

## 5. Fault-injection results

DESIGN §6 target: one run per failure-table row, ≥ 3 repeats, all rows exercised, 100% detected. **Achieved:** 13 of 16 rows have been exercised on SIMULATED or SYNTHETIC input (host suites, which repeat their scenarios). The shared-bus hang, power loss and clock rows are not. On the Pi, only the crash, hang and hub rows have been exercised (1–2 LIVE-REPORTED trials each, all detected), so the ≥ 3 LIVE repeats target is not met. Coverage is required per failure mode. The injection method may differ from a physical unplug, and the method is stated per row. Rows follow DESIGN §3 (as-built tags).

| Failure mode | Injection | Expected | Observed | Evidence | Outstanding |
|---|---|---|---|---|---|
| ADS1115 / ALS-PT19 failure | Fake I2C bus: NACK, timeout, `EIO` | non-OK samples, `SENSOR_FAIL`, `service=partial`; manual entry stays available | as expected (SIMULATED) | `make test-live`, `test-supervisor` | Physical disconnect on the Pi; a safe procedure is to be decided (no powered rewiring) |
| VL6180X failure | Simulated chip: NACK, silent reset, chip fault | setup re-runs; `SENSOR_FAIL`; no validated capture | as expected (SIMULATED) | `make test-distance`, `test-live` | Same as above; the FAULT classifier has never seen real faults |
| Shared I2C bus hang | none | both readers fail, degraded | **not tested** | — | Documented as untested |
| Reader crash | `SIGKILL` via pidfd | `CHILD_EXIT`, `DEGRADED`, restart after backoff, `SENSOR_VALID`, `RECOVERED` | host: recovered every time; Pi: f2 recovered, f1 recovered but mis-rated (5.1) | `s10-4-rehearsal`; Notes §39.7 (LIVE-REPORTED) | Soak faults at 8 h and 20 h `⟨PENDING⟩` |
| Reader hang | `SIGSTOP` | `NO_HEARTBEAT` after about 3 s, kill, restart | host 2.6 s; Pi f3 recovered | as above | Soak fault at 32 h `⟨PENDING⟩` |
| Hub crash (incl. UI) | `SIGKILL` | readers reconnect, `STORE_RECOVER`, UI restarts | Pi: about 3.9 s, UI restored, no `UI_FAIL` | Notes §39.7 (LIVE-REPORTED) | Soak fault at 40 h `⟨PENDING⟩` |
| Hub hang | `SIGSTOP` (host) | killed after missed heartbeats, restarted | as expected (SIMULATED) | `make test-supervisor` | Not run on the Pi |
| Supervisor death | test kills the supervisor | children exit on control EOF and parent-death signal | as expected (SIMULATED) | `make test-supervisor` (S4.6) | By decision nothing restarts it during the soak (Notes §39.4) |
| IPC malformed / protocol | invalid datagrams and control messages | drop and count; `PROTOCOL_VIOLATION` after repeats | as expected (SIMULATED) | `make test-ipc`, `test-ctl`, `test-supervisor` | — |
| Flash decode unrecognized | generated patterns | UNKNOWN / RETRY / MANUAL ENTRY, never an invented code | 0 unsafe in 10,320 trials | section 4.1 | No LED or controller input |
| Positioning invalid | simulated movement, lost distance stream | capture rejected with `POSITION` | as expected (SIMULATED) | `make test-fusion-mp` | — |
| Storage write failure | real `EFBIG` (`RLIMIT_FSIZE`), injected `EIO`/`ENOSPC` | `STORE_FAIL`; sensing and UI continue; result shown unsaved | as expected (SIMULATED) | `make test-store`, `test-ui-mp`, `test-fusion-mp` | Never `ENOSPC` on the Pi card |
| Storage corruption | truncation and bit flips | torn tail truncated; damaged segment kept and reported | as expected (SYNTHETIC) | `make test-store` | — |
| Display / buttons failure | nonexistent fb device | `UI_FAIL`; headless; sensing and storage continue | as expected (SIMULATED) | `YL626/evidence/integration-stage2c/08-*` | Not on the Pi |
| Power loss | none yet | recovery at next boot | **not tested** | — | Kacper power-cut experiment (section 3) |
| Clock | none | durations use monotonic time only | design property; no wall-clock trust flag exists | `src/oc_fallback_log.c` | — |

### 5.1 The f1 evaluator defect (12-minute LIVE smoke)

- **What happened.** In smoke run `s1` (the `dbec8f5` release, LIVE), the light-crash fault f1 was rejected as INCONSISTENT with reason `order_valid_before_ready`. The run verdict was REHEARSAL-FAIL.
- **Cause.** The cause was the evaluator, not the application. `CHILD_READY` (the replacement's first heartbeat) and `SENSOR_VALID` (the hub's report of its first OK sample) travel on independent control channels, so either can be logged first. The ordering rule was an evaluator assumption written in S10.3.
- **Fix (PR #63, tools only).** The order rule was removed, and a replacement must now always reach `CHILD_READY` to count as recovered (before the fix, a never-ready replacement could pass). There are 4 new fail-first tests; afterwards 71 evaluator and 102 soak-tool tests pass (`YL626/evidence/integration-stage2c/16–18`).
- **Preserved.** The original REHEARSAL-FAIL verdict is kept on the Pi as `derived.orig-REHEARSAL-FAIL`.
- **Not yet in the repository.** The raw f1 event lines and the re-evaluated verdict.
- **Related record.** `make memcheck-supervisor` on `dbec8f5` reported 0 Valgrind errors, but the suite **exited 2** on two timing checks: an unscaled 500 ms grace under Valgrind. It is not counted as a pass.

## 6. 48-hour soak (graded run `/home/openchair/ocg-runs/g1`)

To be filled only from the finished run's raw evidence and the verdict produced by evaluator `cf7fa30`.

| Field | Value |
|---|---|
| Start (`STARTUP_COMPLETE`, wall and mono) / end (`SUPERVISOR_STOPPING`) | `⟨PENDING⟩` |
| Continuous runtime (requirement ≥ 48 h; plan 48 h 30 min) | `⟨PENDING⟩` |
| Verdict and every check (`derived/VERDICT`, `summary.txt`) | `⟨PENDING⟩` |
| Build identity: `BUILDINFO` commit, `dirty`, binary SHA-256, unchanged at end | `⟨PENDING⟩` |
| Run evidence: `SHA256SUMS` verified on the Pi and after the copy; archive SHA-256 | `⟨PENDING⟩` |
| Heartbeats: `HB_SUMMARY` count per component, maximum gap | `⟨PENDING⟩` |
| CPU % per process over time (plot), steady-state mean and max | `⟨PENDING⟩` |
| RSS per process over time (plot), growth per 24 h; supervisor fds | `⟨PENDING⟩` |
| Event counts and sample accounting (section 4) | `⟨PENDING⟩` |
| Disk growth: measured bytes/h (`DISK` records) vs. the 8 MiB/h upper bound | `⟨PENDING⟩` |
| Faults: 8 h light `SIGKILL`, 20 h distance `SIGKILL`, 32 h light `SIGSTOP`, 40 h hub `SIGKILL`; delivered, detect / valid / service ms, `DEGRADED` seen, `STORE_RECOVER` (hub) | `⟨PENDING⟩` |
| Log excerpts for one fault: detection, degradation, recovery | `⟨PENDING⟩` |
| Log continuity (contiguous seq, no discontinuity), `UI_START` per hub instance, `UI_FAIL` count | `⟨PENDING⟩` |
| Orderly end: `SUPERVISOR_STOP exit=0 shutdown=clean`, `STORAGE_FINAL` matching `STORE_CLOSE rc=0 inst=N` | `⟨PENDING⟩` |
| Unexplained restarts, runner errors, operator actions | `⟨PENDING⟩` |

## 7. Limitations

- **Automatic diagnosis.** Automatic LIVE diagnosis is **disabled**. The only controller table (Dynamic Controls SHARK) is PROPOSED, with no verified timing profile. Manual lookup shows no meaning for an unapproved table. No wheelchair, LED emulator or real flash pattern has been captured or decoded.
- **Hardware validation.**
  - The distance runs were hand-held, with the ruler measured from the breadboard, so they are not a calibration.
  - Optical gain, rate and shroud geometry are unmeasured.
  - No sensor has been physically disconnected on the Pi.
  - The shared-bus hang and power loss are untested.
  - Several Pi results are LIVE-REPORTED until their raw files are imported.
- **Experiments.**
  - The Mechanism E comparison exists only on the host, idle, with 5 trials per kind.
  - The CPU difference is unresolved.
  - No loaded measurement exists yet.
  - Recovery trial counts are far below the DESIGN target of 30.
  - Latency excludes sensor conversion.
  - Sample accounting across abrupt kills is inexact.
- **Design targets not met as designed.**
  - The LIVE distance rate (about 6.7/s) is below the M2 target of 10–20/s.
  - The replay input backend was never built.
  - The storage evidence cap refuses new records at 64 MiB rather than "keep everything".
- **Deferred or unsuccessful checks.**
  - `memcheck-supervisor` exited 2 on timing checks (0 memory errors).
  - The ASan supervisor suite needed a 900 s timeout.
  - The mutation campaign, an extra F4a Valgrind run, an independent review and the systemd installation were deferred.
  - The 1 h LIVE rehearsal was replaced by a 12-minute smoke (an approved deviation, Notes §39.4).
- **Power.** Mains supply only; no battery has been chosen or measured.

**Conclusion.** `⟨PENDING: written after the soak verdict and the section 8 experiments; no success claim before then⟩`

## 8. Remaining measurements (summary)

| Step | Owner | Satisfies |
|---|---|---|
| 1. Preserve and verdict the soak; extract latency, accounting and resources | Alan | course §3.4; this report §6, §2.2, §4 |
| 2. Import the LIVE-REPORTED raw evidence (Stage 2C, smoke `s1` with steps A/B, release smoke) | Alan | turns LIVE-REPORTED into LIVE |
| 3. Pi Mechanism E tools run, idle vs. loaded (PI-SIM) | Alan | latency under load, §2.2 |
| 4. Pi baseline comparison, idle and loaded (PI-SIM) | Alan | mechanism comparison, §2.1 |
| 5. Pi storage fsync-policy comparison and power cuts | Kacper | Mechanism D, §3 |
| 6. RSS/CPU plots from the soak | either | §6 |

**Rubric coverage.** The idle/loaded latency distributions on the Pi (steps 3 and 1), CPU/RSS per process over the soak (steps 1 and 6), the mechanism comparisons on the Pi (steps 4 and 5) and the soak itself all depend on this table. Everything else in this report is filled from existing evidence.
