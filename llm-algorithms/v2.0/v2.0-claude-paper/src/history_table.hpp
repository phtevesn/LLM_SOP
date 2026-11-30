// =============================================================================
// history_table.hpp -- shared history table for History Based Domination.
//
// Implements the data structure of Shobaki & Jamal, "An exact algorithm for the
// sequential ordering problem", section 5.5 ("History utilization", Alg. 3),
// adapted to a many-threaded branch and bound. See HISTORY_BASED_DOMINATION.md
// for the full mapping between the paper's fields and the fields below.
//
// A "history node" is a search state: (set of already visited nodes, last node).
// Two search-tree nodes with the same state are "similar": the sub-problem below
// them (the remaining nodes, the last node, hence every constraint) is identical,
// so the best suffix below both is the same; only the prefix cost differs.
// All costs are REDUCED path costs (LB0 + reduced cost = real cost).
//
// One entry stores
//   g       smallest prefix cost with which the state has been explored, is being
//           explored right now (a "claim"), or was pruned. paper: prefixCost
//   slb     proven lower bound on the cost of ANY completion of the state (cost
//           of the suffix, measured from the state's last node). paper: DLB, but
//           stored relative to the state instead of relative to one prefix:
//           DLB_total = g + slb; that makes the entry valid for every prefix, so
//           threads that update `g` concurrently cannot invalidate it.
//   exact   slb is the exact optimal suffix cost and the suffix schedule is
//           stored (in the suffix arena). paper: suffixSched != NULL
//
// Concurrency: every entry is one 64-byte cache line protected by a sequence
// lock. Readers never block (a busy or torn entry counts as a miss); writers
// take the entry with one compare-and-swap and give up (lossy table) when it is
// busy. All entry updates are monotone merges (g: min, slb: max), so dropping or
// reordering an update can only lose pruning power, never correctness.
// Entries carry an epoch number; a new epoch (one per iterative-deepening
// budget) invalidates the whole table in O(1).
// =============================================================================
#pragma once
#include <atomic>
#include <vector>
#include "common.hpp"

namespace sop {

struct HistoryHit {
  bool found = false;
  i64 g = 0;             // best prefix cost explored / claimed for this state
  i64 slb = 0;           // proven lower bound on the suffix cost (0 = nothing known)
  bool exact = false;    // slb is the exact best suffix cost and a suffix is stored
  u64 suffixRef = 0;     // handle for HistoryTable::copySuffix (valid if exact)
};

// Suffix lower bound meaning "no completion exists at all".
constexpr i64 SLB_INFINITE = static_cast<i64>(1) << 55;

class HistoryTable {
 public:
  // tableBytes: size of the entry table; the suffix arena gets tableBytes/8.
  explicit HistoryTable(size_t tableBytes);
  ~HistoryTable();
  HistoryTable(const HistoryTable&) = delete;
  HistoryTable& operator=(const HistoryTable&) = delete;

  bool ok() const { return slots_ != nullptr; }
  size_t bytes() const { return bytes_; }
  size_t arenaBytes() const { return arenaCap_ * sizeof(u16); }

  // Invalidates every entry and recycles the suffix arena. Only call while no
  // other thread is using the table.
  void newEpoch();

  // Wait-free lookup of the state (k1,k2) (128-bit Zobrist identity).
  HistoryHit lookup(u64 k1, u64 k2) const;

  // Hint: the bucket of key k1 will be read soon (hides the cache/TLB miss of a huge table).
  void prefetch(u64 k1) const {
    if (!slots_) return;
    const char* b = reinterpret_cast<const char*>(&slots_[(k1 & bucketMask_) * 2]);
    __builtin_prefetch(b, 0, 1);
    __builtin_prefetch(b + sizeof(Slot), 0, 1);
  }

  // Merges information about a state into the table (one locked update):
  //   g      : prefix cost of the caller (merged with min)
  //   slb    : proven suffix lower bound (merged with max); 0 = nothing new
  //   suffix : optional exact optimal suffix (nodes after the state's last node,
  //            `len` of them); makes the entry exact, slb must then be its cost
  //   depth  : number of nodes already visited (replacement priority)
  // May silently drop the update (entry busy, arena full): lossy by design.
  void store(u64 k1, u64 k2, int depth, i64 g, i64 slb, const int* suffix, int len);

  // Copies a stored suffix; returns false if the handle is out of range.
  bool copySuffix(u64 ref, std::vector<int>& out) const;

 private:
  struct Slot { std::atomic<u64> w[8]; };  // ver, k1, k2, g, slb, meta, suffixRef, unused
  struct Snap { u64 k1, k2, meta, suf; i64 g, slb; };
  bool readSlot(const Slot& s, Snap& o) const;
  static bool tryLock(Slot& s, u64& ver);
  static void unlock(Slot& s, u64 ver);

  Slot* slots_ = nullptr;
  size_t bytes_ = 0;
  u64 bucketMask_ = 0;
  u32 epoch_ = 0;
  u16* arena_ = nullptr;
  size_t arenaCap_ = 0;            // capacity in u16 elements
  size_t arenaMapBytes_ = 0;
  std::atomic<size_t> arenaTop_{0};
};

}  // namespace sop
