// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the IOSurface stride hardening (brecha #21): layout()
// rejects a surface whose bytes_per_row cannot hold a row of pixels
// (bytes_per_row < width * bytes_per_element, per plane), and span_fits()
// is the second net the panel link uses before reading a frame. Links the
// real kernel/iosurface.cpp; the rest of the kernel is stubs below. layout()
// is a pure function of Props (no global state), so it runs on the build
// machine (x86_64) with the system compiler; the aarch64 path is proven by
// the NDK build in test-surface-local.sh.
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "../../kernel/hostlink.h"
#include "../../kernel/iosurface.h"
#include "../../kernel/log.h"
#include "../../kernel/mig.h"
#include "../../kernel/shm.h"

namespace idroid {
// Minimal stubs: the test only needs logf/fatal to link (fatal is never hit
// on a passing run) and the kernel pieces iosurface.cpp calls that are not
// linked here. layout() itself touches none of them; they only have to
// exist for the linker.
uint32_t g_log_mask = 0;
char g_log_only[256] = {};
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  std::abort();
}
namespace gpu {
bool surface_ram(int*, uint64_t*) { return false; }
void surface_lock(uint32_t, bool) {}
bool surface_gone(uint32_t) { return true; }
}  // namespace gpu
namespace proc {
// The lossless-format refusal logs the requesting program; the test
// never takes that path, but the symbols must link.
int32_t self_pid() { return 1; }
}  // namespace proc
char g_exe_path[1024] = {};
namespace vm {
uint64_t allocate(uint64_t, uint64_t, uint64_t) { return 0; }
void release(uint64_t, uint64_t) {}
}  // namespace vm
namespace shm {
void* alloc(uint64_t) { return nullptr; }
void Lock::lock() {}
void Lock::unlock() {}
}  // namespace shm
namespace path {
const char* shm_dir() { return "/tmp"; }
}  // namespace path
namespace ipc {
uint32_t kobject_port(mig::Kobj, uint64_t) { return 0; }
mig::Kobj kobject_of(uint32_t, uint64_t*) { return mig::Kobj::kNone; }
}  // namespace ipc
}  // namespace idroid

using namespace idroid;

static int failures = 0;
static int checks = 0;
#define CHECK(cond, ...) do { \
  ++checks; \
  if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

// A plain BGRA surface, the way the creation dictionary fills Props:
// width/height set, pixel_format BGRA, everything else 0 (derive it).
static iosurface::Props bgra(uint64_t w, uint64_t h) {
  iosurface::Props p{};
  p.width = w;
  p.height = h;
  p.pixel_format = 0x42475241;  // BGRA
  return p;
}

int main() {
  // 1. A normal 1170x2532 BGRA surface, stride derived: bytes_per_row is
  // align(1170*4, 64) = 4736 and the allocation covers it.
  {
    iosurface::Props p = bgra(1170, 2532);
    CHECK(iosurface::layout(p), "normal BGRA surface should be accepted");
    CHECK(p.bytes_per_row == 4736, "derived stride should be 4736, got %llu",
          (unsigned long long)p.bytes_per_row);
    // alloc_size is stride*height rounded up to a page (vm::round_up at the
    // end of layout()): 4736*2532 = 11991552 -> 11993088.
    CHECK(p.alloc_size == 11993088, "alloc_size should be stride*height rounded up to a page, got %llu",
          (unsigned long long)p.alloc_size);
    CHECK(hostlink::span_fits(1170, 2532, p.bytes_per_row, p.alloc_size, 4),
          "the derived picture should fit its allocation");
  }
  // 2. The Ravi example: 1170x2532 with IOSurfacePlaneBytesPerRow = 4.
  // The old layout() accepted it and allocated ~10 KB; the scan then read
  // ~11.8 MB past it. Now the surface is rejected at creation.
  {
    iosurface::Props p = bgra(1170, 2532);
    p.bytes_per_row = 4;
    CHECK(!iosurface::layout(p), "stride 4 on a 1170-wide surface should be rejected");
  }
  // 3. A stride exactly one row wide (width*4, unaligned) is accepted — the
  // rule is a minimum, not an alignment — and one byte short is rejected.
  {
    iosurface::Props p = bgra(1170, 2532);
    p.bytes_per_row = 1170 * 4;
    CHECK(iosurface::layout(p), "stride exactly width*4 should be accepted");
    // 4680*2532 = 11849760, rounded up to a page = 11862016.
    CHECK(p.alloc_size == 11862016, "alloc_size should follow the given stride (page-rounded), got %llu",
          (unsigned long long)p.alloc_size);
    iosurface::Props q = bgra(1170, 2532);
    q.bytes_per_row = 1170 * 4 - 1;
    CHECK(!iosurface::layout(q), "stride one byte short of a row should be rejected");
  }
  // 4. A planar YUV 420v surface (auto-derived planes): the luma plane is
  // 640x480 with 1 byte per element, the chroma plane 320x240 with 2.
  // Both strides are derived per plane and the surface is accepted.
  {
    iosurface::Props p{};
    p.width = 640;
    p.height = 480;
    p.pixel_format = 0x34323076;  // 420v
    CHECK(iosurface::layout(p), "planar 420v surface should be accepted");
    CHECK(p.plane_count == 2, "420v should derive 2 planes, got %u", p.plane_count);
    CHECK(p.planes[0].bytes_per_row == 640, "luma stride should be 640, got %llu",
          (unsigned long long)p.planes[0].bytes_per_row);
    CHECK(p.planes[1].bytes_per_row == 640, "chroma stride should be 640, got %llu",
          (unsigned long long)p.planes[1].bytes_per_row);
  }
  // 5. The same 420v surface with a bad chroma stride (639 < 320*2) is
  // rejected — the check is per plane, with that plane's width and bytes
  // per element, not the surface's. A bad luma stride is rejected too.
  {
    iosurface::Props p{};
    p.width = 640;
    p.height = 480;
    p.pixel_format = 0x34323076;
    p.plane_count = 2;
    p.planes[0] = {640, 480, 0, 640, 0, 1, 1, 1};
    p.planes[1] = {320, 240, 0, 639, 0, 2, 1, 1};
    CHECK(!iosurface::layout(p), "chroma stride 639 (< 320*2) should be rejected");
    iosurface::Props q{};
    q.width = 640;
    q.height = 480;
    q.pixel_format = 0x34323076;
    q.plane_count = 2;
    q.planes[0] = {640, 480, 0, 639, 0, 1, 1, 1};
    q.planes[1] = {320, 240, 0, 640, 0, 2, 1, 1};
    CHECK(!iosurface::layout(q), "luma stride 639 (< 640*1) should be rejected");
    // And the same surface with correct per-plane strides passes — this is
    // the regression guard for the planar risk (a surface-wide rule would
    // have demanded 640*2 on the chroma plane and rejected it).
    iosurface::Props r{};
    r.width = 640;
    r.height = 480;
    r.pixel_format = 0x34323076;
    r.plane_count = 2;
    r.planes[0] = {640, 480, 0, 640, 0, 1, 1, 1};
    r.planes[1] = {320, 240, 0, 640, 0, 2, 1, 1};
    CHECK(iosurface::layout(r), "420v with correct per-plane strides should be accepted");
  }
  // 6. Overflow: a width whose row does not fit in a u64, and a height
  // whose size does not fit, are both rejected instead of wrapping small
  // and passing the 2 GiB cap.
  {
    iosurface::Props p = bgra(1ull << 62, 1);
    CHECK(!iosurface::layout(p), "width 2^62 with 4 bytes per element should be rejected (overflow)");
    iosurface::Props q = bgra(100, 1ull << 60);
    q.bytes_per_row = 468;
    CHECK(!iosurface::layout(q), "stride*height overflowing a u64 should be rejected");
  }
  // 7. The 2 GiB cap still applies: a surface whose allocation is over it
  // is rejected even with a valid stride.
  {
    iosurface::Props p = bgra(30000, 30000);
    CHECK(!iosurface::layout(p), "allocation over 2 GiB should be rejected");
    iosurface::Props q = bgra(8192, 8192);
    CHECK(iosurface::layout(q), "8192x8192 BGRA (256 MiB) should be accepted");
  }
  // 8. span_fits(), the net scan()/scan_tiles() use: exact fit passes, one
  // byte short fails, a small stride fails, and an overflowing span fails.
  {
    CHECK(hostlink::span_fits(640, 480, 2560, 1228800, 4), "exact fit should pass");
    CHECK(!hostlink::span_fits(640, 480, 2560, 1228799, 4), "one byte short should fail");
    CHECK(!hostlink::span_fits(1170, 2532, 4, 10000, 4), "small stride should fail");
    CHECK(hostlink::span_fits(640, 1, 2560, 2560, 4), "one row should fit in one row");
    CHECK(!hostlink::span_fits(640, 1, 2560, 2559, 4), "one row one byte short should fail");
    CHECK(!hostlink::span_fits(10, 100, UINT64_MAX, UINT64_MAX, 4), "overflowing span should fail");
    CHECK(hostlink::span_fits(10, 100, 40, 4000, 4), "small picture should fit");
  }

  // 9. The surface RAM's budget (gpu/host/gpu-host.cpp's default, 256 MiB, and
  // Gpu.SURFACE_RAM_MIB): a surface's part of it is its allocation plus one
  // state page (kernel/iosurface.cpp's kStatePage). A full-screen 1170x2532
  // BGRA surface (§1) costs 11993088 + 4096 bytes, so 256 MiB holds 22 of
  // them and not 23. The Home screen and one app's layers, tiles and
  // front/back buffers at a heavy peak are ~150-200 MiB, some 13-17 such
  // surfaces; 22 leaves room for the surfaces a burst leaves dying (a dead
  // in-RAM surface keeps its part until the GPU is done with it), and past
  // the budget a surface takes a file of its own instead of breaking the boot.
  {
    iosurface::Props p = bgra(1170, 2532);
    CHECK(iosurface::layout(p), "budget: the full-screen surface should lay out");
    const uint64_t full = p.alloc_size + 4096;
    const uint64_t budget = 256ull << 20;
    CHECK(22 * full < budget, "256 MiB should hold 22 full-screen surfaces");
    CHECK(23 * full > budget, "256 MiB should not hold 23 full-screen surfaces");
    CHECK(17 * full < budget, "256 MiB should hold a heavy peak of 17 full-screen surfaces");
  }

  std::printf("surfacetest: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
