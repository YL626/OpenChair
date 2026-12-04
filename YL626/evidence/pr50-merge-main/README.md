# PR #50: merge of main into YL626-S4-supervisor (raw verification evidence)

Host-only (WSL2, gcc 15.2.0). SIMULATED / fake-I2C inputs only; nothing here is
Raspberry Pi or hardware evidence.

- S4 head before the merge: `48a89ae2c9fd2b5093828aaef9771359e6d068ec`
- main merged in: `b01ebb57a0b4d0c14cb2062bc032bdc0902d10ce` (#32, head `2eff020`)
- Tree under test: `15b2fd2b4d89de746b4b7465a5a0266f50c2f924`, the staged merge
  resolution, which is exactly the tree of the merge commit (see `00-context.txt`).

Conflicts: `Makefile` (`test:`/`asan:` prerequisite lists; union of both sides)
and `docs/IMPLEMENTATION_NOTES.md` (status paragraph; main's VL6180X section 9d
renumbered to 9n after S4's 9d-9m, text unchanged). Reference: the earlier
development-only resolution in `1072a5c`, minus S5 content. Auto-merged and
inspected: `CLAUDE.md`, `README.md`.

| Step | Log | Exit | Result |
|---|---|---|---|
| `make clean` | 01-make-clean.log | 0 | |
| `make` (strict -O0 -Werror build) | 02-make-build.log | 0 | no warnings |
| `make test` | 03-make-test.log | 0 | 26 suites + 3 store suites passed |
| `make asan` | 04-make-asan.log | 0 | all passed, no sanitizer report |
| strict `-O2 -Werror` compile, 70 sources | 05-strict-O2-compile.log | 1 | 69 OK, 1 FAIL: `src/oc_ipc.c` |
| `oc_ipc.c` -O2 failure on both parents | 06-O2-oc_ipc-preexisting.log | n/a | PRE-EXISTING: same blob and same errors on main, 48a89ae and 16afc6b; fixed by S10.2 `11c413d`, which reaches main through the S6-S10 consolidation. Not fixed here (out of scope). |
| `make memcheck-position` | 07-memcheck-position.log | 0 | Valgrind clean |
| `make memcheck-distance` | 07-memcheck-distance.log | 0 | Valgrind clean |

Not run here (deferred to the integrated regression, gate C): `make memcheck`,
the full `memcheck-supervisor` campaign (the merge changes no supervisor
source), end-to-end application tests.
