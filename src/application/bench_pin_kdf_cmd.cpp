// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bench_pin_kdf_cmd.h"

#include "lock_manager.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <string>

namespace helix::bench {

namespace {

constexpr int kDefaultChecks = 10;
constexpr int kMaxChecks = 1000;

double read_clock(clockid_t id) {
    timespec ts{};
    clock_gettime(id, &ts);
    return static_cast<double>(ts.tv_sec) + static_cast<double>(ts.tv_nsec) / 1e9;
}

} // namespace

int run_bench_pin_kdf(int argc, char** argv) {
    int checks = kDefaultChecks;
    if (argc >= 3) {
        checks = std::atoi(argv[2]);
        if (checks < 1 || checks > kMaxChecks) {
            std::fprintf(stderr, "usage: %s bench-pin-kdf [checks 1..%d]\n", argv[0], kMaxChecks);
            return 2;
        }
    }
    // A fixed PIN and salt: the cost does not depend on them.
    const std::string salt(16, '\x5a');
    const double wall_start = read_clock(CLOCK_MONOTONIC);
    const double cpu_start = read_clock(CLOCK_PROCESS_CPUTIME_ID);
    size_t sink = 0;
    for (int i = 0; i < checks; ++i) {
        sink += pin_kdf_hex("123456", salt, kPinKdfIterations).size();
    }
    const double wall_ms = (read_clock(CLOCK_MONOTONIC) - wall_start) * 1000.0 / checks;
    const double cpu_ms = (read_clock(CLOCK_PROCESS_CPUTIME_ID) - cpu_start) * 1000.0 / checks;
    std::printf("rounds   %u\n", static_cast<unsigned>(kPinKdfIterations));
    std::printf("checks   %d\n", checks);
    std::printf("per check  wall %.1f ms  cpu %.1f ms\n", wall_ms, cpu_ms);
    return sink == static_cast<size_t>(checks) * 64 ? 0 : 1;
}

} // namespace helix::bench
