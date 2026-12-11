// SPDX-License-Identifier: GPL-3.0-or-later

// Shared BSD helpers: the /dev stubs and the host-path open, used by
// bsd.cpp, bsd_fs.cpp and the posix_spawn file actions in proc.cpp.
#pragma once

#include <sys/stat.h>

#include <cstring>

#include "hostlink.h"

namespace idroid::trap {

// The /dev stubs the kernel serves itself: /dev/fsevents and
// /dev/idroid-audio exist for the guest (open works) but not on the host,
// so stat/access/getattrlist/readdir must not report them missing (V37).
// Inline here, not in bsd.cpp: bsd_fs.cpp uses them too, and the host
// tests link bsd_fs.cpp without bsd.cpp.
inline bool is_stub_device(const char* host_path) {
  return host_path && (!strcmp(host_path, hostlink::kAudioDevice) ||
                       !strcmp(host_path, hostlink::kFseventsDevice));
}
// Fills a struct stat for a stub device (a character device).
inline void stub_stat(struct stat* st, const char* host_path) {
  *st = {};
  st->st_mode = S_IFCHR | 0666;
  st->st_nlink = 1;
  // Distinct fake device numbers: the audio speaker and the fsevents stub.
  // (dev_t, old Linux encoding: major in the high byte, minor in the low.)
  st->st_rdev = (0xE0u << 8) | (!strcmp(host_path, hostlink::kAudioDevice) ? 1u : 2u);
  st->st_ino = 0x400 + (!strcmp(host_path, hostlink::kAudioDevice) ? 1 : 2);
  st->st_blksize = 4096;
}

// Opens a resolved host path the way do_open does: disk images, the
// fsevents/audio stubs, plain files. The posix_spawn file actions in
// proc.cpp run after fork, where do_open's guest pointers are gone, so
// they share this instead of a bare open() (V38). Darwin open flags;
// -1 with errno set on failure.
int open_host_path(const char* host_path, int dflags, int mode);

// The fd-tracking hooks close()/dup2() run (kevent, net, fsevents): the
// spawn actions close and replace descriptors too (V38).
void note_fd_closed(int fd);

}  // namespace idroid::trap
