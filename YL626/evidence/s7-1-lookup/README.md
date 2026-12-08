# S7.1 evidence: controller registry and diagnostic decision (issue #35)

Raw, unedited output. SYNTHETIC fixtures and the shipped registry only; no hardware, no real
controller, no LIVE data. Built on the local-only integration base (see `environment.txt`).

| File | Command | Result |
|---|---|---|
| `failfirst-stub-test-diag.txt` | `test_ctrl`, `test_diag` against `-ENOSYS` stubs | both exit 1 |
| `make-all` | `make -j8` (`-Wall -Wextra -Werror`) | 0 |
| `test-diag` / `asan-diag` / `memcheck-diag` | `test_ctrl` + `test_diag`, plain / ASan+UBSan / Valgrind | 0 / 0 / 0 |
| `test-fusion`, `test-optic` | regression of the modules S7.1 reads (`oc_fusion`, `oc_flash`) | 0 |
| `mutants-spotcheck.txt` | 5 hand mutants of `src/oc_diag.c` | all killed |
| `research/` | SHARK source checksum and the extraction script | see its README |

Not run, by agreement: `make test`/`asan`/`memcheck` (supervisor suites on this base), multiprocess
suites (no hub change in S7.1), mutation campaign, fresh-context review, anything on the Pi.

## `after-crosscheck/`

Rerun of the affected diagnostic tests after the SHARK cross-check corrections (code 10 wording,
codes 5-6 citation, model/LED/source metadata in `src/oc_ctrl.c` and their checks in
`tests/test_ctrl.c`): `make -j8`, `test-diag`, `asan-diag`, `memcheck-diag`, all exit 0. These are
the results for the committed S7.1 code; the top-level files are the pre-correction run.
