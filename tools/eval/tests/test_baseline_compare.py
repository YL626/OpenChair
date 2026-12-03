"""baseline_compare analysis on synthetic run directories (no processes)."""
import json
import os
import tempfile
import unittest

import baseline_compare as bc

S = 10**9


def samplat(src, first_s, last_s, n=20, hub_inst=1):
    return (f"SAMPLAT src={src} inst=2 gen=1 iv=1 why=stat first_rx_us={int(first_s * 1e6)} "
            f"last_rx_us={int(last_s * 1e6)} n={n} neg=0 over=0 min_us=1 p50_us=1 p95_us=1 p99_us=1 max_us=1 "
            f"sum_us=1 parts=1 hub_inst={hub_inst}\n")


class Analysis(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.d = self.tmp.name

    def tearDown(self):
        self.tmp.cleanup()

    def write(self, lines, restarter=()):
        with open(os.path.join(self.d, "stdout.txt"), "w") as f:
            f.writelines(lines)
        with open(os.path.join(self.d, "restarter.jsonl"), "w") as f:
            f.writelines(json.dumps(r) + "\n" for r in restarter)

    def test_service_gap_sees_interval_gaps_and_hub_change(self):
        ivs = bc.samplat_intervals([samplat("distance", 9.0, 9.95), samplat("distance", 10.0, 10.95),
                                    samplat("distance", 12.5, 12.95)], "distance")
        g = bc.service_gap_ms(ivs, 10 * S)
        self.assertEqual(g["max_gap_ms"], 1550.0)
        self.assertFalse(g["hub_changed"])
        ivs2 = bc.samplat_intervals(["READY session=aa\n", samplat("distance", 9.0, 9.95),
                                     "READY session=bb\n", samplat("distance", 11.0, 11.95)], "distance")
        self.assertTrue(bc.service_gap_ms(ivs2, 10 * S)["hub_changed"])

    def test_contained_hang_trial(self):
        self.write(["READY session=aa t_ns=1\n",
                    samplat("distance", 9.0, 9.95), samplat("distance", 10.0, 10.95), samplat("distance", 11.0, 11.95),
                    f"BEV ev=FAULT kind=hang src=light inst=1 t_ns={10 * S}\n",
                    f"BEV ev=REC src=light from=READY to=KILLING reason=HANG counted=1 fails=1 delay_ms=0 t_ns={12 * S}\n",
                    f"BEV ev=DETECT src=light inst=1 reason=HANG t_ns={12 * S}\n",
                    f"BEV ev=REC src=light from=KILLING to=BACKOFF reason=REAPED counted=0 fails=0 delay_ms=1000 "
                    f"t_ns={12 * S}\n",
                    f"BEV ev=SPAWN src=light inst=3 t_ns={13 * S}\n",
                    f"BEV ev=SOURCE_VALID src=light inst=3 t_ns={13 * S + 20_000_000}\n"])
        t = bc.analyze_bl(self.d, {})["trials"][0]
        self.assertEqual((t["status"], t["isolation"], t["detect_ms"], t["valid_ms"], t["backoff_ms"]),
                         ("RECOVERED", "isolated", 2000.0, 3020.0, 1000))
        self.assertFalse(t["unaffected_source_interrupted"])
        self.assertTrue(t["hub_survived"])

    def test_undetected_contained_fault_is_not_recovered(self):
        self.write(["READY session=aa t_ns=1\n", f"BEV ev=FAULT kind=hang src=light inst=1 t_ns={10 * S}\n"])
        t = bc.analyze_bl(self.d, {})["trials"][0]
        self.assertEqual((t["status"], t["detect_ms"], t["isolation"]), ("NOT_DETECTED", None, "unclassified"))

    def test_process_fatal_trial_uses_the_restarter_and_the_next_session(self):
        self.write(["READY session=aa t_ns=1\n", samplat("distance", 9.0, 9.9),
                    f"BEV ev=FAULT kind=crash src=light inst=1 t_ns={10 * S}\n",
                    "READY session=bb t_ns=2\n",
                    f"BEV ev=SPAWN src=light inst=1 t_ns={11 * S}\n",
                    f"BEV ev=FIRST_SAMPLE src=distance inst=2 t_ns={11 * S + 50_000_000}\n",
                    f"BEV ev=SOURCE_VALID src=light inst=1 t_ns={11 * S + 20_000_000}\n"],
                   [{"type": "EXIT", "mono_ns": 10 * S + 300_000, "returncode": -9},
                    {"type": "BACKOFF", "mono_ns": 10 * S + 400_000, "delay_ms": 1000}])
        t = bc.analyze_bl(self.d, {})["trials"][0]
        self.assertEqual((t["status"], t["detect_ms"], t["valid_ms"], t["backoff_ms"]), ("RECOVERED", 0.3, 1020.0, 1000))
        self.assertEqual((t["unaffected_outage_ms"], t["unaffected_max_gap_ms_lower_bound"]), (1050.0, 1150.0))
        self.assertTrue(t["unaffected_source_interrupted"])
        self.assertFalse(t["hub_survived"])

    def test_process_fatal_without_replacement_is_not_recovered(self):
        self.write(["READY session=aa t_ns=1\n", f"BEV ev=FAULT kind=crash src=light inst=1 t_ns={10 * S}\n"],
                   [{"type": "EXIT", "mono_ns": 10 * S + 1, "returncode": -9}])
        t = bc.analyze_bl(self.d, {})["trials"][0]
        self.assertEqual((t["status"], t["valid_ms"]), ("NOT_RECOVERED", None))


class Resources(unittest.TestCase):
    """Review F1: a summed CPU figure carries one tick of uncertainty per process."""

    def test_total_cpu_uncertainty_scales_with_the_process_count(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "monitor.jsonl"), "w") as f:
                for pid in (11, 12, 13, 14):
                    for t, ticks in ((0, 0), (50, 2)):
                        f.write(json.dumps({"type": "proc", "pid": pid, "starttime": 1, "role": "r",
                                            "mono_ns": t * S, "utime": ticks, "stime": 0, "rss_kib": 1000,
                                            "threads": 1, "fds": 3}) + "\n")
            open(os.path.join(d, "pss.jsonl"), "w").close()
            r = bc.resources(d, 0, 50 * S)
        tick = 100.0 / bc.ocmon.CLK_TCK / 50
        self.assertAlmostEqual(r["cpu_tick_resolution_pct"], round(tick, 3))
        self.assertAlmostEqual(r["cpu_total_uncertainty_pct"], round(4 * tick, 3))
        self.assertAlmostEqual(r["cpu_pct_total"], round(100.0 * 8 / bc.ocmon.CLK_TCK / 50, 3))


if __name__ == "__main__":
    unittest.main()
