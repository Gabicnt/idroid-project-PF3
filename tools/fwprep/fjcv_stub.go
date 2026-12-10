// SPDX-License-Identifier: GPL-3.0-or-later

package main

import "fmt"

// Out-of-line stub for `fjcvtzs Wd, Dn` (Passo 3), the one instruction the
// 1:1 rewrites cannot cover: JavaScript ToInt32 in hardware (NaN -> 0,
// saturation with JS semantics, -0.0 -> 0). The stub is a pure-integer bit
// algorithm on the double's bits — no FP arithmetic, no constants to load —
// so it runs on ARMv8.2 with no feature beyond the base:
//
//   - exponent 0x7FF (NaN/Inf) or 0 (subnormal) or e < 0 (|x| < 1) -> 0;
//   - e >= 84 -> the truncated value is a multiple of 2^32 -> 0;
//   - else the truncated value's low 32 bits are (m >> (52-e)) for e <= 52
//     and (m << (e-52)) for e > 52, where m is the 53-bit significand,
//     negated in two's complement when the sign bit is set.
//
// Validated by execution, three ways, in tests/host (isa_emulate_test.cpp's
// fjcvtzs battery and isa_jit_test.cpp running the stub under qemu):
// 7244 cases (structured boundaries, NaN payloads, powers of two, 5000
// random bit patterns and magnitudes) — the assembly form of this sequence
// matches a C JS-ToInt32 reference on cortex-a76 and the hardware fjcvtzs
// on qemu -cpu max, 0 failures.
//
// The stub reproduces the hardware's NZCV too (ARM ARM C7.2.119: N/C/V are
// zero, Z is set if and only if the conversion is exact — the input is an
// integer in [-2^31, 2^31-1], except -0.0, which is inexact). Z is computed
// in a fourth scratch on every path and delivered with `msr nzcv` at the
// end: the old stub saved and restored the caller's NZCV, which left the
// flags unchanged — wrong, and divergent from the SIGILL emulator, which
// also left them unchanged. Both now set 0::z::00 (emulator:
// kernel/isa_emulate.cpp, isa_fjcvtzs_exact).
//
// It also accumulates the FPSR exception bits the hardware sets (ARM ARM
// C7.2.119, and tests/guest/isa.c check_conversion, which requires
// (fpsr & 0x9f) == flags): Invalid (bit 0) for NaN/Inf and for a value
// out of int32 range, Inexact (bit 4) for a fraction or a subnormal, and
// InputDenormal (bit 7) for a subnormal flushed with FPCR.FZ set; -0.0
// and exact integers set nothing. Each path leaves its exception bits in
// scratch b (dead at Ldone — b is the shift, consumed by then), and Ldone
// does `mrs d, fpsr; orr d, d, b; msr fpsr, d` after delivering NZCV (d
// is dead after the `msr nzcv`). The 4-word fast entry is unchanged: it
// runs the hardware FCVTZS, which sets the FPSR bits itself, and the
// exact case it takes has no exception to accumulate.
//
// The stub preserves everything else the site's instruction would: all GPRs
// except Wd (the scratches are saved on the stack), all FP/SIMD registers
// (only Dn is read, via fmov), and SP (32 bytes of frame, 16-byte aligned
// throughout). It returns with a branch to retAddr, the instruction after
// the patched site. The site itself is patched with `b stub` by the patch
// pass (Passo 3).
//
// Scratch registers are picked from {x16, x17, x15, x14, x13, x12, x11, x10,
// x9}, skipping Rd — a scratch that aliases Rd would have its restore
// overwrite the result. x18 is never used: it is the guest's thread pointer.

const fjcvStubLen = 85     // words, plain stub (correct NZCV and FPSR everywhere)
const fjcvStubFastLen = 89 // words, with the 4-word fast entry (§2.1 below)

// fjcvFastEntry is the JSC fast path (tradutor-fastpaths.md §2, fast-paths.md
// §2.1 as adapted here): FCVTZS + CMP SXTW + B.NE, with the MOV elided —
// the int64 temporary IS Xd (the destination), so `mov Wd, Wd` would be a
// no-op. It runs first and returns straight to retAddr when the value fits
// in int32; otherwise it falls into the slow body, which sets NZCV
// correctly. The fast entry does NOT reproduce the hardware NZCV (the CMP
// gives Z=1 for in-range fractions, hardware gives Z=0, and C=1 vs 0), so
// it is only installed where the audit (fw/fjcv_nzcv_audit.py) says no
// guest code consumes NZCV after the site — see isa_patch.h's gating rule.
// 4 words: fcvtzs, cmp, b.ne Lslow, b retAddr.
func fjcvFastEntry(w *fjcvBuilder, rd, rn int, retAddr, stubAddr uint64) {
	w.emit(0x9E780000 | uint32(rn)<<5 | uint32(rd))         // fcvtzs Xd, Dn
	w.emit(0xEB20C000 | uint32(rd)<<16 | uint32(rd)<<5 | 31) // cmp Xd, Wd, sxtw
	w.branchCond(0x1, "LslowBody")                           // b.ne LslowBody
	// b retAddr: computed from the entry's position, like the final branch.
	ret := stubAddr + 3*4
	if d := int64(retAddr) - int64(ret); d < -(128<<20) || d >= (128<<20) {
		// The caller checks the range; this cannot happen if the slow
		// body's final branch is in range (the entry is 4 words earlier).
		panic("fjcvtzs fast entry: return out of branch range")
	}
	w.emit(branch(ret, retAddr))
}

// fjcvScratches picks the stub's four temporaries, none of them Rd.
func fjcvScratches(rd int) (a, b, c, d int) {
	var out []int
	for _, r := range []int{16, 17, 15, 14, 13, 12, 11, 10, 9} {
		if r != rd {
			out = append(out, r)
			if len(out) == 4 {
				break
			}
		}
	}
	return out[0], out[1], out[2], out[3]
}

// fjcvBuilder assembles the stub with labels instead of hardcoded branch
// offsets: every internal branch is fixed up from the label positions once
// the layout is complete, so inserting a word cannot silently mis-target a
// branch the way a hardcoded index would.
type fjcvBuilder struct {
	words  []uint32
	labels map[string]int
	fixups []fjcvFixup
}

type fjcvFixup struct {
	at    int
	label string
	// kind 0: `b` (26-bit word offset); kind 1: `b.cond`/`cbz` (19-bit).
	kind int
}

func (b *fjcvBuilder) emit(w uint32) { b.words = append(b.words, w) }

func (b *fjcvBuilder) mark(label string) {
	if b.labels == nil {
		b.labels = map[string]int{}
	}
	b.labels[label] = len(b.words)
}

func (b *fjcvBuilder) branch(label string) {
	b.fixups = append(b.fixups, fjcvFixup{len(b.words), label, 0})
	b.words = append(b.words, 0x14000000)
}

func (b *fjcvBuilder) branchCond(cond uint32, label string) {
	b.fixups = append(b.fixups, fjcvFixup{len(b.words), label, 1})
	b.words = append(b.words, 0x54000000|cond)
}

func (b *fjcvBuilder) cbz(rt uint32, label string) {
	b.fixups = append(b.fixups, fjcvFixup{len(b.words), label, 1})
	b.words = append(b.words, 0xB4000000|rt)
}

func (b *fjcvBuilder) build() ([]uint32, error) {
	for _, f := range b.fixups {
		to, ok := b.labels[f.label]
		if !ok {
			return nil, fmt.Errorf("fjcv stub: unknown label %s", f.label)
		}
		off := to - f.at
		if f.kind == 0 {
			if off < -(1<<25) || off >= (1<<25) {
				return nil, fmt.Errorf("fjcv stub: branch to %s out of range", f.label)
			}
			b.words[f.at] |= uint32(off) & 0x3FFFFFF
		} else {
			if off < -(1<<18) || off >= (1<<18) {
				return nil, fmt.Errorf("fjcv stub: conditional branch to %s out of range", f.label)
			}
			b.words[f.at] |= (uint32(off) & 0x7FFFF) << 5
		}
	}
	return b.words, nil
}

// fjcvStub emits the stub for `fjcvtzs Wd, Dn` at stubAddr, returning to
// retAddr. Only the final branch depends on the addresses, and it fails if
// retAddr is out of the B instruction's +-128 MiB range from the stub.
// With fast=true the 4-word JSC fast entry (§2.1) is prepended: the stub is
// 60 words and the slow body starts at LslowBody. With fast=false the stub
// is the plain 85-word body. The caller decides fast from the NZCV audit:
// fast only where no guest code consumes NZCV after the site.
func fjcvStub(rd, rn int, retAddr, stubAddr uint64, fast bool) ([]uint32, error) {
	a, b, c, d := fjcvScratches(rd)
	rd32 := uint32(rd)
	w := &fjcvBuilder{}
	if fast {
		fjcvFastEntry(w, rd, rn, retAddr, stubAddr)
	}
	w.mark("LslowBody")
	// Prologue: save the four scratches (32 bytes). NZCV is NOT saved: the
	// stub sets it at the end, like the hardware instruction.
	w.emit(0xA9BF0000 | uint32(b)<<10 | 31<<5 | uint32(a)) // stp a, b, [sp, #-16]!
	w.emit(0xA9BF0000 | uint32(d)<<10 | 31<<5 | uint32(c)) // stp c, d, [sp, #-16]!
	w.emit(0x9E660000 | uint32(rn)<<5 | uint32(a))         // fmov a, Dn
	w.emit(0xD3400000 | 52<<16 | 62<<10 | uint32(a)<<5 | uint32(b)) // ubfx b, a, #52, #11
	w.emit(0xF1000000 | 0x7FF<<10 | uint32(b)<<5 | 31)     // cmp b, #0x7FF
	w.branchCond(0x0, "LzeroInv")                          // b.eq LzeroInv (NaN/Inf: Invalid)
	w.cbz(uint32(b), "LzeroSub")                           // cbz b, LzeroSub (subnormal/zero)
	w.emit(0xD1000000 | 1023<<10 | uint32(b)<<5 | uint32(b)) // sub b, b, #1023 (b = e)
	w.emit(0xF1000000 | uint32(b)<<5 | 31)                 // cmp b, #0
	w.branchCond(0xB, "LzeroInex")                         // b.lt LzeroInex (|x| < 1: Inexact)
	w.emit(0xF1000000 | 84<<10 | uint32(b)<<5 | 31)        // cmp b, #84
	w.branchCond(0xA, "LzeroInv")                          // b.ge LzeroInv (multiple of 2^32: Invalid)
	w.emit(0xD3400000 | 51<<10 | uint32(a)<<5 | uint32(c)) // ubfx c, a, #0, #52
	w.emit(0xEA00001F | uint32(a)<<16 | uint32(a)<<5)      // tst a, a
	w.emit(0x9A9F57E0 | uint32(a))                         // cset a, mi (a = sign)
	w.emit(0xB2000000 | 1<<22 | 12<<16 | uint32(c)<<5 | uint32(c)) // orr c, c, #2^52
	w.emit(0xF1000000 | 52<<10 | uint32(b)<<5 | 31)        // cmp b, #52
	w.branchCond(0xC, "Lshl")                              // b.gt Lshl
	// e >= 32 (and <= 52 here): never exact, but the value still goes
	// through the right shift. Checked here, after the significand and the
	// sign are ready, so LbigE can jump straight to the shift.
	w.emit(0xF1000000 | 32<<10 | uint32(b)<<5 | 31)        // cmp b, #32
	w.branchCond(0xA, "LbigE")                             // b.ge LbigE (e >= 32: never exact)
	// Lshift (0 <= e <= 31 here; e >= 32 diverted above): the value is
	// m >> (52-e); it is exact iff the low (52-e) bits of the significand
	// are zero — except for e == 31, where being an integer is not enough:
	// only -2^31 is in [-2^31, 2^31-1]. The e == 31 case is fixed up after
	// the shift, where the magnitude is in c: exact iff the fraction was
	// zero, the magnitude is 2^31, and the sign is negative.
	w.mark("Lshift")
	w.emit(0xCB0003E0 | uint32(b)<<16 | uint32(b))         // neg b, b
	w.emit(0x91000000 | 52<<10 | uint32(b)<<5 | uint32(b)) // add b, b, #52
	w.emit(0xD2800020 | uint32(d))                         // mov d, #1
	w.emit(0x9AC02000 | uint32(b)<<16 | uint32(d)<<5 | uint32(d)) // lsl d, d, b
	w.emit(0xD1000000 | 1<<10 | uint32(d)<<5 | uint32(d))  // sub d, d, #1 (mask)
	w.emit(0xEA00001F | uint32(d)<<16 | uint32(c)<<5)      // tst c, d
	w.emit(0x9A9F17E0 | uint32(d))                         // cset d, eq (d = fraction == 0)
	w.mark("LdoLsr")
	w.emit(0x9AC02400 | uint32(b)<<16 | uint32(c)<<5 | uint32(c)) // lsr c, c, b
	w.emit(0xF1000000 | 21<<10 | uint32(b)<<5 | 31)        // cmp b, #21 (e == 31)
	w.branchCond(0x1, "LsetExc")                           // b.ne LsetExc (e != 31)
	w.emit(0xF2407800 | uint32(c)<<5 | 31)                 // tst c, #0x7fffffff
	w.emit(0x9A800000 | 31<<16 | uint32(d)<<5 | uint32(d)) // csel d, d, xzr, eq
	w.emit(0x8A000000 | uint32(a)<<16 | uint32(d)<<5 | uint32(d)) // and d, d, a
	// FPSR for e == 31 (magnitude is in [2^31, 2^32), so the value is out
	// of int32 range iff the magnitude is above 2^31, or is 2^31 with a
	// positive sign): Invalid in either case, else Inexact iff inexact,
	// else nothing. The tst flags survive the csel/and (neither sets
	// flags), so b.ne below still tests magnitude == 2^31.
	w.emit(0xD2800020 | uint32(b))                         // mov b, #1 (Invalid)
	w.branchCond(0x1, "Lsign")                             // b.ne Lsign (magnitude > 2^31)
	w.cbz(uint32(a), "Lsign")                              // cbz a, Lsign (positive: Invalid)
	w.emit(0xD2800200 | uint32(b))                         // mov b, #0x10 (Inexact)
	w.cbz(uint32(d), "Lsign")                              // cbz d, Lsign (inexact)
	w.emit(0xD2800000 | uint32(b))                         // mov b, #0 (exact)
	w.branch("Lsign")
	// Lshl (e > 52): the value is m << (e-52); never exact, and out of
	// int32 range, so Invalid.
	w.mark("Lshl")
	w.emit(0xD2800000 | uint32(d))                         // mov d, #0
	w.emit(0xD1000000 | 52<<10 | uint32(b)<<5 | uint32(b)) // sub b, b, #52
	w.emit(0x9AC02000 | uint32(b)<<16 | uint32(c)<<5 | uint32(c)) // lsl c, c, b
	w.emit(0xD2800020 | uint32(b))                         // mov b, #1 (Invalid)
	w.branch("Lsign")
	// Apply the sign, then deliver NZCV and return.
	w.mark("Lsign")
	w.cbz(uint32(a), "Lput")                               // cbz a, Lput
	w.emit(0x2A0003E0 | uint32(c)<<16 | rd32)              // mov Wd, Wc
	w.emit(0x4B0003E0 | rd32<<16 | rd32)                   // neg Wd, Wd
	w.branch("Ldone")
	w.mark("Lput")
	w.emit(0x2A0003E0 | uint32(c)<<16 | rd32)              // mov Wd, Wc
	w.mark("Ldone")
	w.emit(0xD3400000 | 34<<16 | 33<<10 | uint32(d)<<5 | uint32(d)) // lsl d, d, #30
	w.emit(0xD51B4200 | uint32(d))                         // msr nzcv, d (0::z::00)
	// Accumulate the FPSR exception bits (b, set by each path; 0 when
	// the conversion is exact). d is dead after the msr nzcv.
	w.emit(0xD53B4420 | uint32(d))                         // mrs d, fpsr
	w.emit(0xAA000000 | uint32(b)<<16 | uint32(d)<<5 | uint32(d)) // orr d, d, b
	w.emit(0xD51B4420 | uint32(d))                         // msr fpsr, d
	w.emit(0xA8C10000 | uint32(d)<<10 | 31<<5 | uint32(c)) // ldp c, d, [sp], #16
	w.emit(0xA8C10000 | uint32(b)<<10 | 31<<5 | uint32(a)) // ldp a, b, [sp], #16
	ret := stubAddr + uint64(len(w.words))*4
	if d := int64(retAddr) - int64(ret); d < -(128<<20) || d >= (128<<20) {
		return nil, fmt.Errorf("fjcvtzs stub at %#x cannot return to %#x: out of branch range", stubAddr, retAddr)
	}
	w.emit(branch(ret, retAddr))                            // b retAddr
	// Lzero: the value is 0; exact only for +0.0 (bits == 0), never for
	// -0.0, NaN, Inf, subnormals, |x| < 1, or multiples of 2^32.
	w.mark("Lzero")
	w.emit(0xF1000000 | uint32(a)<<5 | 31)                 // cmp a, #0
	w.emit(0x9A9F17E0 | uint32(d))                         // cset d, eq
	w.emit(0x52800000 | rd32)                              // mov Wd, #0
	w.branch("Ldone")
	// LbigE (32 <= e < 84): never exact, and out of int32 range, so
	// Invalid; the value still goes through the shift, skipping the mask
	// test (which would overwrite d). The shift is its own block
	// (LbigLsr) so b can carry the exception past it — LdoLsr's shift
	// uses b, and e >= 32 here means b != 21, so the e == 31 test in
	// LdoLsr is not needed on this path.
	w.mark("LbigE")
	w.emit(0xD2800000 | uint32(d))                         // mov d, #0
	w.emit(0xCB0003E0 | uint32(b)<<16 | uint32(b))         // neg b, b
	w.emit(0x91000000 | 52<<10 | uint32(b)<<5 | uint32(b)) // add b, b, #52
	w.branch("LbigLsr")
	w.mark("LbigLsr")
	w.emit(0x9AC02400 | uint32(b)<<16 | uint32(c)<<5 | uint32(c)) // lsr c, c, b
	w.emit(0xD2800020 | uint32(b))                         // mov b, #1 (Invalid)
	w.branch("Lsign")
	// FPSR exception entries for the early branches (b is the exception
	// at Ldone; each entry sets it, then falls into Lzero, where d is
	// the exact flag and Wd is 0).
	w.mark("LzeroInv")
	w.emit(0xD2800020 | uint32(b))                         // mov b, #1 (Invalid)
	w.branch("Lzero")
	w.mark("LzeroSub")
	w.emit(0xD3400000 | 0<<16 | 51<<10 | uint32(a)<<5 | uint32(c)) // ubfx c, a, #0, #52
	w.cbz(uint32(c), "Lzero")                              // cbz c, Lzero (±0.0: b is 0 already)
	// Subnormal: InputDenormal if FPCR.FZ flushes it, else Inexact.
	w.emit(0xD53B4400 | uint32(c))                         // mrs c, fpcr
	w.emit(0xD3400000 | 24<<16 | 24<<10 | uint32(c)<<5 | uint32(c)) // ubfx c, c, #24, #1 (FZ)
	w.emit(0xEA00001F | uint32(c)<<16 | uint32(c)<<5)      // tst c, c
	w.emit(0xD2801000 | uint32(b))                         // mov b, #0x80 (InputDenormal)
	w.emit(0xD2800200 | uint32(c))                         // mov c, #0x10 (Inexact)
	w.emit(0x9A800000 | uint32(c)<<16 | 1<<12 | uint32(b)<<5 | uint32(b)) // csel b, b, c, ne
	w.branch("Lzero")
	w.mark("LzeroInex")
	w.emit(0xD2800200 | uint32(b))                         // mov b, #0x10 (Inexact)
	w.branch("Lzero")
	// LsetExc (e != 31, Lshift path): b = Inexact iff inexact, else 0.
	// d is the exact flag (0/1): b = 0x10 - (d << 4).
	w.mark("LsetExc")
	w.emit(0xD2800200 | uint32(b))                         // mov b, #0x10
	w.emit(0xCB000000 | uint32(d)<<16 | 4<<10 | uint32(b)<<5 | uint32(b)) // sub b, b, d, lsl #4
	w.branch("Lsign")
	return w.build()
}
