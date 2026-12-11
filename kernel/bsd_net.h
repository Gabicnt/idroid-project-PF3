// SPDX-License-Identifier: GPL-3.0-or-later

// Darwin Internet sockets and Network.framework's network path queries:
// net_call, and the AF_UNIX host-path translation (V5) that the fs calls
// reuse so a bound Unix socket is visible to chmod/unlink.
#pragma once

namespace idroid::trap {

// A guest path that names a Unix socket bound by this boot (V5): the socket
// file lives on the host under the boot's shared directory, so a guest path
// operation (chmod, unlink) that resolves the guest fs would miss it. True
// (and host_out, a path::kMax buffer, filled) only when the host socket file
// exists and is a socket; otherwise the caller keeps the guest-fs path.
bool unix_socket_host_path(const char* guest_path, char* host_out);

}  // namespace idroid::trap
