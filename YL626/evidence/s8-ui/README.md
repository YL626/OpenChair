# S8 evidence: display model, debounced input and list navigation (issue #36, host-only)

Raw, unedited output. Host-only: memory/text display backends and SIMULATED button levels. No GPIO,
no PiTFT, no hardware. Built on `YL626-S7-lookup` `7dfae97` with the S8 changes uncommitted
(`environment.txt` holds source checksums and binary timestamps).

| File | Command | Result |
|---|---|---|
| `failfirst-stubs.txt` | `test_disp`, `test_input`, `test_ui_list` against `-ENOSYS` stubs | exit 1 / 1 / 139 (all fail) |
| `make-all` | `make -j8 all` (`-Wall -Wextra -Werror -pedantic`), UI objects rebuilt | 0 |
| `test-ui` / `asan-ui` / `memcheck-ui` | the three UI tests; plain / ASan+UBSan / Valgrind | 0 / 0 / 0 |
| `test-diag` | S7 unit regression (library now includes `src/ui`) | 0 |

Targeted hand mutants (not a campaign), run before this final build and restored (`cmp` checked):
held-at-start fires, fault keeps queued events, display failure not latched, time regressions
accepted. Each made its test exit 1.

Not run, by agreement: `make test` / `make asan` / `make memcheck` (include the supervisor suites),
multiprocess suites (hub unchanged), mutation campaign, fresh-context review, anything on the Pi.
