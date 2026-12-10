// SPDX-License-Identifier: GPL-3.0-or-later

// Fixed ring buffer for the audio link (#11): a byte stream the producer
// appends to and the consumer drains, both O(1), nothing moved. Single
// threaded (audio_main fills and drains it in one loop), so plain indices.
// Capacity is a power of two; positions are monotonic and masked to index.
// When the buffer is full, append refuses (the caller drops the record —
// the may_lag semantics: a client too far behind loses cycles).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace idroid::audio_ring {

template <size_t kCap>
struct Ring {
  static_assert((kCap & (kCap - 1)) == 0, "capacity must be a power of two");
  uint8_t buf[kCap];
  size_t read_pos = 0;   // next byte to send
  size_t write_pos = 0;  // next byte to write

  size_t size() const { return write_pos - read_pos; }
  bool empty() const { return read_pos == write_pos; }
  size_t free() const { return kCap - size(); }
  void clear() { read_pos = write_pos = 0; }

  // Appends len bytes; false when they do not fit (the caller drops the
  // record). A single append never exceeds the capacity on its own: the
  // audio link's records are at most 64 KiB and the ring is 1 MiB.
  bool append(const uint8_t* data, size_t len) {
    if (len > free()) return false;
    size_t w = write_pos & (kCap - 1);
    size_t first = kCap - w < len ? kCap - w : len;
    std::memcpy(buf + w, data, first);
    if (first < len) std::memcpy(buf, data + first, len - first);
    write_pos += len;
    return true;
  }

  // The first contiguous chunk available to send (ptr, len). Empty when
  // empty. When the data wraps, the caller sends this chunk, consumes it,
  // and the next call returns the rest.
  struct Segment {
    const uint8_t* ptr;
    size_t len;
  };
  Segment read_segment() const {
    if (empty()) return {nullptr, 0};
    size_t r = read_pos & (kCap - 1);
    size_t len = kCap - r < size() ? kCap - r : size();
    return {buf + r, len};
  }

  void consume(size_t n) { read_pos += n; }  // n <= size()
};

}  // namespace idroid::audio_ring
