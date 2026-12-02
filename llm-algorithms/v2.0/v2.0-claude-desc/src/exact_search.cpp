// =============================================================================
// exact_search.cpp -- exact solver: parallel depth-first branch and bound with
// dynamic-programming dominance and assignment-based reduced-cost bounding.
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
//   * History-Based Domination: a shared history table keyed by (visited set,
//     last node) (Zobrist hashes) stores, for finished or lower-bound-pruned
//     nodes, the prefix cost, a lower bound on the suffix and (if known) the
//     optimal suffix. A later node with the same key is pruned (history
//     domination / history utilization) or completed by concatenating its prefix
//     with the stored optimal suffix. See history_table.hpp.
//   * Parallelism: shared work queue of path-prefix tasks; a busy thread donates
//     the unexplored siblings of its shallowest open frame whenever a thread
//     is idle (dynamic work splitting); shared atomic incumbent; threads pinned
//     in NUMA-aware order, per-thread state first-touched locally
//   * Termination: search is exhausted when the queue is empty and every
//     worker is idle -> incumbent is proven optimal (all pruning is strict:
//     only completions with cost >= incumbent are discarded)
//   * Parallel history table: bucket-striped spin locks; a node whose subtree
//     is unfinished (running in another thread) can dominate arrivals ("open"
//     domination), and everything built on top of such a pruning, or on a
//     subtree that was partly donated to the work queue, is never stored
//     (a stored bound must not depend on unfinished work).
// Cost is tracked in REDUCED space: path cost = LB0 + sum of reduced arc costs,
// because every s->e path uses the same set of dual rows/columns.
// =============================================================================
#include "exact_search.hpp"

#include <algorithm>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <thread>

#include "numa_topology.hpp"
#include "history_table.hpp"

namespace sop {

namespace {

struct Task {
  std::vector<int> prefix;  // nodes after s, in visiting order
};

#ifdef HIST_CHECK
// Debug-only ground truth: exact minimum REDUCED suffix cost f(mask,last) from every state to the end, by a
// backward subset DP over all arcs of the model (independent of the search). Enabled by the environment
// variable HIST_ORACLE and only for n <= 22. Used to verify every stored lower bound, every stored optimal
// suffix and every history prune against the truth at the moment it happens.
struct SuffixOracle {
  int n = 0;
  std::vector<int32_t> f;
  static constexpr int32_t INFV = 1 << 29;
  bool enabled = false;
  void build(const Model& m, const ApResult& ap, i64 lb0) {
    (void)lb0;
    n = m.n;
    if (!std::getenv("HIST_ORACLE") || n > 22) return;
    const bool red = ap.valid && !ap.infeasible;
    f.assign((static_cast<size_t>(1) << n) * n, INFV);
    const uint32_t full = (n == 32) ? 0xffffffffu : ((1u << n) - 1);
    std::vector<uint32_t> pm(n, 0);
    for (int v = 0; v < n; ++v) for (int p : m.preds[v]) pm[v] |= 1u << p;
    for (int last = 0; last < n; ++last) f[static_cast<size_t>(full) * n + last] = (last == m.e) ? 0 : INFV;
    for (uint32_t mask = full; mask-- > 1;) {
      for (int last = 0; last < n; ++last) {
        if (!((mask >> last) & 1u) || last == m.e) continue;
        int32_t best = INFV;
        for (int u = 0; u < n; ++u) {
          if ((mask >> u) & 1u || u == m.s || (pm[u] & ~mask)) continue;
          const i64 c = m.c(last, u);
          if (c >= INF_COST) continue;
          i64 r = c - (red ? ap.a[last] + ap.b[u] : 0);
          const int32_t sub = f[static_cast<size_t>(mask | (1u << u)) * n + u];
          if (sub >= INFV) continue;
          best = std::min<int32_t>(best, static_cast<int32_t>(r + sub));
        }
        f[static_cast<size_t>(mask) * n + last] = best;
      }
    }
    enabled = true;
  }
  i64 suffix(uint32_t mask, int last) const {  // INF if no completion exists
    const int32_t v = f[static_cast<size_t>(mask) * n + last];
    return v >= INFV ? HIST_INF : v;
  }
};
#endif

class SharedSearch {
 public:
  SharedSearch(const Model& m, const ApResult& ap, Incumbent& inc, const ExactOptions& opt,
               std::atomic<bool>& stop)
      : m(m), ap(ap), inc(inc), opt(opt), stop(stop), hist(opt.histBytes, opt.histBytes / 8) {
    n = m.n; s = m.s; e = m.e;
    lb0 = ap.valid && !ap.infeasible ? ap.lb : 0;
    buildArcLists();
#ifdef HIST_CHECK
    oracle.build(m, ap, lb0);
#endif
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
  HistoryTable hist;
  int n = 0, s = 0, e = 0;
  i64 lb0 = 0;
  std::vector<int> outHead, outTo, inHead, inFrom;
  std::vector<i64> outR, inR;
  std::vector<u64> z1, z2, w1, w2;
  bool trivialDone = false;  // a node has no admissible in/out arc: nothing better exists

  std::atomic<i64> budget{NO_SOLUTION};  // current iterative-deepening limit on reduced path cost
  u16 iterTag = 1;                       // iteration number (history claims are valid within one iteration)
  bool histOn = true;                    // history table in use
#ifdef HIST_CHECK
  SuffixOracle oracle;
#endif
  HistStats hstats;                      // summed over all workers and iterations
  i64 ubBudget() const {                 // largest reduced path cost that can still beat the incumbent
    const i64 ub = inc.cost();
    return ub >= NO_SOLUTION ? NO_SOLUTION : ub - 1 - lb0;
  }
  i64 maxRed() const { return std::min(ubBudget(), budget.load(std::memory_order_relaxed)); }
  // Cutoff K ("bestCost" of the history rules): smallest REDUCED total cost that is still useful, i.e. a
  // completion must cost < K. Non-increasing within an iteration (the incumbent only improves).
  i64 cutoff() const {
    const i64 mr = maxRed();
    return mr >= HIST_KMAX - 1 ? HIST_KMAX : mr + 1;
  }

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
  HistStats hs;  // per-worker history counters (summed by SharedSearch::run)

 private:
  struct Frame {
    int node;
    int idx;        // next out-arc (absolute index) to try
    int undoMark;
    i64 gred;       // reduced cost of the prefix
    i64 hsumPrev;   // incremental bound before entering this node
    u64 hk1 = 0;    // history key of this node (valid when keyed)
    u64 taintStamp = 0;  // worker's taint counter when the node was pushed
    u32 hk2 = 0;
    bool keyed = false;   // the node was accepted by the history table: its result is stored when finished
    bool hasSol = false;  // a complete schedule through this node was offered by this worker (solPath)
    bool donated = false; // part of this node's subtree went to the work queue (not finished here)
  };
  enum { PUSH_OK = 0, PUSH_BOUND = 1, PUSH_DEAD = 2 };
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
  // ---- history-table state of this worker ----
  std::vector<int> solPath;        // last complete schedule offered by this worker (working-model nodes)
  i64 solRed = -1;                 // its reduced total cost
  std::vector<int> sufBuf, fullBuf;// scratch: suffix read from the table, concatenated schedule
  u64 taintEvents = 0;             // number of prunings that relied on an unfinished node
  int baseDepth = 0;               // depth of the current task's root node

  void initRoot();
  int push(int u, i64 r);                   // apply move, update incremental bound (PUSH_*)
  void pop();                               // undo last move
  bool enter(int u, i64 r, bool checkHist); // history lookup + push + bound + leaf test
  bool concatenate(int u, i64 childG, i64 sfxCost);  // history utilization: prefix + stored suffix
  void noteSolution(const std::vector<int>& full, i64 redTotal, int topFrame);
  void closeFrame(int d);                   // store the result of a finished subtree
#ifdef HIST_CHECK
  // Schedule perturbation for race testing on few cores: with HIST_JITTER=J a worker sleeps briefly right after
  // a node was accepted (claim visible, subtree unfinished) and right before a finished node is stored,
  // on average once every J calls, so that other workers meet open claims and half-finished subtrees.
  void jitter() {
    static const int J = std::getenv("HIST_JITTER") ? std::atoi(std::getenv("HIST_JITTER")) : 0;
    if (!J) return;
    static thread_local u64 x = 0x9E3779B97F4A7C15ULL ^ reinterpret_cast<u64>(&x);
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    if (x % static_cast<u64>(J) == 0) std::this_thread::sleep_for(std::chrono::microseconds(300));
  }
  uint32_t maskWith(int u) const { uint32_t k = 1u << u; for (int v = 0; v < n; ++v) if (visited[v]) k |= 1u << v; return k; }
  uint32_t maskDepth(int d) const { uint32_t k = 0; for (int i = 0; i <= d; ++i) k |= 1u << path[i]; return k; }
  void oracleFail(const char* what, i64 a, i64 b) {
    logf("HIST_ORACLE violated: %s (%lld vs %lld)", what, static_cast<long long>(a), static_cast<long long>(b));
    std::abort();
  }
#endif
  bool findArc(int v, int u, i64& r) const;
  void runTask(const Task& t);
  void tryDonate();
  bool timeUp();
};

void Worker::initRoot() {
  n = S.n;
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
int Worker::push(int u, i64 r) {
  const int v = path[depth];
  Frame& nf = frames[depth + 1];
  nf.node = u;
  nf.gred = frames[depth].gred + r;
  nf.undoMark = static_cast<int>(undo.size());
  nf.hsumPrev = hsum;
  nf.idx = S.outHead[u];
  nf.keyed = false; nf.hasSol = false; nf.donated = false;
  nf.taintStamp = taintEvents;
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
    if (idx == end) return PUSH_DEAD;  // w has no admissible predecessor left: dead end
    hsum += S.inR[idx] - mi[w];
    ptr[w] = idx;
    mi[w] = S.inR[idx];
  }
  if (nf.gred + hsum > mr) return PUSH_BOUND;
  return apStep(v, u, nf.gred, mr) ? PUSH_OK : PUSH_BOUND;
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

// Records the complete schedule `full` (reduced total cost redTotal) that this worker has just offered
// successfully. Every node on the DFS stack (frames baseDepth..topFrame) lies on it, so its suffix is the
// best completion of that node found so far.
void Worker::noteSolution(const std::vector<int>& full, i64 redTotal, int topFrame) {
#ifdef HIST_CHECK
  {  // independent re-evaluation of every offered schedule (debug builds)
    bool bad = static_cast<int>(full.size()) != n || full[0] != S.s || full[n - 1] != S.e;
    std::vector<int> pos(n, -1);
    for (int i = 0; !bad && i < n; ++i) { if (full[i] < 0 || full[i] >= n || pos[full[i]] >= 0) bad = true; else pos[full[i]] = i; }
    i64 cost = 0, red = 0;
    for (int i = 0; !bad && i + 1 < n; ++i) {
      cost += S.m.c(full[i], full[i + 1]);
      i64 rr = 0;
      if (!findArc(full[i], full[i + 1], rr)) bad = true; else red += rr;
    }
    for (int v = 0; !bad && v < n; ++v)
      for (int p : S.m.preds[v]) if (pos[p] > pos[v]) bad = true;
    if (!bad && (red != redTotal || cost != S.lb0 + redTotal)) bad = true;
    if (bad) { logf("HIST_CHECK: offered schedule is inconsistent (reduced %lld vs %lld)", static_cast<long long>(red), static_cast<long long>(redTotal)); std::abort(); }
  }
#endif
  solPath = full;
  solRed = redTotal;
  for (int d = baseDepth; d <= topFrame; ++d) frames[d].hasSol = true;
}

// History utilization with a stored optimal suffix: the schedule path[0..depth] + u + suffix is complete.
// Returns false (and does nothing) if the stored suffix does not fit, which needs a hash collision.
bool Worker::concatenate(int u, i64 childG, i64 sfxCost) {
  if (static_cast<int>(sufBuf.size()) != n - (depth + 2)) return false;
  fullBuf.assign(path.begin(), path.begin() + depth + 1);
  fullBuf.push_back(u);
  fullBuf.insert(fullBuf.end(), sufBuf.begin(), sufBuf.end());
  static thread_local std::vector<int> seenStamp;
  static thread_local int seenCur = 0;
  if (static_cast<int>(seenStamp.size()) < n) seenStamp.assign(n, 0);
  ++seenCur;
  for (int x : fullBuf) {
    if (x < 0 || x >= n || seenStamp[x] == seenCur) return false;  // not a permutation
    seenStamp[x] = seenCur;
  }
  ++nodes;
  const i64 redTotal = childG + sfxCost;
  const i64 total = S.lb0 + redTotal;
  if (total < S.inc.cost() && S.inc.offer(total, fullBuf, "history")) noteSolution(fullBuf, redTotal, depth);
  return true;
}

// The subtree of frame d has been searched completely by this worker: store what was learnt. A subtree that
// was partly donated, or whose pruning relied on a node that is still being explored elsewhere, is not
// stored (a stored lower bound must not depend on unfinished work).
void Worker::closeFrame(int d) {
  Frame& F = frames[d];
  if (!F.keyed) return;
#ifdef HIST_CHECK
  jitter();
#endif
  if (F.donated || F.taintStamp != taintEvents) { ++hs.skippedTainted; return; }
  const i64 kEnd = S.cutoff();  // every completion of the node costs at least kEnd (reduced total)
  const bool exact = F.hasSol && kEnd == solRed;  // the incumbent is the schedule found below this node
#ifdef HIST_CHECK
  if (exact && solPath[d] != path[d]) { logf("HIST_CHECK: suffix does not start at the frame's node"); std::abort(); }
#endif
#ifdef HIST_CHECK
  if (S.oracle.enabled) {
    const i64 truth = S.oracle.suffix(maskDepth(d), path[d]);
    if (kEnd < HIST_KMAX && kEnd > F.gred + truth) oracleFail("stored lower bound exceeds the true optimum (closed node)", kEnd, F.gred + truth);
    if (exact && kEnd != F.gred + truth) oracleFail("stored suffix is not optimal", kEnd, F.gred + truth);
  }
  if (exact) {  // the stored suffix must be a real path from this node to the end with reduced cost kEnd - gred
    i64 red = 0;
    bool bad = solPath[d] != path[d] || solPath[n - 1] != S.e;
    for (int i = d; !bad && i + 1 < n; ++i) { i64 rr = 0; if (!findArc(solPath[i], solPath[i + 1], rr)) bad = true; else red += rr; }
    if (bad || red != kEnd - F.gred) oracleFail("stored suffix does not have the claimed cost", red, kEnd - F.gred);
  }
#endif
  S.hist.record(F.hk1, F.hk2, F.gred, kEnd, S.iterTag, d, hs, exact ? &solPath[d + 1] : nullptr,
                exact ? n - 1 - d : 0);
  ++hs.recClosed;
  if (exact) ++hs.recExact;
}

bool Worker::enter(int u, i64 r, bool checkHist) {
  const i64 childG = frames[depth].gred + r;
  u64 k1 = 0;
  u32 k2 = 0;
  bool keyed = false;
  if (checkHist && S.histOn && depth + 1 < n - 1) {  // the last node (leaf) needs no history
    k1 = (H1 ^ S.z1[u]) ^ S.w1[u];                  // key = (visited set + u, last node u)
    k2 = static_cast<u32>(((H2 ^ S.z2[u]) ^ S.w2[u]) >> 32);
    bool openDom = false;
    i64 sfxCost = 0;
    const HistAction act = S.hist.arrive(k1, k2, childG, S.cutoff(), S.iterTag, depth + 1, hs, &sufBuf, &sfxCost, &openDom);
#ifdef HIST_CHECK
    if (S.oracle.enabled) {
      const i64 truth = S.oracle.suffix(maskWith(u), u);
      if (act == HistAction::Prune && !openDom && childG + truth < S.cutoff())
        oracleFail("pure history prune would lose a completion below the cutoff", childG + truth, S.cutoff());
      if (act == HistAction::Concatenate && sfxCost != truth) oracleFail("concatenated suffix is not optimal", sfxCost, truth);
    }
#endif
    if (act == HistAction::Prune) {
      if (openDom) ++taintEvents;  // everything on the stack now depends on an unfinished node
      return false;
    }
    if (act == HistAction::Concatenate) {
      if (concatenate(u, childG, sfxCost)) return false;
      ++hs.violations;  // suffix did not fit the key (hash collision?): explore normally
    }
    keyed = true;
#ifdef HIST_CHECK
    jitter();
#endif
  }
  const int pr = push(u, r);
  if (pr != PUSH_OK) {  // pruned by the lower bound (dynamic lower bound) or dead end
    if (keyed) {
#ifdef HIST_CHECK
      if (S.oracle.enabled) {
        const i64 truth = S.oracle.suffix(maskWith(u), u);
        const i64 kk = S.cutoff();
        if (childG + truth < kk) oracleFail("lower-bound/dead-end prune would lose a completion below the cutoff", childG + truth, kk);
      }
#endif
      S.hist.record(k1, k2, childG, pr == PUSH_DEAD ? HIST_INF : S.cutoff(), S.iterTag, depth, hs, nullptr, 0);
      ++hs.recPruned;
    }
    pop();
    return false;
  }
  if (depth == n - 1) {                       // complete path s ... e
    ++nodes;
    const i64 total = S.lb0 + frames[depth].gred;
    if (total < S.inc.cost()) {
      std::vector<int> full(path.begin(), path.begin() + n);
      if (S.inc.offer(total, full, "B&B")) noteSolution(full, frames[depth].gred, depth - 1);
    }
    pop();
    return false;
  }
  frames[depth].keyed = keyed;
  frames[depth].hk1 = k1;
  frames[depth].hk2 = k2;
  ++nodes;
  return true;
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
void Worker::tryDonate() {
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
      for (int g = baseDepth; g <= f; ++g) frames[g].donated = true;  // their subtrees are no longer complete here
      S.donate(tasks);
      return;
    }
  }
}

void Worker::runTask(const Task& t) {
  const size_t L = t.prefix.size();
  bool ok = true;
  baseDepth = 0;  // replayed prefix nodes are never stored (only their last node is looked up)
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
    baseDepth = depth;  // root of this task: its whole subtree is searched by this worker
    bool interrupted = false;
    for (;;) {
      Frame& F = frames[depth];
      const int aend = S.outHead[F.node + 1];
      const i64 mr = S.maxRed();
      bool found = false;
      while (F.idx < aend) {
        const int a = F.idx++;
        const i64 r = S.outR[a];
        if (F.gred + r > mr) { F.idx = aend; break; }  // arcs are sorted by reduced cost
        const int u = S.outTo[a];
        if (visited[u] || cnt[u] != 0) continue;
        if (enter(u, r, true)) { found = true; break; }
      }
      if (found) {
        if ((++tick & 127) == 0 && timeUp()) { interrupted = true; break; }
        if (S.demand.load(std::memory_order_relaxed) > 0 && (++donTick & 15) == 0) tryDonate();
        continue;
      }
      closeFrame(depth);  // subtree of this node finished (not reached when interrupted)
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
  histOn = opt.histEnabled && hist.ok();
  if (opt.histEnabled && !hist.ok()) logf("warning: history table allocation failed; dominance disabled");
  if (trivialDone) {  // some node has no admissible arc within the gap: incumbent is optimal
    res.completed = true;
    return res;
  }
  // One line with the history statistics when the search ends (every return path below).
  struct HistLog {
    SharedSearch& S;
    ~HistLog() {
      if (!S.histOn) return;
      const HistStats& h = S.hstats;
      logf("history: table %zu MB, arrivals=%llu newKeys=%llu domClosed=%llu utilPrune=%llu domOpen=%llu concat=%llu "
           "reexplore=%llu recPruned=%llu recClosed=%llu recExact=%llu notStored=%llu evictions=%llu violations=%llu",
           S.hist.bytes() >> 20, (unsigned long long)h.arrivals, (unsigned long long)h.newKeys,
           (unsigned long long)h.pruneDomClosed, (unsigned long long)h.pruneLB, (unsigned long long)h.pruneDomOpen,
           (unsigned long long)h.concat, (unsigned long long)h.reexplore, (unsigned long long)h.recPruned,
           (unsigned long long)h.recClosed, (unsigned long long)h.recExact, (unsigned long long)h.skippedTainted,
           (unsigned long long)h.evictions, (unsigned long long)h.violations);
    }
  } histLog{*this};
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
    iterTag = static_cast<u16>(iter % 65535 + 1);  // history claims are valid within one iteration only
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
    for (auto& w : workers) { it += w.nodes; hstats.add(w.hs); }
    res.nodes += it;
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
