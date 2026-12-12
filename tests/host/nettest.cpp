// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for AF_UNIX sockets (V5): net_call answers socket/bind/connect/
// sendto/recvfrom/getsockname/getpeername/listen/accept for domain 1 with
// the guest path translated to a host socket under the boot's shared
// directory, and still answers EAFNOSUPPORT/EPROTONOSUPPORT where it
// should. The guest path round-trips through the /var -> private/var
// symlink, so getsockname answers the resolved path. Since the pf3.8
// launchd-abort fix it also links the real kernel/bsd_fs.cpp, so the test
// can run the launchd scenario end to end: bind, then chmod(path, 0666)
// and unlink(path) through fs_call — both must act on the host socket
// file, not fail with ENOENT in the guest fs. Links the real
// kernel/bsd_net.cpp + bsd_fs.cpp + path.cpp + darwin.cpp; the rest of the
// kernel is stubs below. Runs under qemu-aarch64-static (the guest buffers
// go through guest_setup.h, same as migtest).
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <dirent.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#include <vector>

#include "guest_setup.h"
#include "../../kernel/bsd_net.h"
#include "../../kernel/darwin.h"
#include "../../kernel/gen/trap_names.inc"
#include "../../kernel/guestmem.h"
#include "../../kernel/identity.h"
#include "../../kernel/proc.h"
#include "../../kernel/path.h"
#include "../../kernel/proc.h"
#include "../../kernel/shm.h"
#include "../../kernel/trap.h"
#include "../../kernel/vm.h"

namespace idroid {
// Minimal stubs: the test only needs logf/fatal to link (fatal is never hit
// on a passing run), the log mask for ILOG, and the kernel pieces
// bsd_net.cpp calls that are not linked here.
uint32_t g_log_mask = 0;
char g_log_only[256] = {};
char g_exe_path[1024] = {};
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
namespace kevent {
// connect_socket marks a connecting fd for kevent; the test never waits on
// one, but the symbol must link.
void socket_connecting(int) {}
}  // namespace kevent
namespace memobj {
// recvfrom retries a faulted buffer through prepare_write; the test's
// buffers are mapped, so this never runs, but the symbol must link.
bool prepare_write(uint64_t, uint64_t) { return false; }
}  // namespace memobj
namespace trap {
// bsd.cpp declares it; the definition lives in bsd_net.cpp.
bool net_call(int n, const uint64_t* a, Sys* out);
// bsd.cpp declares it; the definition lives in bsd_fs.cpp.
bool fs_call(Ctx& c, int n, const uint64_t* a, Sys* out);
// trap.cpp's name for a BSD syscall number; only used by an ILOG.
const char* bsd_name(int) { return "?"; }
}  // namespace trap
namespace proc {
// bsd_fs.cpp reads the caller's credentials (clone/chown); the chmod/unlink
// paths under test never touch them, but the symbols must link. Root, like
// launchd (pid 1).
Cred& cred() {
  static Cred c{0, 0, 0, 0, 0, 0};
  return c;
}
int32_t self_pid() { return 1; }
int assume_identity(uint32_t uid, uint32_t gid) {
  cred().euid = uid;
  cred().egid = gid;
  return 0;
}
bool cred_of_pid(int32_t pid, Cred* out) {
  if (pid != 1 || !out) return false;
  *out = cred();
  return true;
}
bool info_of_pid(int32_t, Info*) { return false; }
}  // namespace proc
namespace identity {
// bsd_sysctl.cpp reads the identity; the phone's defaults.
const Identity& get() {
  static Identity id;
  return id;
}
}  // namespace identity
namespace shm {
// bsd_fs.cpp wakes/waits on futex words on paths this test never takes.
void wake_all(std::atomic<uint32_t>*) {}
bool wait(std::atomic<uint32_t>*, uint32_t, int64_t) { return true; }
}  // namespace shm
// log.cpp's helper: whether a host path is a log file (O_TRUNC guard).
bool is_log_file(int, const char*) { return false; }
}  // namespace idroid

using namespace idroid;
using namespace idroid::gen;
namespace d = idroid::darwin;

static int failures = 0;
static int checks = 0;
#define CHECK(cond, ...) do { \
  ++checks; \
  if (!(cond)) { ++failures; std::printf("FAIL %s:%d: ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } \
} while (0)

// One BSD call through net_call. The args are the guest syscall's (fd, ...).
static trap::Sys net(int n, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0,
               uint64_t a4 = 0, uint64_t a5 = 0) {
  uint64_t a[6] = {a0, a1, a2, a3, a4, a5};
  trap::Sys out;
  bool handled = trap::net_call(n, a, &out);
  CHECK(handled, "net_call %d should be handled", n);
  return out;
}

// One BSD call through fs_call. fs_call never touches the trap context
// (no uc/th use in the fs family), so a default Ctx stands in.
static trap::Sys fs(int n, uint64_t a0 = 0, uint64_t a1 = 0, uint64_t a2 = 0, uint64_t a3 = 0,
               uint64_t a4 = 0, uint64_t a5 = 0) {
  uint64_t a[6] = {a0, a1, a2, a3, a4, a5};
  trap::Sys out;
  trap::Ctx c{};
  bool handled = trap::fs_call(c, n, a, &out);
  CHECK(handled, "fs_call %d should be handled", n);
  return out;
}

// A guest path string in guest memory.
static uint64_t guest_str(const char* s) {
  uint64_t g = guest_test::alloc(strlen(s) + 1);
  guest_test::put(g, s, strlen(s) + 1);
  return g;
}

// A Darwin sockaddr_un for a guest path, in guest memory. Returns its guest
// address; *socklen gets the socklen to pass (sun_len).
static uint64_t darwin_un(const char* path, uint32_t* socklen) {
  uint32_t len = static_cast<uint32_t>(2 + strlen(path) + 1);
  std::vector<uint8_t> b(len);
  b[0] = static_cast<uint8_t>(len);
  b[1] = 1;  // AF_UNIX
  memcpy(b.data() + 2, path, strlen(path) + 1);
  uint64_t g = guest_test::alloc(len);
  guest_test::put(g, b.data(), b.size());
  *socklen = len;
  return g;
}

// Reads a Darwin sockaddr_un back out of guest memory (as getsockname /
// getpeername / accept write it): sun_len, family, path.
struct UnAddr {
  uint8_t len = 0, family = 0;
  char path[105] = {};
  uint32_t total = 0;
};
static UnAddr read_un(uint64_t g_addr, uint64_t g_len) {
  UnAddr u;
  uint8_t hdr[2] = {};
  guest_test::get(hdr, g_addr, 2);
  u.len = hdr[0];
  u.family = hdr[1];
  if (u.len > 2) guest_test::get(u.path, g_addr + 2, u.len - 2 > 104 ? 104 : u.len - 2);
  uint32_t total = 0;
  guest_test::get(&total, g_len, 4);
  u.total = total;
  return u;
}

// A (dst, len) pair for the address-taking calls: a 106-byte guest buffer
// and a guest uint32 holding its size.
struct AddrBuf {
  uint64_t addr, len;
};
static AddrBuf addr_buf() {
  AddrBuf b{guest_test::alloc(106), guest_test::alloc(4)};
  uint32_t size = 106;
  guest_test::put(b.len, &size, 4);
  return b;
}

static void mkdir_p(const std::string& path) {
  for (size_t i = 1; i <= path.size(); ++i) {
    if (i == path.size() || path[i] == '/') mkdir(path.substr(0, i).c_str(), 0777);
  }
}

int main() {
  // Unbuffered: a hang or crash under qemu must not swallow the progress.
  setvbuf(stdout, nullptr, _IONBF, 0);
  if (!guest_test::init()) {
    std::printf("guest setup failed\n");
    return 1;
  }
  const std::string root = "/tmp/nettest-root";
  const std::string shm_parent = "/tmp/nettest-shm";
  mkdir_p(root + "/private/var/run");
  mkdir_p(shm_parent);
  // /var -> private/var, like the real rootfs, so the translation has a
  // symlink to resolve.
  symlink("private/var", (root + "/var").c_str());
  idroid::path::set_root(root.c_str());
  idroid::path::set_shm_parent(shm_parent.c_str());
  // The shared directory persists between runs (it is this test's /tmp
  // scratch): drop socket files from an earlier run, so the count below
  // only sees what this run binds.
  {
    DIR* dir = opendir(idroid::path::shm_dir());
    if (dir) {
      for (dirent* e = readdir(dir); e; e = readdir(dir)) {
        std::string name = e->d_name;
        if (name.size() > 5 && name.compare(name.size() - 5, 5, ".sock") == 0)
          unlink((std::string(idroid::path::shm_dir()) + "/" + name).c_str());
      }
      closedir(dir);
    }
  }

  // 1. socket() creates AF_UNIX sockets; bad protocol/type and a foreign
  // domain still fail with the Darwin errnos.
  trap::Sys s = net(B_socket, 1, SOCK_DGRAM, 0);
  CHECK(s.err == 0, "socket AF_UNIX/DGRAM should succeed, got err %d", s.err);
  CHECK(static_cast<int>(s.v0) >= 0, "socket AF_UNIX/DGRAM should return an fd, got %lld",
        (long long)s.v0);
  int dgram = static_cast<int>(s.v0);
  s = net(B_socket, 1, SOCK_STREAM, 0);
  CHECK(s.err == 0, "socket AF_UNIX/STREAM should succeed, got err %d", s.err);
  int stream = static_cast<int>(s.v0);
  s = net(B_socket, 1, SOCK_DGRAM, 1);
  CHECK(s.err == d::EPROTONOSUPPORT_, "socket AF_UNIX with protocol 1 should be EPROTONOSUPPORT, got %d",
        s.err);
  s = net(B_socket, 1, 99, 0);
  CHECK(s.err == d::EPROTONOSUPPORT_, "socket AF_UNIX with type 99 should be EPROTONOSUPPORT, got %d",
        s.err);
  s = net(B_socket, 31, SOCK_DGRAM, 0);
  CHECK(s.err == d::EAFNOSUPPORT_, "socket AF_BLUETOOTH should still be EAFNOSUPPORT, got %d",
        s.err);

  // 2. Datagram flow: bind, connect, sendto/recvfrom, getsockname/getpeername.
  uint32_t syslog_len = 0;
  uint64_t syslog_addr = darwin_un("/var/run/syslog", &syslog_len);
  s = net(B_bind, dgram, syslog_addr, syslog_len);
  CHECK(s.err == 0, "bind /var/run/syslog should succeed, got err %d", s.err);
  // The socket file lives on the host under the shared directory, not in
  // the guest fs: one unix-*.sock file, named by the hash of the resolved
  // guest path.
  {
    DIR* dir = opendir(idroid::path::shm_dir());
    CHECK(dir != nullptr, "shm dir should exist after bind");
    int socks = 0;
    if (dir) {
      for (dirent* e = readdir(dir); e; e = readdir(dir)) {
        std::string name = e->d_name;
        if (name.size() > 5 && name.compare(name.size() - 5, 5, ".sock") == 0) ++socks;
      }
      closedir(dir);
    }
    CHECK(socks == 1, "one host socket file should exist after bind, got %d", socks);
  }
  s = net(B_socket, 1, SOCK_DGRAM, 0);
  CHECK(s.err == 0, "second socket should succeed, got err %d", s.err);
  int peer = static_cast<int>(s.v0);
  s = net(B_connect, peer, syslog_addr, syslog_len);
  CHECK(s.err == 0, "connect /var/run/syslog should succeed, got err %d", s.err);
  uint64_t snd = guest_test::alloc(64);
  guest_test::put(snd, "hello", 5);
  s = net(B_sendto, peer, snd, 5, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 5, "sendto should send 5 bytes, got err %d v0 %llu", s.err,
        (unsigned long long)s.v0);
  uint64_t rcv = guest_test::alloc(64);
  s = net(B_recvfrom, dgram, rcv, 64, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 5, "recvfrom should receive 5 bytes, got err %d v0 %llu", s.err,
        (unsigned long long)s.v0);
  char got[6] = {};
  guest_test::get(got, rcv, 5);
  CHECK(memcmp(got, "hello", 5) == 0, "recvfrom should deliver 'hello', got '%.5s'", got);
  // The same datagram with an explicit destination address.
  guest_test::put(snd, "world", 5);
  s = net(B_sendto, peer, snd, 5, 0, syslog_addr, syslog_len);
  CHECK(s.err == 0 && s.v0 == 5, "sendto with a destination should send 5 bytes, got err %d v0 %llu",
        s.err, (unsigned long long)s.v0);
  s = net(B_recvfrom, dgram, rcv, 64, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 5, "recvfrom should receive 5 bytes, got err %d v0 %llu", s.err,
        (unsigned long long)s.v0);
  guest_test::get(got, rcv, 5);
  CHECK(memcmp(got, "world", 5) == 0, "recvfrom should deliver 'world', got '%.5s'", got);
  // getsockname answers the RESOLVED guest path (/var -> private/var).
  AddrBuf ab = addr_buf();
  s = net(B_getsockname, dgram, ab.addr, ab.len);
  CHECK(s.err == 0, "getsockname should succeed, got err %d", s.err);
  UnAddr u = read_un(ab.addr, ab.len);
  CHECK(u.family == 1, "getsockname family should be AF_UNIX, got %u", u.family);
  CHECK(std::string(u.path) == "/private/var/run/syslog",
        "getsockname should answer the resolved path, got '%s'", u.path);
  // getpeername on the connected peer answers the same path.
  ab = addr_buf();
  s = net(B_getpeername, peer, ab.addr, ab.len);
  CHECK(s.err == 0, "getpeername should succeed, got err %d", s.err);
  u = read_un(ab.addr, ab.len);
  CHECK(u.family == 1, "getpeername family should be AF_UNIX, got %u", u.family);
  CHECK(std::string(u.path) == "/private/var/run/syslog",
        "getpeername should answer the bound path, got '%s'", u.path);

  // 3. A bind under a missing directory is ENOENT, not a socket.
  s = net(B_socket, 1, SOCK_DGRAM, 0);
  CHECK(s.err == 0, "socket for the ENOENT bind should succeed, got err %d", s.err);
  int bad = static_cast<int>(s.v0);
  uint32_t bad_len = 0;
  uint64_t bad_addr = darwin_un("/nonexistent-dir/x", &bad_len);
  s = net(B_bind, bad, bad_addr, bad_len);
  CHECK(s.err == d::ENOENT_, "bind under a missing directory should be ENOENT, got %d", s.err);

  // 4. Stream flow: bind, listen, connect, accept, send/recv both ways.
  uint32_t stream_len = 0;
  uint64_t stream_addr = darwin_un("/var/run/stream1", &stream_len);
  s = net(B_bind, stream, stream_addr, stream_len);
  CHECK(s.err == 0, "stream bind should succeed, got err %d", s.err);
  s = net(B_listen, stream, 1);
  CHECK(s.err == 0, "listen should succeed, got err %d", s.err);
  s = net(B_socket, 1, SOCK_STREAM, 0);
  CHECK(s.err == 0, "stream client socket should succeed, got err %d", s.err);
  int client = static_cast<int>(s.v0);
  s = net(B_connect, client, stream_addr, stream_len);
  CHECK(s.err == 0, "stream connect should succeed, got err %d", s.err);
  ab = addr_buf();
  s = net(B_accept, stream, ab.addr, ab.len);
  CHECK(s.err == 0, "accept should succeed, got err %d", s.err);
  CHECK(static_cast<int>(s.v0) >= 0, "accept should return a fd, got %lld", (long long)s.v0);
  int conn = static_cast<int>(s.v0);
  u = read_un(ab.addr, ab.len);
  CHECK(u.family == 1, "accept peer family should be AF_UNIX, got %u", u.family);
  guest_test::put(snd, "ping", 4);
  s = net(B_sendto, client, snd, 4, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 4, "stream sendto should send 4 bytes, got err %d v0 %llu", s.err,
        (unsigned long long)s.v0);
  s = net(B_recvfrom, conn, rcv, 64, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 4, "stream recvfrom should receive 4 bytes, got err %d v0 %llu",
        s.err, (unsigned long long)s.v0);
  guest_test::get(got, rcv, 4);
  CHECK(memcmp(got, "ping", 4) == 0, "stream recvfrom should deliver 'ping', got '%.4s'", got);
  guest_test::put(snd, "pong", 4);
  s = net(B_sendto, conn, snd, 4, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 4, "stream reply should send 4 bytes, got err %d v0 %llu", s.err,
        (unsigned long long)s.v0);
  s = net(B_recvfrom, client, rcv, 64, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 4, "stream client recvfrom should receive 4 bytes, got err %d v0 %llu",
        s.err, (unsigned long long)s.v0);
  guest_test::get(got, rcv, 4);
  CHECK(memcmp(got, "pong", 4) == 0, "stream client should receive 'pong', got '%.4s'", got);

  // 5. socketpair on domain 1 still works (it did before the V5 fix).
  uint64_t pair_buf = guest_test::alloc(8);
  s = net(B_socketpair, 1, SOCK_DGRAM, 0, pair_buf);
  CHECK(s.err == 0, "socketpair AF_UNIX should succeed, got err %d", s.err);
  int pairfds[2] = {};
  guest_test::get(pairfds, pair_buf, sizeof pairfds);
  CHECK(pairfds[0] >= 0 && pairfds[1] >= 0, "socketpair should return two fds, got %d/%d",
        pairfds[0], pairfds[1]);
  guest_test::put(snd, "pair", 4);
  s = net(B_sendto, pairfds[0], snd, 4, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 4, "socketpair sendto should send 4 bytes, got err %d v0 %llu",
        s.err, (unsigned long long)s.v0);
  s = net(B_recvfrom, pairfds[1], rcv, 64, 0, 0, 0);
  CHECK(s.err == 0 && s.v0 == 4, "socketpair recvfrom should receive 4 bytes, got err %d v0 %llu",
        s.err, (unsigned long long)s.v0);
  guest_test::get(got, rcv, 4);
  CHECK(memcmp(got, "pair", 4) == 0, "socketpair should deliver 'pair', got '%.4s'", got);

  // 6. The launchd logger socket (pf3.8 regression): after binding an
  // AF_UNIX socket at a guest path, chmod(path, 0666) and unlink(path)
  // act on the socket file that lives on the host, not the guest fs.
  // Before this fix both failed with ENOENT and launchd aborted on the
  // trap (chmod 0666, then unlink on failure, both failing).
  uint64_t syslog_path = guest_str("/var/run/syslog");
  s = fs(B_chmod, syslog_path, 0666);
  CHECK(s.err == 0, "chmod 0666 on a bound Unix socket should succeed, got err %d", s.err);
  // The mode actually changed on the host socket file.
  char syslog_host[path::kMax] = {};
  CHECK(trap::unix_socket_host_path("/var/run/syslog", syslog_host),
        "unix_socket_host_path should find the bound socket");
  {
    struct stat st;
    CHECK(stat(syslog_host, &st) == 0 && S_ISSOCK(st.st_mode),
          "the host socket file should exist and be a socket");
    CHECK((st.st_mode & 0777) == 0666, "the host socket mode should be 0666, got %#o",
          st.st_mode & 0777);
  }
  // fchmodat and chmod_extended take the same redirect.
  s = fs(B_fchmodat, static_cast<uint64_t>(d::AT_FDCWD_), syslog_path, 0600);
  CHECK(s.err == 0, "fchmodat 0600 on a bound Unix socket should succeed, got err %d", s.err);
  s = fs(B_chmod_extended, syslog_path, 0xffffffffu, 0xffffffffu, 0666, 0);
  CHECK(s.err == 0, "chmod_extended 0666 on a bound Unix socket should succeed, got err %d",
        s.err);
  // unlink removes the host socket file (the bound fd stays valid).
  s = fs(B_unlink, syslog_path);
  CHECK(s.err == 0, "unlink of a bound Unix socket should succeed, got err %d", s.err);
  {
    struct stat st;
    CHECK(stat(syslog_host, &st) != 0 && errno == ENOENT,
          "the host socket file should be gone after unlink");
    CHECK(!trap::unix_socket_host_path("/var/run/syslog", syslog_host),
          "unix_socket_host_path should not find the socket after unlink");
  }
  // A second unlink is ENOENT (the path is gone now), and chmod on a path
  // with no socket bound is still ENOENT (no redirect without a socket).
  s = fs(B_unlink, syslog_path);
  CHECK(s.err == d::ENOENT_, "second unlink of a socket path should be ENOENT, got %d", s.err);
  uint64_t never_path = guest_str("/var/run/never-bound");
  s = fs(B_chmod, never_path, 0666);
  CHECK(s.err == d::ENOENT_, "chmod on a path with no socket should be ENOENT, got %d", s.err);

  std::printf("nettest: %d checks, %d failures\n", checks, failures);
  return failures ? 1 : 0;
}
