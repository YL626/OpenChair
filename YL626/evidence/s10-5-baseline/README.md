# S10.5: Mechanism E comparison baseline (#39), evidence

**Status:** HOST-GENERATED, SIMULATED, a short demonstration. Not the final evaluation campaign; never Raspberry Pi evidence.

- **Method:** `tools/eval/BASELINE.md`.
- **Host:** WSL2 x86_64, 12 CPUs, idle; the runs went one at a time.
- **Binaries:** both from the plain build (`-O0 -g`, the `make release` flags) at commit `0d30b08` plus the uncommitted S10.5 tree.
  - `openchair`: SHA-256 `15639aa7...111dcb`, identical to the accepted S10.4 release.
  - `oc_baseline`: SHA-256 `bf11c8fc...f48d607`.

| File | Content |
|---|---|
| `test-baseline.txt` | `make test-baseline`: `test_bq` OK, 7 process tests OK (rc 0) |
| `asan-baseline.txt` | `make asan-baseline` (ASan/UBSan): same, rc 0 |
| `tsan-baseline.txt` | `make tsan-baseline` (ThreadSanitizer): same, rc 0, no race reports |
| `memcheck-baseline.txt` | `make memcheck-baseline` (Valgrind memcheck): `test_bq` clean; 7 process tests, 1 skipped by design (the SIGKILL test), rc 0 |
| `test-evaltools.txt` | `make test-evaltools`: 60 tests OK (including 5 new `test_baseline_compare` tests) |
| `strict-O2.txt` | baseline sources compile at `-O2 -Werror` |
| `harness-smoke-1-phase-bug/` | first harness run (1 trial each, short). Preserved because it showed BL hang detection fixed at 2000.1 ms: faults fell in phase with the 1 s heartbeat. Fixed by a seeded 0..1 s fault-time jitter shared by MP and BL |
| `compare/`, `compare-console.txt`, `compare-command.txt` | the demonstration: 60 s steady state per architecture, 5 isolated trials per fault type, and one repeated-fault run per kind. `raw/` holds every run untouched; `summary.{json,txt}` is derived |

## Measurements (`compare/summary.txt`)

**Steady state** (54 s window, totals over all processes):

| | MP (4 processes) | BL (1 process, 4 threads) |
|---|---|---|
| CPU (all processes) | 0.41 % of one CPU | 0.33 % (tick resolution 0.019 %) |
| RSS summed | 9476 KiB | 2428 KiB |
| Private memory | 488 KiB | 528 KiB |
| PSS summed | 970 KiB | 573 KiB |
| Descriptors | 32 | 3 |
| Latency p50 / p99 / max, light | 43 / 63 / 434 us | 31 / 47 / 2004 us |
| Latency p50 / p99 / max, distance | 43 / 59 / 103 us | 29 / 43 / 1915 us |
| Accounting | 4205 attempted = sent = delivered, 0 lost | 4200 = 4200 = 4200, 0 lost |

Reading the memory rows:
- Summed RSS counts the shared binary and libc pages once per process.
- Private memory is the cost each architecture actually adds.
- PSS depends on how many other processes on the host share libc.

**Light faults** (ms after the fault; recovery includes the 1 s, 2 s or 4 s policy backoff):

| Experiment | Arch | Trials | Detect | Light valid again | Distance (unaffected source) |
|---|---|---|---|---|---|
| crash, isolated | MP (SIGKILL of the reader) | 5/5 recovered | 0.2–0.3 | 1031–1033 | never interrupted; max gap 50.1 ms; hub survived 5/5 |
| crash, isolated | BL (process-fatal; external restarter) | 5/5 recovered | 0.3–0.4 (restarter waitpid) | 1022 | interrupted in every trial; outage 1052 ms; hub, session and all state lost |
| hang, isolated | MP (SIGSTOP) | 5/5 | 2109–2925 | 3144–3960 | never interrupted |
| hang, isolated | BL (stall; abandoned and replaced) | 5/5 | 2160–2980 | 3180–4000 | never interrupted; one abandoned thread per hang until it returns |
| contained thread exit, isolated | BL only | 5/5 | 0.1 | 1020 | never interrupted |
| crash, repeated (2nd, 3rd) | MP | 2/2 | 0.3 | 2035, 4032 | never interrupted |
| crash, repeated (2nd, 3rd) | BL | 2/2 | 0.4 | 2023, 4022 | outages 2053, 4052 ms |
| hang, repeated (2nd, 3rd) | MP | 2/2 | 2405, 2576 | 4612, 6440 | never interrupted |
| hang, repeated (2nd, 3rd) | BL | 2/2 | 2440, 2600 | 4620, 6460 | never interrupted |

**Sample accounting across a kill or hang** is not exact on either side: unaccounted MP −86..0, BL −49..+6, because the last counters of a killed or abandoned worker lag. At a clean stop (steady state, contained exit) it is exact (0).
