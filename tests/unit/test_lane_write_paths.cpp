// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The write paths that reach a lane's records without going through a
// backend's parse loop: the consumption meter, and a user clearing a slot.
// Both must reach the lane's sources: a store with several writers is only as
// good as its least-updated one.

#include "../lvgl_test_fixture.h"
#include "ams_backend_afc.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "lane_apply.h"
#include "lane_observation.h"
#include "lane_resolver.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"

#include "../catch_amalgamated.hpp"

using helix::AmsBackendAfc;
using helix::AmsBackendMock;
using helix::SlotInfo;
using helix::SlotStatus;
using helix::ams::apply_resolved;
using helix::ams::file_pending;
using helix::ams::ingest;
using helix::ams::lane_sources;
using helix::ams::Observation;
using helix::ams::ObservationSource;
using helix::ams::resolve;
using helix::test::RegisteredBackend;

namespace {

/// A lane carrying a record linking spool 42, a pending edit and the
/// server's details, the records a clear has to take with it.
void declare_identity(helix::ams::LaneId lane) {
    Observation record(ObservationSource::Record);
    record.spoolman_id = 42;
    ingest(lane, record);

    Observation server(ObservationSource::Spoolman);
    server.spoolman_id = 42;
    server.brand = "Polymaker";
    ingest(lane, server);

    Observation user(ObservationSource::Pending);
    user.spool_name = "Bench reel";
    file_pending(lane, user);

    Observation meter(ObservationSource::Metered);
    meter.remaining_weight_g = 480.0F;
    ingest(lane, meter);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "Clearing a slot drops its identity and keeps the machine's readings",
                 "[lane][writepath]") {
    // The clear reaches two stores: an erased override with the lane's records
    // still standing repaints the lane on the next frame.
    RegisteredBackend<AmsBackendAfc> harness(nullptr, nullptr);
    const auto lane = harness.lane(0);
    declare_identity(lane);
    Observation sensed(ObservationSource::Sensed);
    sensed.present = true;
    ingest(lane, sensed);
    Observation cache(ObservationSource::Firmware);
    cache.material = "PETG";
    cache.color_rgb = 0xED2C2C;
    ingest(lane, cache);

    SlotInfo before;
    apply_resolved(before, resolve(lane_sources(lane)));
    REQUIRE(before.brand == "Polymaker");
    REQUIRE(before.spool_name == "Bench reel");
    REQUIRE(before.spoolman_id == 42);

    harness->clear_slot_override(0);

    const auto after_sources = lane_sources(lane);
    CHECK_FALSE(after_sources.record.has_value());
    CHECK_FALSE(after_sources.spoolman.has_value());
    CHECK_FALSE(after_sources.pending.has_value());
    CHECK_FALSE(after_sources.metered.has_value());

    // The lane states none of it, so a backend's own values stand.
    SlotInfo after;
    after.brand = "from firmware";
    after.spool_name = "from firmware";
    apply_resolved(after, resolve(after_sources));
    CHECK(after.brand == "from firmware");
    CHECK(after.spool_name == "from firmware");
    CHECK(after.spoolman_id == 0);

    const auto r = resolve(after_sources);
    CHECK(r.present == true);
    CHECK(r.material == "PETG");
    CHECK(r.color_rgb == 0xED2C2Cu);
}

TEST_CASE_METHOD(LVGLTestFixture, "A metered weight reaches the lane it was measured on",
                 "[lane][writepath]") {
    RegisteredBackend<AmsBackendMock> harness(4);

    harness->update_slot_weight(1, 400.0F, 900.0F, /*persist=*/false);
    const auto sources = lane_sources(harness.lane(1));
    REQUIRE(sources.metered.has_value());
    CHECK(sources.metered->remaining_weight_g == Catch::Approx(400.0F));
    CHECK(sources.metered->total_weight_g == Catch::Approx(900.0F));
    CHECK_FALSE(lane_sources(harness.lane(0)).metered.has_value());

    // A total below zero is the caller saying it has none: the backend's stands.
    harness->update_slot_weight(2, 250.0F, -1.0F, /*persist=*/false);
    const auto untotaled = lane_sources(harness.lane(2));
    REQUIRE(untotaled.metered.has_value());
    CHECK_FALSE(untotaled.metered->total_weight_g.has_value());
    SlotInfo slot;
    slot.total_weight_g = 1000.0F;
    apply_resolved(slot, resolve(untotaled));
    CHECK(slot.remaining_weight_g == Catch::Approx(250.0F));
    CHECK(slot.total_weight_g == Catch::Approx(1000.0F));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Naming another filament takes the old registry spool's weight off",
                 "[lane][writepath][local_spools]") {
    struct Recording : AmsBackendMock {
        using AmsBackendMock::AmsBackendMock;
        SlotInfo applied;
        helix::AmsError apply_user_edit(int slot_index, const SlotInfo& info) override {
            applied = info;
            return AmsBackendMock::apply_user_edit(slot_index, info);
        }
    };
    RegisteredBackend<Recording> harness(4);
    harness->update_slot_weight(1, 400.0F, 900.0F, /*persist=*/false);
    SlotInfo original = harness->get_slot_info(1);
    helix::set_spool_link(original, helix::LinkedSpool::local(7));
    original.remaining_weight_g = 400.0F;
    SlotInfo renamed = original;
    renamed.material = "PETG-CF";
    (void)harness->commit_user_edit(1, original, renamed);
    CHECK(harness->applied.local_spool_id == 0);
    CHECK(harness->applied.remaining_weight_g == -1.0F);
}

// A spool name describes the spool the rest of the identity named: an edit that
// re-declares that identity without restating the name does not carry it over.
TEST_CASE("An edit drops the spool name only when it changes the spool's identity",
          "[lane][spool_name]") {
    using Edit = void (*)(SlotInfo&);
    struct Row {
        const char* name;
        Edit setup; // applied to the slot before the edit
        Edit edit;
        const char* want_name;
    };
    const Edit plain = [](SlotInfo&) {};
    const Edit catalogued = [](SlotInfo& s) { s.catalog_id = "sunlu-pla-marble"; };
    const Edit linked = [](SlotInfo& s) { s.spoolman_id = 7; };
    const Row rows[] = {
        {"a new brand", plain,
         [](SlotInfo& s) {
             s.brand = "Generic";
             s.material = "ASA";
         },
         ""},
        {"a new material", plain, [](SlotInfo& s) { s.material = "PETG"; }, ""},
        {"a different catalog product", catalogued,
         [](SlotInfo& s) { s.catalog_id = "sunlu-pla-plus-2-0"; }, ""},
        {"a color edit with brand and material re-cased", plain,
         [](SlotInfo& s) {
             s.brand = "SUNLU";
             s.material = "pla";
             s.color_rgb = 0x00FF00;
         },
         "Bench reel"},
        // The editor picks a catalog product on any Save.
        {"a first catalog pick", plain, [](SlotInfo& s) { s.catalog_id = "sunlu-pla-marble"; },
         "Bench reel"},
        {"a name the edit itself states", plain,
         [](SlotInfo& s) {
             s.brand = "Polymaker";
             s.spool_name = "PolyLite";
         },
         "PolyLite"},
        {"a linked spool's own name", linked, [](SlotInfo& s) { s.brand = "Polymaker"; },
         "Bench reel"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        SlotInfo original;
        original.brand = "Sunlu";
        original.material = "PLA";
        original.spool_name = "Bench reel";
        row.setup(original);
        SlotInfo edited = original;
        row.edit(edited);
        CHECK(helix::ams::drop_stale_spool_name(original, edited) ==
              (std::string(row.want_name).empty()));
        CHECK(edited.spool_name == row.want_name);
    }
}

// A registry spool owns its identity just as a Spoolman one does.
TEST_CASE("an edit of a registry spool's own fields is dropped and reported, as for Spoolman's",
          "[lane][spool_name][local_spools]") {
    const helix::LinkedSpool link =
        GENERATE(helix::LinkedSpool::spoolman(7), helix::LinkedSpool::local(7));
    {
        CAPTURE(link.spoolman_id, link.local_spool_id);
        SlotInfo original;
        helix::set_spool_link(original, link);
        original.brand = "Polymaker";
        original.material = "PLA";
        original.spool_name = "PolyLite";

        SlotInfo edited = original;
        edited.brand = "Sunlu";

        SECTION("a linked spool keeps its name when its material is edited") {
            SlotInfo renamed = original;
            renamed.material = "PETG";
            CHECK_FALSE(helix::ams::drop_stale_spool_name(original, renamed));
            CHECK(renamed.spool_name == "PolyLite");
        }
        SECTION("the spool's own brand comes back, and the edit says it was dropped") {
            const SlotInfo applied = helix::ams::keep_spool_owned_identity(original, edited, {});
            CHECK(applied.brand == "Polymaker");
            const auto dropped = helix::ams::spool_owned_fields_dropped(original, edited, applied);
            REQUIRE(dropped.size() == 1);
            CHECK(dropped.front() == "brand");
        }
    }
}
