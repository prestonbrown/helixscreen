// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "filament_widget_tap_policy.h"

#include <string>

#include "../catch_amalgamated.hpp"

using helix::ui::decide_tap_destination;
using helix::ui::FilamentTapDestination;
using helix::ui::FilamentTileSource;
using helix::ui::parse_tile_source;
using helix::ui::tile_source_subject;
using helix::ui::tile_source_to_string;

// Sensor state: -1 none, 0 empty, 1 loaded, 2 disabled.
// Print state: 0 standby, 1 printing, 2 paused, 3 complete, 4 canceled, 5 error.
TEST_CASE("a tap goes by sensor state, then print state", "[filament][widget_tap]") {
    constexpr auto kNone = FilamentTapDestination::None;
    constexpr auto kFull = FilamentTapDestination::ModalFull;
    constexpr auto kStatus = FilamentTapDestination::ModalStatusOnly;
    constexpr auto kSettings = FilamentTapDestination::SensorSettings;
    const struct {
        int sensor;
        FilamentTapDestination want[6]; // by print state
    } rows[] = {
        // The tile is hidden with no sensor, and still refuses a tap.
        {-1, {kNone, kNone, kNone, kNone, kNone, kNone}},
        {0, {kFull, kStatus, kFull, kFull, kFull, kFull}},
        {1, {kFull, kStatus, kFull, kFull, kFull, kFull}},
        {2, {kSettings, kSettings, kSettings, kSettings, kSettings, kSettings}},
    };
    for (const auto& row : rows) {
        for (int print_state = 0; print_state < 6; ++print_state) {
            CAPTURE(row.sensor, print_state);
            CHECK(decide_tap_destination(row.sensor, print_state) == row.want[print_state]);
        }
    }
}

TEST_CASE("the saved tile source names its subject, and anything else is Auto",
          "[filament][widget_tap]") {
    const struct {
        const char* word;
        FilamentTileSource source;
        const char* subject;
        const char* saved;
    } rows[] = {
        {"auto", FilamentTileSource::Auto, "filament_runout_detected", "auto"},
        {"runout", FilamentTileSource::Runout, "filament_runout_detected", "runout"},
        {"toolhead", FilamentTileSource::Toolhead, "filament_toolhead_detected", "toolhead"},
        {"entry", FilamentTileSource::Entry, "filament_entry_detected", "entry"},
        {"", FilamentTileSource::Auto, "filament_runout_detected", "auto"},
        {"RUNOUT", FilamentTileSource::Auto, "filament_runout_detected", "auto"},
    };
    for (const auto& row : rows) {
        INFO(row.word);
        CHECK(parse_tile_source(row.word) == row.source);
        CHECK(std::string(tile_source_subject(row.source)) == row.subject);
        CHECK(std::string(tile_source_to_string(row.source)) == row.saved);
    }
}
