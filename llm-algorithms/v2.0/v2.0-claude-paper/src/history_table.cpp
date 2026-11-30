// =============================================================================
// history_table.cpp -- lock-free, lossy, NUMA-interleaved history table.
// Purpose: store what the branch and bound has learned about each search state
// so that "similar" nodes reached later (by another thread or another prefix
// order) can be pruned or even completed without enumeration. See the header.
// =============================================================================
#include "history_table.hpp"

#include <algorithm>

#include "numa_topology.hpp"

namespace sop {

namespace {
constexpr size_t kBucketEntries = 2;
inline u64 makeMeta(u32 epoch, int depth, bool exact) {
  return (static_cast<u64>(epoch) << 32) | (static_cast<u64>(depth & 0xFFFF) << 16) | (exact ? 1ULL : 0ULL);
}
inline u32 metaEpoch(u64 m) { return static_cast<u32>(m >> 32); }
inline int metaDepth(u64 m) { return static_cast<int>((m >> 16) & 0xFFFF); }
inline bool metaExact(u64 m) { return (m & 1ULL) != 0; }
}  // namespace

HistoryTable::HistoryTable(size_t tableBytes) {
  // Largest power-of-two number of buckets (2 entries of 64 bytes each) <= tableBytes.
  const size_t bucketBytes = kBucketEntries * sizeof(Slot);
  size_t buckets = 1024;
  while (buckets * 2 * bucketBytes <= tableBytes) buckets *= 2;
  while (buckets >= 1024) {
    bytes_ = buckets * bucketBytes;
    void* p = numaAllocInterleaved(bytes_);
    if (p) {
      slots_ = static_cast<Slot*>(p);
      bucketMask_ = buckets - 1;
      break;
    }
    buckets /= 2;  // allocation refused: retry with half the size
  }
  if (!slots_) { bytes_ = 0; return; }
  // Suffix arena: node ids as u16 (the solver supports N <= 1000), 1/8 of the table size.
  size_t ab = std::max<size_t>(bytes_ / 8, 1ull << 20);
  ab = std::min<size_t>(ab, 4ull << 30);
  void* a = numaAllocInterleaved(ab);
  if (a) {
    arena_ = static_cast<u16*>(a);
    arenaMapBytes_ = ab;
    arenaCap_ = ab / sizeof(u16);
  }
}

HistoryTable::~HistoryTable() {
  if (slots_) numaFree(slots_, bytes_);
  if (arena_) numaFree(arena_, arenaMapBytes_);
}

void HistoryTable::newEpoch() {
  ++epoch_;
  arenaTop_.store(0, std::memory_order_relaxed);
}

// Sequence-lock read: returns false if the slot is being written or changed while read.
bool HistoryTable::readSlot(const Slot& s, Snap& o) const {
  const u64 v1 = s.w[0].load(std::memory_order_acquire);
  if (v1 & 1ULL) return false;
  o.k1 = s.w[1].load(std::memory_order_relaxed);
  o.k2 = s.w[2].load(std::memory_order_relaxed);
  o.g = static_cast<i64>(s.w[3].load(std::memory_order_relaxed));
  o.slb = static_cast<i64>(s.w[4].load(std::memory_order_relaxed));
  o.meta = s.w[5].load(std::memory_order_relaxed);
  o.suf = s.w[6].load(std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_acquire);
  return s.w[0].load(std::memory_order_relaxed) == v1;
}

bool HistoryTable::tryLock(Slot& s, u64& ver) {
  ver = s.w[0].load(std::memory_order_relaxed);
  if (ver & 1ULL) return false;
  if (!s.w[0].compare_exchange_strong(ver, ver + 1, std::memory_order_acquire, std::memory_order_relaxed))
    return false;
  std::atomic_thread_fence(std::memory_order_release);  // data stores must not move above the lock
  return true;
}

void HistoryTable::unlock(Slot& s, u64 ver) { s.w[0].store(ver + 2, std::memory_order_release); }

HistoryHit HistoryTable::lookup(u64 k1, u64 k2) const {
  HistoryHit h;
  if (!slots_) return h;
  const Slot* b = &slots_[(k1 & bucketMask_) * kBucketEntries];
  for (size_t s = 0; s < kBucketEntries; ++s) {
    Snap sn;
    if (!readSlot(b[s], sn)) continue;
    if (sn.k1 != k1 || sn.k2 != k2 || metaEpoch(sn.meta) != epoch_) continue;
    h.found = true;
    h.g = sn.g;
    h.slb = sn.slb;
    h.exact = metaExact(sn.meta);
    h.suffixRef = sn.suf;
    return h;
  }
  return h;
}

void HistoryTable::store(u64 k1, u64 k2, int depth, i64 g, i64 slb, const int* suffix, int len) {
  if (!slots_) return;
  Slot* b = &slots_[(k1 & bucketMask_) * kBucketEntries];
  int target = -1, victim = -1, depth0 = -1;
  for (int s = 0; s < static_cast<int>(kBucketEntries); ++s) {
    Snap sn;
    if (!readSlot(b[s], sn)) continue;  // busy: leave it alone
    const bool live = sn.k1 != 0 && metaEpoch(sn.meta) == epoch_;
    if (!live) { if (victim < 0) victim = s; continue; }
    if (sn.k1 == k1 && sn.k2 == k2) { target = s; break; }
    if (s == 0) depth0 = metaDepth(sn.meta);
  }
  if (target < 0) {
    // Replacement: free slot first, else slot 0 keeps the shallower state (larger
    // subtree, more work saved), slot 1 is always replaced.
    if (victim < 0) victim = (depth0 >= 0 && depth <= depth0) ? 0 : 1;
    target = victim;
  }
  Slot& t = b[target];
  u64 ver;
  if (!tryLock(t, ver)) return;  // busy: drop the update

  // Under the lock the slot cannot change: merge with what is there now.
  const u64 ck1 = t.w[1].load(std::memory_order_relaxed);
  const u64 ck2 = t.w[2].load(std::memory_order_relaxed);
  const u64 cmeta = t.w[5].load(std::memory_order_relaxed);
  const bool same = ck1 == k1 && ck2 == k2 && metaEpoch(cmeta) == epoch_;
  i64 ng = g, nslb = slb;
  bool nexact = false;
  u64 nsuf = 0;
  int ndepth = depth;
  if (same) {
    ng = std::min(ng, static_cast<i64>(t.w[3].load(std::memory_order_relaxed)));
    nslb = std::max(nslb, static_cast<i64>(t.w[4].load(std::memory_order_relaxed)));
    nexact = metaExact(cmeta);
    nsuf = t.w[6].load(std::memory_order_relaxed);
    ndepth = metaDepth(cmeta);
  }
  if (suffix != nullptr && len >= 0 && !(same && nexact) && arena_ != nullptr) {
    const size_t off = arenaTop_.fetch_add(static_cast<size_t>(len), std::memory_order_relaxed);
    if (off + static_cast<size_t>(len) <= arenaCap_) {
      for (int i = 0; i < len; ++i) arena_[off + i] = static_cast<u16>(suffix[i]);
      nexact = true;
      nsuf = (static_cast<u64>(off) << 16) | static_cast<u64>(len);
      nslb = slb;  // the exact suffix cost (>= any older lower bound)
    }
    // arena full: the information is kept as a plain lower bound (nslb = max(old, slb))
  }
  t.w[1].store(k1, std::memory_order_relaxed);
  t.w[2].store(k2, std::memory_order_relaxed);
  t.w[3].store(static_cast<u64>(ng), std::memory_order_relaxed);
  t.w[4].store(static_cast<u64>(nslb), std::memory_order_relaxed);
  t.w[5].store(makeMeta(epoch_, ndepth, nexact), std::memory_order_relaxed);
  t.w[6].store(nsuf, std::memory_order_relaxed);
  unlock(t, ver);
}

bool HistoryTable::copySuffix(u64 ref, std::vector<int>& out) const {
  out.clear();
  if (!arena_) return false;
  const size_t len = static_cast<size_t>(ref & 0xFFFF);
  const size_t off = static_cast<size_t>(ref >> 16);
  if (off + len > arenaCap_ || off + len > arenaTop_.load(std::memory_order_relaxed)) return false;
  out.resize(len);
  for (size_t i = 0; i < len; ++i) out[i] = arena_[off + i];
  return true;
}

}  // namespace sop
