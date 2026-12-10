# Graded 48-hour LIVE soak, run g1: raw evidence and provenance

This directory holds the graded CS370 Section 3.4 soak evidence: the raw logs, unedited.

| Item | Value |
|---|---|
| Run ID | `4a7bd3678a8c4c8bb3c1ac07f74b78df` (boot `971d92d1-1905-4b78-9a82-177d7033fe7d`, log session `de840f36012a8f30`) |
| Host | Raspberry Pi 3 Model B Plus Rev 1.4, Debian 13 (trixie), kernel 6.18.50+rpt-rpi-v8, aarch64 |
| Run directory on the Pi | `/home/openchair/ocg-runs/g1` |
| Start (`STARTUP_COMPLETE`) | 2026-12-07 18:12:40.972 MST (2026-12-08 01:12:40 UTC) |
| End (`SUPERVISOR_STOPPING`, planned SIGTERM) | 2026-12-09 18:42:41.141 MST (2026-12-10 01:42:41 UTC) |
| Duration | 174,600.169 s = 48 h 30 min 0.2 s, one boot, one log session |
| Input / UI / workload | `OC_INPUT=live` (ALS-PT19/ADS1115 + VL6180X on `/dev/i2c-1`), physical PiTFT (`/dev/fb1`, GPIO buttons), `fixed-target` (static target in front of the VL6180X, steady room light, no LED) |
| Frozen application | `dbec8f546b90c47b5dce30cc88bc59e1a8d39d79` (PR #61), `make release`, `BUILDINFO dirty=0`, binary SHA-256 `542f02cc…a7b25f`, unchanged at the end of the run (`FINALIZED binary_sha256_end`) |
| Verdict tooling | `cf7fa301f6d99c08e9f29b04ea6979391a98411b` (PR #63 evaluator hotfix, tools only). `tools/soak/` and `tools/eval/mech_e.py` are unchanged since `cf7fa30`; `tools/eval/soak_plots.py` is a new plotting-only script added with this directory |
| Verdict | **PASS** (course requirements PASS, project acceptance PASS, one performance WARN: see `analysis/`) |

## Layout

```
original/                              byte-for-byte copy of the transfer, nothing edited
  OpenChair-graded-soak.tar.gz         transfer archive created on the Pi
  OpenChair-graded-soak.tar.gz.sha256  its SHA-256 (ec1a3ed1…a6ae043c)
  g1.evaluator-commit.txt              evaluator commit used for derived/ (cf7fa30)
  g1.runner.log                        operator-side runner launch line
  g1/                                  the extracted run directory
    SHA256SUMS                         written by the runner at FINALIZED (10 files)
    meta/run.json, BUILDINFO, openchair.env
    raw/supervisor.stdout, supervisor.stderr (empty), monitor.jsonl, runner.jsonl, injections.jsonl
    raw/flog/0001-ino268897            runner's hard link to the application log (the same inode as app-log/fallback.log on the Pi)
    app-log/fallback.log               application fallback log (8,902 lines; 0 rotations)
    runner.lock                        runner lock file (empty)
    derived/VERDICT, summary.json, summary.txt   evaluator output (cf7fa30), produced after FINALIZED
analysis/                              re-verification on the WSL2 host (HOST-GENERATED from the LIVE raw files)
  soakcheck-rerun.txt                  fresh `soak_verdict.py` run at cf7fa30 on a copy with derived/ removed
  mech_e.txt, mech_e.json              tools/eval/mech_e.py: fault stages, latency, sample accounting, resources
  resources.json, soak_plots.txt       tools/eval/soak_plots.py: per-instance CPU, RSS, fds, threads, disk growth
  cpu.svg, rss.svg                     whole-soak plots, one series per process instance, faults annotated
```

## Integrity checks performed (2026-12-09, WSL2)

1. `sha256sum -c OpenChair-graded-soak.tar.gz.sha256`: OK.
2. `cd g1 && sha256sum -c SHA256SUMS`: 10/10 OK, both in `~/openchair-soak-export/g1` and in this copy.
3. The extracted archive and `original/g1` are identical (`diff -r`), and so are all four side files (`cmp`).
4. **Not covered by `SHA256SUMS`:** `derived/*` (written after `FINALIZED` by the evaluator) and `runner.lock` (empty). `derived/` was regenerated independently from the raw files with the `cf7fa30` tools. `VERDICT`, `summary.json` and `summary.txt` came out **byte-identical** (`analysis/soakcheck-rerun.txt`).
5. On the Pi, `app-log/fallback.log` and `raw/flog/0001-ino268897` were hard links to one inode. Git and tar store them as two files with identical content (both in `SHA256SUMS`).

## Reproduce

```
cd evidence/soak-g1-graded-48h/original/g1 && sha256sum -c SHA256SUMS
cp -a evidence/soak-g1-graded-48h/original/g1 /tmp/g1 && rm -rf /tmp/g1/derived
git worktree add /tmp/oc-eval cf7fa301f6d99c08e9f29b04ea6979391a98411b
python3 /tmp/oc-eval/tools/soak/soak_verdict.py /tmp/g1        # compare /tmp/g1/derived with original/g1/derived
G=evidence/soak-g1-graded-48h/original/g1
python3 tools/eval/mech_e.py --flog $G/raw/flog/0001-ino268897 --stdout $G/raw/supervisor.stdout \
  --injections $G/raw/injections.jsonl --monitor $G/raw/monitor.jsonl --origin LIVE --out-json m.json --out-text m.txt
python3 tools/eval/soak_plots.py $G out/
```

## Notes for readers

- **No edits.** Nothing under `original/` may be edited, re-wrapped, renamed or re-compressed. All interpretation lives in `analysis/` and `EVALUATION.md` §6.
- **The store was empty.** `STORE_RECOVER` at both hub starts and `STORE_CLOSE` at the end report 0 records, because the fixed-target workload runs no diagnostic captures. "Storage finalization: PASS" therefore means a clean open, recovery and close of an empty store. It is not evidence of record durability.
- **Physical UI.** The evidence is software-side: `UI_DEVICES … activate_rc=0 unblank_rc=0` and `UI_START mode=pitft` for each hub instance (stdout lines 3–4 and 26431–26432), and 0 `UI_FAIL`. No photo or button-press log of the screen after the hub restart exists in this run.
- **The 1 h LIVE rehearsal was not run**; a 12-minute LIVE runner smoke (`s1`) ran instead (an approved deviation, IMPLEMENTATION_NOTES §39.4). The smoke's original verdict, REHEARSAL-FAIL, came from an evaluator ordering defect fixed in `cf7fa30` (EVALUATION.md §6.6). The raw `s1` files are still on the Pi.
