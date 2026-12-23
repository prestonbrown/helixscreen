// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// app_restart_strategy_for_env(). Under a supervisor a re-exec leaves two instances
// running: the supervisor starts a fresh one while the old process restarts itself.

#include "app_globals.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("restart strategy: a supervisor gets a plain quit, else re-exec in place",
          "[app_globals][restart]") {
    struct Row {
        const char* invocation_id; // systemd
        const char* supervised;    // the watchdog
        AppRestartStrategy strategy;
    };
    const Row rows[] = {
        {"f00dcafe", nullptr, AppRestartStrategy::Systemd},
        {nullptr, "1", AppRestartStrategy::Watchdog},
        // `FOO=` exports an empty value, which still counts as set.
        {"", nullptr, AppRestartStrategy::Systemd},
        {nullptr, "", AppRestartStrategy::Watchdog},
        // HELIX_SUPERVISED can be inherited from an outer wrapper; the unit file wins.
        {"f00dcafe", "1", AppRestartStrategy::Systemd},
        {nullptr, nullptr, AppRestartStrategy::ReExecInPlace},
    };
    for (const Row& r : rows) {
        CAPTURE(r.invocation_id != nullptr, r.supervised != nullptr);
        CHECK(app_restart_strategy_for_env(r.invocation_id, r.supervised) == r.strategy);
    }
}
