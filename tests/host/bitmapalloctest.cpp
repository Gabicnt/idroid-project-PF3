// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/bitmap_alloc.h: single-threaded correctness of the
// claim/search/mark primitives, and a multi-threaded stress that proves the
// CAS claims never hand the same page to two threads.
// Runs on the build machine with the system compiler; the aarch64 build in
// test-bitmapalloc-local.sh proves it compiles for the target.
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#include "../../kernel/bitmap_alloc.h"

namespace {
using namespace idroid::bitmap_alloc;
int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}

uint32_t rng_state = 0x12345678;
uint32_t rnd() {
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 17;
  rng_state ^= rng_state << 5;
  return rng_state;
}
}  // namespace

int main() {
  // ---- single-threaded ----
  {
    std::vector<std::atomic<uint64_t>> bits(16);  // 1024 pages
    auto* b = bits.data();
    for (auto& w : bits) w.store(0, std::memory_order_relaxed);

    // One page, then free it.
    check(try_claim(b, 10, 1) == kNotFound, "claim one page");
    check(first_used(b, 0, 1024) == 10, "first_used sees the claim");
    check(try_claim(b, 10, 1) == 10, "re-claim reports the conflict page");
    check(first_used(b, 0, 1024) == 10, "failed claim leaves the bit set");
    mark_free(b, 10, 1);
    check(first_used(b, 0, 1024) == kNotFound, "free clears the bit");

    // A run spanning words (page 60, 10 pages: words 0 and 1).
    check(try_claim(b, 60, 10) == kNotFound, "claim across a word boundary");
    check(first_used(b, 60, 10) == 60 && first_used(b, 70, 1) == kNotFound,
          "spanning claim covers exactly its pages");
    // A conflicting claim rolls back what it set in the same call: claiming
    // [64, 74) overlaps the run at 64, so the words before it (none here) stay
    // free; claiming [55, 65) overlaps at 60, and must not leave 55..59 set.
    check(try_claim(b, 55, 10) == 60, "conflict page is the first used page");
    check(first_used(b, 55, 5) == kNotFound, "rollback frees the words set before the conflict");
    mark_free(b, 60, 10);

    // Word-sized and word+1 runs.
    check(try_claim(b, 128, 64) == kNotFound, "claim a whole word");
    check(try_claim(b, 192, 65) == kNotFound, "claim a word plus one");
    check(first_used(b, 128, 129) == 128, "word runs are contiguous");
    mark_free(b, 128, 129);
    check(first_used(b, 0, 1024) == kNotFound, "bitmap is empty again");

    // mark_used is idempotent, mark_free of a free range is a no-op.
    mark_used(b, 300, 4);
    mark_used(b, 300, 4);
    check(first_used(b, 300, 4) == 300, "mark_used is idempotent");
    mark_free(b, 300, 4);
    mark_free(b, 300, 4);
    check(first_used(b, 0, 1024) == kNotFound, "mark_free of free is a no-op");

    // search_and_claim: first free run, alignment, exhaustion.
    mark_used(b, 0, 100);
    check(search_and_claim(b, 0, 1024, 10, 1) == 100, "search finds the first free run");
    check(search_and_claim(b, 0, 1024, 8, 16) % 16 == 0, "search respects the alignment step");
    mark_free(b, 0, 1024);
    check(search_and_claim(b, 0, 1024, 1024, 1) == 0, "search takes the whole bitmap");
    check(search_and_claim(b, 0, 1024, 1, 1) == kNotFound, "search reports a full bitmap");
    check(any_used(b, 0, 1024), "any_used sees a full bitmap");
    mark_free(b, 0, 1024);
    check(!any_used(b, 0, 1024), "any_used sees an empty bitmap");
    // set_range (reset path) marks and clears whole spans.
    set_range(b, 500, 200, true);
    check(first_used(b, 500, 200) == 500 && first_used(b, 700, 1) == kNotFound,
          "set_range marks exactly its span");
    set_range(b, 500, 200, false);
    check(first_used(b, 0, 1024) == kNotFound, "set_range clears its span");
  }

  // ---- multi-threaded: one page, one winner ----
  {
    std::vector<std::atomic<uint64_t>> bits(1);
    bits[0].store(0, std::memory_order_relaxed);
    auto* b = bits.data();
    for (int round = 0; round < 200; ++round) {
      std::atomic<int> winners{0};
      auto race = [&] {
        if (try_claim(b, 0, 1) == kNotFound) winners.fetch_add(1, std::memory_order_relaxed);
      };
      std::vector<std::thread> ts;
      for (int i = 0; i < 8; ++i) ts.emplace_back(race);
      for (auto& t : ts) t.join();
      check(winners.load() == 1, "exactly one thread claims the same page");
      mark_free(b, 0, 1);
    }
  }

  // ---- multi-threaded: random allocate/free, no overlaps ----
  {
    constexpr uint64_t kPages = 8192;
    std::vector<std::atomic<uint64_t>> bits(kPages / 64);
    for (auto& w : bits) w.store(0, std::memory_order_relaxed);
    auto* b = bits.data();
    std::mutex live_mu;
    std::vector<std::pair<uint64_t, uint64_t>> live;  // [start, end) of live claims
    auto worker = [&](int id) {
      uint32_t seed = 0x9e3779b9u ^ (uint32_t)(id + 1) * 0x85ebca6bu;
      auto rnd_local = [&] {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        return seed;
      };
      std::vector<std::pair<uint64_t, uint64_t>> held;
      for (int i = 0; i < 3000; ++i) {
        const uint64_t n = 1 + rnd_local() % 16;
        const uint64_t p = search_and_claim(b, 0, kPages, n, 1);
        if (p == kNotFound) {
          // Full: free something held and try again next round.
          if (!held.empty()) {
            auto h = held.back();
            held.pop_back();
            {
              std::lock_guard<std::mutex> lk(live_mu);
              for (auto it = live.begin(); it != live.end(); ++it)
                if (*it == h) {
                  live.erase(it);
                  break;
                }
            }
            mark_free(b, h.first, h.second - h.first);
          }
          continue;
        }
        {
          std::lock_guard<std::mutex> lk(live_mu);
          for (auto& o : live)
            if (p < o.second && o.first < p + n) {
              ++failures;
              printf("FAIL: overlapping claims [%llu,%llu) and [%llu,%llu)\n",
                     (unsigned long long)p, (unsigned long long)(p + n),
                     (unsigned long long)o.first, (unsigned long long)o.second);
            }
          live.emplace_back(p, p + n);
        }
        held.emplace_back(p, p + n);
        // Free a random held run most rounds, to churn the bitmap.
        if (!held.empty() && (rnd_local() % 4) != 0) {
          size_t idx = rnd_local() % held.size();
          auto h = held[idx];
          held[idx] = held.back();
          held.pop_back();
          {
            std::lock_guard<std::mutex> lk(live_mu);
            for (auto it = live.begin(); it != live.end(); ++it)
              if (*it == h) {
                live.erase(it);
                break;
              }
          }
          mark_free(b, h.first, h.second - h.first);
        }
      }
      for (auto& h : held) {
        {
          std::lock_guard<std::mutex> lk(live_mu);
          for (auto it = live.begin(); it != live.end(); ++it)
            if (*it == h) {
              live.erase(it);
              break;
            }
        }
        mark_free(b, h.first, h.second - h.first);
      }
    };
    std::vector<std::thread> ts;
    for (int i = 0; i < 8; ++i) ts.emplace_back(worker, i);
    for (auto& t : ts) t.join();
    check(live.empty(), "no live claims remain after the stress");
    check(first_used(b, 0, kPages) == kNotFound, "bitmap is empty after the stress");
  }

  (void)rnd;
  if (failures) {
    printf("bitmapalloctest: %d FAILURES\n", failures);
    return 1;
  }
  printf("bitmapalloctest: all checks passed\n");
  return 0;
}
