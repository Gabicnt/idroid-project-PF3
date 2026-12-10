// SPDX-License-Identifier: GPL-3.0-or-later

package main

// Pattern rewrites for ARMv8.3 PAuth/JSCVT instructions (and v8.4 LDAPUR/STLUR)
// that the Kryo 585 (ARMv8.2, no jscvt/pauth) cannot execute, applied to every
// executable mapping of a shared cache file. This generalizes the address
// patches in codePatches: instead of a list of addresses, every word matching
// a pattern is rewritten, wherever it appears.
//
// The ikernel runs arm64e code with the pointer-authentication keys off, so a
// signed pointer is the plain pointer. With the keys off PAC/AUT/XPAC is the
// identity on the pointer register Xd (ARM ARM DDI 0487 J1.2.373: AddPACIA
// returns the pointer unchanged when the key is disabled) — the pointer is Xd,
// the modifier Xn is only mixed in, so the rewrite is NOP for every form,
// including Rd != Rn. (An earlier version rewrote PAC/AUT to MOV Rd, Rn when
// Rd != Rn; that is wrong: executed under qemu -cpu max, `pacia x0, x1` keeps
// x0's low bits and only changes the top bits, proving the pointer is Xd —
// MOV would have copied the modifier over the pointer. Otto's harness
// (tests/host/isa_rewrite_test.cpp) already expects NOP here.)
// PACGA is different: it is always enabled (J1.2.372, D8.10.3) and keyed,
// so there is no identity form. The exact hardware form (ARM ARM C6.2.305)
// puts the PAC of the low 32 bits in bits 63:32 and zeroes bits 31:0 —
// `eor wd, wn, wm; lsl xd, xd, #32` — two instructions, which do not fit a
// one-word rewrite. PACGA is therefore counted (isaPACGA) and left in
// place, like fjcvtzs: the SIGILL emulator (kernel/isa_emulate.*) computes
// the exact value, and the patch-on-first-trap stub emits the two
// instructions. (An earlier version rewrote PACGA to a 64-bit EOR; that
// was an approximation that let the low 32 bits of the modifier leak into
// the result. Verified against qemu -cpu max: the low 32 bits of a real
// PACGA result are zero, and `pacga x0, x1, sp` reads SP — Rm=31 is SP,
// Rn=31 is XZR; the assembler rejects `sp` as Rn.) LDAPR rewrites to the
// stronger LDAR only on hosts without RCpc (isaRewriteOptions.hostLRCPC
// leaves it native); LDAPUR/STLUR rewrite to LDAR/STLR only in their
// imm=0 plain W/X forms, which is always safe; every other real form is
// a stub class (see below), because it needs 2-3 instructions.
//
// The rewrite is idempotent: no rewritten word matches any pattern again,
// so running it over a prepared cache changes nothing. Three classes are
// counted but left unchanged here: fjcvtzs (needs a multi-instruction
// stub, Passo 3), ldraa/ldrab whose offset fits neither LDR nor LDUR (the
// SIGILL fallback covers them until a stub exists), and pacga (exact form
// needs two instructions; SIGILL + patch-on-first-trap cover it).
//
// LDAPR is gated on the target host: the Kryo 585 has RCpc (p0probe measures
// `ldapr` passing on the POCO F3), so on that host LDAPR executes natively
// with its exact RCpc semantics and must NOT be rewritten to the stronger
// LDAR (a needless pessimization of every RCpc load; see
// research/tradutor-auditoria.md §3.5 and research/tradutor-fastpaths.md §4).
// Hosts without LRCPC keep the LDAR rewrite, which is always safe. The gate
// is an explicit fwprep flag (`-target-lrcpc`): fwprep runs at preparation
// time, on a machine that is not the target, so the capability cannot be
// probed here — it comes from the p0probe result for the target device.

const nopWord = 0xD503201F

type isaRewriteOptions struct {
	// hostLRCPC: the target host implements FEAT_LRCPC (LDAPR executes
	// natively); leave LDAPR words untouched instead of rewriting to LDAR.
	hostLRCPC bool
}

type isaClass int

const (
	isaNone      isaClass = iota
	isaRewritten          // word was rewritten 1:1
	isaFJCvTZS            // fjcvtzs: counted, left for the Passo 3 stubs
	isaLDRAAStub          // ldraa/ldrab offset fits no 1:1 form: left for SIGILL
	isaLDAPRKept          // ldapr: left untouched, the target host has RCpc
	isaPACGA              // pacga: exact form needs 2 instructions: left for SIGILL
	isaLDAPURStub         // ldapur/stlur form with no 1:1 form: left for SIGILL
)

type isaCounts struct {
	pac, brAuth, ldraa, ldapr, ldapur, stlur int
	fjcvtzs, ldraaStub, pacga, ldapurStub    int
	// ldaprKept: LDAPR words left untouched because the target host has
	// RCpc (isaRewriteOptions.hostLRCPC). Not a rewrite, just observed.
	ldaprKept int
}

func (c isaCounts) totalRewritten() int {
	return c.pac + c.brAuth + c.ldraa + c.ldapr + c.ldapur + c.stlur
}

// add sums another counts into this one, field by field (the parallel
// scan adds the counts of one chunk at a time; the sum must equal the
// counts of the whole mapping scanned in one pass).
func (c *isaCounts) add(o isaCounts) {
	c.pac += o.pac
	c.brAuth += o.brAuth
	c.ldraa += o.ldraa
	c.ldapr += o.ldapr
	c.ldapur += o.ldapur
	c.stlur += o.stlur
	c.fjcvtzs += o.fjcvtzs
	c.ldraaStub += o.ldraaStub
	c.pacga += o.pacga
	c.ldapurStub += o.ldapurStub
	c.ldaprKept += o.ldaprKept
}

// rewriteISAWord rewrites one word, returning the replacement and its class.
// A word that matches nothing returns itself with isaNone.
func rewriteISAWord(w uint32, opts isaRewriteOptions) (uint32, isaClass) {
	// PAC/AUT/XPAC, data-processing 1 source: sub-op in bits 14:10.
	// The mask leaves bit 14 free so XPACI/XPACD (sub-op 16-17) match too.
	// Every form is NOP with the keys off: the pointer is Xd, and AddPAC/AUT
	// returns it unchanged (see the file comment); the modifier Xn is not
	// copied anywhere.
	if w&0xFFFF8000 == 0xDAC10000 {
		if subop := (w >> 10) & 0x1F; subop <= 17 {
			return nopWord, isaRewritten
		}
		return w, isaNone // sub-op 18-31 is unallocated: leave it alone
	}
	// PACGA: exact form needs two instructions (`eor wd, wn, wm; lsl xd,
	// xd, #32`), so it cannot be rewritten 1:1. Count it and leave it in
	// place for the SIGILL fallback / patch-on-first-trap stub.
	if w&0xFFE0FC00 == 0x9AC03000 {
		return w, isaPACGA
	}
	// BRAA/BLRAA/RETAA (+B, +Z) -> BR/BLR/RET. opc is bits 22:21.
	if w&0xFE9FF800 == 0xD61F0800 {
		rn := (w >> 5) & 0x1F
		switch (w >> 21) & 0x3 {
		case 0:
			return 0xD61F0000 | (rn << 5), isaRewritten
		case 1:
			return 0xD63F0000 | (rn << 5), isaRewritten
		case 2:
			return 0xD65F03C0, isaRewritten
		}
		return w, isaNone // opc 3 is ERET-like: not a branch-auth form
	}
	// LDRAA/LDRAB: signed 10-bit immediate in bit 22 (high bit) and bits
	// 20:12 (low 9 bits), scaled by 8; pre-index/writeback is bit 11, B key
	// is bit 23. 64-bit only. (The immediate is 10 bits, not 9: reading only
	// bits 20:12 mis-decodes offsets >= 2048 and <= -2056 — e.g. #4088 came
	// out as LDUR #-8 and #-4096 as LDR #0. Regression vectors below.)
	if w&0xFF200400 == 0xF8200400 {
		rt, rn := w&0x1F, (w>>5)&0x1F
		imm10 := int32(((w >> 22) & 0x1) << 9) | int32((w>>12)&0x1FF)
		if imm10&0x200 != 0 {
			imm10 -= 0x400
		}
		offset := int(imm10) * 8
		if w&0x800 != 0 { // pre-index: LDR pre-index takes simm9 -256..255
			if offset >= -256 && offset <= 255 {
				return 0xF8400C00 | (uint32(offset&0x1FF) << 12) | (rn << 5) | rt, isaRewritten
			}
			return w, isaLDRAAStub
		}
		if offset >= 0 && offset <= 32760 && offset%8 == 0 {
			return 0xF9400000 | (uint32(offset/8) << 10) | (rn << 5) | rt, isaRewritten
		}
		if offset >= -256 && offset <= 255 {
			return 0xF8400000 | (uint32(offset&0x1FF) << 12) | (rn << 5) | rt, isaRewritten
		}
		return w, isaLDRAAStub
	}
	// LDAPR -> LDAR (stronger ordering, safe) — unless the target host has
	// RCpc, where LDAPR runs natively with its exact semantics and the
	// rewrite would only pessimize it. 64- and 32-bit.
	if w&0xFFFFFC00 == 0xF8BFC000 || w&0xFFFFFC00 == 0xB8BFC000 {
		if opts.hostLRCPC {
			return w, isaLDAPRKept
		}
		rn, rt := (w>>5)&0x1F, w&0x1F
		if w&0x40000000 != 0 {
			return 0xC8DFFC00 | (rn << 5) | rt, isaRewritten
		}
		return 0x88DFFC00 | (rn << 5) | rt, isaRewritten
	}
	// LDAPUR/STLUR: the whole family (bits 29:24=011001, bits 11:10=00;
	// mask 0x3F200C00, the same the census uses). size is bits 31:30
	// (0=B, 1=H, 2=W, 3=X), opc is bits 23:22 (00 store, 01 load, 10
	// load SW, 11 load SB/SH), imm9 is bits 20:12, signed, unscaled
	// (-256..255). Only the imm=0 plain W/X forms rewrite 1:1 to
	// LDAR/STLR; every other real form is counted and left for the
	// SIGILL fallback / patch-on-first-trap stub, which needs 2-3
	// instructions (ADD + LDAR/STLR, plus an extension for the narrow
	// loads). Unallocated opc/size combinations (opc 10 with size != W,
	// opc 11 with size W/X) are data, not instructions: left alone.
	// In the 27.2.1 cache only 362 of 105,640 real forms are imm=0
	// plain W/X; the rest are stub class (see the census breakdown).
	if w&0x3F200C00 == 0x19000000 {
		size, opc := (w>>30)&0x3, (w>>22)&0x3
		if opc == 2 && size != 2 || opc == 3 && size >= 2 {
			return w, isaNone // unallocated form
		}
		imm9 := int32((w >> 12) & 0x1FF)
		if imm9&0x100 != 0 {
			imm9 -= 0x200
		}
		if imm9 == 0 && opc <= 1 && size >= 2 {
			rn, rt := (w>>5)&0x1F, w&0x1F
			if opc == 1 { // load
				if size == 3 {
					return 0xC8DFFC00 | (rn << 5) | rt, isaRewritten
				}
				return 0x88DFFC00 | (rn << 5) | rt, isaRewritten
			}
			if size == 3 {
				return 0xC89FFC00 | (rn << 5) | rt, isaRewritten
			}
			return 0x889FFC00 | (rn << 5) | rt, isaRewritten
		}
		return w, isaLDAPURStub
	}
	// FJCVTZS: counted here, rewritten by the Passo 3 stub pass.
	if w&0xFFFFFC00 == 0x1E7E0000 {
		return w, isaFJCvTZS
	}
	return w, isaNone
}

// inKeep reports whether the word at file offset off lies fully inside one of
// the keep ranges (see keepRanges in cache.go).
func inKeep(off uint64, keep [][2]uint64) bool {
	for _, r := range keep {
		if off >= r[0] && off+4 <= r[1] {
			return true
		}
	}
	return false
}

// rewriteISARange rewrites, in place, every pattern-rewritable instruction
// in [start, end) of mapping m (file offsets), and counts what it found.
// start and end are inside the mapping; a word is only touched when it
// lies whole inside the range. This is the unit the parallel scan runs:
// one chunk of one mapping. Chunks are independent — a rewrite reads and
// writes exactly one word, and no rewrite looks at a neighbouring word —
// so the counts of the chunks add up to the counts of the whole mapping
// and the final bytes are identical to the single-thread scan.
func rewriteISARange(b []byte, m mapping, start, end uint64, opts isaRewriteOptions, keep [][2]uint64) isaCounts {
	var counts isaCounts
	// Clamp the range to the file: a mapping whose range runs past the
	// end of a truncated file scans only the bytes that exist.
	if start > uint64(len(b)) {
		return counts
	}
	if end > uint64(len(b)) {
		end = uint64(len(b))
	}
	for off := start; off+4 <= end; off += 4 {
		if inKeep(off, keep) {
			continue
			}
		w := le.Uint32(b[off:])
		rw, class := rewriteISAWord(w, opts)
		switch class {
		case isaNone:
		case isaFJCvTZS:
			counts.fjcvtzs++
		case isaLDRAAStub:
			counts.ldraaStub++
		case isaPACGA:
			counts.pacga++
		case isaLDAPURStub:
			counts.ldapurStub++
		case isaLDAPRKept:
			counts.ldaprKept++
		case isaRewritten:
			le.PutUint32(b[off:], rw)
			switch {
			case w&0xFFFF8000 == 0xDAC10000:
				counts.pac++
			case w&0xFE9FF800 == 0xD61F0800:
				counts.brAuth++
			case w&0xFF200400 == 0xF8200400:
				counts.ldraa++
			case w&0xFFFFFC00 == 0xF8BFC000 || w&0xFFFFFC00 == 0xB8BFC000:
				counts.ldapr++
			case w&0xBFFFFC00 == 0x99400000:
				counts.ldapur++
			case w&0xBFFFFC00 == 0x99000000:
				counts.stlur++
			}
		}
	}
	return counts
}

// rewriteISA rewrites, in place, every pattern-rewritable instruction in the
// executable mappings of the cache file b, and counts what it found. It
// follows rewriteTpidrro's shape: one scan per mapping, word by word.
// Images in codeKeep (corecrypto: its FIPS self-test hashes its own __TEXT)
// are left alone — their PAuth instructions trap to the SIGILL emulator
// instead (see keepRanges in cache.go).
// (The parallel scan in cache.go runs rewriteISARange per chunk; this
// function is the single-thread reference — the two must agree exactly.)
// A truncated or corrupted mapping table is an error, not a partial scan.
func rewriteISA(b []byte, opts isaRewriteOptions) (isaCounts, error) {
	var counts isaCounts
	mappings, err := plainMappings(b)
	if err != nil {
		return counts, err
	}
	for _, m := range mappings {
		if m.initp&4 == 0 { // not VM_PROT_EXECUTE
			continue
		}
		counts.add(rewriteISARange(b, m, m.foff, m.foff+m.size, opts, keepRanges(b, m)))
	}
	return counts, nil
}
