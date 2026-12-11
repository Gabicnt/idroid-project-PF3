// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the /dev/fsevents deaf stub (kernel/hostlink.cpp): open
// returns a valid descriptor, the clone hands back a second descriptor
// that never delivers an event (a read on it blocks), non-fsevents fds
// are refused, and close/dup keep the registry honest. Runs on the build
// machine with the system compiler; the aarch64 path is proven by the
// ikernel build (scripts/build.sh). Links the real hostlink.cpp, log.cpp,
// path.cpp and darwin.cpp; create_host_thread is stubbed (plain
// pthread_create: the fsevents stub spawns no thread).
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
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

// True when fd becomes readable within ms (a deaf fsevents fd never does).
bool readable_within(int fd, int ms) {
  pollfd pfd{fd, POLLIN, 0};
  int r = poll(&pfd, 1, ms);
  return r > 0 && (pfd.revents & POLLIN);
}
}  // namespace

int main() {
  using idroid::hostlink::fsevents_clone_fd;
  using idroid::hostlink::fsevents_closed;
  using idroid::hostlink::fsevents_is_fd;
  using idroid::hostlink::fsevents_note_dup;
  using idroid::hostlink::fsevents_open;

  // Open returns a valid descriptor, and it is recognised.
  int master = fsevents_open(false);
  check(master >= 0, "fsevents_open failed");
  check(fsevents_is_fd(master), "master fd is not recognised as an fsevents fd");

  // A deaf descriptor: nothing ever arrives on it.
  check(!readable_within(master, 100), "master fd became readable (a deaf stub must stay silent)");

  // Unrelated descriptors are not fsevents fds — including another eventfd
  // (kevent and the network code use those too).
  int nullfd = open("/dev/null", O_RDONLY);
  check(nullfd >= 0, "cannot open /dev/null for the negative test");
  check(!fsevents_is_fd(nullfd), "/dev/null recognised as an fsevents fd");
  int other = eventfd(0, EFD_CLOEXEC);
  check(other >= 0, "cannot create an eventfd for the negative test");
  check(!fsevents_is_fd(other), "an unrelated eventfd recognised as an fsevents fd");
  check(fsevents_clone_fd(nullfd) < 0 && errno == ENOTTY,
        "clone on a non-fsevents fd did not fail with ENOTTY");
  check(fsevents_clone_fd(other) < 0 && errno == ENOTTY,
        "clone on an unrelated eventfd did not fail with ENOTTY");
  close(nullfd);
  close(other);

  // The clone is a second, independent descriptor, also deaf.
  int clone = fsevents_clone_fd(master);
  check(clone >= 0, "fsevents_clone_fd failed");
  check(clone != master, "clone is the same descriptor as the master");
  check(fsevents_is_fd(clone), "clone fd is not recognised as an fsevents fd");
  check(!readable_within(clone, 100), "clone fd became readable (a deaf stub must stay silent)");

  // CLOEXEC is inherited from the master.
  int master_cloexec = fsevents_open(true);
  check(master_cloexec >= 0, "fsevents_open(cloexec) failed");
  check((fcntl(master_cloexec, F_GETFD) & FD_CLOEXEC) != 0, "cloexec master lost FD_CLOEXEC");
  int clone_cloexec = fsevents_clone_fd(master_cloexec);
  check(clone_cloexec >= 0, "clone of a cloexec master failed");
  check((fcntl(clone_cloexec, F_GETFD) & FD_CLOEXEC) != 0, "clone of a cloexec master lost FD_CLOEXEC");
  check((fcntl(master, F_GETFD) & FD_CLOEXEC) == 0, "plain master gained FD_CLOEXEC");
  check((fcntl(clone, F_GETFD) & FD_CLOEXEC) == 0, "clone of a plain master gained FD_CLOEXEC");

  // Dup keeps the new descriptor recognised; closing forgets it.
  int dupfd = dup(master);
  check(dupfd >= 0, "dup of the master failed");
  check(!fsevents_is_fd(dupfd), "dup recognised before fsevents_note_dup (registry is explicit)");
  fsevents_note_dup(master, dupfd);
  check(fsevents_is_fd(dupfd), "dup not recognised after fsevents_note_dup");
  close(dupfd);
  fsevents_closed(dupfd);
  check(!fsevents_is_fd(dupfd), "closed dup still recognised as an fsevents fd");
  close(master);
  fsevents_closed(master);
  check(!fsevents_is_fd(master), "closed master still recognised as an fsevents fd");
  check(fsevents_clone_fd(master) < 0 && errno == ENOTTY,
        "clone on a closed master did not fail with ENOTTY");

  close(clone);
  fsevents_closed(clone);
  close(master_cloexec);
  fsevents_closed(master_cloexec);
  close(clone_cloexec);
  fsevents_closed(clone_cloexec);

  if (failures) {
    std::printf("fseventstest: %d FAILURES\n", failures);
    return 1;
  }
  std::printf("fseventstest: all ok\n");
  return 0;
}
