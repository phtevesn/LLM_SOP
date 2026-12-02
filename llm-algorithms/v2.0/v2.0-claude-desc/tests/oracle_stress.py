#!/usr/bin/env python3
"""Stress test with the brute-force suffix oracle (HIST_CHECK build, HIST_ORACLE=1): every stored bound, stored
suffix, pure prune and concatenation is verified against the true optimum while the solver runs. Instances come
from the families in which history utilization (concatenation) fires most often. The final cost is also compared
with the independent subset DP.  usage: oracle_stress.py SOLVER REF CASES SEED0 THREADS(comma list)"""
import os, random, re, subprocess, sys, collections
solver, ref, cases, seed0 = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4])
threads = [int(x) for x in sys.argv[5].split(",")]
gen = os.path.join(os.path.dirname(os.path.abspath(__file__)), "gen_random_sop.py")
env = dict(os.environ, HIST_ORACLE="1")
tot = collections.Counter(); bad = 0; runs = 0
for k in range(cases):
    seed = seed0 + k; r = random.Random(seed)
    n = r.randint(14, 19); dens = r.choice([0.02, 0.05, 0.2, 0.0]); cmax = r.choice([10, 100, 1000]); chain = r.choice([0, 3, 4])
    g = [sys.executable, gen, str(n), str(seed), str(dens), str(cmax), "1", "0", "1"] + ([str(chain)] if chain else [])
    f = "/tmp/os_%d.sop" % os.getpid(); open(f, "w").write(subprocess.run(g, capture_output=True, text=True).stdout)
    want = subprocess.run([ref, f], capture_output=True, text=True).stdout.strip()
    cfgs = [["--threads", str(t), "--warmup", "0"] for t in threads] + [["--threads", "1", "--warmup", "0", "--hist-mb", "1"]]
    for c in cfgs:
        p = subprocess.run([solver, f, "--no-header"] + c, capture_output=True, text=True, env=env, timeout=300); runs += 1
        row = p.stdout.strip().split(",")
        m = re.search(r"history: table \d+ MB, (.*)", p.stderr)
        kv = dict(x.split("=") for x in m.group(1).split()) if m else {}
        for key, v in kv.items(): tot[key] += int(v)
        ok = p.returncode == 0 and len(row) >= 7 and row[4] == want and row[6] == "yes" and kv.get("violations", "0") == "0"
        if not ok:
            bad += 1; print("FAIL seed=%d n=%d dens=%s cmax=%d chain=%d cfg=%s want=%s rc=%d got=%s" % (seed, n, dens, cmax, chain, c, want, p.returncode, row[4:7]))
            print("   ", [l for l in p.stderr.splitlines() if "HIST" in l][:2]); os.system("cp %s /tmp/ofail_%d.sop" % (f, seed))
print("runs=%d failures=%d" % (runs, bad)); print(dict(tot)); sys.exit(1 if bad else 0)
