// SPDX-License-Identifier: GPL-3.0-or-later

// Kernel memory shared by every guest process: one memfd mapped by the first ikernel
// process before anything else and inherited by fork at the same address, so pointers
// into it are valid in every process. Holds the IPC tables, messages and the process
// table. Locks and futexes in it are process-shared.
#pragma once
#include <cstddef>
#include <cstdint>

#include <atomic>

namespace idroid::shm {

// Maps the arena (call once, in the first process).
void init();

// Allocation from the arena (zeroed). Thread- and process-safe.
void* alloc(size_t size);
// Like alloc, but returns nullptr instead of killing the process when the
// arena is exhausted (#18): a guest-sized allocation (a Mach OOL payload, a
// message body) must fail the send with MACH_SEND_NO_BUFFER, not kill the
// iOS. Callers that allocate a fixed, small, kernel-sized block keep using
// alloc (exhaustion there is a system failure, not a guest error).
void* try_alloc(size_t size);
void free(void* p);
// Takes one reference on a block (Mach OOL by reference, #9). free() drops one
// reference and only returns the block to a free list at zero, so a block
// mapped into a guest stays alive until the guest deallocates it.
void retain(void* p);
// Allocates a whole run of host pages (the Block is page-aligned) for Mach OOL
// by reference: the run can be duplicated into a guest address range with
// mremap, which needs a page-aligned source.
void* alloc_page_run(size_t size);
// Like alloc_page_run, but returns nullptr instead of killing the process
// when the arena is exhausted (#18).
void* try_alloc_page_run(size_t size);
// The Block (page-aligned for a page run) backing a user pointer from
// alloc_page_run, for mapping the run into a guest range.
void* block_base(void* p);
// The whole run size (page-aligned) of the block backing a user pointer from
// alloc_page_run.
uint64_t block_size(void* p);
// Zeroes [p, p+len) of arena memory, giving whole pages back to the system.
void zero(void* p, size_t len);
template <typename T>
T* make(size_t count = 1) { return static_cast<T*>(alloc(sizeof(T) * count)); }

// A futex lock that works across processes (shared, not private, futexes). The word
// holds the owner's thread id: if a process dies holding the lock (SIGKILL from launchd,
// a crash inside the kernel), a locker that has waited a while finds the owner gone and
// takes it. (Not Linux's robust futex list: Android's seccomp filter for app processes
// rejects set_robust_list.)
class Lock {
 public:
  void lock();
  void unlock();

  std::atomic<uint32_t> s_{0};
};

struct Hold {
  explicit Hold(Lock& l) : l_(l) { l_.lock(); }
  ~Hold() { l_.unlock(); }
  Hold(const Hold&) = delete;
  Hold& operator=(const Hold&) = delete;
  Lock& l_;
};

// Shared futex helpers.
void wake_all(std::atomic<uint32_t>* word);
// Wakes waiters on *word without modifying *word (for unlock-before-wake after incrementing under lock).
void futex_wake_one(std::atomic<uint32_t>* word);
void futex_wake_all(std::atomic<uint32_t>* word);
// Waits while *word == expect; timeout_ns < 0: forever. Returns false on timeout.
bool wait(std::atomic<uint32_t>* word, uint32_t expect, int64_t timeout_ns);

}  // namespace idroid::shm
