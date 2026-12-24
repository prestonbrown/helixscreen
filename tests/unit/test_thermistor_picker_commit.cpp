// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_carousel.h"
#include "ui_component_keypad.h"
#include "ui_context_menu.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/discovery_of_objects.h"
#include "../test_helpers/keypad_reset_key.h"
#include "../test_helpers/one_line_label.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/scoped_home_layout.h"
#include "../test_helpers/thermistor_test_access.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/thermistor_widget.h"
#include "temperature_controller.h"
#include "temperature_sensor_manager.h"

#include <algorithm>
#include <array>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr const char* kSensorA = "temperature_sensor helix_test_probe_a";

constexpr const char* kSensorB = "temperature_sensor helix_test_probe_b";

/// Index of a klipper_name in the order the picker builds its rows.
int row_index_of(const std::string& klipper_name) {
    auto sensors = helix::sensors::TemperatureSensorManager::instance().get_sensors_sorted();
    for (size_t i = 0; i < sensors.size(); ++i) {
        if (sensors[i].klipper_name == klipper_name)
            return static_cast<int>(i);
    }
    return -1;
}

/// The card the picker put on screen, and the backdrop behind it.
struct OpenPicker {
    lv_obj_t* card = nullptr;
    lv_obj_t* backdrop = nullptr;
    lv_obj_t* sensor_list = nullptr;
};

OpenPicker find_open_picker(lv_obj_t* screen) {
    OpenPicker p;
    p.card = lv_obj_find_by_name(screen, "context_menu");
    if (p.card) {
        p.backdrop = lv_obj_get_parent(p.card);
        p.sensor_list = lv_obj_find_by_name(p.card, "sensor_list");
    }
    return p;
}

bool row_is_checked(lv_obj_t* row) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(row); ++i) {
        lv_obj_t* child = lv_obj_get_child(row, static_cast<int32_t>(i));
        if (lv_obj_check_type(child, &lv_checkbox_class))
            return lv_obj_has_state(child, LV_STATE_CHECKED);
    }
    return false;
}

/// Fixture that seeds two sensors and registers everything the picker XML needs.
class ThermistorPickerFixture : public XMLTestFixture {
  public:
    ThermistorPickerFixture() {
        helix::test::init_panel_widget_subjects();
        helix::ui::ContextMenu::register_shared_callbacks();
        REQUIRE(register_component("components/thermistor_picker_row"));
        REQUIRE(register_component("thermistor_configure_picker"));
        lv_xml_register_event_cb(nullptr, "thermistor_picker_row_cb",
                                 ThermistorWidget::picker_row_cb);
        helix::sensors::TemperatureSensorManager::instance().discover(
            helix::test::discovery_of({kSensorA, kSensorB}));
        REQUIRE(row_index_of(kSensorA) >= 0);
        REQUIRE(row_index_of(kSensorB) >= 0);
    }

    ~ThermistorPickerFixture() override {
        helix::ui::UpdateQueue::instance().drain();
    }
};

/// Open the configure picker on a widget bound to kSensorA only, tick kSensorB,
/// and return the picker so the caller can close it whichever way it likes.
OpenPicker open_and_tick_second_sensor(ThermistorWidget& widget, lv_obj_t* screen) {
    REQUIRE(widget.get_component_name() == "panel_widget_thermistor");

    widget.on_edit_configure();

    OpenPicker picker = find_open_picker(screen);
    REQUIRE(picker.card != nullptr);
    REQUIRE(picker.sensor_list != nullptr);

    lv_obj_t* row = lv_obj_get_child(picker.sensor_list, row_index_of(kSensorB));
    REQUIRE(row != nullptr);
    REQUIRE_FALSE(row_is_checked(row));

    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    REQUIRE(row_is_checked(row));

    return picker;
}

/// The text of the named label inside one picker row.
std::string row_text(lv_obj_t* row, const char* name) {
    lv_obj_t* label = lv_obj_find_by_name(row, name);
    return label ? lv_label_get_text(label) : std::string("<missing>");
}

/// The unit label of a tile's temp_display: its last child.
std::string unit_label_text(PanelWidgetHarnessBase& tile) {
    lv_obj_t* display = tile.child("thermistor_temp");
    REQUIRE(display != nullptr);
    const auto count = static_cast<int32_t>(lv_obj_get_child_count(display));
    REQUIRE(count > 0);
    return lv_label_get_text(lv_obj_get_child(display, count - 1));
}

std::string text_of(PanelWidgetHarnessBase& tile, const char* name) {
    lv_obj_t* label = tile.child(name);
    REQUIRE(label != nullptr);
    return lv_label_get_text(label);
}

/// A thermistor tile bound to one sensor, with a real controller behind it so
/// the gcode history shows which heater a target reached.
class ThermistorTargetFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState printer;
    MoonrakerAPI api{client, printer};
    std::shared_ptr<TemperatureController> controller{
        std::make_shared<TemperatureController>(printer, &api)};

    ThermistorTargetFixture() {
        printer.init_subjects(false);
        printer.set_klippy_state_sync(KlippyState::READY);
        PanelWidgetManager::instance().register_shared_resource<TemperatureController>(controller);
        auto& tsm = sensors::TemperatureSensorManager::instance();
        tsm.init_subjects();
        tsm.discover(helix::test::discovery_of(
            {"heater_generic filament_dryer", "temperature_sensor mcu_temp"}));
        std::array<lv_obj_t*, kUiPanelCount> panels{};
        for (auto& p : panels)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels.data());
        ui_keypad_init(lv_screen_active());
        client.clear_gcode_script_history();
    }

    ~ThermistorTargetFixture() override {
        // The keypad tree hangs off the screen; free it so the next case starts
        // with none.
        NavigationManager::instance().shutdown();
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(100);
        sensors::TemperatureSensorManager::instance().discover({});
        PanelWidgetManager::instance().unregister_shared_resource<TemperatureController>();
    }

    bool sent(const char* needle) const {
        const auto& hist = client.gcode_script_history();
        return std::any_of(hist.begin(), hist.end(), [needle](const std::string& g) {
            return g.find(needle) != std::string::npos;
        });
    }
};

/// Build the tile the way the home grid does and attach @p widget to it.
lv_obj_t* build_tile(ThermistorWidget& widget, lv_obj_t* screen) {
    auto* tile = static_cast<lv_obj_t*>(
        lv_xml_create(screen, widget.get_component_name().c_str(), widget.xml_attrs()));
    REQUIRE(tile != nullptr);
    widget.attach(tile, screen);
    helix::ui::UpdateQueue::instance().drain();
    return tile;
}

bool shown(lv_obj_t* tile, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(tile, name);
    REQUIRE(obj != nullptr);
    return !lv_obj_is_hidden(obj);
}

} // namespace

// The thermistor configure picker commits its checkboxes however it closes.
//
// The card's checkboxes ARE the edit - there is no draft state to throw away - so
// the Done button and a tap on the backdrop have to mean the same thing. They did
// not: Done applied the selection and the backdrop only dismissed, so a user who
// ticked a second sensor and then tapped outside the card lost the change with no
// indication anything had happened. Its sibling picker (print status) already
// committed on backdrop tap.
//
// Selecting a second sensor flips the widget from single to carousel mode, which
// is visible through get_component_name(), so the two paths can be compared
// without reaching into the widget's private state.

TEST_CASE_METHOD(ThermistorPickerFixture,
                 "thermistor configure picker: Done and a backdrop tap both commit and close",
                 "[thermistor][context_menu]") {
    ThermistorWidget widget("thermistor");
    widget.set_config({{"sensors", std::vector<std::string>{kSensorA}}});

    lv_obj_t* tile = lv_obj_create(test_screen());
    widget.attach(tile, test_screen());

    const bool done = GENERATE(true, false);
    CAPTURE(done);
    OpenPicker picker = open_and_tick_second_sensor(widget, test_screen());
    lv_obj_t* target = done ? lv_obj_find_by_name(picker.card, "btn_close") : picker.backdrop;
    REQUIRE(target != nullptr);
    lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);

    CHECK(widget.get_component_name() == "panel_widget_thermistor_carousel");
    CHECK(find_open_picker(test_screen()).card == nullptr);
}

// The rows are the thermistor_picker_row component, bound to subjects the
// widget fills: one row per sensor, its name and reading as text, no checkbox
// in the single-select picker and the chosen sensor highlighted.
TEST_CASE_METHOD(ThermistorPickerFixture, "thermistor sensor picker rows bind to the row subjects",
                 "[thermistor][picker_rows]") {
    REQUIRE(register_component("thermistor_sensor_picker"));
    ThermistorWidget widget("thermistor");
    widget.set_config({{"sensors", std::vector<std::string>{kSensorA}}});
    lv_obj_t* tile = lv_obj_create(test_screen());
    widget.attach(tile, test_screen());
    ThermistorTestAccess::click(widget);

    OpenPicker picker = find_open_picker(test_screen());
    REQUIRE(picker.sensor_list != nullptr);
    auto sensors = helix::sensors::TemperatureSensorManager::instance().get_sensors_sorted();
    REQUIRE(lv_obj_get_child_count(picker.sensor_list) == sensors.size());

    const int a = row_index_of(kSensorA);
    const int b = row_index_of(kSensorB);
    lv_obj_t* row_a = lv_obj_get_child(picker.sensor_list, a);
    lv_obj_t* row_b = lv_obj_get_child(picker.sensor_list, b);
    // The name label is bound to the row's subject; DOTS may cut what it draws.
    lv_subject_t* name_subject =
        lv_xml_get_subject(nullptr, ("thermistor_sel_" + std::to_string(a) + "_name").c_str());
    REQUIRE(name_subject != nullptr);
    CHECK(std::string(lv_subject_get_string(name_subject)) ==
          sensors[static_cast<size_t>(a)].display_name);
    CHECK(row_text(row_a, "row_name").rfind("Helix Test Probe", 0) == 0);
    CHECK(row_text(row_a, "row_temp") == "0\xC2\xB0"
                                         "C");
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(row_a, "row_check")));
    CHECK(lv_obj_get_style_bg_opa(row_a, LV_PART_MAIN) == 30);
    CHECK(lv_obj_get_style_bg_opa(row_b, LV_PART_MAIN) == 0);

    // A tap on a row chooses it and closes the card.
    lv_obj_send_event(row_b, LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    CHECK(find_open_picker(test_screen()).card == nullptr);
}

// Each carousel page is the thermistor_carousel_page component: its name label
// shows the sensor it was built for and its reading label follows the sensor.
TEST_CASE_METHOD(ThermistorPickerFixture, "thermistor carousel pages bind name and reading",
                 "[thermistor][picker_rows]") {
    ui_carousel_init();
    REQUIRE(register_component("components/thermistor_carousel_page"));
    REQUIRE(register_component("components/panel_widget_thermistor_carousel"));
    ThermistorWidget widget("thermistor");
    widget.set_config({{"sensors", std::vector<std::string>{kSensorA, kSensorB}},
                       {"display_mode", "carousel"},
                       {"unit_override", "kPa"}});
    auto* tile = static_cast<lv_obj_t*>(
        lv_xml_create(test_screen(), "panel_widget_thermistor_carousel", nullptr));
    REQUIRE(tile != nullptr);
    widget.attach(tile, test_screen());

    auto sensors = helix::sensors::TemperatureSensorManager::instance().get_sensors_sorted();
    // The page drops the redundant " Temperature" suffix.
    const auto name_of = [&](const char* klipper) {
        std::string name = sensors[static_cast<size_t>(row_index_of(klipper))].display_name;
        const std::string suffix = " Temperature";
        if (name.size() > suffix.size() &&
            name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0)
            name.erase(name.size() - suffix.size());
        return name;
    };
    lv_obj_t* name0 = ThermistorTestAccess::carousel_name_label(widget, 0);
    lv_obj_t* name1 = ThermistorTestAccess::carousel_name_label(widget, 1);
    REQUIRE(name0 != nullptr);
    REQUIRE(name1 != nullptr);
    CHECK(std::string(lv_label_get_text(name0)) == name_of(kSensorA));
    CHECK(std::string(lv_label_get_text(name1)) == name_of(kSensorB));

    auto& tsm = helix::sensors::TemperatureSensorManager::instance();
    lv_subject_t* temp_a = tsm.get_temp_subject(kSensorA);
    REQUIRE(temp_a != nullptr);
    lv_subject_set_int(temp_a, 427);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* temp0 = ThermistorTestAccess::carousel_temp_label(widget, 0);
    REQUIRE(temp0 != nullptr);
    // The page's unit is the widget's override, and the value is not converted.
    CHECK(std::string(lv_label_get_text(temp0)) == "42.7kPa");
    widget.detach();
}

// Both widgets exist before either tile is parsed, as the manager builds a page,
// so a subject name they shared would bind both tiles to the last one's sensor.
TEST_CASE_METHOD(ThermistorPickerFixture, "two thermistor tiles name their own sensor",
                 "[thermistor][picker_rows]") {
    REQUIRE(register_component("components/panel_widget_thermistor"));
    PanelWidgetHarness<ThermistorWidget> a(
        test_screen(), HarnessConfig{{{"sensors", json::array({kSensorA})}}, true}, "thermistor:1");
    PanelWidgetHarness<ThermistorWidget> b(
        test_screen(), HarnessConfig{{{"sensors", json::array({kSensorB})}}, true}, "thermistor:2");
    a.create_tile(test_screen());
    b.create_tile(test_screen());
    const std::string name_a = lv_label_get_text(a.child("thermistor_name"));
    CHECK_FALSE(name_a.empty());
    CHECK(name_a != lv_label_get_text(b.child("thermistor_name")));
}

// A carousel that shows every sensor can attach before discovery lists any;
// the pages must still appear once sensors arrive.
TEST_CASE_METHOD(ThermistorPickerFixture,
                 "thermistor carousel built with no sensors fills in once sensors arrive",
                 "[thermistor][picker_rows]") {
    ui_carousel_init();
    REQUIRE(register_component("components/thermistor_carousel_page"));
    REQUIRE(register_component("components/panel_widget_thermistor_carousel"));
    auto& tsm = helix::sensors::TemperatureSensorManager::instance();
    tsm.discover(helix::test::discovery_of({}));

    ThermistorWidget widget("thermistor");
    widget.set_config({{"display_mode", "carousel"}});
    auto* tile = static_cast<lv_obj_t*>(
        lv_xml_create(test_screen(), "panel_widget_thermistor_carousel", nullptr));
    REQUIRE(tile != nullptr);
    widget.attach(tile, test_screen());
    REQUIRE(ThermistorTestAccess::carousel_page_count(widget) == 0);

    tsm.discover(helix::test::discovery_of({kSensorA, kSensorB}));
    ThermistorTestAccess::bind_carousel(widget);
    CHECK(ThermistorTestAccess::carousel_page_count(widget) == 2);
    widget.detach();
}

// #939: a tile's unit_override replaces the unit text after its reading, an
// empty one draws none, and a tile without one keeps the default. The reading
// itself is never converted, and each tile keeps its own.
TEST_CASE_METHOD(ThermistorPickerFixture, "thermistor unit override relabels its own tile only",
                 "[thermistor][unit_override]") {
    REQUIRE(register_component("components/panel_widget_thermistor"));
    lv_subject_set_int(
        helix::sensors::TemperatureSensorManager::instance().get_temp_subject(kSensorA), 427);
    PanelWidgetHarness<ThermistorWidget> custom(
        test_screen(),
        HarnessConfig{{{"sensors", json::array({kSensorA})}, {"unit_override", "%"}}, true},
        "thermistor:1");
    PanelWidgetHarness<ThermistorWidget> plain(
        test_screen(), HarnessConfig{{{"sensors", json::array({kSensorA})}}, true}, "thermistor:2");
    PanelWidgetHarness<ThermistorWidget> hidden(
        test_screen(),
        HarnessConfig{{{"sensors", json::array({kSensorA})}, {"unit_override", ""}}, true},
        "thermistor:3");
    custom.create_tile(test_screen());
    plain.create_tile(test_screen());
    hidden.create_tile(test_screen());

    CHECK(unit_label_text(custom) == "%");
    CHECK(unit_label_text(plain) == "\xC2\xB0"
                                    "C");
    CHECK(unit_label_text(hidden).empty());
    CHECK(text_of(custom, "thermistor_unavailable") == "--%");
    CHECK(text_of(plain, "thermistor_unavailable") == "--\xC2\xB0"
                                                      "C");
    for (auto* tile : {&custom, &plain, &hidden}) {
        lv_obj_t* reading = lv_obj_get_child(tile->child("thermistor_temp"), 0);
        CHECK(std::string(lv_label_get_text(reading)) == "42.7");
    }

    // Set at runtime, and dropped again back to the default.
    custom.widget().set_unit_override(std::string("PSI"));
    CHECK(unit_label_text(custom) == "PSI");
    CHECK(unit_label_text(plain) == "\xC2\xB0"
                                    "C");
    custom.widget().set_unit_override(std::nullopt);
    CHECK(unit_label_text(custom) == "\xC2\xB0"
                                     "C");
}

// The override lives in the instance's stored config, so it survives the
// layout being reloaded from disk, and only the tile it was set on has it.
TEST_CASE_METHOD(ThermistorPickerFixture, "thermistor unit override persists per instance",
                 "[thermistor][unit_override]") {
    using helix::test::ScopedHomeLayout;
    const auto placed = [](const char* id, int col) {
        return json{{"id", id}, {"enabled", true}, {"col", col}, {"row", 0}};
    };
    ScopedHomeLayout layout(json::array({placed("thermistor:1", 0), placed("thermistor:2", 2)}));
    auto& mgr = PanelWidgetManager::instance();
    const auto reload_stored = [&](const char* id) {
        mgr.clear_panel_config("home");
        mgr.get_widget_config("home").mark_dirty();
        return mgr.get_widget_config("home").get_widget_config(id);
    };

    {
        ThermistorWidget first("thermistor:1");
        first.set_panel_id("home");
        first.set_config({{"sensors", json::array({kSensorA})}});
        first.set_unit_override(std::string("kPa"));
        ThermistorWidget second("thermistor:2");
        second.set_panel_id("home");
        second.set_config({{"sensors", json::array({kSensorB})}});
        second.select_icon("heater"); // a save of the other tile keeps it off that one
    }

    const json stored = reload_stored("thermistor:1");
    CHECK(stored.value("unit_override", std::string("<none>")) == "kPa");
    CHECK_FALSE(reload_stored("thermistor:2").contains("unit_override"));

    ThermistorWidget restarted("thermistor:1");
    restarted.set_panel_id("home");
    restarted.set_config(stored);
    REQUIRE(restarted.unit_override().has_value());
    CHECK(*restarted.unit_override() == "kPa");

    restarted.set_unit_override(std::nullopt);
    CHECK_FALSE(reload_stored("thermistor:1").contains("unit_override"));
}

// The configure card shows the unit; its row opens a text dialog whose answer
// becomes the override, and Default drops it.
TEST_CASE_METHOD(ThermistorPickerFixture, "thermistor configure card edits the unit",
                 "[thermistor][unit_override]") {
    REQUIRE(register_component("text_entry_modal"));
    lv_xml_register_event_cb(nullptr, "thermistor_unit_row_cb", ThermistorWidget::unit_row_cb);
    lv_xml_register_event_cb(nullptr, "thermistor_unit_reset_cb", ThermistorWidget::unit_reset_cb);
    ThermistorWidget widget("thermistor");
    widget.set_config({{"sensors", std::vector<std::string>{kSensorA}}});
    widget.attach(lv_obj_create(test_screen()), test_screen());

    widget.on_edit_configure();
    OpenPicker picker = find_open_picker(test_screen());
    REQUIRE(picker.card != nullptr);
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(picker.card, "unit_value"))) ==
          "\xC2\xB0"
          "C");
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(picker.card, "unit_reset")));

    lv_obj_send_event(lv_obj_find_by_name(picker.card, "unit_row"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    CHECK(find_open_picker(test_screen()).card == nullptr);
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    lv_obj_t* input = lv_obj_find_by_name(dialog, "text_entry_input");
    REQUIRE(input != nullptr);
    lv_textarea_set_text(input, "PSI");
    lv_obj_send_event(lv_obj_find_by_name(dialog, "btn_primary"), LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    REQUIRE(widget.unit_override().has_value());
    CHECK(*widget.unit_override() == "PSI");

    widget.on_edit_configure();
    picker = find_open_picker(test_screen());
    REQUIRE(picker.card != nullptr);
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(picker.card, "unit_value"))) == "PSI");
    lv_obj_t* reset = lv_obj_find_by_name(picker.card, "unit_reset");
    REQUIRE_FALSE(lv_obj_is_hidden(reset));
    lv_obj_send_event(reset, LV_EVENT_CLICKED, nullptr);
    CHECK_FALSE(widget.unit_override().has_value());
    CHECK(lv_obj_is_hidden(reset));
    lv_obj_send_event(picker.backdrop, LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    widget.detach();
    ModalStack::instance().clear();
}

TEST_CASE_METHOD(ThermistorTargetFixture,
                 "Thermistor tile: a tap on a heater sets that heater's target",
                 "[thermistor][heater_generic]") {
    ThermistorWidget widget("thermistor_target_test");
    widget.set_config({{"sensors", {"heater_generic filament_dryer"}}});

    ThermistorTestAccess::click(widget);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(ui_keypad_is_visible());
    CHECK_FALSE(helix::test::keypad_reset_key_shown()); // a free target has no default

    ThermistorTestAccess::keypad_confirm(55.0f);
    CHECK(sent("SET_HEATER_TEMPERATURE HEATER=filament_dryer TARGET=55"));
}

TEST_CASE_METHOD(ThermistorTargetFixture,
                 "Thermistor tile: a reading for a reported sensor, -- for a missing one",
                 "[thermistor][heater_generic]") {
    struct Row {
        const char* id;
        const char* sensor;
        bool reported;
    };
    const Row row = GENERATE(Row{"thermistor_missing_test", "temperature_sensor gone", false},
                             Row{"thermistor_present_test", "temperature_sensor mcu_temp", true});
    CAPTURE(row.sensor);
    ThermistorWidget widget(row.id);
    widget.set_config({{"sensors", {row.sensor}}});
    lv_obj_t* tile = build_tile(widget, test_screen());

    CHECK(shown(tile, "thermistor_unavailable") != row.reported);
    CHECK(shown(tile, "thermistor_temp") == row.reported);

    widget.detach();
    lv_obj_delete(tile);
}
