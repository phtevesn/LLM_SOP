# HISTORY_BASED_DOMINATION.md

How the solver's dominance / transposition-table pruning was replaced by
**History Based Domination** (Shobaki & Jamal, *An exact algorithm for the
sequential ordering problem*, section 5.5 "History utilization", Alg. 3 and
Fig. 4), and how it was parallelized. The paper describes a sequential
algorithm only; every parallel design decision below is mine.

Everything here is split into **measured** (compiled and run), **argued**
(a proof sketch I checked by tests but did not prove formally) and **untested**.
All measurements come from the development sandbox: **one CPU core**, ~4 GB RAM,
g++ 13.3, my own synthetic instances (`prob_42`, `rbg048a`, `R_200_1000_1` were
not available for this change).

## 1. The technique in plain words

Two search nodes are **similar** when they have visited the same *set* of nodes
and stand on the same *last* node. Everything still to be decided (the remaining
nodes, the constraints) is identical, so the best way to finish is the same for
both; only the cost of the prefix differs. A **history table** remembers what
was learned about a state, and when a similar node shows up again:

1. **Line 1** - its prefix is at least as expensive as the remembered one:
   prune (it cannot beat what the remembered node's sub-tree already covers).
2. **Lines 3-5** - its prefix is cheaper, but the *possible improvement*
   (remembered prefix cost minus this prefix cost) does not exceed the *required
   improvement* (remembered lower bound on the total minus the best cost so
   far): prune.
3. **Lines 8-12** - otherwise, if the remembered node knows its optimal suffix,
   build the better schedule directly (prefix + stored suffix); no enumeration.
4. **Line 13** - otherwise explore it; it replaces the remembered prefix
   (lines 6-7).

Nodes that were pruned by the lower bound are remembered too (paper's Case 2),
and every fully explored node stores its result (Case 3).

## 2. Mapping paper -> code

| Paper | Code | Remark |
|---|---|---|
| history node key (bit vector of scheduled set + last instruction) | `k1,k2`: two 64-bit Zobrist hashes of (visited set, last node), `Worker::enter` | 128-bit identity instead of a bit vector (N up to 1000); a suffix is verified before use, see 3.4 |
| `histNode.prefixCost` | `HistoryTable` entry field `g` | smallest prefix cost explored / claimed |
| `histNode.DLB` (a *total*) | entry field `slb` (a *suffix* bound) | `DLB = g + slb`; see 2.1 |
| `histNode.suffixSched`, `suffixCost` | suffix arena + `exact` flag, `slb` = its cost | only when exact |
| `histNode.prefixSched` | not stored | never needed: the new schedule is built from the *current* node's prefix (line 9) |
| `bestCost` | the pruning threshold `mr` = `min(UB-1-LB0, budget)` (total reduced cost allowed) | see 3.3 for the budget iterations |
| Alg. 3 lines 3-5 | `Worker::enter`, counter `prunedByBound` | |
| Alg. 3 lines 8-12 | `Worker::tryConstruct`, counter `constructed` | |
| Alg. 3 line 1 | `Worker::enter`, counter `prunedCovered` | only fires for states *in progress* elsewhere |
| Alg. 3 lines 6-7 | claim write in `Worker::enter`, counter `claims` | |
| Case 2 (store nodes pruned by the bound) | `Worker::enter`, counter `boundEntries` | nodes pruned by the assignment bound |
| Case 3 (store a finished node, with its suffix) | `Worker::finishFrame`, counters `completions`, `exactEntries` | |

### 2.1 Why the bound is stored relative to the state

The paper stores the lower bound as a total, relative to the stored prefix, so
every change of the stored prefix (lines 6-7) must also shift the bound. With
`slb = DLB - prefixCost` stored instead, the entry is valid for *every* prefix:
the test of lines 3-5 becomes `g_cur + slb >= bestCost`, which is the paper's
`imp <= DLB - bestCost` with `imp = prefixCost_hist - g_cur`. That makes
concurrent updates of `g` harmless. This is algebra, not a different algorithm.

For states that have been fully explored, line 1 is *implied* by lines 3-5
(the stored bound already includes what the exploration established), so line 1
only does work for states that are still in progress in another thread - the
case the sequential paper never has.

## 3. Soundness

### 3.1 Facts and claims

Costs are *reduced* path costs (real cost = `LB0` + reduced cost). `V(state)` is
the minimum reduced cost of any completion of a state over the arcs kept by
reduced-cost fixing (arcs removed at construction cannot lead to an improving
path, so this loses nothing).

An entry carries two kinds of information:

* **Facts** (`slb`, `exact`): `slb <= V(state)`; if `exact`, `V(state) == slb`
  and the stored suffix attains it. Facts are absolute: they never depend on the
  incumbent, the thread or the prefix, so they stay true whatever happens later.
* **Claims** (`g`): "a search with prefix cost `g` has explored this state, or is
  exploring it right now". A later arrival with `g' >= g` is covered.

### 3.2 When may a finished sub-tree record a fact?

Every region of a node's sub-tree is exactly one of: a found complete solution;
a region cut off with a *proven* lower bound on its total cost (cheap bound,
assignment bound, "arc cost exceeds the threshold", or a stored fact of another
state); or infeasible. The frame keeps `lbTot`, the minimum of the cut-off
bounds. Then `V >= min(lbTot, best solution found)`, and if the best solution
found is `<= lbTot` it **is** `V` (that path becomes the stored suffix). The
condition `best <= lbTot` is the one that matters in parallel: another thread
can lower the incumbent right after this thread found a solution; regions pruned
afterwards have bounds below the solution found and could still hold something
better, so the node must not claim exactness. (Sequentially the condition always
holds.) A mutation test confirms the condition is needed, see section 6.

### 3.3 Why the frames are "tainted"

A node must not record a fact if some region of its sub-tree was *not* accounted
for by a proven bound or a solution:

* **Donation.** A busy thread hands the unexplored siblings of its shallowest
  open frame to idle threads. The frames from the task root up to that frame are
  tainted.
* **Covered by an in-progress claim** (line 1 against a state another thread is
  still exploring). The covered region's true cost is unknown to this thread.
  Treating it as "at least the threshold" would be wrong: the other thread may
  yet find something cheaper than the current threshold. All ancestors are tainted.

A tainted node still *claims* its state (so duplicates are pruned) but never
writes a fact. Removing either taint rule is caught by the invariant test (7/7
mutants caught, section 6).

**Global completeness.** Claim-based pruning relies on the claimant finishing its
exploration. A claim on state `Y` can only be relied on by a region *inside* the
sub-tree of another claimed state `X` if `set(Y)` strictly contains `set(X)`, so
the "waits for" relation is acyclic and every claim is eventually discharged
(unless the time limit stops the search, in which case `Optimal` is `no`).
Argued, tested, not formally proved.

### 3.4 Budget iterations and collisions

* The search is iterative deepening on the reduced-cost budget. The paper's
  line 1 assumes the threshold only *decreases*; across iterations it increases.
  Each iteration therefore starts a new **epoch**: entries of older epochs never
  match (O(1), no clearing of a multi-GB table).
* A hash collision (128-bit identity; probability negligible, not zero) could
  never silently produce a wrong *solution*: a suffix taken from the table is
  verified (right node set, precedences, existing arcs, cost equal to `slb`)
  before it is used, and `main.cpp` re-validates the final path against the raw
  matrix. A collision could still cause a wrong *prune*, as in the old table.

## 4. Parallel design

Alternatives considered:

| Alternative | Verdict |
|---|---|
| Private history table per thread | rejected: no sharing of what other threads learned, memory multiplied by the thread count |
| Shared table, entries written only after a sub-tree finishes (no claims) | rejected: two threads could explore the same large shallow state at the same time |
| Shared table with claims (chosen) | the second thread is pruned immediately (line 1); needs the taint rules above |
| ABDADA-style "deferred busy states" | not implemented: would revisit covered states later instead of pruning them, much more complexity |

What was built:

* **One shared lossy table**, 2 entries per bucket (depth-preferred slot +
  always-replace slot, as the old table), interleaved over NUMA nodes with
  `mbind`, lazily mapped. Entry = one 64-byte cache line.
* **Sequence lock per entry** (`history_table.cpp`): a writer takes the entry
  with one compare-and-swap on the version word and **gives up** if it is busy;
  a reader that sees an odd or changed version counts a miss. Updates are
  monotone merges (`g`: min, `slb`: max), so losing or reordering one only loses
  pruning power. ThreadSanitizer reported nothing (note: TSan does not model
  `atomic_thread_fence`, so this is weaker evidence than it sounds).
* **Suffix arena**: append-only, 2 bytes per node, size 1/8 of the table; exact
  suffixes are written before the entry becomes visible and never modified, so a
  reader can copy them without locking. When it is full, exact information is
  kept as a plain lower bound.
* **Work splitting is unchanged** (shared queue of prefix tasks); replayed prefix
  nodes are not registered (the donor already did).
* **Claims** are written when a node is explored; with one exact thread they are
  skipped (nobody could see them).
* **Prefetch** of the child's bucket before the cheap bound work (the key is
  known before the move is applied) hides most of the table's memory latency;
  without it one benchmark (`j48`) was ~20% slower than the old code.

## 5. Differences from the sequential algorithm in the paper (summary)

1. Suffix bound stored relative to the state (2.1).
2. Claims and tainting for states in progress in other threads (3.3).
3. Epoch per budget iteration (3.4).
4. The history lookup sits *between* the cheap in-arc bound and the (more
   expensive) assignment-bound repair, so a hit skips the repair.
5. Bounds are the solver's own (in-arc + incremental assignment bound); a node
   pruned by the assignment bound is stored with the bound it was pruned with
   (`threshold + 1 - g`), not its exact value (the repair is capped by the
   threshold).

## 6. Verification (measured)

| Check | Result |
|---|---|
| `tests/run_tests.sh 60 T` (60 random N=3..11 instances vs brute-force DP) | passed at T = 1, 2, 4, 8 |
| `tests/stress_hbd.sh 45 1000 REF` (N=8..38, ties, chains; 5 configurations incl. `--history-mb 1`, 4 threads; reference = DP or the pre-change solver) | 225 / 225 |
| `make verify` + `tests/verify_hbd.sh`: **every** table entry read or written is re-checked against an exact DP over the unvisited nodes (`slb <= V`, exact => `V == slb`); modes: default, `NO_ILS=1` (branch and bound finds all solutions itself), `FAKE_UB=1` (emulates a rival thread lowering the incumbent), scheduler-chaos yields | 500 + 500 + 500 instance-runs on the final code, no violation |
| Mutation testing of the verification (7 injected bugs: exact +1, bound +1, exact without the `best <= lbTot` condition, assignment-bound entry +2, missing cut-off bound, no taint on cover, no taint on donation) | all 7 detected (the `best <= lbTot` mutant only with `FAKE_UB`/`NO_ILS`, i.e. my first test set did *not* exercise it) |
| AddressSanitizer + UBSan, 40 random tests at 1 and 4 threads and two N=40-44 instances at 4 threads | clean |
| ThreadSanitizer, N=30 and N=40 instances, 4 threads, 4 MB table | clean |

The history paths are really exercised: in 62 stress runs the counters summed to
6,723 in-progress "covered" prunes, 55 solutions built from stored suffixes,
1,926 exact entries and 7,055 tainted frames.

Limits of the verification build: it checks states with at most 13 unvisited
nodes, so only small instances; the large-instance behaviour rests on the
end-to-end comparisons.

## 7. Performance (measured, 1 thread, synthetic instances)

Median of 3 runs of the final code vs the build before the change (same
instances, same flags). The ILS warm-up is time based, so node counts shift with
machine load (d50chain: 993k..1.09M new, 1.10M..1.22M old); times in this
sandbox vary by about +-10% between runs.

| Instance | old nodes | new nodes | old time | new time |
|---|---|---|---|---|
| b40 | 383,333 | 356,995 | 2.15 s | 1.86 s |
| f45 | 749,150 | 729,798 | 2.45 s | 2.54 s |
| j48 | 854,456 | 844,939 | 4.45 s | 4.64 s |
| l44ties | 361,358 | 356,301 | 2.64 s | 1.82 s |
| d50chain | 1,219,652 | 993,331 | 9.40 s | 7.08 s |

Single runs earlier: `i50` 1,778,939 -> 1,696,961 nodes (11.6 s vs 11.3 s),
`n50chain4` 5,501,058 -> 4,775,865 nodes (35.8 s vs 31.6 s). All costs and
`Optimal` flags are identical to the old solver.

**Reading:** 1-10% fewer nodes, wall time about equal. History Based Domination
adds three mechanisms to the old table (bound-based pruning of better prefixes,
direct construction, remembering bound-pruned nodes); they fire hundreds of
thousands of times (e.g. d50chain: 789k prunes by stored bound) but their effect
on the total node count is small *on these instances*. I do not claim a speed-up.

Oversubscribed multi-thread runs (4 and 8 threads on one core) show that node
counts follow the old code, and that tainting stays small: d50chain 326 / 1,243
tainted frames (4 / 8 threads), i50 1,426 / 4,732, out of ~0.5-1.7M nodes.

**Tuning switches** (compile-time, `exact_search.cpp`): `HBD_STORE_BOUND_PRUNED`
(default 1) and `HBD_MIN_REMAINING` (default 0, no history for states close to
the leaves). Measured on three instances: differences within run-to-run noise;
paper-faithful defaults kept.

## 8. Untested

* Multi-core speed-up, load balance and NUMA behaviour on the 32-core target;
  cache-line contention on shallow table entries is a design risk I could not
  measure.
* Large tables (GiB) and saturation; arena exhaustion on long runs.
* Real benchmark files (`prob_42`, `rbg048a`, `R_200_1000_1`) with this code.
* g++ 9.4 build (the code uses C++17 only; compiled with 13.3).
* A formal proof of the completeness argument in 3.3.

## 9. How to re-run the checks

```bash
make && bash tests/run_tests.sh 60 4                 # brute-force comparison
make verify                                          # builds ./sop_solver_verify
bash tests/verify_hbd.sh 100                         # every entry re-checked against exact DP
NO_ILS=1 bash tests/verify_hbd.sh 100 51000          # exact search finds all solutions itself
FAKE_UB=1 NO_ILS=1 bash tests/verify_hbd.sh 100 52000  # rival-thread emulation (costs not compared)
bash tests/stress_hbd.sh 45 1000 /path/to/reference_solver   # differential test, N up to 38
```
