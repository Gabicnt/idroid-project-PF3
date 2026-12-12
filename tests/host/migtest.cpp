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
#include <atomic>
#include <chrono>
#include <thread>
#include <vector>
#include <sys/stat.h>

#include "guest_setup.h"
#include "../../kernel/commpage.h"
#include "../../kernel/battery.h"
#include "../../kernel/gpu.h"
#include "../../kernel/guestmem.h"
#include "../../kernel/hostlink.h"
#include "../../kernel/identity.h"
#include "../../kernel/iokit.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/ipc.h"
#include "../../kernel/memobj.h"
#include "../../kernel/mig.h"
#include "../../kernel/path.h"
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
namespace battery {
// mig.cpp reports the battery and registers its interest; this test never
// boots, so the stubs only satisfy the link.
uint64_t add_interest(uint32_t, const uint64_t*, uint64_t) { return 0; }
bool current(Report*, int64_t*) { return false; }
}  // namespace battery
namespace identity {
// mig.cpp reads the identity for the framebuffer; the phone's defaults.
const Identity& get() {
  static Identity id;
  return id;
}
}  // namespace identity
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
namespace gpu {
// No GPU device in this test (present() is false, so the registry gains no
// accelerator); the stubs only satisfy iokit.cpp's link. method() answers
// a fixed 16-byte struct output so the io_connect_method struct-output
// path (V10) is exercisable through a node of class IOAcceleratorES.
bool present() { return false; }
bool kept_from_here() { return false; }
int32_t open(uint32_t) { return 0; }
void close(uint32_t) {}
int32_t method(uint32_t, uint32_t, const std::vector<uint64_t>&, const std::string&, uint64_t,
               std::vector<uint64_t>&, std::vector<uint8_t>& struct_out) {
  struct_out.assign(16, 0x5A);
  return 0;
}
uint64_t event_port_open() { return 0; }
int32_t event_method(uint64_t, uint32_t, const std::vector<uint64_t>&, std::vector<uint64_t>&) {
  return 0;
}
void event_port_gone(uint64_t) {}
bool event_wait(uint64_t, uint64_t, uint32_t) { return false; }
void event_signal(uint64_t, uint64_t) {}
bool present_surface(uint32_t, bool*) { return false; }
}  // namespace gpu
namespace hostlink {
// The panel link is never started here; these only satisfy iokit.cpp's link.
void start() {}
void set_input_sink(InputSink) {}
void power(bool) {}
void set_scanout(bool (*)(Picture*), void (*)()) {}
void changed(bool) {}
}  // namespace hostlink
namespace iosurface {
// No surfaces in this test; these only satisfy iokit.cpp's link.
bool hold(uint32_t, Props*, void**) { return false; }
void unhold(uint32_t) {}
void cpu_reads(uint32_t) {}
int32_t method(uint32_t, const std::vector<uint64_t>&, const std::string&, const Props*,
               std::vector<uint64_t>&, std::vector<uint8_t>&) {
  return 0;
}
uint64_t trap(uint32_t, const uint64_t*) { return 0; }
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
// as a host byte vector. guest_mig puts the same bytes in guest memory.
static std::vector<uint8_t> build_msg(uint32_t id, const std::vector<uint8_t>& body,
                                      const std::vector<uint8_t>& descs = {}, uint32_t count = 0,
                                      uint32_t remote = ipc::kHostName) {
  std::vector<uint8_t> b;
  b.resize(24);
  uint32_t bits = descs.empty() ? kBits : kComplexBits;
  uint32_t size = 24 + (descs.empty() ? 0 : 4 + static_cast<uint32_t>(descs.size())) +
                  static_cast<uint32_t>(body.size());
  memcpy(b.data(), &bits, 4);
  memcpy(b.data() + 4, &size, 4);
  memcpy(b.data() + 12, &remote, 4);
  memcpy(b.data() + 16, &g_reply, 4);
  memcpy(b.data() + 20, &id, 4);
  if (!descs.empty()) {
    b.resize(24 + 4);
    memcpy(b.data() + 24, &count, 4);
    b.insert(b.end(), descs.begin(), descs.end());
  }
  b.insert(b.end(), body.begin(), body.end());
  return b;
}

// Builds a MIG request (header + optional descriptors + NDR + inline data)
// in guest memory and returns its guest address. The buffer is bufsize
// bytes: mach_msg receives the reply into the same buffer, overwriting the
// request.
static uint64_t guest_mig(uint32_t id, const std::vector<uint8_t>& body,
                          const std::vector<uint8_t>& descs = {}, uint32_t count = 0,
                          uint32_t remote = ipc::kHostName, uint32_t bufsize = 4096) {
  std::vector<uint8_t> b = build_msg(id, body, descs, count, remote);
  uint64_t g = guest_test::alloc(bufsize);
  guest_test::put(g, b.data(), b.size());
  return g;
}

// Sends a MIG request built by guest_mig and returns mach_msg's code. On
// success the reply is in the guest buffer; retcode() reads its RetCode.
// bits is the message's msgh_bits (kBits, or kComplexBits for a COMPLEX
// message): mach_msg builds the Request from it, so parse() sees the same
// COMPLEX flag the header carries.
static uint64_t mig_call(uint64_t g_buf, uint32_t size, uint32_t bits, uint32_t id,
                         uint32_t rcv_size = 4096, uint32_t remote = ipc::kHostName) {
  trap::Ctx c{};
  ipc::MsgArgs a{};
  a.options = 3;  // MACH_SEND_MSG | MACH_RCV_MSG
  a.bits = bits;
  a.send_size = size;
  a.remote = remote;
  a.local = g_reply;
  // The real trap reads the id from the message header (offset 20); the
  // test passes the same id guest_mig wrote there.
  a.id = id;
  a.buf = g_buf;
  a.rcv_size = rcv_size;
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

// ---- a synthetic IOKit registry -------------------------------------------------
// The registry file (BinParser format, kernel/iokit.cpp) the real
// iokit::load() reads, so the tests below exercise the real serve().
// Nodes: 0 Root (bigxml/medxml string properties), 1 NodeA (marker = 64
// bytes of 0xAA), 2 NodeB (marker = 64 bytes of 0xBB), 3 Diag (class
// IOKitDiagnostics: io_connect_method answers), 4 Gpu (class
// IOAcceleratorES: the gpu::method struct-output path).
struct RegWriter {
  std::vector<uint8_t> b;
  void word(uint32_t w) {
    b.insert(b.end(), reinterpret_cast<uint8_t*>(&w), reinterpret_cast<uint8_t*>(&w) + 4);
  }
  void raw(const void* p, size_t n) {
    const auto* q = static_cast<const uint8_t*>(p);
    b.insert(b.end(), q, q + n);
    while (b.size() & 3) b.push_back(0);
  }
  void value_word(uint32_t type, uint32_t len, bool last) {
    word(type | (last ? 0x80000000u : 0) | len);
  }
  void sym(const char* s, bool last) {  // symbol, NUL included in the length
    value_word(0x08000000u, static_cast<uint32_t>(strlen(s) + 1), last);
    raw(s, strlen(s) + 1);
  }
  void str(const std::string& s, bool last) {  // string, no NUL
    value_word(0x09000000u, static_cast<uint32_t>(s.size()), last);
    raw(s.data(), s.size());
  }
  void data(const std::vector<uint8_t>& d, bool last) {
    value_word(0x0A000000u, static_cast<uint32_t>(d.size()), last);
    raw(d.data(), d.size());
  }
  void dict_begin(size_t count, bool last) {
    value_word(0x01000000u, static_cast<uint32_t>(count), last);
  }
  void array_begin(size_t count, bool last) {
    value_word(0x02000000u, static_cast<uint32_t>(count), last);
  }
  void key(const char* k) { sym(k, false); }  // keys never carry the end bit
};

static std::vector<uint8_t> build_registry() {
  RegWriter w;
  w.b = {0xd3, 0, 0, 0};
  w.dict_begin(4, true);  // Root: name, class, props, children
  w.key("name");
  w.sym("Root", false);
  w.key("class");
  w.sym("IORegistryEntry", false);
  w.key("props");
  w.dict_begin(2, false);  // bigxml, medxml
  w.key("bigxml");
  w.str(std::string(9000, 'x'), false);
  w.key("medxml");
  w.str(std::string(5000, 'y'), true);
  w.key("children");
  w.array_begin(4, true);  // NodeA, NodeB, Diag, Gpu
  w.dict_begin(3, false);  // NodeA
  w.key("name");
  w.sym("NodeA", false);
  w.key("class");
  w.sym("IORegistryEntry", false);
  w.key("props");
  w.dict_begin(1, true);
  w.key("marker");
  w.data(std::vector<uint8_t>(64, 0xAA), true);
  w.dict_begin(3, false);  // NodeB
  w.key("name");
  w.sym("NodeB", false);
  w.key("class");
  w.sym("IORegistryEntry", false);
  w.key("props");
  w.dict_begin(1, true);
  w.key("marker");
  w.data(std::vector<uint8_t>(64, 0xBB), true);
  w.dict_begin(3, false);  // Diag
  w.key("name");
  w.sym("Diag", false);
  w.key("class");
  w.sym("IOKitDiagnostics", false);
  w.key("props");
  w.dict_begin(0, true);  // empty props
  w.dict_begin(3, true);  // Gpu
  w.key("name");
  w.sym("Gpu", false);
  w.key("class");
  w.sym("IOAcceleratorES", false);
  w.key("props");
  w.dict_begin(0, true);  // empty props
  return w.b;
}

static void mkdir_p(const std::string& path) {
  for (size_t i = 1; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0777);
  }
}

static void setup_registry() {
  // The registry the real iokit::load() reads: a temp guest root with the
  // synthetic registry.bin under it. load() runs once, on the first
  // serve() call below.
  const std::string root = "/tmp/migtest-root";
  const std::string dir = root + "/System/Library/Caches/idroid";
  mkdir_p(dir);
  std::vector<uint8_t> reg = build_registry();
  FILE* f = fopen((dir + "/registry.bin").c_str(), "wb");
  CHECK(f != nullptr, "registry.bin should open for writing");
  CHECK(fwrite(reg.data(), 1, reg.size(), f) == reg.size(), "registry.bin should write");
  CHECK(fclose(f) == 0, "registry.bin should close");
  idroid::path::set_root(root.c_str());
}

// Inline-data builders for direct iokit::serve calls (the Reader reads
// rq.data, so only data/data_len/id/kobj_data matter).
static void put_u32(std::vector<uint8_t>& b, uint32_t v) {
  b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4);
}
static void put_u64(std::vector<uint8_t>& b, uint64_t v) {
  b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8);
}
// c_string[*:N]: offset, count (with the NUL), bytes.
static void put_cstr(std::vector<uint8_t>& b, const char* s) {
  put_u32(b, 0);
  put_u32(b, static_cast<uint32_t>(strlen(s) + 1));
  b.insert(b.end(), s, s + strlen(s) + 1);
  while (b.size() & 3) b.push_back(0);
}

// A direct call to the real iokit::serve with hand-built inline data (no
// mach_msg round trip). Returns the ReplySpec serve() filled.
static mig::ReplySpec iokit_call(mig::Kobj kind, uint32_t id, uint64_t kobj_data,
                                 const std::vector<uint8_t>& inline_data, bool* served) {
  mig::Request rq{};
  rq.id = id;
  rq.kobj_data = kobj_data;
  rq.data = inline_data.data();
  rq.data_size = static_cast<uint32_t>(inline_data.size());
  mig::ReplySpec sp;
  *served = idroid::iokit::serve(kind, rq, sp);
  return sp;
}

// io_connect_method (2865) inline data: selector, scalars, inband, ool_in,
// ool_in_size, inband_out, scalar_out, ool_addr, ool_out.
static std::vector<uint8_t> method_inline(uint32_t selector, uint64_t ool_in, uint64_t ool_in_size,
                                          uint32_t inband_out, uint32_t scalar_out,
                                          uint64_t ool_addr, uint64_t ool_out) {
  std::vector<uint8_t> b;
  put_u32(b, selector);
  put_u32(b, 0);  // no scalars
  put_u32(b, 0);  // no inband input
  put_u64(b, ool_in);
  put_u64(b, ool_in_size);
  put_u32(b, inband_out);
  put_u32(b, scalar_out);
  put_u64(b, ool_addr);
  put_u64(b, ool_out);
  return b;
}

// Opens a connection to a registry node through the real serve() (2862) and
// returns the IoConnect port's name.
static uint32_t open_connection(uint32_t node) {
  std::vector<uint8_t> b;
  put_u32(b, 0);  // connect type
  bool served = false;
  mig::ReplySpec sp = iokit_call(mig::Kobj::kIoObject, 2862, node, b, &served);
  CHECK(served, "io_service_open should serve");
  CHECK(sp.ret == 0, "io_service_open should succeed, got %#x", (unsigned)sp.ret);
  CHECK(!sp.ports.empty(), "io_service_open should return a port");
  uint64_t data = 0;
  CHECK(idroid::ipc::kobject_of(sp.ports[0], &data) == mig::Kobj::kIoConnect,
        "io_service_open should return an IoConnect port");
  return sp.ports[0];
}

// The connection index behind an IoConnect port's name (its kobj_data).
static uint64_t conn_index(uint32_t conn_port) {
  uint64_t data = 0;
  CHECK(idroid::ipc::kobject_of(conn_port, &data) == mig::Kobj::kIoConnect,
        "expected an IoConnect port");
  return data;
}

// kIOReturnBadArgument, the public IOKit constant (iokit.cpp's copy is in
// its anonymous namespace, so the test spells it out).
static const int32_t kIOReturnBadArgument = static_cast<int32_t>(0xe00002c2);

// A guest address that fails the range check without touching memory. Under
// qemu-aarch64-static a fault on an in-range but unmapped page kills QEMU
// outright (the SIGSEGV guard's longjmp never runs there), so the
// bad-pointer tests use an out-of-range address and exercise the same
// BadArgument branch. The in-range unmapped case — the guarded copy itself —
// is proven by guestmem_test, which runs natively on the device.
static uint64_t bad_addr() { return idroid::vm::kGuestHi + 0x1000; }

int main() {
  // Unbuffered: a crash under qemu must not swallow the progress markers
  // (a fault on an unmapped guest page kills QEMU outright, so the last
  // marker printed tells which test fell over).
  setvbuf(stdout, nullptr, _IONBF, 0);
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

  // ---- the real IOKit serve() -------------------------------------------------
  // The tests below run against the synthetic registry (setup_registry) and
  // the real kernel/iokit.cpp, linked in since the V3/V8/V9/V10 fixes.
  setup_registry();
  std::printf("migtest: iokit tests start\n");

  // 11. V3, fail-loud (direct serve): io_connect_method with inband_out=4096
  // + scalar_out=16 builds a 4276-byte inline reply. With a 4096-byte buffer
  // serve() answers MIG_BAD_ARGUMENTS in a 36-byte reply instead of the old
  // silent drop with a lying size; with the 8192-byte production buffer the
  // full 4276-byte reply comes back with RetCode 0. (get_property answers
  // OOL, so its reply is always 56 bytes — it cannot overflow the buffer;
  // the overflowing reply is the method's inline one.)
  {
    uint32_t conn_port = open_connection(3);  // Diag node
    uint64_t conn = conn_index(conn_port);
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    std::vector<uint8_t> inl = method_inline(0, 0, 0, 4096, 16, 0, 0);
    body.insert(body.end(), inl.begin(), inl.end());
    std::vector<uint8_t> msg = build_msg(2865, body, {}, 0, conn_port);
    auto serve_method = [&](uint8_t* out, uint32_t cap, uint32_t* n) {
      mig::Request rq{};
      rq.bits = kBits;
      rq.size = static_cast<uint32_t>(msg.size());
      rq.remote = conn_port;
      rq.local = g_reply;
      rq.id = 2865;
      rq.body = msg.data() + 24;
      rq.kobj_data = conn;
      trap::Ctx c{};
      // serve() takes a request parse() already located (v0.4: the caller
      // parses; the reply's notifier right comes back here).
      if (!mig::parse(rq)) return uint64_t{1};
      uint64_t reply_notifier = 0;
      return mig::serve(c, mig::Kobj::kIoConnect, rq, out, cap, n, &reply_notifier);
    };
    uint8_t out_small[4096];
    uint32_t n_small = 0;
    uint64_t r = serve_method(out_small, sizeof out_small, &n_small);
    CHECK(r == 0, "oversized method should serve, got %#llx", (unsigned long long)r);
    CHECK(n_small == 36, "oversized method reply should be a 36-byte BAD_ARGUMENTS, got %u",
          n_small);
    int32_t rc = 0;
    memcpy(&rc, out_small + 32, 4);
    CHECK(rc == kMigBadArguments, "oversized method reply should be MIG_BAD_ARGUMENTS, got %d", rc);
    uint8_t out_big[8192];
    uint32_t n_big = 0;
    r = serve_method(out_big, sizeof out_big, &n_big);
    CHECK(r == 0, "method should serve with the big buffer, got %#llx", (unsigned long long)r);
    CHECK(n_big == 4276, "method reply should be 4276 bytes, got %u", n_big);
    memcpy(&rc, out_big + 32, 4);
    CHECK(rc == 0, "method reply RetCode should be 0, got %d", rc);
  }
  std::printf("migtest: 11 done\n");
  // 12. V3, the OOL reply through the real mach_msg path: get_property of
  // the 5000-byte medxml string answers a 56-byte complex reply (header +
  // count + OOL descriptor + NDR + data count) — complex replies carry no
  // RetCode — and the 5018 XML bytes land at the guest address the
  // descriptor names. The old 4096-byte buffer could not have delivered the
  // method reply of test 12b; the property reply rides OOL either way.
  {
    uint32_t obj = ipc::kobject_port(mig::Kobj::kIoObject, 0);
    CHECK(obj != 0, "object port for node 0 should exist");
    std::vector<uint8_t> inline_data;
    put_cstr(inline_data, "medxml");
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    body.insert(body.end(), inline_data.begin(), inline_data.end());
    uint64_t g = guest_mig(2805, body, {}, 0, obj, 8192);
    uint64_t r = mig_call(g, 24 + static_cast<uint32_t>(body.size()), kBits, 2805, 8192, obj);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "medxml get_property should send+receive, got %#llx",
          (unsigned long long)r);
    uint32_t size = 0;
    guest_test::get(&size, g + 4, 4);
    CHECK(size == 56, "medxml reply should be a 56-byte complex OOL reply, got %u", size);
    uint8_t dtype = 0;
    guest_test::get(&dtype, g + 28 + 11, 1);
    CHECK(dtype == 1, "medxml reply descriptor should be OOL, got %u", dtype);
    uint64_t ool_addr = 0;
    uint32_t ool_len = 0, cnt = 0;
    guest_test::get(&ool_addr, g + 28, 8);
    guest_test::get(&ool_len, g + 40, 4);
    guest_test::get(&cnt, g + 52, 4);
    CHECK(ool_len == 5018, "medxml OOL length should be 5018, got %u", ool_len);
    CHECK(cnt == 5018, "medxml data count should be 5018, got %u", cnt);
    uint8_t head[16] = {};
    guest_test::get(head, ool_addr, sizeof head);
    CHECK(memcmp(head, "<string>", 8) == 0, "medxml OOL bytes should start with <string>");
    uint8_t mid = 0;
    guest_test::get(&mid, ool_addr + 100, 1);
    CHECK(mid == 'y', "medxml OOL bytes should hold the y's, got %#x", mid);
    uint8_t tail = 0;
    guest_test::get(&tail, ool_addr + 5017, 1);
    CHECK(tail == 0, "medxml OOL bytes should end with a NUL, got %#x", tail);
  }
  std::printf("migtest: 12 done\n");
  // 12b. V3, the concrete case from the report: io_connect_method with
  // inband_out=4096 + scalar_out=16 answers a 4276-byte reply through the
  // real mach_msg path.
  {
    uint32_t conn_port = open_connection(3);  // Diag node
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    std::vector<uint8_t> inl = method_inline(0, 0, 0, 4096, 16, 0, 0);
    body.insert(body.end(), inl.begin(), inl.end());
    uint64_t g = guest_mig(2865, body, {}, 0, conn_port, 8192);
    uint64_t r = mig_call(g, 24 + static_cast<uint32_t>(body.size()), kBits, 2865, 8192, conn_port);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "io_connect_method should send+receive, got %#llx",
          (unsigned long long)r);
    CHECK(retcode(g) == 0, "io_connect_method RetCode should be 0, got %d", retcode(g));
    uint32_t size = 0;
    guest_test::get(&size, g + 4, 4);
    CHECK(size == 4276, "io_connect_method reply should be 4276 bytes, got %u", size);
  }
  std::printf("migtest: 12b done\n");
  // 13. V6: a thread receiving on a port set that is destroyed while it
  // waits gets MACH_RCV_PORT_DIED; a receive on a name that never existed
  // still gets MACH_RCV_INVALID_NAME.
  {
    uint32_t set = ipc::port_allocate(3);  // PORT_SET
    uint32_t member = ipc::port_allocate(1);  // RECEIVE
    CHECK(set != 0 && member != 0, "port set and member should allocate");
    CHECK(ipc::port_insert_member(member, set) == 0, "member should join the set");
    std::atomic<bool> started{false};
    std::atomic<uint64_t> result{0};
    uint64_t gbuf = guest_test::alloc(4096);
    std::thread waiter([&] {
      trap::Ctx c{};
      ipc::MsgArgs a{};
      a.options = 2;  // MACH_RCV_MSG, no timeout: waits forever
      a.rcv_name = set;
      a.rcv_size = 4096;
      a.buf = gbuf;
      started = true;
      result = ipc::mach_msg(c, a);
    });
    while (!started) std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    CHECK(ipc::port_mod_refs(set, 3, -1) == 0, "destroying the set should succeed");
    waiter.join();
    CHECK(result == ipc::MACH_RCV_PORT_DIED,
          "receive on a destroyed set should be PORT_DIED, got %#llx",
          (unsigned long long)result.load());
    trap::Ctx c{};
    ipc::MsgArgs a{};
    a.options = 2;
    a.rcv_name = 0xdead;  // a name that never existed
    a.rcv_size = 4096;
    a.buf = gbuf;
    uint64_t r = ipc::mach_msg(c, a);
    CHECK(r == ipc::MACH_RCV_INVALID_NAME,
          "receive on a bad name should be INVALID_NAME, got %#llx", (unsigned long long)r);
  }
  std::printf("migtest: 13 done\n");
  // 14. V8: io_connect_method with an OOL input address outside the guest
  // range answers kIOReturnBadArgument instead of faulting the ikernel; a
  // mapped address is copied in and the method succeeds.
  {
    uint32_t conn_port = open_connection(3);  // Diag node
    uint64_t conn = conn_index(conn_port);
    uint64_t bad = bad_addr();
    bool served = false;
    mig::ReplySpec sp = iokit_call(mig::Kobj::kIoConnect, 2865, conn,
                                   method_inline(0, bad, 64, 0, 0, 0, 0), &served);
    CHECK(served, "io_connect_method with a bad OOL input should serve");
    CHECK(sp.ret == kIOReturnBadArgument,
          "bad OOL input should be BadArgument, got %#x", (unsigned)sp.ret);
    uint64_t good = guest_test::alloc(64);
    uint8_t in[64];
    memset(in, 0x11, sizeof in);
    guest_test::put(good, in, sizeof in);
    sp = iokit_call(mig::Kobj::kIoConnect, 2865, conn,
                    method_inline(0, good, 64, 0, 0, 0, 0), &served);
    CHECK(served, "io_connect_method with a good OOL input should serve");
    CHECK(sp.ret == 0, "good OOL input should succeed, got %#x", (unsigned)sp.ret);
  }
  std::printf("migtest: 14 done\n");
  // 15. V9: two threads serving get_property_bin on different nodes at once
  // must each get their own OOL bytes. With the old process-global g_ool,
  // both ReplySpecs pointed at the same buffer, so the first thread's
  // reply held the second thread's bytes.
  {
    std::atomic<int> stage{0};
    mig::ReplySpec sp_a, sp_b;
    auto serve_marker = [&](uint32_t node, mig::ReplySpec* out) {
      std::vector<uint8_t> b;
      put_cstr(b, "");
      put_cstr(b, "marker");
      put_u32(b, 0);
      bool served = false;
      *out = iokit_call(mig::Kobj::kIoObject, 2879, node, b, &served);
      CHECK(served, "get_property_bin should serve");
      CHECK(out->ret == 0, "get_property_bin should succeed, got %#x", (unsigned)out->ret);
      CHECK(out->has_ool, "get_property_bin should answer OOL");
    };
    std::thread ta([&] {
      serve_marker(1, &sp_a);
      stage = 1;
      while (stage < 2) std::this_thread::yield();
    });
    std::thread tb([&] {
      while (stage < 1) std::this_thread::yield();
      serve_marker(2, &sp_b);
      stage = 2;
    });
    ta.join();
    tb.join();
    // serialize() is a 4-byte header, a 4-byte word, then the 64 data bytes.
    CHECK(sp_a.ool != sp_b.ool, "the two OOL replies should not share a buffer");
    CHECK(sp_a.ool_len == 72 && sp_b.ool_len == 72, "OOL lengths should be 72, got %u/%u",
          sp_a.ool_len, sp_b.ool_len);
    CHECK(memcmp(static_cast<const uint8_t*>(sp_a.ool) + 8, std::vector<uint8_t>(64, 0xAA).data(), 64) == 0,
          "thread A's OOL bytes should still be 0xAA");
    CHECK(memcmp(static_cast<const uint8_t*>(sp_b.ool) + 8, std::vector<uint8_t>(64, 0xBB).data(), 64) == 0,
          "thread B's OOL bytes should still be 0xBB");
  }
  std::printf("migtest: 15 done\n");
  // 16. V10: get_property_bin_buf with a buf outside the guest range answers
  // kIOReturnBadArgument instead of faulting; a mapped buf receives the
  // serialized property.
  {
    std::vector<uint8_t> b;
    put_cstr(b, "");
    put_cstr(b, "marker");
    put_u32(b, 0);
    put_u64(b, bad_addr());
    put_u64(b, 1024);
    bool served = false;
    mig::ReplySpec sp = iokit_call(mig::Kobj::kIoObject, 2889, 1, b, &served);
    CHECK(served, "get_property_bin_buf with a bad buf should serve");
    CHECK(sp.ret == kIOReturnBadArgument, "bad buf should be BadArgument, got %#x",
          (unsigned)sp.ret);
    uint64_t good = guest_test::alloc(1024);
    std::vector<uint8_t> b2;
    put_cstr(b2, "");
    put_cstr(b2, "marker");
    put_u32(b2, 0);
    put_u64(b2, good);
    put_u64(b2, 1024);
    sp = iokit_call(mig::Kobj::kIoObject, 2889, 1, b2, &served);
    CHECK(served, "get_property_bin_buf with a good buf should serve");
    CHECK(sp.ret == 0, "good buf should succeed, got %#x", (unsigned)sp.ret);
    uint8_t got[72] = {};
    guest_test::get(got, good, sizeof got);
    CHECK(memcmp(got + 8, std::vector<uint8_t>(64, 0xAA).data(), 64) == 0,
          "good buf should hold the serialized marker");
  }
  std::printf("migtest: 16 done\n");
  // 17. V10: the io_connect_method struct output to an address outside the
  // guest range answers kIOReturnBadArgument; a mapped address receives the
  // GPU stub's 16 bytes.
  {
    uint32_t conn_port = open_connection(4);  // Gpu node (IOAcceleratorES)
    uint64_t conn = conn_index(conn_port);
    bool served = false;
    mig::ReplySpec sp = iokit_call(mig::Kobj::kIoConnect, 2865, conn,
                                   method_inline(0, 0, 0, 0, 0, bad_addr(), 64),
                                   &served);
    CHECK(served, "io_connect_method with a bad struct output should serve");
    CHECK(sp.ret == kIOReturnBadArgument, "bad struct output should be BadArgument, got %#x",
          (unsigned)sp.ret);
    uint64_t good = guest_test::alloc(64);
    sp = iokit_call(mig::Kobj::kIoConnect, 2865, conn,
                    method_inline(0, 0, 0, 0, 0, good, 64), &served);
    CHECK(served, "io_connect_method with a good struct output should serve");
    CHECK(sp.ret == 0, "good struct output should succeed, got %#x", (unsigned)sp.ret);
    uint8_t got[16] = {};
    guest_test::get(got, good, sizeof got);
    CHECK(memcmp(got, std::vector<uint8_t>(16, 0x5A).data(), 16) == 0,
          "good struct output should hold the method's bytes");
  }
  std::printf("migtest: 17 done\n");
  // 18. V10: port_get_attributes with a count_ptr or info outside the guest
  // range answers KERN_INVALID_ADDRESS (1); mapped pointers get the
  // attributes.
  {
    uint32_t cnt = 10;
    uint64_t g_cnt = guest_test::alloc(4);
    guest_test::put(g_cnt, &cnt, 4);
    uint64_t g_info = guest_test::alloc(40);
    int r = ipc::port_get_attributes(g_reply, 1, g_info, g_cnt);
    CHECK(r == 0, "port_get_attributes should succeed, got %d", r);
    uint32_t info0 = 0;
    guest_test::get(&info0, g_info, 4);
    CHECK(info0 == 1024, "flavor 1 attribute should be 1024, got %u", info0);
    guest_test::get(&cnt, g_cnt, 4);
    CHECK(cnt == 1, "count should come back 1, got %u", cnt);
    r = ipc::port_get_attributes(g_reply, 1, g_info, bad_addr());
    CHECK(r == 1, "bad count_ptr should be KERN_INVALID_ADDRESS, got %d", r);
    cnt = 10;
    guest_test::put(g_cnt, &cnt, 4);
    r = ipc::port_get_attributes(g_reply, 1, bad_addr(), g_cnt);
    CHECK(r == 1, "bad info should be KERN_INVALID_ADDRESS, got %d", r);
  }
  std::printf("migtest: 18 done\n");
  // 19. V24 regression (pf3.8.2 boot): a port-only complex reply must be
  // exactly 40 bytes (header 24 + count 4 + one port descriptor 12), with
  // NO NDR record. The V24 change emitted an NDR unconditionally, growing
  // every port-only reply by 8 bytes; the IOKit stub's __MIG_check__Reply
  // rejects the 48-byte reply with MIG_REPLY_MISMATCH, so
  // IOServiceGetMatchingService returned 0 and the launchd_cache_loader
  // aborted with "Unable to find AMFI". io_registry_get_root_entry (2827)
  // is the smallest port-only reply: the root object port, no payload.
  {
    uint32_t master = ipc::kobject_port(mig::Kobj::kIoMain, 0);
    std::vector<uint8_t> body(kNdr, kNdr + 8);
    uint64_t g = guest_mig(2827, body, {}, 0, master);
    uint64_t r = mig_call(g, 24 + static_cast<uint32_t>(body.size()), kBits, 2827, 4096, master);
    CHECK(r == ipc::MACH_MSG_SUCCESS, "io_registry_get_root_entry should send+receive, got %#llx",
          (unsigned long long)r);
    uint32_t size = 0;
    guest_test::get(&size, g + 4, 4);
    CHECK(size == 40, "port-only reply should be exactly 40 bytes (no NDR), got %u", size);
    uint32_t count = 0;
    guest_test::get(&count, g + 24, 4);
    CHECK(count == 1, "port-only reply should carry one descriptor, got %u", count);
  }
  std::printf("migtest: 19 done\n");

  std::printf("migtest: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
