// SPDX-License-Identifier: GPL-3.0-or-later

// SHA-1 (FIPS 180-1), header-only: the kernel has no crypto library linked
// and needs a real digest for the executable boothash (kernel/boothash.h).
// Written from the FIPS 180-1 description; the vectors in
// tests/host/boothash_test.cpp prove the implementation.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace idroid::sha1 {

// Streaming SHA-1: update() may be called any number of times, finish()
// writes the 20-byte digest and leaves the object unusable.
class Sha1 {
 public:
  Sha1() { reset(); }

  void reset() {
    h_[0] = 0x67452301u;
    h_[1] = 0xefcdab89u;
    h_[2] = 0x98badcfeu;
    h_[3] = 0x10325476u;
    h_[4] = 0xc3d2e1f0u;
    len_ = 0;
    buflen_ = 0;
  }

  void update(const void* data, size_t size) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    len_ += size;
    while (size > 0) {
      size_t take = 64 - buflen_;
      if (take > size) take = size;
      memcpy(buf_ + buflen_, p, take);
      buflen_ += take;
      p += take;
      size -= take;
      if (buflen_ == 64) {
        block(buf_);
        buflen_ = 0;
      }
    }
  }

  void finish(uint8_t out[20]) {
    const uint64_t bits = len_ * 8;
    const uint8_t pad = 0x80;
    update(&pad, 1);
    const uint8_t zero = 0;
    while (buflen_ != 56) update(&zero, 1);
    uint8_t lenbuf[8];
    for (int i = 0; i < 8; ++i) lenbuf[i] = static_cast<uint8_t>(bits >> (56 - 8 * i));
    update(lenbuf, 8);
    for (int i = 0; i < 5; ++i) {
      out[4 * i] = static_cast<uint8_t>(h_[i] >> 24);
      out[4 * i + 1] = static_cast<uint8_t>(h_[i] >> 16);
      out[4 * i + 2] = static_cast<uint8_t>(h_[i] >> 8);
      out[4 * i + 3] = static_cast<uint8_t>(h_[i]);
    }
  }

 private:
  static uint32_t rol(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

  void block(const uint8_t p[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i)
      w[i] = (static_cast<uint32_t>(p[4 * i]) << 24) |
             (static_cast<uint32_t>(p[4 * i + 1]) << 16) |
             (static_cast<uint32_t>(p[4 * i + 2]) << 8) | p[4 * i + 3];
    for (int i = 16; i < 80; ++i)
      w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3], e = h_[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) {
        f = (b & c) | ((~b) & d);
        k = 0x5a827999u;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ed9eba1u;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8f1bbcdcu;
      } else {
        f = b ^ c ^ d;
        k = 0xca62c1d6u;
      }
      const uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol(b, 30);
      b = a;
      a = t;
    }
    h_[0] += a;
    h_[1] += b;
    h_[2] += c;
    h_[3] += d;
    h_[4] += e;
  }

  uint32_t h_[5];
  uint64_t len_;
  uint8_t buf_[64];
  size_t buflen_;
};

// One-shot digest of a single buffer.
inline void digest(const void* data, size_t size, uint8_t out[20]) {
  Sha1 s;
  s.update(data, size);
  s.finish(out);
}

}  // namespace idroid::sha1
