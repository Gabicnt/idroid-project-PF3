// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of patch-on-first-trap (Passo 4/issue #5, kernel/isa_patch.cpp):
// classification, 1:1 translations, stub emission (checked word by word,
// including the fjcvtzs stub against the Go generator's goldens), and the
// patch table + arena + counters on a real RWX mapping (no execution —
// this runs on x86_64; execution is covered by tests/host/isa_jit_test.cpp
// under qemu cortex-a76).
//
//   scripts/test-isa-patch.sh   (builds with the host C++ compiler, runs here)

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdarg>
#include <sys/mman.h>

#include "isa_patch.h"

namespace {

using idroid::IsaPatchClass;

int g_passed = 0;
int g_failed = 0;

void ok(bool cond, const char* name) {
  if (cond) {
    ++g_passed;
    printf("ok      %s\n", name);
  } else {
    ++g_failed;
    printf("FAILED  %s\n", name);
  }
}

// `b <to>` decoded from `from`: the branch target, or 0 when the word is
// not a B.
uint64_t branch_target(uint64_t from, uint32_t w) {
  if ((w & 0xFC000000) != 0x14000000) return 0;
  int32_t off = (int32_t)(w & 0x3FFFFFF);
  if (off & 0x2000000) off -= 0x4000000;
  return from + (uint64_t)((int64_t)off * 4);
}

void check_classify() {
  struct Case {
    uint32_t w;
    IsaPatchClass cls;
    const char* name;
  };
  Case cases[] = {
      {0xDAC10020, IsaPatchClass::kPac, "pacia"},
      {0xDAC147E0, IsaPatchClass::kPac, "xpacd"},
      {0x9AC23020, IsaPatchClass::kPacga, "pacga"},
      {0xD71F0801, IsaPatchClass::kBrAuth, "braa"},
      {0xD65F0BFF, IsaPatchClass::kBrAuth, "retaa"},
      {0xF8200420, IsaPatchClass::kLdraa, "ldraa 1:1"},
      {0xF8700420, IsaPatchClass::kLdraaStub, "ldraa stub"},
      {0xF8BFC020, IsaPatchClass::kLdapr, "ldapr"},
      {0xD9400020, IsaPatchClass::kLdapur, "ldapur"},
      {0xD9408020, IsaPatchClass::kLdapur, "ldapur imm"},
      {0x59400020, IsaPatchClass::kLdapur, "ldapurh"},
      {0xD9000020, IsaPatchClass::kStlur, "stlur"},
      {0x19003020, IsaPatchClass::kStlur, "stlurb"},
      {0x1E7E0009, IsaPatchClass::kFjcvtzs, "fjcvtzs"},
      {0xD503201F, IsaPatchClass::kOther, "nop"},
      {0xD4001001, IsaPatchClass::kOther, "svc"},
      {0xDAC14800, IsaPatchClass::kOther, "pac sub-op 18"},
      {0xD67F0800, IsaPatchClass::kOther, "br-auth opc 3"},
      {0x19800000, IsaPatchClass::kOther, "ldapur unallocated"},
      {0xF9400020, IsaPatchClass::kOther, "ldr"},
  };
  for (auto& c : cases) {
    char buf[96];
    snprintf(buf, sizeof buf, "classify %#08x -> %s", c.w, c.name);
    ok(idroid::isa_patch_classify(c.w) == c.cls, buf);
  }
}

void check_one_to_one() {
  struct Case {
    uint32_t in, want;
    bool yes;
    const char* name;
  };
  Case cases[] = {
      {0xDAC10020, 0xD503201F, true, "pacia -> nop"},
      {0x9AC2303F, 0xD503201F, true, "pacga x31 -> nop"},
      {0x9AC23020, 0, false, "pacga -> stub, not 1:1"},
      {0xD71F0801, 0xD61F0000, true, "braa -> br"},
      {0xD73F0801, 0xD63F0000, true, "blraa -> blr"},
      {0xD65F0BFF, 0xD65F03C0, true, "retaa -> ret"},
      {0xF8200420, 0xF9400020, true, "ldraa -> ldr"},
      {0xF8700420, 0, false, "ldraa #-2048 -> stub"},
      {0xF8BFC020, 0xC8DFFC20, true, "ldapr -> ldar"},
      {0xB8BFC020, 0x88DFFC20, true, "ldapr w -> ldar"},
      {0xD9400020, 0xC8DFFC20, true, "ldapur -> ldar"},
      {0xD9000020, 0xC89FFC20, true, "stlur -> stlr"},
      {0xD9408020, 0, false, "ldapur #8 -> stub"},
      {0x1E7E0009, 0, false, "fjcvtzs -> stub"},
      {0xD503201F, 0, false, "nop -> not emulated"},
  };
  for (auto& c : cases) {
    uint32_t out = 0xDEADBEEF;
    bool got = idroid::isa_patch_one_to_one(c.in, &out);
    char buf[96];
    snprintf(buf, sizeof buf, "one_to_one %#08x -> %s", c.in, c.name);
    ok(got == c.yes && (!c.yes || out == c.want), buf);
  }
}

// Check an emitted stub word by word, including that its final branch
// lands on site+4.
void check_stub(uint32_t insn, uint64_t site, uint64_t stub, const uint32_t* want,
                int nwant, const char* name) {
  uint32_t got[64];
  int n = idroid::isa_patch_emit_stub(insn, site, stub, got, 64);
  char buf[128];
  snprintf(buf, sizeof buf, "emit_stub %s: %d words", name, nwant);
  bool match = n == nwant;
  for (int i = 0; match && i < nwant; ++i) match = got[i] == want[i];
  ok(match, buf);
  if (n != nwant) return;
  snprintf(buf, sizeof buf, "emit_stub %s: final branch -> site+4", name);
  ok(branch_target(stub + (uint64_t)(nwant - 1) * 4, got[nwant - 1]) == site + 4, buf);
}

void check_emit_stubs() {
  // site 0x10000, stub 0x10100.
  {
    uint32_t want[] = {0x4A020020, 0xD3607C00, 0x17FFFFBF};
    check_stub(0x9AC23020, 0x10000, 0x10100, want, 3, "pacga x0,x1,x2");
  }
  {
    uint32_t want[] = {0x910003E0, 0x4A010000, 0xD3607C00, 0x17FFFFBE};
    check_stub(0x9ADF3020, 0x10000, 0x10100, want, 4, "pacga x0,x1,sp");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x91002030, 0xC8DFFE00, 0xF84107F0, 0x17FFFFBD};
    check_stub(0xD9408020, 0x10000, 0x10100, want, 5, "ldapur x0,[x1,#8]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x91001030, 0x48DFFE00,
                       0x13003C00, 0xF84107F0, 0x17FFFFBC};
    check_stub(0x59C04020, 0x10000, 0x10100, want, 6, "ldapursh w0,[x1,#4]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x91000C30, 0x089FFE00, 0xF84107F0, 0x17FFFFBD};
    check_stub(0x19003020, 0x10000, 0x10100, want, 5, "stlurb w0,[x1,#3]");
  }
  {
    uint32_t want[] = {0x48DFFC20, 0x17FFFFC0};
    check_stub(0x59400020, 0x10000, 0x10100, want, 2, "ldapurh w0,[x1]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x910023F0, 0xC8DFFE00, 0xF84107F0, 0x17FFFFBD};
    check_stub(0xD94083E0, 0x10000, 0x10100, want, 5, "ldapur x0,[sp,#8]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0xC8DFFC30, 0xF84107F0, 0x17FFFFBE};
    check_stub(0xD940003F, 0x10000, 0x10100, want, 4, "ldapur x0,[x1] to XZR");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0xD1200030, 0xF9400200, 0xF84107F0, 0x17FFFFBD};
    check_stub(0xF8700420, 0x10000, 0x10100, want, 5, "ldraa x0,[x1,#-2048]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0xD13FFC30, 0xD1000610,
                       0xF9400200, 0xF84107F0, 0x17FFFFBC};
    check_stub(0xF8600420, 0x10000, 0x10100, want, 6, "ldraa x0,[x1,#-4096]");
  }
  {
    uint32_t want[] = {0xF81F0FF0, 0x91040030, 0xF9400200,
                       0xAA1003E1, 0xF84107F0, 0x17FFFFBC};
    check_stub(0xF8220C20, 0x10000, 0x10100, want, 6, "ldraa x0,[x1,#256]!");
  }
  // Out of B range: no stub.
  uint32_t out[64];
  ok(idroid::isa_patch_emit_stub(0x9AC23020, 0x1000, 0x1000 + (200 << 20), out, 64) == 0,
     "emit_stub: stub out of B range -> 0");
  ok(idroid::isa_patch_emit_stub(0xDAC10020, 0x10000, 0x10100, out, 64) == 0,
     "emit_stub: 1:1 form -> 0");
}

// The fjcvtzs stub, word by word, against the Go generator's goldens
// (tools/fwprep/fjcv_stub.go, ret=0x1000, stub=0x2000).
void check_fjcv_golden(unsigned rd, unsigned rn, const uint32_t* want, const char* name) {
  uint32_t got[64];
  int n = idroid::isa_emit_fjcv_stub(rd, rn, 0x1000, 0x2000, got);
  char buf[96];
  snprintf(buf, sizeof buf, "fjcv stub %s: 56 words", name);
  bool match = n == 56;
  for (int i = 0; match && i < 56; ++i) match = got[i] == want[i];
  ok(match, buf);
  if (match) {
    snprintf(buf, sizeof buf, "fjcv stub %s: final branch -> ret", name);
    ok(branch_target(0x2000 + 47 * 4, got[47]) == 0x1000, buf);
  }
}

void check_fjcv_stubs() {
  static const uint32_t kRd0Rn0[56] = {
      0xA9BF47F0, 0xA9BF3BEF, 0x9E660010, 0xD374FA11, 0xF11FFE3F, 0x54000560,
      0xB4000551, 0xD10FFE31, 0xF100023F, 0x540004EB, 0xF101523F, 0x540004AA,
      0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x5400022C,
      0xF100823F, 0x5400042A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
      0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x54000121,
      0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0x14000005, 0xD280000E, 0xD100D231,
      0x9AD121EF, 0x14000001, 0xB4000090, 0x2A0F03E0, 0x4B0003E0, 0x14000002,
      0x2A0F03E0, 0xD36285CE, 0xD51B420E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBD1,
      0xF100021F, 0x9A9F17EE, 0x52800000, 0x17FFFFF8, 0xD280000E, 0xCB1103F1,
      0x9100D231, 0x17FFFFE4,
  };
  static const uint32_t kRd5Rn3[56] = {
      0xA9BF47F0, 0xA9BF3BEF, 0x9E660070, 0xD374FA11, 0xF11FFE3F, 0x54000560,
      0xB4000551, 0xD10FFE31, 0xF100023F, 0x540004EB, 0xF101523F, 0x540004AA,
      0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x5400022C,
      0xF100823F, 0x5400042A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
      0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x54000121,
      0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0x14000005, 0xD280000E, 0xD100D231,
      0x9AD121EF, 0x14000001, 0xB4000090, 0x2A0F03E5, 0x4B0503E5, 0x14000002,
      0x2A0F03E5, 0xD36285CE, 0xD51B420E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBD1,
      0xF100021F, 0x9A9F17EE, 0x52800005, 0x17FFFFF8, 0xD280000E, 0xCB1103F1,
      0x9100D231, 0x17FFFFE4,
  };
  static const uint32_t kRd31Rn7[56] = {
      0xA9BF47F0, 0xA9BF3BEF, 0x9E6600F0, 0xD374FA11, 0xF11FFE3F, 0x54000560,
      0xB4000551, 0xD10FFE31, 0xF100023F, 0x540004EB, 0xF101523F, 0x540004AA,
      0xD340CE0F, 0xEA10021F, 0x9A9F57F0, 0xB24C01EF, 0xF100D23F, 0x5400022C,
      0xF100823F, 0x5400042A, 0xCB1103F1, 0x9100D231, 0xD280002E, 0x9AD121CE,
      0xD10005CE, 0xEA0E01FF, 0x9A9F17EE, 0x9AD125EF, 0xF100563F, 0x54000121,
      0xF24079FF, 0x9A9F01CE, 0x8A1001CE, 0x14000005, 0xD280000E, 0xD100D231,
      0x9AD121EF, 0x14000001, 0xB4000090, 0x2A0F03FF, 0x4B1F03FF, 0x14000002,
      0x2A0F03FF, 0xD36285CE, 0xD51B420E, 0xA8C13BEF, 0xA8C147F0, 0x17FFFBD1,
      0xF100021F, 0x9A9F17EE, 0x5280001F, 0x17FFFFF8, 0xD280000E, 0xCB1103F1,
      0x9100D231, 0x17FFFFE4,
  };
  check_fjcv_golden(0, 0, kRd0Rn0, "w0,d0");
  check_fjcv_golden(5, 3, kRd5Rn3, "w5,d3");
  check_fjcv_golden(31, 7, kRd31Rn7, "w31,d7");
  uint32_t out[64];
  ok(idroid::isa_emit_fjcv_stub(0, 0, 0x1000, 0x1000 + (200 << 20), out) == 0,
     "fjcv stub: ret out of B range -> 0");
}

void test_emit(const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  printf("stats:  %s\n", buf);
}

void check_patch_site() {
  // Four RWX pages as fake guest code, one site per page: the patcher
  // leaves a patched page RX, so a later direct write to the same page
  // would fault (like the guest, the test must flip the page writable
  // first — see make_writable below). The arena is mapped near the sites
  // (mmap with a hint works on the host too).
  auto make_writable = [](uint64_t pc) {
    mprotect(reinterpret_cast<void*>(pc & ~0xFFFULL), 0x1000,
             PROT_READ | PROT_WRITE | PROT_EXEC);
  };
  uint8_t* code = static_cast<uint8_t*>(
      mmap(nullptr, 16384, PROT_READ | PROT_WRITE | PROT_EXEC,
           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (code == MAP_FAILED) {
    ok(false, "patch_site: mmap code");
    return;
  }
  uint64_t site = reinterpret_cast<uint64_t>(code) + 0x1000;
  // 1:1 patch: pacia -> nop.
  uint32_t pacia = 0xDAC10020;
  memcpy(reinterpret_cast<void*>(site), &pacia, 4);
  ok(idroid::isa_patch_site(site, pacia), "patch_site pacia -> patched");
  uint32_t live = 0;
  memcpy(&live, reinterpret_cast<void*>(site), 4);
  ok(live == 0xD503201F, "patch_site pacia: site is now nop");
  ok(idroid::isa_patch_site(site, pacia), "patch_site pacia again: already patched");
  memcpy(&live, reinterpret_cast<void*>(site), 4);
  ok(live == 0xD503201F, "patch_site pacia again: word unchanged");
  // Stub patch: pacga -> b <stub>; the stub holds the exact form.
  uint64_t site2 = reinterpret_cast<uint64_t>(code) + 0x2000;
  uint32_t pacga = 0x9AC23020;
  memcpy(reinterpret_cast<void*>(site2), &pacga, 4);
  ok(idroid::isa_patch_site(site2, pacga), "patch_site pacga -> patched");
  memcpy(&live, reinterpret_cast<void*>(site2), 4);
  uint64_t stub = branch_target(site2, live);
  ok(stub != 0, "patch_site pacga: site is now a branch");
  uint32_t words[4];
  memcpy(words, reinterpret_cast<void*>(stub), sizeof words);
  ok(words[0] == 0x4A020020 && words[1] == 0xD3607C00,
     "patch_site pacga: stub is eor + lsl");
  ok(branch_target(stub + 8, words[2]) == site2 + 4,
     "patch_site pacga: stub returns to site+4");
  // Code change under a patch: the JIT rewrites the site with a different
  // faulting instruction (flipping the page writable first, as the JIT
  // does); the next patch follows the new word.
  uint32_t pacia2 = 0xDAC10462;  // pacib x2,x3
  make_writable(site);
  memcpy(reinterpret_cast<void*>(site), &pacia2, 4);
  ok(idroid::isa_patch_site(site, pacia2), "patch_site rewritten site: re-patched");
  memcpy(&live, reinterpret_cast<void*>(site), 4);
  ok(live == 0xD503201F, "patch_site rewritten site: new word patched to nop");
  // Not emulated: no patch.
  uint64_t site3 = reinterpret_cast<uint64_t>(code) + 0x3000;
  uint32_t nop = 0xD503201F;
  memcpy(reinterpret_cast<void*>(site3), &nop, 4);
  ok(!idroid::isa_patch_site(site3, nop), "patch_site nop: not patched");
  munmap(code, 16384);
}

void check_counters() {
  uint64_t before = idroid::isa_patch_total();
  idroid::isa_patch_count(0x1000, 0x9AC23020, true);   // pacga
  idroid::isa_patch_count(0x1000, 0x9AC23020, true);   // same pc again
  idroid::isa_patch_count(0x2000, 0x1E7E0009, true);   // fjcvtzs
  idroid::isa_patch_count(0x3000, 0xD503201F, false);  // other, unemulated
  ok(idroid::isa_patch_total() == before + 4, "counters: total +4");
  idroid::isa_patch_stats_log(test_emit);
  ok(true, "counters: stats log runs");
}

}  // namespace

int main() {
  check_classify();
  check_one_to_one();
  check_emit_stubs();
  check_fjcv_stubs();
  check_patch_site();
  check_counters();
  printf("isa_patch_test: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
