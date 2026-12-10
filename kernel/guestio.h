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
