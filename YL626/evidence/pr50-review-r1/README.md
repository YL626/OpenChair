# PR #50 review response (Kacper, 2026-12-04): raw verification evidence

Host-only (WSL2, gcc 15.2.0). SIMULATED input only; nothing here is Raspberry Pi
or hardware evidence. Branch `YL626-S4-supervisor`, base `2410e7b` (PR #50 head),
corrections UNCOMMITTED in the working tree at the time of these runs.
`origin/main` at the time: `2fab879` (not merged into this branch).

Scope: R1 (STORE_OK after the capture closes its store; close / reopen /
read-back failures not reported as storage failures), R2 documentation, R3
README. See docs/IMPLEMENTATION_NOTES.md section 9o.

| # | File | What | Code state | Result |
|---|---|---|---|---|
| 01 | 01-failfirst-supervisor-capture-end.txt | new `e_capture_end_clears_store_ok` against UNMODIFIED product code | new test only | FAIL (fail-first): storage stayed `ok` after CAPRESULT; SUPERVISOR_STOP `storage=ok` |
| 02 | 02-failfirst-capture-stub.txt | new unit checks against a stub of `oc_capture_storage_fault` reproducing the hub's pre-fix criterion (`OC_CAPF_STORE_FAILED` only) | stub | FAIL (fail-first): close failure, reopen failure, read-back foreign/garbage record (2 variants) not storage faults; all "must stay 0" checks passed |
| 03 | 03-capture-after-fix.txt | `test_capture`, `test_capture_faults` | fix | pass |
| 04 | 04-supervisor-targeted-after-fix.txt | 6 storage-related supervisor scenarios (plain) | fix, before the test-window change in 08 | all exit 0 |
| 05 | 05-make-test.txt | `make test` | fix (see 06) | exit 0 |
| 06 | 06-supervisor-comment-only-equivalence.txt | `oc_role_supervisor.o` disassembly used by 05 vs rebuilt from final sources (comments edited during 05) | final | IDENTICAL (first attempt differed: a field reorder, reverted) |
| 07 | 07-asan-targeted.txt | `asan-capture`, `asan-m3a`, `asan-ctl-child`, 6 supervisor scenarios under ASan/UBSan | fix | all pass except `e_reconcile_dropped_pipeline_sensor_storage` (exit 1): a test that depended on the defect, see 08 |
| 08 | 08-asan-reconcile-test-fix.txt | that scenario with `--capture-ms 5000` (ASan and plain) | final | pass |
| 09 | 09-memcheck-capture.txt | `make memcheck-capture` | final | exit 0, no Valgrind reports |
| 10 | 10-asan-supervisor-full.txt | `make asan-supervisor`, all 57 scenarios | final | exit 0, no sanitizer reports |
| 11 | 11-memcheck-m3a.txt | `make memcheck-m3a` (real hub with capture, real EFBIG, every child traced) | final | exit 0, 16 logs, 0 with errors |
| 12 | 12-valgrind-supervisor-storage.txt | 5 storage-related supervisor scenarios under Valgrind (scale 8, children traced) | final | all exit 0, 30 logs, 0 with errors |
| 13 | 13-strict-O2-changed-files.txt | strict `-O2 -Werror` compile of the 6 changed C files | final | all OK |

## Final focused pass (2026-12-06): open failure = FAILED, neutral reconcile wording, review fixes

| # | File | What | Code state | Result |
|---|---|---|---|---|
| 14 | 14-failfirst-open-failure.txt | `test_capture` (open failure must be a storage fault) and new `e_capture_open_failure_reports_failed` (read-only capture dir, real EACCES) against the pre-follow-up code | tests only | FAIL (fail-first): fault 0; supervisor `storage=unknown` through SUPERVISOR_STOP although STORE_OPEN_FAILED was logged |
| 15 | 15-targeted-plain-final-pass.txt | capture units + 7 storage supervisor scenarios (plain) | follow-up, before review fixes | all exit 0 |
| -- | (review) | fresh-context `slice-reviewer` on `git diff 2410e7b`; findings and dispositions in IMPLEMENTATION_NOTES 9o | | no blocker; F2 fixed (reopen must equal live read-back), F3/F4 fixed, F1/F5/F6/F7 documented |
| 16 | 16-targeted-plain-after-review.txt | capture units (incl. new ring-wrap test) + 7 storage supervisor scenarios (plain) | final | all exit 0 |
| 17 | 17-asan-targeted-after-review.txt | `asan-capture` + 7 storage supervisor scenarios under ASan/UBSan | final | all exit 0, no sanitizer reports |
| 18 | 18-hub-output-suites-and-memcheck-capture.txt | `test-m3a`, `test-ctl-child`, `test-multiproc` (hub output parsers; open failure now also emits STORE_FAIL) and `memcheck-capture` | final | all exit 0, no Valgrind reports |
| 19 | 19-valgrind-new-scenarios-and-O2.txt | the 2 new supervisor scenarios under Valgrind (scale 8, children traced); strict `-O2 -Werror` of the 6 changed C files | final | exit 0, 10 logs, 0 with errors; all OK |

Not repeated in the final pass (no concrete reason): `make test` (05) and full
`asan-supervisor` (10) ran on the first-pass code; the final pass changed
`oc_capture.c` (open failure, reopen comparison), the supervisor's `->unknown`
log wording, and tests; every scenario touching those paths re-ran in 16-19.
Post-merge checks: 20-post-merge.txt (merge b1d7c4b of main 2fab879: build exit 0, `test-ipc` and `test-capture` exit 0; #58/#59 files identical to main).

Test 08 explanation: STORE_OK now holds only while the capture's store is open.
That scenario needs storage `ok` at the same time as pipeline/sensor claims that
are reconciled from heartbeat deltas (~1.2 s under ASan). With a 1000 ms window
it passed in the plain build only because reconciliation won the race, and
before the fix because the closed store kept reporting STORE_OK. No assertion
was removed or weakened.

Not run (by scope): full `memcheck-supervisor`, `make asan` and `make memcheck`
as wholes, mutation campaigns, fresh-context review. `make test` (05) ran on
code equivalent to the final product code, but before the 08 test-only change
(that scenario re-ran in 08 and 10). Not end-to-end tested: a storage failure
found AT FINISH inside a running hub process (close / reopen / read-back,
including the shutdown path). No in-process seam exists for it; the predicate
is unit-tested (02/03) and the hub call path was reviewed.
