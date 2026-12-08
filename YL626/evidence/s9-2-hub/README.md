# S9.2 evidence: the UI in the hub (`--ui cli|cli3`; issue #37, #51)

Raw, unedited output. Host only (WSL2): SIMULATED readers and one LIVE-mode hub with no readers
(no hardware is read). No PiTFT, no GPIO, no supervised UI (#42). Built on `YL626-S9-app` (S9.1
`e6694ab`) with the S9.2 changes uncommitted; `environment.txt` has source checksums, binary
timestamps and the filesystems used.

| File | Command | Result |
|---|---|---|
| `failfirst-stub-hub-ui.txt` | `test_hub_ui` against `-ENOSYS` stubs | exit 1 (229 failures) |
| `make-all` | `make -j8 all` (`-Wall -Wextra -Werror -pedantic`) | 0 |
| `test-ui` / `asan-ui` / `memcheck-ui` | `test_disp`, `test_input`, `test_ui_list`, `test_app`, `test_hub_ui` | 0 / 0 / 0 |
| `test-diag`, `test-roles`, `test-fusion`, `test-capture` | unit regressions (`test_role_args` covers `--ui`) | 0 each |
| `test-ui-mp` / `asan-ui-mp` | multiprocess UI suite U1-U6 (7 scenarios) | 7/7, 7/7 |
| `memcheck-ui-mp` + `valgrind-logs/` | the same under Valgrind, every child traced | 7/7, exit 0; 0 errors and no definite/possible leaks in all 17 complete logs |
| `test-fusion-mp` / `asan-fusion-mp` | S6/S7 hub fusion suite (hub changed) | 7/7, 7/7 |
| `test-m3a`, `test-multiproc`, `test-live`, `test-ctl-child` | M3-A capture, S3C core, LIVE-mode rules, supervised hub over the control channel | 5/5, 8/8, 6/6, all passed |
| `bench-hist.txt` | `bench_hist 290000 /tmp` and `... build/` (tmpfs and ext4) | host-only measurements, see notes section 22 |

**Valgrind logs without a summary (2 of 19), not counted as clean:** the U3 hub, run with
`--test-fsize-limit 1` (the limit also stops Valgrind writing its own log; the same path passed
under ASan in `asan-ui-mp`), and the U4 light reader, which the test SIGKILLs.

**Not run, by agreement:** `make test` / `asan` / `memcheck` and the other supervisor suites,
mutation campaigns, anything on the Raspberry Pi. One fresh-context review of S9 was run; its
findings and their handling are in notes section 22.

All measurements are host-only and do not predict Raspberry Pi performance.
