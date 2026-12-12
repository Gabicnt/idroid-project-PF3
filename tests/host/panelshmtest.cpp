// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the shared-memory display transport (kernel/hostlink.cpp):
// a fake scanout provider, the real hostlink, and a client that speaks the
// protocol from hostlink.h over the Unix socket: hello + memfd via SCM_RIGHTS,
// full frame in the memfd, one changed tile, and a resync.
// Runs on the build machine with the system compiler. Links the real log.cpp
// and path.cpp; create_host_thread is stubbed (plain pthread_create: there are
// no guest threads here, so the signal masking the real one does is not needed).
#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "../../kernel/hostlink.h"
#include "../../kernel/path.h"

namespace idroid {
// Stub for signals.cpp's create_host_thread (see the header comment).
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}
}  // namespace idroid

namespace {
int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}

bool recv_exact(int fd, void* p, size_t n) {
  uint8_t* b = static_cast<uint8_t*>(p);
  while (n) {
    ssize_t r = recv(fd, b, n, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    b += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

bool send_exact(int fd, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  while (n) {
    ssize_t w = send(fd, b, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    b += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

// The fake picture: 256x192 BGRA, one byte per channel, deterministic.
constexpr uint32_t kW = 256, kH = 192;
std::vector<uint8_t> g_pic(kW * kH * 4);
void fill_pic(uint32_t seed) {
  uint32_t s = seed;
  for (size_t i = 0; i < g_pic.size(); ++i) {
    s = s * 1664525u + 1013904223u;
    g_pic[i] = static_cast<uint8_t>(s >> 24);
  }
}
bool pic_lock(idroid::hostlink::Picture* p) {
  p->pixels = g_pic.data();
  p->width = kW;
  p->height = kH;
  p->bytes_per_row = kW * 4;
  p->alloc_size = g_pic.size();
  p->rgba16f = false;
  return true;
}
void pic_unlock() {}

// Reference BGRA -> RGBA, alpha forced to 0xff.
void ref_rgba(uint8_t* d, const uint8_t* s, uint32_t px) {
  for (uint32_t i = 0; i < px; ++i, s += 4, d += 4) {
    d[0] = s[2];
    d[1] = s[1];
    d[2] = s[0];
    d[3] = 0xff;
  }
}

constexpr uint32_t kHello = 0x48504449;  // 'IDPH'
constexpr uint32_t kFrame = 0x4d464449;  // 'IDFM'
constexpr uint32_t kFull = 0x42464449;   // 'IDFB'
constexpr uint32_t kPower = 0x57504449;  // 'IDPW'
constexpr uint32_t kResync = 0x52464449; // 'IDFR'
}  // namespace

int main(int argc, char** argv) {
  const std::string dir = argc > 1 ? argv[1] : "/tmp";
  const std::string shm = dir + "/.ikernel-shm";
  mkdir(dir.c_str(), 0755);
  mkdir(shm.c_str(), 0755);

  idroid::path::set_shm_parent(dir.c_str());
  fill_pic(7);
  idroid::hostlink::set_scanout(pic_lock, pic_unlock);
  idroid::hostlink::g_port = 27099;  // unused; only gates start()
  idroid::hostlink::start();

  // Wait for the Unix socket to appear.
  const std::string sockpath = shm + "/panel.sock";
  int fd = -1;
  for (int i = 0; i < 100 && fd < 0; ++i) {
    fd = socket(AF_UNIX, SOCK_STREAM, 0);
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", sockpath.c_str());
    if (connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
      close(fd);
      fd = -1;
      usleep(50 * 1000);
    }
  }
  check(fd >= 0, "connect to panel.sock");
  if (fd < 0) {
    printf("panelshmtest: %d FAILURES\n", failures);
    return 1;
  }

  // Hello + memfd via SCM_RIGHTS.
  uint32_t hello[4];
  msghdr msg{};
  iovec iov{hello, sizeof hello};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  char cbuf[CMSG_SPACE(sizeof(int))];
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof cbuf;
  ssize_t r = recvmsg(fd, &msg, 0);
  check(r == (ssize_t)sizeof hello, "hello arrives whole");
  check(hello[0] == kHello && hello[1] == 128, "hello magic and tile size");
  const uint32_t slot_bytes = hello[2], memfd_bytes = hello[3];
  check(slot_bytes == 12u << 20 && memfd_bytes == 2 * slot_bytes, "hello slot sizes");
  cmsghdr* c = CMSG_FIRSTHDR(&msg);
  check(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS, "hello carries the fd");
  int memfd = -1;
  if (c) memcpy(&memfd, CMSG_DATA(c), sizeof memfd);
  check(memfd >= 0, "memfd received");
  uint8_t* shm_mem = nullptr;
  if (memfd >= 0) {
    shm_mem = static_cast<uint8_t*>(
        mmap(nullptr, memfd_bytes, PROT_READ, MAP_SHARED, memfd, 0));
    check(shm_mem != MAP_FAILED, "memfd maps");
  }
  if (!shm_mem || shm_mem == MAP_FAILED) {
    printf("panelshmtest: %d FAILURES\n", failures);
    return 1;
  }

  // A message is either a 16-byte power message, a 28-byte frame notification,
  // or an inline full frame (16-byte header + pixels). Reads one, dispatching
  // on the magic; returns the magic, and fills the notification fields.
  struct Notif {
    uint32_t w, h, seq, ntiles;
    uint64_t gen;
  };
  auto read_msg = [&](Notif* n) -> uint32_t {
    uint32_t hdr[4];
    if (!recv_exact(fd, hdr, sizeof hdr)) return 0;
    if (hdr[0] == kPower) return kPower;
    if (hdr[0] == kFull) {
      // Inline full frame: pixels follow; not expected in this test.
      std::vector<uint8_t> px(static_cast<size_t>(hdr[1]) * hdr[2] * 4);
      if (!recv_exact(fd, px.data(), px.size())) return 0;
      return kFull;
    }
    if (hdr[0] != kFrame) return hdr[0];
    uint32_t rest[3];  // gen low, gen high, ntiles
    if (!recv_exact(fd, rest, sizeof rest)) return 0;
    n->w = hdr[1];
    n->h = hdr[2];
    n->seq = hdr[3];
    n->gen = (static_cast<uint64_t>(rest[1]) << 32) | rest[0];
    n->ntiles = rest[2];
    return kFrame;
  };

  // 1. The first change: power, then a full frame in the memfd (ntiles 0).
  idroid::hostlink::changed();
  Notif n{};
  check(read_msg(&n) == kPower, "first message is power");
  check(read_msg(&n) == kFrame && n.w == kW && n.h == kH && n.ntiles == 0,
        "first frame is a full frame in the memfd");
  const uint8_t* slot = shm_mem + (static_cast<size_t>(n.seq % 2) * slot_bytes);
  uint64_t slot_gen = __atomic_load_n(reinterpret_cast<const uint64_t*>(slot), __ATOMIC_ACQUIRE);
  check(slot_gen == n.gen && slot_gen != 0, "slot generation matches the notification");
  std::vector<uint8_t> want(kW * kH * 4);
  for (uint32_t y = 0; y < kH; ++y)
    ref_rgba(want.data() + static_cast<size_t>(y) * kW * 4, g_pic.data() + static_cast<size_t>(y) * kW * 4, kW);
  check(memcmp(slot + 8, want.data(), want.size()) == 0, "full frame pixels match the picture");

  // 2. One pixel changes (tile (1,0): x in [128,256), y in [0,128)): one tile.
  usleep(50 * 1000);  // past the 30 fps rate limit
  g_pic[(10 * kW + 200) * 4] ^= 0x01;
  idroid::hostlink::changed();
  check(read_msg(&n) == kFrame && n.ntiles == 1, "one changed tile");
  uint32_t trect[5];
  check(recv_exact(fd, trect, sizeof trect), "tile rectangle arrives");
  check(trect[0] == 128 && trect[1] == 0 && trect[2] == 128 && trect[3] == 128,
        "tile rectangle is (128,0,128,128)");
  const uint8_t* slot2 = shm_mem + (static_cast<size_t>(n.seq % 2) * slot_bytes);
  check(slot2 != slot, "second frame uses the other slot");
  slot_gen = __atomic_load_n(reinterpret_cast<const uint64_t*>(slot2), __ATOMIC_ACQUIRE);
  check(slot_gen == n.gen, "second slot generation matches");
  std::vector<uint8_t> want_tile(128 * 128 * 4);
  for (uint32_t y = 0; y < 128; ++y)
    ref_rgba(want_tile.data() + static_cast<size_t>(y) * 128 * 4,
             g_pic.data() + (static_cast<size_t>(y) * kW + 128) * 4, 128);
  check(memcmp(slot2 + trect[4], want_tile.data(), want_tile.size()) == 0,
        "tile pixels in the memfd match the picture");

  // 3. Nothing changes: no message (a short wait must time out).
  {
    timeval tv{0, 200 * 1000};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    uint32_t peek = 0;
    ssize_t pr = recv(fd, &peek, sizeof peek, MSG_PEEK);
    check(pr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK), "no message when nothing changed");
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  }

  // 4. Resync: the server answers with a whole frame, even though the picture
  //    is the one sent last (the client asked because it lost track).
  uint8_t req[20] = {};
  memcpy(req, &kResync, 4);
  check(send_exact(fd, req, sizeof req), "resync request sends");
  check(read_msg(&n) == kFrame && n.ntiles == 0, "resync answers with a full frame");
  const uint8_t* slot3 = shm_mem + (static_cast<size_t>(n.seq % 2) * slot_bytes);
  slot_gen = __atomic_load_n(reinterpret_cast<const uint64_t*>(slot3), __ATOMIC_ACQUIRE);
  check(slot_gen == n.gen, "resync slot generation matches");
  for (uint32_t y = 0; y < kH; ++y)
    ref_rgba(want.data() + static_cast<size_t>(y) * kW * 4, g_pic.data() + static_cast<size_t>(y) * kW * 4, kW);
  check(memcmp(slot3 + 8, want.data(), want.size()) == 0, "resync frame pixels match");

  munmap(shm_mem, memfd_bytes);
  close(memfd);
  close(fd);
  if (failures) {
    printf("panelshmtest: %d FAILURES\n", failures);
    return 1;
  }
  printf("panelshmtest: all checks passed\n");
  return 0;
}
