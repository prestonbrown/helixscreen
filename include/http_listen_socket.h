// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix {

/// Bind and listen on @p host:@p port (IPv4), reporting the bound port.
///
/// Hand the descriptor to libhv with setListenFD() and set the server's `port` to
/// -1: http_server_run() opens a listener of its own for any `port >= 0`, and 0
/// means an ephemeral port on its `host`, every interface by default. A pre-bound
/// descriptor is also race-free: picking a port, closing, and re-binding would
/// leave a window for another process to take it.
///
/// @param port 0 for an ephemeral port.
/// @return the listening fd, or -1 (bad host, port in use, ...).
int bind_tcp_listener(const char* host, int port, int* out_port);

} // namespace helix
