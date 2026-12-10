// SPDX-License-Identifier: GPL-3.0-or-later

// batchtest: the socket batching (kBatch), on the host.
//
// Drives Host::serve() over a socketpair and plays the guest: it sends
// batches of calls and checks the replies come back whole, in order, and
// with each call's own result — a call that fails does not stop the others —
// and that a broken batch closes only its connection, never the host.
//
// Host-only: no device, no GPU, no adb. gpu-host.cpp is compiled in with its
// main renamed; the library's six calls are stubs, and the test reaches the
// host's privates through `private` redefined as `public` — test-only, and
// only after every header gpu-host.cpp includes is already included, so the
// redefinition touches gpu-host.cpp alone.
//
// Build and run from the worktree root ($NDK is the Android NDK, for
// display_out.hpp's <android/...> headers; the NDK dir comes after the
// system's, so the host's own libc headers still win):
//
//   g++ -std=c++17 -O2 -g -Wall -Wextra -Wno-unused-parameter
//     -I work/src/reims-vgpu/crates/reims-vgpu-c/include
//     -I work/src/reims-vgpu/crates/reims-vgpu-graphics/include
//     -I work/src/reims-vgpu/guest/kext/src -I kernel -I gpu/host
//     -idirafter "$NDK/toolchains/llvm/prebuilt/linux-x86_64/sysroot/usr/include"
//     gpu/host/batchtest.cpp -o /tmp/batchtest -lpthread -ldl && /tmp/batchtest

#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unwind.h>

// The NDK's nullability annotations come from bionic's <sys/cdefs.h>; the
// host's does not define them, so they are empty here.
#ifndef _Nonnull
#define _Nonnull
#define _Nullable
#define _Null_unspecified
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "reims_graphics_wire.h"
#include "reims_vgpu.h"

#include "RgfxContextSlots.hpp"
#include "RgfxFeatures.hpp"
#include "RgfxIdChunks.hpp"
#include "RgfxQueuePublish.hpp"
#include "RgfxRegionSpans.hpp"
#include "RgfxSharedEventPorts.hpp"
#include "RgfxSubmitGate.hpp"
#include "RgfxUserClientABI.hpp"

#include "gpu_link.h"

#include "display_out.hpp"

// The library's calls, stubbed: this test has no device and no GPU.
extern "C" {
void rvg_android_set_native_window(void*) {}
RvgStatus rvg_graphics_device_create(const RvgGraphicsDeviceConfig*, RvgGraphicsDevice**) {
  return RVG_OK;
}
void* rvg_graphics_device_region(const RvgGraphicsDevice*, uint64_t*) { return nullptr; }
uint32_t rvg_graphics_device_mmio_read(RvgGraphicsDevice*, uint64_t) { return 0; }
void rvg_graphics_device_mmio_write_taking(RvgGraphicsDevice*, uint64_t, uint32_t) {}
// The SIGTERM quiesce (upstream #22): the host never starts here, so the
// quiesce never runs; the stub only satisfies the link.
bool rvg_quiesce_for_exit(uint64_t) { return false; }

// mediandk, stubbed: DisplayOut's methods are compiled in but never run.
void AHardwareBuffer_describe(const AHardwareBuffer*, AHardwareBuffer_Desc*) {}
int AHardwareBuffer_sendHandleToUnixSocket(const AHardwareBuffer*, int) { return 0; }
int AHardwareBuffer_getId(const AHardwareBuffer*, uint64_t*) { return 0; }
media_status_t AImageReader_getWindow(AImageReader*, ANativeWindow**)  { return static_cast<media_status_t>(0); }
media_status_t AImageReader_setImageListener(AImageReader*, AImageReader_ImageListener*)  { return static_cast<media_status_t>(0); }
media_status_t AImageReader_newWithUsage(int32_t, int32_t, int32_t, uint64_t, int32_t, AImageReader**) {
  return static_cast<media_status_t>(0);
}
media_status_t AImageReader_acquireNextImageAsync(AImageReader*, AImage**, int*)  { return static_cast<media_status_t>(0); }
void AImage_delete(AImage*) {}
media_status_t AImage_getHardwareBuffer(const AImage*, AHardwareBuffer**) { return static_cast<media_status_t>(0); }
}  // extern "C"

#define private public
#define protected public
#define main gpu_host_main
#include "gpu-host.cpp"
#undef private
#undef protected
#undef main

namespace {

int failures = 0;

void check(bool ok, const char* what) {
  printf("%s: %s\n", ok ? "ok" : "FAIL", what);
  fflush(stdout);
  if (!ok) failures++;
}

// The fake region: 1 MiB, enough for the device info the kHello answer copies.
constexpr uint64_t kRegionSize = 1024 * 1024;

// A kHello answer's Record, as gpu-host.cpp builds it: the test mirrors the
// struct instead of reaching for the host's own, so the layout it checks is
// written out here.
struct HelloRecord {
  uint32_t magic;
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;
  uint64_t taken;
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t reserved;
};

gpulink::Request make_rq(uint32_t op) {
  gpulink::Request rq = {};
  rq.magic = gpulink::kMagic;
  rq.op = op;
  return rq;
}

// A batch packet: the BatchHeader, then one Request per call, in order.
std::vector<uint8_t> make_batch(const std::vector<gpulink::Request>& subs) {
  gpulink::BatchHeader bh = {};
  bh.magic = gpulink::kMagic;
  bh.op = gpulink::kBatch;
  bh.count = static_cast<uint32_t>(subs.size());
  std::vector<uint8_t> bytes(sizeof bh + subs.size() * sizeof(gpulink::Request));
  memcpy(bytes.data(), &bh, sizeof bh);
  if (!subs.empty()) memcpy(bytes.data() + sizeof bh, subs.data(), subs.size() * sizeof(gpulink::Request));
  return bytes;
}

struct BatchReply {
  gpulink::BatchHeader header = {};
  std::vector<gpulink::Reply> replies;
  std::vector<std::vector<uint8_t>> struct_outs;
};

// Parses one batch reply: the header, then `count` (Reply + struct_out) pairs.
bool parse_batch_reply(const std::vector<uint8_t>& bytes, BatchReply* out) {
  if (bytes.size() < sizeof(gpulink::BatchHeader)) return false;
  memcpy(&out->header, bytes.data(), sizeof out->header);
  size_t at = sizeof out->header;
  for (uint32_t i = 0; i < out->header.count; ++i) {
    if (at + sizeof(gpulink::Reply) > bytes.size()) return false;
    gpulink::Reply rp = {};
    memcpy(&rp, bytes.data() + at, sizeof rp);
    at += sizeof rp;
    if (at + rp.struct_out_size > bytes.size()) return false;
    out->replies.push_back(rp);
    out->struct_outs.emplace_back(bytes.begin() + at, bytes.begin() + at + rp.struct_out_size);
    at += rp.struct_out_size;
  }
  return at == bytes.size();
}

// One connection to the host: a socketpair, the host's serve() on a thread
// on one end, the test driving the other as the guest.
struct Conn {
  explicit Conn(Host* h) {
    int pair[2] = {-1, -1};
    if (socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair) != 0) {
      printf("FAIL: socketpair: %s\n", strerror(errno));
      failures++;
      return;
    }
    fd = pair[1];
    timeval tv = {};
    tv.tv_sec = 5;  // a hung serve() fails the test, it does not hang it
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    std::thread([h, server = pair[0]] { h->serve(server); }).detach();
  }

  void close() {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
  }

  bool send_bytes(const std::vector<uint8_t>& bytes) {
    const ssize_t n = send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (n != static_cast<ssize_t>(bytes.size())) {
      printf("FAIL: send: %s\n", n < 0 ? strerror(errno) : "short send");
      failures++;
      return false;
    }
    return true;
  }

  // One reply: a whole message, with any file the host passed. Returns the
  // bytes, 0 where the host closed the connection, -1 on a timeout or error.
  ssize_t recv_reply(std::vector<uint8_t>& out, std::vector<int>& fds) {
    uint8_t buf[128 * 1024];
    alignas(cmsghdr) char control[CMSG_SPACE(4 * sizeof(int))] = {};
    iovec iov = {buf, sizeof buf};
    msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    const ssize_t n = recvmsg(fd, &msg, 0);
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        printf("FAIL: recv timed out\n");
      else
        printf("FAIL: recv: %s\n", strerror(errno));
      failures++;
      return -1;
    }
    if (msg.msg_flags & MSG_TRUNC) {
      printf("FAIL: the reply did not fit the buffer\n");
      failures++;
      return -1;
    }
    out.assign(buf, buf + n);
    for (cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
      if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
        const size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        int* received = reinterpret_cast<int*>(CMSG_DATA(cm));
        fds.assign(received, received + count);
      }
    }
    return n;
  }

  int fd = -1;
};

// Sends one batch and parses its reply. Any file the host passed is handed
// back in `fds` where the caller wants it, closed here otherwise.
bool call_batch(Conn& c, const std::vector<gpulink::Request>& subs, BatchReply* out,
                std::vector<int>* fds = nullptr) {
  if (!c.send_bytes(make_batch(subs))) return false;
  std::vector<uint8_t> bytes;
  std::vector<int> received;
  const ssize_t n = c.recv_reply(bytes, received);
  if (n <= 0) {
    printf("FAIL: no reply to the batch\n");
    failures++;
    return false;
  }
  if (fds) {
    *fds = received;
  } else {
    for (int fd : received) ::close(fd);
  }
  if (!parse_batch_reply(bytes, out)) {
    printf("FAIL: the batch reply does not parse\n");
    failures++;
    return false;
  }
  return true;
}

// Sends one request on its own (not a batch) and reads its reply.
bool call_one(Conn& c, const gpulink::Request& rq, gpulink::Reply* rp,
              std::vector<uint8_t>* struct_out) {
  std::vector<uint8_t> bytes(sizeof rq);
  memcpy(bytes.data(), &rq, sizeof rq);
  if (!c.send_bytes(bytes)) return false;
  std::vector<uint8_t> reply;
  std::vector<int> fds;
  const ssize_t n = c.recv_reply(reply, fds);
  for (int fd : fds) ::close(fd);
  if (n <= 0) {
    printf("FAIL: no reply to the single request\n");
    failures++;
    return false;
  }
  if (reply.size() < sizeof(gpulink::Reply)) {
    printf("FAIL: the single reply is short\n");
    failures++;
    return false;
  }
  memcpy(rp, reply.data(), sizeof *rp);
  if (reply.size() < sizeof(gpulink::Reply) + rp->struct_out_size) {
    printf("FAIL: the single reply's struct is short\n");
    failures++;
    return false;
  }
  struct_out->assign(reply.begin() + sizeof(gpulink::Reply),
                     reply.begin() + sizeof(gpulink::Reply) + rp->struct_out_size);
  return true;
}

// The host closed this connection without answering: the broken batch's proof.
void check_closed(Conn& c, const char* what) {
  std::vector<uint8_t> bytes;
  std::vector<int> fds;
  const ssize_t n = c.recv_reply(bytes, fds);
  for (int fd : fds) ::close(fd);
  check(n == 0, what);
  if (n > 0) printf("  (got %zd bytes instead of the close)\n", n);
  if (n < 0) printf("  (the close never came)\n");
}

void check_hello(const gpulink::Reply& rp, const std::vector<uint8_t>& out) {
  check(rp.result == kIOReturnSuccess, "the hello answer succeeds");
  const size_t want = sizeof(HelloRecord) + sizeof(RgfxDeviceInfo) + sizeof(RgfxVideoCaps);
  check(rp.struct_out_size == want, "the hello answer carries the record, device info and video caps");
  if (rp.struct_out_size != want) return;
  HelloRecord r = {};
  memcpy(&r, out.data(), sizeof r);
  check(r.magic == kRecordMagic, "the hello record's magic");
  check(r.wire_version == RGFX_VERSION, "the hello record's wire version");
  check(r.region_size == kRegionSize, "the hello record's region size");
  check(r.features == 0 && r.taken == RGFX_FEATURE_SHARED_EVENT_NAMES, "the hello record's features");
}

}  // namespace

int main() {
  const int region_fd = memfd_create("batchtest-region", MFD_CLOEXEC);
  if (region_fd < 0) {
    printf("FAIL: memfd_create: %s\n", strerror(errno));
    return 1;
  }
  if (ftruncate(region_fd, static_cast<off_t>(kRegionSize)) != 0) {
    printf("FAIL: ftruncate: %s\n", strerror(errno));
    return 1;
  }
  uint8_t* region = static_cast<uint8_t*>(
      mmap(nullptr, kRegionSize, PROT_READ | PROT_WRITE, MAP_SHARED, region_fd, 0));
  if (region == MAP_FAILED) {
    printf("FAIL: mmap: %s\n", strerror(errno));
    return 1;
  }
  memset(region, 0, kRegionSize);

  Host host;
  host.region_ = region;
  host.size_ = kRegionSize;
  host.region_fd_ = region_fd;  // the kOpen answer passes this file
  host.taken_ |= RGFX_FEATURE_SHARED_EVENT_NAMES;

  // 1. A batch answers whole, in order, each call with its own result:
  //    the event ports' names come back 1, 2, in the order they were sent.
  {
    Conn c(&host);
    BatchReply r;
    if (call_batch(c, {make_rq(gpulink::kHello), make_rq(gpulink::kEventPort),
                       make_rq(gpulink::kEventPort)},
                  &r)) {
      check(r.header.magic == gpulink::kMagic && r.header.op == gpulink::kBatch,
            "the batch reply echoes the batch header");
      check(r.header.count == 3 && r.replies.size() == 3, "the batch reply has all three answers");
      if (r.replies.size() == 3) {
        check_hello(r.replies[0], r.struct_outs[0]);
        check(r.replies[1].result == kIOReturnSuccess && r.replies[1].scalars_out == 1 &&
                  r.replies[1].out[0] == 1,
              "the first event port is named 1");
        check(r.replies[2].result == kIOReturnSuccess && r.replies[2].scalars_out == 1 &&
                  r.replies[2].out[0] == 2,
              "the second event port is named 2, in order");
      }
      check(host.event_names_ == 2, "the host's name counter is 2 after the batch");
    }
    c.close();
  }

  // 2. A call that fails does not stop the others: the unknown op and the
  //    method with no client are answered in place, and the next batch's
  //    event port keeps the count going.
  {
    Conn c(&host);
    BatchReply r;
    gpulink::Request bad = make_rq(999);  // no such op
    gpulink::Request method = make_rq(gpulink::kMethod);
    if (call_batch(c, {make_rq(gpulink::kEventPort), bad, method}, &r)) {
      check(r.header.count == 3 && r.replies.size() == 3, "the batch with failures still has three answers");
      if (r.replies.size() == 3) {
        check(r.replies[0].result == kIOReturnSuccess && r.replies[0].out[0] == 3,
              "the call before the failures ran, named 3");
        check(r.replies[1].result == kIOReturnUnsupported, "the unknown op is Unsupported");
        check(r.replies[2].result == kIOReturnNotOpen, "the method with no client is NotOpen");
      }
    }
    BatchReply r2;
    if (call_batch(c, {make_rq(gpulink::kEventPort)}, &r2) && r2.replies.size() == 1)
      check(r2.replies[0].result == kIOReturnSuccess && r2.replies[0].out[0] == 4,
            "the call after the failures ran, named 4");
    c.close();
  }

  // 3. One fd per message: the first of two fd-passing calls gets the
  //    region's file, the second is refused without running — and the
  //    refusal is the batch's own (BadArgument), not the call's
  //    (kSurfaceRam with no surface RAM would be Unsupported).
  {
    Conn c(&host);
    BatchReply r;
    std::vector<int> fds;
    if (call_batch(c, {make_rq(gpulink::kOpen), make_rq(gpulink::kOpen)}, &r, &fds)) {
      check(r.header.count == 2 && r.replies.size() == 2, "the two-opens batch has two answers");
      if (r.replies.size() == 2) {
        check(r.replies[0].result == kIOReturnSuccess && r.replies[0].client == 1 &&
                  r.replies[0].key != 0,
              "the first open succeeds, client 1 with a key");
        check(r.replies[1].result == kIOReturnBadArgument, "the second open is BadArgument");
      }
      check(fds.size() == 1, "exactly one fd arrived with the batch");
      if (fds.size() == 1) {
        struct stat st = {};
        check(fstat(fds[0], &st) == 0 && st.st_size == static_cast<off_t>(kRegionSize),
              "the fd that arrived is the region");
        ::close(fds[0]);
      }
    }
    c.close();

    Conn d(&host);
    BatchReply r2;
    std::vector<int> fds2;
    if (call_batch(d, {make_rq(gpulink::kOpen), make_rq(gpulink::kSurfaceRam)}, &r2, &fds2)) {
      if (r2.replies.size() == 2) {
        check(r2.replies[0].result == kIOReturnSuccess && r2.replies[0].client == 2,
              "the open before the surface-ram succeeds, client 2");
        check(r2.replies[1].result == kIOReturnBadArgument,
              "the surface-ram after an open is BadArgument, not Unsupported");
      }
      check(fds2.size() == 1, "exactly one fd arrived with the open+surface-ram batch");
      for (int fd : fds2) ::close(fd);
    }
    d.close();
  }

  // 4. A batch with count 0 closes the connection without answering, and
  //    the host is still alive: a new connection's single hello works.
  //    (The packet is padded to a whole Request: serve() drops anything
  //    shorter before it ever sees the batch.)
  {
    Conn c(&host);
    std::vector<uint8_t> bytes(sizeof(gpulink::Request), 0);
    gpulink::BatchHeader bh = {};
    bh.magic = gpulink::kMagic;
    bh.op = gpulink::kBatch;
    bh.count = 0;
    memcpy(bytes.data(), &bh, sizeof bh);
    check(c.send_bytes(bytes), "the count-0 batch was sent");
    check_closed(c, "the count-0 batch closes the connection with no answer");
    c.close();

    Conn d(&host);
    gpulink::Reply rp = {};
    std::vector<uint8_t> out;
    if (call_one(d, make_rq(gpulink::kHello), &rp, &out)) check_hello(rp, out);
    d.close();
  }

  // 5. A batch with count over 4096 closes the connection without
  //    answering, and the host is still alive.
  {
    Conn c(&host);
    std::vector<uint8_t> bytes(sizeof(gpulink::Request), 0);
    gpulink::BatchHeader bh = {};
    bh.magic = gpulink::kMagic;
    bh.op = gpulink::kBatch;
    bh.count = 4097;
    memcpy(bytes.data(), &bh, sizeof bh);
    check(c.send_bytes(bytes), "the count-4097 batch was sent");
    check_closed(c, "the count-4097 batch closes the connection with no answer");
    c.close();

    Conn d(&host);
    BatchReply r;
    if (call_batch(d, {make_rq(gpulink::kHello)}, &r) && r.replies.size() == 1)
      check(r.replies[0].result == kIOReturnSuccess, "the host answers a new batch after the oversized one");
    d.close();
  }

  // 6. A truncated batch — the header promises two calls, the packet holds
  //    one — closes the connection without answering. The call it did hold
  //    already ran (its event port is named 5), so the next connection's
  //    port is named 6: the executed prefix stands, the state is not
  //    corrupted.
  {
    const uint64_t before = host.event_names_;
    Conn c(&host);
    std::vector<uint8_t> bytes = make_batch({make_rq(gpulink::kEventPort)});
    gpulink::BatchHeader bh = {};
    memcpy(&bh, bytes.data(), sizeof bh);
    bh.count = 2;  // two promised, one sent
    memcpy(bytes.data(), &bh, sizeof bh);
    check(c.send_bytes(bytes), "the truncated batch was sent");
    check_closed(c, "the truncated batch closes the connection with no answer");
    c.close();

    Conn d(&host);
    BatchReply r;
    if (call_batch(d, {make_rq(gpulink::kEventPort)}, &r) && r.replies.size() == 1)
      check(r.replies[0].result == kIOReturnSuccess && r.replies[0].out[0] == before + 2,
            "the next port is named 6: the truncated batch's call ran, then the new one");
    check(host.event_names_ == before + 2, "the name counter advanced by exactly the two ports");
    d.close();
  }

  // 7. A sub-request with a bad magic closes the connection without
  //    answering. The call before it already ran (named 7), so the next
  //    connection's port is named 8.
  {
    const uint64_t before = host.event_names_;
    Conn c(&host);
    std::vector<uint8_t> bytes;
    gpulink::Request good = make_rq(gpulink::kEventPort);
    gpulink::Request bad = make_rq(gpulink::kEventPort);
    bad.magic = 0xDEADBEEF;
    bytes = make_batch({good, bad});
    check(c.send_bytes(bytes), "the bad-magic batch was sent");
    check_closed(c, "the bad-magic batch closes the connection with no answer");
    c.close();

    Conn d(&host);
    BatchReply r;
    if (call_batch(d, {make_rq(gpulink::kEventPort)}, &r) && r.replies.size() == 1)
      check(r.replies[0].result == kIOReturnSuccess && r.replies[0].out[0] == before + 2,
            "the next port is named 8: the bad-magic batch's good call ran, then the new one");
    d.close();
  }

  // 8. A sub-request whose struct runs past the packet closes the
  //    connection without answering — and, unlike the two cases above, it
  //    is refused before it runs: the name counter does not move.
  {
    const uint64_t before = host.event_names_;
    Conn c(&host);
    gpulink::Request rq = make_rq(gpulink::kEventPort);
    rq.struct_in_size = 1000;  // the packet holds no struct bytes at all
    check(c.send_bytes(make_batch({rq})), "the overlong-struct batch was sent");
    check_closed(c, "the overlong-struct batch closes the connection with no answer");
    c.close();
    check(host.event_names_ == before, "the overlong-struct call did not run");

    Conn d(&host);
    BatchReply r;
    if (call_batch(d, {make_rq(gpulink::kEventPort)}, &r) && r.replies.size() == 1)
      check(r.replies[0].result == kIOReturnSuccess && r.replies[0].out[0] == before + 1,
            "the next port is named 9: the counter moved only for the new call");
    d.close();
  }

  // 9. The single-request path is untouched by all the breakage above.
  {
    Conn c(&host);
    gpulink::Reply rp = {};
    std::vector<uint8_t> out;
    if (call_one(c, make_rq(gpulink::kHello), &rp, &out)) check_hello(rp, out);
    c.close();
  }

  // Leave through _exit, not return: the serve threads run until their
  // connections close by design, and destroying the Host under them (its
  // locks and condition variables, which they wait on) hangs the teardown.
  // The production host never tears the Host down either; it runs until it
  // is killed.
  if (failures == 0) {
    printf("batchtest: all passed\n");
    fflush(stdout);
    _exit(0);
  }
  printf("batchtest: %d failure(s)\n", failures);
  fflush(stdout);
  _exit(1);
}
