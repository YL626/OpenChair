"""mech_e: trial timelines, missing / duplicate / inconsistent events, loss accounting, targets."""
import unittest

import mech_e
import oclog

MS = 1_000_000


class Log:
    """Builds a fallback log; times are ms on CLOCK_MONOTONIC."""

    def __init__(self):
        self.lines, self.seq = [], 0

    def add(self, ms, ev, comp, inst, pid, msg="x"):
        m = None if ms is None else int(ms * MS)
        mono = "-" if m is None else f"{m // 10**9}.{m % 10**9:09d}"
        self.lines.append(f"OCFL1 seq={self.seq} mono={mono} wall=1.000 sess=0abc ev={ev} comp={comp} inst={inst} "
                          f"pid={pid} kind=SYSTEM origin=NONE inj=0 msg={msg}\n")
        self.seq += 1
        return self

    def events(self):
        return oclog.read_flog(self.lines)[0]


def reader_start(log, t, comp, inst, pid):
    log.add(t, "SPAWN", comp, inst, pid, "role=x exec=ok")
    log.add(t + 1, "CHILD_READY", comp, inst, pid)
    log.add(t + 20, "PIPELINE_UP", comp, inst, pid)
    log.add(t + 21, "SENSOR_VALID", comp, inst, pid)


def inj(t, comp="light", inst=1, pid=101, kind="crash", ok=True, iid="i1"):
    return {"type": "injection", "id": iid, "kind": kind, "comp": comp, "inst": inst, "pid": pid,
            "mono_ns": int(t * MS), "ok": ok, "origin": "SIMULATED"}


def crash_recovery(log, t, comp, old, new, pid_old, pid_new):
    log.add(t + 0.3, "CONTROL_EOF", comp, old, pid_old)
    log.add(t + 0.4, "CHILD_EXIT", comp, old, pid_old, "status=signal:9")
    log.add(t + 0.5, "RECOVERY_STATE", comp, old, pid_old, "from=READY to=BACKOFF reason=CRASH")
    reader_start(log, t + 1000, comp, new, pid_new)


class Trials(unittest.TestCase):
    def test_crash_recovered_timeline(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        crash_recovery(log, 5000, "light", 1, 4, 101, 104)
        t = mech_e.analyze_trial(inj(5000), log.events(), None)
        self.assertEqual(t["status"], "RECOVERED")
        self.assertAlmostEqual(t["detect_ms"], 0.3, places=3)
        self.assertEqual(t["detect_event"], "CONTROL_EOF")
        self.assertAlmostEqual(t["spawn_ms"], 1000.0, places=3)
        self.assertAlmostEqual(t["ready_ms"], 1001.0, places=3)
        self.assertAlmostEqual(t["first_sample_ms"], 1020.0, places=3)
        self.assertAlmostEqual(t["valid_ms"], 1021.0, places=3)
        self.assertEqual(t["new_inst"], 4)

    def test_policy_backoff_recorded(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        log.add(5000.3, "CHILD_EXIT", "light", 1, 101)
        log.add(5000.4, "RECOVERY_STATE", "light", 1, 101,
                "from=READY to=BACKOFF reason=CRASH counted=1 fails_in_window=3 next_delay_ms=4000 restarts=2")
        reader_start(log, 9000, "light", 4, 104)
        res = mech_e.analyze_injections([inj(5000)], log.events())
        t = res["trials"][0]
        self.assertEqual((t["policy_backoff_ms"], t["fails_in_window"]), (4000, 3))
        self.assertAlmostEqual(res["summary"]["crash/reader"]["valid_minus_backoff_ms"]["max"], 21.0, places=3)

    def test_spawn_is_not_recovery(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        log.add(5000.3, "CHILD_EXIT", "light", 1, 101)
        log.add(6000, "SPAWN", "light", 4, 104)
        log.add(6001, "CHILD_READY", "light", 4, 104)            # ready, but never a valid sample
        t = mech_e.analyze_trial(inj(5000), log.events(), None)
        self.assertEqual((t["status"], t["last_stage"]), ("NOT_RECOVERED", "ready"))
        self.assertNotIn("valid_ms", t)

    def test_not_detected(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        t = mech_e.analyze_trial(inj(5000), log.events(), None)
        self.assertEqual(t["status"], "NOT_DETECTED")

    def test_pid_mismatch_and_dead_target(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        crash_recovery(log, 5000, "light", 1, 4, 101, 104)
        t = mech_e.analyze_trial(inj(5000, pid=999), log.events(), None)
        self.assertEqual(t["status"], "INCONSISTENT")
        self.assertIn("pid_mismatch", t["reasons"])
        t = mech_e.analyze_trial(inj(9000, inst=1, pid=101), log.events(), None)
        self.assertIn("target_exited_before_injection", t["reasons"])
        t = mech_e.analyze_trial(inj(5000, inst=77, pid=101), log.events(), None)
        self.assertIn("target_instance_not_in_log", t["reasons"])

    def test_injection_failed(self):
        t = mech_e.analyze_trial(inj(1, ok=False) | {"error": "ESRCH"}, [], None)
        self.assertEqual((t["status"], t["reasons"]), ("INJECTION_FAILED", ["ESRCH"]))

    def test_hang_detection_and_early_exit(self):
        log = Log()
        reader_start(log, 0, "distance", 2, 102)
        log.add(8000, "RECOVERY_STATE", "distance", 2, 102, "from=READY to=KILLING reason=HANG")
        log.add(8000.1, "CHILD_KILLED", "distance", 2, 102, "reason=HANG policy SIGKILL")
        log.add(8000.4, "CHILD_EXIT", "distance", 2, 102, "status=signal:9 ready=0 (killed)")
        reader_start(log, 9000, "distance", 5, 105)
        t = mech_e.analyze_trial(inj(5000, "distance", 2, 102, "hang"), log.events(), None)
        self.assertEqual(t["status"], "RECOVERED")
        self.assertAlmostEqual(t["detect_ms"], 3000.0, places=3)
        self.assertEqual(t["detect_event"], "RECOVERY_STATE/HANG")
        # a crash-type CHILD_EXIT before any hang detection: the "hang" was not what ended it
        log2 = Log()
        reader_start(log2, 0, "distance", 2, 102)
        log2.add(5500, "CHILD_EXIT", "distance", 2, 102, "status=signal:11")
        log2.add(5600, "RECOVERY_STATE", "distance", 2, 102, "reason=HANG")
        t = mech_e.analyze_trial(inj(5000, "distance", 2, 102, "hang"), log2.events(), None)
        self.assertEqual(t["status"], "INCONSISTENT")
        self.assertIn("exited_before_hang_detection", t["reasons"])

    def test_hub_needs_both_readers_valid(self):
        log = Log()
        reader_start(log, 0, "hub", 3, 103)
        reader_start(log, 10, "light", 1, 101)
        reader_start(log, 10, "distance", 2, 102)
        log.add(5000.2, "CONTROL_EOF", "hub", 3, 103)
        log.add(6000, "SPAWN", "hub", 6, 106)
        log.add(6001, "CHILD_READY", "hub", 6, 106)
        log.add(6500, "PIPELINE_UP", "light", 1, 101)
        log.add(6501, "SENSOR_VALID", "light", 1, 101)
        t = mech_e.analyze_trial(inj(5000, "hub", 3, 103), log.events(), None)
        self.assertEqual((t["status"], t["last_stage"]), ("NOT_RECOVERED", "ready"))
        self.assertAlmostEqual(t["first_sample_ms"], 1500.0, places=3)
        log.add(6540, "PIPELINE_UP", "distance", 2, 102)
        log.add(6550, "SENSOR_VALID", "distance", 2, 102)
        t = mech_e.analyze_trial(inj(5000, "hub", 3, 103), log.events(), None)
        self.assertEqual(t["status"], "RECOVERED")
        self.assertAlmostEqual(t["valid_ms"], 1550.0, places=3)   # the LATER of the two readers

    def test_window_bounds_and_untimed_events(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        log.add(None, "CHILD_EXIT", "light", 1, 101)               # mono '-': unusable for timing
        crash_recovery(log, 5000, "light", 1, 4, 101, 104)
        # a window that closes before the replacement's valid sample
        t = mech_e.analyze_trial(inj(5000), log.events(), int(6010 * MS))
        self.assertEqual((t["status"], t["last_stage"]), ("NOT_RECOVERED", "ready"))

    def test_duplicate_lines_do_not_double_count(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        crash_recovery(log, 5000, "light", 1, 4, 101, 104)
        lines = log.lines + log.lines                               # every line twice (file + stderr)
        ev, rep = oclog.read_flog(lines)
        self.assertEqual(rep.duplicates, len(log.lines))
        res = mech_e.analyze_injections([inj(5000)], ev)
        self.assertEqual(res["summary"]["crash/reader"]["valid_ms"]["n"], 1)

    def test_summary_groups_and_next_injection_window(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        crash_recovery(log, 5000, "light", 1, 4, 101, 104)
        crash_recovery(log, 10000, "light", 4, 7, 104, 107)
        res = mech_e.analyze_injections([inj(10000, inst=4, pid=104, iid="b"), inj(5000, iid="a")], log.events())
        self.assertEqual([t["id"] for t in res["trials"]], ["a", "b"])
        s = res["summary"]["crash/reader"]
        self.assertEqual((s["trials"], s["status"]), (2, {"RECOVERED": 2}))
        self.assertEqual(res["trials"][0]["new_inst"], 4)            # not the later instance 7


class AsyncOrdering(unittest.TestCase):
    """2026-12-07 Pi runner smoke f1 (light crash): SENSOR_VALID of the replacement was logged
    before its CHILD_READY. CHILD_READY comes from the reader's own first READY heartbeat
    (control channel, every heartbeat_ms); SENSOR_VALID from the hub's event when that
    instance's first OK sample arrives (hub control channel, identity-checked by the
    supervisor). Independent channels: their relative order is not a protocol guarantee."""

    def replacement(self, log, t, valid_first):
        log.add(t + 0.3, "CONTROL_EOF", "light", 1, 101)
        log.add(t + 0.5, "RECOVERY_STATE", "light", 1, 101, "from=READY to=BACKOFF reason=CRASH")
        log.add(t + 1000, "SPAWN", "light", 4, 104, "role=x exec=ok")
        if valid_first:
            log.add(t + 1100, "PIPELINE_UP", "light", 4, 104)
            log.add(t + 1101, "SENSOR_VALID", "light", 4, 104)
            log.add(t + 1900, "CHILD_READY", "light", 4, 104)
        else:
            log.add(t + 1001, "CHILD_READY", "light", 4, 104)
            log.add(t + 1100, "PIPELINE_UP", "light", 4, 104)
            log.add(t + 1101, "SENSOR_VALID", "light", 4, 104)
        log.add(t + 2000, "SYSTEM_STATE", "supervisor", "-", 1, "service=ok")

    def test_valid_before_ready_is_legitimate(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        self.replacement(log, 5000, valid_first=True)
        t = mech_e.analyze_trial(inj(5000), log.events(), None, require_service=True)
        self.assertEqual(t["status"], "RECOVERED", t["reasons"])
        self.assertAlmostEqual(t["valid_ms"], 1101.0, places=3)
        self.assertAlmostEqual(t["ready_ms"], 1900.0, places=3)
        self.assertAlmostEqual(t["service_ms"], 2000.0, places=3)   # service still after readiness

    def test_replacement_must_still_become_ready(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        log.add(5000.3, "CONTROL_EOF", "light", 1, 101)
        log.add(6000, "SPAWN", "light", 4, 104, "role=x exec=ok")
        log.add(6100, "PIPELINE_UP", "light", 4, 104)
        log.add(6101, "SENSOR_VALID", "light", 4, 104)      # valid data, but process never READY
        t = mech_e.analyze_trial(inj(5000), log.events(), None)
        self.assertEqual(t["status"], "NOT_RECOVERED")
        self.assertIn("ready", t["missing"])

    def test_valid_from_another_instance_never_counts(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        log.add(5000.3, "CONTROL_EOF", "light", 1, 101)
        log.add(6000, "SPAWN", "light", 4, 104, "role=x exec=ok")
        log.add(6050, "SENSOR_VALID", "light", 1, 101)      # the old instance's identity
        log.add(6100, "CHILD_READY", "light", 4, 104)
        t = mech_e.analyze_trial(inj(5000), log.events(), None)
        self.assertEqual(t["status"], "NOT_RECOVERED")
        self.assertIn("valid", t["missing"])

    def test_valid_logged_before_the_replacement_spawn_never_counts(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        log.add(5000.3, "CONTROL_EOF", "light", 1, 101)
        log.add(5500, "SENSOR_VALID", "light", 4, 104)      # instance 4 before it exists
        log.add(6000, "SPAWN", "light", 4, 104, "role=x exec=ok")
        log.add(6100, "CHILD_READY", "light", 4, 104)
        t = mech_e.analyze_trial(inj(5000), log.events(), None)
        self.assertEqual(t["status"], "NOT_RECOVERED")
        self.assertIn("valid", t["missing"])


class Loss(unittest.TestCase):
    def test_classes_kept_apart(self):
        lines = [
            "SRC src=light state=ACTIVE inst=1 gen=1 accepted=100 lost=2 unobs=0 dup=0 regr=0 ts_back=0 hub_inst=3",
            "SRC src=light state=ACTIVE inst=1 gen=1 accepted=40 lost=0 unobs=30 dup=0 regr=0 ts_back=0 hub_inst=6",
            "SRC src=light state=IDLE inst=0 gen=0 accepted=0 lost=0 hub_inst=6",
            "STAT role=light origin=SIMULATED inst=1 attempted=150 sent=120 unsent_disc=25 bp_drop=5 send_fail=0",
            "SUMMARY role=light origin=SIMULATED inst=1 attempted=180 sent=150 unsent_disc=25 bp_drop=5 send_fail=0 exit=0",
            "STAT role=light origin=SIMULATED inst=1 attempted=1 sent=1 unsent_disc=0 bp_drop=0 send_fail=0",
        ]
        r = mech_e.loss_accounting(lines)
        row = r["per_reader_instance"][0]
        self.assertEqual(row["reader_line"], "SUMMARY")              # a stray later STAT does not win
        self.assertEqual((row["sent"], row["delivered_at_hubs"], row["hub_seq_lost"]), (150, 140, 2))
        self.assertEqual((row["drop_disconnected"], row["drop_backpressure"], row["unaccounted"]), (25, 5, 10))
        self.assertEqual(len(r["hub_streams"]), 2)

    def test_supervisor_sessions_kept_apart(self):
        # C3 (review R5): same hub instance, reader instance and generation in two sessions.
        def sess(x):
            return [f"READY role=hub origin=SIMULATED pid=1 authz=SUPERVISOR session={x} inst=3",
                    "SRC src=light state=ACTIVE inst=1 gen=1 accepted=100 lost=0 unobs=0 hub_inst=3",
                    "SUMMARY role=light origin=SIMULATED inst=1 attempted=100 sent=100 unsent_disc=0 bp_drop=0 "
                    "send_fail=0 exit=0"]
        r = mech_e.loss_accounting(sess("00000000000000aa") + sess("00000000000000bb"))
        self.assertEqual(len(r["hub_streams"]), 2)
        self.assertEqual(len(r["per_reader_instance"]), 2)
        for row in r["per_reader_instance"]:
            self.assertEqual((row["sent"], row["delivered_at_hubs"], row["unaccounted"]), (100, 100, 0))
        self.assertEqual({row["session"] for row in r["per_reader_instance"]},
                         {"00000000000000aa", "00000000000000bb"})

    def test_reader_without_lines(self):
        r = mech_e.loss_accounting(["SRC src=distance inst=2 gen=1 accepted=5 lost=0 hub_inst=0"])
        row = r["per_reader_instance"][0]
        self.assertIsNone(row["sent"])
        self.assertIsNone(row["unaccounted"])


def trial(kind="crash", comp="light", status="RECOVERED", detect=0.3, valid=1000.0, fails=1, tid="t"):
    t = {"id": tid, "kind": kind, "comp": comp, "status": status, "reasons": []}
    if detect is not None and status in ("RECOVERED", "NOT_RECOVERED"):
        t["detect_ms"] = detect
    if status == "RECOVERED":
        t["valid_ms"] = valid
    if fails is not None:
        t["fails_in_window"] = fails
    return t


def rows_of(trials, lat=None):
    return {(r["target"], r.get("isolation")): r for r in mech_e.check_targets({"trials": trials}, lat or {})}


CD, CV, HD = "crash_detect_p99_ms (reader)", "crash_first_valid_p95_ms (reader)", "hang_detect_max_ms (reader)"


class Targets(unittest.TestCase):
    def test_target_rows(self):
        trials = [trial(detect=0.3, valid=1000.0, tid="a"), trial(detect=150.0, valid=1100.0, tid="b"),
                  trial(kind="hang", detect=3000.0, tid="c"), trial(kind="hang", detect=3600.0, tid="d")]
        lat = {"windows": {"idle": {"light": {"p99_us": 59, "n": 100}},
                           "loaded": {"light": {"p99_us": "over", "n": 10}}}}
        rows = rows_of(trials, lat)
        self.assertFalse(rows[(CD, "isolated")]["met"])     # 150 > 100: reported as a miss
        self.assertTrue(rows[(CV, "isolated")]["met"])
        self.assertFalse(rows[(HD, "isolated")]["met"])
        self.assertTrue(rows[("latency_idle_p99_us (light)", None)]["met"])
        self.assertFalse(rows[("latency_loaded_p99_us (light)", None)]["met"])

    def test_missing_latency_window_or_source_is_an_unmet_row(self):
        # S10.4 review finding 5: an absent window/source must not silently drop its row
        rows = rows_of([trial(tid="a")], {"windows": {"idle": {"light": {"p99_us": 59, "n": 100}}}})
        for key in ("latency_idle_p99_us (distance)", "latency_loaded_p99_us (light)",
                    "latency_loaded_p99_us (distance)"):
            self.assertIn((key, None), rows)
            self.assertFalse(rows[(key, None)]["met"])
            self.assertEqual(rows[(key, None)]["reason"], "no_data")
        self.assertTrue(rows[("latency_idle_p99_us (light)", None)]["met"])
        self.assertFalse(rows_of([trial(tid="a")])[("latency_idle_p99_us (light)", None)]["met"])

    # ---- C1 (S10.1-S10.3 review R1): no false passes from excluded trials

    def test_not_detected_trial_fails_detection_target(self):
        trials = [trial(detect=1.0, tid=str(k)) for k in range(9)] + [trial(status="NOT_DETECTED", tid="x")]
        r = rows_of(trials)[(CD, "isolated")]
        self.assertFalse(r["met"])
        self.assertEqual((r["trials"], r["n"]), (10, 9))
        self.assertEqual(r["excluded"], {"NOT_DETECTED": 1})
        self.assertEqual(r["value"], 1.0)                   # the value is still reported, but conditional
        self.assertEqual(r["reason"], "excluded_trials")

    def test_inconsistent_and_failed_injections_fail_every_target(self):
        for bad in ("INCONSISTENT", "INJECTION_FAILED"):
            rows = rows_of([trial(tid="a"), trial(status=bad, fails=None, tid="b")])
            self.assertFalse(rows[(CD, "isolated")]["met"], bad)
            self.assertFalse(rows[(CV, "isolated")]["met"], bad)
            self.assertEqual(rows[(CV, "isolated")]["unclassified"], 1)

    def test_not_recovered_counts_for_detection_but_fails_recovery(self):
        rows = rows_of([trial(tid="a"), trial(status="NOT_RECOVERED", detect=0.5, tid="b")])
        self.assertTrue(rows[(CD, "isolated")]["met"])      # detection is reported separately
        r = rows[(CV, "isolated")]
        self.assertFalse(r["met"])
        self.assertEqual(r["excluded"], {"NOT_RECOVERED": 1})

    def test_empty_groups_never_pass(self):
        rows = rows_of([])
        for name in (CD, CV, HD):
            r = rows[(name, "isolated")]
            self.assertFalse(r["met"], name)
            self.assertEqual((r["trials"], r["reason"], r["value"]), (0, "no_trials", None))
        self.assertNotIn((CD, "repeated"), rows)            # repeated rows only when such trials exist
        lat = {"windows": {"idle": {"light": {"p99_us": None, "n": 0}}}}
        r = rows_of([], lat)[("latency_idle_p99_us (light)", None)]
        self.assertFalse(r["met"])
        self.assertEqual(r["reason"], "no_data")

    def test_isolated_and_repeated_failures_reported_separately(self):
        trials = [trial(valid=1100.0, fails=1, tid="a"), trial(valid=1200.0, fails=1, tid="b"),
                  trial(valid=4100.0, fails=3, tid="c"), trial(valid=9000.0, fails=4, tid="d")]
        rows = rows_of(trials)
        iso, rep = rows[(CV, "isolated")], rows[(CV, "repeated")]
        self.assertEqual((iso["trials"], iso["value"], iso["met"]), (2, 1200.0, True))
        self.assertEqual((rep["trials"], rep["value"], rep["met"]), (2, 9000.0, False))

    def test_unclassified_isolation_fails_closed(self):
        r = rows_of([trial(tid="a"), trial(fails=None, tid="b")])[(CV, "isolated")]
        self.assertFalse(r["met"])
        self.assertEqual(r["unclassified"], 1)

    def test_summary_split_by_isolation(self):
        log = Log()
        reader_start(log, 0, "light", 1, 101)
        log.add(5000.3, "CHILD_EXIT", "light", 1, 101)
        log.add(5000.4, "RECOVERY_STATE", "light", 1, 101,
                "from=READY to=BACKOFF reason=CRASH counted=1 fails_in_window=3 next_delay_ms=4000 restarts=2")
        reader_start(log, 9000, "light", 4, 104)
        s = mech_e.analyze_injections([inj(5000)], log.events())["summary"]["crash/reader"]
        self.assertEqual(s["by_isolation"]["repeated"]["trials"], 1)
        self.assertEqual(s["by_isolation"]["isolated"]["trials"], 0)


class ServiceRecovery(unittest.TestCase):
    """Stage 2B: hardware/service recovery (SYSTEM_STATE service=ok) is a separate stage from
    valid-measurement recovery (SENSOR_VALID). The default criterion is unchanged."""

    SERVICE = "hub=READY light=READY distance=READY valid_d=0 partial reader_d=ok service=ok"

    def no_target_distance_crash(self, service=True):
        log = Log()
        log.add(0, "SPAWN", "distance", 2, 102, "role=x exec=ok")
        log.add(1, "CHILD_READY", "distance", 2, 102)
        log.add(20, "PIPELINE_UP", "distance", 2, 102)
        log.add(5000.3, "CONTROL_EOF", "distance", 2, 102)
        log.add(5000.5, "RECOVERY_STATE", "distance", 2, 102, "from=READY to=BACKOFF reason=CRASH")
        log.add(6000, "SPAWN", "distance", 5, 105, "role=x exec=ok")
        log.add(6001, "CHILD_READY", "distance", 5, 105)
        log.add(6020, "PIPELINE_UP", "distance", 5, 105)                  # no SENSOR_VALID: no target
        if service:
            log.add(6300, "SYSTEM_STATE", "supervisor", "-", 1, self.SERVICE)
        return log

    def test_default_still_requires_valid(self):
        t = mech_e.analyze_trial(inj(5000, "distance", 2, 102), self.no_target_distance_crash().events(), None)
        self.assertEqual(t["status"], "NOT_RECOVERED")                     # unchanged: valid is recovery
        self.assertAlmostEqual(t["service_ms"], 1300.0, places=3)          # still measured, not counted
        self.assertEqual(t["missing"], ["valid"])

    def test_service_only_recovery_is_labelled(self):
        t = mech_e.analyze_trial(inj(5000, "distance", 2, 102), self.no_target_distance_crash().events(), None,
                                 expect_valid=("light",), require_service=True)
        self.assertEqual((t["status"], t["recovery_level"]), ("RECOVERED", "service"))
        self.assertNotIn("valid_ms", t)
        self.assertAlmostEqual(t["recovered_ms"], 1300.0, places=3)

    def test_service_required_and_missing(self):
        log = self.no_target_distance_crash(service=False)
        t = mech_e.analyze_trial(inj(5000, "distance", 2, 102), log.events(), None,
                                 expect_valid=("light",), require_service=True)
        self.assertEqual((t["status"], t["missing"]), ("NOT_RECOVERED", ["service"]))

    def test_service_before_the_replacement_does_not_count(self):
        log = Log()
        log.add(0, "SPAWN", "light", 1, 101, "role=x exec=ok")
        log.add(1, "CHILD_READY", "light", 1, 101)
        log.add(20, "PIPELINE_UP", "light", 1, 101)
        log.add(21, "SENSOR_VALID", "light", 1, 101)
        log.add(5000.3, "CONTROL_EOF", "light", 1, 101)
        log.add(5000.4, "SYSTEM_STATE", "supervisor", "-", 1, self.SERVICE)   # stale: before the spawn
        log.add(6000, "SPAWN", "light", 4, 104, "role=x exec=ok")
        log.add(6001, "CHILD_READY", "light", 4, 104)
        log.add(6020, "PIPELINE_UP", "light", 4, 104)
        log.add(6021, "SENSOR_VALID", "light", 4, 104)
        t = mech_e.analyze_trial(inj(5000), log.events(), None, require_service=True)
        self.assertEqual((t["status"], t["missing"]), ("NOT_RECOVERED", ["service"]))

    def test_hub_service_needs_both_pipelines(self):
        log = Log()
        reader_start(log, 0, "hub", 3, 103)
        reader_start(log, 10, "light", 1, 101)
        reader_start(log, 10, "distance", 2, 102)
        log.add(5000.2, "CONTROL_EOF", "hub", 3, 103)
        log.add(6000, "SPAWN", "hub", 6, 106)
        log.add(6001, "CHILD_READY", "hub", 6, 106)
        log.add(6500, "PIPELINE_UP", "light", 1, 101)
        log.add(6501, "SENSOR_VALID", "light", 1, 101)
        log.add(6510, "SYSTEM_STATE", "supervisor", "-", 1, self.SERVICE)   # before distance's pipeline
        log.add(6540, "PIPELINE_UP", "distance", 2, 102)
        t = mech_e.analyze_trial(inj(5000, "hub", 3, 103), log.events(), None, expect_valid=("light",),
                                 require_service=True)
        self.assertEqual(t["status"], "NOT_RECOVERED")
        log.add(6600, "SYSTEM_STATE", "supervisor", "-", 1, self.SERVICE)
        t = mech_e.analyze_trial(inj(5000, "hub", 3, 103), log.events(), None, expect_valid=("light",),
                                 require_service=True)
        self.assertEqual((t["status"], t["recovery_level"]), ("RECOVERED", "valid+service"))
        self.assertAlmostEqual(t["service_ms"], 1600.0, places=3)

    def test_no_criterion_is_refused(self):
        with self.assertRaises(ValueError):
            mech_e.analyze_trial(inj(5000), [], None, expect_valid=(), require_service=False)


if __name__ == "__main__":
    unittest.main()
