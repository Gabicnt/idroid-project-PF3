// SPDX-License-Identifier: GPL-3.0-or-later

// ringtest: the control completion ring's broken records, on the host.
//
// Drives Host::post() against a fake region (a memfd mapping) and plays the
// guest: it answers posts on the completion ring, writes broken records, and
// checks the host neither dies nor hangs, the ring resets, and a burst of
// broken records kills only the GPU session.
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
//     gpu/host/ringtest.cpp -o /tmp/ringtest -lpthread -ldl && /tmp/ringtest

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
media_status_t AImage_getHardwareBuffer(const AImage*, AHardwareBuffer**)  { return static_cast<media_status_t>(0); }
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

bool wait_until(const std::function<bool()>& cond, int timeout_ms, const char* what) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (std::chrono::steady_clock::now() < deadline) {
    if (cond()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  printf("FAIL: timed out waiting for %s\n", what);
  fflush(stdout);
  failures++;
  return false;
}

// The fake region: 1 MiB, enough for the control rings and the device info.
constexpr uint64_t kRegionSize = 1024 * 1024;

// The guest's side of the rings: it answers the host's posts on the control
// completion ring, or stays silent while the test writes records itself.
struct Guest {
  Guest(Host* h, uint8_t* r) : host(h), region(r) {}
  Host* host;
  uint8_t* region;
  std::atomic<bool> stop{false};
  std::atomic<int> mode{0};  // 0 silent, 1 answer
  std::mutex mu;             // the completion ring's producer
  uint64_t complete_produced = 0;
  uint64_t submit_seen = 0;

  volatile uint8_t* complete_ring() const { return region + RGFX_CONTROL_COMPLETE_OFFSET; }
  volatile uint8_t* submit_ring() const { return region + RGFX_CONTROL_SUBMIT_OFFSET; }

  void run() {
    while (!stop.load()) {
      if (mode.load() == 1) answer_new_posts();
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  // Take the host's new posts and answer each with COMPLETE/OK, as the
  // kext does; the submit ring's consumer follows, so the host keeps room.
  void answer_new_posts() {
    std::lock_guard<std::mutex> hold(mu);
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    const uint64_t produced = load64(submit_ring() + kProducer);
    while (submit_seen != produced) {
      volatile uint8_t* rec = submit_ring() + RGFX_RING_HEADER_SIZE + submit_seen % data;
      RgfxMsgHeader h = {};
      memcpy(&h, const_cast<uint8_t*>(rec), sizeof h);
      submit_seen += h.size;
      store64(submit_ring() + kConsumer, submit_seen);
      if (h.type == RGFX_MSG_PAD || h.size < sizeof h) continue;
      RgfxComplete c = {};
      c.header.type = RGFX_EVT_COMPLETE;
      c.header.size = sizeof c;
      c.header.seqno = h.seqno;
      c.status = RGFX_STATUS_OK;
      volatile uint8_t* at = complete_ring() + RGFX_RING_HEADER_SIZE + complete_produced % data;
      memcpy(const_cast<uint8_t*>(at), &c, sizeof c);
      complete_produced += sizeof c;
      store64(complete_ring() + kProducer, complete_produced);
      Host::raise(host, RGFX_CONTROL_VECTOR);
    }
  }

  // Write one record on the completion ring as the test directs it: a valid
  // record, or a broken one (a size the ring cannot hold). The producer
  // advances past the record's own bytes, rounded up to a whole slot.
  void write_record(uint32_t type, uint32_t size, uint64_t seqno) {
    std::lock_guard<std::mutex> hold(mu);
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    uint8_t bytes[64] = {};
    RgfxMsgHeader h = {};
    h.type = type;
    h.size = size;
    h.seqno = seqno;
    memcpy(bytes, &h, sizeof h);
    const uint64_t bytes_to_write = size < sizeof bytes ? size : sizeof bytes;
    volatile uint8_t* at = complete_ring() + RGFX_RING_HEADER_SIZE + complete_produced % data;
    memcpy(const_cast<uint8_t*>(at), bytes, bytes_to_write);
    complete_produced += size < 8 ? 8 : size;
    store64(complete_ring() + kProducer, complete_produced);
    Host::raise(host, RGFX_CONTROL_VECTOR);
  }

  uint64_t complete_producer() const { return load64(complete_ring() + kProducer); }
  uint64_t complete_consumer() const { return load64(complete_ring() + kConsumer); }
};

std::vector<uint8_t> make_message(uint32_t type) {
  std::vector<uint8_t> m(sizeof(RgfxMsgHeader) + 8, 0);
  RgfxMsgHeader h = {};
  h.type = type;
  memcpy(m.data(), &h, sizeof h);
  return m;
}

}  // namespace

int main() {
  const int region_fd = memfd_create("ringtest-region", MFD_CLOEXEC);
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
  std::thread service([&] { host.service_loop(); });
  service.detach();

  Guest guest(&host, region);
  std::thread guest_thread([&] { guest.run(); });

  const auto gone_after = [](int ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    return [deadline] { return std::chrono::steady_clock::now() > deadline; };
  };

  // 1. A valid record completes the waiter: the regression case, the ring
  //    as it was before the fix.
  guest.mode.store(1);
  {
    std::vector<uint8_t> reply;
    uint64_t seqno = 0;
    const int32_t r =
        host.post(make_message(RGFX_CMD_OBJECT_DESTROY), RGFX_EVT_COMPLETE, &reply, &seqno, gone_after(5000));
    check(r == kIOReturnSuccess, "a valid answer completes the post");
    check(seqno != 0, "the post got a seqno");
    check(reply.size() == sizeof(RgfxComplete), "the reply is a whole COMPLETE");
    if (reply.size() >= sizeof(RgfxComplete)) {
      RgfxComplete c = {};
      memcpy(&c, reply.data(), sizeof c);
      check(c.header.type == RGFX_EVT_COMPLETE && c.header.seqno == seqno, "the reply names the post");
      check(c.status == RGFX_STATUS_OK, "the reply says OK");
    }
    check(guest.complete_consumer() == guest.complete_producer(), "the ring drained after the answer");
  }

  // 4. A record with no waiter is consumed and logged, not crashed on.
  //    (Before the burst cases: the session must still be up for this one.)
  guest.mode.store(0);
  {
    const uint64_t unmatched_before = host.control_unmatched_;
    guest.write_record(0xFFFF, sizeof(RgfxComplete), 12345);
    // The count is the proof the log path ran: wait for it, not for the
    // consumer, which the service thread stores before it counts.
    if (wait_until([&] { return host.control_unmatched_ > unmatched_before; }, 2000,
                   "the unmatched record to be counted"))
      check(guest.complete_consumer() == guest.complete_producer(), "the unmatched record was consumed");
  }

  // 2. A broken record fails the pending waiter, resets the ring, and the
  //    host recovers: the next post completes as usual.
  guest.mode.store(0);
  {
    const uint64_t submit_before = load64(guest.submit_ring() + kProducer);
    std::vector<uint8_t> reply;
    uint64_t seqno = 0;
    std::future<int32_t> pending = std::async(std::launch::async, [&] {
      return host.post(make_message(RGFX_CMD_OBJECT_DESTROY), RGFX_EVT_COMPLETE, &reply, &seqno,
                       gone_after(5000));
    });
    wait_until([&] { return load64(guest.submit_ring() + kProducer) > submit_before; }, 2000,
               "the post to be published");
    guest.write_record(0xBEEF, 7, 0);  // a size the ring cannot hold
    check(pending.wait_for(std::chrono::seconds(5)) == std::future_status::ready,
          "the broken record woke the waiter");
    if (pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
      check(pending.get() == kIOReturnAborted, "the broken record failed the waiter with Aborted");
    // The broken count is raised at the reset's top, before the consumer
    // store: wait for it, then the ring's reset follows.
    if (wait_until([&] { return host.control_broken_ >= 1; }, 2000, "the broken record to be counted")) {
      check(host.control_broken_ == 1, "one broken record counted");
      check(guest.complete_consumer() == guest.complete_producer(), "the ring reset to produced");
    }
    guest.mode.store(1);
    std::vector<uint8_t> reply2;
    uint64_t seqno2 = 0;
    const int32_t r2 =
        host.post(make_message(RGFX_CMD_OBJECT_DESTROY), RGFX_EVT_COMPLETE, &reply2, &seqno2, gone_after(5000));
    check(r2 == kIOReturnSuccess, "the host recovers: the next post completes");
  }

  // 3. Five broken records in ten seconds kill only the session: the process
  //    stays up, new posts fail at once, and submit batches are dropped.
  guest.mode.store(0);
  {
    // A fresh burst window: case 2's broken record already counted one, so
    // the five below count 1..5 and the session dies on the fifth, not the
    // fourth. (The service thread only touches the burst inside a reset,
    // and the ring is drained, so writing it here races nothing.)
    host.control_burst_ = 0;
    const uint32_t bad_sizes[5] = {7, 0, 0xFFFFFFF0, 9, 40000};
    for (uint32_t size : bad_sizes) {
      guest.write_record(0xBEEF, size, 0);
      // One reset per record: wait for each to be taken before writing the
      // next, or a single reset would swallow two records at once.
      wait_until([&] { return guest.complete_consumer() == guest.complete_producer(); }, 2000,
                 "the broken record to be reset");
    }
    // The dead flag is set after the consumer store, so wait for the flag
    // itself, not the consumer.
    if (wait_until([&] { return host.control_dead_.load(); }, 2000, "the session to die"))
      check(host.control_broken_ == 6, "six broken records in all counted");
    const auto before = std::chrono::steady_clock::now();
    std::vector<uint8_t> reply;
    uint64_t seqno = 0;
    const int32_t r =
        host.post(make_message(RGFX_CMD_OBJECT_DESTROY), RGFX_EVT_COMPLETE, &reply, &seqno, gone_after(5000));
    const auto elapsed = std::chrono::steady_clock::now() - before;
    check(r == kIOReturnAborted, "a post with the session down fails with Aborted");
    check(elapsed < std::chrono::seconds(1), "the failed post returns at once, it does not spin");
    const uint64_t submit_before = load64(guest.submit_ring() + kProducer);
    std::vector<uint8_t> batch = make_message(RGFX_CMD_OBJECT_DESTROY);
    RgfxMsgHeader bh = {};
    memcpy(&bh, batch.data(), sizeof bh);
    bh.size = static_cast<uint32_t>(batch.size());
    memcpy(batch.data(), &bh, sizeof bh);
    host.post_run(batch.data(), 1);
    check(load64(guest.submit_ring() + kProducer) == submit_before,
          "a submit batch with the session down is dropped, not published");
    check(host.post_run_dropped_ == 1, "the dropped batch was counted");
  }

  guest.stop.store(true);
  guest_thread.join();
  // Leave through _exit, not return: the service thread runs forever by
  // design, and destroying the Host under it (its locks and condition
  // variables, which it waits on) hangs the teardown. The production host
  // never tears the Host down either; it runs until it is killed.
  if (failures == 0) {
    printf("ringtest: all passed\n");
    fflush(stdout);
    _exit(0);
  }
  printf("ringtest: %d failure(s)\n", failures);
  fflush(stdout);
  _exit(1);
}
