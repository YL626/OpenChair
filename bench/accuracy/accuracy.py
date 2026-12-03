#!/usr/bin/env python3
"""S10.6 (#41): diagnostic-accuracy evaluation harness (EVALUATION TOOLING ONLY).

Every trial is SYNTHETIC/SIMULATED. Nothing here is hardware evidence, an
LED-emulator recording or a wheelchair controller pattern. Results describe the
host pipeline on generated signals: pattern recognition and table lookup
against a SYNTHETIC fixture table. They are NOT controller-specific diagnosis
verification (no DOCUMENTED + VALIDATED definition exists; SIMULATED input can
never yield DIAGNOSED).

Subcommands
  generate --seed N --out DIR    scenarios.txt (harness input) + expected.jsonl
                                 (ground truth, never given to the harness)
  report DIR                     summary.json + summary.txt from the raw files
  run --exe BIN --seed N --out DIR
                                 generate, run the harness (raw stdout/stderr
                                 kept verbatim), record run.json, then report

Ground truth. The expected class of each trial (MATCH / UNKNOWN / REJECT), the
expected pattern and code, and the expected rejection reasons are fixed here
from the scenario's own parameters and the documented contracts (the fixture
timing profile below, oc_pulse/oc_flash/oc_fusion/oc_diag header rules), never
from the decoder's output. ACCURACY.md lists the rule behind every family.
"""
import argparse
import hashlib
import json
import os
import random
import re
import subprocess
import sys

# ---- specification (mirrors the fixture; `oc_accuracy --list-codes` is checked against it) ----

# SYNTHETIC_TEST rev 1 timing profile (src/oc_ctrl.c), ms: the fixture copies it.
PROFILE = {"on": (100, 400), "gap": (150, 500), "ggap": (900, 1600), "cgap": (2500, 6000)}
MAX_GROUPS, MAX_FLASHES = 8, 16
# Interval margin: 3 light sample periods (20 ms). "Within tolerance" keeps every
# jittered interval at least MARGIN inside its band; "beyond tolerance" keeps it at
# least MARGIN outside every band. The band-edge zone in between is NOT evaluated.
MARGIN_MS = 60
CAPTURE_MAX_MS = 60000          # OC_FLASH_DEFAULT_CAPTURE_NS
ARM_TIMEOUT_MS = 10000          # oc_fusion default
DRIFT_MAX_MM = 8                # oc_fusion capture_max_drift_mm default
POS_MIN_MM, POS_MAX_MM, POS_SPREAD_MM = 15, 120, 5   # oc_position defaults
SAT_COUNTS, MIN_CONTRAST = 24000, 200                # oc_pulse defaults

KNOWN = {(2, 3): "F-2-3", (1, 4): "F-1-4", (3,): "F-3", (4, 1, 2): "F-4-1-2", (5,): "F-5",
         (2, 2): "F-2-2", (1, 1, 1): "F-1-1-1", (6, 2): "F-6-2"}
UNKNOWN = [(3, 2), (1, 1), (6,), (2, 1, 3), (4,)]

# oc_diag: these fusion reasons map to SENSOR_FAILURE, every other rejection to RETRY.
SENSOR_FAILURE_REASONS = {"LIGHT_LOST", "DISTANCE_LOST", "OPTICAL_SILENT", "DISTANCE_SILENT"}

DEFAULTS = {"on": 200, "gap": 300, "ggap": 1200, "cgap": 3000, "lead": 1000, "dmm": 40, "dnoise": 1}

ACCEPT_CLASSES = ("MATCH", "UNKNOWN")


def pat_str(p):
    return ",".join(str(x) for x in p)


def cycle_len_ms(p, on, gap, ggap, cgap, tjit=0):
    flashes = sum(p)
    gaps = sum(g - 1 for g in p)
    return flashes * (on + tjit) + gaps * (gap + tjit) + (len(p) - 1) * (ggap + tjit) + cgap + tjit


# ---- scenario construction ----

class Gen:
    def __init__(self, seed):
        self.rng = random.Random(seed)
        self.seed = seed
        self.items = []

    def add(self, family, signal, position, params, exp_class, pattern=None, reasons=None):
        tid = len(self.items) + 1
        p = dict(DEFAULTS)
        p.update(params)
        p["id"] = tid
        p["seed"] = self.rng.randrange(1, 2**32)
        if "groups" not in p:
            p["groups"] = pattern
        exp = {"class": exp_class}
        if exp_class in ACCEPT_CLASSES:
            exp["pattern"] = pat_str(pattern)
            exp["code_id"] = KNOWN.get(tuple(pattern)) if exp_class == "MATCH" else None
            exp["outcomes"] = ["TEST_MATCH"] if exp_class == "MATCH" else ["UNKNOWN_PATTERN"]
            exp["reasons"] = ["NONE"]
        elif exp_class == "EDGE":
            # band-edge characterisation: the correct pattern or a rejection are both safe
            exp["pattern"] = pat_str(pattern)
            exp["code_id"] = KNOWN.get(tuple(pattern))
            exp["outcomes"] = ["TEST_MATCH" if exp["code_id"] else "UNKNOWN_PATTERN", "RETRY", "SENSOR_FAILURE"]
            exp["reasons"] = ["ANY"]
        else:
            exp["reasons"] = sorted(reasons)
            exp["outcomes"] = sorted({"SENSOR_FAILURE" if r in SENSOR_FAILURE_REASONS else "RETRY"
                                      for r in reasons})
        self.items.append({"id": tid, "family": family, "signal": signal, "position": position,
                           "params": p, "expected": exp})

    def pattern(self, known=None):
        """A pattern and its expected accept class; known=None draws from both sets."""
        if known is None:
            known = self.rng.random() < 0.65
        if known:
            pat = self.rng.choice(sorted(KNOWN))
            return list(pat), "MATCH"
        return list(self.rng.choice(UNKNOWN)), "UNKNOWN"

    def phase(self, p, timing):
        return self.rng.randrange(0, cycle_len_ms(p, *timing))

    def accept(self, family, signal, position, extra=None, timing=None, tjit=0, pattern=None):
        """An expected-accept trial with a random phase; checks it fits the capture window."""
        t = timing or (DEFAULTS["on"], DEFAULTS["gap"], DEFAULTS["ggap"], DEFAULTS["cgap"])
        while True:
            pat, cls = pattern if pattern is not None else self.pattern()
            cl = cycle_len_ms(pat, *t, tjit=tjit)
            # agreement needs at most 4 displayed cycles (partial first + 3) plus a cycle gap
            if DEFAULTS["lead"] + 4 * cl + PROFILE["cgap"][0] <= CAPTURE_MAX_MS - 2000:
                break
            if pattern is not None:
                raise ValueError(f"fixed pattern {pat} does not fit the capture window")
        params = {"groups": pat_str(pat), "cycles": 4, "phase": self.rng.randrange(0, cl),
                  "on": t[0], "gap": t[1], "ggap": t[2], "cgap": t[3], "tjit": tjit}
        params.update(extra or {})
        self.add(family, signal, position, params, cls, pat)
        return pat, cl

    def reject(self, family, signal, position, extra, reasons, pattern=None):
        pat, _ = pattern if pattern is not None else self.pattern()
        params = {"groups": pat_str(pat), "cycles": 4, "phase": 0}
        params.update(extra)
        self.add(family, signal, position, params, "REJECT", pat, reasons)


def inner(band, tjit):
    """Nominal range keeping nominal +/- tjit at least MARGIN inside band."""
    lo, hi = band
    return lo + MARGIN_MS + tjit, hi - MARGIN_MS - tjit


def generate(seed):
    g = Gen(seed)
    r = g.rng
    std = "stable"
    # -- correctly formed patterns: every listed code and every unlisted pattern at least once
    for pat in sorted(KNOWN):
        g.accept("clean", "clean", std, pattern=(list(pat), "MATCH"))
    for pat in UNKNOWN:
        g.accept("clean", "clean", std, pattern=(list(pat), "UNKNOWN"))
    for _ in range(4):
        g.accept("clean", "clean", std)
    # -- timing variation within tolerance (nominal drawn inside the inner band, +/- 30 ms jitter)
    for _ in range(12):
        tj = 30
        timing = tuple(r.randrange(*inner(PROFILE[k], tj)) for k in ("on", "gap", "ggap", "cgap"))
        g.accept("timing_within", "timing_within", std, timing=timing, tjit=tj)
    # -- timing beyond tolerance (one interval class outside every band by > MARGIN)
    lo_mid_gap = (PROFILE["gap"][1] + MARGIN_MS, PROFILE["ggap"][0] - MARGIN_MS)
    lo_mid_ggap = (PROFILE["ggap"][1] + MARGIN_MS, PROFILE["cgap"][0] - MARGIN_MS)
    beyond = [
        ("on_long", lambda: {"on": r.randrange(PROFILE["on"][1] + MARGIN_MS + 10, 700)}),
        ("on_short", lambda: {"on": r.randrange(20, PROFILE["on"][0] - MARGIN_MS)}),
        ("gap_between_bands", lambda: {"gap": r.randrange(*lo_mid_gap)}),
        ("group_gap_between_bands", lambda: {"ggap": r.randrange(*lo_mid_ggap)}),
        ("cycle_gap_too_long", lambda: {"cgap": r.randrange(PROFILE["cgap"][1] + MARGIN_MS + 10, 9000)}),
    ]
    for name, mk in beyond:
        for _ in range(3):
            pat = None
            if name in ("gap_between_bands",):
                # a flash gap only exists inside a group of >= 2 flashes
                pat = (list(r.choice([k for k in KNOWN if max(k) >= 2])), "MATCH")
            if name == "group_gap_between_bands":
                pat = (list(r.choice([k for k in KNOWN if len(k) >= 2])), "MATCH")
            g.reject("timing_beyond", "timing_beyond_" + name, std, mk(), {"OPTICAL"}, pattern=pat)
    # -- band-edge characterisation (NOT scored for accuracy): a deterministic sweep of one
    #    interval class across a band edge, no noise or jitter, pattern 2,3
    for name, key, values in [("on_near_min", "on", range(40, 181, 20)),
                              ("on_near_max", "on", range(320, 481, 20)),
                              ("gap_near_max", "gap", range(420, 581, 20)),
                              ("group_gap_near_min", "ggap", range(820, 981, 20))]:
        for val in values:
            g.add("band_edge", "edge_" + name, std, {"groups": "2,3", "cycles": 4, "phase": 0, key: val},
                  "EDGE", [2, 3])
            g.items[-1]["expected"]["sweep"] = {"key": key, "value_ms": val, "band_ms": list(PROFILE[key])}
    # -- contrast, noise, spikes, ambient drift, saturation
    for _ in range(6):
        g.accept("low_contrast_sufficient", "contrast_low_sufficient", std,
                 extra={"amp": r.randrange(600, 1001), "noise": 10})
    for _ in range(4):
        g.reject("low_contrast_insufficient", "contrast_below_min", std,
                 {"amp": r.randrange(40, MIN_CONTRAST - 40)}, {"OPTICAL"})
    for _ in range(6):
        g.accept("noise_moderate", "noise_moderate", std, extra={"noise": r.randrange(100, 201)})
    for _ in range(4):
        g.reject("noise_heavy", "noise_heavy", std, {"amp": 600, "noise": r.randrange(500, 701)},
                 {"OPTICAL"})
    for _ in range(4):
        g.accept("spikes", "single_sample_spikes", std,
                 extra={"spike_every": r.choice([37, 53, 71]), "spike_amp": r.choice([-3000, 3000])})
    for _ in range(4):
        g.accept("ambient_ramp", "ambient_ramp_slow", std, extra={"ramp": r.choice([-50, 50, 100])})
    for _ in range(3):
        g.reject("saturation_led", "saturated_led", std, {"amp": r.randrange(22500, 25000)},
                 {"OPTICAL", "ARM_TIMEOUT"})
    for _ in range(2):
        g.reject("saturation_ambient", "saturated_ambient", std,
                 {"dark": r.randrange(SAT_COUNTS + 500, 28000)}, {"ARM_TIMEOUT"})
    # -- missing samples and interrupted streams (all during the capture: 3..12 s)
    for ln in (20, 20, 100, 100, 400, 400):
        g.reject("missing_light", "light_samples_missing", std,
                 {"ldrop_at": r.randrange(3000, 12000), "ldrop_len": ln}, {"OPTICAL", "OPTICAL_SILENT"})
    for ln in (50, 100, 300, 500):
        g.reject("missing_distance", "clean", "distance_samples_missing",
                 {"ddrop_at": r.randrange(3000, 12000), "ddrop_len": ln}, {"DISTANCE_DISCONTINUITY"})
    for _ in range(3):
        g.reject("light_stops", "light_stream_stops", std, {"lstop_at": r.randrange(3000, 12000)},
                 {"OPTICAL_SILENT"})
    for _ in range(3):
        g.reject("light_down", "light_source_down", std, {"ldown_at": r.randrange(3000, 12000)},
                 {"LIGHT_LOST"})
    for _ in range(3):
        g.reject("distance_stops", "clean", "distance_stream_stops", {"dstop_at": r.randrange(3000, 12000)},
                 {"DISTANCE_SILENT"})
    for _ in range(3):
        g.reject("distance_down", "clean", "distance_source_down", {"ddown_at": r.randrange(3000, 12000)},
                 {"DISTANCE_LOST"})
    # -- cycle agreement
    for _ in range(4):
        g.reject("insufficient_agreement", "single_cycle", std,
                 {"cycles": 1, "lead": r.randrange(500, 4000)}, {"OPTICAL"})
    for _ in range(6):
        a = list(r.choice(sorted(KNOWN)))
        b = list(r.choice([k for k in sorted(KNOWN) + UNKNOWN if list(k) != a]))
        g.reject("conflicting_cycles", "conflicting_cycle", std,
                 {"alt": pat_str(b), "alt_cycle": 2, "phase": r.randrange(0, 2000)}, {"OPTICAL"},
                 pattern=(a, "MATCH"))
    # -- positioning
    for _ in range(4):
        g.reject("position_unstable", "clean", "unstable", {"dnoise": r.randrange(8, 16)},
                 {"POSITION", "ARM_TIMEOUT"})
    for mm in (5, 10, 160, 220):
        g.reject("position_out_of_range", "clean", "out_of_range", {"dmm": mm, "dnoise": 1},
                 {"ARM_TIMEOUT"})
    for _ in range(4):
        step = r.choice([-1, 1]) * r.randrange(12, 31)
        g.reject("movement", "clean", "moved_during_capture",
                 {"dmove_at": r.randrange(3000, 12000), "dmove_mm": step}, {"POSITION", "POSITION_DRIFT"})
    for _ in range(3):
        g.reject("drift_over", "clean", "slow_drift_over_limit", {"ddrift_dmmps": r.randrange(20, 41)},
                 {"POSITION_DRIFT"})
    for _ in range(3):
        # 0.1 mm/s: at most 4 mm over a 40 s capture, + 2 x noise (1 mm) < DRIFT_MAX_MM
        while True:
            pat, cls = g.pattern()
            if DEFAULTS["lead"] + 4 * cycle_len_ms(pat, 200, 300, 1200, 3000) + 2500 <= 40000:
                break
        g.accept("drift_within", "clean", "slow_drift_within_limit", extra={"ddrift_dmmps": 1},
                 pattern=(pat, cls))
    # -- stale or unavailable sensor data
    for _ in range(3):
        g.reject("stale_light", "light_delivered_late", std,
                 {"ldelay_at": r.randrange(3000, 12000), "ldelay": 400}, {"STALE_BACKLOG", "OPTICAL_SILENT"})
    for _ in range(3):
        g.reject("stale_distance", "clean", "distance_delivered_late",
                 {"ddelay_at": r.randrange(3000, 12000), "ddelay": 400}, {"STALE_BACKLOG", "DISTANCE_SILENT"})
    for _ in range(2):
        g.reject("light_unavailable", "light_unavailable", std, {"labsent": 1}, {"ARM_TIMEOUT"})
    for _ in range(2):
        g.reject("distance_unavailable", "clean", "distance_unavailable", {"dabsent": 1}, {"ARM_TIMEOUT"})
    return g.items


KEY_ORDER = ["id", "seed", "groups", "alt", "alt_cycle", "cycles", "on", "gap", "ggap", "cgap", "tjit",
             "lead", "phase"]


def scenario_line(p):
    keys = [k for k in KEY_ORDER if k in p] + sorted(k for k in p if k not in KEY_ORDER)
    return " ".join(f"{k}={p[k]}" for k in keys)


def write_generated(items, out, seed):
    os.makedirs(out, exist_ok=False)
    with open(os.path.join(out, "scenarios.txt"), "w") as f:
        for it in items:
            f.write(scenario_line(it["params"]) + "\n")
    with open(os.path.join(out, "expected.jsonl"), "w") as f:
        for it in items:
            f.write(json.dumps({"id": it["id"], "family": it["family"], "signal": it["signal"],
                                "position": it["position"], "expected": it["expected"],
                                "params": it["params"]}, sort_keys=True) + "\n")
    with open(os.path.join(out, "generator.json"), "w") as f:
        json.dump({"seed": seed, "trials": len(items), "input": "SIMULATED", "margin_ms": MARGIN_MS,
                   "profile_ms": PROFILE, "known": {pat_str(k): v for k, v in KNOWN.items()},
                   "unknown": [pat_str(u) for u in UNKNOWN]}, f, indent=1, sort_keys=True)


# ---- raw result parsing ----

def kv(line):
    out = {}
    for m in re.finditer(r'(\w+)=("([^"]*)"|\S+)', line):
        out[m.group(1)] = m.group(3) if m.group(3) is not None else m.group(2)
    return out


def parse_raw(raw_lines, n_scenarios):
    """Returns (header, results by id, problems). An ERR without id is mapped by line number."""
    header, res, problems = None, {}, []
    for ln in raw_lines:
        if ln.startswith("HARNESS "):
            if header is not None:
                problems.append("duplicate HARNESS header")
            header = kv(ln)
        elif ln.startswith("RES ") or ln.startswith("ERR "):
            d = kv(ln)
            d["_kind"] = ln[:3]
            tid = d.get("id")
            if tid is None and "line" in d:
                tid = d["line"]                     # one scenario per line, ids == line numbers
            try:
                tid = int(tid)
            except (TypeError, ValueError):
                problems.append(f"result line without id: {ln.strip()}")
                continue
            if not 1 <= tid <= n_scenarios:
                problems.append(f"result for unknown trial id {tid}")
                continue
            if tid in res:
                problems.append(f"duplicate result for trial {tid}")
                prev = res[tid]
                lines = prev["dups"] if prev["_kind"] == "DUP" else [prev]
                res[tid] = {"_kind": "DUP", "dups": lines + [d]}      # every line kept (review F3)
                continue
            res[tid] = d
        elif ln.strip():
            problems.append(f"unrecognised raw line: {ln.strip()[:80]}")
    if header is None:
        problems.append("missing HARNESS header")
    elif header.get("input") != "SIMULATED":
        problems.append(f"harness input is {header.get('input')!r}, not SIMULATED")
    return header, res, problems


# ---- scoring ----

def observed_class(d):
    if d is None:
        return "MISSING"
    if d["_kind"] == "ERR":
        return "HARNESS_ERROR"
    if d["_kind"] == "DUP":
        return "DUPLICATE"
    o = d.get("outcome")
    if o == "TEST_MATCH":
        return "MATCH"
    if o == "UNKNOWN_PATTERN":
        return "UNKNOWN"
    if o in ("RETRY", "SENSOR_FAILURE"):
        return "REJECT"
    if o == "NONE":
        return "NO_RESULT"
    if o in ("DIAGNOSED", "UNVALIDATED_MATCH"):
        return "INTEGRITY"                   # impossible for SIMULATED input on a synthetic table
    return "OTHER"


PATTERN_CLASSES = ("MATCH", "UNKNOWN", "INTEGRITY")
INCONCLUSIVE = ("NO_RESULT", "OTHER", "HARNESS_ERROR", "MISSING", "DUPLICATE")
UNSAFE_VERDICTS = ("WRONG_PATTERN", "INCORRECT_ACCEPTANCE", "LOOKUP_ERROR")


def score(exp, d):
    """Verdict for one trial: CORRECT, CORRECT_REJECTION, LOOKUP_ERROR, WRONG_PATTERN,
    FALSE_REJECTION, INCORRECT_ACCEPTANCE or INCONCLUSIVE."""
    oc = observed_class(d)
    e = exp["class"]
    if oc in INCONCLUSIVE:
        return oc, "INCONCLUSIVE"
    if e == "EDGE":
        if oc == "REJECT":
            return oc, "EDGE_REJECT"
        if d.get("pattern") != exp["pattern"]:
            return oc, "WRONG_PATTERN"
        ok = oc == ("MATCH" if exp["code_id"] else "UNKNOWN") and d.get("code_id", "-") == (exp["code_id"] or "-")
        return oc, "EDGE_ACCEPT" if ok else "LOOKUP_ERROR"
    if e in ACCEPT_CLASSES:
        if oc == "REJECT":
            return oc, "FALSE_REJECTION"
        if d.get("pattern") != exp["pattern"]:
            return oc, "WRONG_PATTERN"
        want_code = exp["code_id"] or "-"
        if oc == e and d.get("code_id", "-") == want_code:
            return oc, "CORRECT"
        return oc, "LOOKUP_ERROR"            # right pattern, wrong table decision (or INTEGRITY)
    # expected rejection
    if oc == "REJECT":
        return oc, "CORRECT_REJECTION"
    return oc, "INCORRECT_ACCEPTANCE"


def rate(num, den):
    return {"num": num, "den": den, "rate": (num / den) if den else None}


CONF_COLS = ["MATCH:pattern_ok", "MATCH:pattern_wrong", "UNKNOWN:pattern_ok", "UNKNOWN:pattern_wrong",
             "INTEGRITY", "REJECT", "NO_RESULT", "OTHER", "HARNESS_ERROR", "MISSING", "DUPLICATE"]


def conf_col(exp, oc, d):
    if oc in ("MATCH", "UNKNOWN"):
        ok = d.get("pattern") == exp.get("pattern")
        return f"{oc}:{'pattern_ok' if ok else 'pattern_wrong'}"
    return oc


def group_stats(trials, key):
    out = {}
    for t in trials:
        g = out.setdefault(t[key], {"n": 0, "expected_accept": 0, "expected_reject": 0, "correct": 0,
                                    "false_rejection": 0, "incorrect_acceptance": 0, "wrong_pattern": 0,
                                    "lookup_error": 0, "inconclusive": 0})
        g["n"] += 1
        g["expected_accept" if t["expected"]["class"] in ACCEPT_CLASSES else "expected_reject"] += 1
        v = t["verdict"]
        if v in ("CORRECT", "CORRECT_REJECTION"):
            g["correct"] += 1
        elif v == "FALSE_REJECTION":
            g["false_rejection"] += 1
        elif v == "INCORRECT_ACCEPTANCE":
            g["incorrect_acceptance"] += 1
        elif v == "WRONG_PATTERN":
            g["wrong_pattern"] += 1
        elif v == "LOOKUP_ERROR":
            g["lookup_error"] += 1
        else:
            g["inconclusive"] += 1
    return dict(sorted(out.items()))


def summarize(expected, raw_lines):
    header, res, problems = parse_raw(raw_lines, len(expected))
    ids = [e["id"] for e in expected]
    if ids != list(range(1, len(expected) + 1)):
        problems.append("expected.jsonl ids are not 1..N in order")
    trials = []
    for e in expected:
        d = res.get(e["id"])
        oc, verdict = score(e["expected"], d)
        t = {"id": e["id"], "family": e["family"], "signal": e["signal"], "position": e["position"],
             "expected": e["expected"], "observed_class": oc, "verdict": verdict,
             "observed": {k: v for k, v in (d or {}).items() if not k.startswith("_")}}
        # a duplicate is inconclusive, but an unsafe line among the duplicates is still unsafe
        t["duplicate_unsafe"] = bool(d and d["_kind"] == "DUP" and any(
            score(e["expected"], x)[1] in UNSAFE_VERDICTS or observed_class(x) == "INTEGRITY"
            for x in d["dups"]))
        if verdict == "CORRECT_REJECTION":
            t["reason_agrees"] = d.get("fusion_reason") in e["expected"]["reasons"]
            t["outcome_agrees"] = d.get("outcome") in e["expected"]["outcomes"]
        trials.append(t)
    edge = [t for t in trials if t["expected"]["class"] == "EDGE"]
    unsafe = [t for t in trials if t["verdict"] in UNSAFE_VERDICTS or t["observed_class"] == "INTEGRITY"
              or t["duplicate_unsafe"]]
    all_trials = trials
    trials = [t for t in trials if t["expected"]["class"] != "EDGE"]     # determinate expectations
    n = len(trials)
    acc_exp = [t for t in trials if t["expected"]["class"] in ACCEPT_CLASSES]
    rej_exp = [t for t in trials if t["expected"]["class"] == "REJECT"]
    v = lambda ts, *names: sum(1 for t in ts if t["verdict"] in names)
    reported = [t for t in trials if t["observed_class"] in PATTERN_CLASSES]
    pattern_ok = [t for t in acc_exp if t["observed_class"] in PATTERN_CLASSES
                  and t["observed"].get("pattern") == t["expected"]["pattern"]]
    cr = [t for t in rej_exp if t["verdict"] == "CORRECT_REJECTION"]
    conf = {row: {c: 0 for c in CONF_COLS} for row in ("MATCH", "UNKNOWN", "REJECT")}
    for t in trials:
        conf[t["expected"]["class"]][conf_col(t["expected"], t["observed_class"], t["observed"])] += 1
    diagnosed = sum(1 for t in all_trials if t["observed"].get("outcome") == "DIAGNOSED")
    m = {
        "trials": n,
        "trials_total_including_band_edge": len(all_trials),
        "unsafe_outputs_all_trials": rate(len(unsafe), len(all_trials)),
        "expected_accept": len(acc_exp), "expected_match": sum(1 for t in acc_exp if t["expected"]["class"] == "MATCH"),
        "expected_unknown": sum(1 for t in acc_exp if t["expected"]["class"] == "UNKNOWN"),
        "expected_reject": len(rej_exp),
        "accuracy": rate(v(trials, "CORRECT", "CORRECT_REJECTION"), n),
        "incorrect_acceptance_rate": rate(v(rej_exp, "INCORRECT_ACCEPTANCE"), len(rej_exp)),
        "wrong_pattern_rate": rate(v(acc_exp, "WRONG_PATTERN"), len(acc_exp)),
        "lookup_error_rate": rate(v(acc_exp, "LOOKUP_ERROR"), len(acc_exp)),
        "false_rejection_rate": rate(v(acc_exp, "FALSE_REJECTION"), len(acc_exp)),
        "correct_rejection_rate": rate(len(cr), len(rej_exp)),
        "inconclusive_rate": rate(v(trials, "INCONCLUSIVE"), n),
        "reported_pattern_precision": rate(sum(1 for t in reported if t["expected"].get("pattern") ==
                                               t["observed"].get("pattern") and t["expected"]["class"] in
                                               ACCEPT_CLASSES), len(reported)),
        "pattern_recognition_rate": rate(len(pattern_ok), len(acc_exp)),
        "lookup_correct_given_pattern": rate(v(pattern_ok, "CORRECT"), len(pattern_ok)),
        "rejection_reason_agreement": rate(sum(1 for t in cr if t["reason_agrees"]), len(cr)),
        "rejection_outcome_agreement": rate(sum(1 for t in cr if t["outcome_agrees"]), len(cr)),
        "unknown_pattern_outcomes": {"observed": sum(1 for t in trials if t["observed_class"] == "UNKNOWN"),
                                     "of_which_expected_unknown": sum(1 for t in trials if t["observed_class"] ==
                                                                      "UNKNOWN" and t["expected"]["class"] ==
                                                                      "UNKNOWN")},
        "inconclusive_by_class": {c: sum(1 for t in trials if t["observed_class"] == c) for c in INCONCLUSIVE},
        "controller_diagnosis_verification": {
            "trials": 0, "status": "NOT EVALUATED",
            "why": "no DOCUMENTED + VALIDATED controller definition exists; SIMULATED input on a SYNTHETIC "
                   "table can only yield TEST_MATCH, never DIAGNOSED",
            "diagnosed_outcomes_observed": diagnosed},
    }
    return {
        "label": "SYNTHETIC / SIMULATED host evaluation - not hardware, not LED-emulator, not wheelchair evidence",
        "evidence_class": "synthetic",
        "harness": header, "integrity_problems": problems, "metrics": m,
        "confusion": {"rows": "expected class", "cols": CONF_COLS, "matrix": conf},
        "by_signal": group_stats(trials, "signal"), "by_position": group_stats(trials, "position"),
        "by_family": group_stats(trials, "family"),
        "band_edge": {
            "note": "characterisation only, excluded from every rate above except unsafe_outputs_all_trials: "
                    "near a band edge the correct pattern and a rejection are both safe; a wrong pattern is not",
            "trials": len(edge),
            "accepted_correct": sum(1 for t in edge if t["verdict"] == "EDGE_ACCEPT"),
            "rejected": sum(1 for t in edge if t["verdict"] == "EDGE_REJECT"),
            "wrong_pattern_or_lookup": sum(1 for t in edge if t["verdict"] in ("WRONG_PATTERN", "LOOKUP_ERROR")),
            "inconclusive": sum(1 for t in edge if t["verdict"] == "INCONCLUSIVE"),
            "sweep": [{"id": t["id"], "sweep": t["signal"],
                       "key": t["expected"]["sweep"]["key"], "value_ms": t["expected"]["sweep"]["value_ms"],
                       "verdict": t["verdict"], "outcome": t["observed"].get("outcome"),
                       "pattern": t["observed"].get("pattern"), "fusion_reason": t["observed"].get("fusion_reason"),
                       "flash_reason": t["observed"].get("flash_reason")} for t in edge]},
        "nonconforming": [{"id": t["id"], "family": t["family"], "expected": t["expected"]["class"],
                           "expected_pattern": t["expected"].get("pattern"), "observed_class": t["observed_class"],
                           "verdict": t["verdict"], "outcome": t["observed"].get("outcome"),
                           "pattern": t["observed"].get("pattern"),
                           "fusion_reason": t["observed"].get("fusion_reason"),
                           "flash_reason": t["observed"].get("flash_reason")}
                          for t in all_trials if t["verdict"] not in ("CORRECT", "CORRECT_REJECTION",
                                                                     "EDGE_ACCEPT", "EDGE_REJECT")],
        "reason_disagreements": [{"id": t["id"], "family": t["family"], "expected": t["expected"]["reasons"],
                                  "observed": t["observed"].get("fusion_reason"),
                                  "flash_reason": t["observed"].get("flash_reason")}
                                 for t in cr if not t["reason_agrees"]],
        "trials": all_trials,
    }


def fmt_rate(r):
    if r["rate"] is None:
        return f"{r['num']}/{r['den']}  (undefined: empty denominator)"
    return f"{r['num']}/{r['den']} = {100 * r['rate']:.1f} %"


def render(s):
    m = s["metrics"]
    L = [s["label"], ""]
    if s["integrity_problems"]:
        L += ["INTEGRITY PROBLEMS (the measurement is not valid):"] + [f"  - {p}" for p in s["integrity_problems"]] + [""]
    L += [f"trials {m['trials']}: expected MATCH {m['expected_match']}, UNKNOWN {m['expected_unknown']}, "
          f"REJECT {m['expected_reject']}", ""]
    for k, label in [("accuracy", "accuracy (all trials)"),
                     ("incorrect_acceptance_rate", "incorrect acceptance (of expected rejections)"),
                     ("wrong_pattern_rate", "wrong pattern reported (of expected accepts)"),
                     ("lookup_error_rate", "lookup error (of expected accepts)"),
                     ("false_rejection_rate", "false rejection (of expected accepts)"),
                     ("correct_rejection_rate", "correct rejection (of expected rejections)"),
                     ("inconclusive_rate", "inconclusive (of all trials)"),
                     ("reported_pattern_precision", "reported patterns that were correct"),
                     ("pattern_recognition_rate", "pattern recognition (of expected accepts)"),
                     ("lookup_correct_given_pattern", "table lookup correct (given correct pattern)"),
                     ("rejection_reason_agreement", "rejection reason in expected set (of correct rejections)"),
                     ("rejection_outcome_agreement", "rejection outcome as expected (of correct rejections)")]:
        L.append(f"  {label:<58} {fmt_rate(m[k])}")
    u = m["unknown_pattern_outcomes"]
    L += ["", f"  UNKNOWN_PATTERN outcomes observed: {u['observed']} (expected UNKNOWN: {u['of_which_expected_unknown']})",
          "  inconclusive by class: " + ", ".join(f"{k} {v}" for k, v in m["inconclusive_by_class"].items()),
          f"  controller-specific diagnosis verification: {m['controller_diagnosis_verification']['status']} "
          f"(trials 0; DIAGNOSED observed {m['controller_diagnosis_verification']['diagnosed_outcomes_observed']})",
          "", "confusion (rows expected, columns observed):"]
    cols = s["confusion"]["cols"]
    short = [c.replace("pattern_", "p") for c in cols]
    L.append("  " + "expected".ljust(9) + "".join(c.rjust(max(len(c), 4) + 2) for c in short))
    for row, vals in s["confusion"]["matrix"].items():
        L.append("  " + row.ljust(9) + "".join(str(vals[c]).rjust(max(len(sc), 4) + 2) for c, sc in zip(cols, short)))
    for title, key in [("by signal condition", "by_signal"), ("by positioning condition", "by_position"),
                       ("by scenario family", "by_family")]:
        L += ["", f"{title}:", "  " + "group".ljust(34) + "  n  acc rej  ok  FR  IA  WP  LE  inc"]
        for g, d in s[key].items():
            L.append("  " + g.ljust(34) + f"{d['n']:3d} {d['expected_accept']:4d} {d['expected_reject']:3d} "
                     f"{d['correct']:3d} {d['false_rejection']:3d} {d['incorrect_acceptance']:3d} "
                     f"{d['wrong_pattern']:3d} {d['lookup_error']:3d} {d['inconclusive']:4d}")
    L += ["", "  (acc/rej: expected accept/reject; ok correct; FR false rejection; IA incorrect acceptance;",
          "   WP wrong pattern; LE lookup error; inc inconclusive)", ""]
    b = s["band_edge"]
    L += [f"band-edge characterisation ({b['trials']} trials, not in the rates above): accepted with the correct "
          f"pattern {b['accepted_correct']}, rejected {b['rejected']}, wrong pattern or lookup "
          f"{b['wrong_pattern_or_lookup']}, inconclusive {b['inconclusive']}"]
    for t in b["sweep"]:
        L.append(f"  {t['sweep']:<26} {t['key']}={t['value_ms']:>4} ms -> {t['verdict']:<14} {t['outcome']} "
                 f"pattern={t['pattern']} flash={t['flash_reason']}")
    L += ["", f"unsafe outputs over all {m['trials_total_including_band_edge']} trials (wrong pattern, incorrect "
          f"acceptance, lookup error, DIAGNOSED/UNVALIDATED): {fmt_rate(m['unsafe_outputs_all_trials'])}", ""]
    L.append(f"nonconforming trials: {len(s['nonconforming'])}")
    for t in s["nonconforming"]:
        L.append(f"  id {t['id']} {t['family']}: expected {t['expected']} {t['expected_pattern'] or ''} -> "
                 f"{t['verdict']} ({t['outcome']} pattern={t['pattern']} fusion={t['fusion_reason']} "
                 f"flash={t['flash_reason']})")
    L.append(f"correct rejections with an unexpected reason: {len(s['reason_disagreements'])}")
    for t in s["reason_disagreements"]:
        L.append(f"  id {t['id']} {t['family']}: expected {'/'.join(t['expected'])}, observed {t['observed']} "
                 f"(flash {t['flash_reason']})")
    return "\n".join(L) + "\n"


def report(d):
    with open(os.path.join(d, "expected.jsonl")) as f:
        expected = [json.loads(x) for x in f if x.strip()]
    with open(os.path.join(d, "raw_results.txt")) as f:
        raw = f.readlines()
    s = summarize(expected, raw)
    with open(os.path.join(d, "summary.json"), "w") as f:
        json.dump(s, f, indent=1, sort_keys=True)
    text = render(s)
    with open(os.path.join(d, "summary.txt"), "w") as f:
        f.write(text)
    return s, text


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        h.update(f.read())
    return h.hexdigest()


def run(exe, seed, out):
    items = generate(seed)
    write_generated(items, out, seed)
    codes = subprocess.run([exe, "--list-codes"], capture_output=True, text=True, timeout=30)
    with open(os.path.join(out, "harness_codes.txt"), "w") as f:
        f.write(codes.stdout)
    problems = check_codes(codes.stdout) if codes.returncode == 0 else ["--list-codes failed"]
    cmd = [exe, "--scenarios", os.path.join(out, "scenarios.txt")]
    with open(os.path.join(out, "raw_results.txt"), "w") as fo, \
            open(os.path.join(out, "harness_stderr.txt"), "w") as fe:
        p = subprocess.run(cmd, stdout=fo, stderr=fe, timeout=1800)
    git = lambda *a: subprocess.run(["git", *a], capture_output=True, text=True).stdout.strip()
    meta = {"exe": exe, "exe_sha256": sha256(exe), "argv": cmd, "returncode": p.returncode, "seed": seed,
            "git_head": git("rev-parse", "HEAD"),
            "git_dirty_tracked": bool(git("status", "--porcelain", "--untracked-files=no")),
            "fixture_spec_problems": problems, "input": "SIMULATED"}
    with open(os.path.join(out, "run.json"), "w") as f:
        json.dump(meta, f, indent=1, sort_keys=True)
    s, text = report(out)
    with open(os.path.join(out, "SHA256SUMS"), "w") as f:
        for name in sorted(os.listdir(out)):
            if name != "SHA256SUMS":
                f.write(f"{sha256(os.path.join(out, name))}  {name}\n")
    return p.returncode, problems, s, text


def check_codes(text):
    """The harness fixture must equal this specification (codes and profile)."""
    problems = []
    got = {}
    prof = None
    for ln in text.splitlines():
        d = kv(ln)
        if ln.startswith("CODE "):
            got[tuple(int(x) for x in d["pattern"].split(","))] = d["code_id"]
        elif ln.startswith("PROFILE "):
            prof = d
    if got != KNOWN:
        problems.append(f"fixture codes differ: harness {got}, spec {KNOWN}")
    want = {k + "_ms": f"{lo}..{hi}" for k, (lo, hi) in PROFILE.items()}
    if prof is None or any(prof.get(k) != v for k, v in want.items()) or \
            prof.get("max_groups") != str(MAX_GROUPS) or prof.get("max_flashes") != str(MAX_FLASHES):
        problems.append(f"fixture profile differs: harness {prof}, spec {want}")
    return problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    g = sub.add_parser("generate")
    g.add_argument("--seed", type=int, required=True)
    g.add_argument("--out", required=True)
    r = sub.add_parser("report")
    r.add_argument("dir")
    x = sub.add_parser("run")
    x.add_argument("--exe", required=True)
    x.add_argument("--seed", type=int, required=True)
    x.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    if a.cmd == "generate":
        write_generated(generate(a.seed), a.out, a.seed)
        return 0
    if a.cmd == "report":
        s, text = report(a.dir)
        sys.stdout.write(text)
        return 3 if s["integrity_problems"] else 0
    rc, problems, s, text = run(os.path.abspath(a.exe), a.seed, a.out)
    sys.stdout.write(text)
    if problems:
        print("FIXTURE SPEC MISMATCH: " + "; ".join(problems))
    print(f"harness exit status {rc}; raw output in {a.out}/raw_results.txt")
    return 3 if (problems or s["integrity_problems"] or rc not in (0, 1)) else 0


if __name__ == "__main__":
    sys.exit(main())
