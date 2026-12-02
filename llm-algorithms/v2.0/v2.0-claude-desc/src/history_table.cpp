// history_table.cpp -- shared History-Based-Domination table (see header).
// Purpose: key (scheduled set, last node) -> {best prefix cost, suffix lower
// bound, optional optimal suffix}; thread safe through striped spin locks.
#include "history_table.hpp"

#include <algorithm>
#include <thread>

#include "numa_topology.hpp"

namespace sop {

HistoryTable::HistoryTable(size_t bytes, size_t suffixBytes) : locks_(new SpinLock[kLocks]) {
  sfxCap_ = suffixBytes / sizeof(u16);
  size_t buckets = 1024;
  while (buckets * 2 * sizeof(Entry) * 2 <= bytes) buckets *= 2;  // largest power of two with buckets*64 <= bytes
  while (buckets >= 1024) {
    bytes_ = buckets * 2 * sizeof(Entry);
    void* p = numaAllocInterleaved(bytes_);  // zero-filled lazily: k1 == 0 means empty
    if (p) {
      buckets_ = static_cast<Entry*>(p);
      mask_ = buckets - 1;
      return;
    }
    buckets /= 2;  // allocation refused: retry with half the size
  }
  bytes_ = 0;
}

HistoryTable::~HistoryTable() {
  if (buckets_) numaFree(buckets_, bytes_);
}

void HistoryTable::lock(SpinLock& l) {
  int spins = 0;
  while (l.v.exchange(1, std::memory_order_acquire)) {
    while (l.v.load(std::memory_order_relaxed)) {
      if (++spins >= 128) { std::this_thread::yield(); spins = 0; }  // holder may be descheduled
    }
  }
}

HistoryTable::Entry* HistoryTable::find(Entry* b, u64 k1, u32 k2) {
  if (b[0].k1 == k1 && b[0].k2 == k2) return &b[0];
  if (b[1].k1 == k1 && b[1].k2 == k2) return &b[1];
  return nullptr;
}

// Larger value = more worth keeping: shallow (big subtree), claim of the running
// iteration (parallel domination), and entries that carry an optimal suffix.
int HistoryTable::value(const Entry& e, u16 iter) {
  int v = static_cast<int>(DEPTH_MASK) - static_cast<int>(e.meta & DEPTH_MASK);
  if (e.iter == iter) v += 1 << 15;
  if (e.meta & F_SUFFIX) v += 1 << 17;
  return v;
}

HistoryTable::Entry* HistoryTable::insertSlot(Entry* b, u16 iter, HistStats& st) {
  if (b[0].k1 == 0) return &b[0];
  if (b[1].k1 == 0) return &b[1];
  Entry* v = value(b[0], iter) <= value(b[1], iter) ? &b[0] : &b[1];
  if (v->meta & F_SUFFIX) suffixDrop(SKey{v->k1, v->k2});
  ++st.evictions;
  return v;
}

bool HistoryTable::suffixPut(const SKey& k, const int* s, int len) {
  if (len <= 0) return false;
  for (int i = 0; i < len; ++i)
    if (s[i] < 0 || s[i] > 65535) return false;
  std::lock_guard<std::mutex> g(sfxMu_);
  auto it = sfx_.find(k);
  if (it != sfx_.end()) { sfxElems_ -= it->second.size(); sfx_.erase(it); }
  if (sfxElems_ + static_cast<size_t>(len) > sfxCap_) return false;  // memory cap: keep the bound only
  std::vector<u16> v(static_cast<size_t>(len));
  for (int i = 0; i < len; ++i) v[static_cast<size_t>(i)] = static_cast<u16>(s[i]);
  sfxElems_ += v.size();
  sfx_.emplace(k, std::move(v));
  return true;
}

bool HistoryTable::suffixGet(const SKey& k, std::vector<int>* out) {
  std::lock_guard<std::mutex> g(sfxMu_);
  auto it = sfx_.find(k);
  if (it == sfx_.end()) return false;
  out->assign(it->second.begin(), it->second.end());
  return true;
}

void HistoryTable::suffixDrop(const SKey& k) {
  std::lock_guard<std::mutex> g(sfxMu_);
  auto it = sfx_.find(k);
  if (it == sfx_.end()) return;
  sfxElems_ -= it->second.size();
  sfx_.erase(it);
}

HistAction HistoryTable::arrive(u64 k1, u32 k2, i64 P, i64 K, u16 iter, int depth, HistStats& st,
                                std::vector<int>* suffix, i64* suffixCost, bool* openDom) {
  *openDom = false;
  if (!buckets_ || P < 0 || P >= HIST_PMAX) return HistAction::Explore;  // cannot encode: no pruning
  if (k1 == 0) k1 = 1;
  ++st.arrivals;
  Entry* b = bucket(k1);
  SpinLock& L = lockFor(k1);
  const u16 dmeta = static_cast<u16>(std::min<int>(depth, DEPTH_MASK));
  lock(L);
  Entry* e = find(b, k1, k2);
  if (!e) {  // key unknown: explore; the node is recorded as the history node of this key
    e = insertSlot(b, iter, st);
    e->k1 = k1; e->k2 = k2; e->prefix = P; e->lbs = 0; e->iter = iter; e->meta = dmeta;
    ++st.newKeys;
    unlock(L);
    return HistAction::Explore;
  }
  const bool claimed = (e->iter == iter);
  // History domination: a finished node with the same key and a prefix that is not worse.
  if (claimed && (e->meta & F_CLOSED) && P >= e->prefix) {
    ++st.pruneDomClosed;
    unlock(L);
    return HistAction::Prune;
  }
  // History utilization, pruning part: even with the best possible improvement of the prefix the
  // history node's total lower bound (prefix + lbs) cannot beat the cutoff.
  if (e->lbs >= HIST_INF || P + e->lbs >= K) {
    ++st.pruneLB;
    unlock(L);
    return HistAction::Prune;
  }
  // History utilization, construction part: an optimal suffix is known -> prefix + suffix is the
  // best schedule through this key; its cost P + lbs < K is a strict improvement.
  if (e->meta & F_SUFFIX) {
    if (suffixGet(SKey{k1, k2}, suffix)) {
      *suffixCost = e->lbs;
      if (!claimed || P < e->prefix) { e->iter = iter; e->prefix = P; e->meta |= F_CLOSED; }
      ++st.concat;
      unlock(L);
      return HistAction::Concatenate;
    }
    e->meta &= static_cast<u16>(~F_SUFFIX);  // flag without data: cannot happen; fall back to exploring
    ++st.violations;
  }
  // Parallel extension: dominated by a node that is accepted but not finished yet.
  if (claimed && !(e->meta & F_CLOSED) && P >= e->prefix) {
    ++st.pruneDomOpen;
    *openDom = true;
    unlock(L);
    return HistAction::Prune;
  }
  // Better prefix than the history node (or no usable history): explore below, remember this prefix.
  if (claimed) ++st.reexplore;
  e->iter = iter; e->prefix = P; e->meta = static_cast<u16>((e->meta & ~F_CLOSED) & ~DEPTH_MASK) | dmeta;
  unlock(L);
  return HistAction::Explore;
}

void HistoryTable::record(u64 k1, u32 k2, i64 P, i64 kEnd, u16 iter, int depth, HistStats& st,
                          const int* suffix, int suffixLen) {
  if (!buckets_ || P < 0 || P >= HIST_PMAX) return;
  if (k1 == 0) k1 = 1;
  const i64 lbsNew = kEnd >= HIST_KMAX ? HIST_INF : std::max<i64>(0, kEnd - P);
  Entry* b = bucket(k1);
  SpinLock& L = lockFor(k1);
  const u16 dmeta = static_cast<u16>(std::min<int>(depth, DEPTH_MASK));
  lock(L);
  Entry* e = find(b, k1, k2);
  if (!e) {
    e = insertSlot(b, iter, st);
    e->k1 = k1; e->k2 = k2; e->prefix = P; e->lbs = 0; e->iter = 0; e->meta = dmeta;
  }
  if (e->meta & F_SUFFIX) {  // optimum already known: it is a state property, nothing can exceed it
    if (lbsNew > e->lbs) ++st.violations;
  } else if (suffix) {
    if (e->lbs > lbsNew) ++st.violations;  // a stored lower bound above the optimum would be unsound
    e->lbs = lbsNew;
    if (suffixPut(SKey{k1, k2}, suffix, suffixLen)) e->meta |= F_SUFFIX;
  } else if (lbsNew > e->lbs) {
    e->lbs = lbsNew;
  }
  const bool claimed = (e->iter == iter);
  if (!claimed || P < e->prefix) {  // this node is accepted and finished in this iteration
    e->iter = iter; e->prefix = P; e->meta |= F_CLOSED;
  } else if (P == e->prefix) {
    e->meta |= F_CLOSED;
  }
  unlock(L);
  // statistics are updated by the caller (it knows which kind of record this was)
}

}  // namespace sop
