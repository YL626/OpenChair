# S10.4 deployment, soak runner and verdict (host-only, SIMULATED)

Raw output of the S10.4 checks (docs/IMPLEMENTATION_NOTES.md section 29). Unedited.
HOST-GENERATED on WSL2 with SIMULATED input: tooling evidence only, never soak
evidence and never Raspberry Pi evidence.

| File / dir | What |
|---|---|
| test-soaktools.txt | `make test-soaktools` on the final code (59 tests, OK) |
| test-evaltools.txt | `make test-evaltools` on the final code (54 tests, OK) |
| syntax.txt | `sh -n` of the launcher and buildinfo script; `py_compile` of tools/soak |
| make-release.txt | `make release` (fresh build/release tree) + BUILDINFO; `dirty=1` because the S10.4 tree was uncommitted, and the runner's build check reports it |
| smoke-1/ | FIRST smoke run, preserved failure: `cumulative_counts` FAILED (hub heartbeat c4 is status bits, not a count; verdict fixed) and a smoke-script KeyError (collector records have no boot_id) |
| smoke-2/ | second run after those fixes: 15/15 (before DISK_FINAL was added) |
| smoke-3/, soak-smoke-console.txt | FINAL `make soak-smoke` on the final code: 16/16. Copied (cp -a) from /tmp/ocsoak-smoke.a3j29pst; each run's own SHA256SUMS verifies in the copy |

Expected verdicts in the smoke runs: A `REHEARSAL-REVIEW` (all course checks PASS;
the development build has no BUILDINFO), B `REHEARSAL-INCOMPLETE` (runner killed and
resumed: the supervisor's exit status cannot be observed), C refused by the instance
lock before anything started. The smoke storage rate (about 11.5 MB/h) reflects its
1-2 s reporting intervals and is NOT a projection for the graded run.
