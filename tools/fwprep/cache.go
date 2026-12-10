// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"encoding/binary"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"runtime"
	"sort"
	"strings"
	"sync"
	"syscall"
)

// The shared cache, prepared for a host that maps it itself. ikernel maps the cache at its
// unslid base (slide 0) and runs arm64e code with the pointer-authentication keys off, so a
// signed pointer is the plain pointer. This does once, in place, what the kernel and dyld
// would do at every boot:
//
//   - applies slide info v5 with slide 0: every chained rebase becomes the raw pointer
//     (regular: value_add + offset | high8 << 56; auth: value_add + offset, no signature);
//   - rewrites `mrs xN, tpidrro_el0` to `mov xN, x18` in executable mappings (Linux keeps
//     TPIDRRO_EL0 at zero; ikernel keeps the guest's thread pointer in x18, which Apple's
//     ABI leaves to the platform);
//   - rewrites, by pattern in every executable mapping, the ARMv8.3 PAuth/JSCVT (and v8.4
//     LDAPUR/STLUR) instructions the Kryo 585 cannot execute (isa_rewrite.go);
//   - and makes the code patches below.
//
// The rebases are not idempotent: a file is prepared once, from the firmware's own.

const (
	pageAttrNoRebase = 0xFFFF
	mrsTpidrroMask   = 0xFFFFFFE0
	mrsTpidrro       = 0xD53BD060
	movFromX18       = 0xAA1203E0
)

type codePatch struct {
	addr   uint64
	expect []uint32
	words  []uint32
}

func branch(from, to uint64) uint32 { return 0x14000000 | uint32(((to-from)>>2)&0x3FFFFFF) }

// Code patches, by unslid address (a patch already made is left; expect, where given, is
// what must be there otherwise). New ones go here; `fwprep cache -patch-only` adds them to
// a prepared cache.
var codePatches = []codePatch{
	// QuartzCore: no Metal device exists, so the window server composites in software.
	// CA::WindowServer::AccelServer::renderer() becomes a jump to Server::sw_renderer()
	// (the CPU renderer every server carries); render_update/render_surface take whatever
	// renderer() returns. (Where the GPU's host runs, ikernel undoes this at load:
	// kernel/loader.cpp.)
	{0x184301BB4, []uint32{0xD503237F}, []uint32{branch(0x184301BB4, 0x1846713D8)}},
	// CAMetalContextCreate() waits 30 s for an IOAcceleratorES service: return NULL at once.
	{0x1846BA540, nil, []uint32{0xD2800000, 0xD65F03C0}},
}

var le = binary.LittleEndian

type mapping struct {
	addr, size, foff, sfoff, sfsize uint64
	initp                           uint32
}

func slideMappings(b []byte) []mapping {
	off, count := le.Uint32(b[0x138:]), le.Uint32(b[0x13c:])
	var out []mapping
	if off == 0 {
		return nil
	}
	for i := uint32(0); i < count; i++ {
		p := b[off+i*56:]
		out = append(out, mapping{addr: le.Uint64(p), size: le.Uint64(p[8:]), foff: le.Uint64(p[16:]),
			sfoff: le.Uint64(p[24:]), sfsize: le.Uint64(p[32:]), initp: le.Uint32(p[52:])})
	}
	return out
}

func plainMappings(b []byte) []mapping {
	off, count := le.Uint32(b[0x10:]), le.Uint32(b[0x14:])
	var out []mapping
	for i := uint32(0); i < count; i++ {
		p := b[off+i*32:]
		out = append(out, mapping{addr: le.Uint64(p), size: le.Uint64(p[8:]), foff: le.Uint64(p[16:]), initp: le.Uint32(p[28:])})
	}
	return out
}

func applySlideV5(b []byte, m mapping) (int, error) {
	s := b[m.sfoff:]
	version, pageSize, count := le.Uint32(s), le.Uint32(s[4:]), le.Uint32(s[8:])
	if version != 5 {
		return 0, fmt.Errorf("slide info v%d not handled (mapping at %#x)", version, m.addr)
	}
	valueAdd := le.Uint64(s[16:])
	fixed := 0
	for page := uint32(0); page < count; page++ {
		start := le.Uint16(s[24+page*2:])
		if start == pageAttrNoRebase {
			continue
		}
		loc := m.foff + uint64(page)*uint64(pageSize) + uint64(start)
		for {
			raw := le.Uint64(b[loc:])
			offset := raw & (1<<34 - 1)
			next := (raw >> 52) & 0x7FF
			var value uint64
			if raw>>63 != 0 {
				value = valueAdd + offset
			} else {
				value = (valueAdd + offset) | ((raw>>34)&0xFF)<<56
			}
			le.PutUint64(b[loc:], value)
			fixed++
			if next == 0 {
				break
			}
			loc += next * 8
		}
	}
	return fixed, nil
}

func rewriteTpidrroRange(b []byte, m mapping, start, end uint64) int {
	n := 0
	for off := start; off+4 <= end; off += 4 {
		if w := le.Uint32(b[off:]); w&mrsTpidrroMask == mrsTpidrro {
			le.PutUint32(b[off:], movFromX18|(w&0x1F))
			n++
		}
	}
	return n
}

func rewriteTpidrro(b []byte, m mapping) int {
	return rewriteTpidrroRange(b, m, m.foff, m.foff+m.size)
}

// scanChunkSize is the scan chunk: 64 MiB. A multiple of 4, so every chunk
// boundary falls on a word boundary relative to the mapping start and no
// 4-byte word is split across chunks — the parallel scan reads exactly the
// same words as the single-thread scan.
const scanChunkSize = 64 << 20

// scanChunks splits a mapping's file range into chunks of at most
// chunkSize bytes. chunkSize is rounded down to a multiple of 4 (at least
// 4), so every chunk starts on a word boundary relative to the mapping
// start; the chunks tile the mapping exactly once, with no gaps and no
// overlap, and the last chunk is clamped to the end of the mapping (a
// trailing partial word, if the size is not a multiple of 4, is skipped
// by the scan loop exactly as in the single-thread scan).
func scanChunks(m mapping, chunkSize uint64) [][2]uint64 {
	chunkSize &^= 3
	if chunkSize == 0 {
		chunkSize = 4
	}
	var out [][2]uint64
	for start := m.foff; start < m.foff+m.size; {
		end := start + chunkSize
		if end > m.foff+m.size {
			end = m.foff + m.size
		}
		out = append(out, [2]uint64{start, end})
		start = end
	}
	return out
}

// scanJob is one chunk of one executable mapping of one mapped cache file:
// the unit the scan pool runs. res is the job's own result slot (one slot
// per job, written only by the worker that runs it), so no lock is needed
// to collect the results.
type scanJob struct {
	b          []byte
	m          mapping
	start, end uint64
	opts       isaRewriteOptions
	res        *scanResult
}

type scanResult struct {
	tpidrro int
	counts  isaCounts
}

// runScanJobs runs the jobs on the one worker pool (`workers` goroutines,
// the same pool that used to prepare one file each) and waits for them
// all. The scan of a chunk is the tpidrro rewrite plus the ISA rewrite
// over that chunk's range; chunks are independent (each word is read and
// written by exactly one chunk), so the results add up to the
// single-thread scan. There is no second pool: this is the pool, and the
// slide and the code patches stay sequential in the caller.
func runScanJobs(jobs []scanJob) {
	if len(jobs) == 0 {
		return
	}
	next := make(chan scanJob)
	var wg sync.WaitGroup
	for i := 0; i < workers; i++ {
		wg.Add(1)
		go func() {
			defer wg.Done()
			for j := range next {
				j.res.tpidrro = rewriteTpidrroRange(j.b, j.m, j.start, j.end)
				j.res.counts = rewriteISARange(j.b, j.m, j.start, j.end, j.opts)
			}
		}()
	}
	for _, j := range jobs {
		next <- j
	}
	close(next)
	wg.Wait()
}

func applyCodePatches(b []byte) (int, error) {
	done := 0
	for _, p := range codePatches {
		for _, m := range plainMappings(b) {
			if p.addr < m.addr || p.addr >= m.addr+m.size {
				continue
			}
			off := m.foff + p.addr - m.addr
			same := true
			for i, w := range p.words {
				same = same && le.Uint32(b[off+uint64(i)*4:]) == w
			}
			if !same {
				for i, w := range p.expect {
					if have := le.Uint32(b[off+uint64(i)*4:]); have != w {
						return done, fmt.Errorf("patch at %#x: found %#x, not %#x", p.addr, have, w)
					}
				}
				for i, w := range p.words {
					le.PutUint32(b[off+uint64(i)*4:], w)
				}
			}
			done++
			break
		}
	}
	return done, nil
}

// mappedCacheFile is one cache file, mapped shared and writable, held open
// across the phases of prepareCache: the slide runs first (sequential, per
// file), then the parallel scan runs over all files' chunks, then the code
// patches (sequential, per file).
type mappedCacheFile struct {
	path string
	f    *os.File
	b    []byte
}

func (m *mappedCacheFile) close() {
	if m.b != nil {
		syscall.Munmap(m.b)
		m.b = nil
	}
	if m.f != nil {
		m.f.Close()
		m.f = nil
	}
}

func mapCacheFile(path string) (*mappedCacheFile, error) {
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return nil, err
	}
	info, err := f.Stat()
	if err != nil || info.Size() < 0x200 {
		f.Close()
		return nil, err
	}
	b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		f.Close()
		return nil, err
	}
	return &mappedCacheFile{path: path, f: f, b: b}, nil
}

// prepareCache prepares the cache files in dir in place and deletes what the device has no
// use for (the symbols, the atlas). Three phases, in the same order per file
// as before (slide, then scan, then code patches):
//
//   - Phase 1, sequential: map each file and apply slide info v5.
//   - Phase 2, the one worker pool: the scan (tpidrro + ISA rewrite) over
//     every executable mapping, in 64 MiB chunks (runScanJobs).
//   - Phase 3, sequential: the code patches, then unmap.
//
// The scan used to run single-thread inside prepareCacheFile, one file per
// worker; now the pool runs chunks of mappings instead, which keeps all
// `workers` busy even on the one big file (the subcaches are small and
// uneven). The first error is returned after every file has been visited,
// as before; progress counts files, as before.
func prepareCache(dir string, opts isaRewriteOptions, progress func(done, total int)) error {
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	sort.Strings(all)
	var files []string
	for _, p := range all {
		switch filepath.Ext(p) {
		case ".atlas", ".symbols", ".map":
			if err := os.Remove(p); err != nil {
				return err
			}
		default:
			files = append(files, p)
		}
	}
	var failure error
	done := 0
	report := func() {
		done++
		if progress != nil {
			progress(done, len(files))
		}
	}
	// Phase 1: slide, sequential. A file that is not a cache file or whose
	// slide fails is counted as done here and skipped from the scan.
	var open []*mappedCacheFile
	for _, p := range files {
		mf, err := mapCacheFile(p)
		if err != nil {
			if failure == nil {
				failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
			}
			report()
			continue
		}
		if !strings.HasPrefix(string(mf.b[:7]), "dyld_v1") {
			mf.close()
			report()
			continue
		}
		slideFailed := false
		for _, m := range slideMappings(mf.b) {
			if m.sfsize == 0 {
				continue
			}
			if _, err := applySlideV5(mf.b, m); err != nil {
				if failure == nil {
					failure = fmt.Errorf("%s: %w", filepath.Base(p), err)
				}
				slideFailed = true
				break
			}
		}
		if slideFailed {
			mf.close()
			report()
			continue
		}
		open = append(open, mf)
	}
	// Phase 2: the scan, on the one pool. Every executable mapping of
	// every open file, in 64 MiB chunks; each chunk writes only its own
	// words, so the results add up to the single-thread scan. The result
	// slots are allocated up front: taking &results[i] after an append
	// would break if the append reallocated the slice.
	var jobs []scanJob
	for _, mf := range open {
		for _, m := range plainMappings(mf.b) {
			if m.initp&4 == 0 { // not VM_PROT_EXECUTE
				continue
			}
			for _, c := range scanChunks(m, scanChunkSize) {
				jobs = append(jobs, scanJob{b: mf.b, m: m, start: c[0], end: c[1], opts: opts})
			}
		}
	}
	results := make([]scanResult, len(jobs))
	for i := range jobs {
		jobs[i].res = &results[i]
	}
	runScanJobs(jobs)
	// Phase 3: code patches, sequential, then unmap.
	for _, mf := range open {
		if _, err := applyCodePatches(mf.b); err != nil && failure == nil {
			failure = fmt.Errorf("%s: %w", filepath.Base(mf.path), err)
		}
		mf.close()
		report()
	}
	return failure
}

// mapFile gives fn the file, mapped shared and writable: what fn changes is the file's.
func mapFile(path string, fn func(b []byte) error) error {
	f, err := os.OpenFile(path, os.O_RDWR, 0)
	if err != nil {
		return err
	}
	defer f.Close()
	info, err := f.Stat()
	if err != nil || info.Size() < 0x200 {
		return err
	}
	b, err := syscall.Mmap(int(f.Fd()), 0, int(info.Size()), syscall.PROT_READ|syscall.PROT_WRITE, syscall.MAP_SHARED)
	if err != nil {
		return err
	}
	defer syscall.Munmap(b)
	return fn(b)
}

// patchCache makes the code patches alone, in a prepared cache: for a patch added since.
func patchCache(dir string, opts isaRewriteOptions) error {
	all, err := filepath.Glob(filepath.Join(dir, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	for _, p := range all {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		if err := mapFile(p, func(b []byte) error {
			if !strings.HasPrefix(string(b[:7]), "dyld_v1") {
				return nil
			}
			rewriteISA(b, opts)
			_, err := applyCodePatches(b)
			return err
		}); err != nil {
			return fmt.Errorf("%s: %w", filepath.Base(p), err)
		}
	}
	return nil
}

// cloneCache puts the firmware's cache files from src into dir, as clones where the file
// system has them (APFS: only the blocks the preparation changes take space), for
// prepareCache to prepare: the main file and its subcaches, not the symbols, the atlas or
// what other tools leave beside them (ipsw's .a2s).
var cacheFileName = regexp.MustCompile(`^dyld_shared_cache_arm64e(\.[0-9]+(\.dyld[a-z]+)?)?$`)

func cloneCache(src, dir string) error {
	all, err := filepath.Glob(filepath.Join(src, "dyld_shared_cache_arm64e*"))
	if err != nil {
		return err
	}
	if len(all) == 0 {
		return fmt.Errorf("no dyld_shared_cache_arm64e* in %s", src)
	}
	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	for _, p := range all {
		if !cacheFileName.MatchString(filepath.Base(p)) {
			continue
		}
		to := filepath.Join(dir, filepath.Base(p))
		os.Remove(to)
		if runtime.GOOS == "darwin" && exec.Command("cp", "-c", p, to).Run() == nil {
			continue
		}
		if err := copyFile(p, to); err != nil {
			return err
		}
	}
	return nil
}

func cacheCmd(args []string) error {
	fl := flag.NewFlagSet("cache", flag.ExitOnError)
	from := fl.String("from", "", "the firmware's cache directory, copied into DIR first (DIR is otherwise prepared in place)")
	patchOnly := fl.Bool("patch-only", false, "only the code patches, in a prepared DIR")
	// -target-lrcpc: the target host implements FEAT_LRCPC (the Kryo 585
	// does — p0probe measures `ldapr` passing on the POCO F3), so LDAPR is
	// left native instead of rewritten to the stronger LDAR. Default off:
	// without the flag the rewrite is kept, which is always safe.
	targetLRCPC := fl.Bool("target-lrcpc", false, "target host has RCpc: leave LDAPR native")
	fl.Parse(args)
	if fl.NArg() != 1 || (*from != "" && *patchOnly) {
		usage()
	}
	dir := fl.Arg(0)
	opts := isaRewriteOptions{hostLRCPC: *targetLRCPC}
	if *patchOnly {
		return patchCache(dir, opts)
	}
	if *from != "" {
		if err := cloneCache(*from, dir); err != nil {
			return err
		}
	}
	return prepareCache(dir, opts, func(done, total int) { fmt.Printf("progress %d %d\n", done, total) })
}
