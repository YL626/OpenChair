# S6.2 evidence: `oc_fusion` integrated into the hub (issue #34)

Raw, unedited command output. SIMULATED/SYNTHETIC input only; nothing here is hardware or
controller evidence. Built on the local-only integration base (hashes, source checksums and
binary timestamps in `environment.txt`; PR #32 is included for development only, unapproved).

## Final code (top level)

| File | Command | Result |
|---|---|---|
| `failfirst-readiness-on-s6.1-oc_fusion.txt` | new unit tests against the committed S6.1 `oc_fusion.c` | exit 1: only `test_readiness_bits` fails (PROVENANCE fix); the CLOSING groups pin existing behaviour |
| `make-all` | `make -j8` | 0 |
| `test-fusion` / `asan-fusion` / `memcheck-fusion` | unit core, 29 groups | 0 / 0 / 0 |
| `test-roles` / `asan-roles` / `memcheck-roles` | `test_backoff` (generators), `test_role_args` (options), `test_reader_backend`; Valgrind on each | 0 / 0 / 0 |
| `test-optic`, `test-position`, `test-capture` | S5, #32 and M3-A unit regressions | 0 |
| `test-fusion-mp` / `asan-fusion-mp` | multiprocess F1-F4b | 5/5, 5/5 |
| `memcheck-fusion-mp` + `valgrind-logs/` | the same under Valgrind, every child traced | 5/5, 0 errors in all 14 complete logs; the 2 logs without a summary are the SIGKILLed F2 distance and F4b light readers |
| `test-m3a` / `asan-m3a` | M3-A capture/storage multiprocess suite (hub changed) | 5/5, 5/5 |
| `test-multiproc` | S3C core multiprocess suite | 8/8 |
| `test-live` | LIVE-mode enforcement suite (parser changed) | 6/6 |
| `test-ctl-child` | supervised hub/readers over the control channel | all passed |

## `superseded-before-fus_report_rc-fix/`

The first run of this set, before two fixes. Kept unedited for the record; **not** evidence for
the final code. Its `memcheck-fusion-mp` (exit 2, 1/5) exposed three test-harness bugs, not a
fusion defect (see docs/IMPLEMENTATION_NOTES.md section 15). The hub's
`cap_report_rc`/`fus_report_rc` separation was found by code review during that run.

Not run, by agreement: `make test`, `make asan`, `make memcheck` (they include the S4 supervisor
suites on this base), `test_supervisor`, the stress suite, a mutation campaign, a fresh-context
review, anything on the Pi.
