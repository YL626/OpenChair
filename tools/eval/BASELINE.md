# S10.5: Mechanism E comparison baseline (#39)

**Status:** experimental tooling, host-tested only. Every measurement so far is HOST-GENERATED and SIMULATED. None of it is Raspberry Pi evidence, and none of it comes from the final evaluation campaign.

DESIGN.md §2 requires a comparison of the multiprocess architecture (Mechanism E) with "a single-process baseline (readers as threads), built only for the experiment". This document describes that baseline and the comparison method.

## What is compared

| | Multiprocess (MP), the product | Threaded baseline (BL), experiment only |
|---|---|---|
| Executable | `openchair --role supervisor --input sim` (supervisor + light + distance + hub processes) | `oc_baseline` (one process; `bench/baseline/`, never built into `openchair`) |
| Sensor acquisition | reader processes: `oc_reader_backend` (SIM), absolute-deadline ticks, skipped ticks counted as overruns | worker threads: the same backend and tick rule |
| Rates | light 20 ms, distance 50 ms (reader SIM defaults) | same |
| Reader -> hub | `AF_UNIX SOCK_SEQPACKET` per reader, encoded `oc_sample`; non-blocking send, a full buffer drops and counts | `oc_bq`: one bounded ring per source (256 entries, comparable to a default socket buffer of roughly 270 such messages); non-blocking push, a full ring drops and counts. No encoding, because there is one address space |
| Hub work per sample | validation, `oc_seq` per (source, instance), origin and age checks, `oc_lathist`, first-sample and validity evidence | `oc_sample_validate` and the same checks, with the same modules |
| Liveness | 1 s heartbeats over the control socket | 1 s heartbeat timestamp in shared memory |
| Recovery policy | `oc_recovery` in the supervisor | the same `oc_recovery` in a watchdog (the main thread): 3 x 1 s hang rule, backoff 1..30 s, STABLE 60 s, 5 failures per 10 minutes |
| Output | READY, STAT, SUMMARY, SRC, SAMPLAT, SAMPLATB lines | the same line formats (so `tools/eval` parses both), plus `BEV` lines for baseline events |
| Build | `CFLAGS_PLAIN` (`-O0 -g`), the `make release` flags | same flags, same object files |

**Excluded from both sides:** UI, result store, fusion and diagnosis sessions. The MP hub runs fusion only when a UI diagnostic session binds a controller, which the headless configuration never does.

**Excluded from BL only:**
- the fallback log;
- a hub watchdog or hub restart (hub faults are not compared);
- process-level descriptor isolation;
- LIVE input.

**Excluded from MP only:** nothing that matters for the compared paths. MP additionally performs IPC encoding, a handshake and authorization, and writes its fallback log, and these costs are part of what is measured.

## Fault model: what is equivalent and what is not

| Fault | MP | BL | Equivalent? |
|---|---|---|---|
| Process-fatal failure originating in sensor acquisition | `SIGKILL` of the light reader process (pidfd). This stands for any fault that ends the process (memory fault, abort, OOM kill) | the light worker sends `SIGKILL` to its process, standing for the same fault inside a thread. A thread cannot contain it: every thread dies | Same fault, different blast radius. That difference is the property under test |
| Who recovers from it | the supervisor (`waitpid` detection, policy backoff) | nobody inside the process. An external restarter (here the harness, standing in for systemd or a supervisor) detects the exit with `waitpid` and relaunches after the same backoff sequence | BL needs an external component to recover at all |
| Hung sensor worker | `SIGSTOP` of the reader. Detected by missing heartbeats and killed with `SIGKILL` | the worker stalls cooperatively (no heartbeats). It is detected by the same rule, abandoned (instance retired, samples rejected) and replaced | Detection is equivalent. Recovery differs: a process can be killed, a thread can only be abandoned. A thread blocked forever in the kernel would never return its stack or descriptors, and repeated hangs accumulate |
| Ordinary, contained error in a worker | a reader exiting on an error (detected by `waitpid` like a crash). Not injected in this comparison | the worker thread returns with an error; the watchdog joins and restarts it | BL demonstration only. Threads can recover from contained errors; this is shown, not denied |

**What is not claimed.** That threads cannot recover. A threaded design can run watchdogs, restart threads and recover cooperatively, and this baseline does so through the same policy module. The comparison is about what a fault can take down and what each recovery path costs.

## Method

- **Order.** Both architectures run one at a time on the same idle host, alternating MP and BL for each trial. Each run is a fresh process tree with a fresh session.
- **Fault timing.** Every fault time gets a seeded uniform 0..1 s offset (recorded in `summary.json`), identical for the MP and BL runs of a trial. Otherwise BL faults scheduled at whole seconds from start would always fall in phase with its 1 s heartbeat, which the first harness run showed (constant 2.0 s hang detection).
- **Isolated and repeated failures.**
  - *Isolated* trials inject one light fault into a fresh run, 10 s after start-up, so each is the first failure in its window.
  - *Repeated* trials inject three light faults in one run within the 10-minute window, so the backoff escalates to 1, 2 and 4 s. They are never pooled with the isolated trials.
- **Stage boundaries.** All stages are on CLOCK_MONOTONIC from the fault time.
  - *MP:* the injection record, then the fallback-log detection, then hub SOURCE_VALID for the replacement (`mech_e.analyze_trial`).
  - *BL, contained faults:* the `BEV FAULT` time, then `BEV DETECT`, then `BEV SOURCE_VALID` for the new instance.
  - *BL, process-fatal:* `BEV FAULT`, then the harness's `waitpid` return, then the new process's light `SOURCE_VALID`.
  - Recovery times include the policy backoff, which is reported separately and never subtracted.
- **Unaffected service.** The distance source is never faulted. The tables report:
  - whether its stream was interrupted (a distance instance or hub change, or a process death);
  - the largest gap between consecutive 1 s SAMPLAT intervals around the fault;
  - for BL process-fatal trials, the outage from the fault to the first distance sample of the new process.
- **Resources.** These are steady-state totals over all processes of each architecture:
  - CPU from `/proc/<pid>/stat` ticks (100 Hz; the resolution is printed);
  - RSS summed over processes;
  - PSS and private memory from `smaps_rollup`, because summed RSS counts the shared binary and libc pages once per process while PSS does not;
  - threads and descriptors.
- **Latency and accounting.** The same parser (`mech_e.latency_report`, `mech_e.loss_accounting`) is used for both architectures.

## Running

```
make test-baseline asan-baseline tsan-baseline memcheck-baseline
make baseline-compare OUT=<new directory>      # about 15 minutes
```

## Limitations

- Host x86_64 (WSL2), not the Pi 3B+. The relative costs of a process versus a thread on a Pi (4 cores, 1 GiB) may differ.
- The light worker produces its own process-fatal fault, and the BL "external restarter" is the Python harness (Python `waitpid`). MP's supervisor is C.
- An injected stall is cooperative: it can be joined at shutdown, but a real uninterruptible hang could not.
- No loaded-CPU condition in this demonstration.
- Few trials: this is a demonstration, not a distribution.
- Hub faults are not compared, because BL has no hub recovery.
- Sample accounting across a process kill is inexact on both sides, since the last report interval of a killed process is lost.

## Carried forward to the final evaluation (S10.5 acceptance, 2026-12-02)

- **Scope of the current results.** Host-only, SIMULATED, idle CPU. Five isolated trials per fault type are preliminary demonstrations, not distributions.
- **CPU resolution (review F1).** A summed CPU figure is uncertain by up to one 100 Hz tick per process. In the 54 s demonstration that is ±0.074 % for MP (4 processes) and ±0.019 % for BL, so the observed 0.41 % against 0.33 % does NOT resolve a CPU difference. `baseline_compare.py` now reports `cpu_total_uncertainty_pct`. The final comparison needs longer or repeated windows.
- **Unaffected-source continuity (review F5).** "Never interrupted" means no distance-instance or hub change, and no gap between consecutive 1 s SAMPLAT intervals. A gap inside one interval is not visible to that check.
- **Memory.** Summed RSS double-counts shared pages. Use PSS and private memory on the Pi where available.
- **Abandoned threads.** Under repeated hangs they may accumulate resources (stack, backend) until they return. No resource growth has been quantified, and none may be claimed without evidence.
- **Fault classes.** Process-fatal faults and contained thread errors are distinct, and are never merged in results.
- **Hang realism.** The injected cooperative stall is not equivalent to every real hardware hang (for example a thread blocked in an uninterruptible I2C call).
- **Accounting.** Sample accounting across abrupt termination stays inexact on both sides.
- **Final comparison.** It needs matched idle and loaded conditions on the Pi.
- **Enabled functionality.** The two compared configurations differ:
  - MP has IPC encoding, a handshake and authorization, a fallback log and hub recovery;
  - BL has none of these, and has a shared-memory queue instead;
  - neither runs the UI, store or fusion.

  The section "What is compared" above lists every difference, and any reported result must keep it beside the numbers.
