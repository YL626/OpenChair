#!/usr/bin/env python3
"""Offline soak verdict (S10.4, #43): checks a run directory, writes RUN/derived.

  soak_verdict.py RUN          (also: make soakcheck RUN=...)

Reads only RUN/meta, RUN/raw, RUN/app-log and RUN/SHA256SUMS; writes
RUN/derived/summary.json, summary.txt and VERDICT. Raw evidence is never
modified. Every check has a class:

  course       CS370 Section 3.4 / 12 requirements
  project      our additional acceptance criteria (identified LIVE build,
               every planned fault recovered, no unexplained restarts, ...)
  performance  DESIGN.md targets and warnings; never change the verdict

and a status PASS, FAIL, INCOMPLETE (evidence missing or not continuous),
REVIEW (needs a human decision) or WARN (performance only). A verdict is the
worst of its checks: FAIL > INCOMPLETE > REVIEW > PASS. Missing observations
are never assumed healthy: coverage is checked from STARTUP_COMPLETE to
SUPERVISOR_STOPPING, including both ends. A run that is not graded (a
rehearsal, or not LIVE input) is reported as REHEARSAL-<verdict> and can
never be a graded PASS.

Exit status: 0 PASS (graded or rehearsal), 1 FAIL, 2 INCOMPLETE, 3 REVIEW.
"""
from __future__ import annotations

import hashlib
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "eval"))
import mech_e  # noqa: E402
import ocsoak  # noqa: E402
import oclog  # noqa: E402
import ocmon  # noqa: E402

H_NS = 3600 * 10**9
MIN_NS = 60 * 10**9
COURSE_HB_MAX_NS = H_NS             # "heartbeats at least hourly"
MON_END_MAX_NS = 15 * MIN_NS        # monitor coverage at both ends
MON_GAP_WARN_NS = 5 * MIN_NS
MON_GAP_MAX_NS = H_NS
CLOCK_XCHECK_NS = 5 * 10**9
COMPONENTS = ("hub", "light", "distance")
RANK = {"PASS": 0, "WARN": 0, "REVIEW": 1, "INCOMPLETE": 2, "FAIL": 3}
EXIT = {"PASS": 0, "FAIL": 1, "INCOMPLETE": 2, "REVIEW": 3}
# DESIGN.md section 6 [TARGET]s (performance class only)
RSS_LIMIT_KIB = {"light": 8 * 1024, "distance": 8 * 1024, "hub": 32 * 1024}
RSS_GROWTH_KIB_PER_24H = 1024
CPU_LIMIT_PCT = {"light": 3.0, "distance": 3.0, "hub": 10.0}


class Checks:
    def __init__(self):
        self.rows: list[dict] = []

    def add(self, cid: str, cls: str, status: str, detail) -> None:
        self.rows.append({"id": cid, "class": cls, "status": status, "detail": detail})

    def verdict(self, cls: str) -> str:
        worst = "PASS"
        for r in self.rows:
            if r["class"] == cls and RANK[r["status"]] > RANK[worst]:
                worst = r["status"]
        return worst


def worst(*vs: str) -> str:
    return max(vs, key=lambda v: RANK[v])


def read_jsonl(path: str) -> tuple[list[dict], int] | None:
    if not os.path.exists(path):
        return None
    with open(path) as f:
        return oclog.read_jsonl(f)


def verify_sums(run: str) -> tuple[str, dict]:
    path = os.path.join(run, "SHA256SUMS")
    if not os.path.exists(path):
        return "INCOMPLETE", {"reason": "SHA256SUMS missing (run not finalized)"}
    bad, missing, listed = [], [], set()
    with open(path) as f:
        for line in f:
            digest, _, rel = line.rstrip("\n").partition("  ")
            listed.add(rel)
            p = os.path.join(run, rel)
            if not os.path.exists(p):
                missing.append(rel)
                continue
            h = hashlib.sha256()
            with open(p, "rb") as g:
                for chunk in iter(lambda: g.read(1 << 16), b""):
                    h.update(chunk)
            if h.hexdigest() != digest:
                bad.append(rel)
    unlisted = []
    for top in ("meta", "raw", "app-log"):
        for root, _d, files in os.walk(os.path.join(run, top)):
            for name in files:
                rel = os.path.relpath(os.path.join(root, name), run)
                if rel not in listed:
                    unlisted.append(rel)
    if bad or missing:
        return "FAIL", {"altered": bad, "missing": missing, "unlisted": unlisted}
    if unlisted:
        return "REVIEW", {"unlisted": unlisted}
    return "PASS", {"files": len(listed)}


def flog_lines(run: str) -> list[str]:
    lines = []
    for d in (os.path.join(run, "raw", "flog"), os.path.join(run, "app-log")):
        if os.path.isdir(d):
            for name in sorted(os.listdir(d)):
                with open(os.path.join(d, name), errors="replace") as f:
                    lines.extend(f.readlines())
    return lines


def first(events, ev, pred=lambda e: True):
    return next((e for e in events if e.ev == ev and pred(e)), None)


def coverage(times: list[int], start: int, stop: int, end_max: int, gap_max: int) -> dict:
    """Coverage of [start, stop] by observation times (missing = not covered)."""
    ts = sorted(t for t in times if start <= t <= stop)
    if not ts:
        return {"n": 0, "ok": False, "lead_s": None, "tail_s": None, "max_gap_s": None, "gaps_over": []}
    gaps = [(b - a, a, b) for a, b in zip(ts, ts[1:])]
    lead, tail = ts[0] - start, stop - ts[-1]
    over = [[round((a - start) / 1e9, 1), round(g / 1e9, 1)] for g, a, _b in gaps if g > gap_max]
    mg = max((g for g, _a, _b in gaps), default=0)
    return {"n": len(ts), "lead_s": round(lead / 1e9, 1), "tail_s": round(tail / 1e9, 1),
            "max_gap_s": round(mg / 1e9, 1), "gaps_over": over,
            "ok": lead <= end_max and tail <= end_max and mg <= gap_max}


def fault_trials(meta, inj_recs, events, start, stop):
    """Per planned fault: outcome from the injection records and mech_e trial analysis.

    Stage 2B: recovery is judged against the run's declared workload (ocsoak.WORKLOADS;
    a run without one is held to fixed-target, the strongest). Every fault needs
    HARDWARE/SERVICE recovery (SYSTEM_STATE service=ok after the replacement's data reached
    the hub) AND VALID-MEASUREMENT recovery (SENSOR_VALID) of every reader the workload
    guarantees a valid measurement for. restored = a later SYSTEM_STATE showing every
    readiness token of the workload on one line. The row says which recovery was shown."""
    wl = ocsoak.workload_of(meta)
    injections = [r for r in inj_recs if r.get("type") == "injection"]
    out = []
    for fid, comp, kind, _off in meta.get("schedule", []):
        attempts = [r for r in inj_recs if r.get("type") == "ATTEMPT" and r.get("id") == fid]
        mine = [r for r in injections if r.get("id") == fid]
        row = {"id": fid, "comp": comp, "kind": kind, "attempts": len(attempts), "injections": len(mine),
               "postponed": any(r.get("type") == "POSTPONED" and r.get("id") == fid for r in inj_recs),
               "skipped": any(r.get("type") == "SKIPPED" and r.get("id") == fid for r in inj_recs)}
        if len(mine) > 1 or len(attempts) > 1:
            row["outcome"] = "DUPLICATE"
        elif not attempts:
            row["outcome"] = "SKIPPED" if row["skipped"] else "NOT_ATTEMPTED"
        elif not mine:
            row["outcome"] = "UNKNOWN"              # attempt recorded, outcome never written
        elif not mine[0].get("ok"):
            row["outcome"] = "INJECTION_FAILED"
            row["error"] = mine[0].get("error")
        else:
            rec = mine[0]
            nxt = min((r["mono_ns"] for r in injections if r["mono_ns"] > rec["mono_ns"]), default=stop)
            t = mech_e.analyze_trial(rec, events, nxt, expect_valid=wl["expect_valid"], require_service=True)
            row["trial"] = t
            row["outcome"] = t["status"]
            row["recovery_required"] = t.get("recovery_required")
            row["recovery_level"] = t.get("recovery_level")
            t0 = rec["mono_ns"]
            rec_ns = t0 + int(t["recovered_ms"] * 1e6) if "recovered_ms" in t else None
            deg = first(events, "DEGRADED", lambda e: e.comp == comp and e.mono_ns and e.mono_ns >= t0
                        and (rec_ns is None or e.mono_ns <= rec_ns))
            row["degraded_visible"] = deg is not None
            row["restored"] = rec_ns is not None and first(
                events, "SYSTEM_STATE", lambda e: e.mono_ns and e.mono_ns >= rec_ns
                and ocsoak.state_has(e.msg, wl["ready"])) is not None
            if comp == "hub" and meta.get("store_dir"):
                row["store_recovered"] = rec_ns is not None and first(
                    events, "STORE_RECOVER", lambda e: e.mono_ns and e.mono_ns >= t0) is not None
        out.append(row)
    return out


def physical_ui(meta, events, raw) -> tuple[str, dict]:
    """Stage 2C: the graded run uses the integrated physical UI, EVIDENCED, not just configured.
    PASS: meta.ui is a physical mode, every hub instance seen in the fallback log logged
    UI_START with a physical mode on raw/supervisor.stdout, and no UI_FAIL appears. FAIL:
    a non-physical UI was configured (cli/cli3 or none, without an approved headless deviation),
    a UI_START names another mode, or any UI_FAIL (the UI went headless during the run).
    INCOMPLETE: fewer physical UI_START lines than hub instances (missing evidence). An approved
    headless deviation is reported as such (PASS with the note), never as a physical UI."""
    ui = meta.get("ui")
    if ui not in ocsoak.PHYSICAL_UI_MODES:
        if meta.get("headless_approved"):
            return "PASS", {"ui": ui, "note": "approved headless deviation (documented); NOT the physical UI"}
        return "FAIL", {"ui": ui, "note": "the configured UI is not the physical PiTFT UI"}
    starts, other, fails = 0, [], []
    path = os.path.join(raw, "supervisor.stdout")
    if os.path.exists(path):
        with open(path, errors="replace") as f:
            for line in f:
                t = oclog.parse_tagged(line)
                if t is None:
                    continue
                if t[0] == "UI_START":
                    if t[1].get("mode") in ocsoak.PHYSICAL_UI_MODES:
                        starts += 1
                    else:
                        other.append(t[1].get("mode"))
                elif t[0] == "UI_FAIL":
                    fails.append(line.strip()[:200])
    hubs = sorted({e.inst for e in events if e.comp == "hub" and e.inst is not None})
    d = {"ui": ui, "ui_starts": starts, "hub_instances": len(hubs), "other_modes": other, "ui_fail": fails[:5]}
    if other or fails:
        return "FAIL", d
    if starts == 0 or starts < len(hubs):
        return "INCOMPLETE", d
    return "PASS", d


def storage_finalization(meta, events, raw) -> tuple[str, dict]:
    """Stage 2B (notes 37.11, Kacper's PR #61 review item 4). The run's persistent store must
    be finalized and that must be EVIDENCED, never inferred from an exit status (the hub exits
    0 after a failed close). Two independent pieces of evidence, both required:
      summary  the supervisor's STORAGE_FINAL: status=closed (or open) with final_heartbeat=1,
               i.e. the current hub's final STOPPING heartbeat claimed neither a failure nor
               (for closed) an open store. A health summary, not proof of a durable close.
      direct   the hub's own STORE_CLOSE rc=0 on its stdout (raw/supervisor.stdout), from the
               SAME hub instance as STORAGE_FINAL (inst=; a killed hub writes none, and a close
               by an earlier instance, or one without inst=, is not evidence for the final one).
    FAIL: status=failed, storage=failed, any STORE_FAIL in the run, a non-zero rc on ANY
    STORE_CLOSE line (an earlier instance's failed close is not masked by a later clean one),
    or n/a although the run configured a store. INCOMPLETE (missing or unconfirmed evidence;
    never a pass): no STORAGE_FINAL, status=unconfirmed or final_heartbeat=0, or no STORE_CLOSE
    rc=0 from the final hub instance. Results refused at the evidence cap (diag_quota) are
    reported in the detail; capacity exhaustion is not a storage failure (notes 37.2)."""
    fin = [e for e in events if e.ev == "STORAGE_FINAL"]
    fails = [e.seq for e in events if e.ev == "STORE_FAIL"]
    closes = []
    path = os.path.join(raw, "supervisor.stdout")
    if os.path.exists(path):
        with open(path, errors="replace") as f:
            for line in f:
                t = oclog.parse_tagged(line)
                if t is not None and t[0] == "STORE_CLOSE":
                    closes.append(t[1])
    final_inst = str(fin[-1].inst) if fin and fin[-1].inst is not None else None
    own = [c for c in closes if final_inst is not None and c.get("inst") == final_inst]
    quota = 0
    for c in closes:
        try:
            quota += int(c.get("diag_quota", "0"))
        except ValueError:
            pass
    d = {"storage_final": fin[-1].msg if fin else None, "store_fail_events": fails[:20],
         "store_close": own[-1] if own else None, "store_close_lines": len(closes),
         "store_close_final_inst": final_inst, "diag_quota": quota,
         "store_configured": bool(meta.get("store_dir")),
         "note": "exit status 0 is not storage finalization; summary and direct close evidence "
                 "(from the same hub instance) are both required"}
    kv = fin[-1].kv if fin else {}
    status, stg, fhb = kv.get("status"), kv.get("storage"), kv.get("final_heartbeat")
    last_rc = own[-1].get("rc") if own else None
    if len(fin) > 1:
        return "FAIL", dict(d, reason="more than one STORAGE_FINAL")
    if fails or status == "failed" or stg == "failed" or any(c.get("rc") != "0" for c in closes):
        return "FAIL", dict(d, reason="storage failure or failed close")
    if status == "n/a":
        return ("FAIL" if d["store_configured"] else "PASS"), dict(d, reason="no store reported")
    if not fin or status not in ("closed", "open") or fhb != "1":
        return "INCOMPLETE", dict(d, reason="final storage status missing or unconfirmed")
    if last_rc != "0":
        return "INCOMPLETE", dict(d, reason="no direct STORE_CLOSE rc=0 from the final hub instance")
    return "PASS", dict(d, reason="confirmed: final heartbeat and STORE_CLOSE rc=0")


def fault_ok(row) -> bool:
    return (row["outcome"] == "RECOVERED" and row.get("degraded_visible") and row.get("restored")
            and row.get("store_recovered", True))


def evaluate(run: str) -> dict:
    ck = Checks()
    meta_path = os.path.join(run, "meta", "run.json")
    if not os.path.exists(meta_path):
        ck.add("evidence_integrity", "course", "INCOMPLETE", "meta/run.json missing")
        return finish(run, ck, {}, {})
    with open(meta_path) as f:
        meta = json.load(f)
    graded = bool(meta.get("graded")) and meta.get("input") == "live"
    facts = {"run_id": meta.get("run_id"), "mode": meta.get("mode"), "input": meta.get("input"),
             "graded": graded}

    # ---- evidence integrity (course 12: raw, unedited)
    st, d = verify_sums(run)
    raw = os.path.join(run, "raw")
    needed = ["runner.jsonl", "injections.jsonl", "monitor.jsonl", "supervisor.stdout", "supervisor.stderr"]
    absent = [n for n in needed if not os.path.exists(os.path.join(raw, n))]
    runner = (read_jsonl(os.path.join(raw, "runner.jsonl")) or ([], 0))[0]
    inj = (read_jsonl(os.path.join(raw, "injections.jsonl")) or ([], 0))[0]
    mon, mon_bad = read_jsonl(os.path.join(raw, "monitor.jsonl")) or ([], 0)
    foreign = [r.get("type") for r in runner if r.get("run_id") not in (None, meta.get("run_id"))] + \
              [r.get("gen") for r in mon if r.get("type") == "header" and r.get("run_id") != meta.get("run_id")]
    if absent:
        st = worst(st, "INCOMPLETE")
    if foreign:
        st = worst(st, "FAIL")
    ck.add("evidence_integrity", "course", st, {"sha256sums": d, "absent": absent, "foreign_run_id": foreign,
                                                "monitor_unparseable": mon_bad})

    # ---- fallback log
    events, frep = oclog.read_flog(flog_lines(run))
    launch = next((r for r in runner if r.get("type") == "LAUNCH"), None)
    sup_pid = launch["pid"] if launch else None
    sstart = first(events, "SUPERVISOR_START", lambda e: e.pid == sup_pid)
    sc = first(events, "STARTUP_COMPLETE", lambda e: e.pid == sup_pid)
    stopping = first(events, "SUPERVISOR_STOPPING")
    sstop = first(events, "SUPERVISOR_STOP")
    start = sc.mono_ns if sc else None
    stop = stopping.mono_ns if stopping else None
    facts.update(flog={k: frep.as_dict()[k] for k in ("events", "duplicates", "malformed", "no_mono",
                                                      "sessions", "seq_gaps", "missing_prefix", "conflicts")})

    # ---- timestamped startup
    if sstart and sc and sc.mono_ns and sstart.raw.split(" wall=")[1][:1] != "-":
        ck.add("timestamped_startup", "course", "PASS",
               {"supervisor_start": sstart.raw.split(" ev=")[0], "startup_complete": sc.raw.split(" ev=")[0]})
    else:
        ck.add("timestamped_startup", "course", "INCOMPLETE" if launch else "FAIL",
               "SUPERVISOR_START / STARTUP_COMPLETE of the launched supervisor not found with mono and wall")

    # ---- continuity and duration
    boots = {meta.get("boot_id")} | {r.get("boot_id") for r in runner if r.get("boot_id")} | \
            {r.get("boot_id") for r in mon if r.get("type") == "header"}
    disc = [r for r in runner if r.get("type") == "DISCONTINUITY"]
    cont = {"boot_ids": sorted(b for b in boots if b), "sessions": frep.sessions, "discontinuities": disc,
            "seq_gaps": frep.seq_gaps, "missing_prefix": frep.missing_prefix, "conflicts": frep.conflicts,
            "malformed": frep.malformed}
    unexpected_exit = next((r for r in runner if r.get("type") == "SUPERVISOR_EXIT")
                           , None) if not any(r.get("type") == "STOP" for r in runner) else None
    if len(cont["boot_ids"]) > 1 or len(frep.sessions) > 1 or disc or frep.conflicts:
        cst = "FAIL"
    elif frep.seq_gaps or frep.missing_prefix or frep.malformed or start is None:
        cst = "INCOMPLETE"
    elif stop is None:
        cst = "FAIL" if unexpected_exit else "INCOMPLETE"
    else:
        cst = "PASS"
    dur_ns = (stop - start) if (start and stop) else None
    need_ns = int(meta.get("min_duration_s", 48 * 3600) * 1e9)
    cont["duration_s"] = None if dur_ns is None else round(dur_ns / 1e9, 3)
    cont["required_s"] = need_ns / 1e9
    if cst == "PASS" and dur_ns < need_ns:
        cst = "FAIL"
    stop_rec = next((r for r in runner if r.get("type") == "STOP"), None)
    if cst == "PASS" and stop_rec:
        cont["runner_stop_vs_flog_s"] = round((stop - stop_rec["mono_ns"]) / 1e9, 3)
        if not 0 <= stop - stop_rec["mono_ns"] <= CLOCK_XCHECK_NS:
            cst = "REVIEW"                          # the runner's clock and the log disagree
    if unexpected_exit:
        cont["unexpected_supervisor_exit"] = unexpected_exit
    ck.add("continuous_duration", "course", cst, cont)

    # ---- heartbeats, liveness, RSS, cumulative counts (HB_SUMMARY from the supervisor itself)
    hb = [e for e in events if e.ev == "HB_SUMMARY"]
    if start and stop:
        per = {c: coverage([e.mono_ns for e in hb if e.comp == c and e.mono_ns], start, stop,
                           COURSE_HB_MAX_NS, COURSE_HB_MAX_NS) for c in COMPONENTS}
        ck.add("hourly_heartbeats", "course", "PASS" if all(v["ok"] for v in per.values()) else "FAIL", per)
        missing_fields = [e.seq for e in hb if not {"state", "rss_kib", "c0", "c4", "age_ms"} <= e.kv.keys()]
        ck.add("process_liveness", "course", "PASS" if not missing_fields and all(per[c]["n"] for c in COMPONENTS)
               else "FAIL", {"hb_without_fields": missing_fields[:20],
                             "states": sorted({e.kv.get("state") for e in hb})})
        rss_bad = [e.seq for e in hb if not e.kv.get("rss_kib", "0").isdigit() or int(e.kv["rss_kib"]) <= 0]
        sup_mon = [r["mono_ns"] for r in mon if r.get("type") == "proc" and r.get("pid") == sup_pid]
        smc = coverage(sup_mon, start, stop, MON_END_MAX_NS, MON_GAP_MAX_NS)
        ck.add("resident_memory", "course",
               "FAIL" if rss_bad else ("PASS" if smc["n"] and smc["lead_s"] * 1e9 <= MON_END_MAX_NS
                                        and smc["tail_s"] * 1e9 <= MON_END_MAX_NS else "INCOMPLETE"),
               {"children_from_hb_summary": "rss_kib in every HB_SUMMARY" if not rss_bad else rss_bad[:20],
                "supervisor_from_monitor": {k: smc[k] for k in ("n", "lead_s", "tail_s")}})
        regress = []
        last: dict = {}
        for e in hb:
            key = (e.comp, e.inst)
            # cumulative within an instance (include/oc_ctl_msg.h); the hub's c4 is status bits, not a count
            vals = [int(e.kv.get(f"c{i}", "-1")) for i in range(4 if e.comp == "hub" else 5)]
            if key in last and any(v < p for v, p in zip(vals, last[key])):
                regress.append([e.comp, e.inst, e.seq])
            last[key] = vals
        counters = first(events, "SUPERVISOR_COUNTERS")
        ck.add("cumulative_counts", "course", "PASS" if hb and not regress and counters else "FAIL",
               {"regressions": regress, "supervisor_counters": counters.msg if counters else None})
    else:
        for cid in ("hourly_heartbeats", "process_liveness", "resident_memory", "cumulative_counts"):
            ck.add(cid, "course", "INCOMPLETE", "no STARTUP_COMPLETE..SUPERVISOR_STOPPING interval")

    # ---- injected faults: detection, degradation, service and (per workload) valid-measurement recovery
    rows = fault_trials(meta, inj, events, start or 0, stop or (1 << 62)) if events else []
    ok_rows = [r for r in rows if fault_ok(r)]
    ck.add("injected_fault_recovered", "course", "PASS" if ok_rows else ("INCOMPLETE" if not events else "FAIL"),
           {"recovered_with_degradation_and_restoration": [r["id"] for r in ok_rows]})

    # ---- orderly end
    exit_rec = next((r for r in runner if r.get("type") == "SUPERVISOR_EXIT"), None)
    forced = first(events, "SHUTDOWN_FORCED")
    end = {"stopping": stopping.msg if stopping else None, "stop": sstop.msg if sstop else None,
           "forced": forced is not None, "exit": exit_rec, "last_event": events[-1].ev if events else None}
    clean = sstop is not None and all(t in f" {sstop.msg} " for t in (" exit=0 ", " shutdown=clean ", " failed=0 "))
    if forced or (sstop is not None and not clean) or (exit_rec and exit_rec.get("source") == "waitpid"
                                                       and exit_rec.get("returncode") != 0):
        est = "FAIL"
    elif sstop is None or not stopping or end["last_event"] != "LOG_CLOSE" or exit_rec is None \
            or exit_rec.get("source") != "waitpid":
        est = "INCOMPLETE"                          # e.g. exit status unavailable after a resume
    else:
        est = "PASS"
    ck.add("orderly_end", "course", est, end)

    # ---- project criteria
    bp = meta.get("build_problems") or []
    fin = next((r for r in runner if r.get("type") == "FINALIZED"), None)
    sha_end_ok = fin is not None and fin.get("binary_sha256_end") == meta.get("exe_sha256")
    origin_live = sc is not None and sc.origin == "LIVE"
    ui_ok = meta.get("ui") in ocsoak.PHYSICAL_UI_MODES or bool(meta.get("headless_approved"))
    pc = {"mode": meta.get("mode"), "input": meta.get("input"), "startup_origin": sc.origin if sc else None,
          "workload": meta.get("workload"),
          "build_problems": bp, "binary_unchanged": sha_end_ok, "ui": meta.get("ui"),
          "headless_approved": meta.get("headless_approved")}
    if not graded:
        ck.add("graded_configuration", "project", "PASS" if not bp and sha_end_ok else "REVIEW",
               dict(pc, note="not a graded run (rehearsal or not LIVE): REHEARSAL verdict only"))
    else:
        ck.add("graded_configuration", "project",
               "PASS" if (not bp and sha_end_ok and origin_live and ui_ok
                          and meta.get("workload") == ocsoak.GRADED_WORKLOAD) else "FAIL", pc)
    pust, pud = physical_ui(meta, events, raw)
    if not graded and pust != "PASS":
        pust = "REVIEW"                             # rehearsals report it; only a graded run requires it
    ck.add("physical_ui", "project", pust, pud)
    sfst, sfd = storage_finalization(meta, events, raw)
    ck.add("storage_finalization", "project", sfst, sfd)
    bad_faults = [r for r in rows if not fault_ok(r)]
    unknown = [r["id"] for r in rows if r["outcome"] == "UNKNOWN"]
    fst = "PASS" if rows and not bad_faults else ("INCOMPLETE" if unknown and len(unknown) == len(bad_faults)
                                                   else "FAIL")
    ck.add("all_planned_faults", "project", fst,
           [{k: v for k, v in r.items() if k != "trial"} | ({"trial_status": r["trial"]["status"],
                                                            "reasons": r["trial"]["reasons"],
                                                            "detect_ms": r["trial"].get("detect_ms"),
                                                            "valid_ms": r["trial"].get("valid_ms"),
                                                            "service_ms": r["trial"].get("service_ms"),
                                                            "missing": r["trial"].get("missing")}
                                                           if "trial" in r else {}) for r in rows])
    expected_spawns = {(r["comp"], r["trial"].get("new_inst")) for r in rows if "trial" in r}
    spawns = [(e.comp, e.inst, e.seq) for e in events
              if e.ev == "SPAWN" and start and e.mono_ns and e.mono_ns > start and (stop is None or e.mono_ns < stop)]
    unexpected = [s for s in spawns if (s[0], s[1]) not in expected_spawns]
    exhausted = [e.comp for e in events if e.ev == "RESTART_EXHAUSTED"]
    ck.add("no_unexplained_restarts", "project", "FAIL" if exhausted else ("REVIEW" if unexpected else "PASS"),
           {"unexpected_spawns": unexpected, "restart_exhausted": exhausted})
    mon_hdr = [r for r in mon if r.get("type") == "header"]
    if start and stop:
        mc = coverage(sup_mon, start, stop, MON_END_MAX_NS, MON_GAP_WARN_NS)
        big = [g for g in mc["gaps_over"] if g[1] * 1e9 > MON_GAP_MAX_NS]
        mst = "INCOMPLETE" if (big or not mc["n"] or mc["lead_s"] * 1e9 > MON_END_MAX_NS
                               or mc["tail_s"] * 1e9 > MON_END_MAX_NS) else "PASS"
        ck.add("monitor_coverage", "project", mst, dict(mc, generations=len(mon_hdr)))
    else:
        ck.add("monitor_coverage", "project", "INCOMPLETE", "no run interval")
    attaches = [r for r in runner if r.get("type") == "ATTACH"]
    guard = [r for r in runner if r.get("type") == "STOP" and r.get("reason") == "DISK_GUARD"]
    unknown_out = [r for r in runner if r.get("type") == "FAULT_OUTCOME_UNKNOWN"]
    collect_err = [r for r in runner if r.get("type") == "COLLECT_ERROR"]
    op_stop = [r for r in runner if r.get("type") == "OPERATOR_STOP"]
    run_err = [r for r in runner if r.get("type") == "RUNNER_ERROR"]
    rst = "FAIL" if guard else ("INCOMPLETE" if collect_err or unknown_out else
                                ("REVIEW" if attaches or op_stop or run_err else "PASS"))
    ck.add("runner_continuity_and_disk", "project", rst,
           {"resumes": attaches, "disk_guard": guard, "collect_errors": collect_err[:20],
            "operator_stops": op_stop, "runner_errors": run_err[:20], "runner_error_count": len(run_err),
            "disk_records": [r for r in runner if r.get("type") in ("DISK", "DISK_REFUSED")][-5:]})

    # ---- performance targets and warnings (never change the verdict)
    if mon and start and stop:
        hdr = mon_hdr[0] if mon_hdr else {}
        res = ocmon.summarize([r for r in mon if r.get("type") == "proc"], hdr.get("clk_tck", ocmon.CLK_TCK),
                              sup_pid, (start, stop))
        warn = []
        for role, lim in RSS_LIMIT_KIB.items():
            r = res.get("roles", {}).get(role)
            if r and r.get("rss_kib_max") and r["rss_kib_max"] > lim:
                warn.append(f"{role} rss {r['rss_kib_max']} KiB > {lim}")
            if r and r.get("cpu_pct_max") is not None and r["cpu_pct_max"] > CPU_LIMIT_PCT[role]:
                warn.append(f"{role} cpu max {r['cpu_pct_max']:.2f}% > {CPU_LIMIT_PCT[role]}% (per sample)")
        sup = res.get("supervisor", {})
        if sup.get("fd_growth"):
            warn.append(f"supervisor fd growth {sup['fd_growth']}")
        if sup.get("rss_growth_kib") and dur_ns and sup["rss_growth_kib"] * 86400e9 / dur_ns > RSS_GROWTH_KIB_PER_24H:
            warn.append(f"supervisor rss growth {sup['rss_growth_kib']} KiB over the run")
        ck.add("resources", "performance", "WARN" if warn else "PASS", {"warnings": warn, "summary": res})
    hb_ms = meta.get("hb_log_ms", 60000)
    if start and stop:
        slow = {c: coverage([e.mono_ns for e in hb if e.comp == c and e.mono_ns], start, stop, 2 * hb_ms * 10**6,
                            2 * hb_ms * 10**6)["gaps_over"] for c in COMPONENTS}
        ck.add("heartbeat_regularity", "performance", "WARN" if any(slow.values()) else "PASS",
               {"gaps_over_2x_interval": slow, "interval_ms": hb_ms})
    used = [r for r in runner if r.get("type") in ("DISK", "DISK_FINAL") and "used" in r]
    if len(used) >= 2 and used[-1]["mono_ns"] > used[0]["mono_ns"]:
        # run directory + store growth; the --expected-bytes-per-hour input of the next (graded) plan
        facts["evidence_bytes_per_hour"] = round((used[-1]["used"] - used[0]["used"]) * 3600e9 /
                                                 (used[-1]["mono_ns"] - used[0]["mono_ns"]), 1)
        facts["evidence_bytes_total"] = used[-1]["used"]
    uif = 0
    for n in ("supervisor.stdout", "supervisor.stderr"):
        p = os.path.join(raw, n)
        if os.path.exists(p):
            with open(p, errors="replace") as f:
                uif += sum(1 for ln in f if "UI_FAIL" in ln)
    facts["ui_fail_lines"] = uif + sum(1 for e in events if "UI_FAIL" in e.ev)
    return finish(run, ck, facts, meta)


def finish(run: str, ck: Checks, facts: dict, meta: dict) -> dict:
    course, project = ck.verdict("course"), ck.verdict("project")
    overall = worst(course, project)
    graded = facts.get("graded", False)
    label = overall if graded else f"REHEARSAL-{overall}"
    res = {"verdict": label, "graded": graded, "course_requirements": course, "project_acceptance": project,
           "evidence_class": ("LIVE" if meta.get("input") == "live" else "SIMULATED") + (
               "" if graded else " rehearsal: never graded soak evidence"),
           "facts": facts, "checks": ck.rows}
    return res


def render(res: dict) -> str:
    L = [f"OpenChair soak verdict: {res['verdict']}",
         f"  course requirements (CS370 3.4/12): {res['course_requirements']}",
         f"  project acceptance:                 {res['project_acceptance']}",
         f"  evidence class: {res['evidence_class']}", ""]
    for cls in ("course", "project", "performance"):
        L.append(f"[{cls}]")
        for r in res["checks"]:
            if r["class"] == cls:
                L.append(f"  {r['status']:10s} {r['id']}")
                d = json.dumps(r["detail"], default=str)
                L.append(f"             {d[:600]}{'...' if len(d) > 600 else ''}")
        L.append("")
    f = res["facts"]
    L.append("facts: " + json.dumps({k: v for k, v in f.items() if k != "flog"}, default=str))
    return "\n".join(L) + "\n"


def main(argv=None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) != 1:
        print("usage: soak_verdict.py RUN", file=sys.stderr)
        return 64
    run = os.path.abspath(argv[0])
    res = evaluate(run)
    der = os.path.join(run, "derived")
    os.makedirs(der, exist_ok=True)
    with open(os.path.join(der, "summary.json"), "w") as f:
        json.dump(res, f, indent=1, default=str)
    text = render(res)
    with open(os.path.join(der, "summary.txt"), "w") as f:
        f.write(text)
    with open(os.path.join(der, "VERDICT"), "w") as f:
        f.write(res["verdict"] + "\n")
    sys.stdout.write(text)
    return EXIT[res["verdict"].removeprefix("REHEARSAL-")]


if __name__ == "__main__":
    sys.exit(main())
