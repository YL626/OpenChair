# S7.2 evidence: diagnostic results in the hub, storage and history (issue #35)

Raw, unedited output. SIMULATED/SYNTHETIC input only; no hardware, no real controller, no LIVE
diagnosis (disabled by design). Built on the local-only integration base (`environment.txt` holds
commit hashes, source checksums and binary timestamps; PR #32 is included for development only).

| File | Command | Result |
|---|---|---|
| `failfirst-stub-s7.2-units.txt` | `test_diag_fmt`, `test_diag_store`, `test_dsess` against `-ENOSYS` stubs | all three exit 1 |
| `make-all` | `make -j8` (`-Wall -Wextra -Werror`) | 0 |
| `test-diag` / `asan-diag` / `memcheck-diag` | `test_ctrl`, `test_diag`, `test_diag_fmt`, `test_diag_store`, `test_dsess`; plain / ASan+UBSan / Valgrind | 0 / 0 / 0 |
| `test-roles` / `asan-roles` / `memcheck-roles` | `test_backoff`, `test_role_args` (new options), `test_reader_backend` | 0 / 0 / 0 |
| `test-fusion`, `test-optic`, `test-capture` | unit regressions | 0 |
| `test-fusion-mp` / `asan-fusion-mp` | multiprocess F1-F6 | 7/7, 7/7 |
| `memcheck-fusion-mp` + `valgrind-logs/` | the same under Valgrind, every child traced | 7/7, make exit 0; 0 errors in all 20 complete logs |
| `test-m3a` / `asan-m3a` | M3-A capture/storage suite (hub changed) | 5/5, 5/5 |
| `test-multiproc`, `test-live`, `test-ctl-child` | S3C core, LIVE-mode enforcement, supervised hub over the control channel | 8/8, 6/6, all passed |

**Valgrind logs without a summary (3 of 23), not counted as clean:**
- the F2 distance reader and the F4b light reader, which the test SIGKILLs;
- the F6 hub, run with `--test-fsize-limit 1`. That limit also stops Valgrind writing its own log
  file, so Valgrind gives no verdict for that process. The same F6 path passed under ASan/UBSan
  (`asan-fusion-mp`), whose reports go to a pipe the limit does not affect.

Not run, by agreement: `make test`/`asan`/`memcheck` (supervisor suites on this base),
`test_supervisor`, stress suite, mutation campaign, fresh-context review, anything on the Pi.
