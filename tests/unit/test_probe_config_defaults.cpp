// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_probe_config_defaults.cpp
 * @brief Probe config rows for options left out of printer.cfg.
 *
 * Klipper's configfile.config lists only what printer.cfg sets, so a stock
 * [probe] has no x_offset, samples, ... at all. Those rows show the value
 * Klipper actually uses, and the edit field starts empty instead of holding
 * a placeholder word that would be written back as the value.
 */

#include "ui_probe_overlay.h"

#include "../catch_amalgamated.hpp"

using helix::ui::probe_config_display_value;
using helix::ui::probe_config_klipper_default;

TEST_CASE("unset probe options show Klipper's default value", "[probe][config_defaults]") {
    CHECK(probe_config_klipper_default("x_offset") == "0");
    CHECK(probe_config_klipper_default("y_offset") == "0");
    CHECK(probe_config_klipper_default("samples") == "1");
    CHECK(probe_config_klipper_default("speed") == "5");
    CHECK(probe_config_klipper_default("sample_retract_dist") == "2");
    CHECK(probe_config_klipper_default("samples_tolerance") == "0.1");

    CHECK(probe_config_display_value("samples", "") == "1 (Default)");
    CHECK(probe_config_display_value("x_offset", "") == "0 (Default)");
}
