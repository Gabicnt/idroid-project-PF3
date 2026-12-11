// SPDX-License-Identifier: GPL-3.0-or-later

// gputest: take_connection's re-open, on the host.
//
// Drives the real kernel/gpu.cpp against a fake GPU host on an abstract socket: the
// host answers Hello, opens clients, and forgets them on command (a restarted host
// that kept the socket), refuses opens, or closes without answering. It proves that
// an attach the host answers with an error ends this process's client and opens a
// new one on the retry, that a failed exchange keeps the client, and that a refused
// re-open leaves no client behind.
//
// Host-only: no device, no GPU, no adb. gpu.cpp is compiled in, and the test reaches
// its privates (take_connection, g_client) through the anonymous namespace, the way
// ringtest reaches gpu-host.cpp's. The surface RAM and the window are never driven
// here, so vm and IOSurface are stubs; the shared arena is the real one (memfd).
//
// Build and run from the worktree root:
//
//   g++ -std=gnu++20 -O2 -g -Wall -Wextra -Ikernel tests/host/gputest.cpp
//     kernel/log.cpp kernel/shm.cpp -o /tmp/gputest -lpthread && /tmp/gputest

#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "gpu_link.h"
#include "log.h"
#include "shm.h"

// What gpu.cpp needs but this test never drives: the window's range and a surface's
// block in place. The stubs return nothing, and the test never asks for them.
namespace idroid {
char g_exe_path[1024] = {};
namespace vm {
uint64_t allocate(uint64_t, uint64_t, uint64_t) { return 0x100000000ULL; }
void release(uint64_t, uint64_t) {}
}  // namespace vm
namespace iosurface {
bool pages_for_gpu(uint32_t, uint64_t, uint64_t, uint64_t*, uint64_t*) { return false; }
}  // namespace iosurface
}  // namespace idroid

#include "../../kernel/gpu.cpp"

namespace {

using namespace idroid;
using namespace idroid::gpulink;

constexpr int32_t kNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kBadArgument = static_cast<int32_t>(0xE00002C2);

int failures = 0;

int check(const char* name, bool got) {
  if (!got) {
    printf("gputest: %s: failed\n", name);
    return 1;
  }
  return 0;
}

// A fake GPU host on an abstract socket: it answers Hello with a device record, opens
// clients (passing a region file with kOpen), and attaches the ones it knows. forget()
// drops every client, as a restarted host that kept the socket would; REFUSE_OPEN
// answers kOpen with an error; CLOSE closes a connection without answering, as a host
// that died mid-call would.
struct FakeHost {
  enum Mode { NORMAL, CLOSE, REFUSE_OPEN };

  int listener = -1;
  int region = -1;
  std::mutex lock;
  std::map<uint64_t, uint64_t> clients;
  uint64_t nextId = 0;
  std::vector<uint32_t> ops;
  Mode mode = NORMAL;

  bool start(const char* name) {
    region = static_cast<int>(syscall(SYS_memfd_create, "region", 1 /* MFD_CLOEXEC */));
    if (region < 0 || ftruncate(region, 4 << 20) != 0) return false;
    listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
    if (listener < 0) return false;
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    const size_t len = strlen(name);
    memcpy(addr.sun_path, name, len);
    if (name[0] == '@') addr.sun_path[0] = 0;
    if (bind(listener, reinterpret_cast<sockaddr*>(&addr),
             static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len)) != 0 ||
        listen(listener, 64) != 0)
      return false;
    std::thread([this] {
      for (;;) {
        int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) return;
        std::thread([this, fd] { serve(fd); }).detach();
      }
    }).detach();
    return true;
  }

  void forget() {
    std::lock_guard<std::mutex> hold(lock);
    clients.clear();
  }

  void setMode(Mode m) {
    std::lock_guard<std::mutex> hold(lock);
    mode = m;
  }

  std::vector<uint32_t> seenOps() {
    std::lock_guard<std::mutex> hold(lock);
    return ops;
  }

  void serve(int fd) {
    {
      std::lock_guard<std::mutex> hold(lock);
      if (mode == CLOSE) {
        ::close(fd);
        return;
      }
    }
    std::vector<uint8_t> packet(sizeof(Request) + kStructMax);
    for (;;) {
      ssize_t n = recv(fd, packet.data(), packet.size(), 0);
      if (n < static_cast<ssize_t>(sizeof(Request))) {
        ::close(fd);
        return;
      }
      Request rq{};
      memcpy(&rq, packet.data(), sizeof rq);
      if (rq.magic != kMagic) {
        ::close(fd);
        return;
      }
      Reply rp{};
      std::vector<uint8_t> out;
      int pass = -1;
      {
        std::lock_guard<std::mutex> hold(lock);
        ops.push_back(rq.op);
        if (mode == CLOSE) {
          ::close(fd);
          return;
        }
        switch (rq.op) {
          case kHello: {
            // A device record (kernel/gpu.cpp's Record): wire 3, a 4 MiB region,
            // 8 bytes of device info and 8 of video caps after it.
            struct Record {
              uint32_t magic, wire;
              uint64_t region;
              uint64_t features, taken;
              uint32_t features_ext, info_size, caps_size, reserved;
            };
            Record r{0x56444749, 3, 4 << 20, 0, 0, 0, 8, 8, 0};
            out.resize(sizeof r + 16, 0);
            memcpy(out.data(), &r, sizeof r);
            rp.struct_out_size = static_cast<uint32_t>(out.size());
            break;
          }
          case kOpen: {
            if (mode == REFUSE_OPEN) {
              rp.result = kBadArgument;
              break;
            }
            const uint64_t id = ++nextId;
            const uint64_t key = 0x1234 + id;
            clients[id] = key;
            rp.client = id;
            rp.key = key;
            pass = region;
            break;
          }
          case kAttach: {
            auto it = clients.find(rq.client);
            if (it == clients.end() || it->second != rq.key) rp.result = kNotOpen;
            break;
          }
          default:
            break;
        }
      }
      iovec iov[2] = {{&rp, sizeof rp}, {out.data(), out.size()}};
      msghdr msg{};
      msg.msg_iov = iov;
      msg.msg_iovlen = out.empty() ? 1 : 2;
      alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))];
      if (pass >= 0) {
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        cmsghdr* cm = CMSG_FIRSTHDR(&msg);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(cm), &pass, sizeof pass);
      }
      if (sendmsg(fd, &msg, MSG_NOSIGNAL) !=
          static_cast<ssize_t>(sizeof rp + out.size())) {
        ::close(fd);
        return;
      }
    }
  }
};

}  // namespace

int main() {
  idroid::shm::init();
  idroid::log_init();
  FakeHost host;
  if (!host.start("@gputest")) {
    printf("gputest: the fake host did not start\n");
    return 1;
  }

  // The Hello at startup: the host is there, and the device is adopted.
  failures += check("use_host", gpu::use_host("@gputest"));

  // The first call opens a client.
  uint32_t gen = 0;
  int fd = gpu::take_connection(&gen);
  failures += check("first take_connection", fd >= 0);
  failures += check("first client is 1", gpu::g_client == 1);
  const uint32_t firstGen = gen;
  gpu::give_connection(fd, gen, true);  // pooled for the next call

  // The pool is drained: the next call dials fresh, so the attach is exercised.
  fd = gpu::take_connection(&gen);
  failures += check("pooled take_connection", fd >= 0);
  gpu::give_connection(fd, gen, false);

  // The host forgot the client (it was restarted): the attach is answered with
  // an error, and the call re-opens as a new client instead of failing.
  host.forget();
  fd = gpu::take_connection(&gen);
  failures += check("re-open after a forgotten client", fd >= 0);
  failures += check("new client is 2", gpu::g_client == 2);
  failures += check("generation bumped by the re-open", gen != firstGen);
  failures += check("ops are Hello, Open, Attach, Open",
                    host.seenOps() ==
                        std::vector<uint32_t>({kHello, kOpen, kAttach, kOpen}));
  gpu::give_connection(fd, gen, false);

  // A host that dies mid-call: the exchange fails, the call fails, and the
  // client is kept for the next call (it may still be alive at the host).
  host.setMode(FakeHost::CLOSE);
  fd = gpu::take_connection(&gen);
  failures += check("failed exchange returns -1", fd < 0);
  failures += check("failed exchange keeps the client", gpu::g_client == 2);
  host.setMode(FakeHost::NORMAL);

  // A host that forgot the client and refuses the re-open: the call fails and
  // no client is left behind.
  host.forget();
  host.setMode(FakeHost::REFUSE_OPEN);
  fd = gpu::take_connection(&gen);
  failures += check("refused re-open returns -1", fd < 0);
  failures += check("refused re-open leaves no client", gpu::g_client == 0);
  host.setMode(FakeHost::NORMAL);

  // The host is gone: the dial fails. (The listener is shut down first, so its
  // accept wakes; the dial is to a name nothing listens on, which is the same
  // path: a connect with no listener at the address.)
  ::shutdown(host.listener, SHUT_RDWR);
  ::close(host.listener);
  host.listener = -1;
  gpu::g_host = "@gputest-gone";
  fd = gpu::take_connection(&gen);
  failures += check("gone host returns -1", fd < 0);

  if (failures > 0) {
    printf("gputest: %d failures\n", failures);
    return 1;
  }
  printf("gputest: ok\n");
  return 0;
}
