#!/usr/bin/env python3
"""Mechanism E analysis: fault detection, recovery, latency, loss, resources (S10.3, #39).

Reads raw artifacts and writes a separate summary; raw files are never
modified.

  --flog FILE...      fallback log file(s) (OCFL1; rotated files may be given too)
  --stdout FILE       supervisor stdout (hub SRC / SAMPLAT / SAMPLATB / SUMMARY lines)
  --injections FILE   ocinject records (JSON lines)
  --monitor FILE      ocmon records (JSON lines)

Per injection the trial timeline is taken from the fallback log, matched by
component and the target's instance (cross-checked against the PID of that
instance's SPAWN line):

  detect        first supervisor reaction to the failed instance. crash:
                CONTROL_EOF / CHILD_EXIT / RECOVERY_STATE reason CRASH or
                CONTROL_EOF; hang: RECOVERY_STATE reason HANG / NO_HEARTBEAT
                or CHILD_KILLED reason HANG / NO_HEARTBEAT.
  spawn         SPAWN of the replacement instance (process started; NOT recovery)
  ready         CHILD_READY of the replacement
  first_sample  PIPELINE_UP: the hub received the replacement's first sample
                (hub fault: the first PIPELINE_UP of either reader after the
                replacement hub's SPAWN)
  valid         SENSOR_VALID: the hub accepted an OK sample from the
                replacement (hub fault: BOTH readers SENSOR_VALID after the
                replacement hub's SPAWN). VALID-MEASUREMENT recovery.
  service       (Stage 2B) the first SYSTEM_STATE with service=ok after the
                replacement's first sample (hub fault: after BOTH readers'
                PIPELINE_UP): every process ready, both pipelines up, both
                readers' HARDWARE healthy on current-instance evidence,
                storage ok/n/a. HARDWARE/SERVICE recovery; it says nothing
                about measurement validity (no distance target is healthy).

Default (controlled Mechanism E experiments, unchanged): only `valid` counts
as recovery (expect_valid = both readers, require_service = False). The soak
verdict passes require_service=True and the readers whose valid measurement
the workload guarantees (expect_valid); a trial is then RECOVERED only with
service recovery AND valid recovery of every expected reader. Each trial
records recovery_level ("valid", "service" or "valid+service"), so the two
kinds of recovery are never confused in the evidence.

A trial is RECOVERED, NOT_DETECTED, NOT_RECOVERED (with the last stage
reached), INCONSISTENT (with reasons) or INJECTION_FAILED. Nothing missing is
filled in or guessed; incomplete trials are excluded from distributions and
counted.
"""
from __future__ import annotations

import argparse
import json
import platform
import sys
from collections import defaultdict

import oclog
import ocmon

READERS = ("light", "distance")
CRASH_DETECT_REASONS = {"CRASH", "CONTROL_EOF"}
HANG_REASONS = {"HANG", "NO_HEARTBEAT"}

# DESIGN.md section 6 targets ([TARGET]; host results are not Pi evidence)
TARGETS = {
    "crash_detect_p99_ms": 100.0,
    "crash_first_valid_p95_ms": 5000.0,
    "hang_detect_max_ms": 3500.0,
    "latency_idle_p99_us": 5000,
    "latency_loaded_p99_us": 20000,
}


def _is_detect(e: oclog.FlogEvent, kind: str) -> bool:
    kv = e.kv
    if kind == "hang":
        return (e.ev == "RECOVERY_STATE" and kv.get("reason") in HANG_REASONS) or \
               (e.ev == "CHILD_KILLED" and kv.get("reason") in HANG_REASONS)
    return e.ev in ("CONTROL_EOF", "CHILD_EXIT") or \
        (e.ev == "RECOVERY_STATE" and kv.get("reason") in CRASH_DETECT_REASONS)


def _first(events, start_ns, end_ns, pred):
    for e in events:
        if e.mono_ns is None or e.mono_ns < start_ns:
            continue
        if end_ns is not None and e.mono_ns >= end_ns:
            break
        if pred(e):
            return e
    return None


def analyze_trial(inj: dict, events: list[oclog.FlogEvent], window_end_ns: int | None,
                  expect_valid: tuple = READERS, require_service: bool = False) -> dict:
    if not require_service and not expect_valid:
        raise ValueError("a trial needs valid-measurement or service recovery as its criterion")
    t = {"id": inj.get("id"), "kind": inj.get("kind"), "comp": inj.get("comp"), "pid": inj.get("pid"),
         "inst": inj.get("inst"), "origin": inj.get("origin"), "reasons": []}
    if not inj.get("ok"):
        t["status"] = "INJECTION_FAILED"
        t["reasons"].append(inj.get("error", "signal not delivered"))
        return t
    t0, comp, inst, kind = inj["mono_ns"], inj["comp"], inj["inst"], inj["kind"]
    timed = [e for e in events if e.mono_ns is not None]
    # identity: the injected PID must be the logged PID of that instance
    spawns = [e for e in events if e.ev == "SPAWN" and e.comp == comp and e.inst == inst]
    if not spawns:
        t["reasons"].append("target_instance_not_in_log")
    elif all(e.pid != inj["pid"] for e in spawns):
        t["reasons"].append("pid_mismatch")
    if any(e.ev == "CHILD_EXIT" and e.comp == comp and e.inst == inst and e.mono_ns is not None
           and e.mono_ns < t0 for e in events):
        t["reasons"].append("target_exited_before_injection")
    det = _first(timed, t0, window_end_ns, lambda e: e.comp == comp and e.inst == inst and _is_detect(e, kind))
    if kind == "hang":
        early_exit = _first(timed, t0, det.mono_ns if det else window_end_ns,
                            lambda e: e.ev == "CHILD_EXIT" and e.comp == comp and e.inst == inst)
        if early_exit is not None:
            t["reasons"].append("exited_before_hang_detection")
    stages = {}
    if det is not None:
        bo = _first(timed, det.mono_ns - 1, window_end_ns,
                    lambda e: e.ev == "RECOVERY_STATE" and e.comp == comp and e.inst == inst
                    and e.kv.get("to") == "BACKOFF")
        if bo is not None:
            # restart policy delay; repeated faults in one window are not independent trials
            for k, f in (("next_delay_ms", "policy_backoff_ms"), ("fails_in_window", "fails_in_window")):
                if bo.kv.get(k, "").isdigit():
                    t[f] = int(bo.kv[k])
        stages["detect"] = det
        t["detect_event"] = det.ev + (f"/{det.kv.get('reason')}" if det.kv.get("reason") else "")
        sp = _first(timed, det.mono_ns, window_end_ns,
                    lambda e: e.ev == "SPAWN" and e.comp == comp and e.inst is not None and e.inst != inst)
        if sp is not None:
            stages["spawn"] = sp
            t["new_inst"] = sp.inst
            rd = _first(timed, sp.mono_ns, window_end_ns,
                        lambda e: e.ev == "CHILD_READY" and e.comp == comp and e.inst == sp.inst)
            if rd is not None:
                stages["ready"] = rd
            if comp in READERS:
                fs = _first(timed, sp.mono_ns, window_end_ns,
                            lambda e: e.ev == "PIPELINE_UP" and e.comp == comp and e.inst == sp.inst)
                va = _first(timed, sp.mono_ns, window_end_ns,
                            lambda e: e.ev == "SENSOR_VALID" and e.comp == comp and e.inst == sp.inst) \
                    if comp in expect_valid else None
                pipes = fs
            else:
                fs = _first(timed, sp.mono_ns, window_end_ns,
                            lambda e: e.ev == "PIPELINE_UP" and e.comp in READERS)
                need = [r for r in READERS if r in expect_valid]
                per = [_first(timed, sp.mono_ns, window_end_ns,
                              lambda e, r=r: e.ev == "SENSOR_VALID" and e.comp == r) for r in need]
                va = max(per, key=lambda e: e.mono_ns) if need and all(per) else None
                both = [_first(timed, sp.mono_ns, window_end_ns,
                               lambda e, r=r: e.ev == "PIPELINE_UP" and e.comp == r) for r in READERS]
                pipes = max(both, key=lambda e: e.mono_ns) if all(both) else None
            if fs is not None:
                stages["first_sample"] = fs
            if va is not None:
                stages["valid"] = va
            if pipes is not None:
                # hardware/service readiness after the replacement's own data reached the hub
                sv = _first(timed, max(pipes.mono_ns, rd.mono_ns if rd is not None else 0), window_end_ns,
                            lambda e: e.ev == "SYSTEM_STATE" and e.kv.get("service") == "ok")
                if sv is not None:
                    stages["service"] = sv
    for name, e in stages.items():
        t[f"{name}_ms"] = (e.mono_ns - t0) / 1e6
    # Causal order only: detection, then the replacement's spawn, then each of its stages.
    # CHILD_READY (the replacement's own READY heartbeat) and SENSOR_VALID (the hub's
    # identity-checked event for that instance's first OK sample) travel on independent
    # control channels, so their relative order is NOT a protocol guarantee (2026-12-07
    # Pi runner smoke f1). Both remain required for recovery (see below).
    order = ["detect", "spawn", "ready", "valid"]
    present = [s for s in order if s in stages]
    for a, b in zip(present, present[1:]):
        if (a, b) == ("ready", "valid"):
            continue
        if stages[b].mono_ns < stages[a].mono_ns:
            t["reasons"].append(f"order_{b}_before_{a}")
    if "spawn" in stages:
        for x in ("ready", "valid"):
            if x in stages and stages[x].mono_ns < stages["spawn"].mono_ns:
                t["reasons"].append(f"order_{x}_before_spawn")
    if "first_sample" in stages and "spawn" in stages and stages["first_sample"].mono_ns < stages["spawn"].mono_ns:
        t["reasons"].append("order_first_sample_before_spawn")
    need_valid = (comp in expect_valid) if comp in READERS else any(r in expect_valid for r in READERS)
    t["recovery_required"] = "+".join(x for x, on in (("valid", need_valid), ("service", require_service)) if on)
    if t["reasons"]:
        t["status"] = "INCONSISTENT"
    elif "detect" not in stages:
        t["status"] = "NOT_DETECTED"
    elif (need_valid and "valid" not in stages) or (require_service and "service" not in stages) \
            or "ready" not in stages:
        # the replacement's process readiness is always required, whatever the order
        t["status"] = "NOT_RECOVERED"
        t["last_stage"] = present[-1]
        t["missing"] = [x for x, on in (("ready", True), ("valid", need_valid), ("service", require_service))
                        if on and x not in stages]
    else:
        t["status"] = "RECOVERED"
        t["recovery_level"] = t["recovery_required"]
        t["recovered_ms"] = max(t[f"{x}_ms"] for x in t["recovery_required"].split("+"))
    return t


def analyze_injections(injections: list[dict], events: list[oclog.FlogEvent], timeout_s: float = 60.0) -> dict:
    injs = sorted([i for i in injections if i.get("type", "injection") == "injection"],
                  key=lambda i: i.get("mono_ns", 0))
    trials = []
    for k, inj in enumerate(injs):
        nxt = next((j for j in injs[k + 1:] if j.get("comp") == inj.get("comp")), None)
        end = inj.get("mono_ns", 0) + int(timeout_s * 1e9)
        if nxt is not None:
            end = min(end, nxt["mono_ns"])
        trials.append(analyze_trial(inj, events, end))
    groups = defaultdict(list)
    for t in trials:
        groups[(t["kind"], t["comp"] if t["comp"] == "hub" else "reader")].append(t)
    summary = {}
    for (kind, who), ts in sorted(groups.items()):
        summary[f"{kind}/{who}"] = _group_summary(ts)
        # Isolated (first failure in the policy window) and repeated failures are
        # different experiments (escalated backoff); never pooled for targets.
        summary[f"{kind}/{who}"]["by_isolation"] = {
            iso: _group_summary([t for t in ts if isolation(t) == iso]) for iso in ("isolated", "repeated", "unclassified")}
    return {"trials": trials, "summary": summary}


def isolation(t: dict) -> str:
    """isolated: first counted failure in the restart-policy window; repeated:
    later ones (escalated backoff, not independent); unclassified: the policy's
    RECOVERY_STATE to=BACKOFF was not observed (e.g. not detected)."""
    f = t.get("fails_in_window")
    if f is None:
        return "unclassified"
    return "isolated" if f <= 1 else "repeated"


def _group_summary(ts: list[dict]) -> dict:
    """Descriptive distributions: stage times over RECOVERED trials, detect also
    over NOT_RECOVERED. Not a target verdict (see check_targets)."""
    ok = [t for t in ts if t["status"] == "RECOVERED"]
    statuses = defaultdict(int)
    for t in ts:
        statuses[t["status"]] += 1
    return {
        "trials": len(ts), "status": dict(statuses),
        "detect_ms": oclog.summarize(t.get("detect_ms") for t in ts if t["status"] in ("RECOVERED", "NOT_RECOVERED")),
        "spawn_ms": oclog.summarize(t.get("spawn_ms") for t in ok),
        "ready_ms": oclog.summarize(t.get("ready_ms") for t in ok),
        "first_sample_ms": oclog.summarize(t.get("first_sample_ms") for t in ok),
        "valid_ms": oclog.summarize(t.get("valid_ms") for t in ok),
        # time to valid service beyond the policy's own restart delay (mechanism overhead)
        "valid_minus_backoff_ms": oclog.summarize(t["valid_ms"] - t["policy_backoff_ms"] for t in ok
                                                  if "policy_backoff_ms" in t),
        "policy_backoff_ms": oclog.summarize(t.get("policy_backoff_ms") for t in ok),
    }


def loss_accounting(lines: list[str]) -> dict:
    """Sample accounting from role stdout, per (supervisor session, reader instance).

    Hub side: the last SRC line per (hub process, source, reader instance,
    generation); 'lost' are numbers skipped inside a stream, 'unobs' numbers
    before an instance's first sample at that hub (not loss by themselves).
    Reader side: the last STAT, or the final SUMMARY, of each reader instance:
    attempted reads, sent, and drops by cause (unsent_disc: discarded while not
    connected, e.g. during a hub outage; bp_drop: backpressure; send_fail).

    Classes are kept apart: hub sequence loss, reader drops while disconnected
    (outage, expected), reader backpressure/send drops (real), and
    'unaccounted' = sent - delivered. Counters are as of each process's last
    line: a killed process's final interval (<= --child-stat-ms) is missing,
    so 'unaccounted' is an estimate with that resolution, possibly negative."""
    last_src, reader = {}, {}
    sess = oclog.NO_SESSION
    for line in lines:
        t = oclog.parse_tagged(line)
        if t is None:
            continue
        tag, kv = t
        if tag == "READY":
            sess = oclog.session_of(kv, sess)
        if tag == "SRC" and kv.get("inst", "0") != "0":
            last_src[(sess, kv.get("hub_inst", "0"), kv["src"], kv["inst"], kv.get("gen"))] = kv
        elif tag in ("STAT", "SUMMARY") and kv.get("role") in READERS and "inst" in kv:
            key = (sess, kv["role"], int(kv["inst"]))
            if key in reader and reader[key][0] == "SUMMARY" and tag == "STAT":
                continue                                   # the final SUMMARY wins
            reader[key] = (tag, kv)
    streams = []
    delivered = defaultdict(int)
    hub_lost = defaultdict(int)
    for (ses, hub, src, inst, gen), kv in sorted(last_src.items()):
        row = {"session": ses, "hub_inst": int(hub), "src": src, "inst": int(inst), "gen": int(gen or 0),
               **{k: int(kv[k]) for k in ("accepted", "lost", "unobs", "dup", "regr", "ts_back", "resets",
                                          "conns", "reconn") if k in kv}}
        streams.append(row)
        delivered[(ses, src, int(inst))] += row.get("accepted", 0)
        hub_lost[(ses, src, int(inst))] += row.get("lost", 0)
    per_instance = []
    tot = defaultdict(int)
    for (ses, role, inst) in sorted(set(reader) | set(delivered)):
        tag, kv = reader.get((ses, role, inst), (None, {}))
        g = lambda k: int(kv[k]) if k in kv else None   # noqa: E731
        sent = g("sent")
        row = {"session": ses, "role": role, "inst": inst, "reader_line": tag, "attempted": g("attempted"),
               "sent": sent, "drop_disconnected": g("unsent_disc"), "drop_backpressure": g("bp_drop"),
               "drop_send_fail": g("send_fail"), "delivered_at_hubs": delivered.get((ses, role, inst), 0),
               "hub_seq_lost": hub_lost.get((ses, role, inst), 0)}
        row["unaccounted"] = None if sent is None else sent - row["delivered_at_hubs"]
        per_instance.append(row)
        for k in ("attempted", "sent", "drop_disconnected", "drop_backpressure", "drop_send_fail",
                  "delivered_at_hubs", "hub_seq_lost", "unaccounted"):
            if row[k] is not None:
                tot[k] += row[k]
    return {"per_reader_instance": per_instance, "hub_streams": streams, "totals": dict(tot),
            "note": loss_accounting.__doc__.split("\n\n")[1].strip().replace("\n    ", " ")}


def hub_summaries(lines: list[str]) -> list[dict]:
    return [t[1] for t in (oclog.parse_tagged(x) for x in lines) if t and t[0] == "SUMMARY"]


def latency_report(lines: list[str], windows: dict[str, tuple] | None = None) -> dict:
    intervals, rep = oclog.collect_latency(lines)
    out = {"collection": rep, "all": {}, "windows": {}}
    for src in READERS:
        h, info = oclog.aggregate_latency(intervals, src)
        out["all"][src] = {**h.summary(), **info}
    for name, (a, b) in (windows or {}).items():
        out["windows"][name] = {}
        for src in READERS:
            h, info = oclog.aggregate_latency(intervals, src, a, b)
            out["windows"][name][src] = {**h.summary(), **info}
    return out


# (target, kind, who, metric, statistic, eligible statuses)
TARGET_SPECS = (
    ("crash_detect_p99_ms", "crash", "reader", "detect_ms", "p99", ("RECOVERED", "NOT_RECOVERED")),
    ("crash_first_valid_p95_ms", "crash", "reader", "valid_ms", "p95", ("RECOVERED",)),
    ("hang_detect_max_ms", "hang", "reader", "detect_ms", "max", ("RECOVERED", "NOT_RECOVERED")),
)


def check_targets(inj: dict, lat: dict) -> list[dict]:
    """Target rows (C1, review R1). A row is met only if its group has at least
    one trial, EVERY trial in it reached the stage the metric needs (detection
    for detect targets, valid service for recovery targets), no trial is of
    unclassified isolation, and the statistic is within the limit. Excluded
    trials are listed; the value over the eligible trials is still shown but
    never makes the target met. Isolated and repeated failures are separate
    rows; trials whose isolation is unknown count against both."""
    rows = []
    trials = inj.get("trials", [])
    for name, kind, who, metric, stat, eligible in TARGET_SPECS:
        grp = [t for t in trials if t.get("kind") == kind and (t.get("comp") == "hub") == (who == "hub")]
        uncl = [t for t in grp if isolation(t) == "unclassified"]
        for iso in ("isolated", "repeated"):
            mine = [t for t in grp if isolation(t) == iso]
            if iso == "repeated" and not mine:
                continue
            ts = mine + uncl
            ok = [t for t in mine if t["status"] in eligible and t.get(metric) is not None]
            excluded = defaultdict(int)
            for t in mine:
                if t not in ok:
                    excluded[t["status"]] += 1
            d = oclog.summarize(t[metric] for t in ok)
            value = d.get(stat)
            limit = TARGETS[name]
            if not ts:
                met, reason = False, "no_trials"
            elif excluded or uncl:
                met, reason = False, "excluded_trials"
            elif value is None:
                met, reason = False, "no_data"
            else:
                met = value <= limit
                reason = "within_limit" if met else "over_limit"
            rows.append({"target": f"{name} ({who})", "isolation": iso, "value": value, "limit": limit,
                         "met": met, "reason": reason, "n": len(ok), "trials": len(ts),
                         "excluded": dict(excluded), "unclassified": len(uncl)})
    for wname, key in (("idle", "latency_idle_p99_us"), ("loaded", "latency_loaded_p99_us")):
        got = lat.get("windows", {}).get(wname, {})
        for src in sorted(set(READERS) | set(got)):   # an absent window or source is an unmet row
            w = got.get(src, {})
            v = w.get("p99_us")
            if v is None or not w.get("n"):
                met, reason = False, "no_data"
            else:
                met = v != "over" and v <= TARGETS[key]
                reason = "within_limit" if met else "over_limit"
            rows.append({"target": f"latency_{wname}_p99_us ({src})", "isolation": None, "value": v,
                         "limit": TARGETS[key], "met": met, "reason": reason, "n": w.get("n")})
    return rows


def render_text(res: dict) -> str:
    L = [f"Mechanism E evaluation summary  origin={res['origin']}  host={res['host']}",
         "HOST-GENERATED unless origin=LIVE on the Pi; never Pi evidence by itself.", ""]
    L.append("Fallback log: " + json.dumps({k: res["flog"][k] for k in
                                            ("events", "duplicates", "malformed", "no_mono")} |
                                           {"seq_gaps": len(res["flog"]["seq_gaps"]),
                                            "conflicts": len(res["flog"]["conflicts"])}))
    L.append("")
    L.append("Faults (ms after injection; nearest-rank over RECOVERED trials, detect also over NOT_RECOVERED):")
    for g, s in res["injections"]["summary"].items():
        L.append(f"  {g}: trials={s['trials']} status={s['status']} "
                 f"isolation={ {k: v['trials'] for k, v in s['by_isolation'].items()} }")
        for k in ("detect_ms", "spawn_ms", "ready_ms", "first_sample_ms", "valid_ms", "policy_backoff_ms",
                  "valid_minus_backoff_ms"):
            d = s[k]
            if d["n"]:
                L.append(f"    {k:22s} n={d['n']:3d} min={d['min']:.1f} p50={d['p50']:.1f} p95={d['p95']:.1f} "
                         f"p99={d['p99']:.1f} max={d['max']:.1f}")
    bad = [t for t in res["injections"]["trials"] if t["status"] != "RECOVERED"]
    for t in bad:
        L.append(f"  ! {t['id']} {t['kind']} {t['comp']}: {t['status']} {t.get('last_stage', '')} {t['reasons']}")
    L.append("")
    L.append("Sample-to-hub latency (us; bucket upper bounds, never below the exact value):")
    for scope, data in [("all", res["latency"]["all"])] + list(res["latency"]["windows"].items()):
        for src, h in data.items():
            L.append(f"  [{scope}] {src}: n={h['n']} p50={h['p50_us']} p95={h['p95_us']} p99={h['p99_us']} "
                     f"max={h['max_us']} over={h['over']} neg={h['neg']} intervals={h['intervals_used']} "
                     f"excluded_incomplete={h['excluded_incomplete']}")
    c = res["latency"]["collection"]
    L.append(f"  collection: intervals={c['samplat']} incomplete={c['incomplete']} iv_gaps={len(c['iv_gaps'])} "
             f"duplicates={c['duplicates']} orphan_parts={c['orphan_parts']} percentile_mismatch={c['percentile_mismatch']}")
    L.append("")
    L.append("Sample accounting (per reader instance; reader counters as of its last STAT/SUMMARY):")
    for r in res["loss"]["per_reader_instance"]:
        L.append(f"  [{r['session']}] {r['role']} inst={r['inst']} ({r['reader_line']}): attempted={r['attempted']} sent={r['sent']} "
                 f"drop_disconnected={r['drop_disconnected']} drop_backpressure={r['drop_backpressure']} "
                 f"drop_send_fail={r['drop_send_fail']} delivered={r['delivered_at_hubs']} "
                 f"hub_seq_lost={r['hub_seq_lost']} unaccounted={r['unaccounted']}")
    L.append(f"  totals={res['loss']['totals']}")
    if res.get("resources"):
        L.append("")
        L.append("Resources (external /proc monitor):")
        for role, r in res["resources"]["roles"].items():
            L.append(f"  {role}: processes={r['processes']} rss_kib_max={r['rss_kib_max']} "
                     f"cpu_pct_max={r['cpu_pct_max'] if r['cpu_pct_max'] is None else round(r['cpu_pct_max'], 2)} "
                     f"fds_max_by_process={r['fds_max_by_process']} constant={r['fds_constant_across_processes']}")
        if "supervisor" in res["resources"]:
            s = res["resources"]["supervisor"]
            L.append(f"  supervisor ({s['window']} window, {s['samples']} samples): fds={s['fds']} "
                     f"fd_growth={s['fd_growth']} rss_kib={s['rss_kib']} rss_growth_kib={s['rss_growth_kib']}")
    L.append("")
    L.append("Targets (DESIGN.md section 6, [TARGET]):")
    for r in res["targets"]:
        extra = "" if r["isolation"] is None else (f" [{r['isolation']}] trials={r['trials']} excluded={r['excluded']} "
                                                   f"unclassified={r['unclassified']}")
        L.append(f"  {r['target']}{extra}: value={r['value']} limit={r['limit']} met={r['met']} "
                 f"({r['reason']}) n={r['n']}")
    return "\n".join(L) + "\n"


def analyze(flog_lines, stdout_lines, inj_records, mon_records, windows=None, root_pid=None, origin="SIMULATED"):
    events, frep = oclog.read_flog(flog_lines)
    inj = analyze_injections(inj_records, events)
    lat = latency_report(stdout_lines, windows)
    res = {"origin": origin, "host": platform.node(), "flog": frep.as_dict(), "injections": inj, "latency": lat,
           "loss": loss_accounting(stdout_lines), "hub_summaries": hub_summaries(stdout_lines)}
    if mon_records:
        header = next((r for r in mon_records if r.get("type") == "header"), {})
        start = next((e.mono_ns for e in events if e.ev == "STARTUP_COMPLETE" and e.mono_ns), None)
        stop = next((e.mono_ns for e in events if e.ev == "SUPERVISOR_STOPPING" and e.mono_ns), None)
        steady = (start, stop if stop is not None else 1 << 62) if start is not None else None
        res["resources"] = ocmon.summarize(mon_records, header.get("clk_tck", ocmon.CLK_TCK),
                                           root_pid or header.get("root_pid"), steady)
    res["targets"] = check_targets(inj, lat)
    return res


def main(argv=None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--flog", nargs="+", required=True)
    ap.add_argument("--stdout", required=True)
    ap.add_argument("--injections", required=True)
    ap.add_argument("--monitor")
    ap.add_argument("--window", action="append", default=[], metavar="NAME:FROM_US:TO_US",
                    help="latency window on CLOCK_MONOTONIC us, e.g. idle:1000:2000")
    ap.add_argument("--origin", default="SIMULATED")
    ap.add_argument("--out-json", required=True)
    ap.add_argument("--out-text", required=True)
    a = ap.parse_args(argv)
    flog = []
    for p in a.flog:
        with open(p, errors="replace") as f:
            flog.extend(f.readlines())
    with open(a.stdout, errors="replace") as f:
        out_lines = f.readlines()
    with open(a.injections) as f:
        inj, bad_inj = oclog.read_jsonl(f)
    mon = []
    if a.monitor:
        with open(a.monitor) as f:
            mon, _ = oclog.read_jsonl(f)
    windows = {}
    for w in a.window:
        name, lo, hi = w.split(":")
        windows[name] = (int(lo), int(hi))
    res = analyze(flog, out_lines, inj, mon, windows, origin=a.origin)
    res["injection_records_unparseable"] = bad_inj
    with open(a.out_json, "w") as f:
        json.dump(res, f, indent=1, default=str)
    with open(a.out_text, "w") as f:
        f.write(render_text(res))
    sys.stdout.write(render_text(res))
    return 0


if __name__ == "__main__":
    sys.exit(main())
