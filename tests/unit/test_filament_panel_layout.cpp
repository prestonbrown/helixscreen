// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"
#include "ui_button.h"
#include "ui_panel_filament.h"
#include "ui_temperature_utils.h"

#include "../../include/moonraker_client_mock.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../test_helpers/label_fits.h"
#include "../test_helpers/scoped_geometry.h"
#include "../test_helpers/scoped_int_subject.h"
#include "ams_state.h"
#include "config.h"
#include "filament_database.h"
#include "moonraker_api.h"
#include "preset_materials.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "tool_state.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// FilamentPanel's chamber heater is the one PrinterState resolved, the
//        same heater TemperatureController sends to.
//
// Cool Down's default gcode and a material's chamber target are where the panel
// asks whether the printer has a chamber heater.

using TA = helix::ui::FilamentPanelTestAccess;

namespace {

/// Discovery lands with these objects under this chamber heater assignment.
void discover(helix::PrinterState& state, MoonrakerClientMock& client,
              const char* heater_assignment, const std::vector<const char*>& objects) {
    helix::SettingsManager::instance().set_chamber_heater_assignment(heater_assignment);
    helix::PrinterDiscovery hw;
    nlohmann::json list = nlohmann::json::array();
    for (const char* object : objects) {
        list.push_back(object);
    }
    hw.parse_objects(list);
    state.set_hardware(std::move(hw));
    state.set_klippy_state_sync(helix::KlippyState::READY);
    client.clear_gcode_script_history();
}

bool sent(const MoonrakerClientMock& client, const std::string& fragment) {
    for (const auto& gcode : client.gcode_script_history()) {
        if (gcode.find(fragment) != std::string::npos) {
            return true;
        }
    }
    return false;
}

/// A FilamentPanel over a mock printer, so the gcode Cool Down sends is observable.
struct ChamberPanelHarness {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};
    std::unique_ptr<FilamentPanel> panel;

    ChamberPanelHarness() {
        ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);
        state.init_subjects(false);
        panel = std::make_unique<FilamentPanel>(state, &api);
        panel->init_subjects();
    }

    ~ChamberPanelHarness() {
        panel.reset();
        helix::AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
        helix::SettingsManager::instance().set_chamber_heater_assignment("auto");
    }
};

/// A FilamentPanel with the REAL shipped presets/k2.json applied to a real
/// Config, so Cool Down's gcode reflects the preset's persisted
/// default_macros.cooldown the way an installed printer's does, not just
/// FilamentPanel's own in-memory fallback.
struct K2PresetCooldownHarness {
    helix::Config config;
    std::string temp_dir;
    std::string saved_config_dir_;
    std::string saved_data_dir_;
    bool had_config_dir_ = false;
    bool had_data_dir_ = false;
    helix::Config* saved_instance_ = nullptr;

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    MoonrakerAPI api{client, state};
    std::unique_ptr<FilamentPanel> panel;

    K2PresetCooldownHarness() {
        namespace fs = std::filesystem;
        temp_dir =
            (fs::temp_directory_path() / ("test_k2_cooldown_" + std::to_string(getpid()))).string();
        fs::create_directories(temp_dir + "/presets");

        if (const char* prev = std::getenv("HELIX_CONFIG_DIR")) {
            saved_config_dir_ = prev;
            had_config_dir_ = true;
        }
        if (const char* prev = std::getenv("HELIX_DATA_DIR")) {
            saved_data_dir_ = prev;
            had_data_dir_ = true;
        }
        setenv("HELIX_CONFIG_DIR", temp_dir.c_str(), 1);
        setenv("HELIX_DATA_DIR", temp_dir.c_str(), 1);

        fs::path shipped = fs::current_path() / "assets" / "config" / "presets" / "k2.json";
        INFO("reading " << shipped.string() << " (tests must run from the repo root)");
        REQUIRE(fs::exists(shipped));
        std::error_code ec;
        fs::copy_file(shipped, fs::path(temp_dir) / "presets" / "k2.json",
                      fs::copy_options::overwrite_existing, ec);
        REQUIRE_FALSE(ec);

        helix::ConfigTestAccess::path(config) = temp_dir + "/settings.json";
        helix::ConfigTestAccess::active_printer_id(config) = "default";
        helix::ConfigTestAccess::data(config) = {
            {"active_printer_id", "default"},
            {"printers",
             {{"default", {{"moonraker_host", "127.0.0.1"}, {"wizard_completed", false}}}}}};

        REQUIRE(config.apply_preset_file("k2"));

        saved_instance_ = helix::ConfigTestAccess::instance_ref();
        helix::ConfigTestAccess::instance_ref() = &config;

        ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);
        state.init_subjects(false);
        panel = std::make_unique<FilamentPanel>(state, &api);
        panel->init_subjects();
    }

    ~K2PresetCooldownHarness() {
        panel.reset();
        helix::AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
        helix::SettingsManager::instance().set_chamber_heater_assignment("auto");

        helix::ConfigTestAccess::instance_ref() = saved_instance_;

        namespace fs = std::filesystem;
        fs::remove_all(temp_dir);
        if (had_config_dir_) {
            setenv("HELIX_CONFIG_DIR", saved_config_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_CONFIG_DIR");
        }
        if (had_data_dir_) {
            setenv("HELIX_DATA_DIR", saved_data_dir_.c_str(), 1);
        } else {
            unsetenv("HELIX_DATA_DIR");
        }
    }
};

/// The first preset slot whose material asks for a heated chamber.
int first_slot_with_chamber_temp() {
    for (int slot = 0; slot < helix::presets::kPresetCount; ++slot) {
        auto material = filament::find_material(helix::presets::name(slot));
        if (material && material->chamber_temp_c > 0) {
            return slot;
        }
    }
    return -1;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Cool Down and a material's chamber target use the heater PrinterState resolved",
                 "[filament][chamber]") {
    const int slot = first_slot_with_chamber_temp();
    REQUIRE(slot >= 0);
    const auto material = filament::find_material(helix::presets::name(slot));
    REQUIRE(material);
    struct Row {
        const char* assignment;
        const char* object;
        const char* heater;
        bool used;
    };
    const Row row = GENERATE(values<Row>({
        // An assigned heater no chamber keyword names.
        {"heater_generic ptc_heater", "heater_generic ptc_heater", "ptc_heater", true},
        // Never a heater the printer is set not to use.
        {"none", "heater_generic chamber", "chamber", false},
    }));
    CAPTURE(row.assignment);
    ChamberPanelHarness h;
    discover(h.state, h.client, row.assignment, {row.object, "extruder", "heater_bed"});

    TA::handle_cooldown(*h.panel);
    REQUIRE(sent(h.client, "HEATER=heater_bed TARGET=0"));
    CHECK(sent(h.client, std::string("HEATER=") + row.heater + " TARGET=0") == row.used);

    h.panel->set_material(slot);
    int nozzle_target = 0;
    h.panel->get_temp(nullptr, &nozzle_target);
    REQUIRE(nozzle_target == material->nozzle_recommended());
    CHECK(TA::chamber_target(*h.panel) ==
          (row.used ? helix::temperature_rules::degrees_to_deci(material->chamber_temp_c) : 0));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Cool Down under the shared k2 preset heats down only what the printer has",
                 "[filament][chamber][presets]") {
    struct Row {
        const char* name;
        std::vector<const char*> objects;
        const char* saved_macro; ///< a user edit made after the preset installed
        std::vector<const char*> sent_lines;
        const char* never;
    };
    const Row row = GENERATE(values<Row>({
        // Base K2: chamber_fan is its only chamber object (docs/devel/CHAMBER_HEATER.md).
        {"base K2",
         {"temperature_fan chamber_fan", "temperature_sensor chamber_temp", "extruder",
          "heater_bed"},
         nullptr,
         {"HEATER=extruder TARGET=0", "HEATER=heater_bed TARGET=0"},
         "chamber_heater"},
        {"K2 Plus",
         {"heater_generic chamber_heater", "extruder", "heater_bed"},
         nullptr,
         {"HEATER=extruder TARGET=0", "HEATER=heater_bed TARGET=0",
          "HEATER=chamber_heater TARGET=0"},
         nullptr},
        {"user's own macro",
         {"heater_generic chamber_heater", "extruder", "heater_bed"},
         "MY_CUSTOM_COOLDOWN_MACRO",
         {"MY_CUSTOM_COOLDOWN_MACRO"},
         "HEATER="},
    }));
    CAPTURE(row.name);
    K2PresetCooldownHarness h;
    if (row.saved_macro) {
        helix::ConfigTestAccess::data(
            h.config)["printers"]["default"]["default_macros"]["cooldown"] = row.saved_macro;
    }
    discover(h.state, h.client, "auto", row.objects);
    TA::handle_cooldown(*h.panel);

    for (const char* line : row.sent_lines) {
        CAPTURE(line);
        CHECK(sent(h.client, line));
    }
    if (row.never)
        CHECK_FALSE(sent(h.client, row.never));
}

namespace {

/// One landscape size: the card as filament_panel.xml sizes it there and the least row height
/// it passes.
struct OpsSize {
    const char* what;
    int32_t screen_w;
    int32_t screen_h;
    const char* width;
    const char* height;
    const char* row_height;
    bool touch_wide; ///< the column has room for length chips a touch target wide
};

constexpr OpsSize kSizes[] = {
    {"800x480", 800, 480, "413", "287", "52", true},
    {"480x400", 480, 400, "238", "230", "48", false},
    {"480x320", 480, 320, "243", "192", "40", false},
    {"480x272", 480, 272, "250", "144", "26", false},
};

lv_obj_t* require_named(lv_obj_t* card, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(card, name);
    REQUIRE(obj != nullptr);
    return obj;
}

/// Whether @p obj sits inside the card's row named @p row.
bool in_row(lv_obj_t* obj, lv_obj_t* card, const char* row) {
    lv_obj_t* r = require_named(card, row);
    for (lv_obj_t* p = lv_obj_get_parent(obj); p != nullptr && p != card;
         p = lv_obj_get_parent(p)) {
        if (p == r) {
            return true;
        }
    }
    return false;
}

} // namespace

// Each landscape size has its own arrangement: every control stays inside the card, no shorter
// than the row height asked for, with its label whole.
TEST_CASE_METHOD(LVGLUITestFixture, "Operations controls fit the card at each landscape size",
                 "[filament][layout][slow]") {
    helix::test::ScopedIntSubject clean_shown("filament_clean_nozzle_shown", 1);
    helix::test::ScopedIntSubject single_head("target_tool_multi_head", 0);
    for (const OpsSize& s : kSizes) {
        INFO(s.what);
        helix::test::ScopedGeometry screen(s.screen_w, s.screen_h);
        const char* attrs[] = {"row_height", s.row_height, "length_height", "40",   "width",
                               s.width,      "height",     s.height,        nullptr};
        lv_obj_t* card = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "filament_operations_group", attrs));
        REQUIRE(card != nullptr);
        lv_obj_update_layout(test_screen());

        const int min_h = std::stoi(s.row_height);
        const char* touch_c = lv_xml_get_const(nullptr, "touch_target_min");
        REQUIRE(touch_c != nullptr);
        lv_area_t c;
        lv_obj_get_content_coords(card, &c);
        for (const char* name : {"btn_load", "btn_unload", "btn_purge", "btn_clean_nozzle",
                                 "extrude_length_0", "extrude_length_1", "extrude_length_2",
                                 "btn_extrude", "btn_retract", "extrude_speed_dropdown"}) {
            INFO(name);
            lv_obj_t* obj = require_named(card, name);
            REQUIRE_FALSE(lv_obj_is_hidden(obj));
            lv_area_t a;
            lv_obj_get_coords(obj, &a);
            CHECK(a.x1 >= c.x1);
            CHECK(a.x2 <= c.x2);
            CHECK(a.y1 >= c.y1);
            CHECK(a.y2 <= c.y2);
            // The speed, and Clean beside it, are as tall as the heading allows.
            const bool in_heading = in_row(obj, card, "operations_heading_row");
            CHECK(lv_area_get_height(&a) >= (in_heading ? 40 : min_h));
            if (std::string(name) == "extrude_speed_dropdown")
                continue;
            if (std::string(name).rfind("extrude_length_", 0) == 0) {
                CHECK(lv_area_get_width(&a) >= (s.touch_wide ? std::stoi(touch_c) : min_h));
            }
            // A button with no room for its label keeps its glyph alone.
            lv_obj_t* label = ui_button_get_label(obj);
            if (lv_obj_is_hidden(label)) {
                CHECK_FALSE(lv_obj_is_hidden(ui_button_get_icon(obj)));
            } else {
                helix::test::require_label_fits(label, std::string(s.what) + " " + name);
            }
        }
        lv_obj_delete(card);
    }
}

// Purge, Clean, Extrude and Retract each have a declaration per place; whichever copy a layout
// builds carries the same disabled rules.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Operations Purge, Clean, Extrude and Retract disable on every copy",
                 "[filament][layout][slow]") {
    helix::test::ScopedIntSubject clean_shown("filament_clean_nozzle_shown", 1);
    helix::test::ScopedIntSubject cold("filament_safety_warning_visible", 0);
    helix::test::ScopedIntSubject busy("filament_operation_in_progress", 0);
    helix::test::ScopedIntSubject nothing_loaded("filament_unload_disabled", 0);

    struct Layout {
        const char* what;
        int32_t w, h;
        const char* card_w;
        const char* card_h;
        int multi_head;
        const char* purge_row;
        const char* clean_row;
        const char* arrows_row;
    };
    const Layout layouts[] = {
        {"800x480", 800, 480, "413", "287", 0, "purge_clean_row", "purge_clean_row",
         "extrude_block"},
        {"800x480 toolchanger", 800, 480, "413", "206", 1, "purge_clean_row", "purge_clean_row",
         "purge_clean_row"},
        {"480x400", 480, 400, "238", "230", 0, "purge_clean_row", "purge_clean_row",
         "purge_clean_row"},
        {"480x272", 480, 272, "250", "144", 0, "filament_change_row", "operations_heading_row",
         "extrude_block"},
        {"480x272 toolchanger", 480, 272, "250", "144", 1, "filament_change_row",
         "filament_change_row", "extrude_block"},
    };
    for (const Layout& l : layouts) {
        INFO(l.what);
        helix::test::ScopedGeometry screen(l.w, l.h);
        helix::test::ScopedIntSubject heads("target_tool_multi_head", l.multi_head);
        const char* attrs[] = {"row_height", "26",     "length_height", "40",   "width",
                               l.card_w,     "height", l.card_h,        nullptr};
        lv_obj_t* card = static_cast<lv_obj_t*>(
            lv_xml_create(test_screen(), "filament_operations_group", attrs));
        REQUIRE(card != nullptr);
        lv_obj_t* purge = require_named(card, "btn_purge");
        lv_obj_t* clean = require_named(card, "btn_clean_nozzle");
        REQUIRE(in_row(purge, card, l.purge_row));
        REQUIRE(in_row(clean, card, l.clean_row));
        lv_obj_t* extrude = require_named(card, "btn_extrude");
        lv_obj_t* retract = require_named(card, "btn_retract");
        REQUIRE(in_row(extrude, card, l.arrows_row));
        REQUIRE(in_row(retract, card, l.arrows_row));

        auto disabled = [](lv_obj_t* o) { return lv_obj_has_state(o, LV_STATE_DISABLED); };
        lv_subject_t* cold_s = lv_xml_get_subject(nullptr, "filament_safety_warning_visible");
        lv_subject_t* busy_s = lv_xml_get_subject(nullptr, "filament_operation_in_progress");
        lv_subject_t* empty_s = lv_xml_get_subject(nullptr, "filament_unload_disabled");
        REQUIRE(cold_s != nullptr);
        REQUIRE(busy_s != nullptr);
        REQUIRE(empty_s != nullptr);
        struct Gates {
            int cold, busy, empty;
        };
        // Each gate alone, two together, then clear again.
        for (const Gates g :
             {Gates{0, 0, 0}, {1, 0, 0}, {0, 1, 0}, {0, 0, 1}, {1, 1, 0}, {0, 0, 0}}) {
            INFO("cold " << g.cold << " busy " << g.busy << " empty " << g.empty);
            lv_subject_set_int(cold_s, g.cold);
            lv_subject_set_int(busy_s, g.busy);
            lv_subject_set_int(empty_s, g.empty);
            CHECK(disabled(purge) == (g.cold || g.busy || g.empty));
            CHECK(disabled(clean) == (g.busy != 0));
            CHECK(disabled(extrude) == (g.cold || g.busy));
            CHECK(disabled(retract) == (g.cold || g.busy));
        }

        // Cleaning a cold nozzle is valid: with the cold-extrusion cover up,
        // a tap on Clean still reaches it.
        lv_subject_set_int(cold_s, 1);
        lv_obj_update_layout(test_screen());
        REQUIRE_FALSE(lv_obj_is_hidden(require_named(card, "safety_warning")));
        lv_area_t a;
        lv_obj_get_coords(clean, &a);
        lv_point_t center{(a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2};
        lv_obj_t* hit = lv_indev_search_obj(test_screen(), &center);
        bool reaches_clean = false;
        for (lv_obj_t* o = hit; o != nullptr; o = lv_obj_get_parent(o)) {
            reaches_clean = reaches_clean || o == clean;
        }
        CHECK(reaches_clean);
        CHECK_FALSE(disabled(clean));
        lv_subject_set_int(cold_s, 0);
        lv_obj_delete(card);
    }
}
