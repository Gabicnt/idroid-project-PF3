// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the panel link's tile opt-in (kernel/hostlink.cpp): the app
// asks for tiles ('IDTL') as the first packet of every connection
// (app/src/dev/idroid/panel/PanelLink.java, PROTOCOL.md), and the server must
// take it and keep the connection: before this test's fix the server's input
// reader knew no 'IDTL', dropped the connection on it, and the app
// reconnected forever — its panel never counted as connected, so the boot
// animation never faded and the GPU layer stayed hidden (alpha 0) while the
// frames arrived behind it. Runs on the build machine with the system
// compiler. Links the real log.cpp, path.cpp and darwin.cpp; create_host_thread
// is stubbed (plain pthread_create: there are no guest threads here, so the
// signal masking the real one does is not needed).
#include <arpa/inet.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "../../kernel/hostlink.h"
#include "../../kernel/path.h"

namespace idroid {
// Stub for signals.cpp's create_host_thread (see the header comment).
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}
}  // namespace idroid

namespace {
int checks = 0, failures = 0;
void check(bool ok, const char* what) {
  ++checks;
  if (ok) {
    printf("ok - %s\n", what);
  } else {
    ++failures;
    printf("FAIL - %s\n", what);
  }
}

std::atomic<int> touches{0};
std::atomic<uint32_t> touch_finger{0}, touch_phase{0};
std::atomic<float> touch_x{0}, touch_y{0};
void sink(const idroid::hostlink::Input& in) {
  if (in.kind != idroid::hostlink::Input::kTouch) return;
  touch_finger.store(in.a);
  touch_phase.store(in.b);
  touch_x.store(in.x);
  touch_y.store(in.y);
  touches.fetch_add(1);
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
    ssize_t r = send(fd, b, n, MSG_NOSIGNAL);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    b += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

// One 20-byte client packet: the magic, then four words, like PanelLink's.
void packet(uint8_t* p, uint32_t magic, uint32_t w0 = 0, uint32_t w1 = 0, uint32_t w2 = 0, uint32_t w3 = 0) {
  uint32_t w[5] = {magic, w0, w1, w2, w3};
  memcpy(p, w, sizeof w);
}

bool wait_touch(int want, int ms) {
  for (int i = 0; i < ms / 10; ++i) {
    if (touches.load() >= want) return true;
    usleep(10 * 1000);
  }
  return touches.load() >= want;
}
}  // namespace

int main(int argc, char** argv) {
  const std::string dir = argc > 1 ? argv[1] : "/tmp";
  const std::string shm = dir + "/.ikernel-shm";
  mkdir(dir.c_str(), 0755);
  mkdir(shm.c_str(), 0755);

  idroid::path::set_shm_parent(dir.c_str());
  idroid::hostlink::set_input_sink(sink);
  idroid::hostlink::g_port = 27199;  // the test's own; the device uses 27042
  idroid::hostlink::start();

  // The app's connect, with retries while the listener comes up.
  int fd = -1;
  for (int i = 0; i < 100 && fd < 0; ++i) {
    fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(27199);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
      close(fd);
      fd = -1;
      usleep(50 * 1000);
    }
  }
  check(fd >= 0, "connect to the panel link");
  if (fd < 0) {
    printf("hostlinktest: %d checks, %d failures\n", checks, failures);
    return 1;
  }
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

  // What PanelLink sends on every connect, first thing: 'IDTL' (tiles), then
  // 'IDNP' (none of the GPU host's own pictures).
  uint8_t pkt[20];
  packet(pkt, 0x4C544449, 1);  // 'IDTL'
  check(send_exact(fd, pkt, sizeof pkt), "'IDTL' sends");
  packet(pkt, 0x504E4449, 1);  // 'IDNP'
  check(send_exact(fd, pkt, sizeof pkt), "'IDNP' sends");

  // The server answers a new client with its power message; that it comes at
  // all shows the server took the connection up.
  uint32_t hdr[4];
  check(recv_exact(fd, hdr, sizeof hdr) && hdr[0] == 0x57504449, "power message arrives after 'IDTL'");

  // The connection must stay open: after a moment with nothing to say, a
  // peek times out (an 'IDTL' the server did not know closed it instead, and
  // the peek would read the FIN as 0).
  usleep(300 * 1000);
  tv.tv_sec = 0;
  tv.tv_usec = 200 * 1000;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  uint32_t peek = 0;
  ssize_t pr = recv(fd, &peek, sizeof peek, MSG_PEEK);
  check(pr < 0 && (errno == EAGAIN || errno == EWOULDBLOCK),
        "the connection stays open after 'IDTL' (no FIN)");
  tv.tv_sec = 5;
  tv.tv_usec = 0;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

  // Input still flows over the connection the opt-in opened: a touch move
  // reaches the sink with its finger, phase and place. (Non-zero throughout,
  // so the check cannot pass on the sink's initial values.)
  packet(pkt, 0x43544449, 2, 1);  // 'IDTC', finger 2, phase 1 (move)
  float xy[2] = {0.75f, 0.25f};
  memcpy(pkt + 12, xy, sizeof xy);
  check(send_exact(fd, pkt, sizeof pkt), "a touch sends after 'IDTL'");
  check(wait_touch(1, 2000), "the touch reaches the sink");
  check(touch_finger.load() == 2 && touch_phase.load() == 1, "the touch is finger 2, phase move");
  check(touch_x.load() == 0.75f && touch_y.load() == 0.25f, "the touch is at (0.75, 0.25)");

  close(fd);
  printf("hostlinktest: %d checks, %d failures\n", checks, failures);
  return failures == 0 ? 0 : 1;
}
