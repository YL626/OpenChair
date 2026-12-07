# OpenChair

OpenChair is a handheld Raspberry Pi-based diagnostic reader for powered wheelchairs. It uses non-contact optical sensing to capture the blink pattern of a wheelchair controller's existing diagnostic LED. A separate distance sensor validates that the reader is positioned correctly before a reading is accepted.

The software will decode supported, verified controller-specific patterns and show an understandable explanation. Unknown or unreliable readings must not produce an invented diagnosis; the device will instead offer retry or manual code entry. The product is designed to operate fully offline.

> **Status: development (M3).** What exists: a native Linux/WSL2 C23 build and test system; the `oc_sample` codec and `AF_UNIX SOCK_SEQPACKET` IPC; the hub's receiver and per-source state machine; light (ADS1115) and distance (VL6180X) reader processes with SIMULATED and LIVE input backends; the `oc_store` storage library (Mechanism D), used by the hub's bounded capture mode; two live bring-up probes; and the supervisor (`--role supervisor`, Mechanism E's process manager, issue #16), which launches the hub and both readers as four cooperating processes, applies the recovery policy (restarts failed readers and the hub), writes the append-only fallback log and shuts the children down in order. Also implemented and host-tested only (SIMULATED/SYNTHETIC, integration branch): optical analysis and decoding (S5), position-gated fusion (S6), controller lookup and diagnostic decision (S7), the UI model with host text backends (S8, S9) and their integration (S10). What does not exist yet: a verified controller profile (so LIVE automatic diagnosis stays disabled), the PiTFT/GPIO UI backends, and the deployed application. **The supervisor is host-tested only (SIMULATED); it has not been run on the Pi.** The first LIVE sensor evidence was recorded on the Pi 3B+ in PR #59 (`evidence/m3/pi-2026-12-03/` on `main`): VL6180X register readback and distances, a two-sensor LIVE capture read back from `oc_store`, and a distance-reader kill, all run *without* the supervisor (the unsupervised M3 demo). It does not verify distance accuracy, optical diagnosis or supervised recovery. Passing host tests is not hardware evidence.

## Target hardware

- Raspberry Pi 3 Model B+
- Adafruit ALS-PT19 analog light sensor (optical sensing)
- Adafruit ADS1115 16-bit I²C ADC, address `0x48`, receiving the ALS-PT19 output on channel A0
- Adafruit VL6180X distance/proximity sensor, I²C address `0x29`
- Adafruit PiTFT 2.2" 320x240 HAT Mini Kit (#2315), connected over SPI
- Physical tactile switches for navigation
- 32 GB microSD card
- Regulated 5 V / 2.5 A supply for development and testing
- Rechargeable battery system: planned, but not selected or implemented

## Operating system and development environment

- **Deployment target:** Raspberry Pi OS Lite 64-bit is the preferred deployment system, pending actual hardware verification. It has not been finalized or tested on hardware.
- **Current development environment:** WSL2 Ubuntu with GCC 15.2.0 and GNU Make 4.4.1.
- **Language and flags:** the systems core is written in C23 and compiled with `-std=c23 -Wall -Wextra -Werror -pedantic`.
- **Simulation:** software-first development will use simulated sensor inputs until hardware is available. Simulation does not constitute live-hardware verification.

## Milestone status

| Milestone | Status |
|-----------|--------|
| M0 | Repository setup verification is complete, subject to closing the remaining documentation and collaboration items. |
| M1 | Project/problem memo received professor approval (5/5). The local memo has since been updated to reflect the current design. |
| M2 | Design document written (`DESIGN.md`). Live hardware verification (issues #10–#13) remains to be completed. |
| M3 | In progress. Both reader processes and the hub-to-`oc_store` capture path are host-tested (SIMULATED / fake-I2C). LIVE Pi evidence (PR #59, unsupervised): VL6180X readback and distances, a two-sensor LIVE capture with read-back PASS, a reader kill. Supervised operation on the Pi is not yet evidenced. |

Mechanisms **E** (multi-process isolation and supervision) and **D** (custom crash-consistent storage) are agreed by both partners; the mapping is in `DESIGN.md` §2.

## Repository structure

```
.
├── CLAUDE.md             # team and development rules
├── PROBLEM.md            # problem memo
├── DESIGN.md             # design document (architecture, mechanisms, failure table, evaluation)
├── Makefile              # native Linux/WSL2 build and test targets (see below)
├── README.md
├── .gitignore
├── src/ + include/       # C23 systems core (headers in include/, one .c per module in src/)
│   ├── main.c            # CLI entry: --version, --help, --role dispatch
│   ├── oc_role*.c        # role option parsing and the hub / reader process loops
│   ├── oc_sample.c       # oc_sample wire codec and message envelope
│   ├── oc_ipc*.c         # SOCK_SEQPACKET transport, data-plane message codec, HELLO policy
│   ├── oc_spawn.c, oc_fd_sys.c, oc_fallback_log.c, oc_ctl_msg.c, oc_ctl_chan.c, oc_role_ctl.c, oc_role_supervisor.c, oc_recovery.c  # S4: spawn, fallback log, control codec and transport, child-side control, the supervisor role, the recovery policy (readers restart since S4.5B, the hub since S4.5C)
│   ├── oc_hub*.c         # hub receiver, per-source state machine, sequence accounting
│   ├── oc_capture*.c     # M3 capture mode: hub samples into oc_store, read-back verification
│   ├── oc_store*.c       # oc_store storage library (Mechanism D)
│   ├── oc_ads1115.c, oc_light.c        # ADS1115 driver and light-reader adapter
│   ├── oc_vl6180x.c, oc_distance.c     # VL6180X driver and distance-reader adapter
│   ├── oc_i2c_linux.c, oc_reader_backend.c, oc_sim_source.c  # LIVE / SIMULATED input
│   └── crc32.c, oc_backoff.c, oc_clock.c, oc_runlog.c, version.c  # shared helpers
├── docs/
│   ├── IMPLEMENTATION_NOTES.md  # low-level detail behind DESIGN.md
│   ├── oc_store.md, oc_store_tests.md  # storage format, recovery, test map
│   ├── vl6180x.md        # distance reader and its live bring-up procedure
│   └── light_probe.md    # light probe and its live bring-up procedure
├── tools/
│   ├── distance_probe.c  # live VL6180X bring-up probe (make probe)
│   └── light_probe.c     # live ADS1115/ALS-PT19 bring-up probe (make probe-light)
├── tests/                # unit tests, fault injection, multiprocess suites, fakes
│   └── fixtures/         # simulated/replayed sensor data (empty)
├── transcripts/          # raw Claude Code transcripts (milestone artifacts)
├── YL626/
│   ├── PROMPTLOG.md
│   └── REFLECTION.md
└── kacperm37/
    ├── PROMPTLOG.md
    └── REFLECTION.md
```

### Deployment and the soak (S10.4, #43/#45; DRAFT, not yet performed on the Pi)

Nothing below has been run on the Raspberry Pi yet. Hardware access (I2C, PiTFT, GPIO buttons) is verified on the device first; this procedure deliberately does not guess device overlays, pin mappings or group memberships.

1. **Clean Pi.** Raspberry Pi OS (Lite, 64-bit preferred), `sudo apt install build-essential git` (gcc, make; `python3` and `flock` are part of the base system: check `python3 --version` (>= 3.9 for pidfd) and `flock --version`). Enable I2C (`sudo raspi-config` > Interface Options > I2C) and **verify** the devices before going further: `ls -l /dev/i2c-1`, then `make probe` / `make probe-light` (docs/vl6180x.md, docs/light_probe.md).
2. **Build.** Clone to `/opt/openchair`, check out the approved final commit, `make release`. `build/release/plain/BUILDINFO` must show `dirty=0`.
3. **Configure.** `sudo cp deploy/openchair.env.example /etc/openchair/openchair.env` and adjust (paths are absolute; `OC_INPUT=live`; the UI lines only once the physical UI is verified). Create the service user `openchair` (`sudo useradd --system --home /var/lib/openchair openchair`) and give it access to the device nodes you verified in step 1.
4. **Ordinary operation (systemd).** `sudo cp deploy/openchair.service /etc/systemd/system/ && sudo systemctl daemon-reload && sudo systemctl enable --now openchair`. systemd only starts our supervisor, restarts the supervisor itself, and asks it to stop (`KillMode=mixed`: SIGTERM to the supervisor, which stops its children in order). The supervisor restarts the hub and readers. The service has no network dependency. Logs: `/var/log/openchair/fallback.log*` and `journalctl -u openchair`.
5. **Soak.** Stop the service first (`sudo systemctl stop openchair`); the launcher's instance lock (`OC_LOCK`) refuses a second instance anyway. Measure the storage rate with a rehearsal, then start the graded run as the service user:
   ```
   sudo -u openchair python3 tools/soak/ocsoak.py start --env /etc/openchair/openchair.env \
        --run-dir /var/lib/openchair/soak/rehearsal-1 --rehearsal                 # 1 h, 4 faults
   make soakcheck RUN=/var/lib/openchair/soak/rehearsal-1                         # evidence_bytes_per_hour
   sudo systemd-run --unit=openchair-soak --uid=openchair --gid=openchair -p KillMode=process --collect \
        python3 /opt/openchair/tools/soak/ocsoak.py start --env /etc/openchair/openchair.env \
        --run-dir /var/lib/openchair/soak/graded-1 --graded --expected-bytes-per-hour <measured>
   ```
   `KillMode=process` matters: if the runner exits, systemd must not kill the supervisor it launched. (Alternatively start the runner under `setsid nohup`; it ignores SIGHUP and the supervisor runs in its own session either way.) A graded run refuses SIMULATED input, an unidentified or dirty build, a changed schedule, a missing storage rate and, unless explicitly approved, a headless UI. If the runner itself is interrupted: `ocsoak.py resume RUN` (same boot only; the verdict then reports the run INCOMPLETE because the supervisor's exit status can no longer be observed). Abort: `ocsoak.py stop RUN`. Verdict: `make soakcheck RUN=...`. Details and pass/fail criteria: `tools/soak/README.md`.

## Build and test

The build is native to Linux/WSL2 (GCC, GNU Make). There is no cross-compilation; the Raspberry Pi deployment procedure (above) is a draft not yet performed on the device. The single executable, `openchair`, offers `--version` / `--help` and the `--role` processes described below. The supervisor, optical analysis (S5), position-gated fusion (S6), controller lookup and diagnostic decision (S7), UI model (S8, S9) and their integration (S10) exist and are host-tested only, with SIMULATED or SYNTHETIC input. It is not yet the deployed application: the UI runs only through host text backends (no PiTFT or GPIO backend), no verified controller profile exists, so LIVE automatic diagnosis stays disabled, and none of this has run on the Pi.

| Target | Behavior |
|--------|----------|
| `make` / `make all` | Builds `build/plain/openchair`. |
| `make test` | Builds and runs the `oc_store` storage tests and the smoke test (`build/plain/`). The smoke test runs the real `openchair` binary and checks its output and exit status. A failing check makes `make test` exit nonzero. |
| `make asan` | Rebuilds in a separate tree (`build/asan/`) with AddressSanitizer + UBSan (UBSan findings are fatal) and runs the same storage and smoke tests. |
| `make memcheck` | Runs the plain (non-sanitized) storage tests, the smoke test and its `openchair` children under Valgrind, failing on any error or definite/possible leak. Logs go to `build/valgrind-*.log`. Requires `valgrind` to be installed. |
| `make test-store` | Builds and runs only the `oc_store` storage tests (`tests/test_store*.c`) with synthetic input; see `docs/oc_store_tests.md`. Set `TMPDIR` to put the test stores on a disk-backed filesystem (by default `/tmp`, often tmpfs, where `fdatasync` is a no-op). |
| `make asan-store` | The same storage tests under ASan/UBSan. |
| `make memcheck-store` | The same storage tests under Valgrind. It reports Valgrind errors separately from test failures. |
| `make test-multiproc` / `asan-multiproc` / `memcheck-multiproc` | S3C **core** multiprocess suite alone (real hub + two reader processes, SIMULATED samples): plain, under ASan/UBSan, and under Valgrind with every exec'd child traced (`build/valgrind-mp-*.log`). The core suite is also part of `make test` and `make asan`. |
| `make test-stress` / `make asan-stress` | S3C **stress/negative** scenarios, kept out of `make test`: real descriptor exhaustion in the hub (T8) and same-instance respawn with a reset sequence (T7). |
| `make test-capture` / `asan-capture` / `memcheck-capture` | M3-A capture units: payload codec, `oc_capture` over a **real** `oc_store` (exact read-back, arming, tick schedule, reused directory), and injected storage failures. Part of `make test` / `make asan`. |
| `make test-m3a` / `asan-m3a` / `memcheck-m3a` | M3-A **multiprocess** suite (dedicated, not in `make test`): real hub with capture + two reader processes, real `EFBIG`, hub `SIGKILL` recovery. `memcheck-m3a` traces every child (`build/valgrind-m3a-*.log`). |
| `make test-roles` / `asan-roles` | Unit tests of the pure S3C modules (backoff, simulated source, option parsing). |
| `make test-distance` / `asan-distance` / `memcheck-distance` | Runs only the VL6180X driver and distance-adapter tests (`tests/test_distance.c`) against a **simulated** sensor: setup readback, silent-reset and chip-fault recovery, offset calibration. Also part of `make test` and `make asan`; see `docs/vl6180x.md`. |
| `make test-position` / `asan-position` / `memcheck-position` | Runs only the `oc_position` placement/stability gate tests (`tests/test_position.c`, synthetic samples). Also part of `make test` and `make asan`. The revised `oc_position` interface was approved by Alan on 2026-12-03 (`docs/vl6180x.md` §5); S6 fusion uses it in the hub with SIMULATED input only. |
| `make probe` | Builds `build/plain/distance_probe`, a live bring-up and calibration tool that reads the VL6180X over `/dev/i2c-N` and prints timestamped LIVE samples (with range-error name and position verdict) plus attempt-time and range distributions. `--calibrate MM` suggests an offset; `--offset MM` applies one. It only reads a real sensor on the Pi; the procedure is in `docs/vl6180x.md` §4. |
| `make probe-light` | Builds `build/plain/light_probe`, a live bring-up tool that reads the ADS1115 (ALS-PT19 on A0) over `/dev/i2c-N` and prints timestamped raw ADC readings. Only reads a real sensor on the Pi; see `docs/light_probe.md`. |
| `make test-optic` / `asan-optic` / `memcheck-optic` | S5 optical analysis (`oc_pulse` pulse detection, `oc_flash` flash-pattern recognition) on deterministic **SYNTHETIC** samples; pure logic, no hardware, sockets or files. Part of `make test` / `make asan` / `make memcheck`. |
| `make test-fusion` / `asan-fusion` / `memcheck-fusion` | S6 position-gated capture core `oc_fusion` on deterministic **SYNTHETIC** samples; pure logic. Part of `make test` / `make asan` / `make memcheck`. |
| `make test-diag` / `asan-diag` / `memcheck-diag` | S7 controller registry (`oc_ctrl`), diagnostic decision (`oc_diag`), result codec (`oc_diag_fmt`), result storage and history over a real `oc_store` in a temporary directory (`oc_diag_store`), and the in-hub lifecycle (`oc_dsess`); SYNTHETIC fixtures only. Part of `make test` / `make asan` / `make memcheck`. |
| `make test-ui` / `asan-ui` / `memcheck-ui` | S8 display model (`oc_disp`, memory and host text backends), debounced button input (`oc_input`, SIMULATED levels), list navigation (`oc_ui_list`), the S9.1 UI state machine (`oc_app`) driven through a fake hub over the real `oc_dsess` / `oc_diag_manual`, and the S9.2 hub adapter (`oc_hub_ui`: CLI keys, SCREEN output backpressure over real pipes, command execution); host-only, no GPIO or PiTFT. Part of `make test` / `make asan` / `make memcheck`. |
| `make test-ui-mp` / `asan-ui-mp` / `memcheck-ui-mp` | S9.2 **multiprocess** UI suite (dedicated, not in `make test`): the real hub with `--ui cli` (keys written to its stdin, `SCREEN` lines read from its stdout) and SIMULATED readers: UI capture saved and listed in History, SHARK unavailable plus manual lookup, a `--input live` hub without readers, a real `EFBIG` result shown unsaved, reader failure and recovery in Status, key EOF during a capture. |
| `make bench-hist` | S9.2 **host-only measurement**, not a test: start-up history scan, store reopen and forced-sync append over a nearly full evidence stream (`build/plain/bench_hist [records [base_dir]]`). Not Raspberry Pi evidence. |
| `make test-fusion-mp` / `asan-fusion-mp` / `memcheck-fusion-mp` | S6.2 **multiprocess** suite (dedicated, not in `make test`): hub + two SIMULATED readers, one fusion attempt with the SYNTHETIC test profile; valid pattern, distance reader killed, movement, light connection lost / reader killed; S7.2 results persisted with `--store-dir` and read back after a restart, and a real `EFBIG` leaving a result shown but unsaved. Not hardware or controller evidence. |
| `make test-lathist` / `asan-lathist` / `memcheck-lathist` | S10.3 bounded latency histogram `oc_lathist` (layout, nearest-rank bound against exact percentiles, overflow/negative handling, sparse text form). Part of `make test` / `make asan` / `make memcheck`. |
| `make test-evaltools` | S10.3 Python unit tests of the Mechanism E evaluation tools in `tools/eval/` (log parsing, percentiles, trial timelines, `/proc` monitor and injector on a fake `/proc`); starts no processes. Not in `make test`. Usage of the tools and the host demonstration: `tools/eval/README.md` (host-generated SIMULATED output is not Pi evidence). |
| `make test-live` / `asan-live` / `memcheck-live` | M3-B input-mode scenarios (real processes; **no hardware is read**): origin enforcement between hub and readers, refusal to run on a missing I2C device, and the reader loop over a *fake* bus (reconnect, non-OK samples, LIVE-labelled capture). Part of `make test` / `make asan`. The backend unit tests (`tests/test_reader_backend.c`) run under `make test-roles`. |
| `make test-spawn` / `asan-spawn` / `memcheck-spawn` | S4 slice 1: `oc_spawn` (fork/exec with the control channel on fd 3) over real fork/exec of a test helper, plus injected fork/`waitpid`/`close_range` failures. Part of `make test` / `make asan`. The supervisor uses it to launch its children. |
| `make test-flog` / `asan-flog` / `memcheck-flog` | S4 slice 2: `oc_fallback_log` (the supervisor's append-only text log: per-line `fdatasync`, rate limit, rotation, stderr fallback) with injected clocks and syscall fault seams. Part of `make test` / `make asan`. Since S4.5D: a separately budgeted critical class (lifecycle evidence that a routine flood cannot consume), counted per class in SUPPRESSED and LOG_CLOSE. |
| `make test-ctl` / `asan-ctl` / `memcheck-ctl` | S4 slices 3 and 4A: the control-channel transport (`oc_ctl_chan`) and the supervisor <-> child control-message codec (`oc_ctl_msg`: HEARTBEAT, EVENT, AUTHORIZE, AUTHORIZE_ACK, SHUTDOWN), golden vectors, exhaustive bit flips and fuzzing, and the `SOCK_SEQPACKET` receive rule (truncation, EOF with data still queued) on a real socketpair. Part of `make test` / `make asan`. |
| `make test-ctl-child` / `asan-ctl-child` | S4 slice 4B: real `--supervised` hub and reader processes driven over fd 3 by a test supervisor (heartbeats, events, AUTHORIZE outcomes, control EOF, SHUTDOWN). SIMULATED. Part of `make test` / `make asan`. |
| `make test-supervisor` / `asan-supervisor` / `memcheck-supervisor` | S4 slices 4C/4D: `openchair --role supervisor` end to end: authorized startup sequence, both SIMULATED streams into the hub and `oc_store` (capture PASS), startup-failure paths with a fake child, teardown. Since S4.5B: reader crash, hang (SIGSTOP), control-EOF and startup-failure recovery, restart storm to EXHAUSTED, delayed termination (KILL_PENDING via the test-only `openchair_killseam`), deferral while the hub is unavailable, stale-instance rejection, shutdown without restart. Since S4.5C: hub crash, hang, control-EOF, startup-failure and KILL_PENDING recovery, re-authorization of surviving readers (fresh auth_seq, matching ACK; NOT_READY reconnects), refused/unacknowledged authorization charged to the hub, simultaneous hub and reader failure, hub recovery with a reader EXHAUSTED, storage recovery with a second capture readback, shutdown during hub recovery. Since S4.5D: claims reconciled from heartbeat level state when hub events are lost (SOURCE_DOWN, FIRST_SAMPLE, SOURCE_VALID, STORE_RECOVER, STORE_FAIL), no resurrection of retired instances, critical evidence preserved under a routine log flood, sustained invalid traffic treated as one protocol failure, drain fairness under a flood. Since S4.6: orderly shutdown (SHUTDOWN with bounded grace, readers before the hub, SIGKILL escalation for stopped or unresponsive children, a second signal skips the grace, KILL_PENDING reported as an incomplete shutdown with exit 4), children exit when the supervisor dies (control EOF, parent-death signal), and every run's process group is cleaned up even when the test is interrupted. No hardware. Part of `make test` / `make asan`. |
| `make test-recovery` / `asan-recovery` / `memcheck-recovery` | S4 slice 5A: the supervisor's per-child recovery policy (pure state machine with deterministic timestamps: startup grace, 3-missed-heartbeat hang, 1-30 s backoff, 5-failures-in-10-minutes budget, KILL_PENDING). Wired into the supervisor since S4.5B (readers) and S4.5C (hub); the values are provisional until measured on the Pi. Part of `make test` / `make asan`. |
| `make clean` | Removes `build/`. |
| `make release` | S10.4: builds the deployed binary from scratch in its own tree (`build/release/plain/openchair`, the tested plain flags; development trees untouched) and writes `BUILDINFO` next to it (commit, dirty flag, compiler, flags, binary SHA-256). |
| `make test-soaktools` | S10.4 Python unit tests of the soak runner and verdict (`tools/soak/`): synthetic run directories, log collection under rotation, schedule state, build identity, disk decisions, launcher and runner locks. |
| `make soak-smoke` | S10.4 short **SIMULATED** process-level smoke test (about 3 min): two real short rehearsals, concurrent launch refused, runner killed and resumed. Exercises the tooling only; never soak evidence. |
| `make test-baseline` / `asan-baseline` / `tsan-baseline` / `memcheck-baseline` | S10.5 (#39) single-process **threaded comparison baseline** for Mechanism E (`bench/baseline/`, experiment only, never part of `openchair`): bounded-queue tests and process-level tests of `oc_baseline` (thread exit, hang abandonment, restart policy, clean shutdown) under the plain build, ASan/UBSan, ThreadSanitizer and Valgrind. |
| `make baseline-compare OUT=<new dir>` | S10.5 short **SIMULATED** host comparison of the multiprocess system and the threaded baseline (steady state, crash, hang, repeated faults; about 15 min). Method and limitations: `tools/eval/BASELINE.md`. Not the final evaluation; never Pi evidence. |
| `make test-accuracy` / `asan-accuracy` / `memcheck-accuracy` | S10.6 (#41) **diagnostic-accuracy harness** (`bench/accuracy/`, evaluation tooling, never part of `openchair`): generator ground-truth and scoring tests, plus process tests of `oc_accuracy` (fixture against spec, refusal of malformed scenarios, schedule export, one seeded end-to-end run), under the plain build, ASan/UBSan and Valgrind. SYNTHETIC/SIMULATED only. |
| `make accuracy-eval OUT=<new dir> [ACC_SEED=370]` | S10.6 seeded **SYNTHETIC** accuracy evaluation of the production `oc_dsess` pipeline (seconds): raw results, ground truth and generated summaries. Method, metrics and limitations: `bench/accuracy/ACCURACY.md`; physical emulator procedure (not yet run): `bench/accuracy/LED_EMULATOR.md`. Not emulator or wheelchair evidence. |
| `make soakcheck RUN=dir` | S10.4: offline soak verdict over a run directory (writes `RUN/derived/` only). Rehearsals and SIMULATED runs are reported as `REHEARSAL-...` and never as a graded pass. |
| `make run` | **Not available.** Prints a message and exits nonzero. |
| `make deploy` | Does not exist. |

### Role processes (SIMULATED by default; LIVE since M3-B, host-tested only)

`openchair --version` and `--help` are unchanged. The same executable can also run as one of four cooperating processes: the supervisor launches the hub and the two readers (supervised operation, `--supervised`), or the hub and readers can be started directly for tests with explicit test configuration (`--unsupervised-test`). The input mode is explicit: `--input sim` (or the alias `--simulate`) gives synthetic readings labelled **SIMULATED**; `--input live` reads the real ADS1115 and VL6180X over I2C and labels them **LIVE**. The LIVE path is covered by host tests against fakes only; LIVE readings were taken on the Pi in PR #59 with the hub and readers started directly (unsupervised); supervised LIVE operation has not been run on the Pi, and passing host tests is not hardware evidence.

```
openchair --role hub --input sim|live --unsupervised-test --runtime-dir DIR --session-id HEX
          [--light-instance N] [--distance-instance N] [--stat-ms N] [--lifetime-ms N]
openchair --role light|distance --input sim|live --runtime-dir DIR --session-id HEX --instance N
          [--i2c-dev PATH]   # live only, default /dev/i2c-1
          [--period-ms N] [--stat-ms N] [--lifetime-ms N]
openchair --role help        # full option list, including the testing controls
```

- `DIR` is a caller-created directory (mode 0700, owned by you); the hub listens on `DIR/hub.sock`.
- **The hub's session id and authorized instances are explicit command-line test configuration** (`--unsupervised-test`). This is not supervisor authorization; no authorization message crosses a process boundary in this mode. Under the supervisor (`--supervised`), the supervisor draws the session id, allocates a fresh instance per spawned process and authorizes readers with AUTHORIZE over the control channel (fd 3).
- **The hub and its readers must use the same mode.** The hub authorizes exactly one origin for both sources, so a SIMULATED reader is rejected by a LIVE hub (and the reverse) with `BAD_ORIGIN`, exit 3. Conflicting mode options (`--simulate` with `--input live`) and `--i2c-dev` without `--input live` are usage errors.
- LIVE readers: the I2C device is opened once and kept across hub reconnects. If it cannot be opened the reader exits 3 and sends nothing. A hardware error becomes a non-OK sample (`NACK`/`TIMEOUT`/`IO_ERR`, value 0, counted in `non_ok=`); a LIVE reader never falls back to simulation. Default periods: light 20 ms, distance 150 ms in LIVE mode (50 ms simulated); both unmeasured starting values, set with `--period-ms`. `--lifetime-ms` and `--unsupervised-test` stay available for controlled LIVE demonstrations (the M3 demo in PR #59 used them).
- Fault injection is simulated-only: `--fault-every`, `--drop-conn-on-sigusr1`, `--test-fd-headroom` and `--test-fsize-limit` are rejected with `--input live`.
- S7.2 results: `--store-dir DIR` (hub) keeps every diagnostic result durably in `oc_store` (evidence stream, forced sync) and prints the newest 8 as `DIAGHIST`/`DIAGHIST_ENTRY` lines at start-up; each attempt prints a `DIAGRESULT` line with `saved=0|1`. It is mutually exclusive with `--capture-dir`. `--fusion-test-attempts N` repeats the SIMULATED test attempt. Results from the synthetic definition are labelled `label=SYNTHETIC-TEST diagnosis=NO`; LIVE automatic diagnosis stays disabled.
- S6.2 fusion testing, `--input sim` only (rejected with `--input live`): `--sim-flash-pattern` (light reader plays a fixed SYNTHETIC count-coded test pattern), `--sim-move-after-ms N` (distance reader jumps 40/60 mm after N ms), and on an unsupervised hub `--fusion-test-begin-ms N` (one position-gated capture attempt N ms after READY, reported as `FUSION`/`FUSSTAT`/`FUSRESULT` lines labelled `profile=SYNTHETIC-TEST diagnosis=NONE`). No verified controller profile exists, so fusion is off otherwise and never yields a LIVE diagnosis.
- Testing controls, available only with `--input sim` / `--unsupervised-test`: `--fault-every N` (every Nth attempt is a TIMEOUT), `--drop-conn-on-sigusr1` (SIGUSR1 makes a reader drop its socket and reconnect in the same process, keeping instance and sequence), `--hello-timeout-ms`, `--test-fd-headroom N` (hub lowers `RLIMIT_NOFILE` after start-up so only N more descriptors can be opened).
- Each process prints `key=value` lines on stdout: `READY`, `STAT`/`SRC`, `EVENT`, `SUMMARY`. `READY` and `SUMMARY` are delivered with a bounded retry and a failure to deliver them makes the process exit 4; routine lines are dropped (and counted) rather than queued if the reader of the pipe is slow. A process killed with SIGKILL writes no `SUMMARY`.
- Exit codes: 0 clean, 2 usage, 3 configuration or permanent HELLO rejection, 4 runtime failure.

### Supervised application (S10.1, #42; SIMULATED, host-tested only)

The supervisor starts the hub and both readers and restarts any that fail (S4). Since S10.1 it also passes the result store and the text UI to every hub instance, including replacements:

```
mkfifo /path/ui-keys /path/ui-screen            # dedicated UI endpoints (FIFOs)
cat /path/ui-screen &                           # a screen consumer must exist first
openchair --role supervisor --input sim --runtime-dir RT --log-dir LOG \
          --store-dir STORE --ui cli --ui-in /path/ui-keys --ui-out /path/ui-screen
exec 3<>/path/ui-keys; printf 'e' >&3            # keys: u/d/b/e (k/j/h/l); cli3 has no b
```

- `--ui` under the supervisor requires `--ui-in` and `--ui-out`. The hub opens them itself (nonblocking, close-on-exec, its own file description), so the supervisor's terminal or pipes never become nonblocking and no other process holds them. Only FIFOs are accepted until the PiTFT/GPIO backends exist (hardware-dependent).
- If an endpoint cannot be opened (e.g. no screen reader: `ENXIO`) or the screen consumer goes away, the hub logs `UI_FAIL`, runs headless and keeps sensing; the supervisor sees no failure.
- **FIFO lifetime (both endpoints).** A hub opens its endpoints once, at its start, and never reopens them. The key writer must hold `ui-keys` open for the hub's whole life (as `exec 3<>` above): a writer that opens, writes and closes (`echo e > ui-keys`) delivers end-of-file, after which that hub ignores the input until it is replaced. The screen consumer must be attached before the hub starts and stay attached; if it is absent at start (`ENXIO`) or leaves (`EPIPE`), that hub stays headless. Only a hub restart reopens the endpoints. Recovery without a restart is left to the PiTFT/GPIO adapter design.
- **Store ownership.** Exactly one process opens `--store-dir`: the current hub (the supervisor waits until a killed hub is reaped before starting its replacement). `oc_store` has no lock, so a second supervisor or a hand-started hub on the same `--store-dir` is NOT prevented by the store; do not start a second instance on the same directories (S10.4 adds a launcher-level lock for deployment and the soak runner).
- A replacement hub discards input that was queued while no hub was running (`UI_START ... stale=N`) and starts idle at the main menu; it reopens and recovers the same `--store-dir` only after the old hub was reaped, and History still lists earlier results.
- `--store-dir` excludes `--capture-dir`; store and UI paths must be outside `--runtime-dir` (and the store outside `--log-dir`). Automatic LIVE diagnosis stays disabled.
- Tests: `make test-supervisor` (scenarios `e_sui_*`; `OC_TEST_ONLY=e_sui` runs just these) and `make test-ctl-child` (`s_hub_ui_live_disabled`).

### M3-A capture mode (SIMULATED, software-only)

`openchair --role hub ... --capture-dir DIR [--capture-ms N]` persists the samples the hub accepts from both readers (a source that is silent for longer than `--capture-fresh-ms` inside the window fails the capture) into `oc_store`'s trace stream during a bounded window (default 60 s, hard maximum 600 s), then syncs, reads them back, closes, reopens and reads back again, and prints `CAPRESULT`/`CAPSRC`/`CAPRB`/`CAPSTORE`/`CAPLAT` lines (`PASS` or `FAIL` with named flags). `STORE_RECOVER` reports what recovery found when the store was opened.

- `DIR` holds **persistent evidence** and must be an existing directory *separate from* `--runtime-dir` (the socket directory, which test cleanup deletes). The hub refuses overlapping paths, including via symlinks.
- Everything here is **SIMULATED**. It exercises the same hub-to-`oc_store` path a LIVE capture will use, but it is **not M3 evidence**: M3 requires both real sensors on the Raspberry Pi. Both readers exist and accept `--input live` (M3-B), but neither the ADS1115 nor the VL6180X path has been verified on hardware.
- A storage failure does not stop sensing; every accepted-but-unstored sample is counted and the capture FAILS. Failures are reported on the structured stdout lines and stderr and, under the supervisor, as a STORE_FAIL event in its fallback log; the hub's storage status then reads failed. After a clean capture the store is closed and the supervisor reports storage `unknown` (no claim), not `ok`. The storage status is a health indication, not a durability guarantee.
- Testing controls (hub, only with `--unsupervised-test`): `--capture-segment-bytes`, `--capture-trace-segments`, `--test-fsize-limit` (real `RLIMIT_FSIZE`).

Plain and sanitizer builds use separate object trees and are never mixed; Valgrind runs only on the plain build because it is incompatible with ASan.

Verified on WSL2 Ubuntu (GCC 15.2.0, Make 4.4.1, Valgrind 3.26.0): `make test`, `make asan`, and `make memcheck` pass. With the storage tests added, `make test`, `make asan` and `make memcheck` also pass on Fedora (GCC 16.2.1). This is software-only verification. Nothing here has been verified on a Raspberry Pi or with live hardware.
