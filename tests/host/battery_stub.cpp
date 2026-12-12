// SPDX-License-Identifier: GPL-3.0-or-later

// No-op battery for the host tests: hostlink.cpp calls battery::report, but
// the real battery.cpp needs ipc/shm (and trap.h, which is ARM-only) and
// does not link for the x86_64 host. The host tests never feed the battery
// link a reading, so report() is never called here; the real battery is
// proven by the ikernel build and the device run.
#include "battery.h"

namespace idroid::battery {

void report(const Report& /*r*/) {}

}  // namespace idroid::battery
