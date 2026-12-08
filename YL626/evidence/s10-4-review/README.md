# S10.4 fresh-context review corrections (IMPLEMENTATION_NOTES section 30)

HOST-GENERATED, SIMULATED. Tooling tests only; not soak evidence and never Raspberry Pi evidence.

| File | Content |
|---|---|
| `fail-first-soak.txt` | `tools/soak/tests/test_review_fixes.py` BEFORE the fixes: 7 tests, 6 failures + 1 error (expected) |
| `fail-first-eval.txt` | `test_mech_e.Targets.test_missing_latency_window_or_source_is_an_unmet_row` BEFORE the fix: failed (expected) |
| `test-soaktools.txt` | `make test-soaktools` after the fixes: 66 tests OK |
| `test-evaltools.txt` | `make test-evaltools` after the fixes: 55 tests OK |
| `soak-smoke-console.txt`, `smoke/` | `make soak-smoke` after the fixes: 16/16 (copied from /tmp/ocsoak-smoke.zam9zbke; its run directories keep their own SHA256SUMS) |
