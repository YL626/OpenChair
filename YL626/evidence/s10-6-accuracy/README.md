# S10.6 evidence: diagnostic-accuracy harness (#41)

**Evidence class: SYNTHETIC.** This is host-generated SIMULATED input fed in process to the production `oc_dsess` pipeline. It is not LED-emulator evidence, not wheelchair evidence and not Pi evidence. It was produced on 2026-12-02 on WSL2 x86_64 from git HEAD a201699 plus the uncommitted S10.6 files, so `run.json` records a dirty tree.

## Contents

| Path | What |
|---|---|
| `test-accuracy.txt`, `asan-accuracy.txt`, `memcheck-accuracy.txt` | Raw output of the three suites on the final code (23 tests each, exit 0; the Valgrind run skips the end-to-end test) |
| `eval-seed370/`, `eval-seed371/` | `make accuracy-eval` runs. Raw files: `scenarios.txt`, `raw_results.txt` (harness stdout, unedited), `harness_stderr.txt`, `harness_codes.txt`. Ground truth: `expected.jsonl`, `generator.json`. Generated afterwards from those files: `summary.json`, `summary.txt`. Metadata: `run.json`, `SHA256SUMS` |
| `eval-seed370.stdout.txt`, `eval-seed371.stdout.txt` | The make target's console output |
| `mutants/` | Raw logs of the targeted mutants (M1–M7 on the revision before `--schedules` and the reason assertion; `M4b.log` is the recheck on the final tests) |

## Results

| | Seed 370 | Seed 371 |
|---|---|---|
| Determinate trials (MATCH / UNKNOWN / REJECT) | 137 (35 / 17 / 85) | 137 (32 / 20 / 85) |
| Accuracy | 137/137 | 137/137 |
| Incorrect acceptance (of expected rejections) | 0/85 | 0/85 |
| Wrong pattern / lookup error / false rejection (of expected accepts) | 0/52 each | 0/52 each |
| Inconclusive | 0/137 | 0/137 |
| Rejection reason in the expected set | 85/85 | 85/85 |
| Band-edge trials: correct pattern / rejected / wrong pattern | 8 / 27 / 0 of 35 | 8 / 27 / 0 of 35 |
| Unsafe outputs, all trials | 0/172 | 0/172 |
| DIAGNOSED outcomes | 0 | 0 |
| Accept decision time from request: p50 / max | 18.7 s / 28.7 s | 20.3 s / 29.3 s |

**Band edge.** With no noise and no jitter, the effective acceptance window is narrower than the nominal fixture bands:

| Interval | Nominal band | Accepted | Rejected |
|---|---|---|---|
| On time | 100–400 ms | 160–340 ms | 100–140 ms and 360–400 ms (inside the band) |
| Flash gap | up to 500 ms | 420–440 ms | 460–500 ms (inside the band) |
| Group gap | from 900 ms | 960 ms and above | 900–940 ms (inside the band) |

The intervals rejected inside the band are safe outcomes (no wrong pattern), but they are false rejections for a controller whose timing sits near a documented limit.

**Reproducibility.** A rerun of seed 370 reproduced `scenarios.txt`, `expected.jsonl` and `raw_results.txt` byte for byte.

Method, metrics and limitations: `bench/accuracy/ACCURACY.md`. Physical procedure (not run): `bench/accuracy/LED_EMULATOR.md`. Details: IMPLEMENTATION_NOTES §33.
