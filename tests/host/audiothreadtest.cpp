// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the audio link thread (kernel/hostlink.cpp, audio_open):
// the speaker thread must survive on a small stack and deliver the
// format + samples to a client. Regression test for the audiomxd boot
// loop: audio_main used to hold its 1 MiB ring buffer on the stack, which
// overflowed the ~992 KiB default pthread stack on bionic and killed
// audiomxd with a silent host SIGSEGV on every boot (no crash lines: the
// faulting host thread has no ikernel altstack, so the handler never got
// to log). The ring lives on the heap now and the audio thread runs on an
// explicit 256 KiB stack, so a reintroduction of a big stack object
// crashes this test instead of the phone.
//
// The exercise runs in a forked child: if the audio thread overflows its
// stack the child dies by signal and the parent reports the failure,
// instead of taking the test runner down with it. Runs on the build
// machine with the system compiler; the aarch64 path is proven by the
// ikernel build (scripts/build.sh). Links the real hostlink.cpp, log.cpp,
// path.cpp and darwin.cpp; create_host_thread is stubbed (plain
// pthread_create: there are no guest threads here).
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../../kernel/hostlink.h"

namespace idroid {
// Stub for signals.cpp's create_host_thread (see panelshmtest.cpp).
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}
}  // namespace idroid

namespace {
int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    std::printf("FAIL: %s\n", what);
  }
}

bool write_all(int fd, const void* p, size_t n) {
  const uint8_t* b = static_cast<const uint8_t*>(p);
  while (n) {
    ssize_t w = write(fd, b, n);
    if (w < 0 && errno == EINTR) continue;
    if (w <= 0) return false;
    b += w;
    n -= static_cast<size_t>(w);
  }
  return true;
}

// Reads exactly n bytes within timeout_ms, or fails.
bool read_exact_timeout(int fd, void* p, size_t n, int timeout_ms) {
  uint8_t* b = static_cast<uint8_t*>(p);
  while (n) {
    pollfd pfd{fd, POLLIN, 0};
    if (poll(&pfd, 1, timeout_ms) <= 0) return false;
    ssize_t r = recv(fd, b, n, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return false;
    b += r;
    n -= static_cast<size_t>(r);
  }
  return true;
}

// A free loopback TCP port; the audio link listens on g_port + 1.
int free_port() {
  int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return -1;
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = 0;
  if (bind(s, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
    close(s);
    return -1;
  }
  socklen_t len = sizeof sa;
  if (getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len) != 0) {
    close(s);
    return -1;
  }
  int port = ntohs(sa.sin_port);
  close(s);
  return port;
}

// The exercise, in the child: open the speaker, send the format, connect
// a client, and check the format + samples arrive intact.
int run_child(int port) {
  idroid::hostlink::g_port = port - 1;  // audio_main listens on g_port + 1
  int fd = idroid::hostlink::audio_open(false);
  if (fd < 0) {
    std::printf("child: audio_open failed, errno %d\n", errno);
    return 1;
  }
  uint32_t format[4] = {0x55414449, 44100, 2, 16};  // 'IDAU', 44.1 kHz, stereo, 16-bit
  if (!write_all(fd, format, sizeof format)) {
    std::printf("child: cannot write the format record\n");
    return 1;
  }
  // Give audio_main time to read the format and start listening.
  usleep(200 * 1000);

  int client = socket(AF_INET, SOCK_STREAM, 0);
  if (client < 0) {
    std::printf("child: cannot create the client socket\n");
    return 1;
  }
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sa.sin_port = htons(static_cast<uint16_t>(port));
  if (connect(client, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
    std::printf("child: cannot connect to the audio link (port %d), errno %d\n", port, errno);
    return 1;
  }
  uint32_t got_format[4] = {};
  if (!read_exact_timeout(client, got_format, sizeof got_format, 5000) ||
      std::memcmp(got_format, format, sizeof format) != 0) {
    std::printf("child: the format record did not arrive intact\n");
    return 1;
  }
  // 3 records of 4 KiB: 12 KiB, under may_lag (200 ms = ~35 KiB at this
  // format), so none of them may be dropped.
  uint8_t pcm[4096];
  for (int i = 0; i < 4096; ++i) pcm[i] = static_cast<uint8_t>(i * 7 + 3);
  uint8_t got[3 * 4096];
  for (int k = 0; k < 3; ++k)
    if (!write_all(fd, pcm, sizeof pcm)) {
      std::printf("child: cannot write PCM record %d\n", k);
      return 1;
    }
  if (!read_exact_timeout(client, got, sizeof got, 5000) ||
      std::memcmp(got, pcm, sizeof pcm) != 0 || std::memcmp(got + 4096, pcm, sizeof pcm) != 0 ||
      std::memcmp(got + 8192, pcm, sizeof pcm) != 0) {
    std::printf("child: the PCM records did not arrive intact\n");
    return 1;
  }
  close(client);
  close(fd);  // audio_main's loop ends when the device closes
  usleep(100 * 1000);
  return 0;
}
}  // namespace

int main() {
  int port = free_port();
  check(port > 1024, "cannot find a free loopback port");
  if (failures) {
    std::printf("audiothreadtest: %d FAILURES\n", failures);
    return 1;
  }
  pid_t pid = fork();
  if (pid < 0) {
    std::printf("audiothreadtest: fork failed\n");
    return 1;
  }
  if (pid == 0) _exit(run_child(port));
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) {
    std::printf("audiothreadtest: waitpid failed\n");
    return 1;
  }
  if (WIFSIGNALED(status)) {
    std::printf("FAIL: the audio exercise died by signal %d (the 1 MiB stack ring bug)\n",
                WTERMSIG(status));
    ++failures;
  } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    std::printf("FAIL: the audio exercise exited with status %d\n",
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    ++failures;
  }
  if (failures) {
    std::printf("audiothreadtest: %d FAILURES\n", failures);
    return 1;
  }
  std::printf("audiothreadtest: all ok\n");
  return 0;
}
