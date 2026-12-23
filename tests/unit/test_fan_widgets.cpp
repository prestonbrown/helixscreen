// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_fan_arc_resize.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_progress_arc.h"
#include "ui_settings_fans.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "app_globals.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "fan_gcode.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl_test_fixture.h"
#include "panel_widget_manager.h"
#include "printer_fan_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/fan_widget.h"
#include "xml_registration.h"

#include <spdlog/spdlog.h>

#include <array>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "catch_amalgamated.hpp"
#include "hv/json.hpp"

// FanSettingsOverlay rename confirmation: input resolution and revert
//
// confirm_rename() has to read the textarea belonging to the modal the overlay
// itself opened. Modals are parented to the active screen, so any other widget
// carrying the same name is reachable from the same root, and an empty name is
// a meaningful value that reverts the fan to its auto-generated name.

namespace {

constexpr const char* kFanObject = "temperature_fan soc_fan";
constexpr const char* kInputName = "fan_rename_new_name_input";

std::string fan_name_key() {
    return helix::Config::get_instance()->df() + "fans/names/" + kFanObject;
}

std::string persisted_fan_name() {
    return helix::Config::get_instance()->get<std::string>(fan_name_key(), "<unset>");
}

/// Returns the shared Config singleton's fan-name entry to its prior value, so
/// these tests cannot leak a custom name into any test that runs after them.
class ScopedFanNameKey {
  public:
    ScopedFanNameKey()
        : key_(fan_name_key()),
          original_(helix::Config::get_instance()->get<std::string>(key_, "")) {}

    ~ScopedFanNameKey() {
        helix::Config::get_instance()->set<std::string>(key_, original_);
    }

    ScopedFanNameKey(const ScopedFanNameKey&) = delete;
    ScopedFanNameKey& operator=(const ScopedFanNameKey&) = delete;

    void set(const std::string& value) const {
        helix::Config::get_instance()->set<std::string>(key_, value);
    }

  private:
    std::string key_;
    std::string original_;
};

/// The textarea inside whichever modal is currently on top of the stack.
lv_obj_t* live_modal_input() {
    lv_obj_t* top = helix::ui::modal_get_top();
    return top != nullptr ? lv_obj_find_by_name(top, kInputName) : nullptr;
}

/// No custom name, no pending rename, and the one fan discovered.
struct RenameFx : LVGLUITestFixture {
    ScopedFanNameKey name_key;
    helix::settings::FanSettingsOverlay& overlay = helix::settings::get_fan_settings_overlay();
    RenameFx() {
        name_key.set("");
        overlay.cancel_rename();
        get_printer_state().fan_state().init_fans({kFanObject});
    }
};

} // namespace

TEST_CASE_METHOD(RenameFx, "fan rename confirm reads the input of the modal it opened",
                 "[fans][rename][modal]") {
    overlay.register_callbacks();

    // A textarea carrying the modal's input name, placed on the active screen
    // ahead of the modal. lv_obj_find_by_name walks depth-first from its root
    // and returns the first match, so a whole-screen search resolves to this
    // one rather than to the modal's own input.
    lv_obj_t* decoy = lv_textarea_create(lv_screen_active());
    lv_obj_set_name(decoy, kInputName);
    lv_textarea_set_text(decoy, "Decoy Fan Name");

    overlay.handle_fan_rename(kFanObject, "Soc Fan");

    lv_obj_t* input = live_modal_input();
    REQUIRE(input != nullptr);
    REQUIRE(input != decoy);

    lv_textarea_set_text(input, "Quiet SoC Fan");
    overlay.confirm_rename();

    REQUIRE(persisted_fan_name() == "Quiet SoC Fan");

    process_lvgl(100);
}

TEST_CASE_METHOD(RenameFx, "clearing the fan rename input reverts the display name",
                 "[fans][rename][modal]") {
    overlay.register_callbacks();

    // Read the derived name rather than pinning a spelling this test does not own.
    REQUIRE(get_printer_state().fan_state().get_fans().size() == 1);
    const std::string auto_name = get_printer_state().fan_state().get_fans()[0].display_name;
    REQUIRE_FALSE(auto_name.empty());

    overlay.handle_fan_rename(kFanObject, auto_name);
    lv_obj_t* input = live_modal_input();
    REQUIRE(input != nullptr);
    lv_textarea_set_text(input, "Custom SoC Fan");
    overlay.confirm_rename();

    REQUIRE(persisted_fan_name() == "Custom SoC Fan");
    REQUIRE(get_printer_state().fan_state().get_fans()[0].display_name == "Custom SoC Fan");

    // Let the first modal's deferred delete run so the revert below is about the
    // empty name and not about which modal a lookup found.
    process_lvgl(100);

    overlay.handle_fan_rename(kFanObject, "Custom SoC Fan");
    lv_obj_t* revert_input = live_modal_input();
    REQUIRE(revert_input != nullptr);
    lv_textarea_set_text(revert_input, "");
    overlay.confirm_rename();

    // The display name is the honest observable for the revert: rename_fan
    // recomputes it from the role/auto-name rules, while the config entry only
    // records that no custom name is set.
    REQUIRE(get_printer_state().fan_state().get_fans()[0].display_name == auto_name);
    REQUIRE(persisted_fan_name().empty());

    process_lvgl(100);
}

TEST_CASE_METHOD(RenameFx,
                 "a rename opened from the Fans control screen works before Settings > Fans exists",
                 "[fans][rename][modal][2245]") {
    // Stand-ins for whatever an earlier case left under these names: the app's
    // startup registration has to install the real ones, with no overlay create.
    const auto inert = [](lv_event_t*) {};
    lv_xml_register_event_cb(nullptr, "on_fan_rename_confirm", inert);
    lv_xml_register_event_cb(nullptr, "on_fan_rename_cancel", inert);
    helix::register_xml_components();

    // What FanControlOverlay::on_fan_rename_hold does.
    overlay.handle_fan_rename(kFanObject, "Soc Fan");
    lv_obj_t* input = live_modal_input();
    REQUIRE(input != nullptr);
    lv_textarea_set_text(input, "Garage Exhaust");

    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    lv_obj_t* rename = lv_obj_find_by_name(dialog, "btn_primary");
    REQUIRE(rename != nullptr);
    lv_obj_send_event(rename, LV_EVENT_CLICKED, nullptr);

    CHECK(persisted_fan_name() == "Garage Exhaust");
    process_lvgl(100);
    CHECK(ModalStack::instance().top_dialog() == nullptr);
}

// A card with dial_container and dial_arc children, zero padding and border.
static void make_fan_card(lv_obj_t* parent, int card_w, int card_h, int container_w,
                          int container_h, lv_obj_t** out_card, lv_obj_t** out_container,
                          lv_obj_t** out_arc) {
    *out_card = lv_obj_create(parent);
    lv_obj_set_size(*out_card, card_w, card_h);
    lv_obj_set_style_pad_all(*out_card, 0, 0);
    lv_obj_set_style_border_width(*out_card, 0, 0);

    *out_container = lv_obj_create(*out_card);
    lv_obj_set_name(*out_container, "dial_container");
    lv_obj_set_size(*out_container, container_w, container_h);
    lv_obj_set_style_pad_all(*out_container, 0, 0);
    lv_obj_set_style_border_width(*out_container, 0, 0);

    *out_arc = lv_arc_create(*out_container);
    lv_obj_set_name(*out_arc, "dial_arc");
}

TEST_CASE_METHOD(LVGLTestFixture, "fan_arc_attach_auto_resize: resizes on SIZE_CHANGED",
                 "[fan][arc][resize]") {
    lv_obj_t *card, *container, *arc;
    make_fan_card(test_screen(), 200, 300, 180, 160, &card, &container, &arc);

    lv_obj_update_layout(test_screen());
    helix::ui::fan_arc_attach_auto_resize(card);

    int32_t initial_size = lv_obj_get_width(arc);
    REQUIRE(initial_size > 0);

    // Shrink the container, SIZE_CHANGED on it triggers helper resize
    lv_obj_set_size(card, 120, 200);
    lv_obj_set_size(container, 100, 100);
    lv_obj_update_layout(test_screen());
    process_lvgl(50);

    int32_t new_size = lv_obj_get_width(arc);
    REQUIRE(new_size != initial_size);           // Size should have changed
    REQUIRE(new_size == lv_obj_get_height(arc)); // Still square
}

TEST_CASE("Fan gcode generation", "[fan][gcode]") {
    struct Row {
        const char* fan;
        double percent;
        const char* command;
    };
    const Row rows[] = {
        {"fan", 100.0, "M106 S255"},
        {"fan", 50.0, "M106 S128"},
        {"fan", 0.0, "M107"},
        {"output_pin fan0", 100.0, "M106 P0 S255"},
        {"output_pin fan2", 50.0, "M106 P2 S128"},
        {"output_pin fan0", 0.0, "M107 P0"},
        {"output_pin aux_blower", 75.0, "SET_PIN PIN=aux_blower VALUE=0.75"},
        {"fan_generic aux_fan", 50.0, "SET_FAN_SPEED FAN=aux_fan SPEED=0.50"},
        {"heater_fan hotend_fan", 100.0, "SET_FAN_SPEED FAN=hotend_fan SPEED=1.00"},
        // Fractions print with two fixed decimals, so a macro comparing the text keeps matching.
        {"output_pin aux", 33.333, "SET_PIN PIN=aux VALUE=0.33"},
        {"output_pin aux", 66.666, "SET_PIN PIN=aux VALUE=0.67"},
        {"output_pin aux", 0.4, "SET_PIN PIN=aux VALUE=0.00"},
        {"output_pin aux", 150.0, "SET_PIN PIN=aux VALUE=1.50"},
        {"fan_generic aux", -10.0, "SET_FAN_SPEED FAN=aux SPEED=-0.10"},
        {"fan_generic aux", 1e7, "SET_FAN_SPEED FAN=aux SPEED=100000.00"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.fan, row.percent);
        CHECK(helix::fan_gcode(row.fan, row.percent) == row.command);
    }
}

// K2's output_pin extruder_fan is driven with the hotend heater. Fan Control
// shows it like a heater_fan, with no dial, and no command is ever built for it.
TEST_CASE("A hotend-area output_pin fan is read-only and never commanded", "[fan][gcode]") {
    using helix::FanType;
    using helix::PrinterFanState;
    for (const char* name :
         {"output_pin extruder_fan", "output_pin hotend_fan", "output_pin Heatbreak_Fan"}) {
        INFO(name);
        CHECK(PrinterFanState::classify_fan_type(name, "") == FanType::HEATER_FAN);
        CHECK_FALSE(
            PrinterFanState::is_fan_controllable(PrinterFanState::classify_fan_type(name, "")));
        CHECK(helix::fan_gcode(name, 50.0).empty());
    }
    // Other output_pin fans stay commandable.
    CHECK(PrinterFanState::classify_fan_type("output_pin aux_fan", "") == FanType::OUTPUT_PIN_FAN);
    CHECK(PrinterFanState::classify_fan_type("output_pin fan1", "") == FanType::OUTPUT_PIN_FAN);
    CHECK(helix::fan_gcode("output_pin aux_fan", 50.0) == "SET_PIN PIN=aux_fan VALUE=0.50");
}

// The fans overlay and its row render their fan marks through the <icon>
// widget (an MDI font glyph). "fan" is not a raster image, so an <lv_image
// src="fan"> spelling resolves against the image map, misses, and leaves a
// blank slot behind a warning - the shape seen in a field report.

// Each open reads the discovered fans: the empty state, the rows and their sections.
TEST_CASE_METHOD(LVGLUITestFixture, "fan settings rows show each fan's speed", "[fans][settings]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());

    auto settle = [&] {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    };
    auto& fans = get_printer_state().fan_state();
    auto& overlay = helix::settings::get_fan_settings_overlay();

    fans.init_fans({});
    REQUIRE(overlay.show(lv_screen_active()));
    settle();
    lv_obj_t* empty = lv_obj_find_by_name(lv_screen_active(), "no_fans_placeholder");
    REQUIRE(empty != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(empty));

    fans.init_fans({"fan"});
    fans.update_fan_speed("fan", 0.5);
    overlay.on_activate();
    settle();
    CHECK(lv_obj_is_hidden(empty));
    lv_obj_t* controllable = lv_obj_find_by_name(lv_screen_active(), "controllable_section");
    lv_obj_t* automatic = lv_obj_find_by_name(lv_screen_active(), "auto_section");
    REQUIRE((controllable && automatic));
    CHECK_FALSE(lv_obj_is_hidden(controllable));
    CHECK(lv_obj_is_hidden(automatic));
    lv_obj_t* list = lv_obj_find_by_name(lv_screen_active(), "controllable_fans_list");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 1);
    lv_obj_t* speed = lv_obj_find_by_name(lv_obj_get_child(list, 0), "speed_label");
    REQUIRE(speed != nullptr);
    CHECK(std::string(lv_label_get_text(speed)) == "50%");
    CHECK(lv_obj_find_by_name(lv_obj_get_child(list, 0), "fan_icon") != nullptr);

    fans.update_fan_speed("fan", 0.0);
    StaticPanelRegistry::instance().destroy_all();
    settle();
}

// Each row names its own fan, and a tap renames that fan: the row's index
// picks its fan out of both lists.
TEST_CASE_METHOD(LVGLUITestFixture, "fan settings: a tapped row renames its own fan",
                 "[fans][settings]") {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels) {
        p = lv_obj_create(lv_screen_active());
    }
    NavigationManager::instance().set_panels(panels.data());

    auto& fans = get_printer_state().fan_state();
    fans.init_fans({"fan", "fan_generic aux"});

    auto& overlay = helix::settings::get_fan_settings_overlay();
    REQUIRE(overlay.show(lv_screen_active()));
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);

    lv_obj_t* list = lv_obj_find_by_name(lv_screen_active(), "controllable_fans_list");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 2);
    lv_obj_t* row = lv_obj_get_child(list, 1);
    lv_obj_t* object = lv_obj_find_by_name(row, "object_label");
    lv_obj_t* name = lv_obj_find_by_name(row, "name_label");
    REQUIRE((object && name));
    const std::string row_object = lv_label_get_text(object);
    const std::string row_name = lv_label_get_text(name);
    CHECK((row_object == "fan" || row_object == "fan_generic aux"));
    CHECK_FALSE(row_name.empty());

    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    lv_subject_t* old_name = lv_xml_get_subject(nullptr, "fan_rename_old_name");
    REQUIRE(old_name != nullptr);
    CHECK(std::string(lv_subject_get_string(old_name)) == row_name);
    lv_obj_t* input = lv_obj_find_by_name(lv_screen_active(), "fan_rename_new_name_input");
    REQUIRE(input != nullptr);
    CHECK(std::string(lv_textarea_get_text(input)) == row_name);

    // The rename lands on the tapped row's fan.
    auto* config = helix::Config::get_instance();
    const std::string key = config->df() + "fans/names/" + row_object;
    const std::string original = config->get<std::string>(key, "");
    lv_textarea_set_text(input, "Renamed");
    overlay.confirm_rename();
    CHECK(config->get<std::string>(key, "") == "Renamed");
    config->set<std::string>(key, original);
    StaticPanelRegistry::instance().destroy_all();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
}

// A fan tile is configured from the saved layout before the printer has
// reported its fans, so the name it shows has to follow the fan list.

using namespace helix;

namespace {

std::string name_shown(PanelWidgetHarness<FanWidget>& tile) {
    lv_obj_t* label = tile.child("fan_name");
    REQUIRE(label != nullptr);
    const char* text = lv_label_get_text(label);
    return text ? text : "";
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A fan tile takes its name from the fan list",
                 "[panel_widget][fan_widget][2204]") {
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;
    PanelWidgetManager::instance().init_widget_subjects();
    auto& fans = get_printer_state().fan_state();
    REQUIRE(fans.get_fans().empty());
    const HarnessConfig config{nlohmann::json{{"fan", "fan_generic exhaust_fan"}}};

    // The saved layout names the Klipper object, and no fan is known yet.
    PanelWidgetHarness<FanWidget> early(test_screen(), config, "fan");
    CHECK(name_shown(early) == "fan_generic exhaust_fan");

    fans.init_fans({"fan", "fan_generic exhaust_fan"});
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(fans.get_fans().size() == 2);
    CHECK(name_shown(early) == "Exhaust Fan");

    // A tile attached now shows the name at once.
    PanelWidgetHarness<FanWidget> late(test_screen(), config, "fan");
    CHECK(name_shown(late) == "Exhaust Fan");

    // Configuring it offers every fan.
    late.widget().on_edit_configure();
    lv_obj_t* list = lv_obj_find_by_name(test_screen(), "fan_list");
    REQUIRE(list != nullptr);
    CHECK(lv_obj_get_child_count(list) == 2);
}

TEST_CASE("The AD5X mainboard fan is automatic; its circulation and part fans are user fans",
          "[fan][1981]") {
    using helix::FanType;
    using helix::PrinterFanState;
    CHECK(PrinterFanState::classify_fan_type("fan_generic pcb_fan", "fan_generic fanM106") ==
          FanType::CONTROLLER_FAN);
    CHECK_FALSE(PrinterFanState::is_fan_controllable(
        PrinterFanState::classify_fan_type("fan_generic pcb_fan", "")));
    // fanM106 holds the part slot, so chamber_fan is the one extra user fan.
    CHECK(PrinterFanState::count_extra_controllable_fans(
              {"heater_fan heat_fan", "fan_generic fanM106", "fan_generic pcb_fan",
               "fan_generic chamber_fan"},
              "fan_generic fanM106") == 1);
}
