"""Stage 2B: soak readiness without a distance target, service versus valid-measurement
recovery, and storage finalization in the verdict (synthetic run directories; no processes)."""
import os
import tempfile
import unittest

import ocsoak
import soak_verdict
from .synth import Synth
from .test_runner import args


def status(res, cid):
    return next(r["status"] for r in res["checks"] if r["id"] == cid)


def detail(res, cid):
    return next(r["detail"] for r in res["checks"] if r["id"] == cid)


class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmp.cleanup()

    def run_synth(self, s: Synth, name: str = "run"):
        return soak_verdict.evaluate(s.write(os.path.join(self.tmp.name, name)))

    def fault_row(self, res, fid):
        return next(r for r in detail(res, "all_planned_faults") if r["id"] == fid)


class StorageFinalization(Base):
    """Missing, unconfirmed or failed final storage evidence never passes; exit 0 alone is not
    finalization; summary (STORAGE_FINAL) and direct (STORE_CLOSE) evidence are both needed."""

    def set_final(self, s, msg):
        for e in s.flog:
            if e["ev"] == "STORAGE_FINAL":
                e["msg"] = msg

    def test_confirmed_close_passes(self):
        res = self.run_synth(Synth())
        self.assertEqual(status(res, "storage_finalization"), "PASS")
        self.assertEqual(res["verdict"], "PASS")

    def test_missing_storage_final_is_incomplete(self):
        s = Synth()
        self.assertEqual(s.drop(lambda e: e["ev"] == "STORAGE_FINAL"), 1)
        res = self.run_synth(s)                                    # exit 0, clean SUPERVISOR_STOP
        self.assertEqual(status(res, "storage_finalization"), "INCOMPLETE")
        self.assertNotEqual(res["verdict"], "PASS")

    def test_unconfirmed_is_incomplete(self):
        s = Synth()
        self.set_final(s, "storage=ok status=unconfirmed final_heartbeat=0")
        res = self.run_synth(s)
        self.assertEqual(status(res, "storage_finalization"), "INCOMPLETE")
        self.assertNotEqual(res["verdict"], "PASS")

    def test_closed_without_final_heartbeat_is_incomplete(self):
        s = Synth()
        self.set_final(s, "storage=unknown status=closed final_heartbeat=0")
        self.assertEqual(status(self.run_synth(s), "storage_finalization"), "INCOMPLETE")

    def test_failed_finalization_fails(self):
        s = Synth()
        self.set_final(s, "storage=failed status=failed final_heartbeat=1")
        res = self.run_synth(s)
        self.assertEqual(status(res, "storage_finalization"), "FAIL")
        self.assertEqual(res["verdict"], "FAIL")

    def test_store_fail_during_run_fails(self):
        s = Synth()
        s.ev(s.start + 3600, "STORE_FAIL", "hub", s.inst["hub"], s.pid["hub"], "errno=28")
        self.assertEqual(status(self.run_synth(s), "storage_finalization"), "FAIL")

    def test_failed_direct_close_fails(self):
        s = Synth()
        s.stdout = [self.close_line(-5, s.inst["hub"])]
        self.assertEqual(status(self.run_synth(s), "storage_finalization"), "FAIL")

    def test_missing_direct_close_is_incomplete(self):
        s = Synth()
        s.stdout = []
        res = self.run_synth(s)
        self.assertEqual(status(res, "storage_finalization"), "INCOMPLETE")   # summary alone is not enough

    def close_line(self, rc, inst):
        return f"STORE_CLOSE rc={rc} diag_saved=0 diag_unsaved=0 diag_quota=0 inst={inst}\n"

    def test_close_from_an_earlier_hub_instance_is_not_evidence(self):
        s = Synth()                                                # review finding 1: stale close
        s.stdout = [self.close_line(0, s.inst["hub"] - 1)]         # final hub killed before closing
        res = self.run_synth(s)
        self.assertEqual(status(res, "storage_finalization"), "INCOMPLETE")
        self.assertNotEqual(res["verdict"], "PASS")

    def test_close_without_instance_is_not_evidence(self):
        s = Synth()
        s.stdout = ["STORE_CLOSE rc=0 diag_saved=0 diag_unsaved=0 diag_quota=0\n"]
        self.assertEqual(status(self.run_synth(s), "storage_finalization"), "INCOMPLETE")

    def test_earlier_failed_close_is_not_masked(self):
        s = Synth()
        s.stdout = [self.close_line(-5, s.inst["hub"] - 1), self.close_line(0, s.inst["hub"])]
        self.assertEqual(status(self.run_synth(s), "storage_finalization"), "FAIL")

    def test_refused_results_are_surfaced(self):
        s = Synth()
        s.stdout = [f"STORE_CLOSE rc=0 diag_saved=1 diag_unsaved=2 diag_quota=2 inst={s.inst['hub']}\n"]
        res = self.run_synth(s)
        self.assertEqual(status(res, "storage_finalization"), "PASS")   # capacity is not a failure
        self.assertEqual(detail(res, "storage_finalization")["diag_quota"], 2)

    def test_na_with_a_configured_store_fails(self):
        s = Synth()
        self.set_final(s, "storage=n/a status=n/a final_heartbeat=0")
        self.assertEqual(status(self.run_synth(s), "storage_finalization"), "FAIL")


class RecoveryLevels(Base):
    """Service recovery is always required; valid-measurement recovery per the workload."""

    def test_no_target_rehearsal_recovers_distance_by_service(self):
        s = Synth(graded=False, workload="no-target", distance_target=False)
        res = self.run_synth(s)
        row = self.fault_row(res, "f2")                            # distance crash
        self.assertEqual(row["outcome"], "RECOVERED")
        self.assertEqual(row["recovery_level"], "service")         # never claimed as valid recovery
        self.assertIsNone(row["valid_ms"])
        self.assertTrue(row["restored"])
        light = self.fault_row(res, "f1")
        self.assertEqual(light["recovery_level"], "valid+service")
        self.assertEqual(status(res, "all_planned_faults"), "PASS")
        self.assertEqual(res["verdict"], "REHEARSAL-PASS")

    def test_no_target_still_requires_valid_light_recovery(self):
        """The no-target workload relaxes DISTANCE validity only: a light fault whose replacement
        never delivers a valid light measurement is not recovered, even with service=ok."""
        s = Synth(graded=False, workload="no-target", distance_target=False)
        f1 = s.start + 8 * 3600                                    # GRADED_SCHEDULE f1: light crash
        n = s.drop(lambda e: e["ev"] == "SENSOR_VALID" and e["comp"] == "light" and f1 < e["t"] < f1 + 10)
        self.assertEqual(n, 1)
        res = self.run_synth(s)
        row = self.fault_row(res, "f1")
        self.assertEqual(row["outcome"], "NOT_RECOVERED")
        self.assertIn("valid", row["missing"])
        self.assertNotIn("service", row["missing"])                # service alone is not recovery
        self.assertEqual(status(res, "all_planned_faults"), "FAIL")
        self.assertNotEqual(res["verdict"], "REHEARSAL-PASS")

    def test_fixed_target_requires_valid_distance_recovery(self):
        s = Synth(distance_target=False)                           # graded, fixed-target, target missing
        res = self.run_synth(s)
        row = self.fault_row(res, "f2")
        self.assertEqual(row["outcome"], "NOT_RECOVERED")
        self.assertIn("valid", row["missing"])
        self.assertEqual(status(res, "all_planned_faults"), "FAIL")

    def test_undeclared_workload_is_held_to_fixed_target(self):
        s = Synth(graded=False, workload=None, distance_target=False)
        self.assertEqual(self.fault_row(self.run_synth(s), "f2")["outcome"], "NOT_RECOVERED")

    def test_valid_without_service_is_not_recovered(self):
        s = Synth()
        f2 = s.start + 20 * 3600 + 1.3                             # the SYSTEM_STATE after f2's replacement
        n = s.drop(lambda e: e["ev"] == "SYSTEM_STATE" and abs(e["t"] - f2) < 0.01)
        self.assertEqual(n, 1)
        row = self.fault_row(self.run_synth(s), "f2")
        self.assertEqual(row["outcome"], "NOT_RECOVERED")
        self.assertEqual(row["missing"], ["service"])

    def test_graded_configuration_requires_the_graded_workload(self):
        s = Synth(workload="no-target")
        self.assertEqual(status(self.run_synth(s), "graded_configuration"), "FAIL")
        s = Synth(workload=None)
        self.assertEqual(status(self.run_synth(s, "run2"), "graded_configuration"), "FAIL")


class Readiness(unittest.TestCase):
    """Fault injection waits for the workload's readiness tokens, not for `complete`."""

    class Ev:
        def __init__(self, msg, mono_ns=None):
            self.msg, self.mono_ns, self.ev = msg, mono_ns, "SYSTEM_STATE"

    NO_TARGET = ("hub=READY light=READY distance=READY pipeline_l=1 pipeline_d=1 valid_l=1 valid_d=0 storage=ok "
                 "partial reader_l=ok reader_d=ok service=ok")
    FULL = NO_TARGET.replace("valid_d=0", "valid_d=1").replace("partial", "complete")

    def runner(self, workload, state):
        r = ocsoak.Runner.__new__(ocsoak.Runner)                   # readiness logic only
        r.meta = {"workload": workload} if workload else {}
        r.last_state = self.Ev(state)
        r.recent = []
        return r

    def test_no_target_device_is_ready_for_a_no_target_workload(self):
        self.assertTrue(self.runner("no-target", self.NO_TARGET).system_ready(10**9))

    def test_fixed_target_needs_both_valid(self):
        self.assertFalse(self.runner("fixed-target", self.NO_TARGET).system_ready(10**9))
        self.assertTrue(self.runner("fixed-target", self.FULL).system_ready(10**9))
        self.assertFalse(self.runner(None, self.NO_TARGET).system_ready(10**9))   # undeclared: strongest

    def test_complete_without_service_is_not_ready(self):
        old = "hub=READY light=READY distance=READY pipeline_l=1 pipeline_d=1 valid_l=1 valid_d=1 storage=ok complete"
        self.assertFalse(self.runner("fixed-target", old).system_ready(10**9))
        failing = self.FULL.replace("reader_d=ok service=ok", "reader_d=failing service=partial")
        self.assertFalse(self.runner("fixed-target", failing).system_ready(10**9))

    def test_tokens_are_whole_words(self):
        self.assertFalse(ocsoak.state_has("service=okay valid_l=1", ("service=ok",)))
        self.assertFalse(ocsoak.state_has("xservice=ok", ("service=ok",)))

    def test_settle_window_still_applies(self):
        r = self.runner("no-target", self.NO_TARGET)
        r.recent = [self.Ev("x", ocsoak.mono_ns())]
        self.assertFalse(r.system_ready(60 * 10**9))


class WorkloadPlan(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.envf = os.path.join(self.tmp.name, "env")
        with open(self.envf, "w") as f:
            f.write("OC_EXE=/x/openchair\nOC_INPUT=live\nOC_RUNTIME_DIR=/x/run\nOC_LOG_DIR=/x/log\n"
                    "OC_STORE_DIR=/x/store\nOC_LOCK=/x/lock\nOC_UI=pitft3\nOC_UI_FB=/dev/fb1\n"
                    "OC_UI_GPIO=/dev/gpiochip0:UP=1,DOWN=2,ENTER=3:active-low:pull-up\n")

    def tearDown(self):
        self.tmp.cleanup()

    def test_graded_defaults_to_and_requires_fixed_target(self):
        p = ocsoak.plan(args(mode="graded", env=self.envf, expected_bytes_per_hour=1e6))
        self.assertEqual(p["workload"], "fixed-target")
        with self.assertRaises(ValueError) as cm:
            ocsoak.plan(args(mode="graded", env=self.envf, expected_bytes_per_hour=1e6, workload="no-target"))
        self.assertIn("fixed-target", str(cm.exception))

    def test_rehearsal_may_declare_no_target(self):
        self.assertEqual(ocsoak.plan(args(env=self.envf, workload="no-target"))["workload"], "no-target")

    def test_unknown_workload_refused(self):
        with self.assertRaises(ValueError):
            ocsoak.plan(args(env=self.envf, workload="moving-target"))


if __name__ == "__main__":
    unittest.main()
