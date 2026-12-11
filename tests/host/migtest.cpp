// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the MIG request hardening (brecha #19): mig::parse validates
// every descriptor against the end of the message, arg() never reads past the
// inline data parse() located, serve() rejects a message shorter than its
// routine's minimum with MIG_BAD_ARGUMENTS before dispatch, and the iokit
// Reader clamps its reads to the inline data. A routine with no input
// arguments sends a bare 24-byte header with no NDR record, and parse()
// tolerates that (data = end, data_len = 0, as upstream does) instead of
// rejecting it — so task_restartable_ranges_synchronize (8001), task_suspend
// (3407) and friends answer KERN_SUCCESS. Everything goes
// through the public mach_msg entry point to the host kobject port, so the
// reply is a real MIG reply read back from the guest buffer (RetCode at
// offset 32: header 24 + NDR 8). Links the real kernel/ipc.cpp +
// kernel/shm.cpp + kernel/mig.cpp; the rest of the kernel is stubs below.
// Runs under qemu-aarch64-static (ipc.cpp has an aarch64 asm in the timer
// path). A fault on an unmapped guest page would kill QEMU instead of
// reaching the handler, so every bad-address check here is a too-short
// message or a lying descriptor count — the range-checked paths, not the
// guarded-copy path (proven by guestmem_test, which runs natively).
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>

#include "guest_setup.h"
#include "../../kernel/commpage.h"
#include "../../kernel/gpu.h"
#include "../../kernel/guestmem.h"
#include "../../kernel/ipc.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

namespace idroid {
// Minimal stubs: the test only needs logf/fatal to link (fatal is never hit
// on a passing run), the log mask for ILOG, and the kernel pieces ipc.cpp /
// mig.cpp call that are not linked here.
uint32_t g_log_mask = 0;
char g_log_only[256] = {};
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  std::abort();
}
namespace commpage {
uint64_t g_timebase_numer = 1, g_timebase_denom = 1;
}  // namespace commpage
namespace vm {
// The deallocate/map_anon stubs mirror ipcmsgtest: the MIG routines the test
// exercises never allocate, but the symbols must link.
uint64_t g_dealloc_addr = 0, g_dealloc_size = 0;
int deallocate(uint64_t addr, uint64_t size) {
  g_dealloc_addr = addr;
  g_dealloc_size = size;
  return 0;
}
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  *addr = guest_test::alloc(size);
  return *addr ? 0 : 1;
}
int protect(uint64_t, uint64_t, int) { return 0; }
uint64_t allocate(uint64_t, uint64_t, uint64_t) { return 0; }
bool share_at(uint64_t, uint64_t, uint64_t) { return false; }
bool note_arena_mapping(uint64_t, uint64_t, void*) { return false; }
}  // namespace vm
namespace proc {
Cred& cred() {
  static Cred c{501, 501, 501, 501, 501, 501};
  return c;
}
bool cred_of_pid(int32_t, Cred* out) {
  if (out) *out = cred();
  return true;
}
int32_t host_pid_of(int32_t) { return -1; }
int task_suspend_resume(int, bool) { return 0; }
}  // namespace proc
namespace threads {
uint32_t semaphore_create(int32_t) { return 0; }
uint64_t semaphore_destroy(uint32_t) { return 0; }
}  // namespace threads
namespace memobj {
int make_entry(uint64_t*, uint64_t, uint32_t, uint32_t, uint32_t*) { return 4; }
int map_entry(uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int) { return 4; }
int remap(uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int*, int*) { return 4; }
int vm_copy(uint64_t, uint64_t, uint64_t) { return 4; }
int logical_prot(uint64_t, int) { return 0; }
void port_gone(uint64_t) {}
}  // namespace memobj
namespace iokit {
// The iokit routines (ids 2800-2899) are not exercised here; the stub only
// proves serve() links and that an unknown id falls through to MIG_BAD_ID.
bool serve(mig::Kobj, const mig::Request&, mig::ReplySpec&) { return false; }
}  // namespace iokit
namespace gpu {
void event_port_gone(uint64_t) {}
}  // namespace gpu
namespace iosurface {
// v0.3: ipc.cpp drops the surface when its port dies; the test never opens
// one, but the symbol must link.
void port_gone(uint32_t) {}
}  // namespace iosurface
// thread_suspend/resume/get_state live in signals.cpp; the test never calls
// those routines, but mig.cpp references them.
int thread_suspend_port(uint32_t) { return 46; }
int thread_resume_port(uint32_t) { return 46; }
int thread_get_state_port(uint32_t, uint32_t, uint32_t*, uint32_t*) { return 46; }
// set_ready_hook / mk_timer_arm spawn a watcher thread in the real kernel;
// the test never arms a hook or a timer, but the symbol must link.
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) {
  return -1;
}
}  // namespace idroid

using namespace idroid;

static int failures = 0;
static int checks = 0;
#define CHECK(cond, ...) do { \
  ++checks; \
  if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

// The MIG routine ids under test (kernel/gen/mig_names.inc).
static const uint32_t kHostInfo = 200;
static const uint32_t kHostPageSize = 202;
static const uint32_t kTaskSuspend = 3407;  // task_suspend: no input arguments
static const uint32_t kRestartableSync = 8001;  // task_restartable_ranges_synchronize: no input arguments
static const int32_t kMigBadArguments = -300;
static const int32_t kMigBadId = -303;

// Remote disposition MAKE_SEND (20), local disposition MAKE_SEND (20): the
// reply port holds only a receive right, and MAKE_SEND is the disposition
// that mints a send right from it, so the MIG reply can be delivered.
static const uint32_t kBits = (20u << 8) | 20u;
static const uint32_t kComplexBits = 0x80000000u | kBits;
static uint32_t g_reply = 0;  // a receive port the MIG reply comes back on

static const uint8_t kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};

// Builds a MIG request (header + optional descriptors + NDR + inline data)
// in guest memory and returns its guest address. The buffer is 4096 bytes:
// mach_msg receives the reply into the same buffer, overwriting the request.
static uint64_t guest_mig(uint32_t id, const std::vector<uint8_t>& body,
                          const std::vector<uint8_t>& descs = {}, uint32_t count = 0) {
  std::vector<uint8_t> b;
  b.resize(24);
  uint32_t bits = descs.empty() ? kBits : kComplexBits;
  uint32_t size = 24 + (descs.empty() ? 0 : 4 + static_cast<uint32_t>(descs.size())) +
                  static_cast<uint32_t>(body.size());
  memcpy(b.data(), &bits, 4);
  memcpy(b.data() + 4, &size, 4);
  uint32_t remote = ipc::kHostName;
  memcpy(b.data() + 12, &remote, 4);
  memcpy(b.data() + 16, &g_reply, 4);
  memcpy(b.data() + 20, &id, 4);
  if (!descs.empty()) {
    b.resize(24 + 4);
    memcpy(b.data() + 24, &count, 4);
    b.insert(b.end(), descs.begin(), descs.end());
  }
  b.insert(b.end(), body.begin(), body.end());
  uint64_t g = guest_test::alloc(4096);
  guest_test::put(g, b.data(), b.size());
  return g;
}

// Sends a MIG request built by guest_mig and returns mach_msg's code. On
// success the reply is in the guest buffer; retcode() reads its RetCode.
// bits is the message's msgh_bits (kBits, or kComplexBits for a COMPLEX
// message): mach_msg builds the Request from it, so parse() sees the same
// COMPLEX flag the header carries.
static uint64_t mig_call(uint64_t g_buf, uint32_t size, uint32_t bits, uint32_t id) {
  trap::Ctx c{};
  ipc::MsgArgs a{};
  a.options = 3;  // MACH_SEND_MSG | MACH_RCV_MSG
  a.bits = bits;
  a.send_size = size;
  a.remote = ipc::kHostName;
  a.local = g_reply;
  // The real trap reads the id from the message header (offset 20); the
  // test passes the same id guest_mig wrote there.
  a.id = id;
  a.buf = g_buf;
  a.rcv_size = 4096;
  a.rcv_name = g_reply;
  return ipc::mach_msg(c, a);
}
static int32_t retcode(uint64_t g_buf) {
  uint8_t hdr[40] = {};
  guest_test::get(hdr, g_buf, 40);
  int32_t rc = 0;
  memcpy(&rc, hdr + 32, 4);
  return rc;
}
static uint64_t reply_u64(uint64_t g_buf, uint32_t off) {
  uint8_t b[8] = {};
  guest_test::get(b, g_buf + off, 8);
  uint64_t v = 0;
  memcpy(&v, b, 8);
  return v;
}
// Inline data for a host_info request: NDR + flavor + count.
static std::vector<uint8_t> host_info_body(int32_t flavor, uint32_t cnt) {
  std::vector<uint8_t> b(kNdr, kNdr + 8);
  b.resize(16);
  memcpy(b.data() + 8, &flavor, 4);
  memcpy(b.data() + 12, &cnt, 4);
  return b;
}

int main() {
  if (!guest_test::init()) {
    std::printf("guest setup failed\n");
    return 1;
  }
  shm::init();
  ipc::init(1);
  g_reply = ipc::port_allocate(1);  // MACH_PORT_RIGHT_RECEIVE
  CHECK(g_reply != 0, "port_allocate should return a name");

  // 1. A valid host_page_size (id 202, no args): RetCode 0, page size 16384.
  {
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    uint64_t g = guest_mig(kHostPageSize, body);
    uint64_t r = mig_call(g, 32, kBits, kHostPageSize);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "host_page_size should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == 0, "host_page_size RetCode should be 0, got %d", retcode(g));
    CHECK(reply_u64(g, 36) == 16384, "host_page_size should be 16384, got %llu",
          (unsigned long long)reply_u64(g, 36));
  }
  // 2. A valid host_info (id 200, flavor 1 HOST_BASIC_INFO, cnt 12):
  // RetCode 0 and 12 int32s back.
  {
    uint64_t g = guest_mig(kHostInfo, host_info_body(1, 12));
    uint64_t r = mig_call(g, 40, kBits, kHostInfo);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "host_info should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == 0, "host_info RetCode should be 0, got %d", retcode(g));
    uint8_t cntb[4] = {};
    guest_test::get(cntb, g + 36, 4);
    uint32_t cnt = 0;
    memcpy(&cnt, cntb, 4);
    CHECK(cnt == 12, "host_info count should be 12, got %u", cnt);
  }
  // 3. host_info with only 2 bytes of inline data (needs 8): the old arg()
  // would have read 6 bytes past the message; now it is MIG_BAD_ARGUMENTS.
  {
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    body.resize(10);  // NDR + 2 bytes of inline data
    body[8] = 1;
    body[9] = 0;
    uint64_t g = guest_mig(kHostInfo, body);
    uint64_t r = mig_call(g, 34, kBits, kHostInfo);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "short host_info should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == kMigBadArguments,
          "short host_info RetCode should be MIG_BAD_ARGUMENTS (%d), got %d",
          kMigBadArguments, retcode(g));
  }
  // 4. host_info with no inline data at all (NDR only): same, MIG_BAD_ARGUMENTS.
  {
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    uint64_t g = guest_mig(kHostInfo, body);
    uint64_t r = mig_call(g, 32, kBits, kHostInfo);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "host_info with no inline data should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == kMigBadArguments,
          "host_info with no inline data should be MIG_BAD_ARGUMENTS, got %d", retcode(g));
  }
  // 5. A message with no NDR record at all (header only, size 24) for a
  // routine with no input arguments: parse() tolerates the missing NDR
  // (upstream does the same), so host_page_size answers KERN_SUCCESS with
  // the page size instead of MIG_BAD_ARGUMENTS. This is the launchd-abort
  // fix: task_restartable_ranges_synchronize (8001) sends exactly this.
  {
    uint64_t g = guest_mig(kHostPageSize, {});
    uint64_t r = mig_call(g, 24, kBits, kHostPageSize);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "header-only message should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == 0,
          "header-only host_page_size should be KERN_SUCCESS, got %d", retcode(g));
    CHECK(reply_u64(g, 36) == 16384, "header-only host_page_size should be 16384, got %llu",
          (unsigned long long)reply_u64(g, 36));
  }
  // 6. A COMPLEX message whose descriptor count lies (says 5, room for 1):
  // the old parse() read p[11] past the end; now it is MIG_BAD_ARGUMENTS.
  {
    std::vector<uint8_t> d(12, 0);  // one port descriptor, type 0
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    uint64_t g = guest_mig(kHostPageSize, body, d, 5);
    uint64_t r = mig_call(g, 24 + 4 + 12 + 8, kComplexBits, kHostPageSize);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "lying descriptor count should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == kMigBadArguments,
          "lying descriptor count should be MIG_BAD_ARGUMENTS, got %d", retcode(g));
  }
  // 7. An unknown routine id: MIG_BAD_ID, not a crash and not success.
  {
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    uint64_t g = guest_mig(9999, body);
    uint64_t r = mig_call(g, 32, kBits, 9999);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "unknown id should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == kMigBadId, "unknown id RetCode should be MIG_BAD_ID (%d), got %d",
          kMigBadId, retcode(g));
  }
  // 8. Regression (launchd abort 2026-12-10 21:09): a bare 24-byte header for
  // task_restartable_ranges_synchronize (8001) — no NDR, no inline data —
  // must answer KERN_SUCCESS, not MIG_BAD_ARGUMENTS.
  {
    uint64_t g = guest_mig(kRestartableSync, {});
    uint64_t r = mig_call(g, 24, kBits, kRestartableSync);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "bare 8001 should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == 0, "bare 8001 RetCode should be KERN_SUCCESS, got %d", retcode(g));
  }
  // 9. Same for task_suspend (3407), another no-argument routine whose bare
  // header used to trip the same parse() check.
  {
    uint64_t g = guest_mig(kTaskSuspend, {});
    uint64_t r = mig_call(g, 24, kBits, kTaskSuspend);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "bare 3407 should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == 0, "bare 3407 RetCode should be KERN_SUCCESS, got %d", retcode(g));
  }
  // 10. A no-argument routine WITH its NDR record still works (the normal
  // form, covered again here explicitly): host_page_size with NDR.
  {
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    uint64_t g = guest_mig(kHostPageSize, body);
    uint64_t r = mig_call(g, 32, kBits, kHostPageSize);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "host_page_size with NDR should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == 0, "host_page_size with NDR RetCode should be 0, got %d", retcode(g));
    CHECK(reply_u64(g, 36) == 16384, "host_page_size with NDR should be 16384, got %llu",
          (unsigned long long)reply_u64(g, 36));
  }

  std::printf("migtest: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
