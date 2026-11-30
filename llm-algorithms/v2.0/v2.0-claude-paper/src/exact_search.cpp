// =============================================================================
// exact_search.cpp -- exact solver: parallel depth-first branch and bound with
// History Based Domination and assignment-based reduced-cost bounding.
//
// Techniques implemented here (see ALGORITHMS.md, Table 2a/2c/2d/2e/2f):
//   * DFS branch and bound over path prefixes; branching = next node among the
//     precedence-available nodes (counter of unvisited cover-predecessors),
//     ordered by reduced arc cost
//   * Reduced-cost arc elimination: arcs with reduced cost > UB-1-LB0 are
//     removed before the search (AP dual potentials, Hungarian)
//   * Incremental lower bound: sum over unvisited nodes of the cheapest allowed
//     in-arc reduced cost, maintained with per-node pointers into in-arc lists
//     sorted by reduced cost, with an undo log
//   * Incremental assignment bound: the root AP matching and potentials are kept per
//     depth; one move removes a row and a column and is repaired by ONE shortest
//     augmenting path (Dijkstra on reduced costs, capped by the remaining budget)
//   * History Based Domination (Shobaki & Jamal, "An exact algorithm for the
//     sequential ordering problem", sec. 5.5, Alg. 3; mapping in
//     HISTORY_BASED_DOMINATION.md). A shared lock-free history table keyed by
//     (visited set, last node) (2x64-bit Zobrist hashes) stores, per state, the
//     cheapest prefix explored/claimed so far, a proven lower bound on the cost
//     of the suffix and, when known, the exact best suffix. A node whose state is
//     in the table is (1) pruned if a prefix at least as cheap is already being
//     explored, (2) pruned if its possible improvement cannot reach the required
//     improvement, or (3) completed directly by concatenating its prefix with the
//     stored best suffix, without enumerating its sub-tree. Every sub-tree that
//     is fully explored writes its own result back (finishFrame).
//   * Parallelism: shared work queue of path-prefix tasks; a busy thread donates
//     the unexplored siblings of its shallowest open frame whenever a thread
//     is idle (dynamic work splitting); shared atomic incumbent; threads pinned
//     in NUMA-aware order, per-thread state first-touched locally. All threads
//     share ONE history table; a sub-tree result is recorded only by a thread
//     that explored the node's whole sub-tree itself and whose result does not
//     depend on work that is still in progress elsewhere ("tainted" frames).
//   * Termination: search is exhausted when the queue is empty and every
//     worker is idle -> incumbent is proven optimal (all pruning is strict:
//     only completions with cost >= incumbent are discarded)
// Cost is tracked in REDUCED space: path cost = LB0 + sum of reduced arc costs,
// because every s->e path uses the same set of dual rows/columns.
// =============================================================================
#include "exact_search.hpp"

#include <algorithm>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "history_table.hpp"
#include "numa_topology.hpp"

namespace sop {

namespace {

// "No lower bound / no completion" marker for total reduced costs. Larger than
// NO_SOLUTION so that it also exceeds an unrestricted budget.
constexpr i64 INF_TOT = INT64_MAX / 2;

// Tuning switches of the history utilization (measured in DEVELOPMENT.md).
#ifndef HBD_STORE_BOUND_PRUNED
#define HBD_STORE_BOUND_PRUNED 1   // paper's Case 2: also remember nodes pruned by the assignment bound
#endif
#ifndef HBD_MIN_REMAINING
#define HBD_MIN_REMAINING 0        // no history for states with fewer than this many unvisited nodes
#endif
constexpr bool kStoreBoundPruned = HBD_STORE_BOUND_PRUNED != 0;
constexpr int kMinRemaining = HBD_MIN_REMAINING;

struct Task {
  std::vector<int> prefix;  // nodes after s, in visiting order
};

class SharedSearch {
 public:
  SharedSearch(const Model& m, const ApResult& ap, Incumbent& inc, const ExactOptions& opt,
               std::atomic<bool>& stop)
      : m(m), ap(ap), inc(inc), opt(opt), stop(stop), ht(opt.historyBytes) {
    n = m.n; s = m.s; e = m.e;
    lb0 = ap.valid && !ap.infeasible ? ap.lb : 0;
    buildArcLists();
    Rng rng(opt.seed);
    z1.resize(n); z2.resize(n); w1.resize(n); w2.resize(n);
    for (int i = 0; i < n; ++i) { z1[i] = rng.next(); z2[i] = rng.next(); w1[i] = rng.next(); w2[i] = rng.next(); }
  }

  ExactResult run();

  // ---- immutable problem data (shared, read-only during search) ----
  const Model& m;
  const ApResult& ap;
  Incumbent& inc;
  const ExactOptions& opt;
  std::atomic<bool>& stop;
  HistoryTable ht;
  int n = 0, s = 0, e = 0;
  i64 lb0 = 0;
  std::vector<int> outHead, outTo, inHead, inFrom;
  std::vector<i64> outR, inR;
  std::vector<u64> z1, z2, w1, w2;
  bool trivialDone = false;  // a node has no admissible in/out arc: nothing better exists

  std::atomic<i64> budget{NO_SOLUTION};  // current iterative-deepening limit on reduced path cost
  i64 ubBudget() const {                 // largest reduced path cost that can still beat the incumbent
    const i64 ub = inc.cost();
    return ub >= NO_SOLUTION ? NO_SOLUTION : ub - 1 - lb0;
  }
#ifdef SOP_HBD_VERIFY
  // Debug only (SOP_HBD_FAKE_UB=1): emulates a rival thread that keeps lowering the incumbent right
  // after leaves are found. The final result is then NOT meaningful; only the invariants of the
  // history entries are checked (they must hold whatever the pruning threshold does).
  std::atomic<i64> dbgCap{NO_SOLUTION};
  bool dbgFake = std::getenv("SOP_HBD_FAKE_UB") != nullptr;
  i64 maxRed() const { return std::min({ubBudget(), budget.load(std::memory_order_relaxed), dbgCap.load(std::memory_order_relaxed)}); }
#else
  i64 maxRed() const { return std::min(ubBudget(), budget.load(std::memory_order_relaxed)); }
#endif

  // ---- work queue ----
  std::mutex qmu;
  std::condition_variable qcv;
  std::deque<Task> queue;
  int idle = 0;
  bool done = false;
  bool incomplete = false;
  std::atomic<int> demand{0};  // idle workers not yet covered by queued tasks

  void updateDemandLocked() {
    int d = idle - static_cast<int>(queue.size());
    demand.store(d > 0 ? d : 0, std::memory_order_relaxed);
  }
  bool acquire(Task& t);
  void donate(std::vector<Task>& tasks);

 private:
  void buildArcLists();
};

// ---- Arc lists in CSR form, sorted by reduced cost, filtered by the gap -----
void SharedSearch::buildArcLists() {
  const i64 mr = maxRed();
  std::vector<std::vector<std::pair<i64, int>>> outs(n), ins(n);
  for (int i = 0; i < n; ++i) {
    if (i == e) continue;
    for (int j = 0; j < n; ++j) {
      if (j == s) continue;
      const i64 c = m.c(i, j);
      if (c >= INF_COST) continue;
      i64 r = c - (ap.valid && !ap.infeasible ? ap.a[i] + ap.b[j] : 0);
      if (r < 0) r = 0;  // numerical safety (cannot happen with exact integer duals)
      if (r > mr) continue;  // Reduced-cost fixing: this arc cannot be in an improving path
      outs[i].emplace_back(r, j);
      ins[j].emplace_back(r, i);
    }
  }
  outHead.assign(n + 1, 0);
  inHead.assign(n + 1, 0);
  for (int i = 0; i < n; ++i) {
    std::sort(outs[i].begin(), outs[i].end());
    std::sort(ins[i].begin(), ins[i].end());
    outHead[i + 1] = outHead[i] + static_cast<int>(outs[i].size());
    inHead[i + 1] = inHead[i] + static_cast<int>(ins[i].size());
    if (i != e && outs[i].empty()) trivialDone = true;
    if (i != s && ins[i].empty()) trivialDone = true;
  }
  outTo.resize(outHead[n]); outR.resize(outHead[n]);
  inFrom.resize(inHead[n]); inR.resize(inHead[n]);
  for (int i = 0; i < n; ++i) {
    int a = outHead[i];
    for (auto& pr : outs[i]) { outR[a] = pr.first; outTo[a++] = pr.second; }
    int b = inHead[i];
    for (auto& pr : ins[i]) { inR[b] = pr.first; inFrom[b++] = pr.second; }
  }
}

bool SharedSearch::acquire(Task& t) {
  std::unique_lock<std::mutex> lk(qmu);
  ++idle;
  updateDemandLocked();
  for (;;) {
    if (stop.load(std::memory_order_relaxed)) {  // time limit: leave; unfinished work => incomplete
      if (!queue.empty()) incomplete = true;
      else if (idle == opt.threads) done = true;  // everything had actually finished
      qcv.notify_all();
      return false;
    }
    if (!queue.empty()) {
      t = std::move(queue.front());
      queue.pop_front();
      --idle;
      updateDemandLocked();
      return true;
    }
    if (idle == opt.threads) { done = true; qcv.notify_all(); return false; }  // all idle, queue empty
    if (done) return false;
    qcv.wait_for(lk, std::chrono::milliseconds(20));
  }
}

void SharedSearch::donate(std::vector<Task>& tasks) {
  {
    std::lock_guard<std::mutex> lk(qmu);
    for (auto& t : tasks) queue.push_back(std::move(t));
    updateDemandLocked();
  }
  qcv.notify_all();
}

// =============================================================================
// Worker: owns all per-thread DFS state.
// =============================================================================
class Worker {
 public:
  Worker(SharedSearch& S, int id) : S(S), id(id) {}
  void run();
  u64 nodes = 0;

 private:
  struct Frame {
    int node;
    int idx;        // next out-arc (absolute index) to try
    int undoMark;
    i64 gred;       // reduced cost of the prefix
    i64 hsumPrev;   // incremental bound before entering this node
    // ---- history bookkeeping (see finishFrame) ----
    i64 lbTot = INF_TOT;    // min proven lower bound on the TOTAL reduced cost over all regions of
                            // this node's sub-tree that were cut off without being enumerated
    u32 leafSeq0 = 0;       // worker's leaf counter when the node was entered
    bool tainted = false;   // sub-tree not fully accounted for by this worker (donation / in-progress cover)
    bool tracked = false;   // node is registered in the history table (claim written)
    u64 k1 = 0, k2 = 0;     // history key of the node's state
  };
  struct Undo { int w; int idx; i64 mi; };

  SharedSearch& S;
  int id;
  int n = 0;
  std::vector<char> visited;
  std::vector<int> cnt, ptr, pathPos, path;
  std::vector<i64> mi;
  std::vector<Frame> frames;
  std::vector<Undo> undo;
  // Incremental assignment (AP) state, one snapshot per depth (reduced-cost space)
  std::vector<i64> apA, apB, apDual;   // row/col potentials, dual objective
  std::vector<int> apRM, apCM;         // row->col and col->row mates (-1 = none)
  std::vector<i64> dist;               // Dijkstra labels (per column)
  std::vector<int> prevRow, stampCol;
  int stamp = 0;
  std::vector<std::pair<int, int>> fin; // finalized (column, its old mate row)
  bool apStep(int v, int u, i64 gredChild, i64 mr);
  int depth = 0;
  i64 hsum = 0;
  u64 H1 = 0, H2 = 0;
  u64 tick = 0, donTick = 0;
  // ---- history based domination state ----
  i64 curMr = 0;                      // pruning threshold used by the last pushCheap
  i64 pruneLB = INF_TOT;              // proven lower bound on the total cost of the child just pruned
  u32 leafSeq = 0;                    // number of complete solutions seen by this worker
  i64 lastLeafTot = INF_TOT;          // reduced total of the most recent one (always the best so far
                                      // inside any open sub-tree: successive leaves strictly improve)
  std::vector<int> lastLeafPath;      // ... and its full path s .. e
  std::vector<int> sufBuf;            // scratch: suffix read from the history table
  std::vector<u32> mark;              // scratch for suffix verification
  u32 markStamp = 0;

  void initRoot();
  bool pushCheap(int u, i64 r);             // apply move, incremental bounds (no assignment repair yet)
  void pop();                               // undo last move
  bool enter(int u, i64 r, bool useHist);   // push + bounds + history utilization + leaf handling
  bool findArc(int v, int u, i64& r) const;
  void runTask(const Task& t);
  void tryDonate(int baseDepth);
  bool timeUp();
  void notePrune(int frameIdx, i64 lb) {    // sub-tree region of frame `frameIdx` cut off with total >= lb
    if (lb < frames[frameIdx].lbTot) frames[frameIdx].lbTot = lb;
  }
  void recordLeaf(i64 reducedTotal);
  bool tryConstruct(const HistoryHit& h, i64 g);   // Alg. 3 lines 8-12
  void finishFrame(int f, int baseDepth);          // write a fully explored node's result to the history
#ifdef SOP_HBD_VERIFY
  // Debug build only (make verify): recomputes the TRUE best suffix cost of the current state
  // by dynamic programming over the unvisited nodes (allowed arcs only) and checks every
  // history entry that is read or written against it. Aborts on any violation.
  std::vector<i64> dbgR;
  Rng chaos{12345};
  i64 dbgSuffixMin();                               // INF_TOT if no completion; -2 if too large to check
  void dbgCheckEntry(const char* where, i64 slb, bool exact);
#endif

 public:
  HistoryStats st;
};

void Worker::initRoot() {
  n = S.n;
#ifdef SOP_HBD_VERIFY
  chaos.reseed(12345 + 7919ull * (id + 1));
#endif
  visited.assign(n, 0);
  cnt.assign(n, 0);
  ptr.assign(n, 0);
  pathPos.assign(n, 0);
  path.assign(n + 1, 0);
  mi.assign(n, 0);
  frames.assign(n + 2, Frame());
  undo.clear();
  undo.reserve(4096);
  for (int v = 0; v < n; ++v) cnt[v] = static_cast<int>(S.m.preds[v].size());
  visited[S.s] = 1;
  path[0] = S.s;
  pathPos[S.s] = 0;
  depth = 0;
  H1 = S.z1[S.s];
  H2 = S.z2[S.s];
  for (int x : S.m.succs[S.s]) --cnt[x];
  hsum = 0;
  for (int u = 0; u < n; ++u) {
    if (u == S.s) continue;
    ptr[u] = S.inHead[u];  // all in-arcs allowed at the root (s is the current node)
    mi[u] = S.inR[ptr[u]];
    hsum += mi[u];
  }
  frames[0] = Frame{S.s, S.outHead[S.s], 0, 0, hsum};
  frames[0].tainted = true;  // the root state is never recorded
  mark.assign(n, 0);
  markStamp = 0;
  lastLeafPath.assign(n, 0);
  leafSeq = 0;
  lastLeafTot = INF_TOT;
  // AP snapshot at depth 0 = root optimum: potentials 0 in reduced space, dual 0
  const size_t sz = static_cast<size_t>(n + 2) * n;
  apA.assign(sz, 0); apB.assign(sz, 0); apRM.assign(sz, -1); apCM.assign(sz, -1);
  apDual.assign(n + 2, 0);
  for (int i = 0; i < n; ++i) { apRM[i] = S.ap.rowMate[i]; apCM[i] = S.ap.colMate[i]; }
  dist.assign(n, 0); prevRow.assign(n, -1); stampCol.assign(n, 0);
  fin.reserve(n);
}

// Child of the current node via arc (v,u): drop row v and column u from the
// parent's optimal assignment and repair it with one shortest augmenting path.
// Returns false if no perfect assignment exists or the repaired bound exceeds
// the budget (child pruned). Bound semantics: dual objective = sum of reduced
// costs of the matched arcs = lower bound on the reduced cost of the completion.
bool Worker::apStep(int v, int u, i64 gredChild, i64 mr) {
  const int d = depth;                       // child depth (already incremented)
  const size_t po = static_cast<size_t>(d - 1) * n, co = static_cast<size_t>(d) * n;
  const i64 base = apDual[d - 1] - apA[po + v] - apB[po + u];
  const i64 cap = mr - gredChild - base;     // largest affordable augmentation cost
  if (cap < 0) return false;
  std::copy(apA.begin() + po, apA.begin() + po + n, apA.begin() + co);
  std::copy(apB.begin() + po, apB.begin() + po + n, apB.begin() + co);
  std::copy(apRM.begin() + po, apRM.begin() + po + n, apRM.begin() + co);
  std::copy(apCM.begin() + po, apCM.begin() + po + n, apCM.begin() + co);
  i64* a = &apA[co]; i64* b = &apB[co]; int* rm = &apRM[co]; int* cm = &apCM[co];
  const int w = rm[v], x = cm[u];
  rm[v] = -1; cm[u] = -1;
  if (w == u) { apDual[d] = base; return true; }  // matched arc (v,u) removed, still optimal
  // free row x, free column w
  rm[x] = -1; cm[w] = -1;
  ++stamp;
  fin.clear();
  struct HE { i64 d; int j; bool operator>(const HE& o) const { return d > o.d; } };
  static thread_local std::vector<HE> heapBuf;  // binary min-heap storage reused across calls
  heapBuf.clear();
  auto relaxRow = [&](int i, i64 di) {
    for (int arc = S.outHead[i]; arc < S.outHead[i + 1]; ++arc) {
      const int j = S.outTo[arc];
      if (visited[j]) continue;                 // column already consumed (includes u)
      const i64 rp = S.outR[arc] - a[i] - b[j];
      const i64 nd = di + rp;
      if (nd > cap) continue;
      if (stampCol[j] != stamp) { stampCol[j] = stamp; dist[j] = nd; prevRow[j] = i; heapBuf.push_back({nd, j}); std::push_heap(heapBuf.begin(), heapBuf.end(), std::greater<HE>()); }
      else if (nd < dist[j]) { dist[j] = nd; prevRow[j] = i; heapBuf.push_back({nd, j}); std::push_heap(heapBuf.begin(), heapBuf.end(), std::greater<HE>()); }
    }
  };
  relaxRow(x, 0);
  i64 D = -1;
  static thread_local std::vector<int> finMark;
  if (static_cast<int>(finMark.size()) < n) finMark.assign(n, 0);
  static thread_local int finStamp = 0;
  ++finStamp;
  while (!heapBuf.empty()) {
    std::pop_heap(heapBuf.begin(), heapBuf.end(), std::greater<HE>());
    const HE h = heapBuf.back();
    heapBuf.pop_back();
    if (finMark[h.j] == finStamp || h.d != dist[h.j]) continue;  // stale entry
    finMark[h.j] = finStamp;
    if (h.j == w) { D = h.d; break; }
    const int i2 = cm[h.j];                      // row currently matched to this column
    fin.emplace_back(h.j, i2);
    relaxRow(i2, h.d);
  }
  if (D < 0) return false;                       // no augmenting path within budget
  // dual update on finalized columns/rows, then augment along prevRow chain
  a[x] += D;
  for (auto& f : fin) {
    const i64 delta = D - dist[f.first];
    b[f.first] -= delta;
    a[f.second] += delta;
  }
  int j = w;
  for (;;) {
    const int i = prevRow[j];
    const int nextj = rm[i];                     // previous column of row i (-1 for x)
    rm[i] = j; cm[j] = i;
    if (i == x) break;
    j = nextj;
  }
  apDual[d] = base + D;
  return true;
}


// Move from path[depth] to u. Maintains: visited, cover-predecessor counters,
// Zobrist hashes, and the "cheapest allowed in-arc" bound. The old current node
// v stops being an allowed predecessor, so only nodes whose pointer sits on v
// need to advance (each such change is logged for undo).
// This is the CHEAP part of a move; the assignment-bound repair (apStep) is done
// by enter() after the history lookup, so that a history hit skips it.
// On failure the child is pruned and pruneLB holds a proven lower bound on the
// total reduced cost of every completion through it (INF_TOT: none exists).
bool Worker::pushCheap(int u, i64 r) {
  const int v = path[depth];
  Frame& nf = frames[depth + 1];
  nf.node = u;
  nf.gred = frames[depth].gred + r;
  nf.undoMark = static_cast<int>(undo.size());
  nf.hsumPrev = hsum;
  nf.idx = S.outHead[u];
  nf.lbTot = INF_TOT;
  nf.leafSeq0 = leafSeq;
  nf.tainted = false;
  nf.tracked = false;
  ++depth;
  path[depth] = u;
  pathPos[u] = depth;
  visited[u] = 1;
  H1 ^= S.z1[u];
  H2 ^= S.z2[u];
  for (int x : S.m.succs[u]) --cnt[x];
  hsum -= mi[u];
  const i64 mr = S.maxRed();
  for (int a = S.outHead[v]; a < S.outHead[v + 1]; ++a) {
    // a node whose pointer sits on v with r > mr would already have pruned the parent
    if (S.outR[a] > mr) break;
    const int w = S.outTo[a];
    if (visited[w]) continue;
    int idx = ptr[w];
    if (S.inFrom[idx] != v) continue;
    undo.push_back(Undo{w, idx, mi[w]});
    const int end = S.inHead[w + 1];
    ++idx;
    while (idx < end) {
      const int p = S.inFrom[idx];
      if (!visited[p] || p == u) break;
      ++idx;
    }
    if (idx == end) { pruneLB = INF_TOT; return false; }  // w has no admissible predecessor left: dead end
    hsum += S.inR[idx] - mi[w];
    ptr[w] = idx;
    mi[w] = S.inR[idx];
  }
  if (nf.gred + hsum > mr) { pruneLB = nf.gred + hsum; return false; }
  curMr = mr;
  return true;
}

void Worker::pop() {
  const Frame& f = frames[depth];
  const int u = f.node;
  while (static_cast<int>(undo.size()) > f.undoMark) {
    const Undo& r = undo.back();
    ptr[r.w] = r.idx;
    mi[r.w] = r.mi;
    undo.pop_back();
  }
  hsum = f.hsumPrev;
  for (int x : S.m.succs[u]) ++cnt[x];
  H1 ^= S.z1[u];
  H2 ^= S.z2[u];
  visited[u] = 0;
  --depth;
}

// Child of the current node via arc (v,u). Order of the tests (cheapest first):
//   1. incremental cheap bound / dead end                   (pushCheap)
//   2. history utilization on the child's state             (Alg. 3, below)
//   3. assignment bound (one augmenting path)               (apStep)
//   4. leaf handling, or the child is explored and claimed in the history
// Returns true iff the child's sub-tree has to be explored (the move stays applied).
bool Worker::enter(int u, i64 r, bool useHist) {
  const int parent = depth;
  pruneLB = INF_TOT;
  if (useHist) {  // the child's history key is known before the move is applied: start the memory access now
    u64 pk = H1 ^ S.z1[u] ^ S.w1[u];
    S.ht.prefetch(pk == 0 ? 1 : pk);
  }
#ifdef SOP_HBD_VERIFY
  if ((chaos.next() & 31) == 0) std::this_thread::yield();  // scheduler chaos: provoke rare interleavings
#endif
  if (!pushCheap(u, r)) { pop(); notePrune(parent, pruneLB); return false; }
  Frame& nf = frames[depth];
  const i64 g = nf.gred;                       // prefix cost of the "current node" in Alg. 3
  const bool leaf = (depth == n - 1);          // complete path s ... e
  const bool hist = useHist && !leaf && n - 1 - depth >= kMinRemaining && S.ht.ok();
  u64 k1 = 0, k2 = 0;
  if (hist) {
    k1 = H1 ^ S.w1[u];   // H1 already contains z1[u] (applied by pushCheap)
    k2 = H2 ^ S.w2[u];
    if (k1 == 0) k1 = 1;
    ++st.lookups;
    const HistoryHit h = S.ht.lookup(k1, k2);  // is there a similar "history node"?
    if (h.found) {
      ++st.hits;
#ifdef SOP_HBD_VERIFY
      dbgCheckEntry("lookup", h.slb, h.exact);
#endif
      // Alg. 3 lines 3-5. possible improvement = h.g - g; required improvement =
      // (h.g + h.slb) - bestCost, so "possible <= required" <=> g + h.slb >= bestCost.
      // bestCost is the current threshold: only totals <= curMr are of interest.
      const i64 tot = h.slb >= SLB_INFINITE ? INF_TOT : g + h.slb;
      if (tot > curMr) {
        ++st.prunedByBound;
        pop();
        notePrune(parent, tot);                // region proven to cost >= tot
        return false;
      }
      // Alg. 3 lines 8-12: the history node knows its best suffix and the current prefix
      // is good enough to beat the threshold with it: build the schedule directly.
      if (h.exact && tryConstruct(h, g)) {
        ++st.constructed;
        pop();
        return false;
      }
      // Alg. 3 line 1: a prefix at least as cheap is already explored or in progress (in
      // another thread). The result is not known to this node's ancestors, so they must not
      // record theirs (taint); the final answer is still complete because that exploration
      // will find everything this node could find (see HISTORY_BASED_DOMINATION.md).
      if (g >= h.g) {
        ++st.prunedCovered;
        pop();
        frames[parent].tainted = true;
        return false;
      }
    }
  }
  if (!apStep(path[depth - 1], u, g, curMr)) {  // assignment bound exceeds the threshold
    const i64 lb = curMr + 1;
    if (hist && kStoreBoundPruned) {             // paper's Case 2: remember the pruned node
#ifdef SOP_HBD_VERIFY
      dbgCheckEntry("bound-pruned write", std::max<i64>(0, lb - g), false);
#endif
      S.ht.store(k1, k2, depth, g, std::max<i64>(0, lb - g), nullptr, 0);
      ++st.boundEntries;
    }
    pop();
    notePrune(parent, lb);
    return false;
  }
  if (leaf) {
    ++nodes;
    const i64 total = S.lb0 + nf.gred;
    if (total < S.inc.cost()) S.inc.offer(total, std::vector<int>(path.begin(), path.begin() + n), "B&B");
    recordLeaf(nf.gred);
#ifdef SOP_HBD_VERIFY
    if (S.dbgFake) {
      const i64 cap = std::max<i64>(0, nf.gred - 1 - static_cast<i64>(chaos.next() % 4));
      i64 old = S.dbgCap.load();
      while (cap < old && !S.dbgCap.compare_exchange_weak(old, cap)) {}
    }
    std::this_thread::yield();                   // let other threads improve the incumbent right now
    if (chaos.next() & 1) std::this_thread::sleep_for(std::chrono::microseconds(50));
#endif
    pop();
    return false;
  }
  if (hist) {                                    // Alg. 3 lines 6-7: this node now represents the state
    // The claim only matters while the node is in progress, i.e. for OTHER threads that may arrive
    // at the same state meanwhile. With a single exact thread nobody can, and the completion
    // write (finishFrame) records the same prefix cost, so the write is skipped.
    if (S.opt.threads > 1) {
      S.ht.store(k1, k2, depth, g, 0, nullptr, 0);
      ++st.claims;
    }
    nf.tracked = true;
    nf.k1 = k1;
    nf.k2 = k2;
  }
  ++nodes;
  return true;
}

// A complete solution (reduced total) was found below the open frames: remember it.
// Successive solutions of one worker strictly improve, so inside any open sub-tree the
// most recent one is the best one found there.
void Worker::recordLeaf(i64 reducedTotal) {
  lastLeafTot = reducedTotal;
  lastLeafPath.assign(path.begin(), path.begin() + n);
  ++leafSeq;
}

#ifdef SOP_HBD_VERIFY
i64 Worker::dbgSuffixMin() {
  if (dbgR.empty()) {
    dbgR.assign(static_cast<size_t>(n) * n, INF_TOT);
    for (int i = 0; i < n; ++i)
      for (int a = S.outHead[i]; a < S.outHead[i + 1]; ++a) dbgR[static_cast<size_t>(i) * n + S.outTo[a]] = S.outR[a];
  }
  std::vector<int> rem, idx(n, -1);
  for (int v = 0; v < n; ++v) if (!visited[v]) { idx[v] = static_cast<int>(rem.size()); rem.push_back(v); }
  const int r = static_cast<int>(rem.size());
  if (r == 0) return 0;
  if (r > 13) return -2;
  std::vector<u32> pm(r, 0);
  for (int i = 0; i < r; ++i)
    for (int p : S.m.preds[rem[i]]) if (!visited[p]) pm[i] |= 1u << idx[p];
  const size_t full = (static_cast<size_t>(1) << r) - 1;
  std::vector<i64> dp((full + 1) * r, INF_TOT);
  const int cur = path[depth];
  for (int i = 0; i < r; ++i)
    if (pm[i] == 0) {
      const i64 c = dbgR[static_cast<size_t>(cur) * n + rem[i]];
      if (c < INF_TOT) dp[(static_cast<size_t>(1) << i) * r + i] = c;
    }
  for (size_t mask = 1; mask <= full; ++mask)
    for (int l = 0; l < r; ++l) {
      const i64 d = dp[mask * r + l];
      if (d >= INF_TOT) continue;
      for (int j = 0; j < r; ++j) {
        if (mask >> j & 1) continue;
        if (pm[j] & ~static_cast<u32>(mask)) continue;
        const i64 c = dbgR[static_cast<size_t>(rem[l]) * n + rem[j]];
        if (c >= INF_TOT) continue;
        i64& t = dp[(mask | (static_cast<size_t>(1) << j)) * r + j];
        if (d + c < t) t = d + c;
      }
    }
  return idx[S.e] >= 0 ? dp[full * r + idx[S.e]] : INF_TOT;
}
void Worker::dbgCheckEntry(const char* where, i64 slb, bool exact) {
  const i64 V = dbgSuffixMin();
  if (V == -2) return;
  bool bad = false;
  if (slb >= SLB_INFINITE) bad = V < INF_TOT;
  else if (exact) bad = V != slb;
  else bad = V < slb;
  if (bad) {
    std::fprintf(stderr, "HBD VERIFY FAILURE at %s: depth=%d slb=%lld exact=%d trueSuffix=%lld\n", where, depth,
                 static_cast<long long>(slb), exact ? 1 : 0, static_cast<long long>(V));
    std::abort();
  }
}
#endif

// Alg. 3 lines 8-12. The history node's best suffix is appended to the current prefix.
// The suffix is verified (it must consist exactly of the unvisited nodes, respect all
// precedences, use existing arcs and cost exactly h.slb): protects against hash collisions.
bool Worker::tryConstruct(const HistoryHit& h, i64 g) {
  if (!S.ht.copySuffix(h.suffixRef, sufBuf)) return false;
  if (static_cast<int>(sufBuf.size()) != n - 1 - depth) return false;
  ++markStamp;
  i64 cost = 0;
  int prev = path[depth];
  for (int x : sufBuf) {
    if (x < 0 || x >= n || visited[x] || mark[x] == markStamp) return false;
    for (int p : S.m.preds[x])
      if (!visited[p] && mark[p] != markStamp) return false;
    i64 rr = 0;
    if (!findArc(prev, x, rr)) return false;
    cost += rr;
    mark[x] = markStamp;
    prev = x;
  }
  if (prev != S.e || cost != h.slb) return false;
  const i64 total = g + cost;
  if (total > curMr) return false;  // (cannot happen: tested by the caller)
  lastLeafPath.assign(path.begin(), path.begin() + depth + 1);
  lastLeafPath.insert(lastLeafPath.end(), sufBuf.begin(), sufBuf.end());
  lastLeafTot = total;
  ++leafSeq;
  ++nodes;  // a complete path was reached without enumeration
  if (S.lb0 + total < S.inc.cost()) S.inc.offer(S.lb0 + total, lastLeafPath, "history");
  return true;
}

// Called when the whole sub-tree below frame f has been explored by THIS worker.
//  * the frame's cut-off regions and its taint flag are handed to the parent frame;
//  * if the node is registered in the history and its result is trustworthy, its
//    suffix lower bound (and, when a solution was found below it that no cut-off
//    region can beat, the exact best suffix) is written to the table.
// Value argument: let V = best total over all completions of the node. Every region of
// the sub-tree is either a found leaf, a region proven to cost >= some bound (lbTot
// collects the minimum), or infeasible. So V >= min(lbTot, best leaf); and if the best
// leaf found is <= lbTot, it IS the optimum: V = best leaf, with that path as suffix.
void Worker::finishFrame(int f, int baseDepth) {
  Frame& F = frames[f];
  if (f > baseDepth) {
    Frame& P = frames[f - 1];
    if (F.lbTot < P.lbTot) P.lbTot = F.lbTot;
    if (F.tainted) P.tainted = true;
  }
  if (!F.tracked) return;
  if (F.tainted) { ++st.taintedFrames; return; }
  const bool leafFound = leafSeq != F.leafSeq0;
  const i64 best = leafFound ? lastLeafTot : INF_TOT;
  const i64 v = std::min(F.lbTot, best);
  i64 slb;
  const int* suf = nullptr;
  int len = 0;
  const bool exact = leafFound && best <= F.lbTot;
  if (v >= INF_TOT) slb = SLB_INFINITE;               // no completion exists at all
  else slb = std::max<i64>(0, v - F.gred);
  if (exact) {
    slb = best - F.gred;
    suf = lastLeafPath.data() + f + 1;                // nodes after the state's last node
    len = n - 1 - f;
    ++st.exactEntries;
  }
#ifdef SOP_HBD_VERIFY
  if (f == depth) dbgCheckEntry("completion write", slb, exact);
#endif
  S.ht.store(F.k1, F.k2, f, F.gred, slb, suf, len);
  ++st.completions;
}

bool Worker::findArc(int v, int u, i64& r) const {
  for (int a = S.outHead[v]; a < S.outHead[v + 1]; ++a)
    if (S.outTo[a] == u) { r = S.outR[a]; return true; }
  return false;
}

bool Worker::timeUp() {
  if (S.stop.load(std::memory_order_relaxed)) return true;
  if (globalClock().seconds() >= S.opt.deadline) {
    S.stop.store(true, std::memory_order_relaxed);
    return true;
  }
  return false;
}

// Dynamic work splitting: give the unexplored siblings of the shallowest open
// frame to idle workers (as path-prefix tasks).
void Worker::tryDonate(int baseDepth) {
  const i64 mr = S.maxRed();
  for (int f = baseDepth; f <= depth; ++f) {
    Frame& F = frames[f];
    const int aend = S.outHead[F.node + 1];
    std::vector<Task> tasks;
    for (int a = F.idx; a < aend; ++a) {
      if (F.gred + S.outR[a] > mr) break;
      const int u = S.outTo[a];
      if (visited[u] && pathPos[u] <= f) continue;  // already on the prefix at that time
      bool ready = true;
      for (int p : S.m.preds[u])
        if (!visited[p] || pathPos[p] > f) { ready = false; break; }
      if (!ready) continue;
      Task t;
      t.prefix.assign(path.begin() + 1, path.begin() + f + 1);
      t.prefix.push_back(u);
      tasks.push_back(std::move(t));
    }
    if (!tasks.empty()) {
      F.idx = aend;  // siblings now belong to the queue
      // Part of the sub-trees of frames baseDepth..f is now explored by other workers:
      // this worker can no longer vouch for their complete result.
      for (int q = baseDepth; q <= f; ++q) frames[q].tainted = true;
      S.donate(tasks);
      return;
    }
  }
}

void Worker::runTask(const Task& t) {
  const size_t L = t.prefix.size();
  bool ok = true;
  for (size_t k = 0; k < L && ok; ++k) {
    const int u = t.prefix[k];
    const int v = path[depth];
    i64 r = 0;
    if (visited[u] || cnt[u] != 0 || !findArc(v, u, r)) { ok = false; break; }
    if (!enter(u, r, k + 1 == L)) { ok = false; break; }
    if (k + 1 < L) frames[depth].idx = S.outHead[u + 1];  // replayed prefix frame: closed
  }
  if (ok) {
    if (L == 0) ++nodes;  // root
    const int baseDepth = depth;
    bool interrupted = false;
    for (;;) {
      Frame& F = frames[depth];
      const int aend = S.outHead[F.node + 1];
      const i64 mr = S.maxRed();
      bool found = false;
      while (F.idx < aend) {
        const int a = F.idx++;
        const i64 r = S.outR[a];
        if (F.gred + r > mr) {  // arcs are sorted by reduced cost: the rest is cut off, total >= gred + r
          notePrune(depth, F.gred + r);
          F.idx = aend;
          break;
        }
        const int u = S.outTo[a];
        if (visited[u] || cnt[u] != 0) continue;
        if (enter(u, r, true)) { found = true; break; }
      }
      if (found) {
        if ((++tick & 127) == 0 && timeUp()) { interrupted = true; break; }
        if (S.demand.load(std::memory_order_relaxed) > 0 && (++donTick & 15) == 0) tryDonate(baseDepth);
        continue;
      }
      finishFrame(depth, baseDepth);  // sub-tree complete: propagate and record
      if (depth == baseDepth) break;
      pop();
    }
    if (interrupted) {
      std::lock_guard<std::mutex> lk(S.qmu);
      S.incomplete = true;
    }
  }
  while (depth > 0) pop();  // unwind to the root state
}

void Worker::run() {
  pinCurrentThread(S.opt.cpuOffset + id);  // NUMA-aware placement before first touch
  initRoot();
  Task t;
  while (S.acquire(t)) runTask(t);
}

ExactResult SharedSearch::run() {
  ExactResult res;
  if (!ht.ok()) logf("warning: history table allocation failed; history based domination disabled");
  else logf("history table: %zu MiB entries + %zu MiB suffix arena", ht.bytes() >> 20, ht.arenaBytes() >> 20);
  if (trivialDone) {  // some node has no admissible arc within the gap: incumbent is optimal
    res.completed = true;
    return res;
  }
  // Iterative deepening on the reduced-cost budget B ("gap budget"): path cost =
  // LB0 + reduced cost, so iteration B searches exhaustively for paths with cost
  // <= LB0 + B. A failed iteration raises the proven lower bound to LB0+B+1; the
  // first success gives an incumbent; the iteration whose budget reaches
  // UB-1-LB0 is the optimality proof. Geometric growth bounds the overhead.
  const i64 CAP = static_cast<i64>(1) << 50;
  logf("exact search: %zu arcs kept after reduced-cost elimination (root LB %lld)", outR.size(),
       static_cast<long long>(lb0));
  i64 B = 0;
  for (int iter = 0;; ++iter) {
    const bool finalIter = B >= ubBudget() || B >= CAP;
    budget.store(finalIter ? NO_SOLUTION : B, std::memory_order_relaxed);
    ht.newEpoch();  // entries of a smaller budget are not valid for a larger one: O(1) invalidation
    {
      std::lock_guard<std::mutex> lk(qmu);
      queue.clear();
      queue.push_back(Task());  // root task
      idle = 0; done = false; incomplete = false;
      updateDemandLocked();
    }
    std::vector<Worker> workers;
    workers.reserve(opt.threads);
    for (int i = 0; i < opt.threads; ++i) workers.emplace_back(*this, i);
    std::vector<std::thread> th;
    for (int i = 1; i < opt.threads; ++i) th.emplace_back([&workers, i]() { workers[i].run(); });
    workers[0].run();
    for (auto& t : th) t.join();
    u64 it = 0;
    HistoryStats hs;
    for (auto& w : workers) {
      it += w.nodes;
      hs.lookups += w.st.lookups; hs.hits += w.st.hits; hs.prunedByBound += w.st.prunedByBound;
      hs.prunedCovered += w.st.prunedCovered; hs.constructed += w.st.constructed; hs.claims += w.st.claims;
      hs.boundEntries += w.st.boundEntries; hs.completions += w.st.completions;
      hs.exactEntries += w.st.exactEntries; hs.taintedFrames += w.st.taintedFrames;
    }
    res.nodes += it;
    res.hist.lookups += hs.lookups; res.hist.hits += hs.hits; res.hist.prunedByBound += hs.prunedByBound;
    res.hist.prunedCovered += hs.prunedCovered; res.hist.constructed += hs.constructed;
    res.hist.claims += hs.claims; res.hist.boundEntries += hs.boundEntries;
    res.hist.completions += hs.completions; res.hist.exactEntries += hs.exactEntries;
    res.hist.taintedFrames += hs.taintedFrames;
    if (hs.lookups > 0)
      logf("history (budget iteration %d): %llu lookups, %llu hits; pruned by stored bound %llu, as covered %llu; "
           "%llu solutions built from a stored suffix; entries written: %llu claims, %llu bound-pruned, "
           "%llu completed (%llu exact), %llu not recordable",
           iter, (unsigned long long)hs.lookups, (unsigned long long)hs.hits, (unsigned long long)hs.prunedByBound,
           (unsigned long long)hs.prunedCovered, (unsigned long long)hs.constructed, (unsigned long long)hs.claims,
           (unsigned long long)hs.boundEntries, (unsigned long long)hs.completions,
           (unsigned long long)hs.exactEntries, (unsigned long long)hs.taintedFrames);
    if (!(done && !incomplete)) { res.completed = false; return res; }  // time limit
    if (finalIter || B >= ubBudget()) { res.completed = true; return res; }
    logf("exact: no path with cost <= %lld exists (budget iteration %d, %llu nodes); lower bound raised",
         static_cast<long long>(lb0 + B), iter, static_cast<unsigned long long>(it));
    B = std::max<i64>(B + 1, B + B / 2);
  }
}

}  // namespace

ExactResult runExactSearch(const Model& m, const ApResult& ap, Incumbent& inc, const ExactOptions& opt,
                           std::atomic<bool>& stop) {
  SharedSearch S(m, ap, inc, opt, stop);
  return S.run();
}

}  // namespace sop
