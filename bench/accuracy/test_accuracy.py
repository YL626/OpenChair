"""S10.6 harness tests without the C binary: generator ground truth and the
summarizer's scoring, denominators and integrity checks (synthetic raw lines)."""
import json
import os
import tempfile
import unittest

import accuracy as A

# keys the C harness accepts (bench/accuracy/oc_accuracy.c KEYS + groups/alt/seed)
HARNESS_KEYS = {"id", "seed", "groups", "alt", "alt_cycle", "cycles", "on", "gap", "ggap", "cgap", "tjit",
                "lead", "phase", "dur", "dark", "amp", "noise", "ramp", "spike_every", "spike_amp",
                "ldrop_at", "ldrop_len", "lstop_at", "ldown_at", "ldelay_at", "ldelay", "dmm", "dnoise",
                "dper", "dmove_at", "dmove_mm", "ddrift_dmmps", "ddrop_at", "ddrop_len", "dstop_at",
                "ddown_at", "ddelay_at", "ddelay", "labsent", "dabsent"}


def exp_item(tid, cls, pattern=None, code_id=None, reasons=("NONE",), family="f", signal="s", position="p"):
    e = {"class": cls, "reasons": list(reasons)}
    if cls in ("MATCH", "UNKNOWN", "EDGE"):
        e["pattern"] = pattern
        e["code_id"] = code_id
        e["outcomes"] = ["TEST_MATCH" if code_id else "UNKNOWN_PATTERN"]
    else:
        e["outcomes"] = sorted({"SENSOR_FAILURE" if r in A.SENSOR_FAILURE_REASONS else "RETRY" for r in reasons})
    if cls == "EDGE":
        e["sweep"] = {"key": "on", "value_ms": 100, "band_ms": [100, 400]}
    return {"id": tid, "family": family, "signal": signal, "position": position, "expected": e, "params": {}}


HDR = "HARNESS tool=oc_accuracy input=SIMULATED fixture=0xF0AC profile_digest=0x1 calibration_validated=0\n"


def res(tid, outcome, pattern="-", code_id="-", reason="NONE"):
    return f"RES id={tid} outcome={outcome} pattern={pattern} code_id={code_id} fusion_reason={reason}\n"


class Generator(unittest.TestCase):
    def setUp(self):
        self.items = A.generate(370)

    def test_reproducible_and_seed_dependent(self):
        self.assertEqual(json.dumps(A.generate(370)), json.dumps(self.items))
        self.assertNotEqual(json.dumps(A.generate(371)), json.dumps(self.items))

    def test_every_required_category_is_present(self):
        fams = {it["family"] for it in self.items}
        for f in ("clean", "timing_within", "timing_beyond", "low_contrast_sufficient",
                  "low_contrast_insufficient", "noise_moderate", "noise_heavy", "saturation_led",
                  "saturation_ambient", "missing_light", "missing_distance", "light_stops", "light_down",
                  "distance_stops", "distance_down", "insufficient_agreement", "conflicting_cycles",
                  "position_unstable", "position_out_of_range", "movement", "drift_over", "drift_within",
                  "stale_light", "stale_distance", "light_unavailable", "distance_unavailable", "band_edge"):
            self.assertIn(f, fams)
        # every listed code and every unlisted pattern appears as an expected accept
        acc = {(it["expected"]["class"], it["expected"]["pattern"]) for it in self.items
               if it["expected"]["class"] in A.ACCEPT_CLASSES}
        for k in A.KNOWN:
            self.assertIn(("MATCH", A.pat_str(k)), acc)
        for u in A.UNKNOWN:
            self.assertIn(("UNKNOWN", A.pat_str(u)), acc)

    def test_expected_classes_follow_the_table_not_the_decoder(self):
        for it in self.items:
            e = it["expected"]
            if e["class"] == "MATCH":
                self.assertEqual(A.KNOWN[tuple(int(x) for x in e["pattern"].split(","))], e["code_id"])
            elif e["class"] == "UNKNOWN":
                self.assertNotIn(tuple(int(x) for x in e["pattern"].split(",")), A.KNOWN)
            elif e["class"] == "REJECT":
                for r in e["reasons"]:
                    want = "SENSOR_FAILURE" if r in A.SENSOR_FAILURE_REASONS else "RETRY"
                    self.assertIn(want, e["outcomes"])

    def test_timing_margins(self):
        bands = A.PROFILE
        for it in self.items:
            p = it["params"]
            if it["family"] == "timing_within":
                for k in ("on", "gap", "ggap", "cgap"):
                    lo, hi = bands[k]
                    self.assertGreaterEqual(p[k] - p["tjit"], lo + A.MARGIN_MS, it)
                    self.assertLessEqual(p[k] + p["tjit"], hi - A.MARGIN_MS, it)
            if it["family"] == "timing_beyond":
                k = {"on_long": "on", "on_short": "on", "gap_between_bands": "gap",
                     "group_gap_between_bands": "ggap", "cycle_gap_too_long": "cgap"}[
                    it["signal"].removeprefix("timing_beyond_")]
                v = p[k]
                # outside every band by more than the margin
                for lo, hi in bands.values():
                    self.assertTrue(v < lo - A.MARGIN_MS or v > hi + A.MARGIN_MS or
                                    (k == "on" and (lo, hi) != bands["on"]), (it, lo, hi))
                if k != "on":
                    for lo, hi in bands.values():
                        self.assertFalse(lo - A.MARGIN_MS <= v <= hi + A.MARGIN_MS, it)

    def test_expected_accepts_fit_the_capture_window(self):
        for it in self.items:
            if it["expected"]["class"] in A.ACCEPT_CLASSES:
                p = it["params"]
                pat = [int(x) for x in p["groups"].split(",")]
                cl = A.cycle_len_ms(pat, p["on"], p["gap"], p["ggap"], p["cgap"], p.get("tjit", 0))
                self.assertLessEqual(p["lead"] + 4 * cl + A.PROFILE["cgap"][0], A.CAPTURE_MAX_MS - 2000)

    def test_scenario_lines_carry_no_ground_truth(self):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, "g")
            A.write_generated(self.items, out, 370)
            with open(os.path.join(out, "scenarios.txt")) as f:
                lines = f.read().splitlines()
        self.assertEqual(len(lines), len(self.items))
        for i, ln in enumerate(lines, 1):
            keys = [t.split("=", 1)[0] for t in ln.split()]
            self.assertTrue(set(keys) <= HARNESS_KEYS, set(keys) - HARNESS_KEYS)
            self.assertEqual(len(keys), len(set(keys)))
            self.assertTrue(ln.startswith(f"id={i} "))

    def test_refuses_an_existing_output_directory(self):
        with tempfile.TemporaryDirectory() as d:
            with self.assertRaises(FileExistsError):
                A.write_generated(self.items, d, 370)


class Scoring(unittest.TestCase):
    def test_all_correct(self):
        exp = [exp_item(1, "MATCH", "2,3", "F-2-3"), exp_item(2, "UNKNOWN", "3,2"),
               exp_item(3, "REJECT", reasons=("OPTICAL",))]
        raw = [HDR, res(1, "TEST_MATCH", "2,3", "F-2-3"), res(2, "UNKNOWN_PATTERN", "3,2"),
               res(3, "RETRY", reason="OPTICAL")]
        s = A.summarize(exp, raw)
        m = s["metrics"]
        self.assertEqual(s["integrity_problems"], [])
        self.assertEqual((m["accuracy"]["num"], m["accuracy"]["den"]), (3, 3))
        self.assertEqual(m["rejection_reason_agreement"]["rate"], 1.0)
        self.assertEqual(s["confusion"]["matrix"]["MATCH"]["MATCH:pattern_ok"], 1)
        self.assertEqual(s["confusion"]["matrix"]["UNKNOWN"]["UNKNOWN:pattern_ok"], 1)

    def test_missing_error_and_no_result_stay_in_the_denominators(self):
        exp = [exp_item(1, "MATCH", "2,3", "F-2-3"), exp_item(2, "MATCH", "2,3", "F-2-3"),
               exp_item(3, "REJECT", reasons=("OPTICAL",))]
        raw = [HDR, 'ERR line=2 why="unknown key"\n', "RES id=3 outcome=NONE pattern=- code_id=-\n"]
        s = A.summarize(exp, raw)
        m = s["metrics"]
        self.assertEqual((m["accuracy"]["num"], m["accuracy"]["den"]), (0, 3))
        self.assertEqual((m["inconclusive_rate"]["num"], m["inconclusive_rate"]["den"]), (3, 3))
        self.assertEqual(m["inconclusive_by_class"]["MISSING"], 1)
        self.assertEqual(m["inconclusive_by_class"]["HARNESS_ERROR"], 1)
        self.assertEqual(m["inconclusive_by_class"]["NO_RESULT"], 1)
        self.assertEqual(m["false_rejection_rate"]["num"], 0)        # inconclusive is not a rejection
        self.assertEqual(m["correct_rejection_rate"]["num"], 0)

    def test_incorrect_outcomes(self):
        exp = [exp_item(1, "MATCH", "2,3", "F-2-3"), exp_item(2, "REJECT", reasons=("POSITION",)),
               exp_item(3, "MATCH", "2,3", "F-2-3"), exp_item(4, "MATCH", "1,4", "F-1-4"),
               exp_item(5, "UNKNOWN", "3,2")]
        raw = [HDR, res(1, "TEST_MATCH", "3,2", "-"),                 # wrong pattern
               res(2, "TEST_MATCH", "2,3", "F-2-3"),                    # accepted an expected rejection
               res(3, "UNKNOWN_PATTERN", "2,3"),                        # right pattern, wrong lookup
               res(4, "SENSOR_FAILURE", reason="OPTICAL_SILENT"),       # false rejection
               res(5, "DIAGNOSED", "3,2", "X")]                         # impossible for SIMULATED input
        s = A.summarize(exp, raw)
        v = {t["id"]: t["verdict"] for t in s["trials"]}
        self.assertEqual(v, {1: "WRONG_PATTERN", 2: "INCORRECT_ACCEPTANCE", 3: "LOOKUP_ERROR",
                             4: "FALSE_REJECTION", 5: "LOOKUP_ERROR"})
        m = s["metrics"]
        self.assertEqual((m["incorrect_acceptance_rate"]["num"], m["incorrect_acceptance_rate"]["den"]), (1, 1))
        self.assertEqual((m["wrong_pattern_rate"]["num"], m["wrong_pattern_rate"]["den"]), (1, 4))
        self.assertEqual((m["false_rejection_rate"]["num"], m["false_rejection_rate"]["den"]), (1, 4))
        self.assertEqual(m["unsafe_outputs_all_trials"]["num"], 4)
        self.assertEqual(m["controller_diagnosis_verification"]["diagnosed_outcomes_observed"], 1)
        self.assertEqual(s["confusion"]["matrix"]["UNKNOWN"]["INTEGRITY"], 1)
        self.assertEqual(len(s["nonconforming"]), 5)

    def test_reason_disagreement_is_reported_not_hidden(self):
        exp = [exp_item(1, "REJECT", reasons=("DISTANCE_LOST",))]
        s = A.summarize(exp, [HDR, res(1, "RETRY", reason="OPTICAL")])
        self.assertEqual(s["trials"][0]["verdict"], "CORRECT_REJECTION")
        self.assertEqual(s["metrics"]["rejection_reason_agreement"]["num"], 0)
        self.assertEqual(s["metrics"]["rejection_outcome_agreement"]["num"], 0)
        self.assertEqual(len(s["reason_disagreements"]), 1)

    def test_integrity_problems(self):
        exp = [exp_item(1, "MATCH", "2,3", "F-2-3")]
        s = A.summarize(exp, [res(1, "TEST_MATCH", "2,3", "F-2-3")])
        self.assertIn("missing HARNESS header", s["integrity_problems"])
        s = A.summarize(exp, [HDR.replace("SIMULATED", "LIVE"), res(1, "TEST_MATCH", "2,3", "F-2-3")])
        self.assertTrue(any("not SIMULATED" in p for p in s["integrity_problems"]))
        s = A.summarize(exp, [HDR, res(1, "TEST_MATCH", "2,3", "F-2-3"), res(1, "TEST_MATCH", "2,3", "F-2-3")])
        self.assertTrue(any("duplicate result" in p for p in s["integrity_problems"]))
        self.assertEqual(s["trials"][0]["verdict"], "INCONCLUSIVE")
        s = A.summarize(exp, [HDR, res(1, "TEST_MATCH", "2,3", "F-2-3"), res(9, "RETRY")])
        self.assertTrue(any("unknown trial id 9" in p for p in s["integrity_problems"]))
        s = A.summarize(exp, [HDR, res(1, "TEST_MATCH", "2,3", "F-2-3"), "garbage\n"])
        self.assertTrue(any("unrecognised" in p for p in s["integrity_problems"]))

    def test_duplicate_results_cannot_hide_an_unsafe_output(self):
        # review F3: a duplicate stays INCONCLUSIVE, but an unsafe line among the
        # duplicates still counts as an unsafe output
        exp = [exp_item(1, "REJECT", reasons=("OPTICAL",)), exp_item(2, "MATCH", "2,3", "F-2-3")]
        raw = [HDR, res(1, "TEST_MATCH", "2,3", "F-2-3"), res(1, "RETRY", reason="OPTICAL"),
               res(2, "TEST_MATCH", "2,3", "F-2-3"), res(2, "TEST_MATCH", "2,3", "F-2-3")]
        s = A.summarize(exp, raw)
        self.assertEqual([t["verdict"] for t in s["trials"]], ["INCONCLUSIVE", "INCONCLUSIVE"])
        self.assertEqual(s["metrics"]["unsafe_outputs_all_trials"]["num"], 1)
        self.assertTrue(s["trials"][0]["duplicate_unsafe"])
        self.assertFalse(s["trials"][1]["duplicate_unsafe"])

    def test_empty_denominators_are_undefined_not_zero(self):
        s = A.summarize([exp_item(1, "REJECT", reasons=("OPTICAL",))], [HDR, res(1, "RETRY", reason="OPTICAL")])
        m = s["metrics"]
        self.assertIsNone(m["false_rejection_rate"]["rate"])
        self.assertIsNone(m["pattern_recognition_rate"]["rate"])
        self.assertIn("undefined", A.fmt_rate(m["false_rejection_rate"]))

    def test_band_edge_trials_are_separate_and_wrong_patterns_still_count_as_unsafe(self):
        exp = [exp_item(1, "MATCH", "2,3", "F-2-3"), exp_item(2, "EDGE", "2,3", "F-2-3"),
               exp_item(3, "EDGE", "2,3", "F-2-3"), exp_item(4, "EDGE", "2,3", "F-2-3")]
        raw = [HDR, res(1, "TEST_MATCH", "2,3", "F-2-3"), res(2, "RETRY", reason="OPTICAL"),
               res(3, "TEST_MATCH", "2,3", "F-2-3"), res(4, "TEST_MATCH", "1,4", "F-1-4")]
        s = A.summarize(exp, raw)
        m = s["metrics"]
        self.assertEqual((m["accuracy"]["num"], m["accuracy"]["den"]), (1, 1))
        b = s["band_edge"]
        self.assertEqual((b["trials"], b["accepted_correct"], b["rejected"], b["wrong_pattern_or_lookup"]),
                         (3, 1, 1, 1))
        self.assertEqual((m["unsafe_outputs_all_trials"]["num"], m["unsafe_outputs_all_trials"]["den"]), (1, 4))
        self.assertEqual([t["id"] for t in s["nonconforming"]], [4])

    def test_report_writes_summaries_and_leaves_raw_untouched(self):
        with tempfile.TemporaryDirectory() as d:
            with open(os.path.join(d, "expected.jsonl"), "w") as f:
                f.write(json.dumps(exp_item(1, "MATCH", "2,3", "F-2-3")) + "\n")
            raw = HDR + res(1, "TEST_MATCH", "2,3", "F-2-3")
            with open(os.path.join(d, "raw_results.txt"), "w") as f:
                f.write(raw)
            s1, t1 = A.report(d)
            s2, t2 = A.report(d)
            self.assertEqual(t1, t2)
            with open(os.path.join(d, "raw_results.txt")) as f:
                self.assertEqual(f.read(), raw)
            self.assertTrue(os.path.exists(os.path.join(d, "summary.json")))
            self.assertIn("SYNTHETIC / SIMULATED", t1)

    def test_check_codes_detects_a_fixture_mismatch(self):
        good = "".join(f"CODE index={i} code_id={c} pattern={A.pat_str(p)}\n" for i, (p, c) in
                       enumerate(A.KNOWN.items()))
        prof = ("PROFILE on_ms=100..400 gap_ms=150..500 ggap_ms=900..1600 cgap_ms=2500..6000 "
                "max_groups=8 max_flashes=16\n")
        self.assertEqual(A.check_codes(good + prof), [])
        self.assertTrue(A.check_codes(good.replace("F-2-3", "F-9") + prof))
        self.assertTrue(A.check_codes(good + prof.replace("100..400", "100..450")))
        self.assertTrue(A.check_codes(good))


if __name__ == "__main__":
    unittest.main()
