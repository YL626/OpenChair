# Fresh-context review of S10.5 and S10.6: corrections evidence

All of this is host-only and SYNTHETIC/SIMULATED; none of it is Pi, emulator or wheelchair evidence. The review covered commits 49bb8c3 (S10.5) and 292f885 (S10.6) and found no blocker. The committed evidence directories `s10-5-baseline/` and `s10-6-accuracy/` are left byte-for-byte unchanged. Corrections to their claims are recorded here, in IMPLEMENTATION_NOTES section 34, in `tools/eval/BASELINE.md` and in `bench/accuracy/ACCURACY.md`.

## Findings and dispositions

| | Finding | Disposition |
|---|---|---|
| F1 | IMPORTANT. S10.5's "about 22 % more CPU" for MP is not resolved. Each process figure is uncertain by one 100 Hz tick, so the summed MP figure is uncertain by ±0.074 % (4 processes, 54 s window) and BL by ±0.019 %, and the difference is 0.074 points | Claim withdrawn in notes section 32 and BASELINE.md. `baseline_compare.py` reports `cpu_total_uncertainty_pct`. Fail-first: `failfirst-F1-old-code.txt` |
| F2 | IMPORTANT. "0 false rejections" held for seeds 370 and 371 only. A 60-seed battery found 2 false rejections in `timing_within` | Reproduced and explained. The effective flash-gap minimum is about 220 ms against a nominal 150 ms, more than the 60 ms margin (`gap_min_sweep_*.txt`, `seed142_id24_schedule.txt`). Claims scoped to their seeds; battery preserved; ground truth not retuned |
| F3 | MINOR. A duplicate result line replaced the first one, which could hide an unsafe first line (the integrity problem was still reported) | Fixed: every duplicate is kept, and an unsafe one counts as unsafe. Fail-first: `failfirst-F3-old-code.txt` |
| F4 | MINOR. Accuracy counts any rejection of an expected rejection as correct | Documented in ACCURACY.md; reason agreement is reported separately |
| F5 | PLAUSIBLE. "Never interrupted" cannot see a gap inside one 1 s interval | Caveat in BASELINE.md |
| F6 | NIT. A detached abandoned worker (after 16) could race queue destruction; not reachable with the injected faults | Comment in `oc_baseline.c` |
| F7 | NITS. A misnamed parameter (`rel_ms_x1000` takes µs); dirty-tree evidence (already disclosed) | Parameter renamed `rel_us`; no behaviour change |

## Contents

| Path | What |
|---|---|
| `battery/` | `battery.py`, its stdout, `battery.json` (totals and per-seed nonconforming trials), and gzipped `raw_results.txt` and `summary.txt` for seeds 100–159 |
| `gap_min_sweep_scenarios.txt`, `gap_min_sweep_raw.txt` | The two failing F2 trial lines (with and without jitter) and a no-jitter flash-gap sweep from 150 to 240 ms |
| `seed142_id24_schedule.txt` | The exported LED schedule of the failing seed 142 trial |
| `failfirst-F1-old-code.txt`, `failfirst-F3-old-code.txt` | The new tests run against the committed (pre-fix) code: each fails |
| `test-accuracy.txt`, `asan-accuracy.txt`, `test-evaltools.txt`, `test-baseline.txt` | Targeted suites on the final code: 24, 24, 61 and 7 tests, exit 0 |

## Battery totals (seeds 100–159, final code)

| Measure | Result |
|---|---|
| Scored trials as specified | 8218/8220 |
| Incorrect acceptance (of expected rejections) | 0/5100 |
| False rejection (of expected accepts) | 2/3120, both `timing_within` (2/720) |
| Wrong pattern / lookup error (of expected accepts) | 0/3120 each |
| Inconclusive | 0/8220 |
| Unsafe outputs, all trials | 0/10320 |
| Integrity problems | 0 |

The final binary reproduced seed 370's `scenarios.txt`, `expected.jsonl` and `raw_results.txt` byte for byte. The corrected scorer gives identical metrics on that seed.
