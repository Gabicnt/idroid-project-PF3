// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the hw.optional.arm.FEAT_* sysctls and the hw.optional.arm.caps
// blob (built for Android, run here under qemu-aarch64-static): the values the
// translated guest (Kryo 585) reports, read back through the real sysctl /
// sysctlbyname entry points. It proves the table and the blob agree; it says
// nothing about the guest actually reading them — that only happens at boot.
// All buffers live in guest memory (tests/host/guest_setup.h) since #17:
// sysctl/sysctlbyname copy through guestmem::copyin/copyout, so a host
// pointer would be EFAULT. The last section proves a bad guest pointer is
// EFAULT (14), not a crash.
//   scripts/test-sysctl-local.sh
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/darwin.h"
#include "../../kernel/ipc.h"
#include "../../kernel/mig.h"
#include "../../kernel/proc.h"
#include "../../kernel/trap.h"
#include "guest_setup.h"

namespace idroid::trap {
// Declared the same way bsd.cpp declares them (no header owns them).
Sys sysctl(Ctx& c, const uint64_t* a);
Sys sysctlbyname(Ctx& c, const uint64_t* a);
// v0.3: sysctl routes net.idroid.resolve4 to bsd_net.cpp; the test never
// asks for it, but the symbol must link.
Sys resolve4(const uint64_t*) { return Sys::fail(idroid::darwin::ENOENT_); }
}  // namespace idroid::trap
namespace idroid::proc {
// bsd_sysctl.cpp reports KERN_PROC_PID; the test never asks for it.
bool info_of_pid(int32_t, Info*) { return false; }
}  // namespace idroid::proc
namespace idroid::ipc {
// bsd_sysctl.cpp maps kernel-object ports; the test never asks for one.
mig::Kobj kobject_of(uint32_t, uint64_t*) { return mig::Kobj::kNone; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return 0; }
}  // namespace idroid::ipc
namespace idroid::proc {
int host_pids(int32_t*, int) { return 0; }
}  // namespace idroid::proc

using namespace idroid::trap;

namespace {

int failures = 0;
Ctx g_ctx{};  // sysctl/sysctlbyname never touch the context

void check(const char* what, bool ok) {
  printf("%-44s %s\n", what, ok ? "ok" : "FAIL");
  failures += !ok;
}

// A guest buffer holding a copy of a host string (with its NUL).
uint64_t guest_str(const char* s) {
  uint64_t g = guest_test::alloc(strlen(s) + 1);
  guest_test::put(g, s, strlen(s) + 1);
  return g;
}

int32_t get_i32(const char* name) {
  uint64_t gname = guest_str(name);
  uint64_t gv = guest_test::alloc(4);
  uint64_t gcap = guest_test::alloc(8);
  uint64_t cap = 4;
  guest_test::put(gcap, &cap, 8);
  uint64_t a[6] = {gname, strlen(name), gv, gcap, 0, 0};
  Sys r = sysctlbyname(g_ctx, a);
  if (r.err) {
    printf("%s: sysctlbyname err %d\n", name, r.err);
    failures++;
    return -1;
  }
  int32_t v = -1;
  guest_test::get(&v, gv, 4);
  return v;
}

int get_err(const char* name) {
  uint64_t gname = guest_str(name);
  uint64_t gv = guest_test::alloc(4);
  uint64_t gcap = guest_test::alloc(8);
  uint64_t cap = 4;
  guest_test::put(gcap, &cap, 8);
  uint64_t a[6] = {gname, strlen(name), gv, gcap, 0, 0};
  return sysctlbyname(g_ctx, a).err;
}

}  // namespace

int main() {
  if (!guest_test::init()) {
    printf("guest_setup: cannot reserve the guest range\n");
    return 1;
  }

  // 1. The individual gates: what the Kryo 585 has, and what it does not.
  check("FEAT_JSCVT == 0", get_i32("hw.optional.arm.FEAT_JSCVT") == 0);
  check("FEAT_FRINTTS == 0", get_i32("hw.optional.arm.FEAT_FRINTTS") == 0);
  check("FEAT_SHA3 == 0", get_i32("hw.optional.arm.FEAT_SHA3") == 0);
  check("FEAT_LSE == 1", get_i32("hw.optional.arm.FEAT_LSE") == 1);
  check("FEAT_FP16 == 1", get_i32("hw.optional.arm.FEAT_FP16") == 1);
  check("FEAT_DotProd == 1", get_i32("hw.optional.arm.FEAT_DotProd") == 1);

  // 2. Untouched neighbours: FPAC is deliberately not answered, and the
  // dyld-facing values are unchanged.
  check("FEAT_FPAC -> ENOENT", get_err("hw.optional.arm.FEAT_FPAC") == 2);
  check("hw.cpusubtype == 2", get_i32("hw.cpusubtype") == 2);
  check("FEAT_PAuth == 1", get_i32("hw.optional.arm.FEAT_PAuth") == 1);
  check("unknown key -> ENOENT", get_err("hw.optional.arm.FEAT_NOPE") == 2);

  // 3. The caps blob: size query first, then the 10 bytes. Bits (XNU):
  // DotProd 3, LSE 6, FP16 34 set; JSCVT 18, FRINTTS 14, SHA3 4, FPAC 21
  // clear — so bytes 0 and 4 are 0x48 and 0x04, the rest 0.
  const char* caps_name = "hw.optional.arm.caps";
  uint64_t gname = guest_str(caps_name);
  uint64_t glen = guest_test::alloc(8);
  uint64_t gcaps = guest_test::alloc(10);
  uint64_t gcap = guest_test::alloc(8);
  uint64_t cap = 0;
  guest_test::put(gcap, &cap, 8);
  uint64_t a[6] = {gname, strlen(caps_name), 0, glen, 0, 0};
  Sys r = sysctlbyname(g_ctx, a);
  uint64_t len = 0;
  guest_test::get(&len, glen, 8);
  check("caps size query == 10", r.err == 0 && len == 10);
  cap = 10;
  guest_test::put(gcap, &cap, 8);
  a[2] = gcaps;
  a[3] = gcap;
  r = sysctlbyname(g_ctx, a);
  uint8_t caps[10] = {};
  guest_test::get(caps, gcaps, 10);
  const uint8_t want[10] = {0x48, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00};
  check("caps bytes == 48 00 00 00 04 00 00 00 00 00",
        r.err == 0 && memcmp(caps, want, sizeof want) == 0);
  if (r.err == 0 && memcmp(caps, want, sizeof want) != 0) {
    printf("  got:");
    for (uint8_t b : caps) printf(" %02x", b);
    printf("\n");
  }

  // 4. The MIB path: name2oid resolves the new key to a synthetic OID, and
  // sysctl by that OID returns the same value as sysctlbyname.
  int oid_in[2] = {0, 3};
  uint64_t goid_in = guest_test::alloc(8);
  guest_test::put(goid_in, oid_in, 8);
  uint64_t goid_out = guest_test::alloc(8);
  uint64_t goid_len = guest_test::alloc(8);
  uint64_t gjscvt = guest_str("hw.optional.arm.FEAT_JSCVT");
  uint64_t b[6] = {goid_in, 2, goid_out, goid_len, gjscvt, strlen("hw.optional.arm.FEAT_JSCVT")};
  r = sysctl(g_ctx, b);
  int oid_out[2] = {-1, -1};
  guest_test::get(oid_out, goid_out, 8);
  uint64_t oid_len = 0;
  guest_test::get(&oid_len, goid_len, 8);
  check("name2oid FEAT_JSCVT ok", r.err == 0 && oid_len == 4 && oid_out[0] >= 0x1000);
  uint64_t gv = guest_test::alloc(4);
  uint64_t gcap2 = guest_test::alloc(8);
  cap = 4;
  guest_test::put(gcap2, &cap, 8);
  uint64_t c[6] = {goid_out, 1, gv, gcap2, 0, 0};
  r = sysctl(g_ctx, c);
  int32_t v = -1;
  guest_test::get(&v, gv, 4);
  check("sysctl by OID == 0", r.err == 0 && v == 0);

  // 5. A bad guest pointer is EFAULT (14), not a crash (#17). These two use
  // addresses outside the guest range, so the range check fails before any
  // memory is touched — no fault is raised, and the test runs under QEMU
  // (a fault on an unmapped guest page cannot run under qemu-aarch64-static:
  // QEMU dies with its own SIGSEGV instead of delivering the fault to the
  // guest handler; that path is proven natively by guestmem_test).
  uint64_t a_bad[6] = {gjscvt, strlen("hw.optional.arm.FEAT_JSCVT"), 0x1234, gcap2, 0, 0};
  r = sysctlbyname(g_ctx, a_bad);
  check("sysctlbyname bad oldp -> EFAULT", r.err == 14);
  uint64_t a_bad2[6] = {0x1234, strlen("hw.optional.arm.FEAT_JSCVT"), gv, gcap2, 0, 0};
  r = sysctlbyname(g_ctx, a_bad2);
  check("sysctlbyname bad name -> EFAULT", r.err == 14);

  printf(failures ? "FAILED\n" : "done\n");
  return failures != 0;
}
