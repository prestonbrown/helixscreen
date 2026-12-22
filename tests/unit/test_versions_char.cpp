// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/fresh_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "printer_state.h"
#include "printer_versions_state.h"

#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;
TEST_CASE_METHOD(FreshPrinterState,
                 "Versions characterization: each version setter publishes the display form",
                 "[characterization][versions][setter]") {
    state.set_klipper_version(" v0.12.0-108-g2c7a9d58\n");
    state.set_moonraker_version("v0.8.0");
    state.set_os_version("Debian GNU/Linux 12 (bookworm)");
    UpdateQueue::instance().drain();

    auto text = [](lv_subject_t* s) { return std::string(lv_subject_get_string(s)); };
    CHECK(text(state.versions_state().get_klipper_version_subject()) == "v0.12.0-108-g2c7a9d58");
    CHECK(text(state.versions_state().get_moonraker_version_subject()) == "v0.8.0");
    CHECK(text(state.versions_state().get_os_version_subject()) ==
          "Debian GNU/Linux 12 (bookworm)");
}

// Some Moonraker forks report a literal "?" and the discovery parse substitutes
// "unknown" for a missing key; both display as "Unknown" (#1068). The raw string,
// which the debug bundle ships, keeps what the host sent.
TEST_CASE_METHOD(FreshPrinterState, "Versions: placeholder version strings normalize to Unknown",
                 "[versions][setter][normalization]") {
    auto& versions = state.versions_state();
    REQUIRE(versions.get_klipper_version_raw().empty());

    const std::pair<const char*, const char*> rows[] = {
        {"?", "Unknown"},           {"unknown", "Unknown"},
        {"UNKNOWN", "Unknown"},     {"", "Unknown"},
        {"   ", "Unknown"},         {"v0.12.0-108-g2c7a9d58", "v0.12.0-108-g2c7a9d58"},
        {"  v0.12.0  ", "v0.12.0"},
    };
    for (const auto& [sent, shown] : rows) {
        CAPTURE(sent);
        state.set_klipper_version(sent);
        state.set_moonraker_version(sent);
        UpdateQueue::instance().drain();
        CHECK(std::string(lv_subject_get_string(versions.get_klipper_version_subject())) == shown);
        CHECK(std::string(lv_subject_get_string(versions.get_moonraker_version_subject())) ==
              shown);
        CHECK(versions.get_klipper_version_raw() == sent);
    }
}
