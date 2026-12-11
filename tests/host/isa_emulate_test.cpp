// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of the SIGILL fallback (Passo 4, kernel/isa_emulate.cpp) and of
// the fjcvtzs bit-exact conversion (Passo 3, same algorithm as
// tools/fwprep/fjcv_stub.go).
//
//   scripts/test-isa-emulate.sh   (builds with the host C++ compiler, runs here)
//
// Runs on the host (x86_64): no phone, no NDK, no firmware needed. The
// instruction words are the same vectors as Otto's rewrite harness
// (tests/host/isa_rewrite_test.cpp, branch pf3/build, 47/47) — the contract
// the static rewrite and this emulator share. Two corrections to that
// harness, both verified against the cross-assembler:
//   - PAC/AUT/XPAC rewrite to NOP (the harness already expects NOP; the
//     production rewriter used to emit MOV, fixed in tools/fwprep).
//   - RETAA rewrites to ret x30 (0xD65F03C0), not 0xD65F03E0: the harness's
//     vector copies the input's Rn field (31, the fixed "use LR" marker),
//     but `ret x31` does not assemble and objdump leaves 0xD65F03E0 a raw
//     word. The emulator returns to LR, which is what ret x30 does.
//
// Exit code: 0 when every case passes, 1 otherwise.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>

#include "isa_emulate.h"

namespace {

using idroid::IsaMem;
using idroid::IsaRegs;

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

// Fake guest memory for the load/store instructions: 256 bytes at 0x1000.
// g_cell is the 8-byte cell at 0x1000 (the LDRAA/LDAPR tests use it
// directly); the LDAPUR/STLUR tests also poke individual bytes in it.
alignas(8) uint8_t g_mem[0x100];
uint64_t& g_cell = *reinterpret_cast<uint64_t*>(g_mem);
bool mem_load(uint64_t addr, unsigned size, uint64_t* out) {
  if (addr < 0x1000 || addr + size > 0x1100) return false;
  uint64_t v = 0;
  memcpy(&v, g_mem + (addr - 0x1000), size);
  *out = v;
  return true;
}
bool mem_store(uint64_t addr, unsigned size, uint64_t value) {
  if (addr < 0x1000 || addr + size > 0x1100) return false;
  memcpy(g_mem + (addr - 0x1000), &value, size);
  return true;
}
const IsaMem kMem{mem_load, mem_store};

IsaRegs fresh(uint64_t pc = 0x1000) {
  IsaRegs r{};
  for (int i = 0; i < 31; ++i) r.x[i] = 0x100000000ULL + i;
  r.sp = 0x8000;
  r.pc = pc;
  for (int i = 0; i < 32; ++i) r.d[i] = 0;
  return r;
}

void check_pac() {
  // pacia x0, x1: the pointer is x0, the modifier x1. Keys off -> x0
  // unchanged (NOP), NOT x0 = x1. This is the case the old MOV rewrite
  // got wrong; the qemu -cpu max run proves the pointer is Xd.
  IsaRegs r = fresh();
  r.x[0] = 0xAAAAAAAAAAA0ULL;
  r.x[1] = 0x123456789ABCULL;
  ok(idroid::isa_emulate_sigill(0xDAC10020, &r, &kMem) && r.x[0] == 0xAAAAAAAAAAA0ULL &&
         r.x[1] == 0x123456789ABCULL && r.pc == 0x1004,
     "pacia x0, x1 -> x0 unchanged, pc+4");
  r = fresh();
  ok(idroid::isa_emulate_sigill(0xDAC11020, &r, &kMem) && r.x[0] == 0x100000000ULL && r.pc == 0x1004,
     "autia x0, x1 -> x0 unchanged");
  r = fresh();
  ok(idroid::isa_emulate_sigill(0xDAC143E0, &r, &kMem) && r.x[0] == 0x100000000ULL && r.pc == 0x1004,
     "xpaci x0 -> x0 unchanged");
  r = fresh();
  ok(idroid::isa_emulate_sigill(0xDAC147E0, &r, &kMem) && r.x[0] == 0x100000000ULL && r.pc == 0x1004,
     "xpacd x0 -> x0 unchanged");
  r = fresh();
  ok(idroid::isa_emulate_sigill(0xDAC123F0, &r, &kMem) && r.x[16] == 0x100000010ULL && r.pc == 0x1004,
     "paciza x16 -> x16 unchanged");
  // Unallocated PAC sub-op 18: not emulated.
  r = fresh();
  ok(!idroid::isa_emulate_sigill(0xDAC14800, &r, &kMem) && r.pc == 0x1000,
     "pac sub-op 18 -> not emulated");
}

void check_pacga() {
  // Exact hardware form: `eor wd, wn, wm; lsl xd, xd, #32` — the PAC of
  // the low 32 bits lands in bits 63:32, low 32 bits zeroed (verified on
  // qemu -cpu max: a real PACGA result has zero low 32 bits).
  IsaRegs r = fresh();
  r.x[1] = 0x1111111111111111ULL;
  r.x[2] = 0x2222222222222222ULL;
  ok(idroid::isa_emulate_sigill(0x9AC23020, &r, &kMem) && r.x[0] == 0x3333333300000000ULL &&
         r.pc == 0x1004,
     "pacga x0, x1, x2 -> (low32 eor) << 32, low half zeroed");
  r = fresh();
  r.x[8] = 0xFF00FF00FF00FF00ULL;
  r.x[9] = 0x0F0F0F0F0F0F0F0FULL;
  ok(idroid::isa_emulate_sigill(0x9AC93107, &r, &kMem) && r.x[7] == 0xF00FF00F00000000ULL &&
         r.pc == 0x1004,
     "pacga x7, x8, x9 -> (low32 eor) << 32");
  // Rm=31 reads SP (verified on qemu -cpu max: the result changes with
  // SP). fresh() sets sp = 0x8000.
  r = fresh();
  r.x[1] = 0x1111111111111111ULL;
  ok(idroid::isa_emulate_sigill(0x9ADF3020, &r, &kMem) && r.x[0] == 0x1111911100000000ULL &&
         r.pc == 0x1004,
     "pacga x0, x1, sp -> modifier is SP, not XZR");
  // Rn=31 reads XZR (the assembler rejects `sp` as Rn); Rd=31 discards.
  r = fresh();
  r.x[2] = 0x2222222222222222ULL;
  ok(idroid::isa_emulate_sigill(0x9AC2303F, &r, &kMem) && r.x[0] == 0x100000000ULL &&
         r.pc == 0x1004,
     "pacga x31, x1, x2 -> write to XZR discarded");
}

void check_branch_auth() {
  IsaRegs r = fresh(0x2000);
  r.x[3] = 0x3000;
  ok(idroid::isa_emulate_sigill(0xD71F0864, &r, &kMem) && r.pc == 0x3000,
     "braa x3, x4 -> pc = x3");
  // The fsck_apfs crash (2026-12-11): braa x16, x17 at 0x100057f80 with
  // the dispatch-table target in x16 (a dyld-cache address). The handler
  // must jump to x16, not decline.
  r = fresh(0x100057f80);
  r.x[16] = 0x18c39d940;
  r.x[17] = 0x10007cb58;
  ok(idroid::isa_emulate_sigill(0xD71F0A11, &r, &kMem) && r.pc == 0x18c39d940,
     "braa x16, x17 (fsck) -> pc = x16");
  // The idroid-dns / securityd SIGILL crashes (pf3.8.3, pf3.8.5): the same
  // word, 0xd71f0a11, at the __auth_stubs of the two daemons, with the
  // registers the crash reports printed. The emulator must accept the
  // file word with the crash registers — it does. So the file word is
  // NOT what the handler declined on the phone: the live word at the
  // site differs (the site was already patched to BR, and the CPU ran
  // the stale BRAA from its icache while the patch table still hid the
  // original word — see tests/host/isa_patch_test.cpp, "patch_orig while
  // patching"). These vectors pin the emulator half of that conclusion:
  // if they ever fail, the word itself is the problem again.
  // pf3.8.5: idroid-dns pid 72, pc 0x10000483c.
  r = fresh(0x10000483c);
  r.x[16] = 0x1805bcc84;
  r.x[17] = 0x10038a1a8;
  ok(idroid::isa_emulate_sigill(0xD71F0A11, &r, &kMem) && r.pc == 0x1805bcc84,
     "braa x16, x17 (idroid-dns 8.5) -> pc = x16");
  // pf3.8.5: securityd pid 67, pc 0x10027cc34.
  r = fresh(0x10027cc34);
  r.x[16] = 0x18800800;
  r.x[17] = 0x10038a1a8;
  ok(idroid::isa_emulate_sigill(0xD71F0A11, &r, &kMem) && r.pc == 0x18800800,
     "braa x16, x17 (securityd 8.5) -> pc = x16");
  // pf3.8.3 (logs-2026-12-11-1629/ikernel.log): idroid-dns pid 76,
  // pc 0x10000482c; securityd pid 67, pc 0x100280914.
  r = fresh(0x10000482c);
  r.x[16] = 0x1805beb10;
  r.x[17] = 0x100008148;
  ok(idroid::isa_emulate_sigill(0xD71F0A11, &r, &kMem) && r.pc == 0x1805beb10,
     "braa x16, x17 (idroid-dns 8.3) -> pc = x16");
  r = fresh(0x100280914);
  r.x[16] = 0x18800800;
  r.x[17] = 0x10038a1a8;
  ok(idroid::isa_emulate_sigill(0xD71F0A11, &r, &kMem) && r.pc == 0x18800800,
     "braa x16, x17 (securityd 8.3) -> pc = x16");
  r = fresh(0x2000);
  r.x[5] = 0x3000;
  ok(idroid::isa_emulate_sigill(0xD73F08A6, &r, &kMem) && r.pc == 0x3000 && r.x[30] == 0x2004,
     "blraa x5, x6 -> pc = x5, lr = pc+4");
  r = fresh(0x2000);
  r.x[30] = 0x4000;
  ok(idroid::isa_emulate_sigill(0xD65F0BFF, &r, &kMem) && r.pc == 0x4000,
     "retaa -> pc = lr (ret x30, not x31)");
  r = fresh(0x2000);
  r.x[8] = 0x3000;
  ok(idroid::isa_emulate_sigill(0xD61F091F, &r, &kMem) && r.pc == 0x3000,
     "braaz x8 -> pc = x8");
  // opc 3 (ERET-like): not emulated.
  r = fresh(0x2000);
  ok(!idroid::isa_emulate_sigill(0xD67F0800, &r, &kMem) && r.pc == 0x2000,
     "br-auth opc 3 -> not emulated");
}

void check_ldraa() {
  IsaRegs r = fresh();
  r.x[11] = 0x1000 - 8;
  ok(idroid::isa_emulate_sigill(0xF820156A, &r, &kMem) && r.x[10] == g_cell && r.pc == 0x1004,
     "ldraa x10, [x11, #8] -> loads the plain pointer");
  r = fresh();
  r.x[15] = 0x1000 - 4088;
  ok(idroid::isa_emulate_sigill(0xF83FF5EE, &r, &kMem) && r.x[14] == g_cell && r.pc == 0x1004,
     "ldraa x14, [x15, #4088] -> 10-bit immediate");
  r = fresh();
  r.x[1] = 0x1000 - 8;
  ok(idroid::isa_emulate_sigill(0xF8A01420, &r, &kMem) && r.x[0] == g_cell && r.pc == 0x1004,
     "ldrab x0, [x1, #8] -> loads");
  r = fresh();
  r.x[1] = 0x1000 - 8;
  ok(idroid::isa_emulate_sigill(0xF8201C20, &r, &kMem) && r.x[0] == g_cell && r.x[1] == 0x1000 &&
         r.pc == 0x1004,
     "ldraa x0, [x1, #8]! -> loads and writes back");
  r = fresh();
  r.x[1] = 0x1000 + 16;
  ok(idroid::isa_emulate_sigill(0xF8FFE420, &r, &kMem) && r.x[0] == g_cell && r.pc == 0x1004,
     "ldrab x0, [x1, #-16] -> negative offset loads");
  r = fresh();
  r.x[17] = 0x1000 + 4096;
  ok(idroid::isa_emulate_sigill(0xF8600630, &r, &kMem) && r.x[16] == g_cell && r.pc == 0x1004,
     "ldraa x16, [x17, #-4096] -> 10-bit negative immediate");
  // Unmapped address: the emulator declines.
  r = fresh();
  r.x[1] = 0x2000;
  ok(!idroid::isa_emulate_sigill(0xF8200420, &r, &kMem) && r.pc == 0x1000,
     "ldraa to an unmapped address -> not emulated");
}

void check_ldapur() {
  IsaRegs r = fresh();
  r.x[1] = 0x1000;
  ok(idroid::isa_emulate_sigill(0xD9400020, &r, &kMem) && r.x[0] == g_cell && r.pc == 0x1004,
     "ldapur x0, [x1] -> loads");
  r = fresh();
  r.x[1] = 0x1000;
  ok(idroid::isa_emulate_sigill(0x99400020, &r, &kMem) && r.x[0] == (g_cell & 0xFFFFFFFFULL) &&
         r.pc == 0x1004,
     "ldapur w0, [x1] -> 32-bit load, zero-extended");
  g_cell = 0x1122334455667788ULL;
  r = fresh();
  r.x[1] = 0x1000;
  r.x[0] = 0xDEADBEEFCAFEBABEULL;
  ok(idroid::isa_emulate_sigill(0xD9000020, &r, &kMem) && g_cell == 0xDEADBEEFCAFEBABEULL &&
         r.pc == 0x1004,
     "stlur x0, [x1] -> stores");
  g_cell = 0x1122334455667788ULL;
  r = fresh();
  r.x[1] = 0x1000;
  r.x[0] = 0xDEADBEEFCAFEBABEULL;
  ok(idroid::isa_emulate_sigill(0x99000020, &r, &kMem) &&
         g_cell == 0x11223344CAFEBABEULL && r.pc == 0x1004,
     "stlur w0, [x1] -> 32-bit store");
  g_cell = 0x1122334455667788ULL;
  r = fresh();
  r.x[1] = 0x1000;
  ok(idroid::isa_emulate_sigill(0xF8BFC020, &r, &kMem) && r.x[0] == g_cell && r.pc == 0x1004,
     "ldapr x0, [x1] -> loads");
  // The rest of the family: narrow loads, signed loads, immediates, SP.
  // g_cell bytes (little-endian) are 88 77 66 55 44 33 22 11.
  g_cell = 0x1122334455667788ULL;
  r = fresh();
  r.x[1] = 0x1000;
  ok(idroid::isa_emulate_sigill(0x59400020, &r, &kMem) && r.x[0] == 0x7788ULL && r.pc == 0x1004,
     "ldapurh w0, [x1] -> 16-bit load, zero-extended");
  r = fresh();
  r.x[1] = 0x1000;
  ok(idroid::isa_emulate_sigill(0x19401020, &r, &kMem) && r.x[0] == 0x77ULL && r.pc == 0x1004,
     "ldapurb w0, [x1, #1] -> 8-bit load");
  r = fresh();
  r.x[1] = 0x1002;
  ok(idroid::isa_emulate_sigill(0x19DFE020, &r, &kMem) && r.x[0] == 0xFFFFFFFFFFFFFF88ULL &&
         r.pc == 0x1004,
     "ldapursb w0, [x1, #-2] -> 8-bit load, sign-extended");
  g_mem[4] = 0x00;
  g_mem[5] = 0x80;  // halfword 0x8000 at 0x1004
  r = fresh();
  r.x[1] = 0x1000;
  ok(idroid::isa_emulate_sigill(0x59C04020, &r, &kMem) && r.x[0] == 0xFFFFFFFFFFFF8000ULL &&
         r.pc == 0x1004,
     "ldapursh w0, [x1, #4] -> 16-bit load, sign-extended");
  g_mem[8] = 0x00;
  g_mem[9] = 0x00;
  g_mem[10] = 0x00;
  g_mem[11] = 0x80;  // word 0x80000000 at 0x1008
  r = fresh();
  r.x[1] = 0x1000;
  ok(idroid::isa_emulate_sigill(0x99808020, &r, &kMem) && r.x[0] == 0xFFFFFFFF80000000ULL &&
         r.pc == 0x1004,
     "ldapursw x0, [x1, #8] -> 32-bit load, sign-extended");
  uint64_t v64 = 0xAABBCCDDEEFF0011ULL;
  memcpy(g_mem + 8, &v64, 8);  // 8 bytes at 0x1008
  r = fresh();
  r.x[1] = 0x1000;
  ok(idroid::isa_emulate_sigill(0xD9408020, &r, &kMem) && r.x[0] == 0xAABBCCDDEEFF0011ULL &&
         r.pc == 0x1004,
     "ldapur x0, [x1, #8] -> immediate offset");
  r = fresh();
  r.x[1] = 0x1010;
  ok(idroid::isa_emulate_sigill(0x995F0020, &r, &kMem) && r.x[0] == 0x55667788ULL &&
         r.pc == 0x1004,
     "ldapur w0, [x1, #-16] -> negative immediate");
  r = fresh();
  r.sp = 0x1000;
  ok(idroid::isa_emulate_sigill(0xD94083E0, &r, &kMem) && r.x[0] == 0xAABBCCDDEEFF0011ULL &&
         r.pc == 0x1004,
     "ldapur x0, [sp, #8] -> SP base");
  // Narrow and SP stores.
  g_cell = 0x1122334455667788ULL;
  r = fresh();
  r.x[1] = 0x1000;
  r.x[0] = 0xDEADBEEFCAFEBABEULL;
  ok(idroid::isa_emulate_sigill(0x59002020, &r, &kMem) && g_mem[2] == 0xBE && g_mem[3] == 0xBA &&
         g_cell == 0x11223344BABE7788ULL && r.pc == 0x1004,
     "stlurh w0, [x1, #2] -> stores low 16 bits only");
  g_cell = 0x1122334455667788ULL;
  r = fresh();
  r.x[1] = 0x1000;
  r.x[0] = 0xDEADBEEFCAFEBABEULL;
  ok(idroid::isa_emulate_sigill(0x19003020, &r, &kMem) && g_mem[3] == 0xBE &&
         g_cell == 0x11223344BE667788ULL && r.pc == 0x1004,
     "stlurb w0, [x1, #3] -> stores low 8 bits only");
  uint64_t stored = 0;
  r = fresh();
  r.x[1] = 0x1000;
  r.x[0] = 0x0102030405060708ULL;
  ok(idroid::isa_emulate_sigill(0xD9010020, &r, &kMem) &&
         (memcpy(&stored, g_mem + 0x10, 8), stored) == 0x0102030405060708ULL && r.pc == 0x1004,
     "stlur x0, [x1, #16] -> immediate offset store");
  g_cell = 0x1122334455667788ULL;
  r = fresh();
  r.sp = 0x1008;
  r.x[0] = 0xDEADBEEFCAFEBABEULL;
  ok(idroid::isa_emulate_sigill(0xD91F83E0, &r, &kMem) && g_cell == 0xDEADBEEFCAFEBABEULL &&
         r.pc == 0x1004,
     "stlur x0, [sp, #-8] -> SP base, negative immediate");
  // Unallocated opc/size combinations fault on real hardware too.
  r = fresh();
  ok(!idroid::isa_emulate_sigill(0x19800000, &r, &kMem) && r.pc == 0x1000,
     "opc 10 size B -> unallocated, not emulated");
  r = fresh();
  ok(!idroid::isa_emulate_sigill(0xD9C00000, &r, &kMem) && r.pc == 0x1000,
     "opc 11 size X -> unallocated, not emulated");
  // Unmapped address: the emulator declines.
  r = fresh();
  r.x[1] = 0x2000;
  ok(!idroid::isa_emulate_sigill(0xD9400020, &r, &kMem) && r.pc == 0x1000,
     "ldapur to an unmapped address -> not emulated");
}

void check_fjcvtzs_emu() {
  // One instruction, a few values: the full battery is check_fjcvtzs_bits().
  auto run = [](uint32_t insn, double x) {
    IsaRegs r = fresh();
    memcpy(&r.d[19], &x, 8);
    if (!idroid::isa_emulate_sigill(insn, &r, &kMem)) return -1LL;
    return static_cast<long long>(static_cast<int32_t>(r.x[18]));
  };
  ok(run(0x1E7E0272, 1.5) == 1, "fjcvtzs w18, d19: 1.5 -> 1");
  ok(run(0x1E7E0272, -1.5) == -1, "fjcvtzs w18, d19: -1.5 -> -1");
  ok(run(0x1E7E0272, NAN) == 0, "fjcvtzs w18, d19: NaN -> 0");
  ok(run(0x1E7E0272, INFINITY) == 0, "fjcvtzs w18, d19: +Inf -> 0");
  ok(run(0x1E7E0272, 4294967297.0) == 1, "fjcvtzs w18, d19: 2^32+1 -> 1 (wraps)");
  ok(run(0x1E7E0272, -2147483649.0) == 2147483647, "fjcvtzs w18, d19: -2^31-1 -> 2^31-1");
  // NZCV: the hardware sets 0::z::00, Z iff the conversion is exact (ARM ARM
  // C7.2.119). The incoming flags are all set, so a preserve-bug would show.
  auto nzcv = [](double x) {
    IsaRegs r = fresh();
    r.nzcv = 0xF0000000;
    memcpy(&r.d[19], &x, 8);
    if (!idroid::isa_emulate_sigill(0x1E7E0272, &r, &kMem)) return 0xFFFFFFFFu;
    return r.nzcv;
  };
  ok(nzcv(2.0) == 0x40000000, "fjcvtzs NZCV: 2.0 exact -> Z=1");
  ok(nzcv(3.0) == 0x40000000, "fjcvtzs NZCV: 3.0 exact -> Z=1");
  ok(nzcv(0.0) == 0x40000000, "fjcvtzs NZCV: +0.0 exact -> Z=1");
  ok(nzcv(2147483647.0) == 0x40000000, "fjcvtzs NZCV: 2^31-1 exact -> Z=1");
  ok(nzcv(-2147483648.0) == 0x40000000, "fjcvtzs NZCV: -2^31 exact -> Z=1");
  ok(nzcv(1.5) == 0, "fjcvtzs NZCV: 1.5 inexact -> Z=0");
  ok(nzcv(-0.0) == 0, "fjcvtzs NZCV: -0.0 inexact -> Z=0");
  ok(nzcv(NAN) == 0, "fjcvtzs NZCV: NaN inexact -> Z=0");
  ok(nzcv(INFINITY) == 0, "fjcvtzs NZCV: +Inf inexact -> Z=0");
  ok(nzcv(2147483648.0) == 0, "fjcvtzs NZCV: 2^31 inexact -> Z=0");
  ok(nzcv(4294967297.0) == 0, "fjcvtzs NZCV: 2^32+1 inexact -> Z=0");
  ok(nzcv(-2147483649.0) == 0, "fjcvtzs NZCV: -2^31-1 inexact -> Z=0");
  ok(nzcv(9007199254740992.0) == 0, "fjcvtzs NZCV: 2^53 inexact -> Z=0");
}

void check_not_emulated() {
  IsaRegs r = fresh();
  ok(!idroid::isa_emulate_sigill(0xD4001001, &r, &kMem), "svc #0x80 -> not emulated");
  ok(!idroid::isa_emulate_sigill(0xD503201F, &r, &kMem), "nop -> not emulated");
  ok(!idroid::isa_emulate_sigill(0x8B020020, &r, &kMem), "add x0, x1, x2 -> not emulated");
  ok(!idroid::isa_emulate_sigill(0xF9400020, &r, &kMem), "ldr x0, [x1] -> not emulated");
  ok(!idroid::isa_emulate_sigill(0xD61F0060, &r, &kMem), "br x3 -> not emulated");
  ok(!idroid::isa_emulate_sigill(0xD65F03C0, &r, &kMem), "ret -> not emulated");
}

// JS ToInt32, the reference the stub and the emulator must both match.
int32_t js_toint32(double x) {
  if (std::isnan(x) || std::isinf(x) || x == 0.0) return 0;
  double t = std::trunc(x);
  double r = std::fmod(t, 4294967296.0);
  if (r < 0) r += 4294967296.0;
  if (r >= 2147483648.0) return static_cast<int32_t>(r - 4294967296.0);
  return static_cast<int32_t>(r);
}

uint64_t rng_state = 0x123456789ABCDEFULL;
uint64_t rnd64() {
  uint64_t z = (rng_state += 0x9E3779B97F4A7C15ULL);
  z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31);
}

void check_fjcvtzs_bits() {
  long checked = 0, failed = 0;
  auto check = [&](double x) {
    uint64_t bits = 0;
    memcpy(&bits, &x, 8);
    int32_t want = js_toint32(x);
    int32_t got = static_cast<int32_t>(idroid::isa_fjcvtzs_bits(bits));
    if (got != want) {
      if (failed < 5)
        printf("FAILED  fjcvtzs_bits x=%a bits=%016llx want=%d got=%d\n", x,
               (unsigned long long)bits, want, got);
      ++failed;
    }
    // Z is set iff the conversion is exact: an integer in [-2^31, 2^31-1],
    // except -0.0 (the hardware reports it inexact). Independent of the
    // bit rule in isa_fjcvtzs_exact, so a shared wrong idea would show.
    bool want_z = (x == std::trunc(x)) && x >= -2147483648.0 && x <= 2147483647.0 &&
                  !(x == 0.0 && std::signbit(x));
    bool got_z = idroid::isa_fjcvtzs_exact(bits);
    if (got_z != want_z) {
      if (failed < 5)
        printf("FAILED  fjcvtzs_exact x=%a bits=%016llx want_z=%d got_z=%d\n", x,
               (unsigned long long)bits, (int)want_z, (int)got_z);
      ++failed;
    }
    ++checked;
  };
  double structured[] = {
      0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 1.5, -1.5, 2.5, -2.5,
      2147483647.0, -2147483648.0, 2147483648.0, -2147483649.0,
      2147483649.0, -2147483647.0, 4294967295.0, -4294967295.0,
      4294967296.0, -4294967296.0, 4294967297.0, -4294967297.0,
      8589934592.0, -8589934593.0, 9007199254740992.0, -9007199254740992.0,
      9007199254740994.0, 18446744073709551616.0, -18446744073709551616.0,
      1e300, -1e300, 1e308, -1e308, 1e-300, -1e-300, 5e-324, -5e-324,
      2.2250738585072014e-308, 3.141592653589793, -2.718281828459045,
      123456789.123, -987654321.987, 65535.0, 65536.0, 16777215.0, 16777216.0,
      16777217.0, 33554432.0, 1073741824.0, -1073741825.0, 3221225472.0,
      6442450944.0,
  };
  for (double x : structured) check(x);
  uint64_t special[] = {
      0x7FF0000000000000ULL, 0xFFF0000000000000ULL, 0x7FF8000000000000ULL,
      0xFFF8000000000000ULL, 0x7FF0000000000001ULL, 0x7FF8000000000001ULL,
      0x7FEFFFFFFFFFFFFFULL, 0xFFEFFFFFFFFFFFFFULL, 0x0000000000000001ULL,
      0x8000000000000001ULL, 0x0010000000000000ULL, 0x8010000000000000ULL,
      0x3FF0000000000000ULL, 0xBFF0000000000000ULL, 0x4330000000000000ULL,
      0xC330000000000000ULL, 0x4340000000000000ULL, 0xC340000000000000ULL,
      0x43E0000000000000ULL, 0xC3E0000000000000ULL, 0x43F0000000000000ULL,
      0xC3F0000000000000ULL, 0x4530000000000000ULL, 0xC530000000000000ULL,
      0x4520000000000000ULL, 0xC520000000000000ULL,
  };
  for (uint64_t bits : special) {
    double x;
    memcpy(&x, &bits, 8);
    check(x);
  }
  for (int e = -1074; e <= 1023; e += 7) {
    double base = std::ldexp(1.0, e > 1023 ? 1023 : e);
    if (e < -1022) base = std::ldexp(1.0, -1074);
    check(base);
    check(-base);
    check(std::nextafter(base, 1e308));
    check(std::nextafter(-base, -1e308));
  }
  for (int e = -60; e <= 100; e++) {
    double b = std::ldexp(1.0, e);
    check(b);
    check(-b);
    check(b + std::ldexp(1.0, e - 20));
    check(-(b + std::ldexp(1.0, e - 20)));
    check(b - std::ldexp(1.0, e - 20));
    check(-(b - std::ldexp(1.0, e - 20)));
  }
  for (int i = 0; i < 2000; i++) {
    uint64_t bits = rnd64();
    double x;
    memcpy(&x, &bits, 8);
    check(x);
  }
  for (int i = 0; i < 3000; i++) {
    uint64_t m = rnd64() & ((1ULL << 53) - 1);
    int e = static_cast<int>(rnd64() % 2090) - 1074;
    double x = std::ldexp(static_cast<double>(m) / static_cast<double>(1ULL << 53) + 1.0,
                          e > 1023 ? 1023 : e);
    if (rnd64() & 1) x = -x;
    if (e < -1022) {
      uint64_t bits = (rnd64() & 1 ? 0x8000000000000000ULL : 0) | (rnd64() & 0x000FFFFFFFFFFFFFULL);
      memcpy(&x, &bits, 8);
    }
    check(x);
  }
  if (failed == 0) {
    ++g_passed;
    printf("ok      fjcvtzs_bits: %ld cases vs JS ToInt32, 0 failures\n", checked);
  } else {
    ++g_failed;
    printf("FAILED  fjcvtzs_bits: %ld cases, %ld failures\n", checked, failed);
  }
}

}  // namespace

int main() {
  g_cell = 0x1122334455667788ULL;  // the cell the load tests read
  check_pac();
  check_pacga();
  check_branch_auth();
  check_ldraa();
  check_ldapur();
  check_fjcvtzs_emu();
  check_not_emulated();
  check_fjcvtzs_bits();
  printf("isa_emulate_test: %d passed, %d failed\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
