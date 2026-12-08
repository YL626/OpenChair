"""Stage 2C: the graded run requires the EVIDENCED physical PiTFT UI (soak_verdict.physical_ui)."""
import os
import tempfile
import unittest

import soak_verdict
from .synth import Synth


def status(res, cid):
    return next(r["status"] for r in res["checks"] if r["id"] == cid)


class PhysicalUi(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()

    def tearDown(self):
        self.tmp.cleanup()

    def run_synth(self, s: Synth):
        return soak_verdict.evaluate(s.write(os.path.join(self.tmp.name, "run")))

    def test_physical_ui_with_evidence_passes(self):
        res = self.run_synth(Synth())
        self.assertEqual(status(res, "physical_ui"), "PASS")

    def test_cli_is_not_the_physical_ui(self):
        s = Synth()
        s.meta["ui"] = "cli3"
        res = self.run_synth(s)
        self.assertEqual(status(res, "physical_ui"), "FAIL")
        self.assertEqual(status(res, "graded_configuration"), "FAIL")
        self.assertEqual(res["verdict"], "FAIL")

    def test_ui_failure_during_the_run_fails(self):
        s = Synth()
        s.stdout.insert(0, "UI_FAIL reason=display rc=-5 in_eof=0 (UI headless; ...)\n")
        res = self.run_synth(s)
        self.assertEqual(status(res, "physical_ui"), "FAIL")

    def test_missing_ui_start_for_a_hub_instance_is_incomplete(self):
        s = Synth()
        self.assertGreaterEqual(len(s.ui_lines), 2)       # the 40 h hub fault starts a second hub
        s.ui_lines.pop()
        res = self.run_synth(s)
        self.assertEqual(status(res, "physical_ui"), "INCOMPLETE")
        self.assertNotEqual(res["verdict"], "PASS")

    def test_other_mode_ui_start_fails(self):
        s = Synth()
        s.ui_lines[0] = s.ui_lines[0].replace("mode=pitft3", "mode=cli3")
        self.assertEqual(status(self.run_synth(s), "physical_ui"), "FAIL")

    def test_approved_headless_deviation_is_reported_as_such(self):
        s = Synth()
        s.meta["ui"] = None
        s.meta["headless_approved"] = True
        res = self.run_synth(s)
        self.assertEqual(status(res, "physical_ui"), "PASS")
        d = next(r["detail"] for r in res["checks"] if r["id"] == "physical_ui")
        self.assertIn("NOT the physical UI", d["note"])

    def test_rehearsal_reports_review_not_fail(self):
        s = Synth(graded=False)
        s.meta["ui"] = "cli3"
        self.assertEqual(status(self.run_synth(s), "physical_ui"), "REVIEW")


if __name__ == "__main__":
    unittest.main()
