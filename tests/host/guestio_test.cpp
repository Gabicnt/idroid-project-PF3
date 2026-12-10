// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for kernel/guestio.h (#17, part 5): file I/O through the
// kernel staging buffer. Runs with the system g++ (host binary) and
// cross-compiles for aarch64 with the NDK (the ikernel target).
//   scripts/test-guestio-local.sh
//
// The pipe test with exactly 1 MiB buffered exercises the poll guard in
// guest_read: after a full first chunk the reader must NOT block waiting
// for a second one. It is skipped when the pipe cannot be grown to 1 MiB
// (F_SETPIPE_SZ needs privilege); run the binary under `timeout` so a
// regression there hangs the test instead of the suite.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // mkstemp, F_SETPIPE_SZ
#endif
#include <cerrno>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>

#include "../../kernel/guestio.h"
#include "guest_setup.h"

using namespace idroid::guestio;

namespace {
int failures = 0;
int checks = 0;
void check(bool ok, const char* what) {
  ++checks;
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}

// Deterministic pattern: byte i is (i * 31 + 7) & 0xFF.
void fill_pattern(uint8_t* buf, size_t n, size_t off = 0) {
  for (size_t i = 0; i < n; ++i) buf[i] = static_cast<uint8_t>((off + i) * 31 + 7);
}
bool pattern_ok(const uint8_t* buf, size_t n, size_t off = 0) {
  for (size_t i = 0; i < n; ++i)
    if (buf[i] != static_cast<uint8_t>((off + i) * 31 + 7)) return false;
  return true;
}

// Write all of buf to fd (looping over short writes).
bool write_all(int fd, const uint8_t* buf, size_t n) {
  size_t done = 0;
  while (done < n) {
    ssize_t r = write(fd, buf + done, n - done);
    if (r <= 0) return false;
    done += static_cast<size_t>(r);
  }
  return true;
}
}  // namespace

int main() {
  if (!guest_test::init()) {
    printf("FAIL: guest range setup\n");
    return 1;
  }
  const uint64_t bad = guest_test::unmapped_addr();

  // A file with 3 MiB of pattern data (past the 1 MiB staging buffer).
  constexpr size_t kBig = 3 << 20;
  uint8_t* big = new uint8_t[kBig];
  fill_pattern(big, kBig);
  char tmpl[] = "/tmp/guestio-test-XXXXXX";
  int fd = mkstemp(tmpl);
  check(fd >= 0, "mkstemp");
  check(write_all(fd, big, kBig), "write fixture");
  check(lseek(fd, 0, SEEK_SET) == 0, "rewind fixture");

  // guest_read: small, then past the staging buffer.
  uint64_t gbuf = guest_test::alloc(kBig);
  check(gbuf != 0, "alloc guest buffer");
  ssize_t r = guest_read(fd, gbuf, 100);
  check(r == 100, "guest_read small returns 100");
  uint8_t* got = new uint8_t[kBig];
  guest_test::get(got, gbuf, 100);
  check(pattern_ok(got, 100), "guest_read small bytes");
  check(lseek(fd, 0, SEEK_SET) == 0, "rewind for big read");
  r = guest_read(fd, gbuf, kBig);
  check(r == static_cast<ssize_t>(kBig), "guest_read 3 MiB returns all");
  guest_test::get(got, gbuf, kBig);
  check(pattern_ok(got, kBig), "guest_read 3 MiB bytes");

  // guest_read: a bad guest buffer is EFAULT, not a crash.
  check(lseek(fd, 0, SEEK_SET) == 0, "rewind for bad read");
  errno = 0;
  r = guest_read(fd, bad, 100);
  check(r == -1 && errno == EFAULT, "guest_read bad buffer EFAULT");
  errno = 0;
  r = guest_read(fd, 0, 100);
  check(r == -1 && errno == EFAULT, "guest_read null buffer EFAULT");

  // guest_read from a pipe: returns what is there, never blocks.
  int p[2];
  check(pipe(p) == 0, "pipe");
  check(write_all(p[1], big, 100), "pipe write 100");
  close(p[1]);
  r = guest_read(p[0], gbuf, 1 << 20);
  check(r == 100, "guest_read pipe returns what is there");
  guest_test::get(got, gbuf, 100);
  check(pattern_ok(got, 100), "guest_read pipe bytes");
  close(p[0]);

  // guest_read pipe with exactly one staging buffer full and the write end
  // open: the poll guard must stop the second chunk instead of blocking.
  if (pipe(p) == 0) {
    int sz = fcntl(p[1], F_SETPIPE_SZ, 1 << 20);
    if (sz >= (1 << 20)) {
      check(write_all(p[1], big, 1 << 20), "pipe write 1 MiB");
      r = guest_read(p[0], gbuf, 2 << 20);
      check(r == (1 << 20), "guest_read pipe 1 MiB does not block for more");
      guest_test::get(got, gbuf, 1 << 20);
      check(pattern_ok(got, 1 << 20), "guest_read pipe 1 MiB bytes");
    } else {
      printf("note: pipe cannot grow to 1 MiB (F_SETPIPE_SZ=%d), poll-guard check skipped\n", sz);
    }
    close(p[0]);
    close(p[1]);
  }

  // guest_pread / guest_pwrite with an offset.
  check(lseek(fd, 0, SEEK_SET) == 0, "rewind for pread");
  r = guest_pread(fd, gbuf, 200, 1000);
  check(r == 200, "guest_pread returns 200");
  guest_test::get(got, gbuf, 200);
  check(pattern_ok(got, 200, 1000), "guest_pread offset bytes");
  char tmpl2[] = "/tmp/guestio-test2-XXXXXX";
  int fd2 = mkstemp(tmpl2);
  check(fd2 >= 0, "mkstemp 2");
  guest_test::put(gbuf, big, 500);
  r = guest_pwrite(fd2, gbuf, 500, 4096);
  check(r == 500, "guest_pwrite returns 500");
  check(lseek(fd2, 4096, SEEK_SET) == 4096, "seek to pwrite offset");
  check(read(fd2, got, 500) == 500, "read back pwrite");
  check(pattern_ok(got, 500), "guest_pwrite offset bytes");

  // guest_write: small, big, bad buffer.
  guest_test::put(gbuf, big, kBig);
  check(lseek(fd2, 0, SEEK_SET) == 0, "rewind for write");
  check(ftruncate(fd2, 0) == 0, "truncate for write");
  r = guest_write(fd2, gbuf, kBig);
  check(r == static_cast<ssize_t>(kBig), "guest_write 3 MiB returns all");
  check(lseek(fd2, 0, SEEK_SET) == 0, "rewind to verify write");
  check(read(fd2, got, kBig) == static_cast<ssize_t>(kBig), "read back write");
  check(pattern_ok(got, kBig), "guest_write 3 MiB bytes");
  errno = 0;
  r = guest_write(fd2, bad, 100);
  check(r == -1 && errno == EFAULT, "guest_write bad buffer EFAULT");

  // guest_readv / guest_writev: three iovecs, then the bad cases.
  check(lseek(fd, 0, SEEK_SET) == 0, "rewind for readv");
  uint64_t g1 = guest_test::alloc(100), g2 = guest_test::alloc(200), g3 = guest_test::alloc(50);
  iovec iov[3] = {{reinterpret_cast<void*>(g1), 100},
                  {reinterpret_cast<void*>(g2), 200},
                  {reinterpret_cast<void*>(g3), 50}};
  uint64_t giov = guest_test::alloc(sizeof iov);
  guest_test::put(giov, iov, sizeof iov);
  r = guest_readv(fd, giov, 3);
  check(r == 350, "guest_readv returns 350");
  guest_test::get(got, g1, 100);
  check(pattern_ok(got, 100, 0), "guest_readv iov 0 bytes");
  guest_test::get(got, g2, 200);
  check(pattern_ok(got, 200, 100), "guest_readv iov 1 bytes");
  guest_test::get(got, g3, 50);
  check(pattern_ok(got, 50, 300), "guest_readv iov 2 bytes");
  errno = 0;
  r = guest_readv(fd, bad, 3);
  check(r == -1 && errno == EFAULT, "guest_readv bad array EFAULT");
  errno = 0;
  r = guest_readv(fd, giov, 1025);
  check(r == -1 && errno == EINVAL, "guest_readv count > IOV_MAX EINVAL");
  iovec iov_bad[2] = {{reinterpret_cast<void*>(g1), 100},
                      {reinterpret_cast<void*>(bad), 200}};
  uint64_t giov_bad = guest_test::alloc(sizeof iov_bad);
  guest_test::put(giov_bad, iov_bad, sizeof iov_bad);
  check(lseek(fd, 0, SEEK_SET) == 0, "rewind for readv bad iov");
  errno = 0;
  r = guest_readv(fd, giov_bad, 2);
  check(r == -1 && errno == EFAULT, "guest_readv bad iov_base EFAULT");

  check(lseek(fd2, 0, SEEK_SET) == 0, "rewind for writev");
  check(ftruncate(fd2, 0) == 0, "truncate for writev");
  guest_test::put(g1, big, 100);
  guest_test::put(g2, big + 100, 200);
  guest_test::put(g3, big + 300, 50);
  r = guest_writev(fd2, giov, 3);
  check(r == 350, "guest_writev returns 350");
  check(lseek(fd2, 0, SEEK_SET) == 0, "rewind to verify writev");
  check(read(fd2, got, 350) == 350, "read back writev");
  check(pattern_ok(got, 350), "guest_writev bytes");
  errno = 0;
  r = guest_writev(fd2, bad, 3);
  check(r == -1 && errno == EFAULT, "guest_writev bad array EFAULT");

  // guest_path: a valid guest string, and a bad address.
  const char* pstr = "/System/Library/Frameworks/Foundation.framework/Foundation";
  uint64_t gpath = guest_test::alloc(128);
  guest_test::put(gpath, pstr, strlen(pstr) + 1);
  char out[4096] = {};
  check(guest_path(gpath, out) && strcmp(out, pstr) == 0, "guest_path valid");
  check(!guest_path(bad, out), "guest_path bad address false");
  check(!guest_path(0, out), "guest_path null false");

  // copy_strings: an argv array, then the bad cases.
  const char* a0 = "/usr/bin/ls";
  const char* a1 = "-la";
  const char* a2 = "/private/var/mobile";
  uint64_t s0 = guest_test::alloc(64), s1 = guest_test::alloc(64), s2 = guest_test::alloc(64);
  guest_test::put(s0, a0, strlen(a0) + 1);
  guest_test::put(s1, a1, strlen(a1) + 1);
  guest_test::put(s2, a2, strlen(a2) + 1);
  uint64_t ptrs[4] = {s0, s1, s2, 0};
  uint64_t garr = guest_test::alloc(sizeof ptrs);
  guest_test::put(garr, ptrs, sizeof ptrs);
  char** argv = nullptr;
  check(copy_strings(garr, &argv), "copy_strings valid");
  check(argv && argv[0] && strcmp(argv[0], a0) == 0, "copy_strings argv[0]");
  check(argv && argv[1] && strcmp(argv[1], a1) == 0, "copy_strings argv[1]");
  check(argv && argv[2] && strcmp(argv[2], a2) == 0, "copy_strings argv[2]");
  check(argv && argv[3] == nullptr, "copy_strings NULL-terminated");
  if (argv) {
    for (char** s = argv; *s; ++s) free(*s);
    free(argv);
  }
  // With extra strings appended.
  const char* extra[2] = {"FOO=bar", "BAZ=qux"};
  argv = nullptr;
  check(copy_strings(garr, &argv, extra, 2), "copy_strings with extra");
  check(argv && argv[3] && strcmp(argv[3], "FOO=bar") == 0, "copy_strings extra[0]");
  check(argv && argv[4] && strcmp(argv[4], "BAZ=qux") == 0, "copy_strings extra[1]");
  check(argv && argv[5] == nullptr, "copy_strings extra NULL-terminated");
  if (argv) {
    for (char** s = argv; *s; ++s) free(*s);
    free(argv);
  }
  // A NULL array copies only the extras.
  argv = nullptr;
  check(copy_strings(0, &argv, extra, 1), "copy_strings null array");
  check(argv && argv[0] && strcmp(argv[0], "FOO=bar") == 0, "copy_strings null array extra");
  check(argv && argv[1] == nullptr, "copy_strings null array NULL-terminated");
  if (argv) {
    for (char** s = argv; *s; ++s) free(*s);
    free(argv);
  }
  // A bad array address, and a bad string pointer inside the array.
  argv = nullptr;
  check(!copy_strings(bad, &argv), "copy_strings bad array false");
  check(argv == nullptr, "copy_strings bad array no output");
  uint64_t badptrs[2] = {s0, bad};
  uint64_t garr_bad = guest_test::alloc(sizeof badptrs);
  guest_test::put(garr_bad, badptrs, sizeof badptrs);
  argv = nullptr;
  check(!copy_strings(garr_bad, &argv), "copy_strings bad string false");
  check(argv == nullptr, "copy_strings bad string no output");
  // A long string (past the 4 KiB first try) still copies.
  char* longstr = new char[9000];
  memset(longstr, 'x', 8999);
  longstr[8999] = 0;
  uint64_t slong = guest_test::alloc(9000);
  guest_test::put(slong, longstr, 9000);
  uint64_t longptrs[2] = {slong, 0};
  uint64_t garr_long = guest_test::alloc(sizeof longptrs);
  guest_test::put(garr_long, longptrs, sizeof longptrs);
  argv = nullptr;
  check(copy_strings(garr_long, &argv), "copy_strings long string");
  check(argv && argv[0] && strlen(argv[0]) == 8999, "copy_strings long string length");
  if (argv) {
    for (char** s = argv; *s; ++s) free(*s);
    free(argv);
  }
  delete[] longstr;

  close(fd);
  close(fd2);
  unlink(tmpl);
  unlink(tmpl2);
  delete[] big;
  delete[] got;
  printf("guestio_test: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
