// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"slices"
	"testing"
)

// Golden vectors: originals assembled by the cross-assembler (aarch64-linux-gnu-as),
// expected outputs from the reference implementation (ref.py, assembler-verified
// and executed under qemu cortex-a76 in the rewrite execution test).
var rewriteVectors = []struct {
	in, want uint32
	class    isaClass
	name     string
}{
	{0xDAC10020, 0xD503201F, isaRewritten, "pacia x0,x1"},
	{0xDAC10462, 0xD503201F, isaRewritten, "pacib x2,x3"},
	{0xDAC11020, 0xD503201F, isaRewritten, "autia x0,x1"},
	{0xDAC11CE6, 0xD503201F, isaRewritten, "autdb x6,x7"},
	{0xDAC10000, 0xD503201F, isaRewritten, "pacia x0,x0"},
	{0xDAC11000, 0xD503201F, isaRewritten, "autia x0,x0"},
	{0xDAC123E0, 0xD503201F, isaRewritten, "paciza x0"},
	{0xDAC143E0, 0xD503201F, isaRewritten, "xpaci x0"},
	{0xDAC147E0, 0xD503201F, isaRewritten, "xpacd x0"},
	{0xDAC14000, 0xD503201F, isaRewritten, "xpac form, sub-op 16"},
	{0xDAC13FE6, 0xD503201F, isaRewritten, "autdzb x6"},
	{0xD71F0801, 0xD61F0000, isaRewritten, "braa x0,x1"},
	{0xD73F0801, 0xD63F0000, isaRewritten, "blraa x0,x1"},
	{0xD65F0BFF, 0xD65F03C0, isaRewritten, "retaa"},
	{0xF8200420, 0xF9400020, isaRewritten, "ldraa x0,[x1]"},
	{0xF8201420, 0xF9400420, isaRewritten, "ldraa x0,[x1,#8]"},
	{0xF82FF420, 0xF943FC20, isaRewritten, "ldraa x0,[x1,#2040]"},
	// Regressão do imediato de 10 bits do LDRAA (2026-12-10): o imediato é
	// bit 22 + bits 20:12; ler só 9 bits trocava #4088 por LDUR #-8 e #-4096
	// por LDR #0. Os vetores antigos só iam até #2040 e não pegaram.
	{0xF83FF5EE, 0xF947FDEE, isaRewritten, "ldraa x14,[x15,#4088]"},
	{0xF83005EE, 0xF94401EE, isaRewritten, "ldraa x14,[x15,#2048]"},
	{0xF8FFE420, 0xF85F0020, isaRewritten, "ldrab x0,[x1,#-16]"},
	{0xF8201C20, 0xF8408C20, isaRewritten, "ldraa x0,[x1,#8]!"},
	{0xF87E0C20, 0xF8500C20, isaRewritten, "ldraa x0,[x1,#-256]!"},
	{0xF8BFC020, 0xC8DFFC20, isaRewritten, "ldapr x0,[x1]"},
	{0xB8BFC020, 0x88DFFC20, isaRewritten, "ldapr w0,[x1]"},
	{0xD9400020, 0xC8DFFC20, isaRewritten, "ldapur x0,[x1]"},
	{0x99400020, 0x88DFFC20, isaRewritten, "ldapur w0,[x1]"},
	{0xD9000020, 0xC89FFC20, isaRewritten, "stlur x0,[x1]"},
	{0x99000020, 0x889FFC20, isaRewritten, "stlur w0,[x1]"},
	// Regressão do bug da base LDAR/STLR (revisão do coordenador, 2026-12-10):
	// as bases antigas 0x...FC20 embutiam Rn=1, então Rn par (0, 2, ...) saía
	// com o registrador-base errado — ex.: ldapr x0,[x0] virava ldar x0,[x1].
	// Os vetores antigos só cobriam Rn=1 e não pegaram. Rn=0 e Rn=2 aqui.
	{0xF8BFC000, 0xC8DFFC00, isaRewritten, "ldapr x0,[x0]"},
	{0xF8BFC040, 0xC8DFFC40, isaRewritten, "ldapr x0,[x2]"},
	{0xB8BFC000, 0x88DFFC00, isaRewritten, "ldapr w0,[x0]"},
	{0xB8BFC040, 0x88DFFC40, isaRewritten, "ldapr w0,[x2]"},
	{0xD9400000, 0xC8DFFC00, isaRewritten, "ldapur x0,[x0]"},
	{0xD9400040, 0xC8DFFC40, isaRewritten, "ldapur x0,[x2]"},
	{0x99400000, 0x88DFFC00, isaRewritten, "ldapur w0,[x0]"},
	{0x99400040, 0x88DFFC40, isaRewritten, "ldapur w0,[x2]"},
	{0xD9000000, 0xC89FFC00, isaRewritten, "stlur x0,[x0]"},
	{0xD9000040, 0xC89FFC40, isaRewritten, "stlur x0,[x2]"},
	{0x99000000, 0x889FFC00, isaRewritten, "stlur w0,[x0]"},
	{0x99000040, 0x889FFC40, isaRewritten, "stlur w0,[x2]"},
}

func TestRewriteISAWord(t *testing.T) {
	for _, v := range rewriteVectors {
		got, class := rewriteISAWord(v.in, isaRewriteOptions{})
		if got != v.want || class != v.class {
			t.Errorf("%s: rewriteISAWord(%#08x) = %#08x, class %d; want %#08x, class %d",
				v.name, v.in, got, class, v.want, v.class)
		}
	}
}

func TestRewriteISAWordUnchanged(t *testing.T) {
	// Words no pattern may touch: plain NOP, the PAC hints (already NOPs),
	// ordinary loads/stores (including the rewrite targets themselves),
	// and an unallocated PAC sub-op (18), which the widened mask must not eat.
	unchanged := []struct {
		w    uint32
		name string
	}{
		{0xD503201F, "nop"},
		{0xD503229F, "paciasp (hint)"},
		{0xD503231F, "autiasp (hint)"},
		{0xF9400020, "ldr x0,[x1]"},
		{0xC8DFFC20, "ldar x0,[x1]"},
		{0xC89FFC20, "stlr x0,[x1]"},
		{0xD4001001, "svc #0x80"},
		{0xD65F03C0, "ret"},
		{0xD61F0000, "br x0"},
		{0xD53BD060, "mrs x0, tpidrro_el0"},
		{0x8B020020, "add x0, x1, x2"},
		{0xDAC14800, "pac sub-op 18 (unallocated)"},
		{0xD67F0800, "br-auth opc 3 (eret-like)"},
		{0x19800000, "ldapur opc 10 size B (unallocated)"},
		{0x59800000, "ldapur opc 10 size H (unallocated)"},
		{0xD9C00000, "ldapur opc 11 size X (unallocated)"},
	}
	for _, u := range unchanged {
		got, class := rewriteISAWord(u.w, isaRewriteOptions{})
		if got != u.w || class != isaNone {
			t.Errorf("%s: rewriteISAWord(%#08x) = %#08x, class %d; want unchanged, isaNone",
				u.name, u.w, got, class)
		}
	}
}

func TestRewriteISAWordStubClasses(t *testing.T) {
	// LDRAA offsets no 1:1 form fits: left for the SIGILL fallback.
	stubs := []struct {
		w    uint32
		name string
	}{
		{0xF8700420, "ldraa x0,[x1,#-2048]"},
		{0xF8220C20, "ldraa x0,[x1,#256]!"},
		{0xF82FFC20, "ldraa x0,[x1,#2040]!"},
		{0xF86005EE, "ldraa x14,[x15,#-4096]"},
		{0xF86FF5EE, "ldraa x14,[x15,#-2056]"},
	}
	for _, s := range stubs {
		got, class := rewriteISAWord(s.w, isaRewriteOptions{})
		if got != s.w || class != isaLDRAAStub {
			t.Errorf("%s: rewriteISAWord(%#08x) = %#08x, class %d; want unchanged, isaLDRAAStub",
				s.name, s.w, got, class)
		}
	}
	got, class := rewriteISAWord(0x1E7E0009, isaRewriteOptions{}) // fjcvtzs w0, d1
	if got != 0x1E7E0009 || class != isaFJCvTZS {
		t.Errorf("fjcvtzs: rewriteISAWord = %#08x, class %d; want unchanged, isaFJCvTZS", got, class)
	}
	// PACGA: exact form needs two instructions, so it is counted and left
	// in place (SIGILL fallback + patch-on-first-trap stub), not rewritten
	// to a 64-bit EOR.
	pacgas := []struct {
		w    uint32
		name string
	}{
		{0x9AC23020, "pacga x0,x1,x2"},
		{0x9ADF3020, "pacga x0,x1,sp"},
		{0x9AC2303F, "pacga x31,x1,x2"},
	}
	for _, p := range pacgas {
		got, class := rewriteISAWord(p.w, isaRewriteOptions{})
		if got != p.w || class != isaPACGA {
			t.Errorf("%s: rewriteISAWord(%#08x) = %#08x, class %d; want unchanged, isaPACGA",
				p.name, p.w, got, class)
		}
	}
}

func TestRewriteISAWordLDAPURStub(t *testing.T) {
	// Every LDAPUR/STLUR form with no 1:1 form (immediate != 0, or a
	// narrow/signed size) is counted and left for the SIGILL fallback /
	// patch-on-first-trap stub. Only imm=0 plain W/X rewrite 1:1 (covered
	// by the golden vectors above). Words verified with the NDK assembler.
	stubs := []struct {
		w    uint32
		name string
	}{
		{0xD9408020, "ldapur x0,[x1,#8]"},
		{0x995F0020, "ldapur w0,[x1,#-16]"},
		{0x59400020, "ldapurh w0,[x1]"},
		{0x59418020, "ldapurh w0,[x1,#24]"},
		{0x59C04020, "ldapursh w0,[x1,#4]"},
		{0x99808020, "ldapursw x0,[x1,#8]"},
		{0x19401020, "ldapurb w0,[x1,#1]"},
		{0x19DFE020, "ldapursb w0,[x1,#-2]"},
		{0xD94083E0, "ldapur x0,[sp,#8]"},
		{0xD9010020, "stlur x0,[x1,#16]"},
		{0x59002020, "stlurh w0,[x1,#2]"},
		{0x19003020, "stlurb w0,[x1,#3]"},
		{0xD91F83E0, "stlur x0,[sp,#-8]"},
	}
	for _, s := range stubs {
		got, class := rewriteISAWord(s.w, isaRewriteOptions{})
		if got != s.w || class != isaLDAPURStub {
			t.Errorf("%s: rewriteISAWord(%#08x) = %#08x, class %d; want unchanged, isaLDAPURStub",
				s.name, s.w, got, class)
		}
	}
}

func TestRewriteISAIdempotent(t *testing.T) {
	for _, v := range rewriteVectors {
		got, class := rewriteISAWord(v.want, isaRewriteOptions{})
		if got != v.want || class != isaNone {
			t.Errorf("%s: rewriting the rewritten word %#08x changed it to %#08x, class %d",
				v.name, v.want, got, class)
		}
	}
}

func TestRewriteISAWordLRCPC(t *testing.T) {
	// With hostLRCPC (the Kryo 585 — p0probe measures `ldapr` passing),
	// LDAPR is left native with its exact RCpc semantics, in both sizes and
	// for every base register; LDAPUR/STLUR still rewrite (the host lacks
	// them), as does everything else.
	opts := isaRewriteOptions{hostLRCPC: true}
	kept := []struct {
		w    uint32
		name string
	}{
		{0xF8BFC020, "ldapr x0,[x1]"},
		{0xB8BFC020, "ldapr w0,[x1]"},
		{0xF8BFC000, "ldapr x0,[x0]"},
		{0xF8BFC040, "ldapr x0,[x2]"},
	}
	for _, k := range kept {
		got, class := rewriteISAWord(k.w, opts)
		if got != k.w || class != isaLDAPRKept {
			t.Errorf("%s: rewriteISAWord(%#08x, lrcpc) = %#08x, class %d; want unchanged, isaLDAPRKept",
				k.name, k.w, got, class)
		}
	}
	stillRewritten := []struct {
		in, want uint32
		name     string
	}{
		{0xD9400020, 0xC8DFFC20, "ldapur x0,[x1]"},
		{0x99400020, 0x88DFFC20, "ldapur w0,[x1]"},
		{0xD9000020, 0xC89FFC20, "stlur x0,[x1]"},
		{0xDAC10020, 0xD503201F, "pacia x0,x1"},
	}
	for _, v := range stillRewritten {
		got, class := rewriteISAWord(v.in, opts)
		if got != v.want || class != isaRewritten {
			t.Errorf("%s: rewriteISAWord(%#08x, lrcpc) = %#08x, class %d; want %#08x, isaRewritten",
				v.name, v.in, got, class, v.want)
		}
	}
}

// isaSectionImage builds a minimal dyld_v1 file for the rewriteISA tests:
// one executable mapping holding a Mach-O image (header at the mapping
// start, one __TEXT segment with a single __text section of nwords words
// at file offset exec.foff+0x1000), and one non-executable mapping. The
// __text section is the only place rewriteISA looks: words under test go
// there, at text = exec.foff+0x1000. The image is named libobjc, not a
// codeKeep image.
func isaSectionImage(nwords int) (b []byte, exec, noexec mapping) {
	b = make([]byte, 0x3000)
	copy(b, "dyld_v1 ")
	le.PutUint32(b[0x10:], 0x200) // mappings offset
	le.PutUint32(b[0x14:], 2)     // mapping count
	exec = mapping{addr: 0x1000, size: 0x2000, foff: 0x400, initp: 4}
	noexec = mapping{addr: 0x3000, size: 0x40, foff: 0x2400, initp: 0}
	for i, m := range []mapping{exec, noexec} {
		base := uint64(0x200 + i*0x20)
		le.PutUint64(b[base:], m.addr)
		le.PutUint64(b[base+8:], m.size)
		le.PutUint64(b[base+16:], m.foff)
		le.PutUint32(b[base+28:], m.initp)
	}
	// Mach-O header at the executable mapping start.
	h := uint64(0x400)
	le.PutUint32(b[h:], machMagic64)
	le.PutUint32(b[h+4:], cpuTypeArm64)
	le.PutUint32(b[h+16:], 2) // ncmds
	le.PutUint32(b[h+20:], 152+88)
	lc := h + 32
	le.PutUint32(b[lc:], lcSegment64)
	le.PutUint32(b[lc+4:], 152)
	copy(b[lc+8:], "__TEXT")
	le.PutUint32(b[lc+64:], 1) // nsects
	sect := lc + 72
	copy(b[sect:], "__text")
	copy(b[sect+16:], "__TEXT")
	le.PutUint64(b[sect+32:], exec.addr+0x1000)
	le.PutUint64(b[sect+40:], uint64(nwords)*4)
	le.PutUint32(b[sect+64:], sectInstrPure|sectInstrSome)
	id := lc + 152
	le.PutUint32(b[id:], lcIDDylib)
	le.PutUint32(b[id+4:], 88)
	le.PutUint32(b[id+8:], 24) // the name's offset
	copy(b[id+24:], "/usr/lib/libobjc.A.dylib")
	return b, exec, noexec
}

func TestRewriteISALRCPCBuffer(t *testing.T) {
	// Same minimal dyld_v1 file as TestRewriteISABuffer, with LRCPC on:
	// the two LDAPR words stay, everything else rewrites as before.
	b, exec, _ := isaSectionImage(6)
	text := exec.foff + 0x1000

	words := []uint32{
		0xDAC10020, // pacia -> nop
		0xF8BFC020, // ldapr: kept (RCpc)
		0xB8BFC020, // ldapr w: kept (RCpc)
		0xD9400020, // ldapur -> ldar
		0xD9000020, // stlur -> stlr
		0x1E7E0009, // fjcvtzs: counted, unchanged
	}
	for i, w := range words {
		le.PutUint32(b[text+uint64(i*4):], w)
	}
	counts, err := rewriteISA(b, isaRewriteOptions{hostLRCPC: true})
	if err != nil {
		t.Fatalf("rewriteISA (lrcpc): %v", err)
	}
	want := isaCounts{pac: 1, ldapur: 1, stlur: 1, fjcvtzs: 1, ldaprKept: 2}
	if counts != want {
		t.Errorf("rewriteISA (lrcpc) counts = %+v; want %+v", counts, want)
	}
	if counts.totalRewritten() != 3 {
		t.Errorf("totalRewritten (lrcpc) = %d; want 3", counts.totalRewritten())
	}
	wantWords := []uint32{0xD503201F, 0xF8BFC020, 0xB8BFC020, 0xC8DFFC20, 0xC89FFC20, 0x1E7E0009}
	for i, w := range wantWords {
		if got := le.Uint32(b[text+uint64(i*4):]); got != w {
			t.Errorf("word %d = %#08x; want %#08x", i, got, w)
		}
	}
}
func TestRewriteISABuffer(t *testing.T) {
	// A minimal dyld_v1 file: one executable mapping holding a Mach-O
	// image with a __text section, and one non-executable mapping with
	// the same words. Only the __text section is scanned.
	b, exec, noexec := isaSectionImage(11)
	text := exec.foff + 0x1000

	words := []uint32{
		0xDAC10020, // pacia -> nop
		0x9AC23020, // pacga -> counted, unchanged
		0xD71F0801, // braa -> br
		0xF8200420, // ldraa -> ldr
		0xF8BFC020, // ldapr -> ldar
		0xD9400020, // ldapur -> ldar
		0xD9000020, // stlur -> stlr
		0x1E7E0009, // fjcvtzs: counted, unchanged
		0xF8700420, // ldraa #-2048: counted, unchanged
		0xD503201F, // nop: untouched
		0xD9408020, // ldapur x0,[x1,#8]: counted, unchanged
	}
	for i, w := range words {
		le.PutUint32(b[text+uint64(i*4):], w)
		le.PutUint32(b[noexec.foff+uint64(i*4):], w)
	}
	// A pacia-looking word in the same executable mapping but outside
	// any instruction section (right after __text): it must stay, the
	// scan only looks at instruction sections.
	le.PutUint32(b[text+uint64(len(words)*4):], 0xDAC10020)

	counts, err := rewriteISA(b, isaRewriteOptions{})
	if err != nil {
		t.Fatalf("rewriteISA: %v", err)
	}
	want := isaCounts{pac: 1, brAuth: 1, ldraa: 1, ldapr: 1, ldapur: 1, stlur: 1, fjcvtzs: 1, ldraaStub: 1, pacga: 1, ldapurStub: 1}
	if counts != want {
		t.Errorf("rewriteISA counts = %+v; want %+v", counts, want)
	}
	if counts.totalRewritten() != 6 {
		t.Errorf("totalRewritten = %d; want 6", counts.totalRewritten())
	}
	wantWords := []uint32{
		0xD503201F, 0x9AC23020, 0xD61F0000, 0xF9400020, 0xC8DFFC20, 0xC8DFFC20, 0xC89FFC20,
		0x1E7E0009, 0xF8700420, 0xD503201F, 0xD9408020,
	}
	for i, w := range wantWords {
		if got := le.Uint32(b[text+uint64(i*4):]); got != w {
			t.Errorf("__text word %d = %#08x; want %#08x", i, got, w)
		}
	}
	// The word outside any instruction section must be byte-identical.
	if got := le.Uint32(b[text+uint64(len(words)*4):]); got != 0xDAC10020 {
		t.Errorf("word past __text = %#08x; want %#08x (unchanged)", got, 0xDAC10020)
	}
	// The non-executable mapping must be byte-identical.
	for i, w := range words {
		if got := le.Uint32(b[noexec.foff+uint64(i*4):]); got != w {
			t.Errorf("non-executable mapping word %d = %#08x; want %#08x (unchanged)", i, got, w)
		}
	}
	// Second pass: idempotent over the whole buffer.
	counts2, err := rewriteISA(b, isaRewriteOptions{})
	if err != nil {
		t.Fatalf("second rewriteISA pass: %v", err)
	}
	if counts2.totalRewritten() != 0 || counts2.fjcvtzs != 1 || counts2.ldraaStub != 1 || counts2.pacga != 1 || counts2.ldapurStub != 1 {
		t.Errorf("second rewriteISA pass = %+v; want no rewrites, same counts", counts2)
	}
}

func TestRewriteISAKeepsCorecrypto(t *testing.T) {
	// The pattern rewrite must leave corecrypto alone: its FIPS self-test
	// hashes its own __TEXT and fails on any change (see codeKeep in
	// cache.go). The same image under another name is rewritten. The test
	// asserts only that something changes (or nothing does), not the exact
	// rewritten words, so it survives the PAC/LDRAA fixes of later commits.
	for _, name := range []string{"/usr/lib/system/libcorecrypto.dylib", "/usr/lib/libobjc.A.dylib"} {
		img, m := pauthImage(name)
		b := make([]byte, m.foff+m.size)
		copy(b, "dyld_v1 ")
		le.PutUint32(b[0x10:], 0x200) // plain mappings offset
		le.PutUint32(b[0x14:], 1)     // mapping count
		le.PutUint64(b[0x200:], m.addr)
		le.PutUint64(b[0x208:], m.size)
		le.PutUint64(b[0x210:], m.foff)
		le.PutUint32(b[0x21C:], m.initp)
		copy(b[m.foff:], img[m.foff:])
		before := words(b, m.foff+0x1000, m.foff+0x1004, m.foff+0x2000)
		counts, err := rewriteISA(b, isaRewriteOptions{})
		if err != nil {
			t.Fatalf("rewriteISA: %v", err)
		}
		after := words(b, m.foff+0x1000, m.foff+0x1004, m.foff+0x2000)
		if name == "/usr/lib/system/libcorecrypto.dylib" {
			if counts.totalRewritten() != 0 || !slices.Equal(before, after) {
				t.Errorf("corecrypto: rewriteISA rewrote %v, words changed %#08x -> %#08x", counts, before, after)
			}
		} else if counts.totalRewritten() == 0 || slices.Equal(before, after) {
			t.Errorf("control image: rewriteISA rewrote nothing, want the retab/pacia rewritten")
		} else if after[2] != before[2] {
			// The __const word looks like a pacia but lives in a data
			// section: the section-scoped scan must leave it alone.
			t.Errorf("control image: __const word changed %#08x -> %#08x; want unchanged", before[2], after[2])
		}
	}
}
