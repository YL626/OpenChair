# Strategy B consolidation, Stage 2A: raw evidence (host-only, SIMULATED/SYNTHETIC)

Branch `YL626-integration`, base `9f3ba69`, plus the UNCOMMITTED Stage 2A corrections A1–A7 (IMPLEMENTATION_NOTES section 37). x86-64 WSL2, GCC. Nothing here ran on the Raspberry Pi, and none of it is hardware evidence. The files are raw command output, unedited.

| File | What |
|---|---|
| `A1-01-failfirst-fusion.txt` | New fusion restart-path tests against the unmodified `oc_fusion.c`: they fail |
| `A1-02-fusion-after-fix.txt` | test_fusion after the fix (plain, ASan, Valgrind) |
| `A23-01-failfirst-supervisor.txt` | New `e_store_*` scenarios against the unmodified hub and supervisor: 23 failed checks |
| `A23-02-failfirst-existing-scenarios.txt` | The A3 checks added to existing scenarios, against the supervisor at `9f3ba69`: they fail |
| `A4-01-mutant-old-vs-new.txt` | A mutant where instance 4 never sends STORE_OK: the old `e_hub_storage_recovers` passes it, the new one fails |
| `A5-01-comparator-coverage.txt` | Byte-flip analysis: every byte the comparators skip is padding |
| `A5-02-suites.txt` | The suites touched by A5 (plain, ASan, Valgrind) |
| `A6-01-failfirst-inherited-fd.txt` | `test_multiproc` T3 with an extra inherited fd 103, unmodified harness: it fails |
| `A6-02-after-fix.txt` | T3 after the fix: 8/8 with and without the extra fd |
| `A7-01-headers-comment-only.txt` | Header edits shown to be comment-only (token streams identical to HEAD) |
| `regression/00-index.txt` | Index of the regression batch (lines 01–28, BATCH_DONE) and the post-review re-checks on the final code (30–37) |
| `regression/*.txt` | One raw log per target |

Notes:
- The regression batch (01–28) ran BEFORE the review fix in `diag_store_fault` and the A7 header comments. The re-checks (30–37) ran on the final code.
- In the first attempt at `37-strict-O2.txt` I added `-D_GNU_SOURCE` myself. That clashed with the sources' own define, so the compile failed. It was an error in my command, not in the code. The file was overwritten with the run that uses the Makefile's WARNFLAGS.
- A5 has no fail-first evidence: the padding difference does not reproduce on x86-64 GCC.
- Checksums: `SHA256SUMS` (`sha256sum -c SHA256SUMS`).
