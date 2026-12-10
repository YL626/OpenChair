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

- verified on our Pi (2026-12-07): buttons on gpiochip0 lines 17, 22, 23, 27 =
  UP, DOWN, ENTER, BACK, active-low with pull-up (`--ui pitft`); three-button
  operation (`--ui pitft3`) keeps a selectable Back item

- display: /dev/fb1 (ili9341drmfb, 320x240 RGB565) via
  `dtoverlay=pitft22,rotate=90,drm`; never map the console onto fb1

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

The Makefile builds natively on Linux/WSL2 and on the Pi with GCC. The single

executable, openchair, runs the --role processes (supervisor, hub, light,

distance). The hub runs the optical analysis, fusion, lookup, storage and the

UI (physical PiTFT/GPIO backends since Stage 2C, host text backends for

tests). Deployment from a clean Pi is in README.md. `make run` prints NOT

AVAILABLE by design (README.md gives the launch command). Host targets verify

logic with SIMULATED, SYNTHETIC or fake-device input only, never hardware

behavior. README.md lists the per-module targets.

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

Unavailable target (exits nonzero with a NOT AVAILABLE message; never

treat it as verification):

    make run

Soak and deployment tooling (S10.4; host-tested, SIMULATED only; nothing
run on the Pi):

    make release                 clean build in build/release + BUILDINFO
    make test-soaktools          deterministic soak runner/verdict tests
    make soak-smoke              ~3 min SIMULATED process smoke test
    make soakcheck RUN=<dir>     offline verdict (rehearsals never pass as graded)

Mechanism E comparison baseline (S10.5, experiment only; bench/baseline,
never part of openchair; host-tested, SIMULATED):

    make test-baseline asan-baseline tsan-baseline memcheck-baseline
    make baseline-compare OUT=<new dir>   ~15 min; method tools/eval/BASELINE.md

Diagnostic-accuracy harness (S10.6, #41; bench/accuracy, evaluation only;
SYNTHETIC input, never emulator or wheelchair evidence):

    make test-accuracy asan-accuracy memcheck-accuracy
    make accuracy-eval OUT=<new dir> [ACC_SEED=370]   method bench/accuracy/ACCURACY.md

Deployment uses deploy/ (launcher with instance lock, env, systemd unit);
there is no `make deploy` target. Procedure: README.md, tools/soak/README.md.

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



## Current status (2026-12-09): FEATURE FREEZE, graded soak, M5 documentation

Full history: docs/IMPLEMENTATION_NOTES.md (sections 35-39). EVALUATION.md
labels every result SYNTHETIC / SIMULATED / LIVE-REPORTED / LIVE.

- FEATURE FREEZE. The graded application build is the PR #61 merge
  `dbec8f546b90c47b5dce30cc88bc59e1a8d39d79` (make release, BUILDINFO
  dirty=0), deployed on the Pi in /home/openchair/oc-rel. The verdict tooling
  is the PR #63 evaluator hotfix `cf7fa301f6d99c08e9f29b04ea6979391a98411b`
  (tools only). Preserve both identities. Never rebuild, edit or replace the
  deployed release during the soak. After the freeze, change application
  code only for a confirmed defect, with both partners' approval, and never
  describe a later build as the soaked build.
- The graded 48 h LIVE soak (run g1, 2026-12-07 to 2026-12-09, 48 h 30 min,
  fixed-target, physical PiTFT UI, faults at 8/20/32/40 h) is COMPLETE:
  verdict PASS with `cf7fa30`, reproduced byte-for-byte. Raw evidence lives
  unedited in evidence/soak-g1-graded-48h/original/ and must never be
  edited; analysis lives in its analysis/ and in EVALUATION.md section 2.
- As built and verified on the Pi (some still LIVE-REPORTED until the raw
  files are imported): both LIVE sensors, supervised operation and recovery,
  oc_store persistence and history readback, the physical PiTFT UI.
- Automatic LIVE diagnosis stays DISABLED: SHARK is PROPOSED with no timing
  profile. Never enable synthetic controller definitions for LIVE or
  REPLAYED input.
- Decided: nothing restarts the supervisor during the graded soak (systemd
  unit exists, untested). The pre-soak 1 h LIVE rehearsal was removed
  (approved deviation, notes 39.4); a 12-minute LIVE runner smoke ran
  instead. The 8 h soak was not run and no approval covers that.
- Recorded results that are NOT passes: memcheck-supervisor on dbec8f5 had 0
  Valgrind errors but exited 2 (timing checks under Valgrind); the smoke run
  s1's original REHEARSAL-FAIL (evaluator ordering defect, fixed in #63).
- Deferred, not passed: the mutation campaign, the extra F4a Valgrind run,
  the independent review of Stage 2C, the systemd install.
- Remaining work: soak preservation and verdict, import of Pi-only raw
  evidence, the Pi Mechanism E runs (idle/loaded, baseline comparison),
  Kacper's Mechanism D Pi measurements (fsync policies, power cuts), a safe
  sensor-disconnect procedure, EVALUATION.md results, transcripts, partner
  reviews. EVALUATION.md section 8 lists them.
- Evaluation limits to carry (never overstate): synthetic accuracy is not
  real-world accuracy; the S10.5 CPU difference is unresolved (the "22 %"
  claim is withdrawn); host results are not Pi evidence; sample accounting
  across abrupt kills is inexact; kill tests do not prove power-loss
  durability.

## Current unresolved decisions

- final ALS-PT19 / ADS1115 sampling rate, gain, calibration, and optical-shroud geometry

- final rechargeable power board / battery capacity / final physical power switch

- supported controller families and their timing profiles (SHARK stays
  PROPOSED until documented timing exists and Kacper approves DOCUMENTED)

- confidence/rejection criteria for real controllers

- restart policy values (grace 5 s, ready 10 s, stable 60 s, kill wait 1 s,
  backoff 1-30 s, 5 failures/10 min) and the 2 s validity window: approved
  as PROVISIONAL (PR #50); measure on the Pi before calling them final

- a safe physical sensor-disconnect procedure for fault injection (no
  powered breadboard rewiring)

- `oc_position` thresholds: do not change them without Alan's and Kacper's
  agreement

Do not treat unresolved decisions as settled facts.
