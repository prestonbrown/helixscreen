// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "active_material_provider.h"
#include "active_print_media_manager.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_database.h"
#include "material_settings_manager.h"
#include "moonraker_types.h"
#include "print_cost_service.h"
#include "printer_state.h"
#include "settings_manager.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;

// Fixture that wipes MaterialSettingsManager between tests so an override
// staged in one case doesn't leak into the next. Uses public clear_override
// for each known material so we don't need friend access. Config::get_instance()
// returns nullptr in unit-test scope so save_to_config side effects no-op.
struct OverrideFixture {
    ~OverrideFixture() {
        auto& mgr = MaterialSettingsManager::instance();
        for (const char* name : {"PETG", "PLA"}) {
            if (mgr.has_override(name)) {
                mgr.clear_override(name);
            }
        }
    }
};

// Temperatures resolve per field: the user's Material Temps override, else the
// lane's own value (RFID, vendor), else the filament database (#961).
TEST_CASE_METHOD(OverrideFixture, "build_active_material: each field resolves by tier",
                 "[active_material][build][precedence]") {
    struct Row {
        const char* name;
        const char* material;
        const char* brand;
        int lane_min, lane_max, lane_bed; ///< 0 = the lane states none
        int user_min, user_max, user_bed; ///< 0 = no override
        int min, max, bed, recommended;
        const char* display;
    };
    const Row rows[] = {
        {"database", "PETG", "Polymaker", 0, 0, 0, 0, 0, 0, 230, 260, 80, 245, "Polymaker PETG"},
        {"lane temps", "PETG", "", 240, 260, 85, 0, 0, 0, 240, 260, 85, 250, "PETG"},
        {"lane min only", "PLA", "", 200, 0, 0, 0, 0, 0, 200, 220, 60, 210, "PLA"},
        {"alias", "Nylon", "", 0, 0, 0, 0, 0, 0, 250, 280, -1, 265, "Nylon"},
        {"any case", "petg", "", 0, 0, 0, 0, 0, 0, 230, 260, 80, 245, "petg"},
        {"unknown, lane temps", "Custom", "", 275, 295, 100, 0, 0, 0, 275, 295, 100, 285, "Custom"},
        {"unknown, nothing stated", "Custom", "", 0, 0, 0, 0, 0, 0, 220, 220, 60, 220, "Custom"},
        {"no material", "", "", 0, 0, 0, 0, 0, 0, 220, 220, 60, 220, "Unknown"},
        {"user min over lane", "PETG", "", 240, 255, 0, 215, 0, 0, 215, 255, 80, -1, "PETG"},
        {"user max over lane", "PETG", "", 235, 250, 78, 0, 270, 0, 235, 270, 78, -1, "PETG"},
        {"user bed over lane", "PETG", "", 0, 0, 85, 0, 0, 75, 230, 260, 75, -1, "PETG"},
    };
    auto& settings = MaterialSettingsManager::instance();
    for (const Row& row : rows) {
        INFO(row.name);
        if (settings.has_override("PETG")) {
            settings.clear_override("PETG");
        }
        filament::MaterialOverride ovr;
        if (row.user_min) {
            ovr.nozzle_min = row.user_min;
        }
        if (row.user_max) {
            ovr.nozzle_max = row.user_max;
        }
        if (row.user_bed) {
            ovr.bed_temp = row.user_bed;
        }
        if (row.user_min || row.user_max || row.user_bed) {
            settings.set_override("PETG", ovr);
        }
        SlotInfo slot;
        slot.material = row.material;
        slot.brand = row.brand;
        slot.nozzle_temp_min = row.lane_min;
        slot.nozzle_temp_max = row.lane_max;
        slot.bed_temp = row.lane_bed;
        slot.color_rgb = 0x00FF00;
        slot.spoolman_id = 42;
        slot.spoolman_filament_id = 7;
        slot.spoolman_vendor_id = 3;

        const auto result = build_active_material(slot);

        CHECK(result.material_info.nozzle_min == row.min);
        CHECK(result.material_info.nozzle_max == row.max);
        if (row.bed >= 0) {
            CHECK(result.material_info.bed_temp == row.bed);
        }
        if (row.recommended >= 0) {
            CHECK(result.material_info.nozzle_recommended() == row.recommended);
        }
        CHECK(result.display_name == row.display);
        CHECK(result.material_name == row.material);
        CHECK(result.brand == row.brand);
        CHECK(result.color_rgb == 0x00FF00);
        CHECK(result.spoolman_id == 42);
        CHECK(result.spoolman_filament_id == 7);
        CHECK(result.spoolman_vendor_id == 3);
    }
}

// The print temperature comes from the loaded spool: the catalog product picked
// for the slot (slot.catalog_id), else the lane's own temperature, else the
// middle of the material range. A user range (Material Temps) is limits: it
// clamps the temperature and never becomes one. The product is the bundled
// SUNLU "PLA+ 2.0": type PLA, prints at 220. PLA in the database is 190-220.
TEST_CASE_METHOD(OverrideFixture, "build_active_material: which temperature prints",
                 "[active_material][build][print_temp]") {
    struct Row {
        const char* name;
        bool picked;
        const char* material;
        int lane_min, lane_max, staged; ///< staged = nozzle_temp_recommended
        int user_min, user_max;
        int prints;
        int min, max; ///< resolved range, 0 = not checked
    };
    const Row rows[] = {
        {"picked product", true, "PLA", 215, 215, 0, 0, 0, 220, 215, 215},
        {"product clamped by a user range", true, "PLA", 215, 215, 0, 200, 214, 214, 200, 214},
        {"staged temp, no catalog id", false, "PLA", 215, 215, 225, 0, 0, 225, 0, 0},
        {"the lane's temp", false, "PLA", 215, 215, 0, 0, 0, 215, 0, 0},
        {"inside a user range, not its middle", false, "PLA", 215, 215, 0, 200, 240, 215, 0, 0},
        {"the lane's temp clamped", false, "PLA", 215, 215, 0, 200, 210, 210, 0, 0},
        {"a stale pick of another material", true, "PETG", 245, 245, 0, 0, 0, 245, 0, 0},
        {"nothing stated", false, "PLA", 0, 0, 0, 0, 0, 205, 0, 0},
        {"nothing stated, user range", false, "PLA", 0, 0, 0, 200, 230, 215, 0, 0},
        // A lane stating a real range states what the material can take; a
        // single number (min == max) is a setpoint.
        {"lane range holds the product", true, "PLA", 190, 215, 0, 0, 0, 215, 0, 0},
        {"lane range holds a staged temp", false, "PLA", 190, 220, 230, 0, 0, 220, 0, 0},
        {"database range holds a staged temp", false, "PLA", 0, 0, 240, 0, 0, 220, 0, 0},
    };
    auto& settings = MaterialSettingsManager::instance();
    for (const Row& row : rows) {
        INFO(row.name);
        if (settings.has_override("PLA")) {
            settings.clear_override("PLA");
        }
        if (row.user_min) {
            filament::MaterialOverride ovr;
            ovr.nozzle_min = row.user_min;
            ovr.nozzle_max = row.user_max;
            settings.set_override("PLA", ovr);
        }
        SlotInfo slot;
        slot.material = row.material;
        slot.brand = "SUNLU";
        if (row.picked) {
            slot.catalog_id = "sunlu-pla-plus-2-0";
        }
        slot.nozzle_temp_min = row.lane_min;
        slot.nozzle_temp_max = row.lane_max;
        slot.nozzle_temp_recommended = row.staged;

        const auto result = build_active_material(slot);

        CHECK(result.material_info.nozzle_recommended() == row.prints);
        if (row.min) {
            CHECK(result.material_info.nozzle_min == row.min);
            CHECK(result.material_info.nozzle_max == row.max);
        }
    }
}

// The running print's cost belongs to the running print: a new file
//        drops the last one's estimate before its own metadata arrives.

using helix::print_cost::ActivePrintCost;

namespace {

class ActivePrintCostFixture : public LVGLTestFixture {
  public:
    ActivePrintCostFixture() {
        state_.init_subjects(false);
        manager_ = std::make_unique<helix::ActivePrintMediaManager>(state_);
        ActivePrintCost::instance().init_subjects();
        helix::SettingsManager::instance().set_cost_price_per_kg("", 20.0);
    }
    ~ActivePrintCostFixture() override {
        helix::SettingsManager::instance().set_cost_price_per_kg("", 0.0);
        manager_.reset();
        helix::ui::UpdateQueue::instance().drain();
    }

  protected:
    void start_print(const std::string& filename) {
        state_.update_from_status(nlohmann::json{{"print_stats", {{"filename", filename}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static int cost_visible() {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "print_cost_visible"));
    }

    helix::PrinterState state_;
    std::unique_ptr<helix::ActivePrintMediaManager> manager_;
};

} // namespace

TEST_CASE_METHOD(ActivePrintCostFixture,
                 "ActivePrintCost: a new print drops the last print's estimate before its own "
                 "metadata arrives",
                 "[print_cost][active_print_media]") {
    auto& cost = ActivePrintCost::instance();
    start_print("a.gcode");
    FileMetadata a;
    a.filament_weight_total = 100.0;
    a.modified = 1.0;
    cost.set_file("a.gcode", a);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    cost.update(0.0, 0.5, 0.0);
    REQUIRE(cost_visible() == 1); // print A is priced

    // Print B starts; its metadata never arrives (a failed fetch, a plate-less 3MF).
    start_print("b.gcode");
    CHECK(cost_visible() == 0);

    std::string actual = "unset";
    cost.actual(60.0, 0.0, 1.0, [&actual](const std::string& text) { actual = text; });
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(actual.empty());
}
