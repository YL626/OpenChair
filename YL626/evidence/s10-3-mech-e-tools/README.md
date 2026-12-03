# S10.3 evidence: Mechanism E instrumentation and evaluation tools (#39)

Host-only (WSL2), SIMULATED inputs. Nothing here is Raspberry Pi or hardware evidence. Raw, unedited command output. See docs/IMPLEMENTATION_NOTES.md section 26 and tools/eval/README.md.

| File | What |
|---|---|
| failfirst-sup-parse.txt | `e_parse` with the new checks before `--child-stat-ms` existed: 1 failed check. |
| failfirst-multiproc-t9.txt | New T9 latency checks run against a build of 266f316 (no SAMPLAT): 6 failed checks. |
| lathist-mutants.txt, evaltools-mutants.txt | Targeted mutants of oc_lathist (4) and the Python tools (5): all killed. |
| test-*.txt / asan-*.txt / memcheck-*.txt (+ .exit) | Verification on the final code, run sequentially by one script; verify-summary.txt lists exit codes and durations. |
| o2-all-sources.txt | All 49 C sources at -O2 -Werror. |
| demo/raw/ | Raw artifacts of one host demonstration run: fallback log, supervisor stdout/stderr, injections.jsonl, monitor.jsonl, run.json (command, git head, exe sha256, windows, sequence). |
| demo/summary.json, demo/summary.txt | Derived by the final analyzer from demo/raw (command in demo/analyze-command.txt). |
| demo-console.txt | Console of the demo run, including the analysis as first printed (before the steady-window and backoff fields were added). |
