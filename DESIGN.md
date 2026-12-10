# OpenChair Design Document (as built, M5)

**Agreed by Alan and Kacper:** Mechanism **E** (multi-process isolation and supervision), Mechanism **D** (custom crash-consistent storage), the four-process architecture and the section 7 ownership. This version describes the system **as it ended**. The M2 version is in git (`f3565b1`), and section 10 lists what it got wrong.

**Labels used here:**
- **[TARGET]** a goal, not a result;
- **[MEASURE]** still needs hardware data.

Measured outcomes are in `EVALUATION.md`, and low-level detail is in [`docs/IMPLEMENTATION_NOTES.md`](docs/IMPLEMENTATION_NOTES.md) ("Notes"). The graded build is `dbec8f5` (PR #61).

## 1. Architecture

An ALS-PT19 through an ADS1115 (I2C `0x48`, A0) watches the controller's diagnostic LED. A VL6180X (I2C `0x29`) on the same bus validates placement. The PiTFT 2.2" (SPI, `/dev/fb1`) and four GPIO buttons are the interface. One C23 executable, `openchair`, runs as four processes chosen by `--role`. The UI is a hub module, so a UI fault is a hub fault, and a display or button error only makes the hub run headless.

```
  ADS1115 + ALS-PT19 (I2C 0x48)   VL6180X (I2C 0x29)      PiTFT fb1 (SPI) + 4 buttons (GPIO uAPI)
           |                              |                          |
     +-----+------+                +------+-------+                  |
     | light      |                | distance     |                  |
     | reader     |                | reader       |                  |
     +-----+------+                +------+-------+                  |
           | (A) oc_sample 28 B           | (B) oc_sample 28 B        |
           | 50/s (20 ms)                 | ~6.7/s LIVE (150 ms)      |
           |   AF_UNIX SOCK_SEQPACKET, non-blocking, drop and count   |
           v                              v                          |
     +---------------------------------------------------+           |
     | hub: validation, seq accounting, optical analysis |<----------+
     | (pulse/flash), position gate, fusion, lookup,     |  (C) button edges,
     | diagnostic session, UI (oc_app), links oc_store   |  30 ms debounce; dirty-row redraw
     +-------------------------+-------------------------+
                               | (D) evidence: results forced-sync, < 1 record/s
                               v
                   SD card: oc_store evidence + trace streams
  supervisor: fork/exec (oc_spawn), waitpid, oc_recovery policy, fallback.log
   (E) control socket on fd 3 to each child: 1 Hz heartbeat + events;
       HB_SUMMARY with RSS and counters to fallback.log every 60 s
```

**Samples.** An `oc_sample` is a fixed 24-byte little-endian record in a versioned envelope (28 B on the wire). It carries:
- `t_mono_ns` (`CLOCK_MONOTONIC` when the I2C read returns);
- per-source `seq`, `source` and `origin` (LIVE, SIMULATED or REPLAYED);
- `status`, `value` and `aux`.

A failed read carries a non-OK status and `value = 0`; nothing is fabricated. Malformed datagrams are rejected and counted (Notes §1).

**Sessions and IPC.** The supervisor draws a `session_id` and numbers every spawn with an `instance`, so a sample is identified by `(session, source, instance, seq)`. The hub authorizes only the current instance of each reader (AUTHORIZE over the control channel). A new instance resets that source's state and abandons any capture in progress. A `seq` gap is a counted drop, and a capture that spans one is rejected. Readers never block their I2C loop: a full socket buffer drops and counts the sample. If the hub restarts, readers reconnect with backoff (Notes §2–3). Every descriptor is `CLOEXEC`, and each child starts with only fds 0–2 plus its control socket on fd 3 (`close_range`; Notes §4).

**Inputs.** Readers have a `live` backend (`/dev/i2c-*`) and a `sim` backend behind one interface. The hub sees the difference only through `origin`, and every diagnostic module is shared. A hub and its readers must use the same origin, or the hub refuses them. No replay backend exists.

**Optical pipeline and fusion** (S5–S6, host-tested on SYNTHETIC input):
1. Baseline estimation, filtering, an adaptive threshold with hysteresis, edges and pulse durations (`oc_pulse`).
2. Flash-group and cycle segmentation, then agreement of two consecutive identical cycles (`oc_flash`).
3. Every attempt runs under the position gate (`oc_position`, Kacper): in range, stable, a fresh OK distance stream.

Any gap, non-OK sample, stream or instance change, movement, ambiguous timing or timeout rejects the attempt with a named reason. Only count-coded controllers are supported. Timing comes from a per-controller profile, and no timing is built in.

**Diagnostic result.** A result is exactly one of: DIAGNOSED (only from a DOCUMENTED table with a verified timing profile), UNKNOWN_PATTERN, REJECTED with a reason (RETRY), or MANUAL ENTRY. It is stored in `oc_store` with origin and session, and every result is shown with a saved/unsaved flag. Synthetic definitions are refused for LIVE or REPLAYED input. **The only real table (SHARK) is PROPOSED with timing NONE, so automatic LIVE diagnosis is disabled** (`docs/controllers/shark.md`).

**User interface.**
- The main menu offers Diagnose, Manual lookup, History, Status and Controller. Every list also has a "Back" item.
- `--ui pitft` uses UP/DOWN/ENTER/BACK on GPIO 17/22/23/27 (active-low, pull-up, verified on our Pi). `pitft3` drops BACK.
- `oc_fbdev` validates the framebuffer layout, re-applies the mode and unblanks on open.
- `--ui cli|cli3` is a text fallback over FIFOs, used for host tests.
- A replacement hub discards button input queued while no hub ran.

## 2. OS mechanism mapping

**E: multi-process architecture with a supervisor** (Alan): `oc_role_supervisor`, `oc_spawn`, `oc_recovery`, `oc_ctl_*`, `oc_ipc*`, `oc_fallback_log`, hub loop.

*Why:* a caregiver away from a bench cannot have a hung ADC read or a crashed reader freeze the screen or remove manual entry. The device must degrade honestly and recover.

As built:
- **Crash detection:** immediate, through `waitpid` and control EOF.
- **Hang detection:** 3 missed 1 Hz heartbeats.
- **Startup timing:** grace 5 s, readiness 10 s.
- **Restart:** backoff 1 s doubling to 30 s; STABLE after 60 s. After 5 failures in 10 minutes the child stays down (`RESTART_EXHAUSTED`). Kill wait 1 s.
- **Hub recovery:** a hub restart re-authorizes the surviving readers, and the store is reopened only after the old hub is reaped.
- **Status:** `SYSTEM_STATE service=ok|partial` reports process, pipeline, reader-hardware and storage health. Valid measurement (`valid_l/valid_d`) is reported separately.
- **Shutdown:** SIGTERM shuts down in order, readers before the hub, with SIGKILL escalation.
- **Policy values:** approved as provisional in the PR #50 review **[MEASURE]**.
- **Limit:** a process stuck in an uninterruptible I2C call cannot be killed until it returns, and the system stays degraded meanwhile.

*Comparison:* a single-process threaded baseline (`bench/baseline/`, experiment only) with the same backend, policy module and report formats. Faults are a reader `SIGKILL` against a process-fatal fault in a worker thread, and a reader `SIGSTOP` against a stalled worker. It measures detection, recovery, continuity of the other sensor, latency, CPU, RSS/PSS and descriptors (`tools/eval/BASELINE.md`).

**D: custom crash-consistent storage** (Kacper): `oc_store` (`docs/oc_store.md`), linked into the hub.

*Why:* the device runs unattended on an SD card and may lose power. Fault history and results must survive, and logs must not fill the card.

*Comparison:* per-record fsync vs. batched vs. no fsync (throughput, latency, CPU), and records recovered after interrupted writes and real power cuts.

## 3. Failure-mode table (as built)

"Fallback" is the supervisor's `fallback.log`. Tags are the real event names.

| Component | Failure | Detection | Response | Log |
|---|---|---|---|---|
| ADS1115 / ALS-PT19 | NACK, timeout, I/O error | Non-OK sample status; `oc_light_health` | Light unhealthy, `service=partial`; no automatic capture; manual entry stays. Saturation is healthy hardware, not a fault | `SENSOR_FAIL`, `DEGRADED`; `SENSOR_OK` on return |
| VL6180X | NACK, timeout, chip fault, silent reset | Same; `oc_distance_health` (NO_RANGE with no target is healthy) | Setup re-runs; no capture is validated without a fresh OK distance | Same |
| Shared I2C bus | Hang, contention | Both readers failing | Both degraded; each reader retries | Correlated `SENSOR_FAIL` |
| Light/distance reader | Crash, `kill -9`, hang | `waitpid`/EOF; missed heartbeats | Degrade, restart after backoff, stop at the budget | `CHILD_EXIT`/`CHILD_KILLED`, `RECOVERY_STATE`, `DEGRADED`, `SPAWN`, `SENSOR_VALID`, `RECOVERED`, `RESTART_EXHAUSTED` |
| Hub (incl. UI) | Crash, hang | Supervisor, as above | Restart; readers re-authorized; store recovered; UI restarts | as above + `STORE_RECOVER`, `UI_START` |
| Supervisor | Crash | Children see control EOF and the parent-death signal | Children exit. No outer restarter during the soak (decided, Notes §39.4); a systemd unit exists for ordinary use (untested) | Next start's `SUPERVISOR_START` |
| IPC / control channel | Peer closes, malformed message | `recv`, length, enum and version checks | Drop and count; a sustained violation counts as a failure | `PROTOCOL_VIOLATION`, `CONTROL_PROTOCOL_ERROR` |
| Flash decode | Unrecognized or inconsistent | Rejection rules | UNKNOWN / RETRY / MANUAL ENTRY | `DIAGRESULT`/`FUSRESULT ... reason=` |
| Positioning | Out of range, unstable, stale | `oc_position` gate | Reject; ask to reposition | `reason=POSITION` |
| Storage write | `ENOSPC`, `EIO`, `EFBIG`, failed sync | Syscall returns | Store FAILED; sensing and UI continue; results shown unsaved | `STORE_FAIL` |
| Storage capacity | Evidence cap reached | `-EDQUOT` from append | Record refused; store stays OK; result shown unsaved | `STORE_CAPACITY`; `diag_quota=` in `STORE_CLOSE` |
| Storage corruption | Torn tail, damaged segment | CRC, seq, footer | Truncate the torn tail; keep the damaged segment and report it | `STORE_RECOVER` counts |
| Display/buttons | fbdev or GPIO error | Error returns | Cancel any capture, then run headless; sensing and logging continue | `UI_FAIL` |
| Power | Brownout, loss | Recovery scan at the next open **[MEASURE]** | Recover at the next boot | `STORE_RECOVER` |
| Clock | Wall time unsynced | — | Durations use monotonic time only; wall time is recorded, not trusted | `mono=`, `wall=` per log line |

## 4. Storage and data

- **Evidence stream (`oc_store`).** Diagnostic results (forced sync), and capture-mode traces in the trace ring (16 × 2 MiB, oldest first).
  - Evidence is never deleted. Past 16 × 4 MiB an append is refused with `-EDQUOT`, and the store stays healthy.
  - Rate: well under 1 record/s in normal use.
- **Fallback log.** A plain-text log independent of `oc_store`, holding:
  - supervisor events, relayed reader events and `STORE_FAIL`;
  - 60 s `HB_SUMMARY` heartbeats (liveness, RSS, counters).

  Each line is synced, and routine and critical lines are rate-limited separately. It rotates within 4 × 4 MiB, discarding the oldest. During the soak the runner hard-links every log inode into the run directory, and a missed file shows up as a sequence gap.
- **Measured LIVE growth.** About 671 kB/h, in the 12-minute smoke (LIVE-REPORTED).
- **Provenance.** Every record carries kind, origin, session, instance and emitter. A derived result is LIVE only if all of its inputs are, and SYSTEM records carry origin NONE.
- **Durability states.** Records are *buffered*, *written*, *durable* or *uncertain*. Results, faults and heartbeats force a sync. Other records sync after 32 records or 500 ms **[MEASURE]**. `write()` returning is never treated as durable. A failed sync puts the store in FAILED and the descriptor is never retried: the hub reopens with backoff and recovery decides what survived.
- **Framing and recovery.**
  - Segment files have a CRC'd header, CRC-32 records with contiguous seqs, and a footer when sealed.
  - A new segment's header and directory entry are synced before use.
  - Only the newest segment can have a torn tail, which is truncated. A damaged sealed segment is kept byte-identical and reported.
  - *Guarantee:* every record durable before a failure is present and intact. Later records are lost whole and never accepted corrupt.
  - This assumes the SD card honours flush and ext4 behaves as documented. Power-cut experiments probe that assumption and cannot prove it.

## 5. Constraints and substitutions

| Ideal | Actual | Cost |
|---|---|---|
| Several validated controllers | One documented candidate (SHARK), PROPOSED, no timing | Automatic LIVE diagnosis disabled; no accuracy claim beyond SYNTHETIC tests |
| Real captures and replay | SYNTHETIC/SIMULATED inputs through the same modules; no replay backend | Decoder evidence is software-only |
| Calibrated optical front end | ALS-PT19 → ADS1115 at default gain and rate, no shroud | Optical noise, rate and contrast **[MEASURE]** |
| Higher distance rate | 150 ms LIVE period, 15.7 ms per range | ~6.7 samples/s, below the M2 target |
| Battery | Regulated 5 V / 2.5 A mains supply | No portability or battery-life claim |
| Kernel driver | Userspace `/dev/i2c-1`, fbdev, GPIO uAPI | Neither mechanism is a driver |

## 6. Evaluation plan (verbatim from M2 `f3565b1`; results in EVALUATION.md)

All numbers are **[TARGET]**s, revised after first measurements; report distributions (p50/p95/p99/max).

| Area | Method | Target |
|---|---|---|
| Sample-to-hub latency, idle and loaded | Reader timestamp vs. hub receive | p99 ≤ 5 ms idle, ≤ 20 ms loaded |
| Sample drops | `seq` gaps per source/instance | 0 unexplained in 1 h idle; ≤ 0.1% loaded, all accounted |
| Crash detection and recovery | `kill -9` each reader ≥ 30× | Detect p99 ≤ 100 ms; first valid sample p95 ≤ 5 s |
| Hang detection | `SIGSTOP` a reader ≥ 30× | Detected within 3.5 s |
| Descriptor leak | `/proc/<pid>/fd` over 100 restarts per child | No growth; post-exec set exactly {0,1,2,3} |
| CPU and RSS per process | `/proc` sampling idle, loaded, whole soak | RSS: readers ≤ 8 MiB, hub ≤ 32 MiB, growth ≤ 1 MiB/24 h; CPU: reader ≤ 3%, hub ≤ 10% of a core |
| Storage throughput/latency | Per-record vs. batched vs. no fsync | `append` p99 ≤ 1 ms; ≥ 10× fewer syncs than per-record; recovery ≤ 5 s |
| Crash consistency | (a) `kill -9` mid-write, injected failed sync; (b) automated truncation, torn-write, bit-flip injection; (c) a few controlled real power cuts on a backed-up or disposable card | (a)+(b) ≥ 1,000 trials: 0 corrupt records accepted, all durable records recovered, no durable ack after a failed sync. (c) ≥ 3 cuts, each reported individually; supports but never proves crash consistency |
| Domain metric | Detection vs. ground-truth patterns we generate | ≥ 200 captures, ≥ 3 brightness/ambient/distance conditions: ≥ 95% correct, wrong-code ≤ 1%; UNKNOWN on bad input counts as correct rejection |
| Fault injection | One run per failure-table row, ≥ 3 repeats | All rows exercised, 100% detected |
| Soak | 1 h, 8 h, then ≥ 48 h on live hardware | 0 missed hourly heartbeats, injected fault detected and recovered, orderly end, evidence under cap |

**Deviations from this plan:**
- The domain metric reported is LIVE sample delivery with drop accounting, because physical diagnostic accuracy cannot be measured without a validated controller. The generated-pattern accuracy is reported as SYNTHETIC.
- The only approved revision is that a graded soak needs one fixed-target workload (Notes §38).
- Soak ladder: the pre-soak 1 h LIVE rehearsal was removed (an approved deviation, Notes §39.4), and a 12-minute LIVE runner smoke ran instead. The 8 h run was **not run, and no approval covers dropping it**.

## 7. Ownership map (agreed first authorship)

Ownership means first authorship and demo-day answerability, not exclusivity; each partner must answer across the boundary.

| Area | First author |
|---|---|
| ALS-PT19/ADS1115 light reader; sensor fusion; optical decoding and controller lookup; Mechanism E (supervisor, IPC and control channels, restart policy, fallback log, hub process loop) | Alan |
| VL6180X distance reader and `oc_position`; Mechanism D (`oc_store` implementation, layout, recovery, associated tests) | Kacper |
| Hardware integration; UI; evaluation; design review; final integration; the `oc_sample` and storage-interface contracts (each partner reviews the side they consume) | Shared |

## 8. AI-use plan

- **Development:** Claude Code in each partner's own clone and session, per the `CLAUDE.md` workflow, with fresh-context and partner review. Each partner copies out their own raw transcripts at every milestone (`YL626/transcripts/`, `kacperm37/transcripts/`).
- **Not in the product:** no hosted model, LLM API, cloud inference or pretrained model at runtime. Detection, fusion, decoding and diagnosis are our C code; diagnostic codes come only from cited documentation.
- **Network independence.** The product source has no network client, and the only sockets are `AF_UNIX`. The Python tools under `tools/` and `bench/` only measure and never take part in a decision. The checks:
  1. a source tripwire review;
  2. `readelf -d`/`ldd` showing libc only;
  3. `ss -tunap` during a LIVE run (`docs/stage2c_pi.md` step 12);
  4. a network-down segment **[MEASURE]**.

## 9. As-built limitations

- Automatic LIVE diagnosis is disabled.
- Optical calibration, the shared-bus hang, power loss and a physical sensor disconnect are untested on the Pi.
- The restart-policy values are provisional.
- The systemd unit has not been installed or tested.
- The release build uses `-O0 -g` (a strict `-O2 -Werror` compile of all sources passes, but is not deployed).

Details are in EVALUATION.md §7.

## 10. Changelog: what the M2 version got wrong

1. **Failure-table log tags.** `OPTICAL_FAIL`, `DISTANCE_FAIL`, `CHILD_DEATH`, `IPC_ERR`, `CAPTURE_REJECTED` and `WALLCLOCK untrusted` were never implemented. The real tags are in section 3. There is no wall-clock trust flag; monotonic time alone is used for durations.
2. **Replay backend.** It was promised and never built. REPLAYED exists only as an origin label.
3. **Rates.** The light rate is 50/s, not "64–250/s". The LIVE distance rate is about 6.7/s, below the 10–20/s target, because each range takes about 16 ms and the reader period was set to 150 ms.
4. **Evidence retention.** "Cap 64 MiB, nothing deleted before the cap" became: `-EDQUOT` refusal at the cap with the store staying healthy, a rotating fallback log, and soak evidence preserved by the runner's hard links.
5. **Supervisor restarter.** "systemd, [REVIEW]" became: no outer restarter during the graded soak. A systemd unit exists, untested.
6. **Hardware health vs. validity.** M2 treated range errors as sensor failure. NO_RANGE (no target) and optical saturation are healthy hardware, so `service=ok|partial` and `valid_*` are now reported separately.
7. **UI.** Three buttons became four: BACK is a real button on GPIO 27, and a Back item remains for `pitft3`. A display or button failure cancels any capture before the hub goes headless.
8. **Diagnosis.** M2 assumed a verified controller would exist. None does, so LIVE automatic diagnosis is disabled and only manual lookup and SYNTHETIC tests exercise the decoder.
9. **Evaluation plan.** The 1 h and 8 h LIVE soaks were not run (section 6). M2's "Nothing here is measured on hardware" and the shared hardware-access schedule no longer apply.
10. **Storage volume.** M2 estimated evidence at "well under 2 MiB per 48 h". The LIVE smoke measured about 671 kB/h, roughly 32 MB per 48 h (LIVE-REPORTED).
11. **Where heartbeats live.** M2 put the 60 s heartbeats and soak logging in the `oc_store` evidence stream. As built, they are in `fallback.log`, preserved by the soak runner's hard links. `oc_store` holds results and traces.
