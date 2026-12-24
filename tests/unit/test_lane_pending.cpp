// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/happy_hare_test_fixtures.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "helix_test_fixture.h"
#include "lane_apply.h"
#include "lane_binding.h"
//
// Which pressure advance K a lane gets: the activation decision and the job's table.
#include "lane_pressure_advance.h"
#include "lane_resolver.h"
#include "lane_source_store.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <optional>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

// A HelixScreen edit stands on its lane as Pending while its write is in
// flight, and goes when the write echoes, fails, or times out.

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

// Lane ids name one backend's slot, the bypass or a tool; the funnels refuse
// anything else, replace a source whole, and keep lanes apart. A lane colour
// string reads as a value, a clear or nothing.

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

using namespace helix;

namespace {
struct HappyHareMotionFixture : HelixTestFixture {
    AmsBackendHappyHareTestHelper hh;
    HappyHareMotionFixture() {
        hh.initialize_test_gates(4);
    }
    ~HappyHareMotionFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }
};
} // namespace

// Happy Hare drives the selected gate's motor on its own while it preloads a
// newly inserted spool ("Preload") or checks gates ("Checking"); the lane
// shows that motion only while the gate holds filament.
TEST_CASE_METHOD(HappyHareMotionFixture,
                 "Happy Hare: preloading or checking the selected gate reports motion",
                 "[happy_hare][ace_motion][ams]") {
    auto frame = [](const char* action, int gate) {
        return nlohmann::json{{"gate", gate},           {"tool", -1},
                              {"filament", "Unloaded"}, {"action", action},
                              {"filament_pos", 0},      {"gate_status", {1, 0, 1, 1}},
                              {"ttg_map", {0, 1, 2, 3}}};
    };
    auto motion = [&](int slot) { return hh.get_slot_info(slot).motion; };

    hh.feed_mmu_status(frame("Preload", 2));
    CHECK(motion(2) == LaneMotion::TowardHub);
    CHECK(motion(0) == LaneMotion::None);
    CHECK(motion(3) == LaneMotion::None);

    hh.feed_mmu_status(frame("Checking", 3));
    CHECK(motion(3) == LaneMotion::TowardHub);
    CHECK(motion(2) == LaneMotion::None);

    // Idle clears it, an empty gate never shows motion, and a full load is the
    // operation stream's, not lane motion.
    for (auto [action, gate] :
         {std::pair{"Idle", 3}, std::pair{"Checking", 1}, std::pair{"Loading", 2}}) {
        CAPTURE(action, gate);
        hh.feed_mmu_status(frame(action, gate));
        CHECK(motion(gate) == LaneMotion::None);
    }
}

using namespace helix::lane_pa;

TEST_CASE("an activation picks the lane's K, then the filament's", "[pa][lane_pa]") {
    using Mm = std::optional<double>;
    using K = std::optional<float>;
    constexpr auto kNone = std::nullopt;
    struct Row {
        const char* name;
        K lane;
        Mm tuned_on;
        K filament;
        Mm nozzle;
        K want;
        Source source; // unused when nothing applies
    };
    const Row rows[] = {
        {"lane beats filament", 0.032f, kNone, 0.028f, kNone, 0.032f, Source::Lane},
        {"no lane K", kNone, kNone, 0.028f, kNone, 0.028f, Source::Filament},
        {"other nozzle", 0.032f, 0.4, 0.028f, 0.6, 0.028f, Source::Filament},
        {"same nozzle", 0.032f, 0.4, 0.028f, 0.4, 0.032f, Source::Lane},
        {"same to two decimals", 0.032f, 0.4, 0.028f, 0.4000001, 0.032f, Source::Lane},
        {"0.42 is not 0.4", 0.032f, 0.4, 0.028f, 0.42, 0.028f, Source::Filament},
        {"tuned nozzle unknown", 0.032f, kNone, kNone, 0.6, 0.032f, Source::Lane},
        {"fitted nozzle unknown", 0.032f, 0.4, kNone, kNone, 0.032f, Source::Lane},
        {"zero is a K", 0.0f, kNone, 0.028f, kNone, 0.0f, Source::Lane},
        {"the largest K", kMaxK, kNone, 0.028f, kNone, kMaxK, Source::Lane},
        {"too large", kMaxK + 0.01f, kNone, 0.028f, kNone, 0.028f, Source::Filament},
        {"negative", -0.001f, kNone, 0.028f, kNone, 0.028f, Source::Filament},
        {"invalid with no filament K", 5.0f, kNone, kNone, kNone, kNone, Source::Lane},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        Inputs in;
        if (r.lane)
            in.lane = LaneK{*r.lane, r.tuned_on};
        in.filament_k = r.filament;
        in.nozzle_mm = r.nozzle;
        const Decision d = decide_activation(in);
        CHECK(d.k == r.want);
        CHECK(d.skip == (r.want ? Skip::None : Skip::NothingSaved));
        if (r.want)
            CHECK(d.source == r.source);
    }
}

TEST_CASE("a lane's K note says where it came from, else what applies instead", "[pa][lane_pa]") {
    using helix::lane_pa::lane_k_note;
    CHECK(lane_k_note(0.04f, "calibration", 0.4, std::nullopt) == "From calibration, 0.4 mm");
    CHECK(lane_k_note(0.04f, "calibration", std::nullopt, std::nullopt) == "From calibration");
    CHECK(lane_k_note(0.04f, "user", 0.4, std::nullopt) == "Set by hand");
    // The lane's own K wins over the filament's.
    CHECK(lane_k_note(0.04f, "user", 0.4, 0.028f) == "Set by hand");
    CHECK(lane_k_note(std::nullopt, "", std::nullopt, 0.028f) ==
          "Spoolman filament: 0.0280 applies");
    CHECK(lane_k_note(std::nullopt, "", std::nullopt, std::nullopt) == "Config default applies");
    // A filament K no lane could hold is not offered as what applies.
    CHECK(lane_k_note(std::nullopt, "", std::nullopt, 9.0f) == "Config default applies");
}

TEST_CASE("a K entered on a lane belongs to the nozzle of the extruder it feeds", "[lane_pa]") {
    using helix::lane_pa::lane_k_extruder;
    using helix::lane_pa::ToolFeed;
    const std::vector<ToolFeed> hub = {{-1, "extruder"}, {-1, "extruder"}, {-1, "extruder"}};
    CHECK(lane_k_extruder(2, 2, hub) == std::optional<std::string>("extruder"));
    // A lane mapped to no tool: the one extruder, else no nozzle anyone can name.
    CHECK(lane_k_extruder(1, -1, hub) == std::optional<std::string>("extruder"));
    CHECK(lane_k_extruder(1, -1, {}) == std::optional<std::string>("extruder"));
    const std::vector<ToolFeed> unfixed = {{-1, "extruder"}, {-1, "extruder1"}};
    CHECK(lane_k_extruder(0, 1, unfixed) == std::optional<std::string>("extruder1"));
    CHECK_FALSE(lane_k_extruder(0, -1, unfixed).has_value());

    // Heads in slot order; ASSIGN_TOOL moved T0 onto the second head and T1 onto the first.
    const std::vector<ToolFeed> heads = {{0, "extruder"}, {1, "extruder1"}};
    CHECK(lane_k_extruder(1, 0, heads) == std::optional<std::string>("extruder1"));
    CHECK(lane_k_extruder(0, 1, heads) == std::optional<std::string>("extruder"));
    // Heads numbered T0, T2, T3: file tool 2 is the second head, on slot 1.
    const std::vector<ToolFeed> gapped = {{0, "extruder"}, {1, "extruder1"}, {2, "extruder2"}};
    CHECK(lane_k_extruder(1, 2, gapped) == std::optional<std::string>("extruder1"));
    CHECK(lane_k_extruder(2, 3, gapped) == std::optional<std::string>("extruder2"));
}
