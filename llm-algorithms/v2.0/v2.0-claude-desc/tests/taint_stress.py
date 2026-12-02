#!/usr/bin/env python3
"""Transposition-rich medium instances (n=20..22, ties) with the suffix oracle and heavy schedule perturbation
(HIST_JITTER small) at 4 and 8 threads: workers frequently meet open claims, so the taint rule is exercised.
usage: taint_stress.py SOLVER REF CASES SEED0 JITTER"""
import os, random, re, subprocess, sys, collections
solver, ref, cases, seed0, J = sys.argv[1], sys.argv[2], int(sys.argv[3]), int(sys.argv[4]), sys.argv[5]
gen = os.path.join(os.path.dirname(os.path.abspath(__file__)), "gen_random_sop.py")
env = dict(os.environ, HIST_ORACLE="1", HIST_JITTER=J)
tot = collections.Counter(); bad = 0; runs = 0
for k in range(cases):
    seed = seed0 + k; r = random.Random(seed)
    n = r.randint(20, 22); dens = r.choice([0.1, 0.2, 0.3]); cmax = r.choice([5, 10, 30])
    f = "/tmp/ts_%d.sop" % os.getpid()
    open(f, "w").write(subprocess.run([sys.executable, gen, str(n), str(seed), str(dens), str(cmax), "1", "0", "1"], capture_output=True, text=True).stdout)
    want = subprocess.run([ref, f], capture_output=True, text=True).stdout.strip()
    for t in (4, 8):
        p = subprocess.run([solver, f, "--no-header", "--warmup", "0", "--threads", str(t)], capture_output=True, text=True, env=env, timeout=600); runs += 1
        row = p.stdout.strip().split(",")
        m = re.search(r"history: table \d+ MB, (.*)", p.stderr)
        kv = dict(x.split("=") for x in m.group(1).split()) if m else {}
        for key, v in kv.items(): tot[key] += int(v)
        if not (p.returncode == 0 and len(row) >= 7 and row[4] == want and row[6] == "yes" and kv.get("violations", "0") == "0"):
            bad += 1; print("FAIL seed=%d n=%d dens=%s cmax=%d t=%d want=%s rc=%d" % (seed, n, dens, cmax, t, want, p.returncode))
print("runs=%d failures=%d domOpen=%d notStored=%d concat=%d" % (runs, bad, tot["domOpen"], tot["notStored"], tot["concat"]))
sys.exit(1 if bad else 0)
