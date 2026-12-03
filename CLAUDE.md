# wheelchair-diagnostic-reader: team rules

## Project purpose

Build a handheld Raspberry Pi wheelchair diagnostic reader for CS370.

The device:

- runs on a Raspberry Pi 3 Model B+ with Raspberry Pi OS / Linux

- uses at least two cooperating physical sensors

- reads a wheelchair controller's flashing diagnostic LED

- validates sensor placement using a proximity/distance sensor

- decodes the captured flash pattern using software written by us

- looks up the resulting controller-specific diagnostic code

- displays a short, human-readable explanation

- supports manual diagnostic-code entry as a fallback

- operates without cloud services or runtime AI

The final product must satisfy all CS370 term-project guardrails,

including two below-application-layer mechanisms, fault tolerance,

quantitative evaluation, and a 48-hour unattended soak test.



## Hardware

Main computer:

- Raspberry Pi 3 Model B+

- Raspberry Pi OS / Linux

- pre-soldered 40-pin GPIO header

- 32 GB Class 10 microSD card for OS, code, logs, and test artifacts

Sensor A — optical:

- Adafruit ALS-PT19 analog light sensor breakout

- purpose: capture wheelchair diagnostic LED brightness over time

- power at 3.3 V

- OUT is read through the ADS1115 ADC

External ADC:

- Adafruit ADS1115 16-bit, 4-channel ADC

- communicates over I2C

- default I2C address: 0x48

- power the ADS1115 from 3.3 V so its I2C pull-ups remain safe for Raspberry Pi GPIO

- initial optical connection: ALS-PT19 OUT -> ADS1115 A0

- do not substitute MCP3008 without explicitly redesigning the bus allocation

Sensor B — positioning:

- Adafruit VL6180X time-of-flight proximity/distance sensor

- purpose: verify sensor placement and detect movement during capture

- communicates over I2C

- fixed I2C address: 0x29

- use 3.3 V logic/power with the Pi prototype

Sensor cooperation:

- optical readings are not accepted independently

- distance/stability measurements participate in capture validation

- unstable or invalid positioning causes the optical capture to be

  rejected or retried

- the final diagnostic decision therefore depends on both sensors

Interface:

- Adafruit PiTFT 2.2" 320x240 HAT Mini Kit, product #2315

- no touchscreen; user interaction is through physical tactile switches

- four on-board tactile switches are available

- logical UP / DOWN / ENTER, optional fourth BACK; three-button operation keeps a selectable Back item (DESIGN.md)

- final physical power-control implementation remains separate from a software shutdown button

PiTFT / bus allocation:

- PiTFT uses Raspberry Pi hardware SPI: SCK, MOSI, MISO, CE0, and CE1

- PiTFT also uses GPIO25

- therefore SPI is considered occupied by the display in the current design

- do not assume CE1 is available for an MCP3008 or other SPI peripheral

- ADS1115 and VL6180X instead share the I2C bus at distinct addresses:

    ADS1115: 0x48

    VL6180X: 0x29

GPIO access / prototyping:

- use a 2x20 stacking female header on the PiTFT instead of its plain included header

- the stacking header preserves GPIO access above the PiTFT

- current breadboard plan uses a 40-pin ribbon cable / GPIO breakout and solderless breadboard

- jumper-wire brand or pack is not a design dependency; standard 2.54 mm Dupont wiring is fine

- light sensor, ADC, VL6180X, and PiTFT/header assembly may require soldering for reliable breadboard use

Electrical safety:

- Raspberry Pi GPIO is 3.3 V only and is not 5 V tolerant

- verify rails with a multimeter before connecting new hardware

- wire or rewire GPIO/sensor connections only with power removed

Power:

- development and soak-test supply: regulated 5 V / 2.5 A micro-USB supply for Raspberry Pi 3 Model B+

- final handheld rechargeable-battery solution is NOT YET FROZEN

- final battery/power board must provide a stable regulated 5 V rail with adequate current headroom

- choose the final battery solution only after measuring real current draw of the assembled Pi + PiTFT + sensors

- device must support continuous external power for soak testing

## Architecture

Systems core is written in C23.

Likely processes:

sensor-light

    captures optical/ADC samples

sensor-distance

    captures proximity/distance measurements

analysis

    fuses sensor state

    segments flashes

    measures pulse timing

    validates repeated patterns

    decodes controller-specific fault pattern

storage

    persists events / measurements / diagnostic results

ui

    handles screen and three-button interface

supervisor

    monitors processes

    detects failures

    restarts recoverable children

    reports degraded operation

Exact process boundaries may change in DESIGN.md, but graded mechanisms

must remain in the C systems core.



## Graded OS mechanisms

At least two mechanisms from CS370 Section 3.2 must be implemented by us,

explicitly justified, and quantitatively measured.

Selected: Mechanisms E + D, agreed by Alan and Kacper. The mechanism

mapping, justification and comparison experiments are recorded in

DESIGN.md §2.

### Mechanism E — multi-process architecture

Separate sensor/capture components into processes and aggregate data

using explicit IPC.

Requirements:

- defined IPC mechanism

- supervisor process

- sensor process may be killed or fail without taking down whole system

- child failures must be detected

- degraded state must be reported

- restart/recovery behavior must be logged

- no orphaned file descriptors across restart

### Mechanism D — custom storage layer

- append-only log and/or ring buffer

- explicit batching policy

- explicit fsync policy

- recovery after interrupted write/power loss

Mechanism B (interrupt-driven input versus polling) was previously

considered as the alternative. It is not part of the implementation

plan unless the team changes the selection.

Do not silently choose or replace a graded mechanism.

Changes require updating DESIGN.md and team agreement.



## Hard constraints

- Claude Code is required during development.

- Claude, ChatGPT, LLM APIs, cloud inference, and pretrained diagnostic

  models are forbidden in the running product.

- All detection, filtering, signal processing, sensor fusion, state

  machines, decoding, and diagnosis logic must be written by us.

- Product operation must not depend on Internet access.

- The device must continue to function with networking unavailable.

- Treat the current hardware bus map as a design constraint: PiTFT owns the
hardware SPI bus/CE lines; ADS1115 and VL6180X share I2C.

- Do not move a sensor to a different bus or change voltage assumptions
without updating DESIGN.md and re-checking electrical compatibility.

- No graded OS mechanism may be hidden inside Python or another

  high-level interface layer.

- Systems core must be C17 or C23. Use C23 unless course tooling

  requires otherwise.

- Compile with:

    -Wall -Wextra -Werror

- Treat compiler warnings as build failures.

- All allocations must be checked.

- All relevant syscall/error paths must be handled.

- Hardware failures must produce an honest degraded state rather than

  fabricated data or a guessed diagnosis.

- An unrecognized or unreliable flash pattern must return

  UNKNOWN / RETRY / MANUAL ENTRY, never an invented diagnosis.

- Do not add runtime AI or network-dependent diagnosis as a shortcut.



## Diagnostic intelligence

A single brightness threshold is not sufficient.

The optical pipeline should include, as appropriate:

- baseline estimation

- filtering / noise handling

- adaptive thresholding

- hysteresis

- edge detection

- timestamps

- pulse-duration measurement

- inter-flash timing

- flash-group segmentation

- complete-sequence detection

- repeated-cycle agreement

- distance/stability validation

- confidence / rejection rules

- controller-specific decoding

Wheelchair diagnostic entries must come from verified documentation.

Do not invent codes, meanings, or supported models.

Manual entry is a fallback interface, not a substitute for the required

sensor pipeline.



## Fault behavior

Every hardware/software component needs a defined failure mode.

Examples:

ALS-PT19 / ADS1115 unavailable:

- mark optical sensor failed

- suspend automatic diagnosis

- log error

- UI reports sensor failure

- allow appropriate manual fallback

VL6180X unavailable:

- mark positioning validation unavailable

- do not silently claim a fully validated automatic reading

- log failure

- supervisor attempts recovery where appropriate

Sensor process crash:

- supervisor notices child death

- log PID/status/timestamp

- enter degraded state

- restart according to restart policy

Invalid optical capture:

- never guess

- log rejection reason

- ask user to reposition/retry/manual-enter

Storage failure:

- report/log as far as safely possible

- do not crash unrelated sensor components without reason

The final build must survive deliberate fault injection.



## Logging and soak requirements

The final system must survive at least 48 continuous hours unattended.

Logs must include:

- timestamped startup

- heartbeat at least once per hour

- process liveness

- RSS for each relevant process

- cumulative event counts

- sensor failures

- process deaths/restarts

- diagnostic attempts/results

- injected fault

- detection of injected fault

- degraded behavior

- recovery

- orderly final state

Logs used for grading must remain raw and unedited.

Begin shorter soak tests well before the final 48-hour run.



## Storage rules

Storage format and crash-consistency semantics must be explicit.

Never assume an SD-card write is durable merely because write() returned.

If Mechanism D is selected:

- document record format

- write batching

- fsync policy

- corruption detection

- recovery behavior

- retention/rotation policy

Do not allow soak logs to grow without bound.



## Software-first development and simulation

Development and automated testing may run on WSL2/Linux without

physical hardware, using simulated optical and VL6180X distance inputs.

Simulated and real sensor adapters must feed the same C23 analysis

interfaces. There must be no separate diagnostic logic for simulation.

All results and logs must distinguish SIMULATED/REPLAYED inputs from

LIVE hardware measurements. Never claim hardware verification from

simulation.

M2/M3 live-sensor requirements and the final 48-hour unattended

live-hardware soak cannot be satisfied by simulated input alone.



## Build and test commands

The Makefile builds natively on Linux/WSL2 with GCC. The single executable,

openchair, runs the --role processes (hub, light, distance, and since S4 the

supervisor that launches them, restarts failed readers and the hub, and

shuts them down in order; S4, issue #16, host-tested only) but is not yet

the assembled application. Passing targets verify host logic with

SIMULATED or fake-I2C input only, never hardware behavior. README.md lists

the per-module targets (test-multiproc, test-live, test-capture, ...).

Build (builds openchair into build/plain/):

    make

Tests (builds and runs the smoke tests):

    make test

Warnings:

    build must be clean under -Wall -Wextra -Werror

Sanitizers (separate build/asan/ tree; runs tests under ASan/UBSan):

    make asan

Valgrind (runs the plain smoke test under Valgrind; errors fail):

    make memcheck

Clean (removes build artifacts):

    make clean

Unavailable targets (exit nonzero with a NOT AVAILABLE message; never

treat them as verification):

    make run

    make soakcheck

Deploy is not implemented (no such target exists; planned only):

    make deploy PI=<pi-host>

A change is DONE only when the applicable build/tests pass and the

relevant evidence is shown.



## Evidence discipline

Hardware claims require hardware evidence.

When debugging, provide actual evidence such as:

- exact program output

- dmesg

- journal/log excerpts

- /proc information

- timing measurements

- GPIO/interrupt counters

- sensor traces

- ADC samples

- CPU utilization

- RSS

- logic-analyzer output when available

Do not ask Claude to infer a hardware failure from a vague verbal

description when measured evidence is available.

Prefer:

"Here are 500 timestamped optical samples and the measured distance

stream. Identify why sequence segmentation rejected cycle 4."

Over:

"The sensor isn't working."



## Evaluation requirements

Claims must be quantitative.

Measure at minimum:

- relevant detection/event latency distributions

- behavior under idle CPU

- behavior under loaded CPU

- CPU utilization

- RSS

- resource behavior throughout soak

- one domain metric such as diagnostic-pattern detection accuracy

- fault-injection behavior

- the required comparison experiment for each graded OS mechanism

Report distributions where required, not only averages.



## Ownership

Agreed ownership is recorded in DESIGN.md §7. Summary:

Alan D (YL626):

- ALS-PT19/ADS1115 light reader

- sensor fusion, optical decoding, controller lookup

- Mechanism E: supervisor, IPC and control channels, restart policy,

  fallback log, hub process loop

Kacper M (kacperm37):

- VL6180X distance reader

- Mechanism D: oc_store implementation, layout, recovery, tests

Shared:

- hardware integration, UI, evaluation, final integration

- architecture/design review

- the oc_sample and storage-interface contracts (each partner reviews

  the side they consume)

Ownership means first authorship and demo-day answerability,

not exclusive permission to understand or modify the subsystem.

Both partners must understand the other side well enough to answer a

cross-boundary question.



## Code style

Systems core:

- C23

- -Wall -Wextra -Werror

- small functions with explicit responsibilities

- check allocations

- check syscall returns

- explicit resource ownership

- no silent error swallowing

- cleanup paths must release acquired resources

- avoid unnecessary global mutable state

- document concurrency invariants

- document IPC message semantics

- document ownership/lifetime of buffers and file descriptors

Python or another language may be used only for allowed tooling/UI

layers if useful.

No graded mechanism may live solely in that layer.



## Claude Code workflow

For significant changes:

1. explore existing code first

2. identify relevant specification/design constraints

3. plan before editing

4. make the smallest coherent change

5. run tests/build

6. inspect real output

7. perform adversarial review

8. receive human partner review

9. commit only from a known-good state

Do not rewrite unrelated code.

Do not weaken, delete, or skip a test merely to make a change pass.

For algorithmic or multi-file work, present a plan before implementation.

For hardware bugs, reason from actual measurements.

### Verification strategy (standing convention, adopted at S4 slice 5D)

- Per slice or checkpoint: targeted fail-first tests for new behaviour,
  the relevant regression suites (`make test`), ASan/UBSan (`make asan`)
  and the module-level Valgrind targets the change touches.
- The full multiprocess Valgrind run (`make memcheck-supervisor`, over an
  hour) is batched at integration milestones (next: Slice 7), not
  repeated every slice; run it earlier only when a change is
  memory-relevant to the multiprocess paths.
- A comprehensive mutation campaign and a fresh-context review run once
  per slice group. After fixes, re-check only the affected mutants or
  findings with targeted tests; do not repeat whole campaigns or reviews
  unless a new significant defect warrants it.
- Report exactly what ran on the final code: a check that ran on earlier
  code, or that failed, is never reported as a pass. Distinguish
  equivalent mutants from mutants that could not be verified
  deterministically.
- Record completed and deferred checks in the slice's
  IMPLEMENTATION_NOTES section.



## Git / collaboration

- At least 40 meaningful commits across the project.

- Both partners must have substantial authorship.

- Work from separate clones / personal Claude sessions.

- Partner reviews are required.

- Avoid giant end-of-project commits.

- Commit messages should identify the milestone/change clearly.

Example:

    M2: add ADS1115 optical capture path



## Claude transcript requirements

Each partner preserves their own raw Claude Code .jsonl transcripts.

Copy them into the repository/submission artifacts at every milestone

from M1 through M5 rather than relying on local retention.

Do not:

- summarize instead of submitting them

- retype them

- edit them

- combine both partners into one Claude login/session history



## Files and documentation

CLAUDE.md

    persistent team/development rules

PROBLEM.md

    user, problem, why physical device, sensors, mechanisms, risk

DESIGN.md

    architecture, rates, mechanism mapping, failure table, storage,

    evaluation plan, ownership, constraints/substitutions, AI-use plan

EVALUATION.md

    final quantitative experiments and limitations

PROMPTLOG.md

    selected annotated Claude episodes

REFLECTION.md

    individual reflection

README.md

    clean-Pi setup, build, deploy, and run instructions

Each team member keeps their own PROMPTLOG.md and REFLECTION.md in a

personal folder. These files stay in these folders and are not moved:

    YL626/PROMPTLOG.md
    YL626/REFLECTION.md
    kacperm37/PROMPTLOG.md
    kacperm37/REFLECTION.md

Do not turn CLAUDE.md into DESIGN.md.

Detailed design rationale belongs in DESIGN.md.



## Current major project risk

Primary technical risk:

reliably extracting a wheelchair fault sequence from a real diagnostic

LED across different brightness, positioning, ambient-light, and

controller conditions.

Prototype this early.

The software must be able to reject an uncertain reading instead of

forcing a diagnosis.



## Current status and resume point (2026-12-02, end of application development)

Full record: docs/IMPLEMENTATION_NOTES.md section 23 (branch/PR map, approvals,
verification, limitations, remaining work). In short:

- PHASE CHANGE: all nine application software stages (S1-S9) are implemented
  HOST-SIDE. Next: final integration, evaluation and submission preparation
  (#39-#49), plus hardware installation whenever the hardware is available.
  Hardware stays a priority; its absence does not block hardware-independent
  integration and evaluation preparation. No new application features.

- Stacked branches / draft PRs (reviewer kacperm37; never merge, rebase or
  force-push without approval; never modify kacperm37-* branches):
  #50 S4 YL626-S4-supervisor 48a89ae | #52 S5 YL626-S5-optical 6e9a19e |
  #32 Kacper VL6180X MERGED into main 2026-12-03 (merge b01ebb5, head 2eff020;
  the stack was built on the old #32 head c9bf978, kept for reproducibility) |
  local/s6-base 1072a5c (local only: old main 16afc6b + #50 + #52 + #32@c9bf978) | #53 S6 YL626-S6-fusion 48956d6 -> main |
  #54 S7 YL626-S7-lookup 7dfae97 -> S6 | #55 S8 YL626-S8-ui 864c4a1 -> S7 |
  #56 S9 YL626-S9-app (S9.1 e6694ab, S9.2 ceb84bd, then docs/evidence) -> S8 |
  #57 S10.1/S10.2 YL626-S10-integration (S10.1 ab6627f, S10.2 11c413d + F4a
  test fix 35bc65d) -> S9.
  Do NOT replay/rebase yet: wait until #50 and #52 are also approved and merged;
  then replay S6..S10 onto main (now including #32@2eff020) in order, full
  integrated regression, then retarget the drafts.

- S10.1 (#42, IMPLEMENTATION_NOTES section 24): branch YL626-S10-integration,
  ab6627f, draft PR #57 -> YL626-S9-app (reviewer kacperm37): the supervisor forwards --store-dir and --ui/--ui-in/--ui-out
  to every hub instance; the hub opens dedicated FIFO UI endpoints itself and discards
  stale input after recovery. Host-tested only; the device is integrated host-side,
  not physically (no PiTFT/GPIO backend). Carried limitations: FIFO endpoints
  only; UI_FAIL is on hub stdout, not the fallback log (soak tooling must keep
  stdout); history-scan and forced-sync latency need Pi measurements; single
  store ownership rests on reap-before-replace. Next roadmap slices (approved as roadmap
  only): DP-1/DP-2 + -O2, Mechanism E tooling, soak automation, baseline, accuracy.

- S10.2 (IMPLEMENTATION_NOTES section 25): approved; DP-1, DP-2 and the
  oc_ipc.c -O2 `now` fix committed (11c413d), all 48 sources (not 49 as first reported) compile at
  -O2 -Werror (default build unchanged). memcheck-fusion-mp failed once (F4a
  stale FUSSTAT; no Valgrind errors); fixed test-only in 35bc65d (fresh-status
  rule). Re-verify F4a under Valgrind at final integration.

- S10.3 (#39, IMPLEMENTATION_NOTES section 26): Mechanism E tooling, UNCOMMITTED
  pending review: oc_lathist + hub SAMPLAT lines, supervisor --child-stat-ms,
  tools/eval (parser, /proc monitor, injector, analyzer, host demo). Host
  demo only (SIMULATED); campaign, baseline and soak runner not started.

- Not implemented: PiTFT display backend/font and GPIO button backend.
- SHARK (docs/controllers/shark.md) is PROPOSED: DOCUMENTED approval, timing
  profile and device calibration outstanding. Automatic LIVE diagnosis DISABLED.
- Awaiting Kacper: shared interfaces (IO_ERR), the provisional
  result storage format, SHARK DOCUMENTED status, the optional fourth BACK button.
- Outstanding measurements: p99 UI service latency, start-up history scan and
  SD-card forced-sync latency on the Pi (host numbers only so far).
- Test note: the "storage failure" scenarios (F6, U3) inject EFBIG through
  RLIMIT_FSIZE (a file-size-limit failure), not ENOSPC.

## Current unresolved decisions

- final ALS-PT19 / ADS1115 sampling rate, gain, calibration, and optical-shroud geometry

- final rechargeable power board / battery capacity / final physical power switch

- supervisor control-channel message format: defined and implemented

  (IMPLEMENTATION_NOTES §9f, S4 slices 3-4; issue #16) but byte layouts,

  including the hub heartbeat status bits added in S4.5D (STORE_OK,

  LIGHT_VALID, DISTANCE_VALID; §9k), still await partner review [REVIEW]

- restart policy values (grace 5 s, ready 10 s, stable 60 s, backoff

  1-30 s, 5 failures/10 min), the protocol-violation limit, the log

  critical budget, the validity freshness window and fail-fast initial

  startup: provisional (IMPLEMENTATION_NOTES §9h-9l) [REVIEW]

- the supervisor's own restarter (DESIGN.md [REVIEW])

- exact supported wheelchair/controller families for first release

- confidence/rejection criteria

- final button-action mapping beyond the required UP / DOWN / ENTER controls

- `oc_position` (placement/stability verdict over the VL6180X stream;
  `include/oc_position.h`, `docs/vl6180x.md` §5-6; Kacper): the revised
  interface (#32 head 2eff020) was APPROVED by Alan on 2026-12-03 and the
  software review findings are resolved. It is still NOT used by the hub;
  wiring it into fusion is a separate, agreed change. Physical VL6180X
  verification on the Pi remains MANDATORY before feature freeze. Do not change
  its thresholds without Alan's and Kacper's agreement.

Do not treat unresolved decisions as settled facts.