// SPDX-License-Identifier: GPL-3.0-or-later

// Lock-free next-fit page allocation over a bitmap of atomic uint64_t words.
//
// The guest's address space is a bitmap (1 = used) of ~3.9M pages. Every
// reservation goes through a CAS on the words it covers, so two threads can
// allocate at once without a spinlock: the fast path is "find a run that
// looks free, claim it word by word with CAS". A failed CAS means another
// thread took part of the run; the claim rolls back what it set and the
// search continues past the conflict. The bitmap itself is the only shared
// state, so there is no lock order to get wrong: a slow path holds at most
// one lock (see vm.cpp), and it reserves through the same CAS.
//
// Pure functions over a caller-provided atomic bitmap, no dependency on the
// rest of the ikernel, so a host test (tests/host/bitmapalloctest.cpp) can
// exercise them. All loads are relaxed: the bitmap is only ever read for
// "is this page free", and a stale read is conservative in one direction
// (a page that looks used is skipped; a page that looks free is claimed by
// CAS, which re-checks). The CAS itself is acq_rel, so a claimed range is
// visible to the next reader.
#pragma once

#include <atomic>
#include <cstdint>

namespace idroid::bitmap_alloc {

// First page index past the end of the bitmap (UINT64_MAX is the "not found"
// sentinel for the functions below).
inline constexpr uint64_t kNotFound = UINT64_MAX;

// The mask of the bits of word `w` covered by [p, end). `p` and `end` are page
// indices; the word covers pages [w * 64, w * 64 + 64).
inline uint64_t word_mask(uint64_t w, uint64_t p, uint64_t end) {
  const uint64_t lo = w == (p >> 6) ? (p & 63) : 0;
  const uint64_t hi = w == ((end - 1) >> 6) ? (end - (w << 6)) : 64;
  if (lo == 0 && hi == 64) return ~0ull;
  if (hi == 64) return ~0ull << lo;
  if (lo == 0) return (1ull << hi) - 1;
  return ((1ull << (hi - lo)) - 1) << lo;
}

// Atomically sets the bits for [p, p + n). Returns kNotFound on success, or
// the first page already used. On failure the words already claimed by this
// call are rolled back (only its own bits are cleared, so a concurrent claim
// of other bits in the same word is preserved).
inline uint64_t try_claim(std::atomic<uint64_t>* bits, uint64_t p, uint64_t n) {
  if (!n) return kNotFound;
  const uint64_t end = p + n;
  const uint64_t w = p >> 6, w_end = (end - 1) >> 6;
  for (uint64_t word = w; word <= w_end; ++word) {
    const uint64_t mask = word_mask(word, p, end);
    uint64_t old = bits[word].load(std::memory_order_relaxed);
    for (;;) {
      const uint64_t used = old & mask;
      if (used) {
        const uint64_t conflict = (word << 6) + static_cast<uint64_t>(__builtin_ctzll(used));
        for (uint64_t rw = w; rw < word; ++rw)
          bits[rw].fetch_and(~word_mask(rw, p, end), std::memory_order_acq_rel);
        return conflict;
      }
      if (bits[word].compare_exchange_weak(old, old | mask, std::memory_order_acq_rel,
                                           std::memory_order_relaxed))
        break;
    }
  }
  return kNotFound;
}

// Sets (idempotent) / clears the bits for [p, p + n). Clearing is what
// vm_deallocate does; setting is what a fixed-address map does after the
// mapping itself is established.
inline void mark_used(std::atomic<uint64_t>* bits, uint64_t p, uint64_t n) {
  if (!n) return;
  const uint64_t end = p + n;
  const uint64_t w = p >> 6, w_end = (end - 1) >> 6;
  for (uint64_t word = w; word <= w_end; ++word)
    bits[word].fetch_or(word_mask(word, p, end), std::memory_order_acq_rel);
}

inline void mark_free(std::atomic<uint64_t>* bits, uint64_t p, uint64_t n) {
  if (!n) return;
  const uint64_t end = p + n;
  const uint64_t w = p >> 6, w_end = (end - 1) >> 6;
  for (uint64_t word = w; word <= w_end; ++word)
    bits[word].fetch_and(~word_mask(word, p, end), std::memory_order_acq_rel);
}

// Sets / clears the bits for [p, p + n) with plain loads and stores. Only for
// paths that run while no other thread allocates (reserve/reset): the
// concurrent paths above are the ones that must be atomic.
inline void set_range(std::atomic<uint64_t>* bits, uint64_t p, uint64_t n, bool v) {
  if (!n) return;
  const uint64_t end = p + n;
  const uint64_t w = p >> 6, w_end = (end - 1) >> 6;
  for (uint64_t word = w; word <= w_end; ++word) {
    const uint64_t mask = word_mask(word, p, end);
    uint64_t cur = bits[word].load(std::memory_order_relaxed);
    if (v) {
      if ((cur & mask) != mask) bits[word].store(cur | mask, std::memory_order_relaxed);
    } else {
      if (cur & mask) bits[word].store(cur & ~mask, std::memory_order_relaxed);
    }
  }
}

// First used page in [p, p + n), or kNotFound when all n pages are free.
inline uint64_t first_used(const std::atomic<uint64_t>* bits, uint64_t p, uint64_t n) {
  if (!n) return kNotFound;
  const uint64_t end = p + n;
  const uint64_t w = p >> 6, w_end = (end - 1) >> 6;
  for (uint64_t word = w; word <= w_end; ++word) {
    const uint64_t v = bits[word].load(std::memory_order_relaxed) & word_mask(word, p, end);
    if (v) return (word << 6) + static_cast<uint64_t>(__builtin_ctzll(v));
  }
  return kNotFound;
}

inline bool any_used(const std::atomic<uint64_t>* bits, uint64_t p, uint64_t n) {
  return first_used(bits, p, n) != kNotFound;
}

// Finds a run of n free pages in [from, to) and reserves it (no lock). The
// run starts on a multiple of `step` pages. Returns the first page index of
// the run, or kNotFound when the range holds no such run.
inline uint64_t search_and_claim(std::atomic<uint64_t>* bits, uint64_t from, uint64_t to,
                                 uint64_t n, uint64_t step) {
  if (!n || from >= to) return kNotFound;
  uint64_t p = step <= 1 ? from : (from + step - 1) / step * step;
  while (p + n <= to) {
    const uint64_t w = p >> 6;
    const uint64_t bit = p & 63;
    const uint64_t rem = bits[w].load(std::memory_order_relaxed) >> bit;
    if (rem == (~0ull >> bit)) {
      // This word is full from p on: skip whole full words.
      uint64_t next_p = (w + 1) << 6;
      while (next_p + n <= to && bits[next_p >> 6].load(std::memory_order_relaxed) == ~0ull)
        next_p += 64;
      p = step <= 1 ? next_p : (next_p + step - 1) / step * step;
      continue;
    }
    if (rem & 1) {
      const uint64_t next_p = p + static_cast<uint64_t>(__builtin_ctzll(~rem));
      p = step <= 1 ? next_p : (next_p + step - 1) / step * step;
      continue;
    }
    const uint64_t hit = first_used(bits, p, n);
    if (hit == kNotFound) {
      const uint64_t conflict = try_claim(bits, p, n);
      if (conflict == kNotFound) return p;
      const uint64_t next_p = conflict + 1;
      p = step <= 1 ? next_p : (next_p + step - 1) / step * step;
      continue;
    }
    const uint64_t next_p = hit + 1;
    p = step <= 1 ? next_p : (next_p + step - 1) / step * step;
  }
  return kNotFound;
}

}  // namespace idroid::bitmap_alloc
