"""oclog: fallback-log parsing, de-duplication, gaps, percentiles, histogram, intervals."""
import unittest

import oclog


def fl(seq, mono, ev, comp="light", inst=1, pid=100, msg="x", sess="00ab"):
    m = "-" if mono is None else f"{mono // 10**9}.{mono % 10**9:09d}"
    i = "-" if inst is None else str(inst)
    p = "-" if pid is None else str(pid)
    return (f"OCFL1 seq={seq} mono={m} wall=1.000 sess={sess} ev={ev} comp={comp} inst={i} pid={p} "
            f"kind=SYSTEM origin=NONE inj=0 msg={msg}\n")


class FlogParse(unittest.TestCase):
    def test_fields(self):
        e = oclog.parse_flog_line(fl(3, 12_000_000_123, "CHILD_EXIT", msg="status=signal:9 ready=1"))
        self.assertEqual((e.seq, e.mono_ns, e.ev, e.comp, e.inst, e.pid), (3, 12_000_000_123, "CHILD_EXIT", "light", 1, 100))
        self.assertEqual(e.kv, {"status": "signal:9", "ready": "1"})

    def test_dashes(self):
        e = oclog.parse_flog_line(fl(0, None, "SPAWN", inst=None, pid=None))
        self.assertIsNone(e.mono_ns)
        self.assertIsNone(e.inst)
        self.assertIsNone(e.pid)

    def test_msg_with_spaces_and_equals(self):
        e = oclog.parse_flog_line(fl(1, 1, "SPAWN", msg="role=light exec=ok (spawn success is not readiness)"))
        self.assertEqual(e.kv["role"], "light")
        self.assertTrue(e.msg.endswith("readiness)"))

    def test_mono_parse(self):
        self.assertEqual(oclog.parse_mono("19070.314664759"), 19070314664759)
        self.assertIsNone(oclog.parse_mono("-"))


class FlogRead(unittest.TestCase):
    def test_dedup_conflict_gap_prefix_order(self):
        lines = [fl(2, 30, "B"), fl(1, 20, "A"), fl(2, 30, "B"),     # identical duplicate
                 fl(1, 20, "DIFFERENT"),                              # conflicting identity
                 fl(5, 60, "C"), "noise line\n", "OCFL1 broken\n", fl(6, None, "D")]
        ev, rep = oclog.read_flog(lines)
        self.assertEqual([e.seq for e in ev], [1, 2, 5, 6])          # ordered by seq, not file order
        self.assertEqual(ev[0].ev, "A")                               # first copy kept
        self.assertEqual(rep.duplicates, 1)
        self.assertEqual(rep.conflicts, [{"sess": "00ab", "seq": 1}])
        self.assertEqual(rep.seq_gaps, [["00ab", 2, 5]])
        self.assertEqual(rep.missing_prefix, [["00ab", 1]])
        self.assertEqual((rep.other_lines, rep.malformed, rep.no_mono), (1, 1, 1))

    def test_sessions_kept_apart(self):
        ev, rep = oclog.read_flog([fl(0, 1, "A", sess="01"), fl(0, 2, "A", sess="02"), fl(1, 3, "B", sess="01")])
        self.assertEqual(len(ev), 3)
        self.assertEqual(rep.sessions, ["01", "02"])
        self.assertEqual(rep.seq_gaps, [])


class Percentiles(unittest.TestCase):
    def test_nearest_rank(self):
        v = list(range(1, 11))
        self.assertEqual(oclog.nearest_rank(v, 50, 100), 5)
        self.assertEqual(oclog.nearest_rank(v, 95, 100), 10)          # ceil(9.5)
        self.assertEqual(oclog.nearest_rank(v, 11, 100), 2)           # ceil(1.1)
        self.assertEqual(oclog.nearest_rank(v, 1, 1), 10)
        self.assertIsNone(oclog.nearest_rank([], 1, 2))
        with self.assertRaises(ValueError):
            oclog.nearest_rank(v, 0, 2)

    def test_summarize(self):
        s = oclog.summarize([3.0, None, 1.0, 2.0])
        self.assertEqual((s["n"], s["min"], s["p50"], s["max"]), (3, 1.0, 2.0, 3.0))
        self.assertIn("note", s)
        self.assertEqual(oclog.summarize([]), {"n": 0})
        self.assertNotIn("note", oclog.summarize(range(100)))


class Histogram(unittest.TestCase):
    def test_layout_matches_oc_lathist(self):
        self.assertEqual(oclog.BUCKETS, 200)
        self.assertEqual(oclog.bucket_hi(199), (1 << 27) - 1)
        for v in range(16):
            self.assertEqual(oclog.bucket_lo(oclog.bucket_of(v)), v)
        for i in range(oclog.BUCKETS - 1):
            self.assertEqual(oclog.bucket_lo(i + 1), oclog.bucket_hi(i) + 1)
            self.assertEqual(oclog.bucket_of(oclog.bucket_lo(i)), i)
        self.assertEqual(oclog.bucket_of(1 << 27), oclog.BUCKETS)
        self.assertEqual((oclog.bucket_lo(oclog.bucket_of(40)), oclog.bucket_hi(oclog.bucket_of(40))), (40, 43))

    def test_quantile_over_and_none(self):
        h = oclog.LatHist()
        self.assertIsNone(h.quantile(1, 2))
        h.add_buckets({oclog.bucket_of(40): 1})
        h.add_interval_meta(n=4, neg=1, over=2, min_us=40, max_us=1 << 28)
        self.assertEqual(h.quantile(1, 3), 43)
        self.assertEqual(h.quantile(1, 2), "over")
        with self.assertRaises(ValueError):
            h.add_buckets({200: 1})


# Real hub output (S10.3 host run, light iv=2): the Python percentiles must equal the C ones.
REAL = [
    "SAMPLAT src=light inst=1 gen=1 iv=2 why=period first_rx_us=103110542889 last_rx_us=103111523229 n=50 neg=0 "
    "over=0 min_us=31 p50_us=43 p95_us=71 p99_us=76 max_us=76 sum_us=2274 parts=1 hub_inst=0",
    "SAMPLATB src=light inst=1 gen=1 iv=2 hub_inst=0 part=1/1 b=23:2,24:1,25:5,26:23,27:6,28:3,29:2,30:2,31:3,32:1,33:2",
]


def lat(iv, n=3, parts=1, first=100, last=200, src="light", inst=1, hub=0, b="20:3", pmeta=None, neg=0, over=0):
    h = oclog.LatHist()
    bb = oclog.parse_buckets(b) if b else {}
    h.add_buckets(bb)
    h.add_interval_meta(n, neg, over, 20, 20)
    q = lambda x: "-" if x is None else str(x)  # noqa: E731
    p = pmeta or (q(h.quantile(50, 100)), q(h.quantile(95, 100)), q(h.quantile(99, 100)))
    return (f"SAMPLAT src={src} inst={inst} gen=1 iv={iv} why=period first_rx_us={first} last_rx_us={last} n={n} "
            f"neg={neg} over={over} min_us=20 p50_us={p[0]} p95_us={p[1]} p99_us={p[2]} max_us=20 sum_us=60 "
            f"parts={parts} hub_inst={hub}")


def latb(iv, part="1/1", b="20:3", src="light", inst=1, hub=0):
    return f"SAMPLATB src={src} inst={inst} gen=1 iv={iv} hub_inst={hub} part={part} b={b}"


class Intervals(unittest.TestCase):
    def test_real_hub_lines(self):
        ivs, rep = oclog.collect_latency(REAL)
        self.assertEqual(rep["percentile_mismatch"], 0)
        self.assertTrue(ivs[0].complete)
        h, info = oclog.aggregate_latency(ivs, "light")
        self.assertEqual((h.n, h.quantile(50, 100), h.quantile(99, 100), h.max_us), (50, 43, 76, 76))

    def test_problems_detected_not_merged(self):
        lines = [lat(1), latb(1),
                 lat(2, parts=2), latb(2, "1/2"),                    # part 2 missing
                 lat(4), latb(4), lat(4),                             # iv 3 missing; duplicate SAMPLAT
                 lat(5, n=9), latb(5),                                # bucket counts != n
                 latb(9),                                             # orphan part
                 lat(6), latb(6, inst=2),                             # identity mismatch
                 lat(7, pmeta=("1", "1", "1")), latb(7)]              # C/Python percentile mismatch
        ivs, rep = oclog.collect_latency(lines)
        bad = {iv.key[3]: iv.problems for iv in ivs if not iv.complete}
        self.assertIn("missing_parts", bad[2])
        self.assertIn("count_mismatch", bad[5])
        self.assertIn("identity_mismatch", bad[6])
        self.assertTrue(any(p.startswith("percentile_mismatch") for p in bad[7]))
        self.assertEqual(rep["duplicates"], 1)
        self.assertEqual(rep["orphan_parts"], 1)
        self.assertIn(["-", 0, "light", 3, 3], rep["iv_gaps"])     # no READY line: session unknown
        h, info = oclog.aggregate_latency(ivs, "light")
        self.assertEqual(h.n, 6)                                     # only iv 1 and 4
        self.assertEqual(info["excluded_incomplete"], 4)

    def test_hub_processes_counted_separately(self):
        lines = [lat(1, hub=3), latb(1, hub=3), lat(1, hub=7), latb(1, hub=7), lat(2, hub=7), latb(2, hub=7)]
        ivs, rep = oclog.collect_latency(lines)
        self.assertEqual(rep["iv_gaps"], [])
        self.assertEqual(rep["duplicates"], 0)
        self.assertEqual(len(ivs), 3)

    def test_supervisor_sessions_kept_apart(self):
        # C3 (review R5): hub instance numbers restart in every supervisor session;
        # concatenated stdout of two sessions must not collide.
        s1 = "READY role=hub origin=SIMULATED pid=10 authz=SUPERVISOR session=00000000000000aa inst=3"
        s2 = "READY role=hub origin=SIMULATED pid=20 authz=SUPERVISOR session=00000000000000bb inst=3"
        lines = [s1, lat(1, hub=3), latb(1, hub=3), s2, lat(1, hub=3), latb(1, hub=3), lat(2, hub=3), latb(2, hub=3)]
        ivs, rep = oclog.collect_latency(lines)
        self.assertEqual(rep["duplicates"], 0)
        self.assertEqual(rep["iv_gaps"], [])
        self.assertEqual(sorted(iv.key[0] for iv in ivs), ["00000000000000aa", "00000000000000bb",
                                                          "00000000000000bb"])
        h, info = oclog.aggregate_latency(ivs, "light")
        self.assertEqual((h.n, info["intervals_used"]), (9, 3))

    def test_window_excludes_straddling(self):
        lines = [lat(1, first=100, last=200), latb(1), lat(2, first=250, last=350), latb(2),
                 lat(3, first=400, last=500), latb(3)]
        ivs, _ = oclog.collect_latency(lines)
        h, info = oclog.aggregate_latency(ivs, "light", 240, 450)
        self.assertEqual((info["intervals_used"], info["excluded_straddling_window"]), (1, 1))
        self.assertEqual(h.n, 3)

    def test_neg_and_over_in_counts(self):
        ivs, rep = oclog.collect_latency([lat(1, n=5, neg=1, over=1), latb(1)])
        self.assertTrue(ivs[0].complete, ivs[0].problems)


class Jsonl(unittest.TestCase):
    def test_bad_lines_counted(self):
        recs, bad = oclog.read_jsonl(['{"a": 1}', "", "{broken", '{"b": 2}'])
        self.assertEqual((len(recs), bad), (2, 1))


if __name__ == "__main__":
    unittest.main()
