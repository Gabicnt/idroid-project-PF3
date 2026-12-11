// SPDX-License-Identifier: GPL-3.0-or-later

// File I/O between guest buffers and host fds (brecha #17): the only
// sanctioned way for a BSD syscall to read/write guest memory. The host
// read/write never sees a guest address — the data goes through a 1 MiB
// kernel staging buffer and is copied in/out with guestmem, so a bad
// guest buffer is EFAULT, not a crash. A CoW page in the buffer is
// restored by the signal handler and the copy retries (signals.cpp runs
// on_write_fault before the copy guard).
//
// A read stops after a short read, like a single read(2): after the first
// chunk a poll(0) checks there is more to read, so it never blocks
// waiting to fill the buffer. A bad guest buffer is EFAULT even after
// partial progress. readv/writev copy the iovec array in (at most IOV_MAX
// entries), then do one host read/write per iovec, stopping on a short
// transfer, like a single readv/writev.
#pragma once

#include <cerrno>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <poll.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>
#include <vector>

#include "guestmem.h"
#include "path.h"

namespace idroid::guestio {

// A guest path string into a kernel buffer (copyinstr).
inline bool guest_path(uint64_t p, char* out) { return guestmem::copyinstr(out, p, path::kMax); }

namespace {
constexpr size_t kStaging = 1 << 20;
inline uint8_t* staging_buf() {
  thread_local std::vector<uint8_t> buf(kStaging);
  return buf.data();
}
}  // namespace

// Reads up to len bytes from fd into the guest buffer at addr. Returns the
// bytes read, or -1 with errno set (EFAULT when the guest buffer is bad).
inline ssize_t guest_read(int fd, uint64_t addr, size_t len) {
  uint8_t* buf = staging_buf();
  size_t done = 0;
  while (done < len) {
    if (done > 0) {
      struct pollfd pfd{fd, POLLIN, 0};
      if (poll(&pfd, 1, 0) <= 0) break;
    }
    size_t want = len - done < kStaging ? len - done : kStaging;
    ssize_t r = read(fd, buf, want);
    if (r < 0) return done ? static_cast<ssize_t>(done) : -1;
    if (r == 0) break;
    if (!guestmem::copyout(addr + done, buf, static_cast<size_t>(r))) { errno = EFAULT; return -1; }
    done += static_cast<size_t>(r);
    if (static_cast<size_t>(r) < want) break;
  }
  return static_cast<ssize_t>(done);
}

inline ssize_t guest_pread(int fd, uint64_t addr, size_t len, off_t off) {
  uint8_t* buf = staging_buf();
  size_t done = 0;
  while (done < len) {
    if (done > 0) {
      struct pollfd pfd{fd, POLLIN, 0};
      if (poll(&pfd, 1, 0) <= 0) break;
    }
    size_t want = len - done < kStaging ? len - done : kStaging;
    ssize_t r = pread(fd, buf, want, off + static_cast<off_t>(done));
    if (r < 0) return done ? static_cast<ssize_t>(done) : -1;
    if (r == 0) break;
    if (!guestmem::copyout(addr + done, buf, static_cast<size_t>(r))) { errno = EFAULT; return -1; }
    done += static_cast<size_t>(r);
    if (static_cast<size_t>(r) < want) break;
  }
  return static_cast<ssize_t>(done);
}

inline ssize_t guest_write(int fd, uint64_t addr, size_t len) {
  uint8_t* buf = staging_buf();
  size_t done = 0;
  while (done < len) {
    size_t want = len - done < kStaging ? len - done : kStaging;
    if (!guestmem::copyin(buf, addr + done, want)) { errno = EFAULT; return -1; }
    ssize_t r = write(fd, buf, want);
    if (r < 0) return done ? static_cast<ssize_t>(done) : -1;
    if (r == 0) break;
    done += static_cast<size_t>(r);
    if (static_cast<size_t>(r) < want) break;
  }
  return static_cast<ssize_t>(done);
}

inline ssize_t guest_pwrite(int fd, uint64_t addr, size_t len, off_t off) {
  uint8_t* buf = staging_buf();
  size_t done = 0;
  while (done < len) {
    size_t want = len - done < kStaging ? len - done : kStaging;
    if (!guestmem::copyin(buf, addr + done, want)) { errno = EFAULT; return -1; }
    ssize_t r = pwrite(fd, buf, want, off + static_cast<off_t>(done));
    if (r < 0) return done ? static_cast<ssize_t>(done) : -1;
    if (r == 0) break;
    done += static_cast<size_t>(r);
    if (static_cast<size_t>(r) < want) break;
  }
  return static_cast<ssize_t>(done);
}

inline ssize_t guest_readv(int fd, uint64_t iov_addr, int cnt) {
  if (cnt < 0 || cnt > 1024) { errno = EINVAL; return -1; }
  std::vector<iovec> v(static_cast<size_t>(cnt));
  if (cnt > 0 && !guestmem::copyin(v.data(), iov_addr, static_cast<size_t>(cnt) * sizeof(iovec))) {
    errno = EFAULT; return -1;
  }
  size_t done = 0;
  for (int i = 0; i < cnt; ++i) {
    ssize_t r = guest_read(fd, reinterpret_cast<uint64_t>(v[i].iov_base), v[i].iov_len);
    if (r < 0) return errno == EFAULT ? -1 : (done ? static_cast<ssize_t>(done) : -1);
    done += static_cast<size_t>(r);
    if (static_cast<size_t>(r) < v[i].iov_len) break;
  }
  return static_cast<ssize_t>(done);
}

// Copies a guest string into a heap string. False when the address is
// bad or the string has no NUL within MAX_ARG_STRLEN (128 KiB). The first
// try is a stack buffer; a string that is only long (not bad) retries
// bigger.
inline bool copy_guest_string(uint64_t addr, char** out) {
  char tmp[4096];
  if (guestmem::copyinstr(tmp, addr, sizeof tmp)) {
    *out = strdup(tmp);
    return *out != nullptr;
  }
  std::vector<char> big(128 << 10);
  if (!guestmem::copyinstr(big.data(), addr, big.size())) return false;
  *out = strdup(big.data());
  return *out != nullptr;
}

// Copies a NULL-terminated guest string array (argv/envp) into the host
// heap, plus `extra` strings appended. The pointer array is read in one
// by one until NULL (capped: an array without a NULL must not loop
// forever), then each string by copyinstr. False (EFAULT) when the array
// or any string is not a readable guest address; on failure nothing is
// returned and anything allocated so far is freed.
inline bool copy_strings(uint64_t arr, char*** out, const char* const* extra = nullptr,
                         int nextra = 0) {
  constexpr size_t kMaxArgs = 4096;
  uint64_t ptrs[kMaxArgs];
  size_t n = 0;
  if (arr) {
    while (n < kMaxArgs) {
      uint64_t p;
      if (!guestmem::copyin(&p, arr + n * 8, 8)) return false;
      if (!p) break;
      ptrs[n++] = p;
    }
    if (n == kMaxArgs) return false;
  }
  char** r = static_cast<char**>(calloc(n + nextra + 1, sizeof(char*)));
  if (!r) return false;
  auto fail = [&]() {
    for (size_t j = 0; j < n + nextra; ++j) free(r[j]);
    free(r);
    return false;
  };
  for (size_t i = 0; i < n; ++i)
    if (!copy_guest_string(ptrs[i], &r[i])) return fail();
  for (int i = 0; i < nextra; ++i) {
    r[n + i] = strdup(extra[i]);
    if (!r[n + i]) return fail();
  }
  r[n + nextra] = nullptr;
  *out = r;
  return true;
}

// Positioned vectored writes (pwritev): each segment goes out with pwrite at the
// running offset, so a partial write advances where the next segment lands.
inline ssize_t guest_pwritev(int fd, uint64_t iov_addr, int cnt, off_t off) {
  if (cnt < 0 || cnt > 1024) { errno = EINVAL; return -1; }
  std::vector<iovec> v(static_cast<size_t>(cnt));
  if (cnt > 0 && !guestmem::copyin(v.data(), iov_addr, static_cast<size_t>(cnt) * sizeof(iovec))) {
    errno = EFAULT; return -1;
  }
  size_t done = 0;
  for (int i = 0; i < cnt; ++i) {
    ssize_t r = guest_pwrite(fd, reinterpret_cast<uint64_t>(v[i].iov_base), v[i].iov_len,
                             off + static_cast<off_t>(done));
    if (r < 0) return errno == EFAULT ? -1 : (done ? static_cast<ssize_t>(done) : -1);
    done += static_cast<size_t>(r);
    if (static_cast<size_t>(r) < v[i].iov_len) break;
  }
  return static_cast<ssize_t>(done);
}

inline ssize_t guest_writev(int fd, uint64_t iov_addr, int cnt) {
  if (cnt < 0 || cnt > 1024) { errno = EINVAL; return -1; }
  std::vector<iovec> v(static_cast<size_t>(cnt));
  if (cnt > 0 && !guestmem::copyin(v.data(), iov_addr, static_cast<size_t>(cnt) * sizeof(iovec))) {
    errno = EFAULT; return -1;
  }
  size_t done = 0;
  for (int i = 0; i < cnt; ++i) {
    ssize_t r = guest_write(fd, reinterpret_cast<uint64_t>(v[i].iov_base), v[i].iov_len);
    if (r < 0) return errno == EFAULT ? -1 : (done ? static_cast<ssize_t>(done) : -1);
    done += static_cast<size_t>(r);
    if (static_cast<size_t>(r) < v[i].iov_len) break;
  }
  return static_cast<ssize_t>(done);
}

}  // namespace idroid::guestio
