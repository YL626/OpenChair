"""Parsing and statistics shared by the OpenChair evaluation tools (S10.3, #39).

Host-side experiment tooling only: nothing here runs in the product, and no
graded mechanism lives here. Reusable by the soak tooling.

Inputs
  * Fallback log (``OCFL1`` lines, include/oc_fallback_log.h). Event identity
    is (sess, seq). Duplicates (the same line in the file and on stderr) are
    dropped; a different line with the same identity is a conflict; missing seq
    numbers are reported as gaps. ``mono`` is CLOCK_MONOTONIC in ns, or None
    when the log printed ``-``.
  * Role stdout ``TAG k=v ...`` lines (SRC, SAMPLAT, SAMPLATB, SUMMARY, ...).

Statistics
  * ``summarize`` uses the exact nearest-rank percentile on raw values.
  * ``LatHist`` mirrors oc_lathist (src/oc_lathist.c): 200 log-linear buckets,
    values in us, exact below 16 us, bucket width <= 12.5 % of its lower bound
    above that, overflow at 2**27 us. Percentiles are the nearest-rank bucket's
    upper bound clamped to the maximum, so they are never optimistic.
"""
from __future__ import annotations

import dataclasses
import json
import re
from collections import defaultdict
from typing import Iterable

# ---------------------------------------------------------------- fallback log

_FLOG_RE = re.compile(
    r"^OCFL1 seq=(?P<seq>\d+) mono=(?P<mono>\d+\.\d{9}|-) wall=(?P<wall>\S+) "
    r"sess=(?P<sess>[0-9a-f]+) ev=(?P<ev>[A-Za-z0-9_.-]+) comp=(?P<comp>[A-Za-z0-9_.-]+) "
    r"inst=(?P<inst>\d+|-) pid=(?P<pid>-?\d+|-) kind=(?P<kind>[A-Za-z0-9_.-]+) "
    r"origin=(?P<origin>[A-Za-z0-9_.-]+) inj=(?P<inj>[01]) msg=(?P<msg>.*)$"
)
_KV_RE = re.compile(r"(?:(?<=\s)|^)([A-Za-z_][A-Za-z0-9_]*)=(\S*)")


def parse_mono(text: str) -> int | None:
    """'<s>.<ns9>' -> integer ns; '-' -> None."""
    if text == "-":
        return None
    sec, frac = text.split(".")
    return int(sec) * 1_000_000_000 + int(frac)


def parse_kv(text: str) -> dict[str, str]:
    """key=value tokens of a line (later duplicates win)."""
    return {k: v for k, v in _KV_RE.findall(text)}


@dataclasses.dataclass(frozen=True)
class FlogEvent:
    sess: str
    seq: int
    mono_ns: int | None
    ev: str
    comp: str
    inst: int | None
    pid: int | None
    kind: str
    origin: str
    inj: bool
    msg: str
    raw: str

    @property
    def kv(self) -> dict[str, str]:
        return parse_kv(self.msg)


def parse_flog_line(line: str) -> FlogEvent | None:
    line = line.rstrip("\n")
    m = _FLOG_RE.match(line)
    if m is None:
        return None
    g = m.groupdict()
    return FlogEvent(
        sess=g["sess"], seq=int(g["seq"]), mono_ns=parse_mono(g["mono"]), ev=g["ev"], comp=g["comp"],
        inst=None if g["inst"] == "-" else int(g["inst"]),
        pid=None if g["pid"] == "-" else int(g["pid"]),
        kind=g["kind"], origin=g["origin"], inj=g["inj"] == "1", msg=g["msg"], raw=line)


@dataclasses.dataclass
class FlogReport:
    lines: int = 0
    events: int = 0
    other_lines: int = 0          # not OCFL1 (e.g. stderr noise in a mixed capture)
    malformed: int = 0            # starts with OCFL1 but does not parse
    duplicates: int = 0           # identical (sess, seq) line seen again: dropped
    conflicts: list = dataclasses.field(default_factory=list)   # same (sess, seq), different text
    seq_gaps: list = dataclasses.field(default_factory=list)    # (sess, after_seq, next_seq)
    missing_prefix: list = dataclasses.field(default_factory=list)  # (sess, first_seq) when > 0
    no_mono: int = 0
    sessions: list = dataclasses.field(default_factory=list)

    def as_dict(self) -> dict:
        return dataclasses.asdict(self)


def read_flog(lines: Iterable[str]) -> tuple[list[FlogEvent], FlogReport]:
    """Parses, de-duplicates and orders events by (sess first appearance, seq)."""
    rep = FlogReport()
    by_id: dict[tuple[str, int], FlogEvent] = {}
    sess_order: list[str] = []
    for line in lines:
        rep.lines += 1
        if not line.startswith("OCFL1 "):
            rep.other_lines += 1
            continue
        e = parse_flog_line(line)
        if e is None:
            rep.malformed += 1
            continue
        key = (e.sess, e.seq)
        old = by_id.get(key)
        if old is not None:
            if old.raw == e.raw:
                rep.duplicates += 1
            else:
                rep.conflicts.append({"sess": e.sess, "seq": e.seq})
            continue
        by_id[key] = e
        if e.sess not in sess_order:
            sess_order.append(e.sess)
    events = sorted(by_id.values(), key=lambda x: (sess_order.index(x.sess), x.seq))
    rep.events = len(events)
    rep.sessions = sess_order
    prev: dict[str, int] = {}
    for e in events:
        if e.mono_ns is None:
            rep.no_mono += 1
        p = prev.get(e.sess)
        if p is None:
            if e.seq != 0:
                rep.missing_prefix.append([e.sess, e.seq])
        elif e.seq != p + 1:
            rep.seq_gaps.append([e.sess, p, e.seq])
        prev[e.sess] = e.seq
    return events, rep


# ---------------------------------------------------------------- stdout lines

def parse_tagged(line: str) -> tuple[str, dict[str, str]] | None:
    """'TAG k=v k=v' -> (TAG, {k: v}); None for anything else."""
    line = line.rstrip("\n")
    m = re.match(r"^([A-Z][A-Z0-9_]*) (.*)$", line)
    if m is None:
        return None
    return m.group(1), parse_kv(m.group(2))


# ---------------------------------------------------------------- percentiles

def nearest_rank(sorted_values: list, num: int, den: int):
    """Exact nearest-rank quantile num/den of an ascending list (None if empty)."""
    n = len(sorted_values)
    if n == 0:
        return None
    if not 0 < num <= den:
        raise ValueError("quantile must be in (0, 1]")
    rank = -(-num * n // den)            # ceil without floats
    return sorted_values[rank - 1]


def summarize(values: Iterable) -> dict:
    v = sorted(x for x in values if x is not None)
    out = {"n": len(v)}
    if v:
        out.update(min=v[0], p50=nearest_rank(v, 50, 100), p95=nearest_rank(v, 95, 100),
                   p99=nearest_rank(v, 99, 100), max=v[-1], mean=sum(v) / len(v))
        if len(v) < 100:
            out["note"] = "n < 100: p99 is the maximum or near it; read as a bound, not a stable estimate"
    return out


# ---------------------------------------------------------------- histogram

SUB_BITS = 3
SUB = 1 << SUB_BITS
MAX_EXP = 27
BUCKETS = SUB + (MAX_EXP - SUB_BITS) * SUB          # 200, as oc_lathist
LIMIT_US = 1 << MAX_EXP


def bucket_of(us: int) -> int:
    if us < SUB:
        return us
    if us >= LIMIT_US:
        return BUCKETS
    e = us.bit_length() - 1
    sub = (us >> (e - SUB_BITS)) & (SUB - 1)
    return SUB + (e - SUB_BITS) * SUB + sub


def bucket_lo(i: int) -> int:
    if i < SUB:
        return i
    k = i - SUB
    return (SUB + k % SUB) << (k // SUB)


def bucket_hi(i: int) -> int:
    if i < SUB:
        return i
    return bucket_lo(i) + (1 << ((i - SUB) // SUB)) - 1


class LatHist:
    """Mergeable histogram with oc_lathist semantics."""

    def __init__(self):
        self.count = [0] * BUCKETS
        self.n = self.neg = self.over = 0
        self.max_us = 0
        self.min_us = None

    def add_buckets(self, pairs: dict[int, int]):
        for i, c in pairs.items():
            if not 0 <= i < BUCKETS or c < 0:
                raise ValueError(f"bad bucket {i}:{c}")
            self.count[i] += c

    def add_interval_meta(self, n: int, neg: int, over: int, min_us: int | None, max_us: int):
        self.n += n
        self.neg += neg
        self.over += over
        if n > neg:
            self.max_us = max(self.max_us, max_us)
            if min_us is not None:
                self.min_us = min_us if self.min_us is None else min(self.min_us, min_us)

    def binned(self) -> int:
        return sum(self.count)

    def quantile(self, num: int, den: int):
        """us value, 'over', or None (nothing ranked); oc_lathist_quantile_us semantics."""
        ranked = self.n - self.neg
        if ranked <= 0:
            return None
        rank = -(-num * ranked // den)
        cum = 0
        for i, c in enumerate(self.count):
            cum += c
            if cum >= rank:
                return min(bucket_hi(i), self.max_us)
        return "over"

    def summary(self) -> dict:
        return {"n": self.n, "neg": self.neg, "over": self.over, "min_us": self.min_us,
                "p50_us": self.quantile(50, 100), "p95_us": self.quantile(95, 100),
                "p99_us": self.quantile(99, 100), "max_us": self.max_us if self.n > self.neg else None}


def parse_buckets(payload: str) -> dict[int, int]:
    out: dict[int, int] = {}
    if payload == "":
        return out
    for tok in payload.split(","):
        i, c = tok.split(":")
        i, c = int(i), int(c)
        if i in out:
            raise ValueError(f"bucket {i} repeated")
        out[i] = c
    return out


NO_SESSION = "-"


def session_of(kv: dict, current: str) -> str:
    """Supervisor session tracking for role stdout (C3, review R5). Children's
    report lines carry no session; every READY line does (session=<hex16>),
    and all processes of one supervisor run share it, so a line belongs to the
    session of the latest READY before it. Lines before any READY get "-"."""
    return kv.get("session", current)


@dataclasses.dataclass
class Interval:
    key: tuple                    # (session, hub_inst, src, iv)
    meta: dict
    parts: dict = dataclasses.field(default_factory=dict)   # part number -> payload
    problems: list = dataclasses.field(default_factory=list)

    @property
    def complete(self) -> bool:
        return not self.problems


def collect_latency(lines: Iterable[str]) -> tuple[list[Interval], dict]:
    """Groups SAMPLAT/SAMPLATB lines into validated intervals.

    An interval is usable only if its SAMPLAT line and every SAMPLATB part are
    present, identities agree, and bucket counts + over + neg == n. Missing
    intervals (iv gaps within one hub process), orphan parts and duplicates are
    reported, never silently merged."""
    ivs: dict[tuple, Interval] = {}
    orphans: dict[tuple, dict] = defaultdict(dict)
    report = {"samplat": 0, "samplatb": 0, "malformed": 0, "duplicates": 0, "orphan_parts": 0, "iv_gaps": [],
              "incomplete": 0, "percentile_mismatch": 0}
    sess = NO_SESSION
    for line in lines:
        t = parse_tagged(line)
        if t is None:
            continue
        tag, kv = t
        if tag == "READY":
            sess = session_of(kv, sess)
        if tag not in ("SAMPLAT", "SAMPLATB"):
            continue
        try:
            key = (sess, int(kv.get("hub_inst", "0")), kv["src"], int(kv["iv"]))
        except (KeyError, ValueError):
            report["malformed"] += 1
            continue
        if tag == "SAMPLAT":
            report["samplat"] += 1
            if key in ivs:
                report["duplicates"] += 1
                continue
            ivs[key] = Interval(key=key, meta=kv)
        else:
            report["samplatb"] += 1
            k, _, total = kv.get("part", "").partition("/")
            try:
                k = int(k)
                total = int(total)
            except ValueError:
                report["malformed"] += 1
                continue
            if k in orphans[key]:
                report["duplicates"] += 1
                continue
            orphans[key][k] = (total, kv.get("b", ""), kv.get("inst"), kv.get("gen"))
    for key, parts in orphans.items():
        if key not in ivs:
            report["orphan_parts"] += len(parts)
            continue
        iv = ivs[key]
        for k, (total, payload, inst, gen) in parts.items():
            if total != int(iv.meta.get("parts", -1)):
                iv.problems.append("part_total_mismatch")
            if inst != iv.meta.get("inst") or gen != iv.meta.get("gen"):
                iv.problems.append("identity_mismatch")
            iv.parts[k] = payload
    for iv in ivs.values():
        want = int(iv.meta.get("parts", 0))
        if sorted(iv.parts) != list(range(1, want + 1)):
            iv.problems.append("missing_parts")
            continue
        try:
            b: dict[int, int] = {}
            for k in sorted(iv.parts):
                for i, c in parse_buckets(iv.parts[k]).items():
                    if i in b:
                        raise ValueError("bucket repeated across parts")
                    b[i] = c
        except ValueError:
            iv.problems.append("bad_buckets")
            continue
        n, neg, over = int(iv.meta["n"]), int(iv.meta["neg"]), int(iv.meta["over"])
        if sum(b.values()) + neg + over != n:
            iv.problems.append("count_mismatch")
            continue
        iv.meta["_buckets"] = b
        # cross-check: the C percentiles must equal the Python ones on the same buckets
        h = LatHist()
        h.add_buckets(b)
        h.add_interval_meta(n, neg, over, int(iv.meta["min_us"]), int(iv.meta["max_us"]))
        for q, f in ((50, "p50_us"), (95, "p95_us"), (99, "p99_us")):
            mine = h.quantile(q, 100)
            mine = "-" if mine is None else str(mine)
            if mine != iv.meta.get(f):
                iv.problems.append(f"percentile_mismatch_{f}")
                report["percentile_mismatch"] += 1
    by_stream: dict[tuple, list[int]] = defaultdict(list)
    for (ses, hub, src, n) in ivs:
        by_stream[(ses, hub, src)].append(n)
    for (ses, hub, src), ns in sorted(by_stream.items()):
        ns.sort()
        expect = 1
        for n in ns:
            if n != expect:
                report["iv_gaps"].append([ses, hub, src, expect, n - 1])
            expect = n + 1
    out = sorted(ivs.values(), key=lambda x: x.key)
    report["incomplete"] = sum(1 for x in out if not x.complete)
    return out, report


def aggregate_latency(intervals: list[Interval], src: str | None = None, t_from_us: int | None = None,
                      t_to_us: int | None = None) -> tuple[LatHist, dict]:
    """Merges complete intervals fully inside [t_from_us, t_to_us] (CLOCK_MONOTONIC us)."""
    h = LatHist()
    used = excluded_incomplete = straddling = 0
    for iv in intervals:
        if src is not None and iv.key[2] != src:
            continue
        a, b = int(iv.meta["first_rx_us"]), int(iv.meta["last_rx_us"])
        if (t_from_us is not None and a < t_from_us) or (t_to_us is not None and b > t_to_us):
            inside = (t_from_us is None or b >= t_from_us) and (t_to_us is None or a <= t_to_us)
            straddling += 1 if inside else 0
            continue
        if not iv.complete:
            excluded_incomplete += 1
            continue
        h.add_buckets(iv.meta["_buckets"])
        h.add_interval_meta(int(iv.meta["n"]), int(iv.meta["neg"]), int(iv.meta["over"]),
                            int(iv.meta["min_us"]), int(iv.meta["max_us"]))
        used += 1
    return h, {"intervals_used": used, "excluded_incomplete": excluded_incomplete,
               "excluded_straddling_window": straddling}


# ---------------------------------------------------------------- JSON lines

def read_jsonl(lines: Iterable[str]) -> tuple[list[dict], int]:
    """Records and the number of unparseable lines (never silently ignored)."""
    out, bad = [], 0
    for line in lines:
        line = line.strip()
        if not line:
            continue
        try:
            out.append(json.loads(line))
        except json.JSONDecodeError:
            bad += 1
    return out, bad
