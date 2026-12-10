// SPDX-License-Identifier: GPL-3.0-or-later

// Host test for the Darwin->Linux flag translations in kernel/darwin.cpp:
// msync flags (#15) and the O_SYNC mapping (#16). Runs on the build machine
// with the system compiler; the aarch64 build proves it compiles for the
// target.
//   scripts/test-flags-local.sh
#include <fcntl.h>
#include <sys/mman.h>

#include <cstdio>

#include "../../kernel/darwin.h"

using namespace idroid::darwin;

namespace {
int failures = 0;
void check(bool ok, const char* what) {
  if (!ok) {
    ++failures;
    printf("FAIL: %s\n", what);
  }
}
}  // namespace

int main() {
  // #15: msync flags are translated bit by bit (Darwin MS_SYNC = 0x10,
  // Linux MS_SYNC = 4 — never the raw value).
  check(msync_flags_to_linux(MS_ASYNC_) == MS_ASYNC, "MS_ASYNC_ -> MS_ASYNC");
  check(msync_flags_to_linux(MS_SYNC_) == MS_SYNC, "MS_SYNC_ -> MS_SYNC");
  check(msync_flags_to_linux(MS_INVALIDATE_) == MS_INVALIDATE,
        "MS_INVALIDATE_ -> MS_INVALIDATE");
  check(msync_flags_to_linux(MS_SYNC_ | MS_INVALIDATE_) == (MS_SYNC | MS_INVALIDATE),
        "MS_SYNC_|MS_INVALIDATE_ -> MS_SYNC|MS_INVALIDATE");
  check(msync_flags_to_linux(0) == 0, "flags 0 -> 0");
  check((msync_flags_to_linux(MS_SYNC_) & MS_ASYNC) == 0,
        "MS_SYNC_ does not become MS_ASYNC");

  // #16: O_SYNC maps to the host O_SYNC; O_DSYNC stays O_DSYNC and is NOT
  // silently promoted (on Linux O_SYNC contains the O_DSYNC bit, so a plain
  // `& O_SYNC` test would match it).
  int dsync = open_flags_to_linux(O_DSYNC_);
  check((dsync & O_SYNC) == O_DSYNC, "O_DSYNC_ -> O_DSYNC, not promoted to O_SYNC");
  int sync = open_flags_to_linux(O_SYNC_);
  check((sync & O_SYNC) == O_SYNC, "O_SYNC_ -> O_SYNC");
  int both = open_flags_to_linux(O_SYNC_ | O_DSYNC_);
  check((both & O_SYNC) == O_SYNC, "O_SYNC_|O_DSYNC_ -> O_SYNC (superset wins)");
  check((open_flags_to_linux(0) & O_SYNC) == 0, "flags 0 gain no sync bit");

  if (failures) {
    printf("%d FAILURES\n", failures);
    return 1;
  }
  printf("flags_test: ok\n");
  return 0;
}
