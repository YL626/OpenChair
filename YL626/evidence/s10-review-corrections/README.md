# S10.1-S10.3 review corrections C1-C5 (host-only, SIMULATED)

Raw output of the targeted checks for the corrections described in
docs/IMPLEMENTATION_NOTES.md section 28. Files are unedited. The demo console and
records were produced while this directory was still named `s10-4-soak`; paths
inside them say so.

| File | What |
|---|---|
| failfirst-c1.txt | `make test-evaltools` with the C1 tests, before the fix (8 errors) |
| failfirst-c3.txt | same with the C3 tests, before the fix (2 failures, 1 error from the key-shape update) |
| failfirst-c4.txt | same with the C4 tests, before the fix (6 errors) |
| failfirst-c2.txt | `OC_TEST_ONLY=e_parse build/plain/test_supervisor` before the fix (1 and 99 accepted) |
| test-evaltools.txt | `make test-evaltools` on the final code (54 tests, OK) |
| test-supervisor-e_parse.txt | `OC_TEST_ONLY=e_parse build/plain/test_supervisor` on the final code |
| asan-supervisor-e_parse.txt | the same under ASan/UBSan (Makefile ASAN_ENV options) |
| c1c4-demo/, c1c4-demo-console.txt | one short `mech_e_demo.py` run: pidfd injections, session keys, target rows |

Not run (deferred, see section 28): asan-ui, asan-ui-mp, memcheck-supervisor-sui,
the full memcheck-supervisor, any mutation campaign. Evidence class:
HOST-GENERATED, SIMULATED; never Raspberry Pi evidence.
