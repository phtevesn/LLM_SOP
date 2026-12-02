// hist_table_test.cpp -- unit tests of the HistoryTable contract (deterministic scenarios + a concurrent model test).
// build: g++ -std=c++17 -O2 -pthread -Isrc tests/hist_table_test.cpp src/history_table.cpp src/numa_topology.cpp -o hist_table_test
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>
#include "history_table.hpp"
using namespace sop;
static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("CHECK FAILED line %d: %s\n", __LINE__, #c); ++failures; } } while (0)

struct R { HistAction a; bool open; std::vector<int> suf; i64 cost; };
static R arrive(HistoryTable& t, u64 k1, i64 P, i64 K, u16 it, HistStats& st) {
  R r{}; r.open = false; r.cost = -1;
  r.a = t.arrive(k1, 7, P, K, it, 5, st, &r.suf, &r.cost, &r.open);
  return r;
}

static void scenarios() {
  HistoryTable t(1 << 20, 1 << 20);
  CHECK(t.ok());
  HistStats st;
  const u64 k = 0x1234567890abcdefULL;
  // 1. unknown key -> explore, becomes an OPEN history node (prefix 50)
  CHECK(arrive(t, k, 50, 1000, 1, st).a == HistAction::Explore);
  // 2. worse or equal prefix while that node is unfinished: pruned, and the caller must be told it is "open"
  { R r = arrive(t, k, 60, 1000, 1, st); CHECK(r.a == HistAction::Prune && r.open); }
  { R r = arrive(t, k, 50, 1000, 1, st); CHECK(r.a == HistAction::Prune && r.open); }
  // 3. better prefix: explore again (history utilization without suffix)
  CHECK(arrive(t, k, 40, 1000, 1, st).a == HistAction::Explore);
  // 4. the node with prefix 40 finishes: every completion costs >= 200 -> suffix lower bound 160
  t.record(k, 7, 40, 200, 1, 5, st, nullptr, 0);
  { R r = arrive(t, k, 45, 200, 1, st); CHECK(r.a == HistAction::Prune && !r.open); }  // history domination (closed)
  { R r = arrive(t, k, 40, 200, 1, st); CHECK(r.a == HistAction::Prune && !r.open); }
  // 5. history utilization: improvement 1 is possible (39 + 160 = 199 < 200) -> explore; K = 199 -> pruned
  CHECK(arrive(t, k, 39, 200, 1, st).a == HistAction::Explore);
  t.record(k, 7, 39, 200, 1, 5, st, nullptr, 0);
  { R r = arrive(t, k, 39, 199, 1, st); CHECK(r.a == HistAction::Prune && !r.open); }   // possible(0) <= required
  { R r = arrive(t, k, 30, 189, 1, st); CHECK(r.a == HistAction::Prune && !r.open); }   // 30+161 >= 189
  CHECK(arrive(t, k, 30, 192, 1, st).a == HistAction::Explore);                        // 30+161 = 191 < 192
  // 6. stored optimal suffix: concatenate when it strictly improves the cutoff
  const u64 k2 = 0xfedcba0987654321ULL;
  CHECK(arrive(t, k2, 30, 500, 1, st).a == HistAction::Explore);
  const int suf[3] = {5, 6, 7};
  t.record(k2, 7, 30, 190, 1, 5, st, suf, 3);                     // optimal suffix cost 160
  { R r = arrive(t, k2, 25, 190, 1, st); CHECK(r.a == HistAction::Concatenate && r.cost == 160 && r.suf == std::vector<int>({5, 6, 7})); }
  { R r = arrive(t, k2, 25, 185, 1, st); CHECK(r.a == HistAction::Prune && !r.open); }  // 25+160 >= 185
  // 6b. after a concatenation the better prefix is the history node: a worse prefix is dominated, no second concatenation
  { R r = arrive(t, k2, 26, 500, 1, st); CHECK(r.a == HistAction::Prune && !r.open); }
  // 6c. lower bounds only grow (a weaker bound arriving later must not replace a stronger one)
  const u64 k5 = 0x5555aaaa5555aaaaULL;
  CHECK(arrive(t, k5, 10, 1000, 1, st).a == HistAction::Explore);
  t.record(k5, 7, 10, 200, 1, 5, st, nullptr, 0);   // lbs 190
  t.record(k5, 7, 10, 150, 1, 5, st, nullptr, 0);   // weaker: lbs 140 must not win
  { R r = arrive(t, k5, 9, 199, 1, st); CHECK(r.a == HistAction::Prune); }  // 9 + 190 >= 199
  // 7. next iteration: claims are stale, lower bounds and the suffix stay valid
  { R r = arrive(t, k, 1000, 1000000, 2, st); CHECK(r.a == HistAction::Explore); }     // no domination by a stale claim
  { R r = arrive(t, k, 2000, 2000, 3, st); CHECK(r.a == HistAction::Prune && !r.open); } // 2000 + 161 >= 2000
  { R r = arrive(t, k2, 25, 500, 3, st); CHECK(r.a == HistAction::Concatenate && r.cost == 160); }
  // 8. "no completion exists" prunes every arrival
  const u64 k3 = 0x0f0f0f0f0f0f0f0fULL;
  CHECK(arrive(t, k3, 10, 100, 1, st).a == HistAction::Explore);
  t.record(k3, 7, 10, HIST_INF, 1, 5, st, nullptr, 0);
  { R r = arrive(t, k3, 0, HIST_KMAX, 1, st); CHECK(r.a == HistAction::Prune && !r.open); }
  CHECK(st.violations == 0);
  // 9. a stored lower bound above a later exact optimum is reported as a violation (soundness canary works)
  HistStats st2;
  const u64 k4 = 0x1111222233334444ULL;
  CHECK(arrive(t, k4, 10, 100, 1, st2).a == HistAction::Explore);
  t.record(k4, 7, 10, 100, 1, 5, st2, nullptr, 0);                // lbs = 90
  t.record(k4, 7, 10, 80, 1, 5, st2, suf, 3);                     // exact optimum 70 < 90: contradiction
  CHECK(st2.violations == 1);
}

// Concurrent model test: S(key) is a fixed function; callers behave like a correct search (K never increases,
// records are truthful). Every non-open prune must be justified by the truth, every concatenation exact.
static HistStats concurrentPhase(size_t bytes, int ops, u64 seedMix, std::atomic<int>& badAll) {
  HistoryTable t(bytes, 1 << 16);
  const int NK = 3000;
  (void)seedMix;
  std::vector<u64> keys(NK);
  u64 x = 88172645463325252ULL;
  for (auto& k : keys) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; k = x | 1; }
  auto S = [&](int i) -> i64 { return 10 + (i * 37) % 50; };
  std::atomic<i64> Kg{400};
  std::atomic<int> bad{0};
  std::vector<HistStats> sts(4);
  std::vector<std::thread> th;
  for (int w = 0; w < 4; ++w) th.emplace_back([&, w] {
    u64 s = 0x9E3779B97F4A7C15ULL * (w + 1) + seedMix * 0x2545F4914F6CDD1DULL;
    auto rnd = [&]() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return s; };
    std::vector<int> suf; i64 cost; bool open;
    for (int op = 0; op < ops; ++op) {
      const int i = static_cast<int>(rnd() % NK);
      const i64 P = static_cast<i64>(rnd() % 120);
            const i64 K = Kg.load();
      HistAction a = t.arrive(keys[i], static_cast<u32>(keys[i] >> 40), P, K, 1, 3, sts[w], &suf, &cost, &open);
      const i64 Kafter = Kg.load();
      if (a == HistAction::Prune && !open && P + S(i) < Kafter) { ++bad; }
      if (a == HistAction::Concatenate) {
        std::vector<int> want = {i, i + 1};
        if (cost != S(i) || suf != want || P + cost >= K) ++bad;
      }
      if (a == HistAction::Explore || a == HistAction::Concatenate) {
        if (a == HistAction::Concatenate) continue;
        const i64 Kc = Kg.load();
        if (P + S(i) < Kc) {                       // the subtree would find a solution: exact record
          i64 cur = Kg.load(); while (cur > P + S(i) && !Kg.compare_exchange_weak(cur, P + S(i))) {}
          const int sf[2] = {i, i + 1};
          t.record(keys[i], static_cast<u32>(keys[i] >> 40), P, P + S(i), 1, 3, sts[w], sf, 2);
        } else {
          t.record(keys[i], static_cast<u32>(keys[i] >> 40), P, Kc, 1, 3, sts[w], nullptr, 0);
        }
      }
    }
  });
  for (auto& x2 : th) x2.join();
  HistStats tot; for (auto& s2 : sts) tot.add(s2);
  badAll += bad.load();
  return tot;
}

static void concurrent() {
  std::atomic<int> bad{0};
  HistStats tot;
  for (int phase = 0; phase < 60; ++phase)          // fresh table and fresh cutoff per phase (K only decreases inside one)
    tot.add(concurrentPhase(phase % 2 ? (1 << 16) : (1 << 21), 4000, static_cast<u64>(phase + 1), bad));
  CHECK(bad.load() == 0);
  CHECK(tot.violations == 0);
  CHECK(tot.concat > 0 && tot.pruneDomClosed > 0 && tot.pruneLB > 0 && tot.evictions > 0);
  std::printf("concurrent model: arrivals=%llu domClosed=%llu utilPrune=%llu concat=%llu domOpen=%llu evictions=%llu bad=%d\n",
              (unsigned long long)tot.arrivals, (unsigned long long)tot.pruneDomClosed, (unsigned long long)tot.pruneLB,
              (unsigned long long)tot.concat, (unsigned long long)tot.pruneDomOpen, (unsigned long long)tot.evictions, bad.load());
}

int main() {
  scenarios();
  concurrent();
  std::printf(failures ? "FAILED (%d)\n" : "hist_table_test: all passed\n", failures);
  return failures ? 1 : 0;
}
