// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/tile.h: swizzle, per-tile hash and damage enumeration.
// Runs on the build machine (x86_64, scalar path) with the system compiler;
// the aarch64/NEON path is proven by the NDK build in test-tile-local.sh.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "../../kernel/tile.h"

namespace {
int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}

// Reference BGRA -> RGBA, alpha forced to 0xff.
void ref_swizzle(uint8_t* d, const uint8_t* s, uint32_t px) {
  for (uint32_t i = 0; i < px; ++i, s += 4, d += 4) {
    d[0] = s[2];
    d[1] = s[1];
    d[2] = s[0];
    d[3] = 0xff;
  }
}

void fill_frame(std::vector<uint8_t>& f, uint32_t w, uint32_t h, uint32_t seed) {
  f.resize(static_cast<size_t>(w) * h * 4);
  uint32_t s = seed;
  for (size_t i = 0; i < f.size(); ++i) {
    s = s * 1664525u + 1013904223u;
    f[i] = static_cast<uint8_t>(s >> 24);
  }
}
}  // namespace

int main() {
  using namespace idroid::tile;

  // 1. swizzle_copy matches the reference, on sizes that straddle the NEON
  //    chunk boundary (16 pixels) and on odd sizes.
  for (uint32_t px : {1u, 3u, 15u, 16u, 17u, 31u, 32u, 33u, 128u, 129u}) {
    std::vector<uint8_t> src(px * 4), got(px * 4), want(px * 4);
    fill_frame(src, px, 1, 7);
    detail::swizzle_copy(got.data(), src.data(), px);
    ref_swizzle(want.data(), src.data(), px);
    check(got == want, "swizzle_copy matches reference");
  }

  // 2. hash_tile is deterministic, reacts to one changed byte, and is
  //    position-sensitive (the same bytes at another tile read different).
  {
    std::vector<uint8_t> f;
    fill_frame(f, 256, 256, 11);
    const uint64_t a = hash_tile(f.data(), 256 * 4, 0, 0, 128, 128);
    const uint64_t b = hash_tile(f.data(), 256 * 4, 0, 0, 128, 128);
    check(a == b && a != 0, "hash_tile deterministic and non-zero");
    std::vector<uint8_t> g = f;
    g[(10 * 256 + 100) * 4 + 1] ^= 0x40;  // one byte inside tile (0,0): row 10, x 100
    check(hash_tile(g.data(), 256 * 4, 0, 0, 128, 128) != a, "hash_tile reacts to one byte");
    check(hash_tile(f.data(), 256 * 4, 0, 0, 128, 128) !=
              hash_tile(f.data(), 256 * 4, 128, 0, 128, 128),
          "hash_tile position-sensitive");
    // The byte was in tile (0,0) only: tile (1,0) must be unchanged.
    check(hash_tile(g.data(), 256 * 4, 128, 0, 128, 128) ==
              hash_tile(f.data(), 256 * 4, 128, 0, 128, 128),
          "hash_tile does not leak across tiles");
  }

  // 3. damage(): resize -> -1, baseline -> 0, one pixel -> one tile with the
  //    right rectangle and pixels, two far pixels -> two tiles.
  {
    std::vector<uint8_t> f;
    fill_frame(f, 300, 200, 23);  // 3 x 2 tiles; right column 44 wide, bottom row 72 tall
    std::vector<uint8_t> out;
    std::vector<Tile> tiles;
    std::vector<uint64_t> prev;
    check(damage(f.data(), 300, 200, 300 * 4, &out, &tiles, &prev) == -1,
          "damage reports resize on first call");
    baseline(f.data(), 300, 200, 300 * 4, &prev);
    check(damage(f.data(), 300, 200, 300 * 4, &out, &tiles, &prev) == 0,
          "damage reports no change on identical frame");

    // One pixel inside tile (1,0): x in [128,256), y in [0,128).
    std::vector<uint8_t> g = f;
    g[(10 * 300 + 200) * 4] ^= 0x01;
    check(damage(g.data(), 300, 200, 300 * 4, &out, &tiles, &prev) == 1,
          "damage reports one changed tile");
    check(tiles.size() == 1 && tiles[0].x == 128 && tiles[0].y == 0 && tiles[0].w == 128 &&
              tiles[0].h == 128,
          "changed tile has the right rectangle");
    check(tiles[0].off == 0 && out.size() == 128u * 128u * 4, "changed tile pixels size");
    // The tile's pixels match the reference swizzle of that region.
    std::vector<uint8_t> want(128 * 128 * 4);
    for (uint32_t row = 0; row < 128; ++row)
      ref_swizzle(want.data() + static_cast<size_t>(row) * 128 * 4,
                  g.data() + (static_cast<size_t>(row) * 300 + 128) * 4, 128);
    check(memcmp(out.data(), want.data(), want.size()) == 0, "changed tile pixels match");

    // Re-sending the same frame reports nothing (prev was updated).
    check(damage(g.data(), 300, 200, 300 * 4, &out, &tiles, &prev) == 0,
          "damage is quiet after the change is sent");

    // Two pixels in opposite corners: tiles (0,0) and (2,1) (44x72 edge tile).
    g[(5 * 300 + 5) * 4] ^= 0x02;
    g[(190 * 300 + 290) * 4] ^= 0x04;
    check(damage(g.data(), 300, 200, 300 * 4, &out, &tiles, &prev) == 2,
          "damage reports two changed tiles");
    check(tiles.size() == 2 && tiles[0].x == 0 && tiles[0].y == 0 && tiles[1].x == 256 &&
              tiles[1].y == 128 && tiles[1].w == 44 && tiles[1].h == 72,
          "edge tile has the right rectangle");
    check(tiles[1].off == 128u * 128u * 4 && out.size() == 128u * 128u * 4 + 44u * 72u * 4,
          "tile offsets pack in order");

    // A resize reports -1 again and re-seeds on baseline.
    check(damage(g.data(), 128, 128, 128 * 4, &out, &tiles, &prev) == -1,
          "damage reports resize on new size");
    baseline(g.data(), 128, 128, 128 * 4, &prev);
    check(damage(g.data(), 128, 128, 128 * 4, &out, &tiles, &prev) == 0,
          "damage is quiet after resize baseline");
  }

  if (failures) {
    printf("tiletest: %d FAILURES\n", failures);
    return 1;
  }
  printf("tiletest: all checks passed\n");
  return 0;
}
