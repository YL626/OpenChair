# LED-emulator evaluation procedure (S10.6 preparation, #41)

**Status: PROCEDURE ONLY. Nothing here has been run.** No emulator code exists yet, and no physical step has been verified. This document fixes how the second class of accuracy evidence will be produced, so that it stays reproducible and separate from the other two classes.

## Three evidence classes, never mixed

| Class | Input | What it can show | What it cannot show |
|---|---|---|---|
| **synthetic** (S10.6, exists) | Generated streams fed in process to `oc_dsess` (`bench/accuracy`) | Pipeline logic against the documented contracts; rejection behaviour; band-edge behaviour of the recogniser | Anything about real sensors, optics, timing or controllers |
| **led-emulator** (this procedure) | A light source driven to a known schedule and read through the **real** ALS-PT19, ADS1115 and VL6180X on the Pi | Recognition of known schedules through the real optical chain; sensor timing; effective margins; the effect of geometry and ambient light | Compatibility with any wheelchair controller: the emulator's LED, timing source and geometry are not a controller's |
| **wheelchair** (later, needs documentation) | A real controller's diagnostic LED, with a documented fault as ground truth | Controller-specific recognition, if the definition is DOCUMENTED and its timing is VALIDATED | Other controllers or other faults |

Each class goes into its own evidence directory (`YL626/evidence/<slice>-synthetic`, `...-led-emulator`, `...-wheelchair`), has its own `summary.json` with its own `evidence_class`, and gets its own report. Results from two classes are never pooled into one rate.

## Rules

- Emulator patterns use only the SYNTHETIC test profile and fixture codes. **No SHARK timing is invented.** If the team later documents SHARK timing, an emulator run of it is still emulator evidence, not controller evidence.
- Automatic LIVE diagnosis stays disabled. `oc_dsess` refuses a synthetic definition for LIVE or REPLAYED input by design, and that rule is not weakened for the emulator (see "Analysis gap" below).
- An emulator result never appears as a LIVE wheelchair reading.
- Raw captures, commanded schedules and emulator timing logs are kept unedited. Summaries are generated from them separately.

## Light source: no extra hardware assumed

**Candidate: an on-board status LED of the Raspberry Pi 3B+, driven through the Linux LED class.** Every item below must be verified on the Pi and recorded before use; none is assumed here:
- which LED entries exist under `/sys/class/leds/` and their names (do not assume a name);
- whether writing `trigger` and `brightness` needs root, and how the emulator process gets that permission without running the product as root;
- whether the LED is physically reachable by the light sensor with the PiTFT and stacking header fitted, and what shroud is needed;
- whether the ALS-PT19 gives usable contrast from that LED under the ADS1115's gain settings;
- the measured lateness of LED-class writes under idle and loaded CPU (see the timing check below).

If the on-board LED is unusable, any substitute light source (for example a separate LED and resistor, or another device's screen) is extra hardware. It needs team agreement, a DESIGN.md note and the electrical-safety rules: 3.3 V GPIO only, wired with power removed, rails checked with a multimeter.

## Procedure

1. **Preconditions.** The first physical acceptance items of integration gate D (IMPLEMENTATION_NOTES §27) are done: VL6180X register readback and distance, ADS1115 optical acquisition, shared I2C. Without them an emulator run has no meaning.
2. **Schedules.** On the host or on the Pi:
   ```
   make accuracy
   python3 bench/accuracy/accuracy.py generate --seed <S> --out <DIR>
   build/plain/oc_accuracy --schedules <DIR>/scenarios.txt > <DIR>/schedules.txt
   ```
   Each `SCHED id=N us=on-off,...` line is exactly the LED schedule the synthetic harness rendered for trial N, in µs from the trial's start. The emulator plays those lines. Use the families that a light source can reproduce:
   - clean, timing_within and timing_beyond;
   - band_edge, conflicting_cycles and insufficient_agreement;
   - low contrast, by shroud or distance.

   Positioning families are reproduced physically: move or tilt the reader, or take the target away. Stream families are reproduced by killing or stopping reader processes, which is already supported by the supervisor tests' methods.
3. **Emulator player (future tooling, not product).** A separate process that:
   - toggles the LED at absolute CLOCK_MONOTONIC deadlines;
   - logs every commanded edge with the time just before and just after the write, in the same clock as the reader samples, since it runs on the same Pi.

   The lateness distribution (the after-write time minus the deadline) is part of the evidence. Report p50, p99 and the maximum, idle and loaded. If the p99 lateness approaches the 60 ms margin, the run cannot support band-edge conclusions.
4. **Geometry and conditions.** Record:
   - sensor-to-LED distance and the shroud;
   - VL6180X target and distance (15–120 mm, the `[MEASURE]` placeholders);
   - a photo;
   - room lighting described in words (no lux meter is assumed);
   - the build (`BUILDINFO`) and configuration.
5. **Capture.** Record both sensors on the Pi with the existing hub capture mode (`--input live --capture-dir`, README "M3-A capture mode"), for the duration of each schedule plus margins. Samples are labelled LIVE by the readers, which is correct: the sensors are real, and the light source is an emulator. The evidence-class label carries that distinction.
6. **Analysis gap (decision needed before step 7).** Today the harness only accepts generated scenarios. Scoring an emulator capture needs two further approved changes:
   - **(a) Replay input.** A trace export from `oc_store` and an input mode of `oc_accuracy` that feeds recorded samples instead of generated ones, through the same `oc_dsess` path.
   - **(b) A definition policy for recorded input.** Either:
     - pattern recognition only, by driving `oc_fusion`/`oc_flash` with the fixture profile and reporting no `oc_diag` outcome; or
     - a team-approved emulator definition with PROVISIONAL timing whose `timing_evidence` names the emulator schedule. That is never a controller family.

   Neither is implemented in S10.6.
7. **Scoring.** Use the same class rules and metrics as the synthetic harness (ACCURACY.md), with `evidence_class` "led-emulator". Add:
   - the emulator lateness;
   - a per-trial comparison of commanded and observed edge times (sensor latency and envelope width);
   - the effective acceptance window from the band-edge sweep, compared with the synthetic one.
8. **Reporting.** State the evidence class in every title and table. Never present emulator evidence as wheelchair compatibility.
