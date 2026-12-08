# Carry-forward check of the DISK-record fix (dec2f7d)

HOST-GENERATED, SIMULATED, REHEARSAL. Not graded soak evidence; not a Pi measurement.

- **Code.** Final S10.4 code at commit `679fd63` (clean tree). `make release` gave BUILDINFO `dirty=0` and binary SHA-256 `15639aa76f6423102ccef9273210de584097ce19fa2c2562ed885f142a111dcb`. That is the same binary as the one-hour rehearsal; only tooling changed (`make-release.txt`).
- **Run.** `ocsoak.py start --rehearsal --duration-s 720 --schedule light:crash:120` with `check.env`: isolated store, runtime directory and lock, `OC_HB_LOG_MS=60000`, `OC_CHILD_STAT_MS=60000`. The runner constants were unmodified (`RUNNER_HB_S = 300`, `DISK_S = 60`).
- **Result.** DISK records at 0.2 s, 300.4 s and 600.7 s after `STARTUP_COMPLETE` (intervals 300.3 s and 300.2 s, against the configured 300 s), then `DISK_FINAL` at 720.4 s. Before the fix, the one-hour rehearsal had only the start record and `DISK_FINAL`.
- **Other checks.** Run `SHA256SUMS` verified; verdict REHEARSAL-PASS (`soakcheck.txt`); supervisor exit status 0 (waitpid).
- **Hard links.** `run/app-log/fallback.log` and `run/raw/flog/0001-ino*` were one inode; git stores them as two identical files.
