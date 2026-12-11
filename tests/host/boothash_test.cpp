// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the executable boothash (kernel/boothash.h + kernel/sha1.h):
// the 40-hex-char apple-vector value libmalloc's XZM zone init parses as its
// bucketing key. The old all-zero placeholder trapped every XZM daemon
// (distnoted, fseventsd, configd, powerd, cfprefsd) at pc 0x18058a498 with
// "BUG IN LIBMALLOC: invalid executable_boothash string". Runs on the build
// machine with the system compiler; it proves the digest and the rendering,
// not the guest reading them — that only happens at boot on the POCO F3.
//   scripts/test-boothash-local.sh
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/boothash.h"
#include "../../kernel/sha1.h"

namespace {

int failures = 0;

void check(const char* what, bool ok) {
  printf("%-52s %s\n", what, ok ? "ok" : "FAIL");
  failures += !ok;
}

bool is_hex40(const char* s) {
  if (strlen(s) != 40) return false;
  for (int i = 0; i < 40; ++i)
    if (!((s[i] >= '0' && s[i] <= '9') || (s[i] >= 'a' && s[i] <= 'f'))) return false;
  return true;
}

bool is_all_zero(const char* s) {
  for (int i = 0; s[i]; ++i)
    if (s[i] != '0') return false;
  return true;
}

void sha1_hex(const void* data, size_t size, char out[41]) {
  uint8_t digest[20];
  idroid::sha1::digest(data, size, digest);
  static constexpr char kHex[] = "0123456789abcdef";
  for (int i = 0; i < 20; ++i) {
    out[2 * i] = kHex[digest[i] >> 4];
    out[2 * i + 1] = kHex[digest[i] & 0xf];
  }
  out[40] = '\0';
}

void check_sha1(const char* what, const void* data, size_t size, const char* want) {
  char got[41];
  sha1_hex(data, size, got);
  check(what, strcmp(got, want) == 0);
}

}  // namespace

int main() {
  // SHA-1 FIPS 180-1 vectors, plus padding-boundary lengths (55/56/64/65
  // bytes of 'a', expected values from sha1sum) to prove the buffering and
  // the two-block padding path.
  check_sha1("sha1 empty", "", 0, "da39a3ee5e6b4b0d3255bfef95601890afd80709");
  check_sha1("sha1 abc", "abc", 3, "a9993e364706816aba3e25717850c26c9cd0d89d");
  check_sha1("sha1 56-byte message",
             "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", 56,
             "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
  {
    char a55[55], a56[56], a64[64], a65[65];
    memset(a55, 'a', sizeof a55);
    memset(a56, 'a', sizeof a56);
    memset(a64, 'a', sizeof a64);
    memset(a65, 'a', sizeof a65);
    check_sha1("sha1 55 x 'a'", a55, sizeof a55, "c1c8bbdc22796e28c0e15163d20899b65621d65a");
    check_sha1("sha1 56 x 'a'", a56, sizeof a56, "c2db330f6083854c99d4b5bfb6e8f29f201be699");
    check_sha1("sha1 64 x 'a'", a64, sizeof a64, "0098ba824b5c16427bd7a1122a5a442a25ec644d");
    check_sha1("sha1 65 x 'a'", a65, sizeof a65, "11655326c708d70319be2610e8a57d9a5b959d3b");
  }
  {
    // Same 56-byte vector fed one byte at a time: update() must buffer
    // across block boundaries exactly like one bulk update.
    idroid::sha1::Sha1 s;
    const char* m = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    for (int i = 0; i < 56; ++i) s.update(m + i, 1);
    uint8_t digest[20];
    s.finish(digest);
    char got[41];
    static constexpr char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 20; ++i) {
      got[2 * i] = kHex[digest[i] >> 4];
      got[2 * i + 1] = kHex[digest[i] & 0xf];
    }
    got[40] = '\0';
    check("sha1 one byte at a time", strcmp(got, "84983e441c3bd26ebaae4aa1f95129e5e54670f1") == 0);
  }
  {
    // A million 'a's in 4 KiB chunks: multi-block streaming.
    idroid::sha1::Sha1 s;
    char chunk[4096];
    memset(chunk, 'a', sizeof chunk);
    for (int i = 0; i < 1000000 / 4096; ++i) s.update(chunk, sizeof chunk);
    s.update(chunk, 1000000 % 4096);
    uint8_t digest[20];
    s.finish(digest);
    char got[41];
    static constexpr char kHex[] = "0123456789abcdef";
    for (int i = 0; i < 20; ++i) {
      got[2 * i] = kHex[digest[i] >> 4];
      got[2 * i + 1] = kHex[digest[i] & 0xf];
    }
    got[40] = '\0';
    check("sha1 million 'a'", strcmp(got, "34aa973cd4c4daa4f61eeb2bdbad27316534016f") == 0);
  }

  // Boothash rendering: 40 lowercase hex chars, never the all-zero value
  // libmalloc traps on.
  const uint64_t seed[4] = {0x0123456789abcdefull, 0xfedcba9876543210ull, 0x1111222233334444ull,
                            0x5555666677778888ull};
  char out[41];
  idroid::boothash::compute(seed, "/usr/sbin/distnoted", 0x1a0100002full, 0x12345, out);
  check("boothash is 40 lowercase hex", is_hex40(out));
  check("boothash is not all zeroes", !is_all_zero(out));
  check("boothash is not the old placeholder",
        strcmp(out, "0000000000000000000000000000000000000000") != 0);

  // Same inputs hash the same (one executable, one boot); any input change
  // changes the boothash.
  char again[41], other[41];
  idroid::boothash::compute(seed, "/usr/sbin/distnoted", 0x1a0100002full, 0x12345, again);
  check("boothash deterministic", strcmp(out, again) == 0);
  const uint64_t seed2[4] = {0x0123456789abcdefull, 0xfedcba9876543210ull, 0x1111222233334444ull,
                             0x5555666677778889ull};
  idroid::boothash::compute(seed2, "/usr/sbin/distnoted", 0x1a0100002full, 0x12345, other);
  check("boothash differs across boots (seed)", strcmp(out, other) != 0);
  idroid::boothash::compute(seed, "/usr/libexec/configd", 0x1a0100002full, 0x12345, other);
  check("boothash differs across executables (path)", strcmp(out, other) != 0);
  idroid::boothash::compute(seed, "/usr/sbin/distnoted", 0x1a0100002full, 0x12346, other);
  check("boothash differs across inodes", strcmp(out, other) != 0);
  idroid::boothash::compute(seed, "/usr/sbin/distnoted", 0x1a01000030ull, 0x12345, other);
  check("boothash differs across devices", strcmp(out, other) != 0);

  // Even a zero seed (never happens: getrandom) still yields a valid,
  // non-zero boothash.
  const uint64_t zero_seed[4] = {0, 0, 0, 0};
  idroid::boothash::compute(zero_seed, "/usr/sbin/distnoted", 0x1a0100002full, 0x12345, other);
  check("boothash valid with zero seed", is_hex40(other) && !is_all_zero(other));

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
