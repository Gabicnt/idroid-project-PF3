// SPDX-License-Identifier: GPL-3.0-or-later

// The executable boothash XNU puts in the apple vector at exec time: a
// 20-byte digest rendered as 40 lowercase hex characters. It is the XZM
// allocator's per-boot bucketing key: libmalloc parses it in
// _xzm_main_malloc_zone_create and traps ("BUG IN LIBMALLOC: invalid
// executable_boothash string") when the value is missing, too short, not
// hex, or all zeroes. The old all-zero placeholder tripped exactly that
// trap in every daemon whose first malloc ran the XZM zone init —
// distnoted, fseventsd, configd, powerd and cfprefsd, all at pc
// 0x18058a498 in libsystem_malloc.dylib — so none of them ever got past
// dyld's initializers.
// The digest mixes a per-boot seed (drawn once by the first ikernel process
// and inherited across fork, so it is stable for one executable within a
// boot and differs across boots, like XNU's) with the executable's identity
// (guest path, device, inode), so two executables never share a boothash in
// one boot.
#pragma once

#include <cstdint>
#include <cstring>

#include "sha1.h"

namespace idroid::boothash {

// Renders the boothash for one executable. out must hold 41 bytes: 40 hex
// characters plus the NUL.
inline void compute(const uint64_t seed[4], const char* guest_path, uint64_t dev, uint64_t ino,
                    char out[41]) {
  sha1::Sha1 s;
  s.update(seed, 4 * sizeof(uint64_t));
  s.update(guest_path, strlen(guest_path));
  s.update(&dev, sizeof dev);
  s.update(&ino, sizeof ino);
  uint8_t digest[20];
  s.finish(digest);
  // An all-zero digest would trap in libmalloc exactly like the old
  // placeholder; unreachable from a random seed, but never hand one out.
  bool zero = true;
  for (int i = 0; i < 20; ++i) zero &= digest[i] == 0;
  if (zero) digest[19] = 1;
  static constexpr char kHex[] = "0123456789abcdef";
  for (int i = 0; i < 20; ++i) {
    out[2 * i] = kHex[digest[i] >> 4];
    out[2 * i + 1] = kHex[digest[i] & 0xf];
  }
  out[40] = '\0';
}

}  // namespace idroid::boothash
