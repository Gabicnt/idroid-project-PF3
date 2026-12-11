// SPDX-License-Identifier: GPL-3.0-or-later

// Shared BSD helpers: the /dev stubs and the host-path open, used by
// bsd.cpp, bsd_fs.cpp and the posix_spawn file actions in proc.cpp.
#pragma once

#include <sys/stat.h>

namespace idroid::trap {

// The /dev stubs the kernel serves itself: /dev/fsevents and
// /dev/idroid-audio exist for the guest (open works) but not on the host,
// so stat/access/getattrlist/readdir must not report them missing (V37).
bool is_stub_device(const char* host_path);
// Fills a struct stat for a stub device (a character device).
void stub_stat(struct stat* st, const char* host_path);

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
