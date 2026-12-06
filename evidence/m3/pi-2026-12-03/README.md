# M3 LIVE evidence: Raspberry Pi, 2026-12-03

This is the first LIVE hardware run of the VL6180X distance reader, `oc_position`, the offset
fix, and the full two-sensor pipeline (both readers, IPC, hub and `oc_store`). It follows
`OpenChair-PR32-Pi-test-directions.pdf` (steps 0–7).

**Everything in this folder is raw except this README**, which was written afterwards (by
Claude, for Kacper) as an index. `NOTES.txt` was written on the Pi during the session.
Nothing else was edited. Two kinds of change were made, and both are recorded:

- CSV file names had line breaks removed (see `NOTES.txt`, line 1); the contents are unchanged.
- `terminal-log-2026-12-03.txt` is the full terminal session, saved from the laptop at 15:40.
  An earlier copy (saved 12:18, still in the Pi's evidence folder) had been hand-edited, so it
  isn't included. Its one annotation is quoted in the step 3 notes below.

| | |
|---|---|
| Commit | `3a80f9a`: `main` with PR #32 and PR #58 merged (`commit.txt`, every `meta.txt`) |
| Host | Raspberry Pi 3 Model B+, Linux 6.18.50+rpt-rpi-v8, **aarch64** |
| Sensors | VL6180X at 0x29 and ADS1115 at 0x48 on `/dev/i2c-1`; ALS-PT19 on ADS1115 A0 |
| Who | Kacper ran everything; Claude Code guided and reviewed the output from the laptop |

## Results

| Step | What | Result | Files |
|---|---|---|---|
| 0 | Build + `make test` on the Pi | **PASS** after PR #58 (`make test exit=0`) | `00-make-test.txt`, `commit.txt` |
| 1 | I2C bus | **PASS**: `29` and `48` present | `01-*` |
| 2 | Register readback, first run after power-on | **PASS**: 50/50 OK, `setup_failures=0`, `origin=NVM offset_mm=13` (factory offset N = 13) | `02-*` |
| 3 | Known distances (first attempt) | Placement not controlled; **not used for accuracy** (see notes) | `03-*` |
| 3r | Known distances (re-run) | **PASS**: 800/800 OK; STABLE at 30/60/100, OUT_OF_RANGE at 150 | `03r-*` |
| 4a | Moving target | **PASS**: MOVING=41, STABLE=47, NO_TARGET=8 | `04a-*` |
| 4b | No target | **PASS**: 50/50 `RANGE_ERR`, `value_mm=0`, `NO_CONVERGE`, `NO_TARGET`; no SYSERR | `04b-no-target.err`; rows in terminal log |
| 5 | Offset carry-over (PR #32 review item 1) | **PASS**: SET −5 → INHERITED −5 without a power-cycle → NVM 13 after one | `05*.err`; rows in terminal log |
| 6a | LIVE capture, **no target** | `RESULT PASS exit=0`, but distance `non_ok=200` (see notes) | `06a-demo.txt`, `m3-live-…-122138/` |
| 6a2 | LIVE capture, card at 60 mm | **PASS**: exit 0, light 1500 OK, distance 200 OK with `non_ok=0`, 1700 records read back twice | `06a2-demo.txt`, `m3-live-…-123828/` |
| 6b0 | Hub killed by mistake | exit 1, reasons listed; store recovered next run with `torn=0 damaged=0` | `06b0-…`, `m3-live-…-124943/` |
| 6b | `kill -9` distance reader | **PASS**: exit 1, `verdict=FAIL flags=SOURCE_LOST,SOURCE_STALLED`, distance 137; hub and light exit 0 | `06b-demo-kill.txt`, `m3-live-…-125215/` |
| 6c | Ctrl-C | Not run (optional) | |
| 7 | dmesg | No I2C, error, failure or under-voltage messages (also none in the two failure runs' `dmesg-tail.txt`) | `07-dmesg.txt` |

`openchair-capture/` is the `oc_store` directory as it was after all the runs. It also holds
records from earlier sessions: the first run today recovered `trace_kept=5902`.

### Step 3r: distance readings

| Ruler (mm) | Mean (mm) | Ruler − mean (mm) | Stddev (mm) | Position |
|---|---|---|---|---|
| 30 | 22.7 | 7.3 | 1.0 | STABLE 196/200 |
| 60 | 59.8 | 0.2 | 1.4 | STABLE 192/200 |
| 100 | 93.8 | 6.2 | 1.3 | STABLE 192/200 |
| 150 | 141.8 | 8.2 | 1.7 | OUT_OF_RANGE 196/200 |

- The card was **hand-held**, and the ruler was measured from the **breadboard surface**, not
  the sensor face. The sensor sits higher on its header, so most of the 6–8 mm difference is
  that height, not a sensor bias. The 60 mm run is probably a placement error. **This is not a
  calibration**, and no offset change is justified from it (`NOTES.txt`, line 3).
- Linearity: the mean rose 119.1 mm over 120 mm of ruler travel.
- Timing of one range: p50 ≈ 15.7 ms, p99 ≈ 15.8 ms, max ≈ 31 ms.

## Notes, in step order

- **Step 0.** The first `make test` on the Pi (before PR #58) failed in `test_ipc` at
  `test_ipc.c:1172` and `:1176`. That was a test bug: the test compared `struct oc_sample`
  with `memcmp`, padding byte included. `00-make-test.txt` was overwritten by the re-run after
  the fix; the failing output is in the terminal log, lines 108–318.
- **Copy-paste breakage.** Copying commands from the PDF turned the PDF's line wraps into real
  line breaks. That gave some CSV file names a line break (fixed by renaming), and for 04b,
  05a, 05b and 05c it stopped the CSV from being saved at all. Those rows were printed to the
  terminal and are in the terminal log (around lines 1310–1375 and 1376–1970). Every `.err`
  summary file was saved.
- **Step 3, first attempt.** The first loop read about 68 mm at every "distance": the target
  wasn't moved. Those results exist only in the terminal log, because the second loop
  overwrote the files. In the second loop (the `03-*` files), Kacper noted: *"HERE, I PUT MY
  PAPER OVER THE SENSOR AT 100mm INSTEAD OF THE 60mm ASKED"*. That explains 96.9 mm at the
  "60 mm" prompt. The `03r-*` re-run replaces this step.
- **Step 5c ran three times** (terminal log, around lines 1600–1970):
  1. in the same paste as 5a/5b, before any power-cycle: `INHERITED offset_mm=-5`, a second
     confirmation of the carry-over;
  2. after a power-cycle: `NVM 13`;
  3. after another power-cycle: `NVM 13`. **This** is the run in `05c-after-powercycle.err`.

  The offset shift (5a mean 37.6 mm with −5, 5c mean 53.9 mm with 13) was 16.3 mm against
  18 mm expected. The direction matches, so the two's-complement offset encoding is right on
  the real chip.
- **6a vs 6a2: capture acceptance doesn't check placement yet.** With nothing in front of the
  distance sensor, all 200 distance samples were non-OK, and the capture still got
  `verdict=PASS`. The verdict checks the pipeline and storage only, because `oc_position` isn't
  wired into the hub yet (Alan's PR #53). This is direct evidence for that integration work.
- **6b0, store crash recovery.** The hub was SIGKILLed mid-capture. The next run's
  `STORE_RECOVER` went from `trace_next_seq=9302` to `10185` with `torn=0 damaged=0`: all 883
  records the killed hub had written to disk were recovered. Records the hub still held in
  memory can't be seen from this. In the 6b0 output, the two `exit=0` lines after `exit=1`
  came from re-running the `echo` line (`NOTES.txt`, line 2).
- **6b.** The light reader stored all 1500 samples while distance was dead, and the 83
  distance samples taken before the kill were kept (`went_down=1`). `non_ok=8` of those 83,
  probably from card movement.
- **`dirty_files=4`** in every `meta.txt`: the Pi's checkout had 4 uncommitted or untracked
  paths during the demo runs. This wasn't investigated; run `git status` on the Pi to see them.
  The build was at `3a80f9a` (`commit.txt`).

## What this does not show

- **Distance accuracy against a known reference.** That needs a fixed target and a measurement
  from the sensor face.
- **Optical diagnosis.** The light sensor only read ambient light; no LED flash pattern was
  captured or decoded.
- **Supervisor restart.** `m3_demo.sh` runs the processes without a supervisor
  (`authz=TEST-CONFIG-NOT-SUPERVISOR`); nothing was restarted.
- **Reader timing under load, soak behaviour, or the 6c Ctrl-C check.**
