// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/audio_ring.h (ring buffer for the audio link, #11):
// append/read without wrap, wrap-around, the two-segment read, full/empty,
// clear, and a randomized stress against a deque oracle. Pure header, runs
// on the build machine with the system compiler (x86_64); the aarch64 path
// is proven by the ikernel build (scripts/build.sh) and the NDK build below.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>

#include "../../kernel/audio_ring.h"

using idroid::audio_ring::Ring;

static int failures = 0;
#define CHECK(cond, ...) do { \
  if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

// Drains the whole ring through read_segment/consume and returns the bytes.
template <size_t Cap>
static std::deque<uint8_t> drain(Ring<Cap>& r) {
  std::deque<uint8_t> out;
  while (!r.empty()) {
    auto seg = r.read_segment();
    CHECK(seg.ptr != nullptr && seg.len > 0, "read_segment on a non-empty ring is empty");
    CHECK(seg.len <= r.size(), "read_segment len %zu exceeds ring size %zu", seg.len, r.size());
    for (size_t i = 0; i < seg.len; ++i) out.push_back(seg.ptr[i]);
    r.consume(seg.len);
  }
  return out;
}

int main() {
  // Plain append/read, no wrap.
  {
    Ring<64> r;
    CHECK(r.empty() && r.size() == 0, "new ring is not empty");
    uint8_t data[10];
    for (int i = 0; i < 10; ++i) data[i] = static_cast<uint8_t>(i + 1);
    CHECK(r.append(data, 10), "append of 10 bytes into a 64-byte ring failed");
    CHECK(r.size() == 10, "ring size should be 10, is %zu", r.size());
    auto out = drain(r);
    CHECK(out.size() == 10, "drained %zu bytes, expected 10", out.size());
    for (int i = 0; i < 10; ++i) CHECK(out[i] == i + 1, "byte %d is %d, expected %d", i, out[i], i + 1);
    CHECK(r.empty(), "ring is not empty after draining");
  }

  // Wrap-around: fill, consume part, append past the end, read back in order.
  {
    Ring<16> r;
    uint8_t a[12];
    for (int i = 0; i < 12; ++i) a[i] = static_cast<uint8_t>(i);
    CHECK(r.append(a, 12), "append of 12 bytes failed");
    r.consume(8);  // read_pos 8, write_pos 12
    uint8_t b[10];
    for (int i = 0; i < 10; ++i) b[i] = static_cast<uint8_t>(100 + i);
    CHECK(r.append(b, 10), "append of 10 bytes across the wrap failed");
    CHECK(r.size() == 14, "ring size should be 14, is %zu", r.size());
    // The data wraps: the first segment is [8,16) (8 bytes: a[8..11] then b[0..3]),
    // the rest [0,6) holds b[4..9].
    auto seg = r.read_segment();
    CHECK(seg.len == 8, "first segment should be 8 bytes (to the end of the buffer), is %zu", seg.len);
    CHECK(seg.ptr[0] == 8 && seg.ptr[3] == 11 && seg.ptr[4] == 100 && seg.ptr[7] == 103,
          "first segment contents wrong");
    auto out = drain(r);
    CHECK(out.size() == 14, "drained %zu bytes, expected 14", out.size());
    for (int i = 0; i < 4; ++i) CHECK(out[i] == 8 + i, "byte %d is %d, expected %d", i, out[i], 8 + i);
    for (int i = 0; i < 10; ++i) CHECK(out[4 + i] == 100 + i, "byte %d is %d, expected %d", 4 + i, out[4 + i], 100 + i);
  }

  // Full: append refuses when there is no room; consume frees it again.
  {
    Ring<16> r;
    uint8_t data[16];
    std::memset(data, 0xAB, sizeof data);
    CHECK(r.append(data, 16), "append filling the ring failed");
    CHECK(r.free() == 0, "full ring should have 0 free, has %zu", r.free());
    CHECK(!r.append(data, 1), "append into a full ring should fail");
    CHECK(r.size() == 16, "failed append changed the size to %zu", r.size());
    r.consume(6);
    CHECK(r.append(data, 6), "append after consuming 6 bytes failed");
    CHECK(r.size() == 16, "ring should be full again, size %zu", r.size());
    auto out = drain(r);
    CHECK(out.size() == 16, "drained %zu bytes, expected 16", out.size());
    for (size_t i = 0; i < out.size(); ++i) CHECK(out[i] == 0xAB, "byte %zu is %#x, expected 0xAB", i, out[i]);
  }

  // Clear resets the ring; a zero-length append is a no-op that succeeds.
  {
    Ring<16> r;
    uint8_t data[4] = {1, 2, 3, 4};
    CHECK(r.append(data, 4), "append failed");
    r.clear();
    CHECK(r.empty() && r.size() == 0, "ring is not empty after clear");
    CHECK(r.append(data, 0), "zero-length append failed");
    CHECK(r.empty(), "zero-length append made the ring non-empty");
  }

  // Randomized stress against a deque oracle: random appends (1-20 bytes)
  // and consumes (1-15 bytes), checking the drained bytes match the oracle.
  {
    Ring<64> r;
    std::deque<uint8_t> oracle;
    uint64_t rng = 0xabcdef123456789ull;
    auto next_rand = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return rng; };
    for (int step = 0; step < 5000; ++step) {
      if (next_rand() % 2 == 0) {
        size_t len = 1 + next_rand() % 20;
        uint8_t chunk[20];
        for (size_t i = 0; i < len; ++i) chunk[i] = static_cast<uint8_t>(next_rand());
        bool ok = r.append(chunk, len);
        if (ok) {
          for (size_t i = 0; i < len; ++i) oracle.push_back(chunk[i]);
        } else {
          CHECK(oracle.size() + len > 64, "append failed but the oracle had room (step %d)", step);
        }
      } else {
        size_t n = 1 + next_rand() % 15;
        if (n > r.size()) n = r.size();
        // Consume through read_segment (possibly in two chunks) and compare.
        size_t remaining = n;
        while (remaining > 0) {
          auto seg = r.read_segment();
          CHECK(seg.len > 0, "read_segment empty with %zu bytes left (step %d)", remaining, step);
          size_t take = seg.len < remaining ? seg.len : remaining;
          for (size_t i = 0; i < take; ++i) {
            CHECK(seg.ptr[i] == oracle.front(), "byte mismatch (step %d)", step);
            oracle.pop_front();
          }
          r.consume(take);
          remaining -= take;
        }
      }
      CHECK(r.size() == oracle.size(), "ring size %zu != oracle size %zu (step %d)",
            r.size(), oracle.size(), step);
      if (failures > 20) { std::printf("too many failures, stopping stress early\n"); break; }
    }
    auto out = drain(r);
    CHECK(out.size() == oracle.size(), "final drain size %zu != oracle %zu", out.size(), oracle.size());
    for (size_t i = 0; i < out.size(); ++i) CHECK(out[i] == oracle[i], "final byte %zu mismatch", i);
  }

  if (failures) {
    std::printf("audioringtest: %d FAILURES\n", failures);
    return 1;
  }
  std::printf("audioringtest: all ok\n");
  return 0;
}
