// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_material_temps_chamber.cpp
 * @brief The Material Temperatures edit view: its chamber column and the bounds
 *        saves are held to (prestonbrown/helixscreen#1263, #1615, #1619).
 *
 * The overlay edits a sparse filament::MaterialOverride; find_material()
 * folds the override into MaterialInfo, and FilamentPanel::set_material()
 * reads each temp from that result to drive
 * TemperatureController::set_target(). The material database is a property of
 * the filament: saves are held only to each field's own absolute bounds, and
 * the printer's effective ceiling is applied where a target is actually sent
 * (TemperatureController), never as a database bound.
 */

#include "ui_settings_material_temps.h"

#include "../test_fixtures.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "filament_database.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "material_settings_manager.h"
#include "panel_widget_manager.h"
#include "temperature_controller.h"
#include "test_helpers/press_wash_probe.h"
#include "test_helpers/scoped_shared_resource.h"
#include "test_helpers/temperature_controller_test_access.h"

#include <lvgl.h>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using filament::MaterialOverride;
using helix::MaterialSettingsManager;

namespace {

/// The overlay is a process-lifetime singleton whose widgets belong to
/// whichever test screen built it; XMLTestFixture gives each TEST_CASE a fresh
/// screen. Drop any instance an earlier case left behind so create() runs
/// against this case's screen (same pattern as
/// test_ams_environment_overlay_zones.cpp).
void reset_material_temps_singleton() {
    helix::ui::UpdateQueue::instance().drain();
    // destroy_all() hands back the trees its destructors may not delete inside
    // the window; they belong to this case's screen, so free them here.
    for (lv_obj_t* orphan : StaticPanelRegistry::instance().destroy_all()) {
        lv_obj_delete(orphan);
    }
    helix::ui::UpdateQueue::instance().drain();
}

lv_subject_t* set_capability(const char* name, int value) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    REQUIRE(subject != nullptr);
    lv_subject_set_int(subject, value);
    return subject;
}

/// Components the overlay's XML instantiates; each case registers them itself
/// so it runs alone as well as inside the sweep.
void register_overlay_deps(XMLTestFixture& f) {
    REQUIRE(f.register_component("header_bar"));
    REQUIRE(f.register_component("overlay_panel"));
}

lv_obj_t* find_widget(const char* name) {
    return lv_obj_find_by_name(lv_screen_active(), name);
}

bool hidden(lv_obj_t* obj) {
    return obj == nullptr || lv_obj_is_hidden(obj);
}

/// Registers a TemperatureController over this fixture's PrinterState/API as
/// the app-global shared resource — the same wiring SubjectInitializer does at
/// app boot, so get_temperature_controller() answers inside the overlay.
class ControllerScope {
  public:
    explicit ControllerScope(XMLTestFixture& f)
        : scope_(std::make_shared<helix::TemperatureController>(f.state(), &f.api())) {}

    helix::TemperatureController& controller() {
        return scope_.get();
    }

  private:
    helix_test::ScopedSharedResource<helix::TemperatureController> scope_;
};

/// Open the ABS edit view against a printer that has a chamber heater.
/// Fresh singleton + no stored override, same setup every case here needs.
void open_abs_edit_view(XMLTestFixture& f) {
    reset_material_temps_singleton();
    MaterialSettingsManager::instance().clear_override("ABS");
    set_capability("printer_has_chamber_heater", 1);
    register_overlay_deps(f);
    REQUIRE(f.register_component("material_temps_overlay"));

    auto& overlay = helix::settings::get_material_temps_overlay();
    overlay.show(lv_screen_active());
    helix::ui::UpdateQueue::instance().drain();
    overlay.handle_material_row_clicked("ABS");
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "A chamber override of zero means no chamber heat",
                 "[material_temps][chamber]") {
    MaterialSettingsManager::instance().clear_override("ABS");

    MaterialOverride ovr;
    ovr.chamber_temp = 0; // ABS defaults to 50; zero is a deliberate off
    MaterialSettingsManager::instance().set_override("ABS", ovr);

    auto mat = filament::find_material("ABS");
    REQUIRE(mat.has_value());
    CHECK(mat->chamber_temp_c == 0);

    // Optional presence, not value truthiness: a stored zero must survive the
    // get_override read so find_material above keeps applying it.
    const auto* stored = MaterialSettingsManager::instance().get_override("ABS");
    REQUIRE(stored != nullptr);
    REQUIRE(stored->chamber_temp.has_value());
    CHECK(*stored->chamber_temp == 0);

    MaterialSettingsManager::instance().clear_override("ABS");
}

// The header's back button carries ui_breakpoint style observers that
// unsubscribe from its delete event; an overlay that strips the button's
// events leaves them to fire on the next breakpoint change, into freed memory.
TEST_CASE_METHOD(XMLTestFixture, "Destroying the overlay releases its ui_breakpoint observers",
                 "[material_temps][chamber]") {
    lv_subject_t* breakpoint = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(breakpoint != nullptr);
    // The first overlay built in a process also adds the XML engine's own
    // observers for the component's <subject_expr> definitions that read
    // ui_breakpoint. They live as long as the component's scope, so the
    // baseline has to hold them: open one before measuring.
    open_abs_edit_view(*this);
    reset_material_temps_singleton();
    const uint32_t baseline = lv_ll_get_len(&breakpoint->subs_ll);

    open_abs_edit_view(*this);
    REQUIRE(lv_ll_get_len(&breakpoint->subs_ll) > baseline);

    MaterialSettingsManager::instance().clear_override("ABS");
    reset_material_temps_singleton();
    CHECK(lv_ll_get_len(&breakpoint->subs_ll) == baseline);
}

// The printer's cap is a send-time authority, not a database bound: a value
// above the cap stores as entered, and TemperatureController clamps it where
// a target is actually sent (prestonbrown/helixscreen#1615, #1619).
TEST_CASE_METHOD(XMLTestFixture, "Saving in the edit view stores what was typed, whatever the cap",
                 "[material_temps][chamber][1615][1619]") {
    using Heater = helix::HeaterType;
    struct Row {
        const char* name;
        Heater capped;
        int cap;
        const char* input;
        const char* typed;
        std::optional<int> MaterialOverride::*stored;
        int value;
    };
    const Row row = GENERATE(values<Row>({
        {"chamber above cap", Heater::Chamber, 60, "edit_chamber_temp", "90",
         &MaterialOverride::chamber_temp, 90},
        {"nozzle above cap", Heater::Nozzle, 290, "edit_nozzle_max", "350",
         &MaterialOverride::nozzle_max, 350},
        {"bed above cap", Heater::Bed, 110, "edit_bed_temp", "150", &MaterialOverride::bed_temp,
         150},
        // ABS's own nozzle default is above this ceiling and must not refuse the save.
        {"default above cap", Heater::Nozzle, 260, "edit_bed_temp", "110",
         &MaterialOverride::bed_temp, 110},
    }));
    CAPTURE(row.name);
    ControllerScope scope(*this);
    helix::TemperatureControllerTestAccess::set_max(scope.controller(), row.capped, row.cap);
    open_abs_edit_view(*this);
    REQUIRE(scope.controller().effective_keypad_max(row.capped, 500.0f) ==
            static_cast<float>(row.cap));
    REQUIRE(filament::find_material("ABS")->nozzle_max > 260);

    lv_obj_t* input = find_widget(row.input);
    REQUIRE(input != nullptr);
    lv_textarea_set_text(input, row.typed);
    helix::settings::get_material_temps_overlay().handle_save();
    helix::ui::UpdateQueue::instance().drain();

    const auto* ovr = MaterialSettingsManager::instance().get_override("ABS");
    REQUIRE(ovr != nullptr);
    CHECK(ovr->*row.stored == row.value);
    if (row.stored != &MaterialOverride::nozzle_max) {
        CHECK_FALSE(ovr->nozzle_max.has_value()); // untouched defaults: nothing to override
    }
    const auto mat = filament::find_material("ABS");
    REQUIRE(mat.has_value());
    if (row.capped == Heater::Chamber) {
        CHECK(mat->chamber_temp_c == row.value);
    }

    MaterialSettingsManager::instance().clear_override("ABS");
    reset_material_temps_singleton();
}

TEST_CASE_METHOD(XMLTestFixture,
                 "The defaults hint mentions the chamber exactly when its column is shown",
                 "[material_temps][chamber]") {
    ControllerScope scope(*this);
    const int chamber_heater = GENERATE(1, 0);
    CAPTURE(chamber_heater);

    reset_material_temps_singleton();
    MaterialSettingsManager::instance().clear_override("ABS");
    set_capability("printer_has_chamber_heater", chamber_heater);
    register_overlay_deps(*this);
    REQUIRE(register_component("material_temps_overlay"));

    auto& overlay = helix::settings::get_material_temps_overlay();
    overlay.show(lv_screen_active());
    helix::ui::UpdateQueue::instance().drain();
    overlay.handle_material_row_clicked("ABS");

    lv_obj_t* chamber_input = find_widget("edit_chamber_temp");
    REQUIRE(chamber_input != nullptr);
    REQUIRE(hidden(lv_obj_get_parent(chamber_input)) == (chamber_heater == 0));

    lv_obj_t* hint = find_widget("edit_defaults_hint");
    REQUIRE(hint != nullptr);
    const std::string text = lv_label_get_text(hint);
    // The hint was written for this material at all.
    REQUIRE(text.find("nozzle") != std::string::npos);
    CHECK((text.find("chamber") != std::string::npos) == (chamber_heater == 1));

    reset_material_temps_singleton();
}

// A chamber override stored while the printer HAD a heater must not hold the
// edit view hostage on a printer whose heater is gone: the column is hidden,
// so a cap-driven refusal would name a control the user cannot see or fix.
TEST_CASE_METHOD(XMLTestFixture, "A hidden chamber override cannot block the edit view's save",
                 "[material_temps][chamber][1615]") {
    ControllerScope scope(*this);

    MaterialOverride ovr;
    ovr.chamber_temp = 100; // above the chamber default ceiling of 80
    MaterialSettingsManager::instance().set_override("ABS", ovr);

    reset_material_temps_singleton();
    set_capability("printer_has_chamber_heater", 0);
    register_overlay_deps(*this);
    REQUIRE(register_component("material_temps_overlay"));

    auto& overlay = helix::settings::get_material_temps_overlay();
    overlay.show(lv_screen_active());
    helix::ui::UpdateQueue::instance().drain();
    overlay.handle_material_row_clicked("ABS");

    // Precondition: the chamber column really is hidden on this printer.
    lv_obj_t* chamber_input = find_widget("edit_chamber_temp");
    REQUIRE(chamber_input != nullptr);
    CHECK(hidden(lv_obj_get_parent(chamber_input)));

    // Touch one visible field so a successful save leaves a trace.
    lv_obj_t* bed_input = find_widget("edit_bed_temp");
    REQUIRE(bed_input != nullptr);
    lv_textarea_set_text(bed_input, "110");
    overlay.handle_save();
    helix::ui::UpdateQueue::instance().drain();

    const auto* saved = MaterialSettingsManager::instance().get_override("ABS");
    REQUIRE(saved != nullptr);
    REQUIRE(saved->bed_temp.has_value());
    CHECK(*saved->bed_temp == 110);
    // The hidden override survives the round-trip untouched.
    REQUIRE(saved->chamber_temp.has_value());
    CHECK(*saved->chamber_temp == 100);

    MaterialSettingsManager::instance().clear_override("ABS");
    reset_material_temps_singleton();
}

TEST_CASE_METHOD(XMLTestFixture,
                 "A material row presses with the shared wash and a tap opens its editor",
                 "[material_temps][press_wash][1297]") {
    reset_material_temps_singleton();
    register_overlay_deps(*this);
    REQUIRE(register_component("components/material_temps_row"));
    REQUIRE(register_component("material_temps_overlay"));

    auto& overlay = helix::settings::get_material_temps_overlay();
    overlay.show(lv_screen_active());
    helix::ui::UpdateQueue::instance().drain();

    // Rows are named for their material.
    lv_obj_t* row = find_widget("PLA");
    REQUIRE(row != nullptr);
    CHECK(helix::test::paints_press_wash(row));

    lv_subject_t* editing = lv_xml_get_subject(nullptr, "material_editing");
    REQUIRE(editing != nullptr);
    REQUIRE(lv_subject_get_int(editing) == 0);
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    CHECK(lv_subject_get_int(editing) == 1);

    reset_material_temps_singleton();
}
