// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace helix::bench {

/// `helix-screen bench-pin-kdf [checks]`: time the lock PIN's key derivation on this board,
/// at this build's round count (kPinKdfIterations), as one PIN check pays it on the UI
/// thread. Prints the rounds, then wall and CPU milliseconds per check. Dispatched before
/// config, logging and the instance lock, so it runs beside a live HelixScreen and reads
/// no stored PIN. Returns a process exit code.
int run_bench_pin_kdf(int argc, char** argv);

} // namespace helix::bench
