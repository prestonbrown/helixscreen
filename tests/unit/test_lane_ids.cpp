// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Lane ids name one backend's slot, the bypass or a tool; the funnels refuse
// anything else, replace a source whole, and keep lanes apart. A lane colour
// string reads as a value, a clear or nothing.

#include "helix_test_fixture.h"
#include "lane_source_store.h"

#include <spdlog/spdlog.h>

#include "../catch_amalgamated.hpp"

using helix::ams::LaneId;
using helix::ams::Observation;
using helix::ams::ObservationSource;

TEST_CASE_METHOD(HelixTestFixture, "the funnels write only lanes, whole, and lane by lane",
                 "[lane][ids]") {
    helix::ams::reset_lane_sources();
    const auto restore_level = spdlog::default_logger()->level();
    spdlog::set_level(spdlog::level::critical);
    Observation sensed(ObservationSource::Sensed);
    sensed.present = true;
    helix::ams::ingest(helix::ams::kInvalidLaneId, sensed);
    helix::ams::ingest(helix::ams::kEndLaneId, sensed);
    Observation edit(ObservationSource::Pending);
    edit.material = "PETG";
    helix::ams::file_pending(helix::ams::kInvalidLaneId, edit);
    spdlog::set_level(restore_level);
    CHECK(helix::ams::known_lanes().empty());

    // A source replaced whole: a field it stopped stating stops contributing.
    Observation first(ObservationSource::Firmware);
    first.color_rgb = 0xED2C2C;
    first.material = "PETG";
    helix::ams::ingest(LaneId{0}, first);
    Observation second(ObservationSource::Firmware);
    second.color_rgb = 0xED2C2C;
    helix::ams::ingest(LaneId{0}, second);
    Observation other(ObservationSource::Firmware);
    other.material = "ABS";
    helix::ams::ingest(LaneId{1}, other);

    const auto lane0 = helix::ams::lane_sources(LaneId{0});
    REQUIRE(lane0.firmware.has_value());
    CHECK_FALSE(lane0.firmware->material.has_value());
    CHECK(helix::ams::lane_sources(LaneId{1}).firmware->material == "ABS");
    CHECK(helix::ams::known_lanes().size() == 2);
    helix::ams::reset_lane_sources();
}
