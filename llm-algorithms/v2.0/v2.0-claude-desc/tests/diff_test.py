#!/usr/bin/env python3
"""Differential test of the history-based-domination solver.

For every random instance: reference optimum from the independent C++ subset DP (tests/dp_ref.cpp, binary given
by --ref), optional second solver (--old, the unmodified program), then the solver under test in several
configurations (threads, forced exact search with --warmup 0, tiny table, no history). Every run must report the
reference cost and `yes`, and the `history:` log line must show violations=0. Counters are summed so the report
shows which history mechanisms were really exercised.
usage: diff_test.py --solver ./sop_solver --ref ./dp_ref [--old ../orig/sop_solver] --cases 200 --nmin 8 --nmax 16
"""
import argparse, os, random, re, subprocess, sys, tempfile, collections

def run(cmd, timeout=120):
    p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout)
    return p.returncode, p.stdout, p.stderr

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--solver", required=True); ap.add_argument("--ref", required=True)
    ap.add_argument("--old", default=None)
    ap.add_argument("--cases", type=int, default=100); ap.add_argument("--seed0", type=int, default=1)
    ap.add_argument("--nmin", type=int, default=8); ap.add_argument("--nmax", type=int, default=14)
    ap.add_argument("--threads", default="1,2,4"); ap.add_argument("--quiet", action="store_true")
    a = ap.parse_args()
    here = os.path.dirname(os.path.abspath(__file__))
    gen = os.path.join(here, "gen_random_sop.py")
    configs = []
    for t in [int(x) for x in a.threads.split(",")]:
        configs.append(["--threads", str(t)])
        configs.append(["--threads", str(t), "--warmup", "0"])
    configs.append(["--threads", "1", "--warmup", "0", "--hist-mb", "1"])      # tiny table: heavy eviction
    configs.append(["--threads", "3", "--warmup", "0", "--hist-mb", "1"])
    configs.append(["--threads", "1", "--warmup", "0", "--no-history"])        # plain B&B must agree too
    tot = collections.Counter(); fails = 0; runs = 0
    tmp = tempfile.mkdtemp()
    for k in range(a.cases):
        seed = a.seed0 + k
        rnd = random.Random(seed * 7919)
        n = rnd.randint(a.nmin, a.nmax)
        dens = rnd.choice([0.0, 0.0, 0.02, 0.05, 0.1, 0.2, 0.4])
        cmax = rnd.choice([3, 5, 10, 100, 1000])          # small cost ranges create many ties
        unique = rnd.randint(0, 1); chain = rnd.choice([0, 0, 0, 3, 4])
        f = os.path.join(tmp, "t%d.sop" % seed)
        with open(f, "w") as fh:
            g = [sys.executable, gen, str(n), str(seed), str(dens), str(cmax), str(unique), "0", "1"]
            if chain: g.append(str(chain))
            fh.write(run(g)[1])
        ref = run([a.ref, f])[1].strip()
        cmds = [("new" + " ".join(c), [a.solver, f, "--no-header"] + c) for c in configs]
        if a.old: cmds.append(("old", [a.old, f, "--no-header"]))
        for name, c in cmds:
            rc, out, err = run(c)
            runs += 1
            row = out.strip().split(",")
            if len(row) < 7:                      # crash / abort (e.g. a failed internal check): count as failure
                row = ["", "", "", "", "CRASH", "", "CRASH"]
            cost, opt = row[4], row[6]
            ok = rc == 0 and (cost == ref and (opt == "yes" or ref == "-1"))
            m = re.search(r"history: table \d+ MB, (.*)", err)
            if m:
                kv = dict(x.split("=") for x in m.group(1).split())
                for key, v in kv.items(): tot[key] += int(v)
                if int(kv["violations"]) != 0: ok = False; print("VIOLATION", name, f)
            if not ok:
                fails += 1
                print("FAIL case=%d seed=%d n=%d dens=%s cmax=%d unique=%d chain=%d cfg=%s ref=%s got=%s opt=%s" %
                      (k, seed, n, dens, cmax, unique, chain, name, ref, cost, opt))
                os.system("cp %s /tmp/fail_%d.sop" % (f, seed))
        os.remove(f)
    print("runs=%d failures=%d" % (runs, fails))
    print("history counters summed over all new-solver runs:", dict(tot))
    sys.exit(1 if fails else 0)
main()
