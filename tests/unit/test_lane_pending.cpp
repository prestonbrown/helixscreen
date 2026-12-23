// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// A HelixScreen edit stands on its lane as Pending while its write is in
// flight, and goes when the write echoes, fails, or times out.

#include "helix_test_fixture.h"
#include "lane_apply.h"
#include "lane_binding.h"
#include "lane_resolver.h"
#include "lane_source_store.h"

#include <chrono>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::ams::LaneId;
using helix::ams::Observation;
using helix::ams::ObservationSource;

namespace {

struct LaneFixture : HelixTestFixture {
    LaneFixture() {
        helix::ams::reset_lane_sources();
    }
    ~LaneFixture() override {
        helix::ams::reset_lane_sources();
    }
    const LaneId lane = helix::ams::lane_id_for(0, 1);

    void edit(const Observation& obs) {
        helix::ams::file_pending(lane, obs);
    }
    [[nodiscard]] std::optional<Observation> pending() const {
        return helix::ams::lane_sources(lane).pending;
    }
};

Observation pending_material(std::string material) {
    Observation obs(ObservationSource::Pending);
    obs.material = std::move(material);
    return obs;
}

} // namespace

TEST_CASE_METHOD(LaneFixture, "a second edit before the first echoes joins it or replaces it",
                 "[lane][pending]") {
    Observation firmware(ObservationSource::Firmware);
    firmware.material = "PLA";
    helix::ams::ingest(lane, firmware);
    edit(pending_material("PETG"));
    Observation colour(ObservationSource::Pending);
    colour.color_rgb = 0x00FF00;
    edit(colour);
    REQUIRE(pending().has_value());
    CHECK(pending()->material == "PETG");
    CHECK(pending()->color_rgb == 0x00FF00u);

    // Clearing a field withdraws the earlier edit of it.
    edit(pending_material(""));
    REQUIRE(pending().has_value());
    CHECK_FALSE(pending()->material.has_value());
    CHECK(pending()->color_rgb == 0x00FF00u);
    CHECK(helix::ams::resolved_lane(lane).material == "PLA");
}

TEST_CASE_METHOD(LaneFixture, "an edit nothing echoes is withdrawn after the timeout",
                 "[lane][pending]") {
    edit(pending_material("PETG"));
    const auto now = std::chrono::steady_clock::now();
    CHECK(helix::ams::expire_pending(now, {lane}).empty());
    CHECK(pending().has_value());
    const auto expired = helix::ams::expire_pending(
        now + helix::ams::kPendingWriteTimeout + std::chrono::seconds(1), {lane});
    REQUIRE(expired.size() == 1);
    CHECK(expired.front() == lane);
    CHECK_FALSE(pending().has_value());
}

TEST_CASE_METHOD(LaneFixture, "a meter reading answers an edit only when its producer says so",
                 "[lane][pending][afc-edit-echo]") {
    Observation weighed(ObservationSource::Pending);
    weighed.remaining_weight_g = 1000.0F;
    weighed.material = "PLA";
    edit(weighed);
    std::optional<helix::ams::PendingOutcome> heard;
    helix::ams::await_pending(
        lane, 0,
        [&heard](helix::ams::PendingOutcome outcome, const std::string&) { heard = outcome; });

    Observation meter(ObservationSource::Metered);
    meter.remaining_weight_g = 1000.0F;
    helix::ams::ingest(lane, meter);
    REQUIRE(pending().has_value());
    CHECK(pending()->remaining_weight_g.has_value());

    Observation consumed(ObservationSource::Metered);
    consumed.remaining_weight_g = 990.0F;
    helix::ams::echo_pending(lane, consumed);
    REQUIRE(pending().has_value());
    CHECK(pending()->remaining_weight_g.has_value());

    helix::ams::echo_pending(lane, meter);
    REQUIRE(pending().has_value());
    CHECK_FALSE(pending()->remaining_weight_g.has_value());
    CHECK(pending()->material == "PLA");
    CHECK_FALSE(heard.has_value());

    Observation firmware(ObservationSource::Firmware);
    firmware.material = "PLA";
    helix::ams::echo_pending(lane, firmware);
    CHECK_FALSE(pending().has_value());
    CHECK(heard == helix::ams::PendingOutcome::Echoed);
    CHECK_FALSE(helix::ams::lane_sources(lane).firmware.has_value());
}

TEST_CASE_METHOD(LaneFixture, "a waiter hears how the pending edit ended",
                 "[lane][pending][save_ack]") {
    std::optional<helix::ams::PendingOutcome> heard;
    std::string why;
    auto listen = [&](helix::ams::PendingOutcome o, const std::string& reason) {
        heard = o;
        why = reason;
    };
    edit(pending_material("PETG"));

    SECTION("the echo") {
        helix::ams::await_pending(lane, helix::ams::pending_filings(lane), listen);
        REQUIRE_FALSE(heard.has_value());
        Observation record(ObservationSource::Record);
        record.material = "PETG";
        helix::ams::ingest(lane, record);
        CHECK(heard == helix::ams::PendingOutcome::Echoed);
    }
    SECTION("a failed write") {
        helix::ams::await_pending(lane, helix::ams::pending_filings(lane), listen);
        helix::ams::withdraw_pending(lane, "database is read-only");
        CHECK(heard == helix::ams::PendingOutcome::Failed);
        CHECK(why == "database is read-only");
    }
    SECTION("the timeout") {
        helix::ams::await_pending(lane, helix::ams::pending_filings(lane), listen);
        helix::ams::expire_pending(std::chrono::steady_clock::now() +
                                       helix::ams::kPendingWriteTimeout + std::chrono::seconds(1),
                                   {lane});
        CHECK(heard == helix::ams::PendingOutcome::TimedOut);
    }
    SECTION("a partial echo leaves the waiter waiting") {
        Observation colour(ObservationSource::Pending);
        colour.color_rgb = 0x00FF00;
        edit(colour);
        helix::ams::await_pending(lane, helix::ams::pending_filings(lane), listen);
        Observation record(ObservationSource::Record);
        record.material = "PETG";
        helix::ams::ingest(lane, record);
        CHECK_FALSE(heard.has_value());
        helix::ams::withdraw_pending(lane);
        CHECK(heard == helix::ams::PendingOutcome::Failed);
    }
}

TEST_CASE_METHOD(LaneFixture, "a backend's poll expires only its own lanes' edits",
                 "[lane][pending][review]") {
    const LaneId other = helix::ams::lane_id_for(1, 0);
    edit(pending_material("PETG"));
    helix::ams::file_pending(other, pending_material("ABS"));
    const auto later = std::chrono::steady_clock::now() + helix::ams::kPendingWriteTimeout +
                       std::chrono::seconds(1);
    const auto expired = helix::ams::expire_pending(later, {other});
    REQUIRE(expired.size() == 1);
    CHECK(expired.front() == other);
    CHECK(pending().has_value());
    helix::ams::reset_lane_sources();
}

TEST_CASE_METHOD(LaneFixture,
                 "a binding change drops the previous spool's pending edit and Spoolman details",
                 "[lane][pending][2044]") {
    Observation firmware(ObservationSource::Firmware);
    firmware.material = "PLA";
    helix::ams::ingest(lane, firmware);
    Observation record(ObservationSource::Record);
    record.material = "PLA";
    helix::ams::ingest(lane, record);
    Observation spoolman(ObservationSource::Spoolman);
    spoolman.brand = "Polymaker";
    helix::ams::ingest(lane, spoolman);
    edit(pending_material("PETG"));
    REQUIRE(pending().has_value());
    REQUIRE(helix::ams::lane_sources(lane).spoolman.has_value());

    helix::ams::drop_previous_spool_declarations(lane);

    // The previous spool's edit and its Spoolman details are gone; what
    // Moonraker holds stays.
    const helix::ams::LaneSources sources = helix::ams::lane_sources(lane);
    CHECK_FALSE(sources.pending.has_value());
    CHECK_FALSE(sources.spoolman.has_value());
    CHECK(sources.firmware.has_value());
    CHECK(sources.record.has_value());
}
