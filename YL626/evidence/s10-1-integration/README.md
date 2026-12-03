# S10.1 evidence: supervised application and result store (#42)

Host-only (WSL2), SIMULATED inputs, plus one LIVE-configured hub without readers or hardware. Nothing here is Raspberry Pi or hardware evidence. Raw, unedited command output. See docs/IMPLEMENTATION_NOTES.md section 24.

| File | What |
|---|---|
| failfirst-*.txt | Fail-first runs against header stubs (no behaviour). failfirst-sup-scenarios.txt was cut off by a session interruption (noted at its end). |
| test-*.txt / asan-*.txt / memcheck-*.txt (+ .exit) | Verification on the implemented code, run sequentially by one script; verify-summary.txt lists exit codes and durations. memcheck-supervisor-sui = memcheck-supervisor with OC_TEST_ONLY=e_sui. |
| test-ui.txt, test-ui-mp.txt, test-roles.txt | Regression runs (exit line at the end of each file). |
| final-recheck-after-comments.txt | Targeted rerun after the last, comment-only header edits. |
| o2-changed-files.txt | The four changed sources at -O2 -Werror. |
| environment.txt | Host, toolchain, branch and base commit. |
