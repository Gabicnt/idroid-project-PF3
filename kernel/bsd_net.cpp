// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin Internet sockets and Network.framework's network path queries.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "bsd_net.h"
#include "darwin.h"
#include "gen/trap_names.inc"
#include "guestmem.h"
#include "kevent.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
#include "trap.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::trap {
namespace {
using namespace idroid::gen;
namespace d = idroid::darwin;

// A guest address as a pointer, only to hand to a host syscall (sendto,
// recvfrom, getsockopt, ...): the host kernel's copy_from/to_user turns a
// bad guest page into EFAULT instead of faulting this process. Never
// dereference it here — guest memory the ikernel itself touches goes through
// guestmem::copyin/copyout (#17).
template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

constexpr uint32_t kInterfaceIndex = 4;
constexpr int kIpOutIf = 0x25e0;

// Tracks inert PF_SYSTEM control socketpairs so blocking sends cannot hang if their
// unread peer buffer fills.
constexpr int kInertBits = 1024;
std::atomic<uint64_t> g_inert_ctl[kInertBits / 64];

void set_inert_ctl(int fd, bool v) {
  if (fd < 0 || fd >= kInertBits) return;
  uint64_t bit = 1ull << (fd & 63);
  if (v) g_inert_ctl[fd >> 6].fetch_or(bit, std::memory_order_relaxed);
  else g_inert_ctl[fd >> 6].fetch_and(~bit, std::memory_order_relaxed);
}

bool is_inert_ctl(int fd) {
  return fd >= 0 && fd < kInertBits &&
         (g_inert_ctl[fd >> 6].load(std::memory_order_relaxed) & (1ull << (fd & 63))) != 0;
}

// AF_UNIX (V5): the guest's Unix sockets live on the host under the boot's
// shared directory (path::shm_dir(), emptied at boot, where the guest
// cannot list or clean them — same reason as the shm files), one file per
// guest path, named by a hash of the resolved guest path. The socket file
// itself never enters the guest fs: the guest root persists across boots,
// so a stale socket file there would make the next boot's bind fail with
// EADDRINUSE; the guest only ever sees the path it asked for. The name is
// a hash, so the host path stays short (a Linux sun_path is 108 bytes)
// whatever the guest root is. A per-process table maps the host name back
// to the guest path for getsockname/getpeername; a peer bound by another
// process is not in this table, and then the address comes back with the
// family but an empty path. Socket files are not unlinked on close: the
// fd may be dup'd or forked, and the boot empties the directory anyway;
// bind unlinks a stale name first.
uint64_t unix_hash(const std::string& s) {
  uint64_t h = 1469598103934665603ull;  // FNV-1a 64
  for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; }
  return h;
}

std::unordered_map<std::string, std::string> g_unix_paths;  // host path -> guest path

// Translates a guest Unix socket path to its host path (and the resolved
// guest path, for the reverse map). Returns 0 or a Darwin errno.
int unix_host_path(const char* guest_path, std::string* host_out, std::string* guest_out) {
  if (!path::shm_dir()[0]) return d::EINVAL_;
  char host_tmp[path::kMax], resolved[path::kMax];
  if (int e = path::resolve(guest_path, false, host_tmp, resolved)) return e;
  // The parent directory must exist in the guest, as on a real system: a
  // bind under a missing directory is ENOENT, not a socket that no peer
  // can ever find by its guest path.
  char* slash = strrchr(host_tmp, '/');
  if (slash && slash != host_tmp) {
    *slash = '\0';
    struct stat st;
    if (stat(host_tmp, &st) != 0 || !S_ISDIR(st.st_mode)) return d::ENOENT_;
  }
  char host[path::kMax];
  int n = snprintf(host, sizeof host, "%s/unix-%016llx.sock", path::shm_dir(),
                   (unsigned long long)unix_hash(resolved));
  if (n < 0 || static_cast<size_t>(n) >= sizeof host) return d::ENAMETOOLONG_;
  if (strlen(host) >= sizeof(sockaddr_un::sun_path)) return d::ENAMETOOLONG_;
  *host_out = host;
  if (guest_out) *guest_out = resolved;
  return 0;
}

bool fill_random(uint8_t* dst, size_t n) {
  uint8_t tmp[16];
  if (n > sizeof tmp) return false;
  size_t got = 0;
  while (got < n) {
    ssize_t r = getrandom(tmp + got, n - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    got += static_cast<size_t>(r);
  }
  memcpy(dst, tmp, n);
  return true;
}

// IPv4 and IPv6 have the same layout after Darwin's length and family bytes.
struct Address {
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;
  uint8_t darwin_family = 0;  // the length-prefixed family byte the guest sent
  // AF_UNIX (V5): the translated host path and the guest path it stands for.
  bool is_unix = false;
  std::string unix_host;
  std::string unix_guest;

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  int read(uint64_t addr, uint32_t size) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    uint8_t hdr[2];
    if (!guestmem::copyin(hdr, addr, 2)) return d::EFAULT_;
    darwin_family = hdr[1];
    if (hdr[1] == 1) {
      // Darwin sockaddr_un: sun_len, sun_family, sun_path[104]. The path
      // length is sun_len - 2 (or the socklen - 2 when sun_len lies).
      uint32_t path_len = hdr[0] >= 2 ? hdr[0] - 2 : 0;
      if (path_len > size - 2) path_len = size - 2;
      if (path_len > 104) path_len = 104;
      char path[105] = {};
      if (path_len && !guestmem::copyin(path, addr + 2, path_len)) return d::EFAULT_;
      if (path_len == 0 || path[0] == '\0') return d::EINVAL_;  // unnamed: no such socket here
      std::string host, guest;
      if (int e = unix_host_path(path, &host, &guest)) return e;
      auto* un = reinterpret_cast<sockaddr_un*>(&storage);
      memset(&storage, 0, sizeof storage);
      un->sun_family = AF_UNIX;
      memcpy(un->sun_path, host.data(), host.size());
      len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + host.size() + 1);
      storage.ss_family = AF_UNIX;
      is_unix = true;
      unix_host = host;
      unix_guest = guest;
      return 0;
    }
    int family = hdr[1] == 2 ? AF_INET : hdr[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    if (!guestmem::copyin(&storage, addr, len)) return d::EFAULT_;
    storage.ss_family = family;
    return 0;
  }

  // Writes the address to the guest at dst, with the length at size_addr
  // (both guest addresses). False (EFAULT) when either copy fails.
  bool write(uint64_t dst, uint64_t size_addr) {
    uint32_t size = 0;
    if (!guestmem::copyin(&size, size_addr, 4)) return false;
    if (storage.ss_family == AF_UNIX) {
      // The host path back to the guest path it was bound as (V5). A peer
      // bound by another process is not in this process's table, and then
      // the address comes back with the family but an empty path.
      std::string guest;
      const auto* un = reinterpret_cast<const sockaddr_un*>(&storage);
      auto it = g_unix_paths.find(
          std::string(un->sun_path, strnlen(un->sun_path, sizeof un->sun_path)));
      if (it != g_unix_paths.end()) guest = it->second;
      // Darwin sockaddr_un: sun_len, sun_family, sun_path[104].
      uint8_t out[106] = {};
      size_t plen = guest.size() + 1;  // including the NUL
      if (plen > 104) plen = 104;
      out[0] = static_cast<uint8_t>(2 + plen);
      out[1] = 1;
      if (plen > 1) memcpy(out + 2, guest.data(), plen - 1);
      uint32_t total = static_cast<uint32_t>(2 + plen);
      uint32_t n = std::min(size, total);
      if (n && !guestmem::copyout(dst, out, n)) return false;
      return guestmem::copyout(size_addr, total);
    }
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      uint32_t zero = 0;
      return guestmem::copyout(size_addr, zero);
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    auto* bytes = reinterpret_cast<uint8_t*>(&storage);
    bytes[0] = len;
    bytes[1] = family;
    uint32_t n = std::min(size, len);
    if (n && !guestmem::copyout(dst, bytes, n)) return false;
    return guestmem::copyout(size_addr, len);
  }
};

int message_flags(uint32_t flags) {
  return ((flags & 2) ? MSG_PEEK : 0) | ((flags & 0x40) ? MSG_WAITALL : 0) |
         ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout. No Darwin control messages pass to Linux.
Sys socket_message(int fd, uint64_t addr, int flags, bool receive) {
  struct Header {
    uint64_t name;
    uint32_t name_len;
    iovec* iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  if (!vm::range_in_guest(addr, sizeof(Header))) return Sys::fail(d::EFAULT_);
  // #17: the header and the iovec array are copied in; the buffers they
  // point at stay guest addresses handed to the host syscall, whose
  // copy_from/to_user turns a bad page into EFAULT.
  Header h;
  if (!guestmem::copyin(&h, addr, sizeof h)) return Sys::fail(d::EFAULT_);
  if (h.count < 0 || h.count > 1024) return Sys::fail(d::EINVAL_);
  std::vector<iovec> iov;
  if (h.count > 0) {
    uint64_t iov_addr = reinterpret_cast<uint64_t>(h.iov);
    if (!vm::range_in_guest(iov_addr, static_cast<uint64_t>(h.count) * sizeof(iovec)))
      return Sys::fail(d::EFAULT_);
    iov.resize(static_cast<size_t>(h.count));
    if (!guestmem::copyin(iov.data(), iov_addr, static_cast<size_t>(h.count) * sizeof(iovec)))
      return Sys::fail(d::EFAULT_);
    for (int32_t i = 0; i < h.count; ++i) {
      uint64_t base = reinterpret_cast<uint64_t>(iov[i].iov_base);
      if (iov[i].iov_len && !vm::range_in_guest(base, iov[i].iov_len))
        return Sys::fail(d::EFAULT_);
    }
  }
  msghdr msg{};
  msg.msg_iov = iov.data();
  msg.msg_iovlen = h.count;
  Address peer;
  if (h.name) {
    if (receive) {
      if (!vm::range_in_guest(h.name, std::min(h.name_len, 28u))) return Sys::fail(d::EFAULT_);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  if (!receive) {
    if (h.control_len) return Sys::fail(d::ENOTSUP_);
    int sflags = flags | MSG_NOSIGNAL | (is_inert_ctl(fd) ? MSG_DONTWAIT : 0);
    return host(sendmsg(fd, &msg, sflags));
  }
  ssize_t r = recvmsg(fd, &msg, flags);
  if (r < 0 && errno == EFAULT) {
    bool prepared = false;
    for (int32_t i = 0; i < h.count; ++i) {
      if (iov[i].iov_len &&
          memobj::prepare_write(reinterpret_cast<uint64_t>(iov[i].iov_base), iov[i].iov_len))
        prepared = true;
    }
    if (prepared) r = recvmsg(fd, &msg, flags);
  }
  if (r < 0) return Sys::fail(d::err(errno));
  if (h.name) {
    peer.len = msg.msg_namelen;
    if (!peer.write(h.name, addr + offsetof(Header, name_len))) return Sys::fail(d::EFAULT_);
    h.name_len = peer.len;
  }
  h.control_len = 0;
  h.flags = ((msg.msg_flags & MSG_OOB) ? 0x1u : 0u) |
            ((msg.msg_flags & MSG_EOR) ? 0x8u : 0u) |
            ((msg.msg_flags & MSG_TRUNC) ? 0x10u : 0u);
  if (!guestmem::copyout(addr, &h, sizeof h)) return Sys::fail(d::EFAULT_);
  return Sys::ok(r);
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(domain == 2 ? AF_INET : AF_INET6, type, protocol);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  // AF_UNIX (V5): launchd's system logger socket and the Listeners of
  // mDNSResponder/racoon are Unix sockets; without this branch they all
  // failed with EAFNOSUPPORT (47). A host AF_UNIX socket; the path
  // translation happens in Address::read at bind/connect time.
  if (domain == 1) {
    if (protocol != 0) return Sys::fail(d::EPROTONOSUPPORT_);
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET)
      return Sys::fail(d::EPROTONOSUPPORT_);
    int fd = socket(AF_UNIX, type | SOCK_CLOEXEC, 0);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  // PF_SYSTEM: configd needs an event socket even when no events arrive.
  if (domain == 32 && protocol == 1) {
    int fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd >= 0) set_inert_ctl(fd, false);
    return host(fd);
  }
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    set_inert_ctl(pair[0], true);
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d", domain, type, protocol);
  return Sys::fail(d::EAFNOSUPPORT_);
}

// Whether a connection's peer is this device itself: 127.0.0.0/8, ::1, or the former mapped
// into IPv6.
bool loopback(const sockaddr_storage& ss) {
  if (ss.ss_family == AF_INET)
    return (ntohl(reinterpret_cast<const sockaddr_in&>(ss).sin_addr.s_addr) >> 24) == 127;
  if (ss.ss_family == AF_INET6) {
    const in6_addr& a6 = reinterpret_cast<const sockaddr_in6&>(ss).sin6_addr;
    return IN6_IS_ADDR_LOOPBACK(&a6) || (IN6_IS_ADDR_V4MAPPED(&a6) && a6.s6_addr[12] == 127);
  }
  return true;  // not an Internet socket: nothing arrives from outside
}

// Listening sockets take connections from inside the device only. The firmware's launchd
// listens for lockdownd (62078) and remote pairing on every interface; on the Android device
// that would put them on its Wi-Fi. Bound to the loopback interface where the host allows it
// (unprivileged since Linux 5.7), so that nothing from outside is even queued; accept_socket
// turns away what arrives where it does not.
Sys listen_socket(int fd, int backlog) {
  int domain = 0;
  socklen_t len = sizeof domain;
  if (!getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &len) && (domain == AF_INET || domain == AF_INET6) &&
      setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, "lo", 3) != 0)
    ILOG(kMissing, "listen fd %d: not bound to the loopback interface (%s)", fd, strerror(errno));
  return host(listen(fd, backlog));
}

// (fd, sockaddr* peer, socklen_t* len)
Sys accept_socket(int fd, uint64_t dst, uint64_t len) {
  uint32_t len_in = 0;
  if (dst) {
    if (!vm::range_in_guest(len, 4)) return Sys::fail(d::EFAULT_);
    if (!guestmem::copyin(&len_in, len, 4)) return Sys::fail(d::EFAULT_);
    if (!vm::range_in_guest(dst, std::min(len_in, 28u))) return Sys::fail(d::EFAULT_);
  }
  Address peer;
  int conn = accept(fd, peer.ptr(), &peer.len);
  if (conn < 0) return Sys::fail(d::err(errno));
  // Through the loopback interface everything is the device's own, whatever address it used.
  char dev[16] = {};
  socklen_t dev_len = sizeof dev;
  bool local = !getsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, dev, &dev_len) && !strcmp(dev, "lo");
  if (!local && !loopback(peer.storage)) {
    close(conn);
    return Sys::fail(d::err(ECONNABORTED));
  }
  set_inert_ctl(conn, false);
  // Darwin's new socket has the listener's O_NONBLOCK; Linux's starts without.
  int flags = fcntl(fd, F_GETFL);
  if (flags >= 0 && (flags & O_NONBLOCK)) fcntl(conn, F_SETFL, fcntl(conn, F_GETFL) | O_NONBLOCK);
  if (dst && !peer.write(dst, len)) return Sys::fail(d::EFAULT_);
  return Sys::ok(static_cast<uint64_t>(conn));
}

Sys connect_socket(int fd, Address& dst) {
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) kevent::socket_connecting(fd);
  return result;
}

Sys socket_option(int fd, const uint64_t* a, bool get) {
  int level = a[1], opt = a[2];
  int domain;
  socklen_t domain_len = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len) < 0) {
    if (errno == EBADF) return Sys::fail(d::EBADF_);
    // Non-socket descriptors (e.g. eventfd for PF_SYSTEM): advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = 0;
      if (!guestmem::copyin(&n, a[4], 4)) return Sys::fail(d::EFAULT_);
      n = std::min(n, 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n && !guestmem::guest_zero(a[3], n)) return Sys::fail(d::EFAULT_);
    }
    return Sys::ok();
  }
  if (domain != AF_INET && domain != AF_INET6) {
    // Local socket pairs and inert control sockets have advisory options.
    if (get && a[3] && a[4]) {
      if (!vm::range_in_guest(a[4], sizeof(uint32_t))) return Sys::fail(d::EFAULT_);
      uint32_t n = 0;
      if (!guestmem::copyin(&n, a[4], 4)) return Sys::fail(d::EFAULT_);
      n = std::min(n, 4096u);
      if (n && !vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
      if (n && !guestmem::guest_zero(a[3], n)) return Sys::fail(d::EFAULT_);
    }
    return Sys::ok();
  }
  const bool out_if = get && level == IPPROTO_IP && opt == kIpOutIf;
  bool nosigpipe = false;
  bool is_timeval = false;
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1005: opt = SO_SNDTIMEO; is_timeval = true; break;
      case 0x1006: opt = SO_RCVTIMEO; is_timeval = true; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1022:
        if (!get) return Sys::ok();  // send uses MSG_NOSIGNAL
        nosigpipe = true;
        break;
      default: return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP && opt == 3) {
    opt = IP_TOS;
  } else if (level == IPPROTO_TCP && opt == 1) {
    opt = TCP_NODELAY;
  } else if (level == IPPROTO_IPV6 && opt == 27) {
    opt = IPV6_V6ONLY;
  } else if (!out_if) {
    return Sys::fail(d::ENOPROTOOPT_);
  }
  // Darwin arm64 struct timeval has 32-bit tv_usec + 4-byte padding; Linux uses 64-bit tv_usec.
  struct DarwinTimeval { int64_t sec; int32_t usec; int32_t pad; };
  static_assert(sizeof(DarwinTimeval) == 16);
  if (is_timeval) {
    if (!get) {
      if (a[4] != sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
      DarwinTimeval dtv;
      if (!guestmem::copyin(&dtv, a[3], sizeof dtv)) return Sys::fail(d::EFAULT_);
      timeval ltv{dtv.sec, dtv.usec};
      return host(setsockopt(fd, level, opt, &ltv, sizeof ltv));
    }
    if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
    socklen_t len_v = 0;
    if (!guestmem::copyin(&len_v, a[4], sizeof len_v)) return Sys::fail(d::EFAULT_);
    if (len_v < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
    if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
    timeval ltv{};
    socklen_t llen = sizeof ltv;
    if (getsockopt(fd, level, opt, &ltv, &llen) < 0) return Sys::fail(d::err(errno));
    DarwinTimeval dtv{ltv.tv_sec, static_cast<int32_t>(ltv.tv_usec), 0};
    if (!guestmem::copyout(a[3], &dtv, sizeof dtv)) return Sys::fail(d::EFAULT_);
    len_v = sizeof dtv;
    if (!guestmem::copyout(a[4], len_v)) return Sys::fail(d::EFAULT_);
    return Sys::ok();
  }
  if (!get) {
    if (a[4] && !vm::range_in_guest(a[3], a[4])) return Sys::fail(d::EFAULT_);
    return host(setsockopt(fd, level, opt, gp<void>(a[3]), a[4]));
  }
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  if (out_if || nosigpipe || (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[3], sizeof(int))) return Sys::fail(d::EFAULT_);
    socklen_t len_v = 0;
    if (!guestmem::copyin(&len_v, a[4], sizeof len_v)) return Sys::fail(d::EFAULT_);
    if (len_v < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    len_v = sizeof value;
    if (nosigpipe) {
      value = 1;
    } else if (out_if) {
      // Network.framework associates a connected socket with its NECP path.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) value = kInterfaceIndex;
      else if (errno != ENOTCONN) return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, &len_v) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    if (!guestmem::copyout(a[3], value)) return Sys::fail(d::EFAULT_);
    if (!guestmem::copyout(a[4], len_v)) return Sys::fail(d::EFAULT_);
    return Sys::ok();
  }
  if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
  socklen_t len_v = 0;
  if (!guestmem::copyin(&len_v, a[4], sizeof len_v)) return Sys::fail(d::EFAULT_);
  if (len_v && !vm::range_in_guest(a[3], len_v)) return Sys::fail(d::EFAULT_);
  return host(getsockopt(fd, level, opt, gp<void>(a[3]), gp<socklen_t>(a[4])));
}

// A UDP connect selects a route without sending any packets.
bool ipv4_route() {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(80);
  dst.sin_addr.s_addr = htonl(0xc0000201);
  bool ok = connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) == 0;
  close(fd);
  return ok;
}

Sys necp_action(const uint64_t* a) {
  if (fcntl(static_cast<int>(a[0]), F_GETFD) < 0) return Sys::fail(d::EBADF_);
  size_t size = a[5];
  if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
  if (size && !vm::range_in_guest(a[4], size)) return Sys::fail(d::EFAULT_);
  if (a[1] == 9) {  // COPY_INTERFACE
    struct Interface {
      char name[16];
      uint32_t index, generation, type, delegate, flags, mtu;
    };
    if (a[3] != 4 || size < sizeof(Interface)) return Sys::fail(d::EINVAL_);
    uint32_t req_index = 0;
    if (!guestmem::copyin(&req_index, a[2], sizeof req_index)) return Sys::fail(d::EFAULT_);
    Interface iface{};
    if (req_index == kInterfaceIndex) iface = {"en0", kInterfaceIndex, 1, 3, 0, 0x1400, 1500};
    else if (req_index == 1) iface = {"lo0", 1, 1, 1, 0, 0, 16384};
    else return Sys::fail(d::ENOENT_);
    if (!guestmem::guest_zero(a[4], size)) return Sys::fail(d::EFAULT_);
    if (!guestmem::copyout(a[4], &iface, sizeof iface)) return Sys::fail(d::EFAULT_);
    return Sys::ok();
  }
  if (a[3] != 16) return Sys::fail(d::EINVAL_);
  switch (a[1]) {
    case 1: {  // ADD
      uint8_t rnd[16];
      if (!fill_random(rnd, 16)) return Sys::fail(d::EIO_);
      rnd[9] &= ~1;
      if (!guestmem::copyout(a[2], rnd, sizeof rnd)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    case 2: case 18: return Sys::ok();
    case 4: case 16: case 26: {
      static constexpr uint8_t empty[16]{};
      uint8_t id[16] = {};
      if (!guestmem::copyin(id, a[2], sizeof id)) return Sys::fail(d::EFAULT_);
      if (!memcmp(id, empty, 16)) return Sys::fail(d::ENOENT_);
      // NECP results use packed TLVs with a one-byte type and a native 32-bit length.
      struct __attribute__((packed)) Field { uint8_t type; uint32_t length, value; };
      bool up = ipv4_route();
      Field result[] = {{7, 4, up ? 0x24u : 0u}, {2, 4, 1}, {5, 4, kInterfaceIndex}, {10, 4, 1500}};
      if (size < sizeof result) return Sys::fail(d::ERANGE_);
      if (!guestmem::copyout(a[4], result, sizeof result)) return Sys::fail(d::EFAULT_);
      return Sys::ok(sizeof result);
    }
    case 17: {  // ADD_FLOW
      if (size < 36) return Sys::fail(d::EINVAL_);
      uint8_t flow[16];
      if (!fill_random(flow, 16)) return Sys::fail(d::EIO_);
      flow[9] |= 1;
      if (!guestmem::copyout(a[4] + 16, flow, sizeof flow)) return Sys::fail(d::EFAULT_);
      return Sys::ok();
    }
    default: return Sys::fail(d::ENOTSUP_);
  }
}
}  // namespace

void net_fd_closed(int fd) { set_inert_ctl(fd, false); }

// The static NDK resolver cannot query this phone's DNS. Use Android's resolver
// socket for AF_INET / SOCK_STREAM results, with the app's default network.
Sys resolve4(const uint64_t* a) {
  if (!a[5] || a[5] > 254) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  char name[255];
  if (!guestmem::copyin(name, a[4], a[5])) return Sys::fail(d::EFAULT_);
  for (size_t i = 0; i < a[5]; ++i)
    if (static_cast<unsigned char>(name[i]) <= ' ') return Sys::fail(d::EINVAL_);
  size_t cap = 0;
  if (!guestmem::copyin(&cap, a[3], sizeof cap)) return Sys::fail(d::EFAULT_);
  size_t len = 0;
  if (!guestmem::copyout(a[3], len)) return Sys::fail(d::EFAULT_);
  if (!cap) return Sys::ok();
  if (!vm::range_in_guest(a[2], cap)) return Sys::fail(d::EFAULT_);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::err(errno));
  timeval tv{5, 0};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_un server{AF_UNIX, "/dev/socket/dnsproxyd"};
  char query[320];
  int n = snprintf(query, sizeof query, "getaddrinfo %.*s ^ 0 2 1 6 0", int(a[5]), name) + 1;
  char status[4];
  if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0 &&
      send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
      !memcmp(status, "222", 4)) {
    // Presence, flags, family, type, protocol and address length are big-endian.
    // The sockaddr itself is native. No canonical name was requested.
    uint32_t present;
    struct Result { uint32_t header[5]; sockaddr_in addr; uint32_t canon_len; } result;
    static_assert(sizeof(Result) == 40);
    while (len + 4 <= cap && recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present &&
           recv(fd, &result, sizeof result, MSG_WAITALL) == sizeof result &&
           ntohl(result.header[4]) == sizeof(sockaddr_in) &&
           result.addr.sin_family == AF_INET && !result.canon_len) {
      if (!guestmem::copyout(a[2] + len, &result.addr.sin_addr, 4)) {
        close(fd);
        return Sys::fail(d::EFAULT_);
      }
      len += 4;
    }
  }
  close(fd);
  if (!guestmem::copyout(a[3], len)) return Sys::fail(d::EFAULT_);
  return Sys::ok();
}

// A guest path that names a Unix socket bound by this boot (V5) has no file
// in the guest fs: the socket file lives on the host under the boot's shared
// directory, named by the hash of the resolved guest path. Path operations
// on it (chmod, unlink) must act on the host file, or they fail with ENOENT
// even though the socket is bound — launchd asserts on exactly that when it
// sets up its system logger socket (chmod 0666, then unlink on failure).
// True (and host_out, a path::kMax buffer, filled) only when the host socket
// file exists and is a socket; otherwise the caller keeps the guest-fs path.
bool unix_socket_host_path(const char* guest_path, char* host_out) {
  std::string host;
  if (unix_host_path(guest_path, &host, nullptr) != 0) return false;
  struct stat st;
  if (stat(host.c_str(), &st) != 0 || !S_ISSOCK(st.st_mode)) return false;
  if (host.size() >= path::kMax) return false;
  strcpy(host_out, host.c_str());
  return true;
}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      if (!vm::range_in_guest(a[3], sizeof(int[2]))) { *out = Sys::fail(d::EFAULT_); return true; }
      int pair[2];
      int domain = a[0] == 1 ? AF_UNIX : int(a[0]);
      *out = host(socketpair(domain, a[1], a[2], pair));
      if (!out->err) {
        set_inert_ctl(pair[0], false);
        set_inert_ctl(pair[1], false);
        if (!guestmem::copyout(a[3], pair, sizeof pair)) {
          close(pair[0]);
          close(pair[1]);
          *out = Sys::fail(d::EFAULT_);
        }
      }
      return true;
    }
    case B_connectx: {
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      if (!vm::range_in_guest(a[1], sizeof(Endpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[6] && !vm::range_in_guest(a[6], sizeof(size_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      if (a[7] && !vm::range_in_guest(a[7], sizeof(uint32_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      Endpoints ep;
      if (!guestmem::copyin(&ep, a[1], sizeof ep)) { *out = Sys::fail(d::EFAULT_); return true; }
      if ((ep.srcif && ep.srcif != kInterfaceIndex) || a[5]) { *out = Sys::fail(d::ENOTSUP_); return true; }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // WebKit retries QUIC path migration indefinitely without NECP flow
      // registrations. Let its TCP candidate win before it starts migrating.
      if (!e && dst.storage.ss_family == AF_INET &&
          reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port == htons(443) &&
          std::string_view(g_exe_path).ends_with("/com.apple.WebKit.Networking")) {
        int type;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len);
        if (!e && bind(fd, src.ptr(), src.len) < 0) e = d::err(errno);
      }
      *out = e ? Sys::fail(e) : connect_socket(fd, dst);
      if (!out->err || out->err == d::EINPROGRESS_) {
        bool ok = true;
        if (a[6]) ok = guestmem::copyout(a[6], size_t{0}) && ok;
        if (a[7]) ok = guestmem::copyout(a[7], uint32_t{1}) && ok;
        if (!ok) *out = Sys::fail(d::EFAULT_);
      }
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      Address addr;
      int e = addr.read(a[1], a[2]);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && addr.darwin_family == 32)
        *out = Sys::ok();  // PF_SYSTEM control socket
      else if (e) *out = Sys::fail(e);
      else if (addr.is_unix && n == B_bind) {
        // The shared directory may not exist yet (nothing bound a Unix
        // socket in this boot); create it best-effort, then unlink a stale
        // name from an earlier bind in this boot so a re-bind succeeds.
        mkdir(path::shm_dir(), 0777);
        ::unlink(addr.unix_host.c_str());
        *out = host(bind(fd, addr.ptr(), addr.len));
        if (!out->err) g_unix_paths[addr.unix_host] = addr.unix_guest;
      } else if (addr.is_unix) {
        *out = connect_socket(fd, addr);
        // The peer's bound path is now known to this process too, so its
        // getpeername can answer the guest path (see Address::write).
        if (!out->err) g_unix_paths[addr.unix_host] = addr.unix_guest;
      }
      else *out = n == B_bind ? host(bind(fd, addr.ptr(), addr.len)) : connect_socket(fd, addr);
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      uint32_t len_in = 0;
      if ((!recv || dst)) {
        if (!vm::range_in_guest(len, 4)) { *out = Sys::fail(d::EFAULT_); return true; }
        if (!guestmem::copyin(&len_in, len, 4)) { *out = Sys::fail(d::EFAULT_); return true; }
        if (!vm::range_in_guest(dst, std::min(len_in, 28u))) { *out = Sys::fail(d::EFAULT_); return true; }
      }
      Address addr;
      ssize_t r;
      if (recv) {
        auto receive = [&] {
          return recvfrom(fd, gp<void>(a[1]), a[2], message_flags(a[3]),
                          dst ? addr.ptr() : nullptr, dst ? &addr.len : nullptr);
        };
        r = receive();
        if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2])) r = receive();
      } else {
        r = n == B_getpeername ? getpeername(fd, addr.ptr(), &addr.len)
                              : getsockname(fd, addr.ptr(), &addr.len);
      }
      if (r >= 0 && dst && !addr.write(dst, len)) { *out = Sys::fail(d::EFAULT_); return true; }
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      int sflags = MSG_NOSIGNAL | message_flags(a[3]) | (is_inert_ctl(fd) ? MSG_DONTWAIT : 0);
      *out = e ? Sys::fail(e) : host(sendto(fd, gp<void>(a[1]), a[2], sflags,
                                            a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0));
      return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel:
      *out = socket_message(fd, a[1], message_flags(a[2]), n == B_recvmsg || n == B_recvmsg_nocancel);
      return true;
    case B_listen: *out = listen_socket(fd, static_cast<int>(a[1])); return true;
    case B_accept: case B_accept_nocancel: *out = accept_socket(fd, a[1], a[2]); return true;
    case B_shutdown: *out = host(shutdown(fd, a[1])); return true;
    case B_getsockopt: case B_setsockopt:
      *out = socket_option(fd, a, n == B_getsockopt);
      return true;
    case B_necp_open: *out = host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)); return true;
    case B_necp_client_action: *out = necp_action(a); return true;
    default: return false;
  }
}
}  // namespace idroid::trap
