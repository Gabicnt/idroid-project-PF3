// SPDX-License-Identifier: GPL-3.0-or-later

// Builds a guest process image: the shared cache, the commpages, the main executable and
// the initial stack dyld expects (KernelArgs).
#pragma once
#include <cstdint>

namespace idroid::loader {

struct SharedCache {
  uint64_t base = 0;   // mapped address of the first subcache header
  uint64_t size = 0;   // shared region size (end of the last mapping - base)
  uint64_t file_size = 0;  // size of the first cache file on the host (bounds the header reads)
  uint8_t uuid[16] = {};
  uint64_t dyld_entry = 0;  // dyldInCacheEntry
  uint64_t dyld_mh = 0;     // dyldInCacheMH
  uint64_t dev = 0, ino = 0;
  uint64_t dynamic_offset = 0, dynamic_size = 0;
};
extern SharedCache g_cache;

// (device, inode) -> guest path for the files the kernel opened itself (fsgetpath).
void register_file(uint64_t dev, uint64_t ino, const char* guest_path);
const char* known_path(uint64_t dev, uint64_t ino);

// Whether pc is inside a codeKeep image (kernel/codekeep.h): libcorecrypto
// and any image whose __TEXT is self-checked at run time. The ranges are
// computed once per map_shared_cache(); before the cache is mapped the
// answer is false.
bool in_codekeep_image(uint64_t pc);

// Maps every subcache found in the guest directory with the cache (resolved under the
// root). Fatal on failure.
// The guest directory of the firmware's shared cache (the OS cryptex's, or the System
// volume's where the firmware has no cryptex).
const char* shared_cache_dir();
void map_shared_cache(const char* guest_dir);

// Draws the per-boot boothash seed (once per ikernel boot; the value is
// inherited across fork, so every guest process in one boot hashes with the
// same seed). Called by main(); build_stack() calls it too as a fallback for
// callers that never went through main().
void init_boot_seed();
// Resets guest VM and prepares the shared cache for a fresh exec: when this process
// inherited pristine read-only/RX shared cache mappings, keeps them intact and only
// remaps the writable subcache data segments; otherwise performs a full vm::reset +
// map_shared_cache.
void reset_and_map_shared_cache(const char* guest_dir);

struct Image {
  uint64_t mh = 0;  // address of the image's mach_header_64
  uint64_t entry = 0;  // LC_UNIXTHREAD pc (dyld), slid
  uint64_t dev = 0, ino = 0;
};
// Maps /usr/lib/dyld (MH_DYLINKER) at a slide. Returns 0 or a Darwin errno.
int map_dylinker(const char* guest_path, Image* out);
// Rewrites `mrs xN, tpidrro_el0` to `mov xN, x18` in a writable code range.
void rewrite_tpidrro(uint64_t addr, uint64_t len);
// Maps a thin arm64/arm64e MH_EXECUTE. Returns 0 or a Darwin errno.
int map_executable(const char* guest_path, Image* out);

// Allocates the main thread's stack and writes KernelArgs:
//   [mh] [argc] argv... 0 envp... 0 apple... 0
// Returns the initial sp, or 0 when argv/envp do not fit the stack (E2BIG,
// V29) — the caller fails the exec instead of pushing below the mapping.
uint64_t build_stack(const Image& exe, const char* guest_path, int argc, const char* const* argv,
                     const char* const* envp, uint64_t* stack_lo, uint64_t* stack_hi, uint32_t main_thread_port);

}  // namespace idroid::loader
