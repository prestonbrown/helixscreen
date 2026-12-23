// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/ui/panel_widgets/shutdown_widget.h"
#include "../helix_test_fixture.h"

#include <functional>
#include <string>

#include "../catch_amalgamated.hpp"

/**
 * Local-fallback policy for a failed Moonraker machine.reboot / machine.shutdown.
 *
 * Non-systemd printer hosts run Moonraker with `provider: none`, whose
 * BaseProvider implements reboot/shutdown as `sudo systemctl ...`. Hosts like
 * the Creality K2 (OpenWrt/procd) ship neither `sudo` nor `systemctl`, so those
 * RPCs can only ever fail — the user gets "Reboot failed" and no way to power
 * the machine down from the UI, even though busybox /sbin/reboot is right there
 * and SystemPower already knows how to call it.
 *
 * When helixscreen runs ON the printer host, "reboot the printer" and "reboot
 * this device" are the same act, so a failed RPC may be retried locally. When
 * the printer is a *different* host, it must not be: rebooting locally would
 * take down the screen while the printer stays up.
 */
class ShutdownFallbackFixture : public HelixTestFixture {};

TEST_CASE_METHOD(ShutdownFallbackFixture,
                 "A failed machine action runs the local one only where allowed",
                 "[shutdown][power]") {
    using helix::PowerResult;
    struct Row {
        const char* name;
        bool is_reboot;
        bool allow_local;
        bool has_local;
        PowerResult local_result;
        int calls;
        PowerResult handled;
    };
    const Row rows[] = {
        {"same host, reboot", true, true, true, PowerResult::Dispatched, 1,
         PowerResult::Dispatched},
        {"same host, shutdown", false, true, true, PowerResult::Dispatched, 1,
         PowerResult::Dispatched},
        {"the local action fails", true, true, true, PowerResult::Failed, 1, PowerResult::Failed},
        {"refused by polkit", false, true, true, PowerResult::NotAuthorized, 1,
         PowerResult::NotAuthorized},
        // Powering this device down would kill the screen and leave the printer up.
        {"remote printer", true, false, true, PowerResult::Dispatched, 0, PowerResult::Failed},
        {"no local action", true, true, false, PowerResult::Dispatched, 0, PowerResult::Failed},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        int calls = 0;
        std::function<PowerResult()> local;
        if (r.has_local) {
            local = [&]() {
                ++calls;
                return r.local_result;
            };
        }
        CHECK(helix::handle_machine_power_failure("sudo: not found", r.is_reboot, r.allow_local,
                                                  local) == r.handled);
        CHECK(calls == r.calls);
    }
}

TEST_CASE("Machine power failure toast text", "[shutdown][power]") {
    using helix::PowerResult;
    CHECK(helix::machine_power_failure_message(PowerResult::Dispatched, false) == nullptr);
    CHECK(std::string(helix::machine_power_failure_message(PowerResult::Failed, false)) ==
          "Shutdown failed");
    CHECK(std::string(helix::machine_power_failure_message(PowerResult::Failed, true)) ==
          "Reboot failed");
    // A refusal says what fixes it, in the screen path's words
    for (const bool is_reboot : {false, true}) {
        CHECK(std::string(
                  helix::machine_power_failure_message(PowerResult::NotAuthorized, is_reboot)) ==
              helix::screen_power_failure_message(PowerResult::NotAuthorized, is_reboot));
        CHECK(
            std::string(helix::machine_power_failure_message(PowerResult::NotAuthorized, is_reboot))
                .find("not permitted") != std::string::npos);
    }
}
