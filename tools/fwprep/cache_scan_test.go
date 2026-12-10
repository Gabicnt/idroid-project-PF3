// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"bytes"
	"testing"
)

func TestScanChunks(t *testing.T) {
	// A range whose size is not a multiple of the chunk size, and whose
	// size is not a multiple of 4 either (trailing partial word).
	const start, end = 0x400, 0x400 + 0x103
	chunks := scanChunks(start, end, 64)
	if len(chunks) != 5 {
		t.Fatalf("scanChunks(0x103, 64) = %d chunks; want 5", len(chunks))
	}
	want := [][2]uint64{{0x400, 0x440}, {0x440, 0x480}, {0x480, 0x4C0}, {0x4C0, 0x500}, {0x500, 0x503}}
	for i, w := range want {
		if chunks[i] != w {
			t.Errorf("chunk %d = %#x; want %#x", i, chunks[i], w)
		}
	}
	// Every chunk starts on a word boundary relative to the range start.
	for i, c := range chunks {
		if (c[0]-start)%4 != 0 || (c[1]-start)%4 != 0 && c[1] != end {
			t.Errorf("chunk %d [%#x, %#x) is not 4-aligned relative to the range start", i, c[0], c[1])
		}
	}
	// The chunks tile the range exactly once: first start is the range
	// start, last end is the range end, contiguous, no gaps or overlap.
	if chunks[0][0] != start || chunks[len(chunks)-1][1] != end {
		t.Errorf("chunks do not cover [%#x, %#x): first %#x, last %#x", start, end, chunks[0][0], chunks[len(chunks)-1][1])
	}
	for i := 1; i < len(chunks); i++ {
		if chunks[i][0] != chunks[i-1][1] {
			t.Errorf("gap or overlap between chunk %d and %d: %#x != %#x", i-1, i, chunks[i-1][1], chunks[i][0])
		}
	}
	// A chunk size that is not a multiple of 4 is rounded down (65 -> 64),
	// and a size below one word becomes one word.
	if got := scanChunks(0, 0x100, 65); len(got) != 4 || got[0][1] != 64 {
		t.Errorf("scanChunks(size 0x100, 65) = %v; want 4 chunks of 64", got)
	}
	if got := scanChunks(0, 0x10, 3); len(got) != 4 || got[0][1] != 4 {
		t.Errorf("scanChunks(size 0x10, 3) = %v; want 4 chunks of 4", got)
	}
	// An empty range has no chunks.
	if got := scanChunks(0x400, 0x400, 64); len(got) != 0 {
		t.Errorf("scanChunks(empty) = %v; want none", got)
	}
}

func TestParallelScanMatchesSequential(t *testing.T) {
	// A synthetic dyld_v1 file with one executable mapping holding a
	// Mach-O image whose __text section is 0x400 bytes, scanned with a
	// chunk size of 64 bytes (16 chunks). The words are a mix of every
	// class, and the interesting ones sit exactly on chunk boundaries:
	// the last word of a chunk and the first word of the next.
	b, exec, _ := isaSectionImage(0x100)
	text := exec.foff + 0x1000

	// One word per slot, 0x100 words in the mapping.
	words := make([]uint32, 0x100)
	for i := range words {
		words[i] = 0xD503201F // nop: untouched
	}
	// A tpidrro rewrite at the very start and at the very end.
	words[0] = 0xD53BD060 // mrs x0, tpidrro_el0 -> mov x0, x18
	words[0xFF] = 0xD53BD06F // mrs x15, tpidrro_el0 -> mov x15, x18
	// Every class, straddling the chunk boundaries (chunk = 16 words).
	// Boundary 0/1 (word 15 -> 16):
	words[15] = 0xDAC10020 // pacia -> nop
	words[16] = 0x1E7E0009 // fjcvtzs: counted, unchanged
	// Boundary 1/2 (word 31 -> 32):
	words[31] = 0x9AC23020 // pacga: counted, unchanged
	words[32] = 0xF8BFC020 // ldapr -> ldar
	// Boundary 2/3 (word 47 -> 48):
	words[47] = 0xD9400020 // ldapur -> ldar
	words[48] = 0xD9000020 // stlur -> stlr
	// Boundary 3/4 (word 63 -> 64):
	words[63] = 0xD71F0801 // braa -> br
	words[64] = 0xF8200420 // ldraa -> ldr
	// Boundary 4/5 (word 79 -> 80):
	words[79] = 0xF8700420 // ldraa #-2048: counted, unchanged
	words[80] = 0xD9408020 // ldapur x0,[x1,#8]: counted, unchanged
	// Boundary 5/6 (word 95 -> 96):
	words[95] = 0xD53BD061 // mrs x1, tpidrro_el0 -> mov x1, x18
	words[96] = 0xDAC11020 // autia -> nop
	for i, w := range words {
		le.PutUint32(b[text+uint64(i*4):], w)
	}

	// Sequential reference: one pass over the __text section.
	seq := append([]byte(nil), b...)
	seqMappings, err := plainMappings(seq)
	if err != nil {
		t.Fatalf("plainMappings(seq): %v", err)
	}
	m := seqMappings[0]
	sections := isaSections(seq, m)
	if len(sections) != 1 {
		t.Fatalf("isaSections(seq) = %v; want one __text section", sections)
	}
	seqTpidrro := 0
	for _, s := range sections {
		seqTpidrro += rewriteTpidrroRange(seq, m, s[0], s[1])
	}
	seqCounts, err := rewriteISA(seq, isaRewriteOptions{})
	if err != nil {
		t.Fatalf("rewriteISA(seq): %v", err)
	}

	// Parallel scan: the same section in 64-byte chunks, through the pool.
	par := append([]byte(nil), b...)
	parMappings, err := plainMappings(par)
	if err != nil {
		t.Fatalf("plainMappings(par): %v", err)
	}
	m = parMappings[0]
	parSections := isaSections(par, m)
	if len(parSections) != 1 {
		t.Fatalf("isaSections(par) = %v; want one __text section", parSections)
	}
	var jobs []scanJob
	for _, s := range parSections {
		for _, c := range scanChunks(s[0], s[1], 64) {
			jobs = append(jobs, scanJob{b: par, m: m, start: c[0], end: c[1], opts: isaRewriteOptions{}})
		}
	}
	if len(jobs) != 16 {
		t.Fatalf("parallel jobs = %d; want 16", len(jobs))
	}
	// Result slots allocated up front: taking &results[i] after an append
	// would break if the append reallocated the slice.
	results := make([]scanResult, len(jobs))
	for i := range jobs {
		jobs[i].res = &results[i]
	}
	runScanJobs(jobs)
	parTpidrro := 0
	var parCounts isaCounts
	for _, r := range results {
		parTpidrro += r.tpidrro
		parCounts.add(r.counts)
	}
	if parTpidrro != seqTpidrro {
		t.Errorf("parallel tpidrro = %d; sequential = %d", parTpidrro, seqTpidrro)
	}
	if parCounts != seqCounts {
		t.Errorf("parallel counts = %+v; sequential = %+v", parCounts, seqCounts)
	}
	if !bytes.Equal(par, seq) {
		t.Errorf("parallel scan produced different bytes than the sequential scan")
		for i := range par {
			if par[i] != seq[i] {
				t.Errorf("first differing byte at %#x: parallel %#02x, sequential %#02x", i, par[i], seq[i])
				break
			}
		}
	}
	// The expected counts, for the record: 3 tpidrro, 2 pac, 1 brAuth,
	// 1 ldraa, 1 ldapr, 1 ldapur, 1 stlur, 1 fjcvtzs, 1 ldraaStub,
	// 1 pacga, 1 ldapurStub.
	if seqTpidrro != 3 {
		t.Errorf("sequential tpidrro = %d; want 3", seqTpidrro)
	}
	want := isaCounts{pac: 2, brAuth: 1, ldraa: 1, ldapr: 1, ldapur: 1, stlur: 1, fjcvtzs: 1, ldraaStub: 1, pacga: 1, ldapurStub: 1}
	if seqCounts != want {
		t.Errorf("sequential counts = %+v; want %+v", seqCounts, want)
	}
}
