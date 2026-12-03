"""S10.6 review F2: seed battery (seeds 100..159) with the committed harness.
Usage: python3 -I battery.py <oc_accuracy binary> <out dir>   (run from the repo root)
Per seed it keeps raw_results.txt and summary.txt (gzip); everything else is
reproducible from the seed. SYNTHETIC/SIMULATED only."""
import collections, gzip, json, os, shutil, sys, tempfile
sys.path.insert(0, os.path.join(os.getcwd(), "bench", "accuracy"))
import accuracy as A

exe, out = os.path.abspath(sys.argv[1]), sys.argv[2]
os.makedirs(out, exist_ok=True)
tot = collections.Counter()
rows = []
for seed in range(100, 160):
    with tempfile.TemporaryDirectory() as d:
        run = os.path.join(d, "r")
        rc, problems, s, _ = A.run(exe, seed, run)
        for name in ("raw_results.txt", "summary.txt"):
            with open(os.path.join(run, name), "rb") as fi, gzip.open(os.path.join(out, f"seed{seed}-{name}.gz"), "wb") as fo:
                shutil.copyfileobj(fi, fo)
    m = s["metrics"]
    tot["seeds"] += 1
    for k in ("accuracy", "incorrect_acceptance_rate", "false_rejection_rate", "wrong_pattern_rate",
              "lookup_error_rate", "inconclusive_rate", "unsafe_outputs_all_trials"):
        tot[k + ".num"] += m[k]["num"]; tot[k + ".den"] += m[k]["den"]
    tot["integrity_problems"] += len(s["integrity_problems"]) + len(problems) + (rc not in (0,))
    fams = collections.Counter(t["family"] for t in s["trials"] if t["verdict"] == "FALSE_REJECTION")
    tw = [t for t in s["trials"] if t["family"] == "timing_within"]
    tot["timing_within.den"] += len(tw)
    rows.append({"seed": seed, "rc": rc, "nonconforming": s["nonconforming"], "false_rejection_families": dict(fams)})
json.dump({"totals": dict(tot), "per_seed": rows}, open(os.path.join(out, "battery.json"), "w"), indent=1)
print(json.dumps(dict(tot), indent=1))
for r in rows:
    for n in r["nonconforming"]:
        print("seed", r["seed"], n)
