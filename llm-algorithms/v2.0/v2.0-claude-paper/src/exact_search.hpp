// exact_search.hpp -- parallel branch and bound with History Based Domination (exact solver).
#pragma once
#include <atomic>
#include "ap_bound.hpp"
#include "common.hpp"
#include "incumbent.hpp"
#include "model.hpp"

namespace sop {

struct ExactOptions {
  int threads = 1;
  int cpuOffset = 0;              // first CPU-order slot used for pinning exact threads
  double deadline = 1e18;         // absolute global-clock seconds; search aborts after it
  size_t historyBytes = 256ull << 20;  // history table size (the suffix arena adds 1/8 of it)
  u64 seed = 12345;
};

// Counters of the history-based-domination machinery, summed over all threads
// and over all budget iterations (diagnostics only).
struct HistoryStats {
  u64 lookups = 0;        // history-table lookups (one per node that passed the cheap bound)
  u64 hits = 0;           // lookups that found a similar state
  u64 prunedByBound = 0;  // Alg. 3 lines 3-5: possible improvement <= required improvement
  u64 prunedCovered = 0;  // Alg. 3 line 1: a prefix at least as cheap is explored / in progress
  u64 constructed = 0;    // Alg. 3 lines 8-12: better schedule built from a stored suffix
  u64 claims = 0;         // entries written when a node is explored (lines 6-7)
  u64 boundEntries = 0;   // entries written for nodes pruned by the assignment bound
  u64 completions = 0;    // entries written when a node's sub-tree was fully explored
  u64 exactEntries = 0;   // of those, entries that carry an exact suffix schedule
  u64 taintedFrames = 0;  // fully explored nodes whose result could not be recorded
};

struct ExactResult {
  bool completed = false;   // whole search space exhausted => incumbent is optimal
  u64 nodes = 0;            // search-tree nodes expanded, summed over all threads
  HistoryStats hist;
};

// Depth-first branch and bound over Hamiltonian paths from s to e.
// Lower bound: root AP dual potentials (reduced costs) + incremental
// "cheapest allowed in-arc" and assignment bounds. Dominance: History Based
// Domination (Shobaki & Jamal) with one shared lock-free history table over
// (visited set, last node). Work is split dynamically between threads.
ExactResult runExactSearch(const Model& m, const ApResult& ap, Incumbent& inc,
                           const ExactOptions& opt, std::atomic<bool>& stop);

}  // namespace sop
