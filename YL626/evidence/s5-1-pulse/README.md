# S5.1 evidence: oc_pulse host verification (#33)

Raw, unedited command output for slice S5.1 (optical conditioning and pulse
detection). SYNTHETIC deterministic input only; **not hardware evidence**.

| File | Content |
|---|---|
| `failfirst-stub-test-optic.txt` | `make test-optic` against the fail-first stub (every function `-ENOSYS`): compiles under `-Werror`, 210 checks fail, exit 2. Captured before the implementation; the test file was later extended (fixture fix, edge-bound checks, 4 more tests). |
| `test-optic.txt`, `asan-optic.txt`, `memcheck-optic.txt` (+ `.exit`) | `make -B <target>` on the committed S5.1 sources (working tree on top of `environment.txt`'s base commit). |
| `make-all.txt` (+ `.exit`) | `make` (openchair build). |
| `environment.txt` | kernel, gcc, valgrind, UTC time, base commit. |

`SHA256SUMS` covers every other file here.
