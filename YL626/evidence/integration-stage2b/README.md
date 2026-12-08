# Strategy B consolidation, Stage 2B: raw evidence (host-only, SIMULATED/SYNTHETIC)

Branch `YL626-integration` at merge `a52a47d` (main `fd31c8d`: #60, #62), plus the UNCOMMITTED Stage 2B corrective changes (IMPLEMENTATION_NOTES section 38). x86-64 WSL2, GCC. Nothing here ran on the Raspberry Pi, and none of it is hardware evidence. The files are raw command output, unedited.

| File | What |
|---|---|
| `B2-01-failfirst-supervisor.txt` | New `e_health_*` and `e_store_evidence_full_warns_once` scenarios against reader, supervisor and hub logic at HEAD: they fail. The store-full fixture had not yet reached the cap for small records; corrected in B2-01b |
| `B2-01b-failfirst-rerun.txt` | Rerun after two test-fixture corrections (zeroed reader counters kept consistent; store fill reaches the cap). At HEAD, `reader_l=ok` comes from zero evidence, and there is no STORE_CAPACITY or `diag_quota` |
| `B2-02-failfirst-close-instance.txt` | Review finding 1, C side: `e_store_clean_close` with the hub's old STORE_CLOSE format fails the `inst=` check, then passes after the fix |
| `B3-01-failfirst-soaktools.txt` | New soak-tool tests against `tools/soak` at HEAD: 6 failures, 13 errors |
| `B3-02-failfirst-mech_e.txt` | New `mech_e` service-stage tests against `tools/eval` at HEAD: 6 errors |
| `B3-03-failfirst-close-instance.txt` | Review finding 1, verdict side: the new storage-finalization tests against `soak_verdict.py` before the fix: 3 failures, 1 error |
| `B3-04-no-target-light-validity-mutant.txt` | Acceptance item 2: the test that no-target rehearsals still require valid light recovery fails on a mutant with `expect_valid=()` and passes on the real code |
| `regression/00-index.txt` | Index: regression batch (lines 01–52, BATCH_DONE), the post-review re-checks on the final code (60–66), and `test-soaktools` after the item 2 test (67) |
| `regression/sup-full-plain-pre.txt` | Full plain `test_supervisor` (74 scenarios) on the Stage 2B C code before the batch |
| `regression/*.txt` | One raw log per target |

Notes:
- The batch (01–52) ran BEFORE the review fix for finding 1: a trailing ` inst=%u` in the hub's STORE_CLOSE line, the verdict, the synth fixture and two tests. The re-checks (60–66) ran on the final code. The full `make test` and the multiprocess suites were not rerun after that fix (notes 38.9).
- `50-strict-O2.txt` exits 1 because of an error in my command: it omitted the Makefile's `-D*_BIN` defines that `tests/test_supervisor.c` requires. Every other file compiled. The file is kept as is, and `64-strict-O2.txt` is the corrected run (exit 0).
- B2-01 and B2-01b ran with `src/oc_role_hub.c` temporarily at HEAD. B2-02 ran with only the STORE_CLOSE format string temporarily reverted, restored afterwards (`cmp`-verified).
- Checksums: `SHA256SUMS` (`sha256sum -c SHA256SUMS`).
