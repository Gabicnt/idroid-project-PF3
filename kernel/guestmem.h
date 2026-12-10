// SPDX-License-Identifier: GPL-3.0-or-later

// Safe copies between the guest and the kernel (brecha #17): the only
// sanctioned way to touch guest memory. The rule is absolute — the kernel
// never dereferences a guest pointer directly; every crossing goes through
// copyin (guest -> kernel), copyout (kernel -> guest) or copyinstr (guest
// string -> kernel).
//
// Two layers, like Linux (access_ok + copy_from_user) and gVisor (usermem +
// safecopy):
//   1. Range check: range_in_guest(addr, len) — bounds plus overflow-proof
//      arithmetic. A range outside the guest is EFAULT without touching it.
//   2. Guarded copy: the memcpy runs with a per-thread flag armed; a
//      SIGSEGV/SIGBUS on a guest address inside it longjmps back here and
//      the copy returns false (EFAULT) instead of killing the process.
//      The guard is armed only around the memcpy itself — never around lock
//      acquisition or anything else — so a longjmp never skips an unlock.
//      A fault on a host address inside a copy is still a host bug and
//      dies, as before.
//
// The guard is the probe: there is no pagetable walk to consult (the
// ikernel maps guest pages with host mmap over a PROT_NONE reservation), so
// the copy itself tests whether the page is there — the xv6 either_copyin
// idea, with the signal net in place of the pagetable walk. copyinstr is
// the exception: its length is unknown up front, so it copies page by page
// (checking each chunk's range first) and stops at the NUL; a chunk that
// faults partway falls back to a byte-by-byte walk, so a NUL before the
// first unmapped byte still counts.
#pragma once

#include <csetjmp>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "vm.h"

namespace idroid::guestmem {

namespace detail {
// Per-thread guarded-copy state. thread_local: a fault is delivered to the
// faulting thread, and the handler runs on that same thread.
struct Guard {
  sigjmp_buf jb{};
  bool armed = false;
};
inline thread_local Guard g_guard;

// The bare memcpy under the guard. Returns false when the copy faulted on a
// guest address (the handler longjmped back here). Never nested: a nested
// call is a bug in the caller, and failing it with EFAULT is safer than
// clobbering the outer jump buffer.
inline bool copy_guarded(void* dst, const void* src, size_t len) {
  Guard& g = g_guard;
  if (g.armed) return false;
  g.armed = true;
  if (sigsetjmp(g.jb, 1) == 0) {
    memcpy(dst, src, len);
    g.armed = false;
    return true;
  }
  g.armed = false;
  return false;
}
}  // namespace detail

// Copies len bytes from the guest at addr into dst (kernel memory). False
// (EFAULT) when the range is outside the guest or a page in it is unmapped.
// All or nothing: on failure dst holds whatever was copied before the fault
// (a scratch buffer — the caller discards it).
inline bool copyin(void* dst, uint64_t addr, size_t len) {
  if (!vm::range_in_guest(addr, len)) return false;
  return detail::copy_guarded(dst, reinterpret_cast<const void*>(addr), len);
}

// Copies len bytes from src (kernel memory) to the guest at addr. False
// (EFAULT) when the range is outside the guest or a page in it is unmapped
// or not writable.
inline bool copyout(uint64_t addr, const void* src, size_t len) {
  if (!vm::range_in_guest(addr, len)) return false;
  return detail::copy_guarded(reinterpret_cast<void*>(addr), src, len);
}

// Copies a NUL-terminated string from the guest, at most maxlen bytes
// including the NUL. False when there is no NUL within maxlen or the range
// faults. dst is always NUL-terminated. The length is unknown up front, so
// the range is checked chunk by chunk (a short string near the top of the
// guest range must not fail just because addr + maxlen runs past it).
inline bool copyinstr(char* dst, uint64_t addr, size_t maxlen) {
  if (maxlen == 0) return false;
  size_t done = 0;
  while (done < maxlen) {
    uint64_t chunk_addr = addr + done;
    size_t page_left = vm::kPage - (chunk_addr & (vm::kPage - 1));
    size_t chunk = maxlen - done < page_left ? maxlen - done : page_left;
    if (!vm::range_in_guest(chunk_addr, chunk)) {
      dst[done] = '\0';
      return false;
    }
    if (detail::copy_guarded(dst + done, reinterpret_cast<const void*>(chunk_addr), chunk)) {
      if (memchr(dst + done, '\0', chunk)) return true;
      done += chunk;
      continue;
    }
    // The page is only partly there (or not at all): walk it byte by byte
    // under the guard, so a NUL before the first unmapped byte still counts.
    for (size_t i = 0; i < chunk; ++i) {
      char b = 0;
      if (!detail::copy_guarded(&b, reinterpret_cast<const void*>(chunk_addr + i), 1)) {
        dst[done] = '\0';
        return false;
      }
      dst[done + i] = b;
      if (b == '\0') return true;
    }
    done += chunk;
  }
  dst[maxlen - 1] = '\0';
  return false;
}

template <typename T>
bool copyin(T* dst, uint64_t addr) {
  return copyin(static_cast<void*>(dst), addr, sizeof(T));
}
template <typename T>
bool copyout(uint64_t addr, const T& src) {
  return copyout(addr, static_cast<const void*>(&src), sizeof(T));
}

// Zeroes n guest bytes through copyout, in 4 KiB pieces. False (EFAULT)
// when the range is outside the guest or unmapped.
inline bool guest_zero(uint64_t addr, uint64_t n) {
  static const uint8_t kZeros[4096] = {};
  while (n > 0) {
    uint64_t chunk = n < sizeof kZeros ? n : sizeof kZeros;
    if (!copyout(addr, kZeros, static_cast<size_t>(chunk))) return false;
    addr += chunk;
    n -= chunk;
  }
  return true;
}

// Called from the SIGSEGV/SIGBUS handler: if the faulting address is a
// guest address and this thread is inside a guarded copy, longjmps back to
// that copy (which returns false). Otherwise returns and the caller handles
// the fault as before (host bug or guest crash). Never returns after
// handling — it longjmps.
inline void guarded_copy_fault(uint64_t fault_addr) {
  detail::Guard& g = detail::g_guard;
  if (!g.armed) return;
  if (!vm::in_guest(fault_addr)) return;
  siglongjmp(g.jb, 1);
}

}  // namespace idroid::guestmem
