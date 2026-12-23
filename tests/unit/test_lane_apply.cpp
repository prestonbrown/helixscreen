// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "filament_slot_override.h"
#include "helix_test_fixture.h"
#include "lane_apply.h"
#include "lane_observation.h"
#include "lane_source_store.h"

#include "../catch_amalgamated.hpp"

using helix::SlotInfo;
using helix::SlotStatus;
using helix::ams::apply_resolved;
using helix::ams::copy_resolver_owned_identity;
using helix::ams::FilamentSlotOverride;
using helix::ams::narrow_status;
using helix::ams::Observation;
using helix::ams::ObservationSource;
using helix::ams::resolved_lane;
using helix::ams::ResolvedLane;

TEST_CASE("Resolved presence is the only thing that decides whether a lane is occupied",
          "[lane][apply]") {
    const SlotStatus every[] = {SlotStatus::UNKNOWN, SlotStatus::EMPTY,   SlotStatus::AVAILABLE,
                                SlotStatus::LOADED,  SlotStatus::BLOCKED, SlotStatus::FROM_BUFFER};
    for (SlotStatus s : every) {
        INFO("backend status " << helix::slot_status_to_string(s));
        CHECK(narrow_status(s, false) == SlotStatus::EMPTY);
        // LOADED, BLOCKED and FROM_BUFFER say which lane is at the extruder, that it is
        // jammed, and Happy Hare's gate_status 2: a present lane keeps them.
        const bool no_flavor = s == SlotStatus::UNKNOWN || s == SlotStatus::EMPTY;
        CHECK(narrow_status(s, true) == (no_flavor ? SlotStatus::AVAILABLE : s));
    }

    struct Row {
        decltype(ResolvedLane::present) present;
        SlotStatus after;
    };
    // An unobserved presence leaves the backend's status: a lane holding identity and no
    // sensor reading is ordinary.
    for (const Row& row : {Row{false, SlotStatus::EMPTY}, Row{{}, SlotStatus::LOADED}}) {
        SlotInfo slot;
        slot.status = SlotStatus::LOADED;
        ResolvedLane r;
        r.present = row.present;
        r.material = "PETG";
        apply_resolved(slot, r);
        CHECK(slot.status == row.after);
        CHECK(slot.is_present() == (row.after != SlotStatus::EMPTY));
        CHECK(slot.material == "PETG"); // identity survives an eject (#1071)
    }
}

TEST_CASE("apply_resolved and the identity copy carry the resolver's fields and no others",
          "[lane][apply][1672]") {
    SlotInfo slot;
    slot.slot_index = 3;
    slot.global_index = 7;
    slot.status = SlotStatus::LOADED;
    slot.mapped_tool = 2;
    slot.extruder_name = "extruder1";
    slot.endless_spool_group = 4;
    slot.remaining_length_m = 12.5F;
    slot.nozzle_temp_min = 210;
    slot.material = "PETG";
    slot.color_rgb = 0xFFFFFF;
    slot.multi_color_hexes = "#111111,#222222"; // ResolvedLane has no member for it

    ResolvedLane r;
    r.present = true;
    r.color_rgb = 0xBCBCBC;
    r.color_name = "Gunmetal";
    r.material = "PLA";
    r.brand = "Kingroon";
    r.spool_name = "Reel 9";
    r.catalog_id = "cat-kingroon-pla";
    r.product_name = "PLA Silk";
    r.spoolman_id = 7;
    r.spoolman_filament_id = 31;
    r.spoolman_vendor_id = 12;
    r.remaining_weight_g = 218.0F;
    r.total_weight_g = 950.0F;

    apply_resolved(slot, r);
    // What a caller snapshots and copies back around a paint: the same set, field for field.
    SlotInfo copy;
    copy.status = SlotStatus::AVAILABLE;
    copy.mapped_tool = 5;
    copy_resolver_owned_identity(copy, slot);

    for (const SlotInfo* s : {&slot, &copy}) {
        CAPTURE(s == &copy);
        CHECK(s->color_rgb == 0xBCBCBCu);
        CHECK(s->color_name == "Gunmetal");
        CHECK(s->material == "PLA");
        CHECK(s->brand == "Kingroon");
        CHECK(s->spool_name == "Reel 9");
        CHECK(s->catalog_id == "cat-kingroon-pla");
        CHECK(s->product_name == "PLA Silk");
        CHECK(s->spoolman_id == 7);
        CHECK(s->spoolman_filament_id == 31);
        CHECK(s->spoolman_vendor_id == 12);
        CHECK(s->remaining_weight_g == Catch::Approx(218.0F));
        CHECK(s->total_weight_g == Catch::Approx(950.0F));
    }
    CHECK(slot.status == SlotStatus::LOADED);
    CHECK(slot.slot_index == 3);
    CHECK(slot.global_index == 7);
    CHECK(slot.mapped_tool == 2);
    CHECK(slot.extruder_name == "extruder1");
    CHECK(slot.endless_spool_group == 4);
    CHECK(slot.remaining_length_m == Catch::Approx(12.5F));
    CHECK(slot.nozzle_temp_min == 210);
    CHECK(slot.multi_color_hexes == "#111111,#222222");
    CHECK(copy.status == SlotStatus::AVAILABLE);
    CHECK(copy.mapped_tool == 5);
}

TEST_CASE("apply_resolved writes what is stated and keeps the slot's value otherwise",
          "[lane][apply][local_spools][translucent]") {
    // Snapmaker states material, brand and color in print_task_config and files no lane
    // record for them, so silence must not blank what the backend parsed.
    SlotInfo slot;
    slot.status = SlotStatus::AVAILABLE;
    slot.material = "PLA";
    slot.brand = "Snapmaker";
    slot.color_rgb = 0xED2C2C;
    slot.spool_name = "T0";
    slot.remaining_weight_g = 612.0F;

    ResolvedLane presence_only;
    presence_only.present = true;
    apply_resolved(slot, presence_only);
    CHECK(slot.material == "PLA");
    CHECK(slot.brand == "Snapmaker");
    CHECK(slot.color_rgb == 0xED2C2Cu);
    CHECK(slot.spool_name == "T0");
    CHECK(slot.remaining_weight_g == Catch::Approx(612.0F));
    CHECK(slot.status == SlotStatus::AVAILABLE);

    ResolvedLane stated;
    stated.local_spool_id = 7;
    stated.translucent = true;
    apply_resolved(slot, stated);
    CHECK(slot.local_spool_id == 7);
    CHECK(slot.spoolman_id == 0);
    CHECK(slot.translucent);

    apply_resolved(slot, presence_only);
    CHECK(slot.local_spool_id == 7);
    CHECK(slot.translucent);

    stated.translucent = false;
    apply_resolved(slot, stated);
    CHECK_FALSE(slot.translucent);
}

TEST_CASE("clear_lane_only_identity blanks every field only a lane record states",
          "[lane][apply][1632][lane_pa]") {
    // The set has to mirror the fields no firmware states, field for field.
    // A repaint narrows the cached struct through this; one field short and a
    // dropped record's value keeps standing beside a binding it no longer
    // describes.
    const auto make_painted = [] {
        SlotInfo slot;
        slot.brand = "Polymaker";
        slot.spool_name = "PolyLite PETG";
        slot.catalog_id = "polymaker-polylite-petg";
        slot.product_name = "PolyLite PETG";
        slot.spoolman_filament_id = 55;
        slot.spoolman_vendor_id = 3;
        slot.pressure_advance = 0.03f;
        slot.pressure_advance_nozzle_mm = 0.4;
        slot.pressure_advance_source = "calibration";
        return slot;
    };

    SECTION("no record left: every lane-only field blanks") {
        SlotInfo slot = make_painted();
        helix::ams::clear_lane_only_identity(slot, nullptr);
        CHECK(slot.brand.empty());
        CHECK(slot.spool_name.empty());
        CHECK(slot.catalog_id.empty());
        CHECK(slot.product_name.empty());
        CHECK(slot.spoolman_filament_id == 0);
        CHECK(slot.spoolman_vendor_id == 0);
        CHECK_FALSE(slot.pressure_advance.has_value());
        CHECK_FALSE(slot.pressure_advance_nozzle_mm.has_value());
        CHECK(slot.pressure_advance_source.empty());
    }

    SECTION("a kept record restates its own values") {
        SlotInfo slot = make_painted();
        FilamentSlotOverride kept;
        kept.brand = "Bambu";
        kept.spoolman_filament_id = 61;
        kept.spoolman_vendor_id = 8;
        kept.pressure_advance = 0.07f;
        kept.pressure_advance_source = "user";
        helix::ams::clear_lane_only_identity(slot, &kept);
        CHECK(slot.pressure_advance == std::optional<float>(0.07f));
        CHECK(slot.pressure_advance_source == "user");
        CHECK_FALSE(slot.pressure_advance_nozzle_mm.has_value());
        CHECK(slot.brand == "Bambu");
        CHECK(slot.spool_name.empty());
        CHECK(slot.spoolman_filament_id == 61);
        CHECK(slot.spoolman_vendor_id == 8);
    }
}
