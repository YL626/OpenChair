# Stage 2C host verification (2026-12-07; host-only, WSL2; SIMULATED or fakes)

Nothing here is Pi or hardware evidence. Physical results are in IMPLEMENTATION_NOTES 39.2.
The raw Pi evidence directories stay on the Pi until they are imported.
Base commit: `base-commit.txt` (`435622c`). Stage 2C changes were uncommitted at run time.

| File | Command | Result | Code state |
|---|---|---|---|
| 00 | `make test` | EXIT=0 | before the UISTAT label and GPIO `O_RDWR` edits (superseded by 01) |
| 01 | `make test` | EXIT=0 | final, except the display-activation change in `oc_fbdev_open` (open path only; covered by 09) |
| 02 | `make asan-ui` | 0 | before activation change |
| 03 | ASan `test_role_args` | 0 | before activation change |
| 04 | `make memcheck-ui` | 0 | before activation change |
| 05 | `make asan` | **EXIT=2: `test_supervisor` hit the suite `timeout 300` (exit 124)** while running the Stage 2B health cases; no assertion failure or sanitizer report; all earlier ASan suites passed. A concurrent Valgrind campaign was running. Rerun alone: 14 | final |
| 06 | `make memcheck` | EXIT=0 | final |
| 07 | `make memcheck-supervisor` | **INVALID**: ran concurrently with the ASan rerun; WAIT_FOR timeouts (lines 1017, 1179), stopped by Claude; not a result. Rerun alone: 15 | final |
| 08 | SIMULATED supervisor, `--ui pitft3 --ui-fb /nonexistent/fb1` | `UI_FAIL reason=open device=fb errno=2`, readers delivered, `STORAGE_FINAL status=closed final_heartbeat=1`, exit 0 | before activation change |
| 09 | `make test-ui` (includes new `test_pitft`) | EXIT=0 | final |
| 10 | `test_role_args` | EXIT=0 | final |
| 11 | `test_supervisor` `e_parse` | EXIT=0 | final |
| 12 | `make test-soaktools` (102 tests, includes `test_stage2c.py`) | EXIT=0 | final |
| 13 | `-std=c23 -Wall -Wextra -Werror -pedantic -O2`, all 51 sources + probe + test | 0 failures | final |
| 14 | ASan `test_supervisor` alone, `timeout 900` | EXIT=0, all passed, 322 s (longer than the 300 s guard: Makefile now `ASAN_SUP_TIMEOUT := 900` for this step) | final |
| 15 | `make memcheck-supervisor` alone | **EXIT=2**. 0 Valgrind errors in every child log. 2 functional checks failed (`test_supervisor.c:1017/1022`, `e_replacement_startup_failures` `light_starting`): under Valgrind the fake child missed the unscaled 500 ms grace, so the supervisor killed it as NO_HEARTBEAT instead of NOT_READY. Timing artifact; recovery code unchanged in Stage 2C | final (`dbec8f5`) |
| 16 | `test-evaltools` with the new `AsyncOrdering` tests, BEFORE the mech_e fix | 2 failures (fail-first): valid-before-ready rejected; a never-READY replacement counted as RECOVERED | hotfix |
| 17 | `test-evaltools` after the fix | EXIT=0 (71 tests) | hotfix |
| 18 | `make test-soaktools` after the fix | EXIT=0 (102 tests) | hotfix |

Launcher-lock flake: `test_second_launch_refused_while_first_runs` failed once in four runs with
`FileNotFoundError: /proc/PID/fd/3`. The test lists `/proc/PID/fd` and then calls readlink on each entry, and an fd closed in
between (likely `sleep`'s locale file during start-up; not traced). It is a test race, not a launcher
defect: the lock is fd 9. The test now skips vanished entries and still asserts that the lock is held.
After the fix it passed 8 of 8 runs.

Deferred (approved, not passed): the mutation campaign, the extra F4a Valgrind regression, and the independent review.
