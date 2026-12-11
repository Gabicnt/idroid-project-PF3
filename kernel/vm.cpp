// SPDX-License-Identifier: GPL-3.0-or-later

#include "vm.h"

#include <atomic>
#include <cerrno>
#include <climits>
#include <cstring>
#include <linux/futex.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <mutex>

#include "log.h"
#include "bitmap_alloc.h"
#include "memobj.h"
#include "shm.h"

namespace idroid::vm {
namespace {

constexpr uint64_t kPages = (kGuestHi - kGuestLo) / kPage;
std::atomic<uint64_t> g_bits[kPages / 64];  // 1 = used; claimed by CAS, never by a plain store
// Two locks, one per range (brecha #7, passo 1): the heap range and everything
// else. A slow path holds exactly one lock at a time, never both, so there is
// no lock order to get wrong. The fast path takes no lock at all: the CAS in
// bitmap_alloc::try_claim is what reserves a range.
std::atomic_flag g_lock = ATOMIC_FLAG_INIT;       // the general range
std::atomic_flag g_heap_lock = ATOMIC_FLAG_INIT;  // [kHeapRangeLo, kHeapRangeHi)
std::atomic<uint64_t> g_alloc_cur{0};  // next-fit page cursor for kAllocHint
std::atomic<uint64_t> g_heap_cur{0};   // next-fit page cursor for kHeapRangeLo

constexpr int kMaxRoRanges = 256;
Range g_ro_ranges[kMaxRoRanges];
int g_nro_ranges = 0;
uint64_t g_ro_lo = 0, g_ro_hi = 0;
std::atomic<bool> g_ro_dirty{false};

// Guest ranges that duplicate a shared-arena run (Mach OOL by reference, #9):
// [lo, hi) in the guest maps the arena block `arena_ptr` (retained when mapped).
// vm::deallocate releases the block once the whole range is gone. Bounded and
// per-process (guest addresses are per-task); if it is full the IPC layer falls
// back to copying on receive.
struct ArenaMap {
  uint64_t lo, hi;
  void* arena_ptr;
};
constexpr int kMaxArenaMaps = 64;
ArenaMap g_arena_maps[kMaxArenaMaps];
int g_narena_maps = 0;
std::atomic_flag g_arena_lock = ATOMIC_FLAG_INIT;

struct ArenaGuard {
  ArenaGuard() { while (g_arena_lock.test_and_set(std::memory_order_acquire)) {} }
  ~ArenaGuard() { g_arena_lock.clear(std::memory_order_release); }
};

bool overlaps_ro_cache(uint64_t addr, uint64_t len) {
  int n = g_nro_ranges;
  if (!n || !len) return false;
  uint64_t end = addr + len;
  if (end <= g_ro_lo || addr >= g_ro_hi) return false;
  int lo = 0, hi = n;
  while (lo < hi) {
    int mid = (lo + hi) >> 1;
    if (g_ro_ranges[mid].hi <= addr) lo = mid + 1;
    else hi = mid;
  }
  return lo < n && g_ro_ranges[lo].lo < end;
}

bool any_used(uint64_t lo_addr, uint64_t hi_addr) {
  if (hi_addr <= lo_addr) return false;
  uint64_t p = (lo_addr - kGuestLo) / kPage;
  uint64_t end = (hi_addr - kGuestLo) / kPage;
  return bitmap_alloc::any_used(g_bits, p, end - p);
}

struct Guard {
  explicit Guard(std::atomic_flag& lock) : lock_(lock) {
    while (lock_.test_and_set(std::memory_order_acquire)) {}
  }
  ~Guard() { lock_.clear(std::memory_order_release); }
  std::atomic_flag& lock_;
};

// Returns the first used page index in [p, p + n), or UINT64_MAX if all n pages are free.
uint64_t first_used_in_range(uint64_t p, uint64_t n) {
  return bitmap_alloc::first_used(g_bits, p, n);
}

void set_range_bits(uint64_t p, uint64_t n, bool v) { bitmap_alloc::set_range(g_bits, p, n, v); }

void set_range(uint64_t p, uint64_t n, bool v) { set_range_bits(p, n, v); }

// Clears allocator bits in [lo, hi) while leaving [kNestingStart, kNestingEnd) marked used,
// keeping the nesting range's bitmap pages untouched and shared across forks.
void clear_outside_nesting(uint64_t lo, uint64_t hi) {
  if (lo < kNestingStart) {
    uint64_t end = hi < kNestingStart ? hi : kNestingStart;
    set_range((lo - kGuestLo) / kPage, (end - lo) / kPage, false);
  }
  if (hi > kNestingEnd) {
    uint64_t start = lo > kNestingEnd ? lo : kNestingEnd;
    set_range((start - kGuestLo) / kPage, (hi - start) / kPage, false);
  }
}

}  // namespace

void reserve_all() {
  void* r = mmap(reinterpret_cast<void*>(kGuestLo), kGuestHi - kGuestLo, PROT_NONE,
                 MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED_NOREPLACE, -1, 0);
  if (r != reinterpret_cast<void*>(kGuestLo))
    fatal("cannot reserve the guest range %#llx..%#llx: %s", (unsigned long long)kGuestLo,
          (unsigned long long)kGuestHi, strerror(errno));
  // Keep the commpage nesting area out of the allocator.
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
}

void reset() {
  memobj::reset_local();
  mmap(reinterpret_cast<void*>(kGuestLo), kGuestHi - kGuestLo, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  // (Not memset: untouched pages of the map stay shared with the parent.)
  clear_outside_nesting(kGuestLo, kGuestHi);
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  g_alloc_cur.store(0, std::memory_order_relaxed);
  g_heap_cur.store(0, std::memory_order_relaxed);
  g_lock.clear();
  g_heap_lock.clear();
}

void reset_keeping(const Range* kept, int nkept) {
  memobj::reset_local();
  uint64_t cur = kGuestLo;
  for (int i = 0; i < nkept; ++i) {
    if (kept[i].lo > cur) {
      if (any_used(cur, kept[i].lo)) {
        mmap(reinterpret_cast<void*>(cur), kept[i].lo - cur, PROT_NONE,
             MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
      }
      clear_outside_nesting(cur, kept[i].lo);
    }
    if (kept[i].hi > cur) cur = kept[i].hi;
  }
  if (cur < kGuestHi) {
    if (any_used(cur, kGuestHi)) {
      mmap(reinterpret_cast<void*>(cur), kGuestHi - cur, PROT_NONE,
           MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
    }
    clear_outside_nesting(cur, kGuestHi);
  }
  g_alloc_cur.store(0, std::memory_order_relaxed);
  g_heap_cur.store(0, std::memory_order_relaxed);
  g_lock.clear();
  g_heap_lock.clear();
  set_range((kNestingStart - kGuestLo) / kPage, (kNestingEnd - kNestingStart) / kPage, true);
  for (int i = 0; i < nkept; ++i)
    set_range((kept[i].lo - kGuestLo) / kPage, (kept[i].hi - kept[i].lo) / kPage, true);
}

void set_ro_cache_ranges(const Range* ranges, int nranges) {
  g_nro_ranges = nranges > kMaxRoRanges ? 0 : nranges;
  for (int i = 0; i < g_nro_ranges; ++i) g_ro_ranges[i] = ranges[i];
  g_ro_lo = g_nro_ranges ? g_ro_ranges[0].lo : 0;
  g_ro_hi = g_nro_ranges ? g_ro_ranges[g_nro_ranges - 1].hi : 0;
  g_ro_dirty.store(false, std::memory_order_relaxed);
}

void note_ro_cache_write(uint64_t addr, uint64_t len) {
  if (overlaps_ro_cache(addr, len)) g_ro_dirty.store(true, std::memory_order_relaxed);
}

bool ro_cache_dirty() { return g_ro_dirty.load(std::memory_order_relaxed); }
void clear_ro_cache_dirty() { g_ro_dirty.store(false, std::memory_order_relaxed); }

void mark(uint64_t addr, uint64_t len, bool v) {
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  // No lock: setting is idempotent (fetch_or) and clearing only touches this
  // range's bits (fetch_and), so a concurrent allocator either sees the range
  // as used and skips it, or claims it after it is freed. Both are correct.
  if (v) {
    bitmap_alloc::mark_used(g_bits, p, n);
    return;
  }
  bitmap_alloc::mark_free(g_bits, p, n);
  // Rewind a cursor that points just past the freed range, so the next
  // allocation reuses it instead of marching on. Best-effort: if another
  // thread advanced the cursor meanwhile, the CAS fails and the cursor stays.
  uint64_t want = p + n;
  g_alloc_cur.compare_exchange_strong(want, p, std::memory_order_relaxed);
  want = p + n;
  g_heap_cur.compare_exchange_strong(want, p, std::memory_order_relaxed);
}

bool is_free(uint64_t addr, uint64_t len) {
  if (!range_in_guest(addr, len)) return false;
  uint64_t p = (addr - kGuestLo) / kPage, n = round_up(len) / kPage;
  return n == 0 || first_used_in_range(p, n) == UINT64_MAX;
}

uint64_t allocate(uint64_t len, uint64_t hint, uint64_t align) {
  uint64_t n = round_up(len) / kPage;
  if (n == 0) return 0;
  uint64_t step = align / kPage;
  uint64_t h = hint < kGuestLo ? 0 : (round_down(hint) - kGuestLo) / kPage;
  uint64_t top = kPages;
  bool heap = hint == kHeapRangeLo;
  std::atomic<uint64_t>* cur =
      hint == kAllocHint ? &g_alloc_cur : (heap ? &g_heap_cur : nullptr);
  // Keep default-range allocations in [kAllocHint, kDefaultRangeEnd) before spilling above,
  // and heap-range allocations in [kHeapRangeLo, kHeapRangeHi) before spilling.
  uint64_t pref_hi = hint == kAllocHint ? (kDefaultRangeEnd - kGuestLo) / kPage
                   : (heap ? (kHeapRangeHi - kGuestLo) / kPage : top);
  auto search = [&](uint64_t from, uint64_t to) -> uint64_t {
    uint64_t p = bitmap_alloc::search_and_claim(g_bits, from, to, n, step);
    return p == bitmap_alloc::kNotFound ? UINT64_MAX : kGuestLo + p * kPage;
  };
  // Fast path (no lock): claim a run from the cursor in the preferred range.
  // The CAS in search_and_claim is what reserves it; a thread that loses the
  // race just claims the next free run.
  uint64_t cur_v = cur ? cur->load(std::memory_order_relaxed) : h;
  uint64_t r = UINT64_MAX;
  if (!cur || (cur_v >= h && cur_v < pref_hi)) {
    r = search(cur ? cur_v : h, pref_hi);
  } else {
    r = search(h, pref_hi);
  }
  if (r != UINT64_MAX) {
    if (cur) {
      uint64_t end_p = (r - kGuestLo) / kPage + n;
      if (end_p >= h && end_p <= pref_hi) cur->store(end_p, std::memory_order_relaxed);
    }
    return r;
  }
  // Slow path: the preferred range is full from the cursor on. Serialize the
  // wider search (wrap, spill, from zero) under the range's lock; the
  // reservation still goes through the CAS, so a concurrent fast path can
  // never be handed the same pages. A slow path holds exactly one lock.
  Guard g(heap ? g_heap_lock : g_lock);
  if (cur) cur_v = cur->load(std::memory_order_relaxed);
  if (cur && cur_v > h) {
    uint64_t wrap_hi = cur_v + n < pref_hi ? cur_v + n : pref_hi;
    r = search(h, wrap_hi);
  }
  if (r == UINT64_MAX && pref_hi < top) r = search(pref_hi, top);
  if (r == UINT64_MAX && h) r = search(0, h + n < top ? h + n : top);
  if (r == UINT64_MAX) return 0;
  if (cur) {
    uint64_t end_p = (r - kGuestLo) / kPage + n;
    if (end_p >= h && end_p <= pref_hi) cur->store(end_p, std::memory_order_relaxed);
  }
  return r;
}

void release(uint64_t addr, uint64_t len) {
  len = round_up(len);
  memobj::on_unmap(addr, len);
  note_ro_cache_write(addr, len);
  ILOG(kVm, "release %#llx+%#llx", (unsigned long long)addr, (unsigned long long)len);
  // A fully deallocated OOL-by-reference range gives its arena block back: the
  // receiver's reference drops, and the block is freed at zero (see shm::free).
  // A partial deallocate only shrinks the tracked range; the block stays alive
  // until the rest goes too. The shm::free / retain calls happen outside the
  // registry lock (they take the arena lock; never nest the two).
  void* to_free = nullptr;
  void* to_retain = nullptr;
  {
    ArenaGuard ag;
    uint64_t end = addr + len;
    for (int i = 0; i < g_narena_maps; ++i) {
      ArenaMap& m = g_arena_maps[i];
      if (m.hi <= addr || m.lo >= end) continue;
      if (addr <= m.lo && end >= m.hi) {
        to_free = m.arena_ptr;
        g_arena_maps[i] = g_arena_maps[--g_narena_maps];
        g_arena_maps[g_narena_maps] = {};
      } else if (addr <= m.lo) {
        m.lo = end;
      } else if (end >= m.hi) {
        m.hi = addr;
      } else {
        // Deallocating the middle: the range splits in two. Keep the left half
        // here and track the right half in a new entry (retaining the block
        // once more, so each half drops its own reference when it goes). If
        // the registry is full the right half is untracked and its block is
        // never freed (a bounded leak, only for middle-splits).
        uint64_t right_lo = end, right_hi = m.hi;
        void* ptr = m.arena_ptr;
        m.hi = addr;
        if (g_narena_maps < kMaxArenaMaps) {
          g_arena_maps[g_narena_maps++] = {right_lo, right_hi, ptr};
          to_retain = ptr;
        }
      }
      break;  // tracked ranges do not overlap each other
    }
  }
  if (to_retain) shm::retain(to_retain);
  if (to_free) shm::free(to_free);
  mmap(reinterpret_cast<void*>(addr), len, PROT_NONE,
       MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0);
  mark(addr, len, false);
}

// Records that the guest range [addr, addr+len) duplicates the shared-arena
// run whose user data is `arena_ptr` (already retained by the caller). Returns
// false when the registry is full; the caller then falls back to copying.
bool note_arena_mapping(uint64_t addr, uint64_t len, void* arena_ptr) {
  ArenaGuard ag;
  if (g_narena_maps >= kMaxArenaMaps) return false;
  g_arena_maps[g_narena_maps++] = {addr, addr + len, arena_ptr};
  return true;
}

bool is_heap_tag(uint32_t tag) {
  switch (tag) {
    case 2: case 3: case 4: case 7: case 9: case 12: case 13: case 42: case 43: case 45:
    case 51: case 53: case 70: case 88: case 89: case 100:
      return true;
    default:
      return false;
  }
}

int map_anon(uint64_t* addr_io, uint64_t size, uint64_t mask, uint32_t flags, int prot) {
  uint64_t len = round_up(size);
  if (!len) return 4;  // KERN_INVALID_ARGUMENT
  uint64_t addr = *addr_io;
  uint64_t align = kPage;
  if (mask >= kPage) align = mask + 1;
  if (flags & 1) {  // VM_FLAGS_ANYWHERE
    bool heap = is_heap_tag(flags >> 24);
    uint64_t lo = heap ? kHeapRangeLo : kGuestLo, hi = heap ? kHeapRangeHi : kDefaultRangeEnd;
    uint64_t hint = (addr >= lo && addr < hi) ? addr : (heap ? kHeapRangeLo : kAllocHint);
    addr = allocate(len, hint, align);
    if (addr && (addr < lo || addr + len > hi)) {  // spilled out of its range
      mark(addr, len, false);
      addr = 0;
    }
    if (!addr) return 3;  // KERN_NO_SPACE
  } else if (!range_in_guest(addr, len) || (addr & (kPage - 1))) {
    return 1;  // KERN_INVALID_ADDRESS
  } else if (!(flags & 0x4000) && !is_free(addr, len)) {
    return 3;
  }
  if (!(flags & 1)) note_ro_cache_write(addr, len);
  memobj::on_unmap(addr, len);
  // (fix-oom) Guest anonymous memory is demand-paged over the PROT_NONE reservation, and
  // XNU lets a large allocation succeed and kills on touch (jetsam) rather than refusing
  // it up front: do not charge commit for it, so a burst of guest allocations under
  // memory pressure fails on touch (like iOS) instead of failing the mmap with
  // KERN_NO_SPACE while pages are still free. Untouched pages cost no RSS either way.
  if (mmap(reinterpret_cast<void*>(addr), len, prot, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE | MAP_FIXED, -1, 0) == MAP_FAILED)
    return 3;
  mark(addr, len, true);
  *addr_io = addr;
  ILOG(kVm, "vm_map anon %#llx+%#llx flags %#x prot %d", (unsigned long long)addr,
       (unsigned long long)len, flags, prot);
  return 0;
}

int protect(uint64_t a, uint64_t size, int prot) {
  // (V28): validate the caller's range before rounding — a + size can wrap
  // and make len small, so the rounded check below would pass a range the
  // guest believes is fully protected while only part of it is.
  if (!range_in_guest(a, size)) return 1;
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (!len) return 0;
  if (prot & PROT_WRITE) note_ro_cache_write(addr, len);
  memobj::on_protect(addr, len, prot);
  return mprotect(reinterpret_cast<void*>(addr), len, prot) == 0 ? 0 : 2;  // KERN_PROTECTION_FAILURE
}

int deallocate(uint64_t a, uint64_t size) {
  // (V28): validate the caller's range before rounding, as in protect():
  // a wrapped a + size would release only part of what the guest believes
  // is gone. An invalid range is KERN_INVALID_ADDRESS, as XNU answers.
  if (!size) return 0;
  if (!range_in_guest(a, size)) return 1;
  uint64_t addr = round_down(a), len = round_up(a + size - addr);
  if (len) release(addr, len);
  return 0;
}

bool write_code(uint64_t addr, const void* bytes, size_t n) {
  uint64_t page = round_down(addr), len = round_up(addr + n) - page;
  memobj::prepare_write(page, len);
  note_ro_cache_write(page, len);
  void* at = reinterpret_cast<void*>(page);
  if (mprotect(at, len, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
    memcpy(reinterpret_cast<void*>(addr), bytes, n);
    mprotect(at, len, PROT_READ | PROT_EXEC);
  } else {
    void* copy = mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (copy == MAP_FAILED) return false;
    memcpy(copy, at, len);
    memcpy(static_cast<char*>(copy) + (addr - page), bytes, n);
    if (mprotect(copy, len, PROT_READ | PROT_EXEC) != 0 ||
        mremap(copy, len, len, MREMAP_MAYMOVE | MREMAP_FIXED, at) == MAP_FAILED) {
      munmap(copy, len);
      return false;
    }
  }
  __builtin___clear_cache(reinterpret_cast<char*>(addr), reinterpret_cast<char*>(addr + n));
  return true;
}

// ---- memory mapped twice -------------------------------------------------------------------------

namespace {

// The range whose writers make_shareable holds, and when it let them go: a write fault
// taken while it held may reach its handler after.
std::mutex g_share_lock;  // one make_shareable at a time
std::atomic<uint64_t> g_held_lo{0}, g_held_hi{0};
std::atomic<uint32_t> g_holding{0};  // 1 while the range is held
std::atomic<int64_t> g_released_ns{0};

int64_t monotonic_ns() {
  timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

}  // namespace

bool make_shareable(uint64_t addr, uint64_t len, int prot) {
  memobj::prepare_write(addr, len);
  note_ro_cache_write(addr, len);
  int fd = static_cast<int>(syscall(SYS_memfd_create, "ikernel-twice", 1 /*MFD_CLOEXEC*/));
  if (fd < 0) return false;
  if (ftruncate(fd, static_cast<off_t>(len)) != 0) {
    close(fd);
    return false;
  }
  void* at = reinterpret_cast<void*>(addr);
  std::lock_guard<std::mutex> hold(g_share_lock);
  g_held_lo = addr;
  g_held_hi = addr + len;
  g_holding = 1;
  // Read-only while its bytes move, so they are the same in the file as in the memory it
  // replaces.
  mprotect(at, len, PROT_READ);
  if (pwrite(fd, at, len, 0) != static_cast<ssize_t>(len)) {
    // Some of it cannot be read: page by page, and such a page stays zero.
    for (uint64_t o = 0; o < len; o += kPage)
      (void)!pwrite(fd, reinterpret_cast<void*>(addr + o), kPage, static_cast<off_t>(o));
  }
  const bool ok = mmap(at, len, prot, MAP_SHARED | MAP_FIXED, fd, 0) != MAP_FAILED;
  if (!ok) mprotect(at, len, prot);
  close(fd);
  g_released_ns = monotonic_ns();
  g_holding = 0;
  syscall(SYS_futex, &g_holding, FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
  return ok;
}

bool share_at(uint64_t src, uint64_t len, uint64_t dst) {
  memobj::on_unmap(dst, len);
  note_ro_cache_write(dst, len);
  // An old size of 0 maps a shared mapping's pages again and leaves the mapping where it is.
  // Linux 4.19 allows a zero old size for shared mappings (the "duplicate shm area"
  // special case in mm/mremap.c); private mappings are never passed here, since
  // share_range makes a range shareable before calling this.
  return mremap(reinterpret_cast<void*>(src), 0, len, MREMAP_MAYMOVE | MREMAP_FIXED,
                reinterpret_cast<void*>(dst)) != MAP_FAILED;
}

bool write_held(uint64_t addr) {
  if (addr < g_held_lo.load() || addr >= g_held_hi.load()) return false;
  while (g_holding.load() == 1) shm::wait(&g_holding, 1, 100 * 1000000ll);
  // One taken while the range was held; a fault there long after it is another matter.
  return monotonic_ns() - g_released_ns.load() < 2 * 1000000000ll;
}

}  // namespace idroid::vm
