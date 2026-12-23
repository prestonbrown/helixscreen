// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_filament_mapping_visibility.cpp
 * @brief FilamentMappingCard::should_show(): any used tool on a multi-tool printer, 2+ on a
 *        single extruder, never a single lane under bypass. Whether the backend can edit its
 *        mapping does not matter. With no filament system the card shows the loaded spool.
 */

#include "ui_filament_mapping_card.h"

#include "../mapping_card_render_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/mock_bypass.h"
#include "../test_helpers/u1_wire.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "printer_discovery.h"
#include "tool_state.h"

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::FilamentMappingCard;

namespace {

/// One AMS slot and one extruder, so neither half of the multi-tool test holds, whatever an
/// earlier case left in the ToolState singleton.
struct SingleExtruderMappingCardFixture : MappingCardRenderFixture {
    SingleExtruderMappingCardFixture() : MappingCardRenderFixture(/*slot_count=*/1) {
        helix::ToolState::instance().deinit_subjects();
        helix::ToolState::instance().init_subjects(false);
        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed", "gcode_move"}));
        helix::ToolState::instance().init_tools(hw);
        REQUIRE(helix::ToolState::instance().tool_count() == 1);
        REQUIRE_FALSE(helix::ToolState::instance().is_multi_tool());
    }

    ~SingleExtruderMappingCardFixture() override {
        helix::ToolState::instance().deinit_subjects();
    }
};

/// A single extruder with no filament system at all: no AMS backend, one tool,
/// and whatever external spool record the test writes.
struct NoFilamentSystemCardFixture : LVGLUITestFixture {
    FilamentMappingCard card;
    lv_obj_t* card_widget = nullptr;
    lv_obj_t* rows = nullptr;

    NoFilamentSystemCardFixture() {
        auto& ams = AmsState::instance();
        ams.init_subjects(false);
        ams.clear_backends();
        ams.clear_external_spool_info();
        helix::ToolState::instance().deinit_subjects();
        helix::ToolState::instance().init_subjects(false);
        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed", "gcode_move"}));
        helix::ToolState::instance().init_tools(hw);
        REQUIRE_FALSE(ams.is_available());
        REQUIRE_FALSE(helix::ToolState::instance().has_multiple_toolheads());

        card_widget = lv_obj_create(test_screen());
        rows = lv_obj_create(card_widget);
        FilamentMappingCard::init_subjects();
        lv_xml_create(rows, "filament_chip_row", nullptr);
        card.create(card_widget, rows, lv_obj_create(card_widget));
    }

    ~NoFilamentSystemCardFixture() override {
        AmsState::instance().clear_external_spool_info();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().deinit_subjects();
        helix::ToolState::instance().deinit_subjects();
    }

    static void load(const char* material, uint32_t rgb) {
        helix::SlotInfo spool;
        spool.material = material;
        spool.color_rgb = rgb;
        spool.status = helix::SlotStatus::LOADED;
        helix::AmsStateTestAccess::seed_external_spool(spool);
    }
};

using Chip = MappingCardRenderFixture;

} // namespace

TEST_CASE_METHOD(NoFilamentSystemCardFixture,
                 "No filament system: chips judge the loaded spool, then ask for a swap",
                 "[filament_mapping][visibility][loaded]") {
    struct Expect {
        const char* material;
        int severity;
        int slot_state; ///< 1 loaded dot, 3 swap, 4 question mark; -1 not stated
    };
    struct Row {
        const char* loaded; ///< nullptr: the loaded filament is unknown
        uint32_t rgb;
        std::optional<std::set<int>> used;
        std::vector<std::string> colors, materials;
        std::vector<Expect> chips;
    };
    const Row row = GENERATE(values<Row>({
        {"PLA", 0xFF0000, std::nullopt, {"#FF0000"}, {"PLA"}, {{"PLA", 0, 1}}},
        {"PLA", 0x00FF00, std::nullopt, {"#00FF00"}, {"PETG"}, {{"PETG", 2, -1}}},
        {nullptr, 0, std::nullopt, {"#00FF00"}, {"PETG"}, {{"PETG", 0, 4}}},
        // Nothing is loaded for a swap yet, so PETG is not judged against PLA.
        {"PLA",
         0xFF0000,
         std::set<int>{1, 2},
         {"#000000", "#FF0000", "#0000FF"},
         {"ABS", "PLA", "PETG"},
         {{"PLA", 0, -1}, {"PETG", 0, 3}}},
    }));
    CAPTURE(row.chips[0].material, row.chips[0].severity, row.chips.size());
    if (row.loaded)
        load(row.loaded, row.rgb);
    card.set_used_tools(row.used);
    card.update(row.colors, row.materials);
    REQUIRE(card.should_show());
    CHECK(card.shows_loaded());
    CHECK(card.get_mappings().empty());
    REQUIRE(Chip::chip_count() == static_cast<int>(row.chips.size()));
    for (int i = 0; i < Chip::chip_count(); ++i) {
        CAPTURE(i);
        CHECK(Chip::chip_string(i, "_material") == row.chips[i].material);
        CHECK(Chip::chip_string(i, "_slot").empty());
        CHECK(Chip::chip_int(i, "_severity") == row.chips[i].severity);
        if (row.chips[i].slot_state >= 0)
            CHECK(Chip::chip_int(i, "_slot_state") == row.chips[i].slot_state);
    }

    // A tap has nothing to open: no lane to pick.
    lv_obj_t* chip = lv_obj_find_by_name(rows, "filament_chip_0");
    REQUIRE(chip != nullptr);
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    CHECK_FALSE(card.slot_picker().is_visible());

    // A blocked chip follows a spool edit.
    if (row.chips[0].severity == 2) {
        load(row.chips[0].material, row.rgb);
        card.refresh_slot_data();
        CHECK(Chip::chip_int(0, "_severity") == 0);
    }
    process_lvgl(100);
}

TEST_CASE_METHOD(NoFilamentSystemCardFixture,
                 "No filament system: a file naming no material shows no card",
                 "[filament_mapping][visibility][loaded]") {
    load("PLA", 0xFF0000);
    card.update({"#FF0000"}, {""});
    CHECK_FALSE(card.should_show());
    // Only the used tools count: an unused tool's material is not the file's.
    card.set_used_tools(std::set<int>{0});
    card.update({"#FF0000", "#00FF00"}, {"", "PLA"});
    CHECK_FALSE(card.should_show());
    process_lvgl(100);
}

TEST_CASE_METHOD(NoFilamentSystemCardFixture,
                 "A filament system arriving seeds the card; one leaving clears its mappings",
                 "[filament_mapping][visibility][loaded]") {
    load("PLA", 0xFF0000);
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    REQUIRE(card.should_show());
    REQUIRE(card.shows_loaded());
    REQUIRE(card.get_mappings().empty());

    auto& ams = AmsState::instance();
    auto owned = std::make_unique<helix::AmsBackendMock>(2);
    helix::AmsBackendMock* const backend = owned.get();
    backend->set_operation_delay(0);
    ams.set_backend(std::move(owned));
    backend->start();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(ams.is_available());

    int changed = 0;
    card.set_on_mappings_changed([&changed] { ++changed; });
    card.refresh_slot_data();
    REQUIRE(card.should_show());
    CHECK_FALSE(card.shows_loaded());
    const auto mappings = card.get_mappings();
    REQUIRE(mappings.size() == 2);
    CHECK_FALSE(card.get_available_slots().empty());
    CHECK(changed == 1);
    // Seeded onto the mock's lanes, so neither chip is the red no-lane state.
    REQUIRE(Chip::chip_count() == 2);
    CHECK(Chip::chip_int(0, "_slot_state") != 0);
    CHECK(Chip::chip_int(1, "_slot_state") != 0);
    CHECK_FALSE(Chip::chip_string(0, "_slot").empty());

    helix::ui::UpdateQueue::instance().drain();
    backend->stop();
    ams.clear_backends();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(ams.is_available());
    card.refresh_slot_data();
    REQUIRE(card.should_show());
    CHECK(card.shows_loaded());
    CHECK(card.get_mappings().empty());
    CHECK(card.get_available_slots().empty());
    process_lvgl(100);
}

namespace {

/// The card rendered over a real U1 rather than the mock.
struct U1MappingCardFixture : LVGLUITestFixture {
    helix::ui::FilamentMappingCard card;
    /// Declared after the card, so the AMS is removed before the card goes.
    helix::test::ScopedU1Ams ams;

    U1MappingCardFixture() {
        lv_obj_t* card_widget = lv_obj_create(test_screen());
        lv_obj_t* rows = lv_obj_create(card_widget);
        lv_obj_t* warning = lv_obj_create(card_widget);
        helix::ui::FilamentMappingCard::init_subjects();
        lv_xml_create(rows, "filament_chip_row", nullptr);
        card.create(card_widget, rows, warning);
    }
};

} // namespace

TEST_CASE_METHOD(U1MappingCardFixture, "Card shows on a backend whose mapping is not editable",
                 "[filament_mapping][visibility][snapmaker]") {
    // The U1 remaps through its pre-print send, so the pick IS honored while no
    // tool->slot table is written and owns_tool_mapping_table() is false.
    // should_show() reads neither: card visibility is decided by the tools the
    // file uses, not by what the backend can remap.
    REQUIRE(ams.backend().requires_preprint_send());
    REQUIRE_FALSE(ams.backend().owns_tool_mapping_table());
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    CHECK(card.should_show());
    CHECK(MappingCardRenderFixture::chip_count() == 2);
    process_lvgl(100);
}

TEST_CASE_METHOD(MappingCardRenderFixture, "Card hides a single-lane print while bypass is engaged",
                 "[filament_mapping][visibility]") {
    // With bypass engaged a single-tool print takes filament from the external
    // spool, so offering a lane mapping claims something the print will not do.
    REQUIRE(helix::test::unload_for_bypass(*mock));
    REQUIRE(mock->enable_bypass().success());
    REQUIRE(mock->is_bypass_active());
    card.update({"#FF0000"}, {"PLA"});
    CHECK_FALSE(card.should_show());
    // A printer with a filament system never falls back to the loaded chips.
    CHECK_FALSE(card.shows_loaded());
    process_lvgl(100);
}

TEST_CASE("Card shows any tool on a multi-tool printer, two or more on a single extruder",
          "[filament_mapping][visibility]") {
    struct Row {
        const char* name;
        bool single_extruder;
        std::optional<std::set<int>> used;
        std::vector<std::string> colors, materials;
        bool shows;
    };
    const Row row = GENERATE(values<Row>({
        {"multi-tool, one tool", false, std::set<int>{0}, {"#FF0000"}, {"PLA"}, true},
        // An explicit empty set is "no answer", not zero tools.
        {"multi-tool, empty used set",
         false,
         std::set<int>{},
         {"#FF0000", "#00FF00"},
         {"PLA", "PETG"},
         true},
        {"single extruder, one tool", true, std::nullopt, {"#FF0000"}, {"PLA"}, false},
        // A manual-swap multi-color file.
        {"single extruder, two tools",
         true,
         std::nullopt,
         {"#FF0000", "#00FF00"},
         {"PLA", "PETG"},
         true},
    }));
    CAPTURE(row.name);
    const std::unique_ptr<MappingCardRenderFixture> fx =
        row.single_extruder ? std::make_unique<SingleExtruderMappingCardFixture>()
                            : std::make_unique<MappingCardRenderFixture>();
    fx->card.set_used_tools(row.used);
    fx->card.update(row.colors, row.materials);
    CHECK(fx->card.should_show() == row.shows);
    CHECK_FALSE(fx->card.shows_loaded());
    if (row.shows)
        CHECK(MappingCardRenderFixture::chip_count() == static_cast<int>(row.colors.size()));
    fx->process_lvgl(100);
}
