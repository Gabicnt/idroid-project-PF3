// SPDX-License-Identifier: GPL-3.0-or-later

#include "signals.h"
#include "hostlink.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <unistd.h>

#include <atomic>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#ifdef __aarch64__
#include <arm_neon.h>
#endif
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "battery.h"
#include "log.h"
#include "path.h"
#include "tile.h"
#include "audio_ring.h"

namespace idroid::hostlink {

static pid_t g_audio_owner = 0;  // the process that opened the speaker (audiomxd)
int g_port = kDefaultPort;
int g_refresh_hz = 60;
namespace {

constexpr uint32_t kFrameMagic = 0x42464449;  // 'IDFB'
constexpr uint32_t kTileMagic = 0x54464449;   // 'IDFT' (tile damage, see hostlink.h)
constexpr uint32_t kPowerMagic = 0x57504449;  // 'IDPW'
constexpr uint32_t kTouchMagic = 0x43544449;  // 'IDTC'
constexpr uint32_t kKeyMagic = 0x594b4449;    // 'IDKY'
constexpr uint32_t kWheelMagic = 0x52434449;  // 'IDCR'
constexpr uint32_t kTimeMagic = 0x4d544449;   // 'IDTM'
constexpr uint32_t kNoPicturesMagic = 0x504e4449;  // 'IDNP'
constexpr uint32_t kTakesTilesMagic = 0x4C544449;  // 'IDTL'

pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
uint32_t g_changes = 0;  // changed() calls (under g_lock)
uint32_t g_host_changes = 0;  // those of pictures the GPU's host shows itself (under g_lock)
std::atomic<bool (*)(Picture*)> g_scanout_lock{nullptr};
std::atomic<void (*)()> g_scanout_unlock{nullptr};
bool g_power = true;
// A client of the panel link: the app that shows the panel, a tool beside it (tools/panel.py).
struct PanelClient {
  int fd;
  bool gone = false;  // its connection ended (under g_lock)
  bool host_shown = true;  // it takes the pictures the GPU's host shows itself too (under g_lock)
};
std::atomic<InputSink> g_sink{nullptr};
std::atomic<bool> g_started{false};

bool write_all(int fd, const void* p, size_t n) {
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

// Reads the client's input until it closes the connection.
void* touch_main(void* arg) {
  PanelClient* client = static_cast<PanelClient*>(arg);
  const int fd = client->fd;
  uint8_t pkt[20];
  size_t have = 0;
  uint64_t at = 0;  // when the client's touches happened, as it last said
  while (true) {
    ssize_t r = recv(fd, pkt + have, sizeof pkt - have, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    have += static_cast<size_t>(r);
    if (have < sizeof pkt) continue;
    have = 0;
    uint32_t magic, w[4];
    memcpy(&magic, pkt, 4);
    memcpy(w, pkt + 4, 16);
    Input in{};
    in.source = fd;
    if (magic == kTouchMagic) {
      in.kind = Input::kTouch;
      in.a = w[0];
      in.b = w[1];
      memcpy(&in.x, &w[2], 4);
      memcpy(&in.y, &w[3], 4);
      in.time_ns = at;
    } else if (magic == kTimeMagic) {
      memcpy(&at, &w[0], 8);
      continue;
    } else if (magic == kKeyMagic) {
      in.kind = Input::kKey;
      in.a = w[0] << 16 | (w[1] & 0xffff);
      in.b = w[2];
    } else if (magic == kWheelMagic) {
      in.kind = Input::kWheel;
      memcpy(&in.y, &w[0], 4);
    } else if (magic == kNoPicturesMagic) {
      pthread_mutex_lock(&g_lock);
      client->host_shown = w[0] == 0;
      pthread_mutex_unlock(&g_lock);
      continue;
    } else if (magic == kTakesTilesMagic) {
      // The client takes tile damage ('IDFT') instead of full frames: that is
      // what the server sends every client already (serve_client), so there is
      // nothing to record — only to take the packet, not drop the connection
      // on it. (It used to fall into the `else` below, which closed the
      // connection on the first packet of every connect; the app reconnected
      // forever, never counted as connected, and its boot animation never
      // faded — the GPU layer stayed hidden behind it.)
      continue;
    } else {
      break;
    }
    if (InputSink sink = g_sink.load()) sink(in);
  }
  Input ended{};
  ended.kind = Input::kDisconnected;
  ended.source = fd;
  if (InputSink sink = g_sink.load()) sink(ended);
  pthread_mutex_lock(&g_lock);
  client->gone = true;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
  return nullptr;
}

uint64_t now_ms() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<uint64_t>(ts.tv_sec) * 1000 + static_cast<uint64_t>(ts.tv_nsec) / 1000000;
}

// IEEE 754 binary16 -> float, portable: hostlink.cpp also compiles for the
// x86_64 host tests, where __fp16 does not exist.
float half_to_float(uint16_t h) {
  uint32_t sign = (h & 0x8000u) << 16;
  uint32_t exp = (h >> 10) & 0x1fu;
  uint32_t mant = h & 0x3ffu;
  uint32_t f;
  if (exp == 0) {
    if (mant == 0) {
      f = sign;
    } else {
      // Subnormal: normalize.
      exp = 1;
      while ((mant & 0x400u) == 0) {
        mant <<= 1;
        exp--;
      }
      mant &= 0x3ffu;
      f = sign | ((exp + 112) << 23) | (mant << 13);
    }
  } else if (exp == 31) {
    f = sign | 0x7f800000u | (mant << 13);  // inf / NaN
  } else {
    f = sign | ((exp + 112) << 23) | (mant << 13);
  }
  float v;
  memcpy(&v, &f, sizeof v);
  return v;
}

// Reads the picture into `out` as RGBA. Returns a hash of it, or 0 if there is none.
// When `tile_prev` is given, the tile hashes of exactly this picture are seeded
// into it, so the next scan_tiles() only reports changes from the frame sent here
// (seeding from a later read would lose the changes in between).
uint64_t scan(std::vector<uint8_t>* out, uint32_t* width, uint32_t* height,
              std::vector<uint64_t>* tile_prev = nullptr) {
  auto lock = g_scanout_lock.load();
  auto unlock = g_scanout_unlock.load();
  Picture p;
  if (!lock || !unlock || !lock(&p)) return 0;
  // The picture must fit in its allocation (#21): a stride the creation path
  // let through (or a surface made another way) must not make this read past
  // the end of the mapping. Skip the frame instead.
  if (!span_fits(p.width, p.height, p.bytes_per_row, p.alloc_size, p.rgba16f ? 8 : 4)) {
    logf("hostlink: front picture %ux%u stride %llu does not fit in %llu bytes, skipping frame",
         p.width, p.height, (unsigned long long)p.bytes_per_row, (unsigned long long)p.alloc_size);
    unlock();
    return 0;
  }
  out->resize(static_cast<size_t>(p.width) * p.height * 4);
  uint8_t* d = out->data();
  constexpr uint64_t kPrime = 0x100000001b3ull;
  uint64_t h0 = 0xcbf29ce484222325ull ^ (static_cast<uint64_t>(p.width) << 32 | p.height);
  uint64_t h1 = 0x9e3779b97f4a7c15ull ^ h0;
  uint64_t h2 = 0xbf58476d1ce4e5b9ull ^ h1;
  uint64_t h3 = 0x94d049bb133111ebull ^ h2;
#ifdef __aarch64__
  const uint8x16_t kSwiz = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
  const uint8x16_t kAlpha = {0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff, 0, 0, 0, 0xff};
#endif
  for (uint32_t y = 0; y < p.height; ++y) {
    const uint8_t* s = p.pixels + y * p.bytes_per_row;
    if (p.rgba16f) {
      for (uint32_t x = 0; x < p.width; ++x, s += 8, d += 4) {
        uint16_t ch[4];
        memcpy(ch, s, sizeof ch);
        for (int c = 0; c < 3; ++c) {
          float v = half_to_float(ch[c]);
          d[c] = v > 0 ? (v >= 1 ? 255 : static_cast<uint8_t>(v * 255 + 0.5f)) : 0;
        }
        d[3] = 0xff;
        uint32_t px;
        memcpy(&px, d, 4);
        h0 = (h0 ^ px) * kPrime;
      }
      continue;
    }
    uint32_t x = 0;
#ifdef __aarch64__
    for (; x + 16 <= p.width; x += 16, s += 64, d += 64) {
      uint8x16_t v0 = vld1q_u8(s);
      uint8x16_t v1 = vld1q_u8(s + 16);
      uint8x16_t v2 = vld1q_u8(s + 32);
      uint8x16_t v3 = vld1q_u8(s + 48);
      vst1q_u8(d, vorrq_u8(vqtbl1q_u8(v0, kSwiz), kAlpha));
      vst1q_u8(d + 16, vorrq_u8(vqtbl1q_u8(v1, kSwiz), kAlpha));
      vst1q_u8(d + 32, vorrq_u8(vqtbl1q_u8(v2, kSwiz), kAlpha));
      vst1q_u8(d + 48, vorrq_u8(vqtbl1q_u8(v3, kSwiz), kAlpha));
      uint64x2_t q0 = veorq_u64(vreinterpretq_u64_u8(v0), vreinterpretq_u64_u8(v2));
      uint64x2_t q1 = veorq_u64(vreinterpretq_u64_u8(v1), vreinterpretq_u64_u8(v3));
      h0 = (h0 ^ vgetq_lane_u64(q0, 0)) * kPrime;
      h1 = (h1 ^ vgetq_lane_u64(q0, 1)) * kPrime;
      h2 = (h2 ^ vgetq_lane_u64(q1, 0)) * kPrime;
      h3 = (h3 ^ vgetq_lane_u64(q1, 1)) * kPrime;
    }
#endif
    for (; x < p.width; ++x, s += 4, d += 4) {
      uint32_t px;
      memcpy(&px, s, 4);
      h0 = (h0 ^ px) * kPrime;
      d[0] = s[2];
      d[1] = s[1];
      d[2] = s[0];
      d[3] = 0xff;
    }
  }
  if (tile_prev) tile::baseline(p.pixels, p.width, p.height, p.bytes_per_row, tile_prev);
  unlock();
  *width = p.width;
  *height = p.height;
  uint64_t hash = h0 ^ (h1 * 0x9e3779b97f4a7c15ull) ^ (h2 * 0xbf58476d1ce4e5b9ull) ^ (h3 * 0x94d049bb133111ebull);
  return hash ? hash : 1;
}

// Reads the picture's changed tiles into `out` (RGBA, tile-major) and `tiles`.
// Returns the number of changed tiles, -1 when the frame resized (the caller
// sends a whole frame instead, which re-seeds the tile hashes), -2 when there
// is no picture yet. `prev` holds one hash per tile of the last frame.
int scan_tiles(std::vector<uint8_t>* out, std::vector<tile::Tile>* tiles, uint32_t* width,
               uint32_t* height, std::vector<uint64_t>* prev) {
  auto lock = g_scanout_lock.load();
  auto unlock = g_scanout_unlock.load();
  Picture p;
  if (!lock || !unlock || !lock(&p)) return -2;
  // Same span check as scan(): tile::damage reads the picture the same way
  // (#21), so a stride that does not fit must skip the frame here too.
  if (!span_fits(p.width, p.height, p.bytes_per_row, p.alloc_size, p.rgba16f ? 8 : 4)) {
    logf("hostlink: front picture %ux%u stride %llu does not fit in %llu bytes, skipping frame",
         p.width, p.height, (unsigned long long)p.bytes_per_row, (unsigned long long)p.alloc_size);
    unlock();
    return -2;
  }
  // tile::damage reads BGRA8; a 16-bit float picture has no tile form, so the
  // caller sends the whole frame through scan(), which converts it (and seeds
  // the tile baseline from the converted frame).
  if (p.rgba16f) {
    unlock();
    return -1;
  }
  int n = tile::damage(p.pixels, p.width, p.height, p.bytes_per_row, out, tiles, prev);
  unlock();
  *width = p.width;
  *height = p.height;
  return n;
}

// One client, on a thread of its own: it gets the picture as it is now, then every change of
// it. Each client's input goes to the one sink.
void* serve_client(void* arg) {
  PanelClient client{static_cast<int>(reinterpret_cast<intptr_t>(arg))};
  const int fd = client.fd;
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  pthread_mutex_lock(&g_lock);
  uint32_t seen = g_changes - 1;  // the picture as it is counts as a change
  uint32_t seen_host = g_host_changes;
  pthread_mutex_unlock(&g_lock);
  pthread_t reader;
  create_host_thread(&reader, nullptr, touch_main, &client);
  std::vector<uint8_t> out;
  std::vector<tile::Tile> tiles;
  std::vector<uint64_t> tile_prev;  // one hash per tile of the last frame sent
  uint64_t sent_hash = 0, scanned_at = 0;
  int sent_power = -1;
  while (true) {
    uint32_t hdr[4] = {};
    pthread_mutex_lock(&g_lock);
    while (!client.gone && g_changes == seen && sent_power == g_power) pthread_cond_wait(&g_cond, &g_lock);
    bool gone = client.gone;
    bool power_changed = !gone && sent_power != g_power;
    if (power_changed) {
      sent_power = g_power;
      hdr[0] = kPowerMagic;
      hdr[1] = g_power;
      hdr[2] = static_cast<uint32_t>(g_refresh_hz);
    }
    pthread_mutex_unlock(&g_lock);
    if (gone) break;
    if (power_changed) {
      if (!write_all(fd, hdr, sizeof hdr)) break;
      continue;
    }
    // The picture changed. Not more often than the client can use.
    uint64_t now = now_ms(), gap = 1000 / kMaxFps;
    if (now - scanned_at < gap) usleep(static_cast<useconds_t>((gap - (now - scanned_at)) * 1000));
    pthread_mutex_lock(&g_lock);
    // Nothing to read for a client that takes none of the host's pictures, where every change
    // since was one of those.
    const bool skip = !client.host_shown && g_changes - seen == g_host_changes - seen_host;
    seen = g_changes;  // changes from here on are another picture
    seen_host = g_host_changes;
    pthread_mutex_unlock(&g_lock);
    if (skip) continue;
    scanned_at = now_ms();
    uint32_t w = 0, h = 0;
    int ntiles = scan_tiles(&out, &tiles, &w, &h, &tile_prev);
    if (ntiles == -2) continue;  // no picture yet
    if (ntiles == -1) {
      // Resized, or the first frame: send the whole picture, and seed the tile
      // hashes from it, so the next change only reports real damage.
      uint64_t hash = scan(&out, &w, &h, &tile_prev);
      if (!hash || hash == sent_hash) continue;  // nothing to show, or the same picture again
      sent_hash = hash;
      hdr[0] = kFrameMagic;
      hdr[1] = w;
      hdr[2] = h;
      hdr[3] = seen;
      if (!write_all(fd, hdr, sizeof hdr) || !write_all(fd, out.data(), out.size())) break;
      continue;
    }
    if (ntiles == 0) continue;  // nothing changed
    uint32_t thdr[5] = {kTileMagic, w, h, seen, static_cast<uint32_t>(ntiles)};
    if (!write_all(fd, thdr, sizeof thdr)) break;
    bool ok = true;
    for (const tile::Tile& t : tiles) {
      uint32_t rhdr[4] = {t.x, t.y, t.w, t.h};
      if (!write_all(fd, rhdr, sizeof rhdr) ||
          !write_all(fd, out.data() + t.off, static_cast<size_t>(t.w) * t.h * 4)) {
        ok = false;
        break;
      }
    }
    if (!ok) break;
  }
  shutdown(fd, SHUT_RDWR);
  pthread_join(reader, nullptr);
  close(fd);
  return nullptr;
}

void* listen_main(void*) {
  int ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(static_cast<uint16_t>(g_port));
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (ls < 0 || bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(ls, 4) != 0) {
    // Another process has the panel (a second framebuffer client), or no network.
    logf("ikernel: panel link: cannot listen on 127.0.0.1:%d: errno %d", g_port, errno);
    if (ls >= 0) close(ls);
    return nullptr;
  }
  logf("ikernel: panel link on 127.0.0.1:%d", g_port);
  while (true) {
    int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    pthread_t thread;
    if (create_host_thread(&thread, nullptr, serve_client, reinterpret_cast<void*>(static_cast<intptr_t>(fd))) != 0) {
      close(fd);
      continue;
    }
    pthread_detach(thread);
  }
  close(ls);
  return nullptr;
}

// ---- the shared-memory display ----

constexpr uint32_t kTileHelloMagic = 0x48504449;  // 'IDPH'
constexpr uint32_t kTileFrameMagic = 0x4d464449;  // 'IDFM'
constexpr uint32_t kResyncMagic = 0x52464449;    // 'IDFR'
constexpr size_t kSlotBytes = 12u << 20;         // one full frame, with room (1170x2532x4 ~ 11.3 MiB).
// A bigger frame does not need a bigger slot: serve_panel_shm sends it inline over the
// socket instead (see below), so 12 MiB is a cap on shared memory, not on picture size.
constexpr int kShmSlots = 2;

// Sends `p` on the stream socket, attaching `sendfd` with SCM_RIGHTS on the
// first byte (plain send() for any remainder after a partial sendmsg).
bool send_with_fd(int fd, const void* p, size_t n, int sendfd) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  msghdr msg{};
  iovec iov{const_cast<void*>(p), n};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  char cbuf[CMSG_SPACE(sizeof(int))];
  if (sendfd >= 0) {
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof cbuf;
    cmsghdr* c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &sendfd, sizeof sendfd);
  }
  while (n) {
    ssize_t w = sendmsg(fd, &msg, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    b += w;
    n -= static_cast<size_t>(w);
    // The fd went with the first byte; the rest is a plain send.
    msg.msg_control = nullptr;
    msg.msg_controllen = 0;
    iov.iov_base = const_cast<uint8_t*>(b);
    iov.iov_len = n;
  }
  return true;
}

// A client of the shared-memory display: display-only, input stays on TCP.
struct ShmClient {
  int fd;
  std::atomic<bool> gone{false};
  std::atomic<bool> resync{false};
  std::atomic<bool> host_shown{true};  // takes the pictures the GPU's host shows itself too
};

// Reads the client's requests (20-byte packets, same shape as the TCP link's
// input) until it closes the connection. Only 'IDFR' (resync) and 'IDNP' (which
// pictures it takes) mean anything here; the rest is ignored.
void* shm_reader_main(void* arg) {
  ShmClient* client = static_cast<ShmClient*>(arg);
  const int fd = client->fd;
  uint8_t pkt[20];
  size_t have = 0;
  while (true) {
    ssize_t r = recv(fd, pkt + have, sizeof pkt - have, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
    have += static_cast<size_t>(r);
    if (have < sizeof pkt) continue;
    have = 0;
    uint32_t magic, w0;
    memcpy(&magic, pkt, 4);
    memcpy(&w0, pkt + 4, 4);
    if (magic == kResyncMagic) {
      client->resync.store(true);
    } else if (magic == kNoPicturesMagic) {
      client->host_shown.store(w0 == 0);
    } else {
      continue;
    }
    pthread_mutex_lock(&g_lock);
    pthread_cond_broadcast(&g_cond);
    pthread_mutex_unlock(&g_lock);
  }
  client->gone.store(true);
  pthread_mutex_lock(&g_lock);
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
  return nullptr;
}

// One client, on a thread of its own: it gets the picture as it is now, then every
// change of it, from the memfd. Same change detection as serve_client; only the
// transport differs (tiles written into the memfd, notification on the socket).
void* serve_panel_shm(void* arg) {
  ShmClient client{static_cast<int>(reinterpret_cast<intptr_t>(arg))};
  const int fd = client.fd;
  const int memfd = static_cast<int>(syscall(SYS_memfd_create, "idroid-panel", 1 /*MFD_CLOEXEC*/));
  if (memfd < 0 || ftruncate(memfd, static_cast<off_t>(kSlotBytes) * kShmSlots) != 0) {
    logf("ikernel: panel shm: cannot make the memfd: errno %d", errno);
    if (memfd >= 0) close(memfd);
    close(fd);
    return nullptr;
  }
  uint32_t hello[4] = {kTileHelloMagic, tile::kSize, static_cast<uint32_t>(kSlotBytes),
                       static_cast<uint32_t>(kSlotBytes) * kShmSlots};
  if (!send_with_fd(fd, hello, sizeof hello, memfd)) {
    close(memfd);
    close(fd);
    return nullptr;
  }
  uint8_t* shm = static_cast<uint8_t*>(mmap(nullptr, kSlotBytes * kShmSlots, PROT_READ | PROT_WRITE,
                                             MAP_SHARED, memfd, 0));
  if (shm == MAP_FAILED) {
    logf("ikernel: panel shm: cannot map the memfd: errno %d", errno);
    close(memfd);
    close(fd);
    return nullptr;
  }
  uint64_t generation[kShmSlots] = {};
  // Frames actually sent to this client, 0, 1, 2, ...: the slot is
  // frame_seq % kShmSlots and the notification carries frame_seq as its
  // sequence. It must NOT be the global change counter (g_changes): a
  // change with no pixel delta sends no frame, so two frames sent in a row
  // can carry change numbers two apart and land in the same slot — the
  // client would read a slot the server is about to overwrite. Keyed on
  // frames sent, consecutive frames always alternate slots.
  uint32_t frame_seq = 0;
  pthread_t reader;
  create_host_thread(&reader, nullptr, shm_reader_main, &client);
  pthread_mutex_lock(&g_lock);
  uint32_t seen = g_changes - 1;  // the picture as it is counts as a change
  uint32_t seen_host = g_host_changes;
  pthread_mutex_unlock(&g_lock);
  std::vector<uint8_t> out;
  std::vector<tile::Tile> tiles;
  std::vector<uint64_t> tile_prev;
  uint64_t sent_hash = 0, scanned_at = 0;
  int sent_power = -1;
  while (true) {
    uint32_t hdr[4] = {};
    pthread_mutex_lock(&g_lock);
    while (!client.gone.load() && !client.resync.load() && g_changes == seen && sent_power == g_power)
      pthread_cond_wait(&g_cond, &g_lock);
    bool gone = client.gone.load();
    bool resync = client.resync.exchange(false);
    bool power_changed = !gone && sent_power != g_power;
    if (power_changed) {
      sent_power = g_power;
      hdr[0] = kPowerMagic;
      hdr[1] = g_power;
      hdr[2] = static_cast<uint32_t>(g_refresh_hz);
    }
    pthread_mutex_unlock(&g_lock);
    if (gone) break;
    if (power_changed) {
      if (!write_all(fd, hdr, sizeof hdr)) break;
      continue;
    }
    // The picture changed. Not more often than the client can use.
    uint64_t now = now_ms(), gap = 1000 / kMaxFps;
    if (now - scanned_at < gap) usleep(static_cast<useconds_t>((gap - (now - scanned_at)) * 1000));
    pthread_mutex_lock(&g_lock);
    // Nothing to read for a client that takes none of the host's pictures, where every change
    // since was one of those.
    const bool skip = !client.host_shown.load() && g_changes - seen == g_host_changes - seen_host;
    seen = g_changes;  // changes from here on are another picture
    seen_host = g_host_changes;
    pthread_mutex_unlock(&g_lock);
    if (skip) continue;
    scanned_at = now_ms();
    uint32_t w = 0, h = 0;
    int ntiles = resync ? -1 : scan_tiles(&out, &tiles, &w, &h, &tile_prev);
    if (ntiles == -2) continue;  // no picture yet
    if (ntiles == -1) {
      // Resized, the first frame, or a resync: a whole frame, and the tile
      // hashes are seeded from it. A resync always gets its frame, even when
      // the picture is the one sent last: the client asked because it lost
      // track of what it has.
      uint64_t hash = scan(&out, &w, &h, &tile_prev);
      if (!hash || (!resync && hash == sent_hash)) continue;
      sent_hash = hash;
      if (static_cast<size_t>(w) * h * 4 + 8 > kSlotBytes) {
        // Bigger than a slot: inline over the socket, like on TCP.
        const uint32_t seq = frame_seq++;
        uint32_t fhdr[4] = {kFrameMagic, w, h, seq};
        if (!write_all(fd, fhdr, sizeof fhdr) || !write_all(fd, out.data(), out.size())) break;
        continue;
      }
      const uint32_t seq = frame_seq++;
      uint64_t gen = ++generation[seq % kShmSlots];
      uint8_t* slot = shm + static_cast<size_t>(seq % kShmSlots) * kSlotBytes;
      memcpy(slot + 8, out.data(), out.size());
      __atomic_store_n(reinterpret_cast<uint64_t*>(slot), gen, __ATOMIC_RELEASE);
      // A plain u32 array, not a struct: a struct with a u64 gets trailing
      // padding (sizeof 32, not 28), which would desync the client's reads.
      uint32_t nhdr[7] = {kTileFrameMagic, w, h, seq, static_cast<uint32_t>(gen),
                          static_cast<uint32_t>(gen >> 32), 0};
      if (!write_all(fd, nhdr, sizeof nhdr)) break;
      continue;
    }
    if (ntiles == 0) continue;  // nothing changed
    const uint32_t seq = frame_seq++;
    uint64_t gen = ++generation[seq % kShmSlots];
    uint8_t* slot = shm + static_cast<size_t>(seq % kShmSlots) * kSlotBytes;
    for (const tile::Tile& t : tiles)
      memcpy(slot + 8 + t.off, out.data() + t.off, static_cast<size_t>(t.w) * t.h * 4);
    __atomic_store_n(reinterpret_cast<uint64_t*>(slot), gen, __ATOMIC_RELEASE);
    uint32_t nhdr[7] = {kTileFrameMagic, w, h, seq, static_cast<uint32_t>(gen),
                        static_cast<uint32_t>(gen >> 32), static_cast<uint32_t>(ntiles)};
    if (!write_all(fd, nhdr, sizeof nhdr)) break;
    bool ok = true;
    for (const tile::Tile& t : tiles) {
      uint32_t rhdr[5] = {t.x, t.y, t.w, t.h, static_cast<uint32_t>(8 + t.off)};
      if (!write_all(fd, rhdr, sizeof rhdr)) {
        ok = false;
        break;
      }
    }
    if (!ok) break;
  }
  munmap(shm, kSlotBytes * kShmSlots);
  close(memfd);
  shutdown(fd, SHUT_RDWR);
  pthread_join(reader, nullptr);
  close(fd);
  return nullptr;
}

void* shm_listen_main(void*) {
  char pathbuf[path::kMax + 32];
  snprintf(pathbuf, sizeof pathbuf, "%s/panel.sock", path::shm_dir());
  mkdir(path::shm_dir(), 0755);  // the shm dir is normally there already
  unlink(pathbuf);               // a stale socket from an earlier run
  int ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  if (strlen(pathbuf) >= sizeof sa.sun_path) {
    logf("ikernel: panel shm: socket path too long: %s", pathbuf);
    if (ls >= 0) close(ls);
    return nullptr;
  }
  snprintf(sa.sun_path, sizeof sa.sun_path, "%s", pathbuf);
  if (ls < 0 || bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0 || listen(ls, 4) != 0) {
    logf("ikernel: panel shm: cannot listen on %s: errno %d", pathbuf, errno);
    if (ls >= 0) close(ls);
    return nullptr;
  }
  logf("ikernel: panel shm on %s", pathbuf);
  while (true) {
    int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
      break;
    }
    pthread_t thread;
    if (create_host_thread(&thread, nullptr, serve_panel_shm, reinterpret_cast<void*>(static_cast<intptr_t>(fd))) != 0) {
      close(fd);
      continue;
    }
    pthread_detach(thread);
  }
  close(ls);
  return nullptr;
}

// ---- the battery ----

constexpr uint32_t kBatteryMagic = 0x54424449;  // 'IDBT'
std::mutex g_battery_fds_lock;
int g_battery_listener = -1;
int g_battery_client = -1;

bool valid_battery_report(const battery::Report& r) {
  return r.percent >= 0 && r.percent <= 100 &&
         r.status >= 1 && r.status <= battery::kStatusFull &&
         r.plugged >= 0 && (r.present == 0 || r.present == 1) &&
         r.temperature >= -2731 && r.temperature <= 2000 &&
         r.voltage >= 0 && r.voltage <= 100000 &&
         r.current >= -100000 && r.current <= 100000 &&
         r.charge >= -1 && r.cycles >= -1;
}

// The fuel gauge's readings, from one client at a time, for as long as the system runs.
void* battery_main(void*) {
  const int ls = g_battery_listener;
  const uid_t uid = getuid();
  while (true) {
    pollfd ready{ls, POLLIN, 0};
    if (poll(&ready, 1, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    int fd;
    {
      // The listener is nonblocking so fork only waits for the descriptor
      // to be recorded, never for a client to connect.
      std::lock_guard<std::mutex> hold(g_battery_fds_lock);
      fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR || errno == EAGAIN) continue;
        break;
      }
      g_battery_client = fd;
    }
    ucred peer{};
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == uid) {
      uint8_t record[4 + sizeof(battery::Report)];
      size_t have = 0;
      while (true) {
        ssize_t r = recv(fd, record + have, sizeof record - have, 0);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        have += static_cast<size_t>(r);
        if (have < sizeof record) continue;
        have = 0;
        uint32_t magic;
        memcpy(&magic, record, 4);
        if (magic != kBatteryMagic) break;
        battery::Report reading;
        memcpy(&reading, record + 4, sizeof reading);
        if (valid_battery_report(reading)) battery::report(reading);
      }
    }
    std::lock_guard<std::mutex> hold(g_battery_fds_lock);
    close(fd);
    g_battery_client = -1;
  }
  std::lock_guard<std::mutex> hold(g_battery_fds_lock);
  close(ls);
  g_battery_listener = -1;  return nullptr;
}

// ---- the speaker ----

constexpr uint32_t kAudioMagic = 0x55414449;  // 'IDAU'

// One audio hub per process (V49): a single thread serves every open of
// /dev/idroid-audio and the one listener, instead of a thread per open.
// Threads used to pile up when the guest opened without closing, and a
// fd inherited across fork kept its thread alive after the opener died.
// An input's first record is its format; the first format any input
// sends is the one the client hears first. The hub lives while the
// process lives; an input leaves when the guest closes its end.
struct AudioInput {
  int in;                    // the socketpair end the guest writes to
  uint32_t format[4] = {};   // format[0] == 0: not seen yet
  size_t may_lag = 0;        // bytes the client may lag this input by (200 ms)
};
std::mutex g_audio_lock;
std::vector<AudioInput> g_audio_inputs;  // g_audio_lock
int g_audio_wake = -1;                   // eventfd: audio_open pokes the hub
bool g_audio_started = false;            // g_audio_lock

void audio_hub_wake() {
  if (g_audio_wake >= 0) {
    uint64_t one = 1;
    ssize_t w = write(g_audio_wake, &one, sizeof one);
    (void)w;
  }
}

void audio_hub_drop_input(int in) {
  std::lock_guard<std::mutex> hold(g_audio_lock);
  for (size_t k = 0; k < g_audio_inputs.size(); ++k)
    if (g_audio_inputs[k].in == in) {
      g_audio_inputs.erase(g_audio_inputs.begin() + static_cast<long>(k));
      return;
    }
}

// The hub: what the guests' drivers write (one record per write), out to
// the socket's client.
void* audio_hub(void*) {
  int ls = -1;
  if (g_port > 0) {
    // (V36): a restarted audiomxd whose old thread still holds the port
    // used to leave the audio thread listener-less forever. Retry the
    // bind with backoff instead of failing once.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (ls < 0) {
      ls = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
      if (ls >= 0) {
        int one = 1;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in sa{};
        sa.sin_family = AF_INET;
        sa.sin_port = htons(static_cast<uint16_t>(g_port + 1));
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0 && listen(ls, 1) == 0) break;
        close(ls);
        ls = -1;
      }
      if (std::chrono::steady_clock::now() >= deadline) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(250));
    }
    if (ls < 0) logf("ikernel: audio link: cannot listen on 127.0.0.1:%d: errno %d", g_port + 1, errno);
    else logf("ikernel: audio link on 127.0.0.1:%d", g_port + 1);
  }
  uint32_t format[4] = {};  // the first format any input sent; format[0] == 0: none yet
  int client = -1;
  bool client_has_format = false;
  // What the client's socket has not taken yet: a fixed ring buffer (#11).
  // 1 MiB holds may_lag (200 ms, ~35 KB at 44.1 kHz/16-bit/stereo) plus a
  // 64 KiB record with room to spare; a failed append drops the record,
  // the may_lag semantics (a client too far behind loses cycles).
  // On the heap, not the stack: this thread runs on a default pthread stack
  // (bionic: 1 MiB minus the signal stack, ~992 KiB), and a 1 MiB stack
  // object overflows it at the first touch of the frame's low end — which
  // killed audiomxd with a silent host SIGSEGV on every boot (the faulting
  // host thread has no ikernel altstack, so the handler never got to log).
  std::unique_ptr<audio_ring::Ring<1 << 20>> out =
      std::make_unique<audio_ring::Ring<1 << 20>>();
  std::vector<uint8_t> record(1 << 16);
  // This hub's per-input state, by fd: only this thread reads and writes
  // it, so it lives here, not in the shared list (which only says which
  // fds are registered).
  std::vector<AudioInput> states;
  auto drop_client = [&] {
    if (client >= 0) close(client);
    client = -1;
    out->clear();
  };
  while (true) {
    if (client >= 0 && !client_has_format && format[0]) {
      const uint8_t* f = reinterpret_cast<const uint8_t*>(format);
      out->append(f, sizeof format);  // 16 bytes into an empty 1 MiB ring: always fits
      client_has_format = true;
    }
    while (client >= 0 && !out->empty()) {
      // Send the first contiguous chunk; when the data wraps, the next
      // iteration sends the rest. No memmove: consume only advances the
      // read position (#11).
      auto seg = out->read_segment();
      ssize_t w = send(client, seg.ptr, seg.len, MSG_NOSIGNAL | MSG_DONTWAIT);
      if (w > 0) {
        out->consume(static_cast<size_t>(w));
      } else if (w < 0 && errno == EINTR) {
        continue;
      } else {
        if (!(w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) drop_client();
        break;
      }
    }
    // The inputs, the wake event, the listener and the client.
    std::vector<AudioInput> inputs;
    {
      std::lock_guard<std::mutex> hold(g_audio_lock);
      inputs = g_audio_inputs;
    }
    std::vector<pollfd> fds;
    fds.reserve(inputs.size() + 3);
    for (const auto& in : inputs) fds.push_back({in.in, POLLIN, 0});
    const size_t wake_at = fds.size();
    fds.push_back({g_audio_wake, POLLIN, 0});
    const size_t ls_at = fds.size();
    fds.push_back({ls, POLLIN, 0});
    const size_t client_at = fds.size();
    fds.push_back({client, static_cast<short>(POLLIN | (out->empty() ? 0 : POLLOUT)), 0});
    if (poll(fds.data(), static_cast<nfds_t>(fds.size()), -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (fds[wake_at].revents & (POLLIN | POLLHUP | POLLERR)) {
      uint64_t v = 0;
      ssize_t r = read(g_audio_wake, &v, sizeof v);
      (void)r;
    }
    if (fds[client_at].revents & (POLLIN | POLLHUP | POLLERR)) {
      // A client sends nothing: this is its end of the connection closing.
      uint8_t byte;
      ssize_t r = recv(client, &byte, 1, MSG_DONTWAIT);
      if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) drop_client();
    }
    if (fds[ls_at].revents & POLLIN) {
      int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0) {  // the newcomer is the client
        drop_client();
        int one = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        client = fd;
        client_has_format = false;
      }
    }
    for (size_t i = 0; i < inputs.size(); ++i) {
      if (!(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
      int in = inputs[i].in;
      ssize_t r = recv(in, record.data(), record.size(), MSG_DONTWAIT);
      if (r <= 0 && (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))) {
        // Closed (or broken) by the guest: leave the hub (V49).
        for (size_t k = 0; k < states.size(); ++k)
          if (states[k].in == in) {
            states.erase(states.begin() + static_cast<long>(k));
            break;
          }
        audio_hub_drop_input(in);
        close(in);
        continue;
      }
      if (r < 0) continue;  // EAGAIN/EWOULDBLOCK/EINTR: nothing to read
      AudioInput* state = nullptr;
      for (auto& s : states)
        if (s.in == in) { state = &s; break; }
      if (!state) {
        states.push_back({in, {}, 0});
        state = &states.back();
      }
      if (!state->format[0]) {
        uint32_t f[4] = {};
        if (r == sizeof f) memcpy(f, record.data(), sizeof f);
        // (V48): the format comes from the guest — validate its ranges
        // before trusting it: bits=7 made f[3]/8 zero and dropped every
        // record after the first, and extreme rate/channels overflowed
        // the may_lag product.
        if (f[0] != kAudioMagic || f[1] < 8000 || f[1] > 192000 || f[2] < 1 || f[2] > 8 ||
            (f[3] != 8 && f[3] != 16 && f[3] != 24 && f[3] != 32)) {
          logf("ikernel: audio link: the device's first write is not a format");
          for (size_t k = 0; k < states.size(); ++k)
            if (states[k].in == in) {
              states.erase(states.begin() + static_cast<long>(k));
              break;
            }
          audio_hub_drop_input(in);
          close(in);
          continue;
        }
        memcpy(state->format, f, sizeof f);
        uint64_t lag = static_cast<uint64_t>(f[1]) * f[2] * (f[3] / 8) / 5;
        state->may_lag = lag > (1u << 20) ? (1u << 20) : static_cast<size_t>(lag);
        if (!format[0]) memcpy(format, f, sizeof f);
        logf("ikernel: speaker: %u Hz, %u channels, %u bits", f[1], f[2], f[3]);
      } else if (client >= 0 && client_has_format && out->size() <= state->may_lag) {
        // A failed append (ring full) drops the record: the may_lag
        // semantics, a client too far behind loses cycles (#11).
        out->append(record.data(), static_cast<size_t>(r));
      }
    }
  }
  drop_client();
  if (ls >= 0) close(ls);
  return nullptr;
}

}  // namespace

int audio_open(bool cloexec) {
  g_audio_owner = getpid();  // the speaker's server: it, and no other, reports the volume
  // Records, so that a write is taken whole or not at all.
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) return -1;
  fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK);
  if (!cloexec) fcntl(pair[1], F_SETFD, 0);
  // (V49): one hub per process — start it on the first open, then only
  // register this input with it.
  bool start = false;
  {
    std::lock_guard<std::mutex> hold(g_audio_lock);
    if (!g_audio_started) {
      g_audio_wake = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
      if (g_audio_wake < 0) {
        close(pair[0]);
        close(pair[1]);
        return -1;
      }
      g_audio_started = true;
      start = true;
    }
    g_audio_inputs.push_back({pair[0], {}, 0});
  }
  if (start) {
    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    // The audio thread needs only a small stack now that the 1 MiB ring lives
    // on the heap; say so explicitly, so a host with a small default stack
    // (bionic: ~1 MiB) behaves the same as the build host (glibc: 8 MiB).
    pthread_attr_setstacksize(&attr, 256 * 1024);
    int e = create_host_thread(&t, &attr, audio_hub, nullptr);
    pthread_attr_destroy(&attr);
    if (e != 0) {
      // No hub thread: forget the start, or the next open would register
      // an input nobody serves.
      {
        std::lock_guard<std::mutex> hold(g_audio_lock);
        g_audio_started = false;
        if (g_audio_wake >= 0) close(g_audio_wake);
        g_audio_wake = -1;
      }
      audio_hub_drop_input(pair[0]);
      close(pair[0]);
      close(pair[1]);
      errno = e;
      return -1;
    }
  } else {
    audio_hub_wake();
  }
  return pair[1];
}

void reset_after_fork() {
  // The hub thread did not survive the fork: the child starts its own on
  // the next open (V49). Inputs the parent's hub still serves stay out of
  // this list — the child's copy of it is dropped, not the fds (closing
  // one here would take it from the parent's hub too). The parent's wake
  // eventfd is closed in the child only: the parent keeps its reference.
  std::lock_guard<std::mutex> hold(g_audio_lock);
  g_audio_inputs.clear();
  g_audio_started = false;
  if (g_audio_wake >= 0) close(g_audio_wake);
  g_audio_wake = -1;
}

// ---- /dev/fsevents: a deaf stub of the FSEvents device ----
//
// CarbonCore's fmod_watching opens /dev/fsevents and clones it
// (FSEVENTS_CLONE, struct fsevent_clone_args: { int8_t *event_list;
// int32 num_events; int32 event_queue_depth; int32 *fd }, 24 bytes —
// layout from XNU's bsd/sys/fsevents.h, confirmed against the
// _fmod_watching disassembly in the dyld cache, where the clone's fd is
// written through the 4th field and the watcher then read()s it in a loop).
// The host has no such device, so open used to fail with ENOENT and
// coreservicesd aborted. Here both the master and the clone are eventfds
// whose counter stays 0: a read on them blocks forever, so the watcher
// thread waits without ever seeing an event. Real events (inotify-backed)
// are a follow-up; for the first boot a deaf watcher is enough.
namespace {
std::mutex g_fsevents_lock;
std::vector<int> g_fsevents_fds;  // host fds handed out as /dev/fsevents (master or clone)
std::atomic<bool> g_fsevents_logged{false};
bool fsevents_is_fd_locked(int fd) {
  for (int f : g_fsevents_fds)
    if (f == fd) return true;
  return false;
}
}  // namespace

int fsevents_open(bool cloexec) {
  int fd = eventfd(0, cloexec ? EFD_CLOEXEC : 0);
  if (fd < 0) return -1;
  {
    std::lock_guard<std::mutex> h(g_fsevents_lock);
    g_fsevents_fds.push_back(fd);
  }
  if (!g_fsevents_logged.exchange(true))
    ILOG(kPath, "fsevents stub: /dev/fsevents opened (deaf watcher, no events)");
  return fd;
}

bool fsevents_is_fd(int fd) {
  std::lock_guard<std::mutex> h(g_fsevents_lock);
  return fsevents_is_fd_locked(fd);
}

void fsevents_closed(int fd) {
  std::lock_guard<std::mutex> h(g_fsevents_lock);
  auto& v = g_fsevents_fds;
  v.erase(std::remove(v.begin(), v.end(), fd), v.end());
}

void fsevents_note_dup(int from, int to) {
  if (from == to || to < 0) return;
  std::lock_guard<std::mutex> h(g_fsevents_lock);
  if (fsevents_is_fd_locked(from) && !fsevents_is_fd_locked(to)) g_fsevents_fds.push_back(to);
}

int fsevents_clone_fd(int fd) {
  int flags = 0;
  {
    std::lock_guard<std::mutex> h(g_fsevents_lock);
    if (!fsevents_is_fd_locked(fd)) {
      errno = ENOTTY;
      return -1;
    }
    if (fcntl(fd, F_GETFD) & FD_CLOEXEC) flags = EFD_CLOEXEC;
  }
  // A second, independent eventfd: a read on it blocks forever (the
  // counter stays 0), so the watcher's read loop waits without events.
  int clone = eventfd(0, flags);
  if (clone < 0) return -1;
  {
    std::lock_guard<std::mutex> h(g_fsevents_lock);
    g_fsevents_fds.push_back(clone);
  }
  return clone;
}

// ---- the speaker's volume ----

const char* g_volume_socket = nullptr;  // beside the root: the app connects there

std::mutex g_volume_fds_lock;
int g_volume_listener = -1;     // the link's listener, closed in forked children
bool g_volume_opening = false;  // the check and the bind are apart

void volume_before_fork() { g_volume_fds_lock.lock(); }

void volume_after_fork(bool child) {
  if (child && g_volume_listener >= 0) {
    close(g_volume_listener);
    g_volume_listener = -1;
  }
  g_volume_fds_lock.unlock();
}

// The guest's records, to the app that plays the sound: nothing comes back.
void* volume_main(void* arg) {
  const int in = static_cast<int>(reinterpret_cast<intptr_t>(arg));
  int ls = -1;
  if (g_volume_socket) {
    ls = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ls >= 0) {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_listener = ls;
    }
    sockaddr_un sa{};
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", g_volume_socket);
    // A socket an earlier boot left is replaced only if nothing answers at it.
    auto bind_here = [&]() {
      if (bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0) return listen(ls, 1) == 0;
      if (errno != EADDRINUSE) return false;
      // One process at a time: the check and the unlink would race otherwise.
      std::string lock_path = std::string(g_volume_socket) + ".lock";
      int lf = open(lock_path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (lf >= 0) flock(lf, LOCK_EX);
      bool taken = bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
      if (!taken && errno == EADDRINUSE) {
        struct stat st{};
        if (lstat(g_volume_socket, &st) == 0 && S_ISSOCK(st.st_mode)) {
          int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
          bool alive = probe >= 0 && connect(probe, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
          if (probe >= 0) close(probe);
          if (!alive) {  // a leftover, not a listener that serves the app
            unlink(g_volume_socket);
            taken = bind(ls, reinterpret_cast<sockaddr*>(&sa), sizeof sa) == 0;
          }
        }
      }
      if (taken) taken = listen(ls, 1) == 0;  // under the lock: another process waits for it
      if (lf >= 0) {
        flock(lf, LOCK_UN);
        close(lf);
      }
      return taken;
    };
    if (ls < 0 || !bind_here()) {
      logf("ikernel: volume link: cannot listen on %s: errno %d", g_volume_socket, errno);
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      if (g_volume_listener == ls) g_volume_listener = -1;
      if (ls >= 0) close(ls);
      ls = -1;
    } else {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_opening = false;
      logf("ikernel: volume link on %s", g_volume_socket);
    }
  }
  if (ls < 0) {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    g_volume_opening = false;  // no socket at all: the name is free again
  }
  int client = -1;
  int polled_client = -1;
  uint8_t record[8];
  uint8_t last[8];  // the guest's latest, for a client that comes
  bool have_last = false;
  uint8_t pending[8];  // what the app's socket could not take yet
  bool have_pending = false;
  uint8_t inrec[8];    // from the app, kept while it is partial
  int have_in = 0;
  while (true) {
    polled_client = client;
    pollfd fds[3] = {{in, POLLIN, 0}, {ls, POLLIN, 0},
                     {client, static_cast<short>(POLLIN | POLLHUP | POLLERR | (have_pending ? POLLOUT : 0)), 0}};
    if (poll(fds, 3, -1) < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (ls >= 0 && (fds[1].revents & POLLIN)) {
      int fd = accept4(ls, nullptr, nullptr, SOCK_CLOEXEC);
      if (fd >= 0) {
        ucred peer{};
        socklen_t len = sizeof peer;
        // The app's user and no other: the socket is in the app's own directory.
        if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) != 0 || peer.uid != getuid()) {
          close(fd);
        } else {
          if (client >= 0) close(client);
          client = fd;
          have_pending = false;  // what the last client could not take is not this one's
          have_in = 0;
          fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
          // What iOS has now: a link that comes back must not wait for a change.
          if (have_last) send(client, last, sizeof last, MSG_DONTWAIT | MSG_NOSIGNAL);
        }
      }
    }
    if (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
      ssize_t n = read(in, record, sizeof record);
      if (n == 0) break;  // the driver closed the device: nothing left to relay
      if (n < 0 && errno != EAGAIN && errno != EINTR) continue;
      if (n == static_cast<ssize_t>(sizeof record)) {
        uint32_t magic;
        memcpy(&magic, record, 4);
        if (magic == kVolumeMagic) {
          memcpy(last, record, sizeof last);
          have_last = true;
        }
        // Never wait on the app: a record it cannot take now is the app's to miss, not the
        // driver's to stall on.
        if (magic == kVolumeMagic) {
          if (send(client, record, sizeof record, MSG_DONTWAIT | MSG_NOSIGNAL) < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
              memcpy(pending, record, sizeof pending);  // sent when the socket takes it
              have_pending = true;
            } else {
              close(client);
              client = -1;
            }
          } else {
            have_pending = false;  // this one is newer than what waited
          }
        }
      }
    }
    if (client >= 0 && client == polled_client && (fds[2].revents & POLLIN)) {
      ssize_t n = recv(client, inrec + have_in, sizeof inrec - have_in, MSG_DONTWAIT);
      if (n > 0) {
        have_in += static_cast<int>(n);
        if (have_in == static_cast<int>(sizeof inrec)) {
          uint32_t magic;
          memcpy(&magic, inrec, 4);
          // A volume the phone set goes to the guest, which applies it to iOS's own.
          if (magic == kVolumeMagic) send(in, inrec, sizeof inrec, MSG_DONTWAIT | MSG_NOSIGNAL);
          have_in = 0;
        }
      } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        close(client);
        client = -1;
        have_in = 0;
      }
    }
    if (client >= 0 && client == polled_client && have_pending && (fds[2].revents & POLLOUT)) {
      if (send(client, pending, sizeof pending, MSG_DONTWAIT | MSG_NOSIGNAL) >= 0) have_pending = false;
    }
    if (client >= 0 && client == polled_client && (fds[2].revents & (POLLHUP | POLLERR))) {
      close(client);  // the client the poll looked at, not one taken since
      client = -1;
    }
  }
  if (client >= 0) close(client);
  {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    if (g_volume_listener == ls) g_volume_listener = -1;
    if (ls >= 0) close(ls);
  }
  close(in);
  return nullptr;
}

int volume_open(bool cloexec) {
  // The volume is the speaker's, and only the process that serves the speaker reports it: an
  // identity by what a process holds, not by a path a guest could put a file at.
  if (g_audio_owner == 0 || getpid() != g_audio_owner) {
    errno = EPERM;
    return -1;
  }
  {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    if (g_volume_listener >= 0 || g_volume_opening) {  // a second open would take the socket
      errno = EBUSY;
      return -1;
    }
    g_volume_opening = true;
  }
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) != 0) {
    std::lock_guard<std::mutex> hold(g_volume_fds_lock);
    g_volume_opening = false;
    return -1;
  }
  fcntl(pair[1], F_SETFL, fcntl(pair[1], F_GETFL) | O_NONBLOCK);
  if (!cloexec) fcntl(pair[1], F_SETFD, 0);
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int e = create_host_thread(&t, &attr, volume_main, reinterpret_cast<void*>(static_cast<intptr_t>(pair[0])));
  pthread_attr_destroy(&attr);
  if (e != 0) {
    close(pair[0]);
    close(pair[1]);
    {
      std::lock_guard<std::mutex> hold(g_volume_fds_lock);
      g_volume_opening = false;
    }
    errno = e;
    return -1;
  }
  return pair[1];
}

void start() {
  if (g_port <= 0 || g_started.exchange(true)) return;
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  create_host_thread(&t, &attr, listen_main, nullptr);
  create_host_thread(&t, &attr, shm_listen_main, nullptr);
  pthread_attr_destroy(&attr);
}

bool serve_battery(const char* path) {
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (strlen(path) >= sizeof addr.sun_path) {
    logf("ikernel: battery link: socket path is too long");
    return false;
  }
  strcpy(addr.sun_path, path);
  auto bound = [&](int fd) { return bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0; };
  // A socket left by an ikernel that is gone is in the way; anything else at the path (a
  // file, a socket that answers) stays. The app kills the last system just before it boots
  // this one, so a socket that answers gets a second to stop.
  struct stat st;
  auto stale = [&]() {
    if (lstat(path, &st) != 0 || !S_ISSOCK(st.st_mode)) return false;
    // Nonblocking: a listener whose backlog is full answers EAGAIN, and is not stale.
    for (int tries = 0; tries < 20; ++tries) {
      int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
      if (probe < 0) return false;
      const int r = connect(probe, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
      const int err = errno;
      close(probe);
      if (r != 0 && err != EAGAIN && err != EINPROGRESS) return err == ECONNREFUSED;
      usleep(50000);
    }
    return false;
  };
  // The socket it found stale is the one it removes: same device and inode.
  auto still_there = [&]() {
    struct stat now;
    return lstat(path, &now) == 0 && now.st_dev == st.st_dev && now.st_ino == st.st_ino;
  };
  // Two ikernels starting on the same path take turns from the stale check to listen(), so
  // neither removes the socket the other has just made. The lock file stays beside it.
  char lock_path[sizeof addr.sun_path + 8];
  snprintf(lock_path, sizeof lock_path, "%s.lock", path);
  const int lock = open(lock_path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock < 0 || flock(lock, LOCK_EX) != 0) {
    logf("ikernel: battery link: cannot lock %s: errno %d", lock_path, errno);
    if (lock >= 0) close(lock);
    return false;
  }
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  bool ok = fd >= 0 && bound(fd);
  if (fd >= 0 && !ok && errno == EADDRINUSE && stale() && still_there() && unlink(path) == 0) ok = bound(fd);
  ok = ok && listen(fd, 1) == 0;
  const int listen_errno = errno;
  close(lock);  // closing it unlocks
  if (!ok) {
    logf("ikernel: battery link: cannot listen on %s: errno %d", path, listen_errno);
    if (fd >= 0) close(fd);
    return false;
  }
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  g_battery_listener = fd;
  int err = create_host_thread(&t, &attr, battery_main, nullptr);
  pthread_attr_destroy(&attr);
  if (err != 0) {
    logf("ikernel: battery link: cannot start listener: errno %d", err);
    close(fd);
    g_battery_listener = -1;
    unlink(path);
    return false;
  }
  return true;
}

void battery_before_fork() { g_battery_fds_lock.lock(); }

void battery_after_fork(bool child) {
  if (child) {
    if (g_battery_client >= 0) close(g_battery_client);
    if (g_battery_listener >= 0) close(g_battery_listener);
    g_battery_client = g_battery_listener = -1;
  }
  g_battery_fds_lock.unlock();
}

void set_input_sink(InputSink sink) { g_sink.store(sink); }

void power(bool on) {
  pthread_mutex_lock(&g_lock);
  g_power = on;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

void set_scanout(bool (*lock)(Picture*), void (*unlock)()) {
  g_scanout_lock.store(lock);
  g_scanout_unlock.store(unlock);
}

void changed(bool shown_by_host) {
  if (g_port <= 0) return;
  start();
  pthread_mutex_lock(&g_lock);
  ++g_changes;
  if (shown_by_host) ++g_host_changes;
  pthread_cond_broadcast(&g_cond);
  pthread_mutex_unlock(&g_lock);
}

}  // namespace idroid::hostlink
