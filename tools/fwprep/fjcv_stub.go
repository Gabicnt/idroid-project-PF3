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
// Validated by execution, three ways, in spikes/fjcv (tests/host/fjcv_test):
// 7244 cases (structured boundaries, NaN payloads, powers of two, 5000
// random bit patterns and magnitudes) — the assembly form of this sequence
// matches a C JS-ToInt32 reference on cortex-a76 and the hardware fjcvtzs
// on qemu -cpu max, 0 failures.
//
// The stub preserves everything the site's instruction would: all GPRs except
// Wd (the scratches are saved on the stack, as is NZCV — fjcvtzs itself does
// not touch the flags), all FP/SIMD registers (only Dn is read, via fmov),
// and SP (48 bytes of frame, 16-byte aligned throughout). It returns with a
// branch to retAddr, the instruction after the patched site. The site itself
// is patched with `b stub` by the patch pass (fjcvPatchSites, below).
//
// Scratch registers are picked from {x16, x17, x15, x14, x13, x12, x11, x10,
// x9}, skipping Rd — a scratch that aliases Rd would have its restore
// overwrite the result. x18 is never used: it is the guest's thread pointer.

const fjcvStubLen = 38 // words

// fjcvScratches picks the stub's three temporaries, none of them Rd.
func fjcvScratches(rd int) (a, b, c int) {
	var out []int
	for _, r := range []int{16, 17, 15, 14, 13, 12, 11, 10, 9} {
		if r != rd {
			out = append(out, r)
			if len(out) == 3 {
				break
			}
		}
	}
	return out[0], out[1], out[2]
}

// fjcvStub emits the stub for `fjcvtzs Wd, Dn` at stubAddr, returning to
// retAddr. The internal branches are position-independent; only the final
// branch depends on the addresses, and it fails if retAddr is out of the
// B instruction's +-128 MiB range from the stub.
func fjcvStub(rd, rn int, retAddr, stubAddr uint64) ([]uint32, error) {
	a, b, c := fjcvScratches(rd)
	d := uint32(rd)
	ret := stubAddr + 35*4
	if d := int64(retAddr) - int64(ret); d < -(128<<20) || d >= (128<<20) {
		return nil, fmt.Errorf("fjcvtzs stub at %#x cannot return to %#x: out of branch range", stubAddr, retAddr)
	}
	bcond := func(cond uint32, fromWord, toWord int) uint32 {
		off := uint32(toWord - fromWord)
		return 0x54000000 | (off << 5) | cond
	}
	return []uint32{
		0xA9BF0000 | uint32(b)<<10 | 31<<5 | uint32(a),          // stp a, b, [sp, #-16]!
		0xF81F0FE0 | uint32(c),                                  // str c, [sp, #-16]!
		0xD53B4200 | uint32(a),                                  // mrs a, nzcv
		0xF81F0FE0 | uint32(a),                                  // str a, [sp, #-16]!
		0x9E660000 | uint32(rn)<<5 | uint32(a),                  // fmov a, Dn
		0xD3400000 | 52<<16 | 62<<10 | uint32(a)<<5 | uint32(b), // ubfx b, a, #52, #11
		0xF1000000 | 0x7FF<<10 | uint32(b)<<5 | 31,              // cmp b, #0x7FF
		bcond(0x0, 7, 36),                                       // b.eq Lzero
		0xB4000000 | 28<<5 | uint32(b),                          // cbz b, Lzero
		0xD1000000 | 1023<<10 | uint32(b)<<5 | uint32(b),        // sub b, b, #1023
		0xF1000000 | uint32(b)<<5 | 31,                          // cmp b, #0
		bcond(0xB, 11, 36),                                      // b.lt Lzero
		0xF1000000 | 84<<10 | uint32(b)<<5 | 31,                 // cmp b, #84
		bcond(0xA, 13, 36),                                      // b.ge Lzero
		0xD3400000 | 51<<10 | uint32(a)<<5 | uint32(c),          // ubfx c, a, #0, #52
		0xEA00001F | uint32(a)<<16 | uint32(a)<<5,               // tst a, a
		0x9A9F57E0 | uint32(a),                                  // cset a, mi
		0xB2000000 | 1<<22 | 12<<16 | uint32(c)<<5 | uint32(c),  // orr c, c, #2^52
		0xF1000000 | 52<<10 | uint32(b)<<5 | 31,                 // cmp b, #52
		bcond(0xC, 19, 24),                                      // b.gt Lshl
		0xCB0003E0 | uint32(b)<<16 | uint32(b),                  // neg b, b
		0x91000000 | 52<<10 | uint32(b)<<5 | uint32(b),          // add b, b, #52
		0x9AC02400 | uint32(b)<<16 | uint32(c)<<5 | uint32(c),   // lsr c, c, b
		0x14000003,                                              // b Lsign
		0xD1000000 | 52<<10 | uint32(b)<<5 | uint32(b),          // sub b, b, #52
		0x9AC02000 | uint32(b)<<16 | uint32(c)<<5 | uint32(c),   // lsl c, c, b
		0xB4000000 | 4<<5 | uint32(a),                           // cbz a, Lput
		0x2A0003E0 | uint32(c)<<16 | d,                          // mov Wd, Wc
		0x4B0003E0 | d<<16 | d,                                  // neg Wd, Wd
		0x14000002,                                              // b Ldone
		0x2A0003E0 | uint32(c)<<16 | d,                          // mov Wd, Wc
		0xF8410400 | 31<<5 | uint32(a),                          // ldr a, [sp], #16
		0xD51B4200 | uint32(a),                                  // msr nzcv, a
		0xF8410400 | 31<<5 | uint32(c),                          // ldr c, [sp], #16
		0xA8C10000 | uint32(b)<<10 | 31<<5 | uint32(a),          // ldp a, b, [sp], #16
		branch(ret, retAddr),                                    // b retAddr
		0x52800000 | d,                                          // mov Wd, #0
		0x17FFFFFA,                                              // b Ldone
	}, nil
}
