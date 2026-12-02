// exact_search.hpp -- parallel branch and bound with History-Based Domination (exact solver).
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
  size_t histBytes = 256ull << 20;  // history table size
  bool histEnabled = true;          // false: plain branch and bound (testing / comparison only)
  u64 seed = 12345;
};

struct ExactResult {
  bool completed = false;   // whole search space exhausted => incumbent is optimal
  u64 nodes = 0;            // search-tree nodes expanded, summed over all threads
};

// Depth-first branch and bound over Hamiltonian paths from s to e.
// Lower bound: root AP dual potentials (reduced costs) + incremental
// "cheapest allowed in-arc" bound. Dominance: shared history table over
// (visited set, last node) with history domination and history utilization
// (see history_table.hpp). Work is split dynamically between threads.
ExactResult runExactSearch(const Model& m, const ApResult& ap, Incumbent& inc,
                           const ExactOptions& opt, std::atomic<bool>& stop);

}  // namespace sop
