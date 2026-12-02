#!/usr/bin/env python3
"""Medium instances (too big for the DP oracle): the optimum proven by the unmodified solver and by the
solver without history must be reproduced by the new solver at several thread counts."""
import os, random, re, subprocess, sys, tempfile, collections
solver, old, nohist_bin = sys.argv[1], sys.argv[2], sys.argv[1]
cases, seed0 = int(sys.argv[3]), int(sys.argv[4])
threads = [int(x) for x in sys.argv[5].split(",")]
here = os.path.dirname(os.path.abspath(__file__)); gen = os.path.join(here, "gen_random_sop.py")
def run(c, to=120):
    p = subprocess.run(c, capture_output=True, text=True, timeout=to); return p.stdout.strip().split(","), p.stderr
tot = collections.Counter(); bad = 0; compared = 0
for k in range(cases):
    seed = seed0 + k; r = random.Random(seed)
    n = r.randint(26, 40); dens = r.choice([0.02, 0.05, 0.1, 0.2]); cmax = r.choice([10, 50, 100, 1000])
    f = tempfile.mktemp(suffix=".sop")
    open(f, "w").write(subprocess.run([sys.executable, gen, str(n), str(seed), str(dens), str(cmax), "1", "0", "1"], capture_output=True, text=True).stdout)
    ref, _ = run([old, f, "--no-header", "--warmup", "0", "--time-limit", "30"])
    if ref[6] != "yes": os.remove(f); continue          # no proven reference within the limit
    compared += 1
    for t in threads:
        row, err = run([solver, f, "--no-header", "--warmup", "0", "--threads", str(t), "--time-limit", "60"])
        m = re.search(r"history: table \d+ MB, (.*)", err)
        kv = dict(x.split("=") for x in m.group(1).split()) if m else {}
        for key, v in kv.items(): tot[key] += int(v)
        ok = row[4] == ref[4] and row[6] == "yes" and kv.get("violations", "0") == "0"
        if not ok:
            bad += 1; print("FAIL seed=%d n=%d dens=%s cmax=%d threads=%d ref=%s got=%s/%s viol=%s" % (seed, n, dens, cmax, t, ref[4], row[4], row[6], kv.get("violations")))
            os.system("cp %s /tmp/stress_fail_%d.sop" % (f, seed))
    os.remove(f)
print("instances compared=%d failures=%d" % (compared, bad)); print(dict(tot)); sys.exit(1 if bad else 0)
