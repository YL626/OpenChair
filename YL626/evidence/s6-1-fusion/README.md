# S6.1 evidence: `oc_fusion` position-gated capture core (issue #34)

Raw, unedited command output. SYNTHETIC input only; nothing here is hardware evidence.
Built and run on the local-only integration base (see `environment.txt` for every commit hash;
PR #32 is included for development only and has unresolved review findings).

| File | Command | Result |
|---|---|---|
| `failfirst-stub-test-fusion.txt` | final `tests/test_fusion.c` against an `-ENOSYS` stub of `src/oc_fusion.c` | exit 1; 25 of 26 groups fail (only the state-size group can pass a stub) |
| `make-all.txt` / `.exit` | `make -j8` | 0 |
| `test-fusion.txt` / `.exit` | `make test-fusion` | 0 |
| `asan-fusion.txt` / `.exit` | `make asan-fusion` (ASan + UBSan) | 0 |
| `memcheck-fusion.txt` / `.exit` | `make memcheck-fusion` (Valgrind) | 0 |
| `test-optic.txt` / `.exit` | `make test-optic` (S5 regression on this base) | 0 |
| `test-position.txt` / `.exit` | `make test-position` (#32 module fusion depends on) | 0 |
| `mutants-spotcheck.txt` | 6 hand mutants of `src/oc_fusion.c`, each rebuilt and run | all killed |

Not run, by agreement: `make test`, `make asan` and `make memcheck` (on this base they include
the S4 supervisor suites), multiprocess suites, a mutation campaign. S4 code is unchanged by S6.1.
