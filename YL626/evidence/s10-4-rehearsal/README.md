# S10.4 one-hour SIMULATED rehearsal (IMPLEMENTATION_NOTES section 31)

**HOST-GENERATED, SIMULATED, REHEARSAL.** WSL2 x86_64 host; nothing ran on the Raspberry Pi. This
is not graded soak evidence, not LIVE evidence, and its storage rate is not a Pi write rate or an
SD-card capacity requirement.

## Identity and configuration
- Commit `5af8486f125ccc0778ab3cd98365469d55fd82b1` (S10.4 + review corrections), clean tree
  (`tree-before-release.txt`). `make release` -> `make-release.txt`, `BUILDINFO-release`:
  `dirty=0`, gcc 15.2.0, `-std=c23 -Wall -Wextra -Werror -pedantic -O0 -g` (the plain build flags),
  binary SHA-256 `15639aa76f6423102ccef9273210de584097ce19fa2c2562ed885f142a111dcb` (776264 bytes).
  `run-1/meta/run.json`: `build_problems: []`; binary unchanged at the end.
- `rehearsal.env`: `OC_INPUT=sim`, isolated store (`/home/rauld/oc-rehearsal/store`), runtime dir
  (`/tmp/ocr.KDab`) and instance lock (`/home/rauld/oc-rehearsal/instance.lock`), separate from the
  deployment paths and the systemd unit (not installed, not used). `OC_HB_LOG_MS=60000`,
  `OC_CHILD_STAT_MS=60000` (the graded values). Headless (no UI), allowed for rehearsals.
- Runner: `ocsoak.py start --rehearsal` with defaults: planned stop 3600 s after `STARTUP_COMPLETE`;
  scaled schedule f1 light SIGKILL 600 s, f2 distance SIGKILL 1500 s, f3 light SIGSTOP (hang)
  2400 s, f4 hub SIGKILL 3000 s (same kinds and order as the graded 8/20/32/40 h); monitor 10 s;
  settle 120 s. Started detached (`setsid`), runner exit 0.
- The DISK-record cadence fix (dec2f7d) came after this run; this run used 5af8486.

## Files
| File | Content |
|---|---|
| `run-1/` | the complete run directory as finalized by the runner (raw/, meta/, app-log/, SHA256SUMS, derived/ from the verdict). In the original, `app-log/fallback.log` and `raw/flog/0001-ino40829` were one inode (hard link); git stores them as two identical files. `sha256sum -c SHA256SUMS` in `run-1/` verifies (10 files) |
| `soakcheck.txt` | `make soakcheck RUN=...` output (verdict REHEARSAL-PASS, exit 0) |
| `mech_e.txt`, `mech_e.json` | `tools/eval/mech_e.py` over the same raw files (latency, loss accounting, fault stages) |
| `runner-console.txt`, `make-release.txt`, `BUILDINFO-release`, `tree-before-release.txt` | as named |
| `fail-first-disk-cadence.txt`, `test-soaktools-after-disk-fix.txt` | R11 fix (after the run): unit test failing before, 67 OK after |

## Measurements (all from the files above)
| Item | Result |
|---|---|
| Continuous duration | 3600.145 s `STARTUP_COMPLETE` -> `SUPERVISOR_STOPPING`; one boot ID, one session, runner STOP vs log 0.003 s |
| Liveness / heartbeats | `HB_SUMMARY` hub/light/distance n=60 each, lead 59.9 s, max gap 60.0 s, tail 0.2 s; state READY |
| Faults | f1 light crash: detect 0.22 ms, valid 1033.8 ms; f2 distance crash: 0.30 / 1062.6 ms; f3 light hang: 2606.8 / 3644.8 ms; f4 hub crash: 1.12 / 1543.2 ms (incl. 1000 ms policy backoff each). All isolated, delivered once via pidfd, DEGRADED visible, SYSTEM_STATE complete afterwards, hub fault with store recovery |
| CPU (mean per process, % of one CPU) | supervisor 0.012, hub 0.16, light 0.17-0.18, distance 0.07 |
| RSS max (KiB) | supervisor 2340 (constant, growth 0), hub 2468, light 2392, distance 2368 |
| Descriptors | supervisor 10 constant (includes the inherited instance lock), hub 14, readers 7; the same maximum for every instance across restarts; a few single samples show one fewer (min 6 / 13), not investigated per sample |
| Sample latency (sample -> hub, us) | light n=179576 p50 43 p95 55 p99 71 max 5524; distance n=71902 p50 43 p95 51 p99 71 max 2400; 123 intervals, 0 incomplete, 0 gaps |
| Sample accounting | attempted 251683, sent 251578, drop_disconnected 105 (at the kills and shutdown), delivered 251315, hub_seq_lost 0, unaccounted 263 (0.10 %; reader counters lag across abrupt kills and the final shutdown; known inexact) |
| Fallback log | 349 events, seq contiguous LOG_OPEN..LOG_CLOSE, no rotation (85813 bytes) |
| Monitor | 360 supervisor samples, lead 0.2 s, max gap 10.0 s, tail 7.2 s, 1 generation |
| Orderly end | `SUPERVISOR_STOP exit=0 shutdown=clean failed=0`, no forced shutdown, last event `LOG_CLOSE`, waitpid exit status 0 |
| Verdict | REHEARSAL-PASS (course PASS, project PASS, performance PASS) |

## Storage (run directory + store, each inode once)
| Stream | Bytes in 1 h |
|---|---|
| `raw/monitor.jsonl` | 317311 (60 %) |
| `raw/supervisor.stdout` (HB/STAT/SAMPLAT lines) | 115692 (22 %) |
| fallback log (one inode) | 85813 (16 %) |
| `raw/runner.jsonl` + `injections.jsonl` + `meta/` | 9633 |
| `raw/supervisor.stderr`, store | 0, directory only (SIMULATED input stores no diagnoses) |
| Total growth (DISK_FINAL - DISK) | 514189 B/h measured; 527997 B at the end |

Preliminary 48.5 h projection: about 25 MB (514189 B/h x 48.5 h = 24.9 MB); the graded start-up check
would require 1 GiB reserve + 2 x 24.9 MB free. Assumptions: linear growth; the same process count, monitor
interval (10 s), `OC_HB_LOG_MS` and `OC_CHILD_STAT_MS`; SIMULATED event rates; no diagnoses written to the
store; host file sizes. LIVE input (sensor faults, diagnoses, store writes, UI) may differ; the graded
`--expected-bytes-per-hour` must come from a LIVE rehearsal on the Pi.
