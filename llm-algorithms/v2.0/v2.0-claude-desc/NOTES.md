# NOTES (working log) -- History-Based Domination for SOP solver

## Task (restated)
Replace the transposition-table dominance (D2-D6: shared lock-free lossy TT, salted per budget iteration)
in the parallel SOP branch-and-bound by History-Based Domination:
 - table keyed by (set of scheduled nodes, last node)
 - not found -> explore; when subtree finished or pruned by DLB -> store (prefixCost, DLB, optimal suffix if found)
 - found, cur.prefix >= hist.prefix -> prune (history domination)
 - found, cur.prefix < hist.prefix -> possible = hist.prefix-cur.prefix, required = hist.DLB - bestCost
     possible <= required -> prune ; else update entry; if suffix stored: concat cur.prefix+suffix -> new best, prune below;
     else keep exploring.
Parallelisation design is my choice.

## Assumptions
A1 "bestCost" in presence of iterative deepening on reduced-cost budget B  = effective cutoff K = min(UB, LB0+B+1).
A2 Everything else of the solver (AP bounds, ILS, work-splitting, NUMA, ID budget) stays.

## Established (observed)
- baseline builds with g++ 13.3 in /home/claude/orig (copy of the unmodified zip)

## Ruled out
(none yet)

## Open
- everything: implementation, tests

## Implemented (v1: first compile)
- src/history_table.{hpp,cpp}: entries {k1,prefix(claim),lbs(suffix LB),k2,iter,meta}; striped spinlocks; suffix side map.
- exact_search.cpp: arrive() before push, record() on prune/close, concatenate(), taint (open domination) + donated frames never stored.
- transposition_table.* removed; salt removed; --hist-mb (alias --tt-mb), --no-history added.
## Open
- correctness tests vs brute force / old solver, thread stress, mutation tests, perf comparison, docs

## Established (observed, tests run)
- tests/run_tests.sh 60 (1 thr) + 40 (4 thr): all pass (vs python brute force)
- tests/diff_test.py (C++ subset DP oracle tests/dp_ref.cpp, independent of solver; py brute force agrees with it on 3 samples):
  400 runs n=9..14, 210 runs n=13..16 (HIST_CHECK build), 128 runs n=17..20 (+old solver): 0 failures, violations=0
  counters exercised: domClosed, utilPrune, domOpen(few), concat(few: 5..26), reexplore, recExact, evictions(16, tiny table)
- perf sanity (1 thr, --warmup 0): n=60 dens.1 cmax5: old 14.5s/2.74M nodes, new 9.0s/1.92M; n=40: old 3.5s new 2.3s; n=45: ~equal
## Open
- sanitizers (ASan/UBSan/TSan), many-thread stress, mutation tests (can tests fail?), docs, final clean rerun
