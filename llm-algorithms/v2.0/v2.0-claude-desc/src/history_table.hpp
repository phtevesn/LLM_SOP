// history_table.hpp -- shared History-Based-Domination table for the exact search.
//
// Two search-tree nodes are SIMILAR when they have the same set of scheduled
// nodes and the same last node. Everything below such a node (remaining nodes,
// precedence and arc costs) is identical, so the cheapest suffix is the same
// for both. The table is keyed by (scheduled set, last node), via two Zobrist
// hashes, and stores per key:
//
//   prefix   cost of the best prefix that has reached the key in iteration `iter`
//            (the "history node"); `closed` says its subtree is finished
//   lbs      proven lower bound on the suffix cost of the key; DLB (total lower
//            bound of the history node) = prefix + lbs. INF = no completion.
//   suffix   optimal suffix schedule, when one was found (then lbs == its cost)
//
// All costs are REDUCED costs (path cost = LB0 + reduced cost), see
// exact_search.cpp; differences of prefix costs are the same in both spaces.
//
// arrive() is the decision made when the DFS reaches a node (cur) whose key
// may already be in the table. With K = the current cutoff ("bestCost": the
// smallest total cost that is still useful, = min(incumbent, LB0+B+1)):
//   * cur.prefix >= hist.prefix, hist closed ................. prune (history domination)
//   * cur.prefix + lbs >= K, i.e.
//       possible_improvement = hist.prefix - cur.prefix  <=
//       required_improvement = hist.DLB - K ................... prune (history utilization)
//   * otherwise, if an optimal suffix is stored: the caller concatenates
//     cur.prefix + suffix into a new complete schedule and prunes below cur
//   * otherwise the node is explored and the entry's prefix is updated.
// record() stores what is learnt when a node's subtree finished or the node
// was pruned by its lower bound.
//
// Parallel extension (the description gives none): all table operations on one
// bucket are serialized by a striped spin lock. A node that has been accepted
// but whose subtree is not finished (it runs in another thread) also dominates
// later arrivals with prefix >= its own ("open" domination); the caller then
// treats everything it is building on the DFS stack as TAINTED (never
// recorded), because a recorded bound must not depend on unfinished work.
//
// The table is lossy (bounded memory, replacement); losing entries only costs
// speed, never correctness.
#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "common.hpp"

namespace sop {

constexpr i64 HIST_INF = static_cast<i64>(1) << 58;   // lower bound "no completion exists"
constexpr i64 HIST_KMAX = static_cast<i64>(1) << 56;  // cutoffs >= this count as "no cutoff"
constexpr i64 HIST_PMAX = static_cast<i64>(1) << 46;  // prefix costs >= this are not tracked

enum class HistAction { Explore, Prune, Concatenate };

// Per-thread counters (plain integers, summed after the search).
struct HistStats {
  u64 arrivals = 0;       // lookups
  u64 newKeys = 0;        // key not in the table
  u64 pruneDomClosed = 0; // history domination (cur.prefix >= closed hist.prefix)
  u64 pruneLB = 0;        // history utilization, pruned (possible <= required improvement)
  u64 pruneDomOpen = 0;   // dominated by a node that is still being explored (parallel)
  u64 concat = 0;         // history utilization: prefix + stored suffix = new schedule
  u64 reexplore = 0;      // better prefix than the history node, no suffix: explored again
  u64 recPruned = 0;      // nodes stored because the lower bound pruned them
  u64 recClosed = 0;      // nodes stored after their subtree finished
  u64 recExact = 0;       // ... of which with an optimal suffix
  u64 skippedTainted = 0; // finished subtrees not stored (donated or tainted)
  u64 evictions = 0;
  u64 violations = 0;     // internal consistency checks that failed (must stay 0)
  void add(const HistStats& o) {
    arrivals += o.arrivals; newKeys += o.newKeys; pruneDomClosed += o.pruneDomClosed;
    pruneLB += o.pruneLB; pruneDomOpen += o.pruneDomOpen; concat += o.concat;
    reexplore += o.reexplore; recPruned += o.recPruned; recClosed += o.recClosed;
    recExact += o.recExact; skippedTainted += o.skippedTainted; evictions += o.evictions;
    violations += o.violations;
  }
};

class HistoryTable {
 public:
  // `bytes` = table size, `suffixBytes` = cap on the memory used by stored suffixes.
  HistoryTable(size_t bytes, size_t suffixBytes);
  ~HistoryTable();
  HistoryTable(const HistoryTable&) = delete;
  HistoryTable& operator=(const HistoryTable&) = delete;
  bool ok() const { return buckets_ != nullptr; }
  size_t bytes() const { return bytes_; }

  // Decision for a node that arrives with prefix cost P at key (k1,k2) in
  // iteration `iter`; K = current cutoff (reduced total). On Concatenate the
  // optimal suffix nodes are appended to *suffix (cleared first) and *suffixCost
  // is its reduced cost; the caller must make a complete path of it.
  // `openDom` is set when Prune was caused by an unfinished node (taint).
  HistAction arrive(u64 k1, u32 k2, i64 P, i64 K, u16 iter, int depth, HistStats& st,
                    std::vector<int>* suffix, i64* suffixCost, bool* openDom);

  // Store/merge what is known after the node (prefix cost P, key k1/k2) was
  // finished or lower-bound pruned: every completion costs at least kEnd
  // (reduced total; >= HIST_KMAX or HIST_INF = none exists). If suffix != nullptr
  // it is the optimal suffix (cost == kEnd - P exactly).
  void record(u64 k1, u32 k2, i64 P, i64 kEnd, u16 iter, int depth, HistStats& st,
              const int* suffix, int suffixLen);

 private:
  struct Entry {
    u64 k1;       // 0 = empty
    i64 prefix;   // claim: best accepted prefix cost in iteration `iter`
    i64 lbs;      // lower bound on the suffix cost (HIST_INF: none exists)
    u32 k2;
    u16 iter;     // iteration of the claim (0: never valid)
    u16 meta;     // bit15 has suffix, bit14 claim closed, bits 0..13 depth
  };
  static_assert(sizeof(Entry) == 32, "entry must be 32 bytes");
  struct alignas(64) SpinLock { std::atomic<u32> v{0}; };
  struct SKey {
    u64 k1; u32 k2;
    bool operator==(const SKey& o) const { return k1 == o.k1 && k2 == o.k2; }
  };
  struct SHash { size_t operator()(const SKey& k) const { return static_cast<size_t>(k.k1 ^ (static_cast<u64>(k.k2) * 0x9E3779B97F4A7C15ULL)); } };

  static constexpr u16 F_SUFFIX = 0x8000, F_CLOSED = 0x4000, DEPTH_MASK = 0x3FFF;
  static constexpr size_t kLocks = 4096;

  Entry* bucket(u64 k1) { return &buckets_[(k1 & mask_) * 2]; }
  SpinLock& lockFor(u64 k1) { return locks_[(k1 & mask_) & (kLocks - 1)]; }
  static void lock(SpinLock& l);
  static void unlock(SpinLock& l) { l.v.store(0, std::memory_order_release); }
  Entry* find(Entry* b, u64 k1, u32 k2);
  Entry* insertSlot(Entry* b, u16 iter, HistStats& st);  // empty slot, else evicts the least valuable entry
  static int value(const Entry& e, u16 iter);

  bool suffixPut(const SKey& k, const int* s, int len);
  bool suffixGet(const SKey& k, std::vector<int>* out);
  void suffixDrop(const SKey& k);

  Entry* buckets_ = nullptr;
  size_t bytes_ = 0;
  u64 mask_ = 0;
  std::unique_ptr<SpinLock[]> locks_;
  std::mutex sfxMu_;
  std::unordered_map<SKey, std::vector<u16>, SHash> sfx_;
  size_t sfxElems_ = 0, sfxCap_ = 0;   // elements (u16) stored / allowed
};

}  // namespace sop
