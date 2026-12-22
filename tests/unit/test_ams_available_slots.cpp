// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_available_slots.cpp
 * @brief Tests for AmsState::collect_available_slots() field propagation.
 *
 * collect_available_slots() flattens the backend's live SlotInfo into the
 * LVGL-free helix::AvailableSlot abstraction consumed by the filament-mapping
 * surfaces (mapping modal, preflight check, slot picker). This verifies that
 * per-slot color data — including the multi-color hex list used to render
 * diagonal-chunk swatches — survives the SlotInfo -> AvailableSlot conversion.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_afc.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "filament_mapper.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;

namespace helix {
/// Seeds one slot directly on system_info_, bypassing the lane registry
/// AmsBackendAfc::on_started() would otherwise populate from a live Moonraker
/// subscription — collect_available_slots() only needs get_system_info() to
/// return a unit with one slot.
class AfcAvailableSlotsHelper : public AmsBackendAfc {
  public:
    AfcAvailableSlotsHelper() : AmsBackendAfc(nullptr, nullptr) {}

    void seed_one_slot() {
        AmsUnit unit;
        unit.unit_index = 0;
        unit.name = "Box Turtle 1";
        unit.slot_count = 1;
        unit.first_slot_global_index = 0;

        SlotInfo slot;
        slot.slot_index = 0;
        slot.global_index = 0;
        slot.status = SlotStatus::AVAILABLE;
        unit.slots.push_back(slot);

        system_info_.units.push_back(unit);
        system_info_.total_slots = 1;
    }
};
} // namespace helix

TEST_CASE_METHOD(LVGLTestFixture, "collect_available_slots flattens what each lane holds",
                 "[ams][ams_state][available_slots][translucent][slot_picker][numbering]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<AmsBackendMock>(6);
    auto* mock_ptr = mock.get();
    mock_ptr->set_operation_delay(0);
    ams.set_backend(std::move(mock));
    mock_ptr->start();

    const auto edit = [mock_ptr](int index, auto&& change) {
        auto slot = mock_ptr->get_slot_info(index);
        change(slot);
        helix::test::apply_edit(*mock_ptr, index, slot);
    };
    const auto forget = [](SlotInfo& slot) {
        slot.material.clear();
        slot.brand.clear();
        slot.spool_name.clear();
        slot.spoolman_id = 0;
    };
    edit(0, [](SlotInfo& s) {
        s.color_rgb = 0x202020;
        s.multi_color_hexes = "#202020,#F0F0F0";
        s.translucent = false;
    });
    edit(1, [](SlotInfo& s) {
        s.color_rgb = 0xE8E8FF;
        s.multi_color_hexes.clear();
        s.translucent = true;
    });
    edit(2, [](SlotInfo& s) { s.material = "ASA-GF"; });
    // A Spoolman link alone is an identity, on a lane of the default color.
    edit(3, [&](SlotInfo& s) {
        forget(s);
        s.color_rgb = kAmsDefaultSlotColor;
        s.spoolman_id = 5;
    });
    // A color alone is not.
    edit(4, [&](SlotInfo& s) {
        forget(s);
        s.color_rgb = 0x123456;
    });
    for (int i : {2, 3, 4}) {
        mock_ptr->force_slot_status(i, SlotStatus::EMPTY);
    }

    const auto slots = ams.collect_available_slots();
    const auto find = [&slots](int index) -> const AvailableSlot& {
        for (const auto& s : slots)
            if (s.backend_index == 0 && s.slot_index == index)
                return s;
        FAIL("no lane " << index);
        return slots.front();
    };
    CHECK(find(0).multi_color_hexes == "#202020,#F0F0F0");
    CHECK(find(0).color_rgb == 0x202020u);
    CHECK_FALSE(find(0).translucent);
    CHECK(find(1).translucent);
    // Nothing may be mapped onto an empty lane, though its assignment stays.
    CHECK(find(2).is_empty);
    CHECK(find(2).material == "ASA-GF");
    CHECK(find(3).ghost);
    CHECK_FALSE(find(4).ghost);

    // The noun is the backend's: the mock simulates Happy Hare, AFC says Lane.
    CHECK(find(0).noun == helix::ui::LaneNoun::Gate);
    mock_ptr->stop();
    auto afc = std::make_unique<AfcAvailableSlotsHelper>();
    afc->seed_one_slot();
    ams.set_backend(std::move(afc));
    const auto afc_slots = ams.collect_available_slots();
    REQUIRE_FALSE(afc_slots.empty());
    CHECK(afc_slots.front().noun == helix::ui::LaneNoun::Lane);

    ams.clear_backends();
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "clear_backends returns every backend subject to its default",
                 "[ams][ams_state][multi-printer]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<AmsBackendMock>(4);
    auto* mock_ptr = mock.get();
    mock_ptr->set_operation_delay(0);
    ams.set_backend(std::move(mock));
    mock_ptr->start();
    ams.sync_from_backend();
    REQUIRE(lv_subject_get_int(ams.get_ams_type_subject()) != static_cast<int>(AmsType::NONE));
    REQUIRE(lv_subject_get_int(ams.get_slot_count_subject()) == 4);
    REQUIRE(lv_subject_get_int(ams.get_slot_color_subject(0)) !=
            static_cast<int>(kAmsDefaultSlotColor));
    REQUIRE(std::string(lv_subject_get_string(ams.get_ams_system_name_subject())) != "");
    // The logo flag says whether there is a logo path for the header to show.
    const auto* logo =
        static_cast<const char*>(lv_subject_get_pointer(ams.get_ams_system_logo_subject()));
    REQUIRE((logo != nullptr && logo[0] != '\0'));
    CHECK(lv_subject_get_int(ams.get_ams_system_has_logo_subject()) == 1);
    const int slots_version = lv_subject_get_int(ams.get_slots_version_subject());
    // Engaged on the departing backend, so the clear has a bypass to drop.
    // The mock refuses bypass over loaded filament, so it unloads first.
    REQUIRE(mock_ptr->unload_active_filament().success());
    mock_ptr->wait_for_operation_thread();
    REQUIRE(mock_ptr->enable_bypass().success());
    ams.sync_from_backend();
    REQUIRE(lv_subject_get_int(ams.get_bypass_active_subject()) == 1);

    mock_ptr->stop();
    ams.clear_backends();

    CHECK(lv_subject_get_int(ams.get_ams_type_subject()) == static_cast<int>(AmsType::NONE));
    CHECK(lv_subject_get_int(ams.get_is_filament_system_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_is_tool_changer_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_backend_count_subject()) == 0);
    // A slot count left behind keeps the home grid's Multi-Filament card up.
    CHECK(lv_subject_get_int(ams.get_slot_count_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_supports_bypass_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_bypass_active_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_current_slot_subject()) == -1);
    CHECK(lv_subject_get_int(ams.get_pending_target_slot_subject()) == -1);
    CHECK(lv_subject_get_int(ams.get_current_tool_subject()) == -1);
    CHECK(lv_subject_get_int(ams.get_ams_action_subject()) == static_cast<int>(AmsAction::IDLE));
    CHECK(lv_subject_get_int(ams.get_filament_loaded_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_toolchange_visible_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_dryer_supported_subject()) == 0);
    CHECK(lv_subject_get_int(ams.get_path_filament_segment_subject()) ==
          static_cast<int>(PathSegment::NONE));
    CHECK(std::string(lv_subject_get_string(ams.get_ams_system_name_subject())).empty());
    CHECK(lv_subject_get_pointer(ams.get_ams_system_logo_subject()) == nullptr);
    CHECK(lv_subject_get_int(ams.get_ams_system_has_logo_subject()) == 0);
    CHECK(std::string(lv_subject_get_string(ams.get_current_material_text_subject())) == "---");
    CHECK(lv_subject_get_int(ams.get_current_has_material_subject()) == 0);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(lv_subject_get_int(ams.get_slot_color_subject(i)) ==
              static_cast<int>(kAmsDefaultSlotColor));
        CHECK(lv_subject_get_int(ams.get_slot_status_subject(i)) ==
              static_cast<int>(SlotStatus::UNKNOWN));
        CHECK(std::string(lv_subject_get_string(ams.get_slot_material_subject(i))).empty());
    }
    // Lane widgets redraw from the version, so the clear must announce itself.
    CHECK(lv_subject_get_int(ams.get_slots_version_subject()) != slots_version);
    ams.deinit_subjects();
}

TEST_CASE_METHOD(LVGLTestFixture, "a system with no logo leaves the header's logo flag off",
                 "[ams][ams_state]") {
    // A tool changer is a set of heads, no branded unit.
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto changer = std::make_unique<helix::test::ToolChangerHelper>(4);
    changer->feed_status("ready", 0);
    auto* changer_ptr = changer.get();
    ams.set_backend(std::move(changer));
    ams.sync_from_backend();
    const auto* logo =
        static_cast<const char*>(lv_subject_get_pointer(ams.get_ams_system_logo_subject()));
    REQUIRE((logo == nullptr || logo[0] == '\0'));
    CHECK(lv_subject_get_int(ams.get_ams_system_has_logo_subject()) == 0);
    changer_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}
