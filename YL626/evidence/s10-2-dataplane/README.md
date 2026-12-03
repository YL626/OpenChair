# S10.2 evidence: data-plane end-of-stream fixes (DP-1, DP-2) and the -O2 `now` warning

Host-only (WSL2, Linux 6.18), SIMULATED inputs. Nothing here is Raspberry Pi or hardware evidence. Raw, unedited command output. See docs/IMPLEMENTATION_NOTES.md section 25.

| File | What |
|---|---|
| failfirst-ipc.txt, failfirst-hub.txt | Fail-first runs of the new DP-1/DP-2 tests against the header fields only (no behaviour change): 12 and 7 failed checks. |
| failfirst-o2-oc_ipc.txt | The committed src/oc_ipc.c (HEAD 26a5ca5) at -O2 -Werror: 3 maybe-uninitialized errors, exit 1. |
| o2-all-sources.txt | Every src/*.c and src/ui/*.c at -O2 -Werror on the final code (plus oc_ipc.c at -O3): all ok. |
| test-*.txt / asan-*.txt / memcheck-*.txt (+ .exit) | Verification on the final code, run sequentially by one script; verify-summary.txt lists exit codes and durations. |
| memcheck-fusion-mp.txt (exit 2) | FAILED once: F4a `FUSSTAT state=REJECTED` check read a stale CAPTURING status line; FUSRESULT was correctly REJECTED LIGHT_LOST. No Valgrind errors (memcheck-fusion-mp-valgrind-summaries.txt). |
| f4a-valgrind-head-vs-s10-2.txt | Follow-up: three alternating Valgrind runs of test_multiproc_fusion on committed HEAD and on the S10.2 code: all 7/7, F4a passed every time. The race explanation is from code reading, not a reproduction. |
| environment.txt | Host, toolchain, branch and base commit. |
| f4a-fix-*.txt (+ .exit), f4a-fix-summary.txt | After the separate test-only F4a fresh-status correction: test-fusion-mp, asan-fusion-mp and memcheck-fusion-mp once each, all 7/7, exit 0. No deterministic fail-first is possible for the intermittent race. |
