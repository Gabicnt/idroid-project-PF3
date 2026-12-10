// SPDX-License-Identifier: GPL-3.0-or-later

// Tile damage (VNC-style) for the software display path.
//
// A frame is split into 128x128 tiles; only the tiles whose pixels changed since
// the last frame are sent. The hash is FNV-1a over the tile's BGRA source bytes
// (the swizzle is a bijection, so a change in the source is exactly a change in
// the RGBA copy), with the same four-lane NEON mixing as hostlink.cpp's scan().
//
// These are pure functions over a pixel buffer, with no dependency on the rest
// of the ikernel, so a host test (tests/host/tiletest.cpp) can exercise them.
// The client side of the wire format is in hostlink.h (IDFT) and tools/panel.py.
#pragma once

#include <cstdint>
#include <cstring>
#include <vector>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

namespace idroid::tile {

// One tile of a frame.
inline constexpr uint32_t kSize = 128;

// A changed tile: its rectangle, and the offset of its RGBA pixels in the output
// buffer (tile-major, row-major within a tile).
struct Tile {
  uint32_t x, y, w, h;
  size_t off;
};

namespace detail {

inline constexpr uint64_t kPrime = 0x100000001b3ull;
inline constexpr uint64_t kBasis = 0xcbf29ce484222325ull;

// Four FNV lanes, seeded like scan(): the offset basis mixed with the tile's
// rectangle, so a tile's hash is position-sensitive.
inline void hash_init(uint64_t h[4], uint32_t x, uint32_t y, uint32_t w, uint32_t hh) {
  h[0] = kBasis ^ (static_cast<uint64_t>(x) | static_cast<uint64_t>(y) << 16 |
                   static_cast<uint64_t>(w) << 32 | static_cast<uint64_t>(hh) << 48);
  h[1] = 0x9e3779b97f4a7c15ull ^ h[0];
  h[2] = 0xbf58476d1ce4e5b9ull ^ h[1];
  h[3] = 0x94d049bb133111ebull ^ h[2];
}

// Mixes `n` bytes of `p` into the four lanes. 64-byte chunks go through NEON
// (same shape as scan()); the tail goes through lane 0 one word at a time.
// The split is deterministic for a given length, so the hash is stable.
inline void hash_update(uint64_t h[4], const uint8_t* p, size_t n) {
#ifdef __aarch64__
  while (n >= 64) {
    uint8x16_t v0 = vld1q_u8(p);
    uint8x16_t v1 = vld1q_u8(p + 16);
    uint8x16_t v2 = vld1q_u8(p + 32);
    uint8x16_t v3 = vld1q_u8(p + 48);
    uint64x2_t q0 = veorq_u64(vreinterpretq_u64_u8(v0), vreinterpretq_u64_u8(v2));
    uint64x2_t q1 = veorq_u64(vreinterpretq_u64_u8(v1), vreinterpretq_u64_u8(v3));
    h[0] = (h[0] ^ vgetq_lane_u64(q0, 0)) * kPrime;
    h[1] = (h[1] ^ vgetq_lane_u64(q0, 1)) * kPrime;
    h[2] = (h[2] ^ vgetq_lane_u64(q1, 0)) * kPrime;
    h[3] = (h[3] ^ vgetq_lane_u64(q1, 1)) * kPrime;
    p += 64;
    n -= 64;
  }
#endif
  for (; n >= 4; p += 4, n -= 4) {
    uint32_t w;
    memcpy(&w, p, 4);
    h[0] = (h[0] ^ w) * kPrime;
  }
  // n is a multiple of 4 for a whole pixel row (tw * 4 bytes); a stray tail byte
  // still has to count, so fold it into lane 0 rather than dropping it.
  for (; n; ++p, --n) h[0] = (h[0] ^ *p) * kPrime;
}

inline uint64_t hash_finish(const uint64_t h[4]) {
  uint64_t hash = h[0] ^ (h[1] * 0x9e3779b97f4a7c15ull) ^ (h[2] * 0xbf58476d1ce4e5b9ull) ^
                  (h[3] * 0x94d049bb133111ebull);
  return hash ? hash : 1;
}

// Copies `px` pixels from BGRA `s` to RGBA `d`, forcing alpha to 0xff (same
// swizzle as scan()).
inline void swizzle_copy(uint8_t* d, const uint8_t* s, uint32_t px) {
#ifdef __aarch64__
  const uint8x16_t kSwiz = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
  const uint8x16_t kAlpha = {0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff};
  while (px >= 16) {
    uint8x16_t v0 = vld1q_u8(s);
    uint8x16_t v1 = vld1q_u8(s + 16);
    uint8x16_t v2 = vld1q_u8(s + 32);
    uint8x16_t v3 = vld1q_u8(s + 48);
    vst1q_u8(d, vorrq_u8(vqtbl1q_u8(v0, kSwiz), kAlpha));
    vst1q_u8(d + 16, vorrq_u8(vqtbl1q_u8(v1, kSwiz), kAlpha));
    vst1q_u8(d + 32, vorrq_u8(vqtbl1q_u8(v2, kSwiz), kAlpha));
    vst1q_u8(d + 48, vorrq_u8(vqtbl1q_u8(v3, kSwiz), kAlpha));
    s += 64;
    d += 64;
    px -= 16;
  }
#endif
  for (; px; --px, s += 4, d += 4) {
    d[0] = s[2];
    d[1] = s[1];
    d[2] = s[0];
    d[3] = 0xff;
  }
}

}  // namespace detail

// Hashes one tile of the BGRA frame (rows of `stride` bytes).
inline uint64_t hash_tile(const uint8_t* bgra, uint32_t stride, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h) {
  uint64_t lanes[4];
  detail::hash_init(lanes, x, y, w, h);
  for (uint32_t row = 0; row < h; ++row)
    detail::hash_update(lanes, bgra + (static_cast<size_t>(y) + row) * stride + x * 4,
                        static_cast<size_t>(w) * 4);
  return detail::hash_finish(lanes);
}

// Splits the BGRA frame into kSize x kSize tiles and returns the tiles whose
// pixels changed since `prev` (one hash per tile, row-major, sized
// ceil(w/kSize) * ceil(h/kSize)). Changed tiles' RGBA pixels are appended to
// `out` in tile order; `tiles` gets their rectangles and offsets. `prev` is
// updated in place. Returns the number of changed tiles, or -1 when the frame
// size changed since `prev` was sized: the caller sends a full frame instead
// and then calls baseline() to seed `prev` (a -1 leaves `prev` resized but
// zero-filled, so every tile reads as changed on the next call).
inline int damage(const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride,
                  std::vector<uint8_t>* out, std::vector<Tile>* tiles,
                  std::vector<uint64_t>* prev) {
  const uint32_t cols = (w + kSize - 1) / kSize;
  const uint32_t rows = (h + kSize - 1) / kSize;
  if (prev->size() != static_cast<size_t>(cols) * rows) {
    prev->assign(static_cast<size_t>(cols) * rows, 0);
    return -1;
  }
  out->clear();
  tiles->clear();
  for (uint32_t ty = 0; ty < rows; ++ty) {
    for (uint32_t tx = 0; tx < cols; ++tx) {
      const uint32_t x0 = tx * kSize, y0 = ty * kSize;
      const uint32_t tw = w - x0 < kSize ? w - x0 : kSize;
      const uint32_t th = h - y0 < kSize ? h - y0 : kSize;
      const uint64_t hash = hash_tile(bgra, stride, x0, y0, tw, th);
      const size_t idx = static_cast<size_t>(ty) * cols + tx;
      if (hash == (*prev)[idx]) continue;
      (*prev)[idx] = hash;
      Tile t{x0, y0, tw, th, out->size()};
      out->resize(out->size() + static_cast<size_t>(tw) * th * 4);
      uint8_t* d = out->data() + t.off;
      for (uint32_t row = 0; row < th; ++row)
        detail::swizzle_copy(d + static_cast<size_t>(row) * tw * 4,
                             bgra + (static_cast<size_t>(y0) + row) * stride + x0 * 4, tw);
      tiles->push_back(t);
    }
  }
  return static_cast<int>(tiles->size());
}

// Seeds `prev` with the current frame's tile hashes, without producing output.
// Call after sending a full frame, so the next damage() only reports real
// changes instead of re-sending the whole frame as tiles.
inline void baseline(const uint8_t* bgra, uint32_t w, uint32_t h, uint32_t stride,
                     std::vector<uint64_t>* prev) {
  const uint32_t cols = (w + kSize - 1) / kSize;
  const uint32_t rows = (h + kSize - 1) / kSize;
  prev->assign(static_cast<size_t>(cols) * rows, 0);
  for (uint32_t ty = 0; ty < rows; ++ty)
    for (uint32_t tx = 0; tx < cols; ++tx) {
      const uint32_t x0 = tx * kSize, y0 = ty * kSize;
      const uint32_t tw = w - x0 < kSize ? w - x0 : kSize;
      const uint32_t th = h - y0 < kSize ? h - y0 : kSize;
      (*prev)[static_cast<size_t>(ty) * cols + tx] = hash_tile(bgra, stride, x0, y0, tw, th);
    }
}

}  // namespace idroid::tile
