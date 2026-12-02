# S9.1 evidence: diagnostic UI state machine `oc_app` (issue #37, #51; host-only)

Raw, unedited output. Host-only: memory display backend, SIMULATED button levels, a fake hub in the
test over the real `oc_dsess` and `oc_diag_manual`; the DOCUMENTED table is a test fixture. No GPIO,
no PiTFT, no hub integration, no hardware. Built on `YL626-S9-app` (from S8 `864c4a1`) with the S9.1
changes uncommitted (`environment.txt` has source checksums and binary timestamps).

| File | Command | Result |
|---|---|---|
| `failfirst-stub.txt` | `test_app` against `-ENOSYS` stubs | exit 139 (fails) |
| `asan-ui-first-run-ubsan-null-memcpy.*` | first `make asan-ui` | exit 2: UBSan, `memcpy` from NULL (len 0) in `act_list`; fixed |
| `make-all` | `make -j8 all` (`-Wall -Wextra -Werror -pedantic`), after the fix | 0 |
| `test-ui` / `asan-ui` / `memcheck-ui` | `test_disp`, `test_input`, `test_ui_list`, `test_app`; plain / ASan+UBSan / Valgrind, after the fix | 0 / 0 / 0 |
| `test-diag` | S7 unit regression | 0 |

Targeted hand mutants (not a campaign), run on the code before the one-line UBSan guard and
restored (`cmp` checked): no transition discard, no stale-screen discard, no cancel on UI failure,
AUTO current ignoring the attempt, overflow not discarded (all caught); unsaved keeping a store seq
(survived, test strengthened, then caught).

Not run, by agreement: `make test` / `asan` / `memcheck`, supervisor and multiprocess suites (hub
unchanged), mutation campaign, fresh-context review, anything on the Pi.
