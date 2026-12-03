# S10.6: diagnostic-accuracy evaluation harness (#41)

**Status:** evaluation tooling, host-tested only. Every result produced so far is **SYNTHETIC / SIMULATED**. None of it is LED-emulator evidence, none is wheelchair evidence, and none comes from a Raspberry Pi.

## What is evaluated

| Layer | Evaluated here? | How |
|---|---|---|
| Optical pattern recognition (`oc_pulse`, `oc_flash`) | yes | Generated light streams with a known pattern |
| Position gating and stream validation (`oc_position`, `oc_fusion`) | yes | Generated distance streams, missing, late, stopped or absent data, hub events |
| Table lookup and outcome mapping (`oc_diag`, `oc_dsess`) | yes, against a **SYNTHETIC fixture table** | Listed patterns must give `TEST_MATCH` with the right code; unlisted ones must give `UNKNOWN_PATTERN` |
| Controller-specific diagnosis | **no (0 trials)** | No DOCUMENTED + VALIDATED controller definition exists. SIMULATED input on a synthetic table can only give `TEST_MATCH`, never `DIAGNOSED`. SHARK stays PROPOSED with no timing, and automatic LIVE diagnosis stays disabled |

The production pipeline runs unchanged: the same `oc_dsess` entry points the hub uses, `oc_fusion_cfg_default` and `oc_diag_cfg_default`, and no threshold is changed. The harness's only fixture is the controller definition:
- it copies the registry's `SYNTHETIC_TEST` rev 1 timing profile at run time;
- it has eight codes instead of one, so that varied patterns can be looked up;
- its documentation and timing status are both SYNTHETIC, so `oc_dsess` refuses it for anything but SIMULATED input.

It is not a controller family. `accuracy.py run` checks the fixture's codes and profile against the generator's specification (`oc_accuracy --list-codes`) and refuses a mismatch.

## Components

| File | Role |
|---|---|
| `oc_accuracy.c` | C driver. Renders each scenario's light stream with `tests/optic_synth.h`, builds a distance stream and hub events, and delivers them to a fresh `oc_dsess` in receive order (`oc_fusion_on_sample`, `oc_fusion_on_event`, `oc_fusion_tick`, `oc_dsess_poll`). It prints one raw line per scenario: `RES` (the `oc_diag_result`) or `ERR` (the line was refused). `--schedules` prints the exact LED intervals of each scenario, for a physical emulator |
| `accuracy.py generate` | Writes the scenarios (`scenarios.txt`, harness input) and the **ground truth** (`expected.jsonl`, which the harness never reads) from a seed |
| `accuracy.py report` | Scores the raw results against the ground truth and writes `summary.json` and `summary.txt`. The raw files are never modified |
| `accuracy.py run` | Generate, run the harness (stdout and stderr kept verbatim), record `run.json` (binary hash, argv, exit status, git HEAD and dirty state), report, then write `SHA256SUMS` |

## Ground truth

- The expected class of every trial is fixed by the generator from the scenario's own parameters and the documented contracts:
  - the fixture timing profile;
  - the `oc_pulse`, `oc_flash`, `oc_fusion` and `oc_diag` header rules;
  - the code table.

  It never comes from the decoder.
- The classes are:
  - **MATCH:** the pattern is listed; expect `TEST_MATCH` with that pattern and code id.
  - **UNKNOWN:** a well-formed pattern that is not listed; expect `UNKNOWN_PATTERN` with that pattern.
  - **REJECT:** expect `RETRY` or `SENSOR_FAILURE`. Each REJECT trial also records the set of fusion reasons the contract allows. The expected outcome follows from that set by `oc_diag`'s rule: lost or silent sources give SENSOR_FAILURE, everything else RETRY.
  - **EDGE:** band-edge characterisation, described below. It is not scored for accuracy.
- Every random choice uses one seeded PRNG: patterns, phases, nominal timings, jitter, noise, fault times and magnitudes. `expected.jsonl` records every parameter of every trial, and `generator.json` records the seed, the margin and the specification.

**Timing margin.** "Within tolerance" keeps every jittered interval at least 60 ms (three 20 ms light periods) inside its band. "Beyond tolerance" keeps the interval at least 60 ms outside every band. The zone in between is not scored. A separate deterministic sweep characterises it instead.

| Family | Expected | Rule (from the contract) |
|---|---|---|
| clean | MATCH or UNKNOWN | Every listed code and every unlisted pattern at least once, plus random draws; random phase; 4 cycles. Agreement on 2 consecutive complete cycles fits the 60 s capture |
| timing_within | MATCH or UNKNOWN | Nominal on, gap, group gap and cycle gap drawn inside the inner band; ±30 ms jitter per interval |
| timing_beyond | REJECT (OPTICAL) | On time too long or too short, flash gap between the gap and group-gap bands, group gap between the group-gap and cycle-gap bands, cycle gap too long. The profile admits none of these, so no cycle is complete or consecutive |
| low_contrast_sufficient / insufficient | accept / REJECT (OPTICAL) | Amplitude 600–1000 with noise ±10 versus amplitude below `min_contrast` (200) |
| noise_moderate / heavy | accept / REJECT (OPTICAL) | Noise ±100–200 on amplitude 3000 versus ±500–700 on amplitude 600 (below `snr_min`) |
| spikes | accept | Single-sample spikes, which the documented median-of-3 filter removes |
| ambient_ramp | accept | Ambient slope of 50–100 counts/s, well below the documented about 300 counts/s limit |
| saturation_led / ambient | REJECT (OPTICAL or ARM_TIMEOUT / ARM_TIMEOUT) | Lit samples at or above `optical_sat_counts` break the pulse stream. A saturated ambient level never satisfies the arming rule |
| missing_light | REJECT (OPTICAL or OPTICAL_SILENT) | 20, 100 or 400 ms of light samples missing (a seq gap) during the capture |
| missing_distance | REJECT (DISTANCE_DISCONTINUITY) | Distance samples missing; the hub reports the gap |
| light_stops / light_down | REJECT (OPTICAL_SILENT / LIGHT_LOST) | The stream ends silently, or a SOURCE_DOWN event arrives, during the capture |
| distance_stops / distance_down | REJECT (DISTANCE_SILENT / DISTANCE_LOST) | The same for distance |
| insufficient_agreement | REJECT (OPTICAL) | Exactly one cycle is ever shown |
| conflicting_cycles | REJECT (OPTICAL) | Cycle 2 shows a different pattern (often another listed code) |
| position_unstable / out_of_range | REJECT (POSITION or ARM_TIMEOUT / ARM_TIMEOUT) | Distance noise of 8–15 mm (above the 5 mm spread limit), and 5, 10, 160 or 220 mm (outside 15–120 mm) |
| movement / drift_over | REJECT (POSITION or POSITION_DRIFT / POSITION_DRIFT) | A 12–30 mm step during the capture; a slow 2–4 mm/s drift |
| drift_within | accept | 0.1 mm/s over a capture of at most 40 s: at most 4 mm, plus 2 mm of noise, which is below the 8 mm drift limit |
| stale_light / stale_distance | REJECT (STALE_BACKLOG or OPTICAL_SILENT / STALE_BACKLOG or DISTANCE_SILENT) | Delivery becomes 400 ms late (`max_arrival_age` is 300 ms) |
| light_unavailable / distance_unavailable | REJECT (ARM_TIMEOUT) | The source never comes up |
| band_edge | EDGE | 20 ms steps across the edges: on 40–180 and 320–480 ms; flash gap 420–580 ms; group gap 820–980 ms. Pattern 2,3, no noise, no jitter |

**Disclosure.** The stale_light reason set includes OPTICAL_SILENT because of an exploratory run during development. That run showed the light-silence deadline firing first, which is the documented order: deadlines are checked at the start of every call, before the per-sample stale check. The expected *class* (REJECT) was fixed before that run.

## Metrics

All rates are given as numerator / denominator. A rate with an empty denominator is reported as undefined, never as 0. Trials that failed, were refused or produced no result stay in every denominator they belong to.

- **Observed classes.**
  - `TEST_MATCH` gives MATCH.
  - `UNKNOWN_PATTERN` gives UNKNOWN.
  - `RETRY` and `SENSOR_FAILURE` give REJECT.
  - `DIAGNOSED` and `UNVALIDATED_MATCH` give INTEGRITY, which is impossible here and counted as unsafe.
  - The inconclusive classes are NO_RESULT (no terminal result), OTHER, HARNESS_ERROR (an `ERR` line), MISSING (no line) and DUPLICATE (two lines).
- **Verdicts.**
  - CORRECT: the right pattern and the right table decision.
  - CORRECT_REJECTION.
  - WRONG_PATTERN: a pattern was reported but differs from the truth.
  - LOOKUP_ERROR: the right pattern but the wrong table decision.
  - FALSE_REJECTION.
  - INCORRECT_ACCEPTANCE: an expected rejection produced a pattern.
  - INCONCLUSIVE.
- **Rates over determinate trials (MATCH, UNKNOWN, REJECT).**
  - accuracy;
  - incorrect acceptance (of expected rejections);
  - wrong pattern, lookup error and false rejection (of expected accepts);
  - correct rejection (of expected rejections);
  - inconclusive;
  - reported-pattern precision;
  - pattern recognition, separately from table lookup given a correct pattern;
  - rejection-reason and rejection-outcome agreement (of correct rejections).
- **Other outputs.**
  - A confusion matrix: rows are the expected class; columns are the observed class, with pattern correct or wrong.
  - Tables by signal condition, by positioning condition and by scenario family.
- **Unsafe outputs over all trials, band-edge ones included:** a wrong pattern, an incorrect acceptance, a lookup error or an INTEGRITY outcome.

## Running

```
make test-accuracy asan-accuracy memcheck-accuracy
make accuracy-eval OUT=<new directory> [ACC_SEED=370]      # seconds
```

## Limitations

- **Synthetic signals only.**
  - A square-wave LED, uniform noise, an exact 20 ms light sample period (sample-time jitter is not modelled), a 50 ms distance period, and ±1 mm distance noise.
  - Real ALS-PT19 response time, ADC conversion timing, ambient flicker (for example 100/120 Hz lighting), reflections and VL6180X behaviour are **not represented**.
- **The ground truth is the designer's reading of the documented contracts.** A contract that is itself wrong would be wrong on both sides.
- **The scenarios are deliberately separated from the band edges** (the 60 ms margin). The headline rates therefore describe clear cases. The band-edge sweep shows that the *effective* acceptance window is narrower than the nominal band, and that is the relevant finding for real controller profiles.
- **Few trials per family** (2–17), so the rates are demonstrations, not distributions. Different seeds give different draws.
- **One fixture timing profile.** The fixture's code table only exercises lookup. It says nothing about any real controller's codes.
- **The positioning thresholds are `[MEASURE]` placeholders** (#32). Results with these values say nothing about physical placement.
- **The harness drives `oc_dsess` in process.** Reader processes, IPC, the supervisor and the UI are not in the path (they are covered by other suites). Hub delivery is idealised: receive order, monotonic receive times, `gap` reported.

## Review findings and recorded limitations (S10.6 review, 2026-12-03)

**Recorded results**
- **Two evidence seeds (370, 371):**
  - 274/274 scored synthetic trials matched their expected outcomes;
  - 0 incorrect acceptances in 170 expected rejections;
  - 0 unsafe outputs across 344 synthetic trials (band-edge trials included).
- **60-seed battery (seeds 100–159, review F2; `YL626/evidence/s10-6-review/battery/`):**
  - 8218/8220 scored trials as specified;
  - 0 incorrect acceptances in 5100 expected rejections;
  - 0 unsafe outputs in 10320 trials;
  - **2 false rejections in 3120 expected accepts**, both in `timing_within` (2 of 720).
- **The generator's "within tolerance" rule is not sufficient at the lower edge of the flash-gap band.**
  - A no-jitter sweep accepts flash gaps from 220 ms and rejects them at 210 ms and below, against a 150 ms band minimum.
  - The effective minimum is therefore about 65–70 ms above nominal, which is more than the 60 ms margin.
  - In both failing trials the ±30 ms jitter put dark intervals of 214–217 ms inside cycles, so consecutive cycles could not agree (TIMEOUT_NO_AGREEMENT).
  - These are genuine false rejections: in-band timing, safely rejected. The harness scored them correctly. The ground truth was **not** retuned to the decoder.
  - The band-edge sweep covers on time at both edges, the flash-gap maximum and the group-gap minimum. It does not cover the flash-gap minimum or the cycle-gap edges.

**Scoring note (review F4).** Headline accuracy counts any rejection of an expected-rejection trial as correct, whatever its reason. Reason and outcome agreement are reported separately (`rejection_reason_agreement`, `rejection_outcome_agreement`).

**Correction (review F3).** A duplicated result line stays INCONCLUSIVE. Every duplicate line is now kept, and an unsafe line among them counts in `unsafe_outputs_all_trials`. Previously the second line replaced the first, which could hide an unsafe first line (the integrity problem was always reported).

**Limitations carried forward**
- These are constructed software evaluation scenarios, **not real-world diagnostic accuracy**.
- The observed timing margins are specific to the synthetic profile and this sampling configuration (20 ms light, 50 ms distance, no sample-time jitter, default pulse and flash parameters).
- Some optical rejections take about 60 s: the full capture window.
- Physical emulator scoring is not implemented. It needs a replay input and a definition-policy decision (LED_EMULATOR.md).
- Synthetic controller definitions must **not** be enabled for LIVE or REPLAYED production input to make evaluation easier.
- The physical evaluation path must keep the actual acquisition provenance (LIVE samples from real sensors), and must keep emulator measurements apart from wheelchair-controller measurements.
- **No controller-specific diagnosis has been validated.**
