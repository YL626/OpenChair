# S5.2 evidence: oc_flash host verification (#33)

Raw, unedited command output for slice S5.2 (flash-pattern recognition).
SYNTHETIC deterministic input only; **not hardware evidence**.

| File | Content |
|---|---|
| `failfirst-stub-test-optic.txt` | `make test-optic` against the fail-first `oc_flash` stub (every function `-ENOSYS`): compiles under `-Werror`, `test_flash` fails 1498 checks (loops over phase offsets and ticks multiply the count), exit 2. Captured before the implementation; four test fixtures were corrected afterwards (see the S5.2 report). |
| `make-all.txt`, `test-optic.txt`, `asan-optic.txt`, `memcheck-optic.txt` (+ `.exit`) | Build and optical suites on the final S5.2 working tree. |
| `make-test.txt` (+ `.exit`) | The ordinary regression suite (`make test`), run once at S5 completion; it now includes the optical tests. |
| `environment.txt` | kernel, gcc, valgrind, UTC time, base commit. |
| `boundary-check/` | After the approval boundary check. `failfirst-pre-attempt-and-age.txt`: the two new regressions (pre-attempt exclusion, quality-snapshot age) failing before the fix (6 checks, exit 2; scenario (a) already passed, late-delivered pre-attempt samples did not). Then `make`, `test-optic`, `asan-optic`, `memcheck-optic` on the final code. `make test` was not re-run after this change (only `oc_flash` and its tests changed); `make-test.txt` above is from the code before the boundary check. |

`SHA256SUMS` covers every other file here, including `boundary-check/`.
