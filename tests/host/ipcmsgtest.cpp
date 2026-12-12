// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the Mach IPC copyin hardening (brecha #18): copyin_msg
// validates every descriptor against the end of the message, validates OOL
// addresses and sizes against the guest range with caps, and fails the send
// with MACH_SEND_NO_BUFFER when the arena is exhausted instead of killing
// the iOS. A kernel-built message is the exception: kernel_send passes
// from_host, so an OOL descriptor pointing at kernel memory (a MIG/IOKit
// reply) copies from the host instead of failing the #18 range check —
// before that fix every mach_vm_read reply failed on the device with
// MACH_SEND_INVALID_DATA (2026-12-11 boot). Everything goes through the
// public mach_msg entry point (Msg and copyin_msg are internal to ipc.cpp); a valid send is checked end to
// end with receive_into. Links the real kernel/ipc.cpp + kernel/shm.cpp;
// the rest of the kernel is stubs below. Runs under qemu-aarch64-static
// (ipc.cpp has an aarch64 asm in the timer path), so a fault on an unmapped
// guest page would kill QEMU instead of reaching the handler — every
// bad-address check below uses an address outside the guest range, which
// fails the range check before any access and needs no signal. The
// guarded-copy path itself is proven by guestmem_test, which runs natively.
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
// on a passing run), the log mask for ILOG, and the kernel pieces ipc.cpp
// calls that are not linked here.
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
// The deallocate stub records the call instead of unmapping: the test
// checks that an OOL descriptor with dealloc=1 hands its range back.
uint64_t g_dealloc_addr = 0, g_dealloc_size = 0;
int deallocate(uint64_t addr, uint64_t size) {
  g_dealloc_addr = addr;
  g_dealloc_size = size;
  return 0;
}
// The receive path maps a fresh guest range for each OOL payload it hands
// out; hand it a real guest range from the test's bump allocator so the
// copy lands somewhere readable.
int map_anon(uint64_t* addr, uint64_t size, uint64_t, uint32_t, int) {
  *addr = guest_test::alloc(size);
  return *addr ? 0 : 1;
}
uint64_t allocate(uint64_t, uint64_t, uint64_t) { return 0; }
bool share_at(uint64_t, uint64_t, uint64_t) { return false; }
bool note_arena_mapping(uint64_t, uint64_t, void*) { return false; }
int protect(uint64_t, uint64_t, int) { return 0; }
}  // namespace vm
namespace proc {
int task_suspend_resume(int, bool) { return 0; }
int32_t host_pid_of(int32_t) { return -1; }
bool cred_of_pid(int32_t, Cred* out) {
  if (out) *out = cred();
  return true;
}
Cred& cred() {
  static Cred c{501, 501, 501, 501, 501, 501};
  return c;
}
}  // namespace proc
namespace mig {
// (The real parse()/serve() come from kernel/mig.cpp now.)
}  // namespace mig
namespace gpu {
void event_port_gone(uint64_t) {}
}  // namespace gpu
namespace memobj {
void port_gone(uint64_t) {}
int make_entry(uint64_t*, uint64_t, uint32_t, uint32_t, uint32_t*) { return 4; }
int vm_copy(uint64_t, uint64_t, uint64_t) { return 4; }
int logical_prot(uint64_t, int) { return 0; }
int map_entry(uint64_t, uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int) { return 4; }
int remap(uint64_t*, uint64_t, uint64_t, uint32_t, uint64_t, bool, int*, int*) { return 4; }
}  // namespace memobj
namespace iosurface {
// v0.3: ipc.cpp drops the surface when its port dies; the test never opens
// one, but the symbol must link.
void port_gone(uint32_t) {}
}  // namespace iosurface
namespace iokit {
// mig.cpp routes IOKit routines here; the test never sends one.
bool serve(mig::Kobj, const mig::Request&, mig::ReplySpec&) { return false; }
}  // namespace iokit
// mig.cpp resumes/suspends threads by port; the test never suspends one.
int thread_resume_port(uint32_t) { return 0; }
int thread_suspend_port(uint32_t) { return 0; }
int thread_get_state_port(uint32_t, uint32_t, uint32_t*, uint32_t*) { return 0; }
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

static const uint32_t kComplex = 0x80000000u;
// Remote disposition MAKE_SEND (20): the test port holds only a receive
// right, and MAKE_SEND is the disposition that mints a send right from it.
// (A bare COMPLEX leaves the disposition 0, which the port copyin refuses
// with INVALID_DEST before copyin_msg ever runs.)
static const uint32_t kBits = kComplex | 20u;
static uint32_t g_dest = 0;  // a receive port to send every test message to

// Builds a guest-side message (header + count + descriptors + body) and
// returns its guest address. The header's remote/id fields are filled in
// for the send; copyin_msg itself only reads from buf+24 on.
static uint64_t guest_msg(uint32_t count, const std::vector<uint8_t>& descs,
                          const std::vector<uint8_t>& body, uint32_t id = 1) {
  std::vector<uint8_t> b(24 + 4 + descs.size() + body.size(), 0);
  uint32_t bits = kBits, size = static_cast<uint32_t>(b.size());
  memcpy(b.data(), &bits, 4);
  memcpy(b.data() + 4, &size, 4);
  memcpy(b.data() + 12, &g_dest, 4);
  memcpy(b.data() + 20, &id, 4);
  memcpy(b.data() + 24, &count, 4);
  memcpy(b.data() + 28, descs.data(), descs.size());
  memcpy(b.data() + 28 + descs.size(), body.data(), body.size());
  uint64_t g = guest_test::alloc(b.size());
  guest_test::put(g, b.data(), b.size());
  return g;
}
// A port descriptor: name at 0, disposition at 10, type at 11 (12 bytes).
static std::vector<uint8_t> port_desc(uint32_t name, uint8_t disp) {
  std::vector<uint8_t> d(12, 0);
  memcpy(d.data(), &name, 4);
  d[10] = disp;
  d[11] = 0;
  return d;
}
// An OOL / OOL-ports descriptor: addr at 0, dealloc at 8, copy at 9,
// disposition at 10, type at 11, size/count at 12 (16 bytes).
static std::vector<uint8_t> ool_desc(uint64_t addr, uint32_t sz, uint8_t type,
                                     uint8_t dealloc = 0) {
  std::vector<uint8_t> d(16, 0);
  memcpy(d.data(), &addr, 8);
  d[8] = dealloc;
  d[10] = 17;  // MOVE_SEND, only read for OOL-ports
  d[11] = type;
  memcpy(d.data() + 12, &sz, 4);
  return d;
}
static std::vector<uint8_t> append(std::vector<uint8_t> a, const std::vector<uint8_t>& b) {
  a.insert(a.end(), b.begin(), b.end());
  return a;
}
// Sends a message built by guest_msg (or a raw guest buffer) and returns
// mach_msg's code. size is the message size in bytes.
static uint64_t send_msg(uint64_t g_buf, uint32_t size, uint32_t id = 1) {
  trap::Ctx c{};
  ipc::MsgArgs a{};
  a.options = 1;  // MACH_SEND_MSG
  a.bits = kBits;
  a.send_size = size;
  a.remote = g_dest;
  a.local = 0;
  a.id = id;
  a.buf = g_buf;
  return ipc::mach_msg(c, a);
}

int main() {
  if (!guest_test::init()) {
    std::printf("guest setup failed\n");
    return 1;
  }
  shm::init();
  ipc::init(1);
  g_dest = ipc::port_allocate(1);  // MACH_PORT_RIGHT_RECEIVE
  CHECK(g_dest != 0, "port_allocate should return a name");

  // 1. mach_msg entry: a send size below the header, over the cap, and a
  // buffer outside the guest range are all INVALID_DATA before any port
  // lookup runs.
  {
    trap::Ctx c{};
    ipc::MsgArgs a{};
    a.options = 1;
    a.bits = kBits;
    a.remote = g_dest;
    a.send_size = 10;
    a.buf = guest_test::alloc(64);
    CHECK(ipc::mach_msg(c, a) == ipc::MACH_SEND_INVALID_DATA,
          "send_size < 24 should be INVALID_DATA");
    a.send_size = (17u << 20);
    CHECK(ipc::mach_msg(c, a) == ipc::MACH_SEND_INVALID_DATA,
          "send_size > 16 MiB should be INVALID_DATA");
    a.send_size = 64;
    a.buf = 0x1000;
    CHECK(ipc::mach_msg(c, a) == ipc::MACH_SEND_INVALID_DATA,
          "buffer outside the guest range should be INVALID_DATA");
  }
  // 2. COMPLEX with no room for the descriptor count (size 24).
  {
    uint64_t g = guest_msg(0, {}, {});
    // Truncate the message to the header by sending size 24.
    CHECK(send_msg(g, 24) == ipc::MACH_SEND_INVALID_DATA,
          "truncated count should be INVALID_DATA");
  }
  // 3. The count lies: 2 descriptors, room for 1.
  {
    uint64_t g = guest_msg(2, port_desc(0, 17), {});
    CHECK(send_msg(g, 24 + 4 + 12) == ipc::MACH_SEND_INVALID_DATA,
          "truncated descriptor should be INVALID_DATA");
  }
  // 4. Unknown descriptor type.
  {
    std::vector<uint8_t> d(12, 0);
    d[11] = 9;
    uint64_t g = guest_msg(1, d, {});
    CHECK(send_msg(g, 24 + 4 + 12) == ipc::MACH_SEND_INVALID_DATA,
          "unknown descriptor type should be INVALID_DATA");
  }
  // 5. Descriptor count over the cap.
  {
    uint64_t g = guest_msg(2000, {}, {});
    CHECK(send_msg(g, 24 + 4) == ipc::MACH_SEND_INVALID_DATA,
          "count > 1024 should be INVALID_DATA");
  }
  // 6. OOL address below the guest range.
  {
    uint64_t g = guest_msg(1, ool_desc(0x1000, 16, 1), {});
    CHECK(send_msg(g, 24 + 4 + 16) == ipc::MACH_SEND_INVALID_DATA,
          "OOL address below the guest range should be INVALID_DATA");
  }
  // 7. OOL address pointing at host memory: the old code memcpy'd it into
  // the message (a host leak to another guest process). Now it is refused.
  {
    static uint64_t host_secret = 0x1122334455667788ull;
    uint64_t g = guest_msg(1, ool_desc(reinterpret_cast<uint64_t>(&host_secret), 8, 1), {});
    CHECK(send_msg(g, 24 + 4 + 16) == ipc::MACH_SEND_INVALID_DATA,
          "OOL address in host memory should be INVALID_DATA");
  }
  // 8. OOL size over the per-descriptor cap.
  {
    uint64_t g_ool = guest_test::alloc(16);
    uint64_t g = guest_msg(1, ool_desc(g_ool, (17u << 20), 1), {});
    CHECK(send_msg(g, 24 + 4 + 16) == ipc::MACH_SEND_INVALID_DATA,
          "OOL size > 16 MiB should be INVALID_DATA");
  }
  // 9. OOL-ports count over the cap.
  {
    uint64_t g_ool = guest_test::alloc(16);
    uint64_t g = guest_msg(1, ool_desc(g_ool, 2000, 2), {});
    CHECK(send_msg(g, 24 + 4 + 16) == ipc::MACH_SEND_INVALID_DATA,
          "OOL-ports count > 1024 should be INVALID_DATA");
  }
  // 10. OOL-ports array outside the guest range.
  {
    uint64_t g = guest_msg(1, ool_desc(0x1000, 2, 2), {});
    CHECK(send_msg(g, 24 + 4 + 16) == ipc::MACH_SEND_INVALID_DATA,
          "OOL-ports array outside the guest range should be INVALID_DATA");
  }
  // 11. A valid message: one null port, one small OOL, one OOL-ports with
  // null names, and an inline body. It queues, and receive_into brings
  // the payload back intact.
  {
    const char* ool_data = "hello ool";
    uint64_t g_ool = guest_test::alloc(16);
    guest_test::put(g_ool, ool_data, 10);
    uint32_t names[2] = {0, 0};
    uint64_t g_names = guest_test::alloc(8);
    guest_test::put(g_names, names, 8);
    auto descs = append(port_desc(0, 17), ool_desc(g_ool, 10, 1));
    descs = append(descs, ool_desc(g_names, 2, 2));
    std::vector<uint8_t> body = {'b', 'o', 'd', 'y', '!'};
    uint32_t size = 24 + 4 + static_cast<uint32_t>(descs.size()) + 5;
    uint64_t g = guest_msg(3, descs, body, 42);
    uint64_t r = send_msg(g, size, 42);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "valid message should send, got %#llx",
          (unsigned long long)r);
    uint32_t qsize = 0;
    CHECK(ipc::peek(g_dest, &qsize, nullptr), "peek should see the queued message");
    CHECK(qsize == size, "queued message size should be %u, got %u", size, qsize);
    uint64_t g_rcv = guest_test::alloc(4096);
    uint32_t out_size = 0;
    r = ipc::receive_into(g_dest, 2 /* MACH_RCV_MSG */, g_rcv, 4096, &out_size);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "receive_into should succeed, got %#llx",
          (unsigned long long)r);
    CHECK(out_size == size, "received size should be %u, got %u", size, out_size);
    uint8_t rcv[4096] = {};
    if (r != ipc::MACH_MSG_SUCCESS || out_size != size) return 1;
    guest_test::get(rcv, g_rcv, out_size);
    CHECK(memcmp(rcv + size - 5, "body!", 5) == 0, "received inline body should be 'body!'");
    // The OOL descriptor is the second one (after the 12-byte port desc).
    uint64_t r_ool_addr = 0;
    uint32_t r_ool_size = 0;
    memcpy(&r_ool_addr, rcv + 28 + 12, 8);
    memcpy(&r_ool_size, rcv + 28 + 12 + 12, 4);
    CHECK(rcv[28 + 12 + 11] == 1, "received descriptor should be OOL");
    CHECK(r_ool_size == 10, "received OOL size should be 10, got %u", r_ool_size);
    char back[10] = {};
    guest_test::get(back, r_ool_addr, 10);
    CHECK(memcmp(back, ool_data, 10) == 0, "received OOL payload should round-trip");
  }
  // 12. A large OOL sends fine, and dealloc=1 hands the guest range back.
  {
    uint64_t g_big = guest_test::alloc(8192);
    std::vector<uint8_t> pattern(8192, 0x5a);
    guest_test::put(g_big, pattern.data(), 8192);
    uint32_t size = 24 + 4 + 16;
    uint64_t g = guest_msg(1, ool_desc(g_big, 8192, 1, 1), {});
    vm::g_dealloc_addr = vm::g_dealloc_size = 0;
    uint64_t r = send_msg(g, size, 7);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "large OOL message should send, got %#llx",
          (unsigned long long)r);
    CHECK(vm::g_dealloc_addr == g_big && vm::g_dealloc_size == 8192,
          "OOL dealloc should hand the guest range back (got %#llx/%llu)",
          (unsigned long long)vm::g_dealloc_addr, (unsigned long long)vm::g_dealloc_size);
    // Drain it so the port is empty for the next test.
    uint64_t g_rcv = guest_test::alloc(4096);
    uint32_t out_size = 0;
    r = ipc::receive_into(g_dest, 2, g_rcv, 4096, &out_size);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "draining the large OOL should succeed");
    uint8_t rcv[4096] = {};
    if (r != ipc::MACH_MSG_SUCCESS) return 1;
    guest_test::get(rcv, g_rcv, out_size);
    uint64_t r_ool_addr = 0;
    memcpy(&r_ool_addr, rcv + 28, 8);
    char back[8192] = {};
    guest_test::get(back, r_ool_addr, 8192);
    CHECK(memcmp(back, pattern.data(), 8192) == 0, "large OOL payload should round-trip");
  }
  // 13. A kernel-built message (kernel_send) with an OOL descriptor pointing
  // at HOST memory: this is what a MIG/IOKit reply looks like (Reply::spec
  // writes a host pointer into the descriptor). Before the 2026-12-11 fix
  // it failed with MACH_SEND_INVALID_DATA — the #18 range check refused
  // every host address — so every mach_vm_read (4804) reply failed on the
  // device. kernel_send copies the payload from host memory; the receiver
  // gets it back intact.
  {
    static const char kHostOol[] = "kernel ool";
    // Header (24) + count (4) + OOL descriptor (16), no inline body.
    std::vector<uint8_t> m(24 + 4 + 16, 0);
    uint32_t bits = kComplex | 20u, size = static_cast<uint32_t>(m.size());
    memcpy(m.data(), &bits, 4);
    memcpy(m.data() + 4, &size, 4);
    uint32_t id = 99;
    memcpy(m.data() + 20, &id, 4);
    uint32_t one = 1;
    memcpy(m.data() + 24, &one, 4);
    uint64_t addr = reinterpret_cast<uint64_t>(kHostOol);
    memcpy(m.data() + 28, &addr, 8);
    m[28 + 9] = 0;   // physical copy
    m[28 + 11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
    uint32_t sz = 10;
    memcpy(m.data() + 28 + 12, &sz, 4);
    uint64_t r = ipc::kernel_send(g_dest, 20, m.data(), size);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "kernel_send with a host OOL should succeed, got %#llx",
          (unsigned long long)r);
    uint64_t g_rcv = guest_test::alloc(4096);
    uint32_t out_size = 0;
    r = ipc::receive_into(g_dest, 2, g_rcv, 4096, &out_size);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "receiving the kernel OOL message should succeed, got %#llx",
          (unsigned long long)r);
    CHECK(out_size == size, "received kernel message size should be %u, got %u", size, out_size);
    uint8_t rcv[4096] = {};
    if (r != ipc::MACH_MSG_SUCCESS || out_size != size) return 1;
    guest_test::get(rcv, g_rcv, out_size);
    uint64_t r_ool_addr = 0;
    uint32_t r_ool_size = 0;
    memcpy(&r_ool_addr, rcv + 28, 8);
    memcpy(&r_ool_size, rcv + 28 + 12, 4);
    CHECK(rcv[28 + 11] == 1, "received descriptor should be OOL");
    CHECK(r_ool_size == 10, "received OOL size should be 10, got %u", r_ool_size);
    char back[10] = {};
    guest_test::get(back, r_ool_addr, 10);
    CHECK(memcmp(back, kHostOol, 10) == 0, "kernel OOL payload should round-trip");
  }
  // 14. Same for OOL-ports: the port-name array of a kernel-built message
  // lives in host memory too (Reply::ool_ports).
  {
    static uint32_t kHostNames[2] = {0, 0};
    std::vector<uint8_t> m(24 + 4 + 16, 0);
    uint32_t bits = kComplex | 20u, size = static_cast<uint32_t>(m.size());
    memcpy(m.data(), &bits, 4);
    memcpy(m.data() + 4, &size, 4);
    uint32_t id = 98;
    memcpy(m.data() + 20, &id, 4);
    uint32_t one = 1;
    memcpy(m.data() + 24, &one, 4);
    uint64_t addr = reinterpret_cast<uint64_t>(kHostNames);
    memcpy(m.data() + 28, &addr, 8);
    m[28 + 10] = 17;  // MOVE_SEND, only read for OOL-ports
    m[28 + 11] = 2;   // MACH_MSG_OOL_PORTS_DESCRIPTOR
    uint32_t cnt = 2;
    memcpy(m.data() + 28 + 12, &cnt, 4);
    uint64_t r = ipc::kernel_send(g_dest, 20, m.data(), size);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "kernel_send with host OOL-ports should succeed, got %#llx",
          (unsigned long long)r);
    uint64_t g_rcv = guest_test::alloc(4096);
    uint32_t out_size = 0;
    r = ipc::receive_into(g_dest, 2, g_rcv, 4096, &out_size);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "receiving the kernel OOL-ports message should succeed, got %#llx",
          (unsigned long long)r);
    CHECK(out_size == size, "received kernel message size should be %u, got %u", size, out_size);
  }
  // 15. A kernel OOL descriptor with dealloc=1 must not deallocate: the
  // memory is the kernel's own, never a guest range to hand back. (A guest
  // OOL with dealloc=1 still hands its range back — test 12.)
  {
    static const char kHostOol2[] = "dealloc?";
    std::vector<uint8_t> m(24 + 4 + 16, 0);
    uint32_t bits = kComplex | 20u, size = static_cast<uint32_t>(m.size());
    memcpy(m.data(), &bits, 4);
    memcpy(m.data() + 4, &size, 4);
    uint32_t id = 97;
    memcpy(m.data() + 20, &id, 4);
    uint32_t one = 1;
    memcpy(m.data() + 24, &one, 4);
    uint64_t addr = reinterpret_cast<uint64_t>(kHostOol2);
    memcpy(m.data() + 28, &addr, 8);
    m[28 + 8] = 1;   // dealloc
    m[28 + 11] = 1;  // MACH_MSG_OOL_DESCRIPTOR
    uint32_t sz = 8;
    memcpy(m.data() + 28 + 12, &sz, 4);
    vm::g_dealloc_addr = vm::g_dealloc_size = 0;
    uint64_t r = ipc::kernel_send(g_dest, 20, m.data(), size);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "kernel_send with a host OOL should succeed, got %#llx",
          (unsigned long long)r);
    CHECK(vm::g_dealloc_addr == 0 && vm::g_dealloc_size == 0,
          "kernel OOL dealloc must not hand a host address back (got %#llx/%llu)",
          (unsigned long long)vm::g_dealloc_addr, (unsigned long long)vm::g_dealloc_size);
    uint64_t g_rcv = guest_test::alloc(4096);
    uint32_t out_size = 0;
    r = ipc::receive_into(g_dest, 2, g_rcv, 4096, &out_size);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "draining the kernel OOL message should succeed");
  }

  std::printf("ipcmsgtest: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
