// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_carousel.h"
#include "ui_context_menu.h"
#include "ui_icon.h"
#include "ui_user_icons.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/icon_test_images.h"
#include "../test_helpers/job_queue_overlay_test_access.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/power_device_widget_test_access.h"
#include "../test_helpers/press_wash_probe.h"
#include "../test_helpers/unique_temp_dir.h"
#include "../test_helpers/widget_in_tree.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "device_display_name.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_types.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "power_device_state.h"
#include "power_device_widget.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "sensor_state.h"
#include "theme_manager.h"
#include "tile_color.h"
#include "widget_resolution.h"

#include <filesystem>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::has_own_click_handler;
using helix::test::row_with_label;
using helix::ui::ContextMenu;

// The home power tile: following its device across a Klipper restart,
//        and the user color it paints with

#if HELIX_HAS_IMAGE_ICONS

#endif

using Access = helix::PowerDeviceWidgetTestAccess;

namespace {

constexpr uint32_t kBlue = 0x1E88E5;
constexpr const char* kPanel = "power_tile_test_panel";

uint32_t rgb(lv_color_t c) {
    return lv_color_to_u32(c) & 0xFFFFFF;
}

class PowerTileFixture : public LVGLUITestFixture {
  public:
    PowerTileFixture() {
        init_widget_registrations();
        tile_color::register_subjects();
        PowerDeviceState::instance().deinit_subjects();
        PowerDeviceState::instance().subscribe(api_);
    }
    ~PowerTileFixture() override {
        harness_.reset();
        PowerDeviceState::instance().unsubscribe(api_);
        drain();
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// A notify_power_changed frame, delivered as the WebSocket delivers it.
    void notify(const char* device, const char* status) {
        client_.dispatch_method_callback(
            "notify_power_changed",
            {{"method", "notify_power_changed"},
             {"params", nlohmann::json::array({{{"device", device}, {"status", status}}})}});
        drain();
    }

    /// The real panel_widget_power_device component with a widget attached.
    PowerDeviceWidget& make_tile(const nlohmann::json& config) {
        harness_ = std::make_unique<PanelWidgetHarness<PowerDeviceWidget>>(
            test_screen(), HarnessConfig{config}, "power_device:1");
        drain(); // the status observer delivers its first value through the queue
        return harness_->widget();
    }

    std::string status_text() {
        lv_obj_t* label = harness_->child("power_device_status");
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }
    uint32_t icon_rgb() {
        lv_obj_t* icon = harness_->child("power_icon");
        REQUIRE(icon != nullptr);
        return rgb(lv_obj_get_style_text_color(icon, LV_PART_MAIN));
    }
    uint32_t badge_rgb() {
        lv_obj_t* badge = harness_->child("power_badge");
        REQUIRE(badge != nullptr);
        return rgb(lv_obj_get_style_bg_color(badge, LV_PART_MAIN));
    }

    MoonrakerClientMock client_{MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPIMock api_{client_, get_printer_state()};
    std::unique_ptr<PanelWidgetHarness<PowerDeviceWidget>> harness_;
};

/// The color the "muted" icon variant paints, read off a scratch label.
uint32_t muted_variant_rgb(lv_obj_t* screen) {
    lv_obj_t* probe = lv_label_create(screen);
    helix::ui::icon::set_variant(probe, "muted");
    const uint32_t c = rgb(lv_obj_get_style_text_color(probe, LV_PART_MAIN));
    lv_obj_delete(probe);
    return c;
}

} // namespace

TEST_CASE_METHOD(PowerTileFixture, "Power tile: follows its device across a Klipper restart",
                 "[power_device_widget][rediscovery]") {
    const std::vector<PowerDevice> devices = {{"printer_psu", "gpio", "off", false}};
    PowerDeviceState::instance().set_devices(devices);
    make_tile({{"device", "printer_psu"}});
    REQUIRE(status_text() == "OFF");

    // notify_klippy_ready re-runs discovery with the same list; the home panel
    // keeps the tile, so the tile keeps its observer.
    PowerDeviceState::instance().set_devices(devices);

    notify("printer_psu", "on");
    CHECK(status_text() == "ON");
    notify("printer_psu", "off");
    CHECK(status_text() == "OFF");

    // An unknown status shows the Configure prompt; a known one brings the name back.
    lv_obj_t* name = harness_->child("power_device_name");
    SubjectLifetime lifetime;
    lv_subject_t* status = PowerDeviceState::instance().get_status_subject("printer_psu", lifetime);
    lv_subject_set_int(status, -1);
    drain();
    CHECK(lv_obj_is_hidden(name));
    lv_subject_set_int(status, 1);
    drain();
    CHECK_FALSE(lv_obj_is_hidden(name));
}

TEST_CASE_METHOD(PowerTileFixture, "Power tile: a user colour paints on, mutes off, spares locked",
                 "[power_device_widget][tile_color]") {
    auto& ps = get_printer_state();
    ps.init_subjects(false);
    PowerDeviceState::instance().deinit_subjects();
    PowerDeviceState::instance().set_devices({{"printer_psu", "gpio", "on", true}});
    make_tile({{"device", "printer_psu"}, {"color", kBlue}});

    // On: the chosen color.
    CHECK(icon_rgb() == kBlue);
    CHECK(badge_rgb() == kBlue);
    CHECK(rgb(lv_obj_get_style_text_color(harness_->child("power_device_status"), LV_PART_MAIN)) ==
          kBlue);

    // Off: the same hue toned toward the theme's muted text.
    notify("printer_psu", "off");
    const uint32_t muted =
        rgb(tile_color::muted(lv_color_hex(kBlue), theme_manager_get_color("text_muted")));
    CHECK(muted != kBlue);
    CHECK(icon_rgb() == muted);
    CHECK(badge_rgb() == muted);

    // Locked while a job holds the machine: today's locked look, color or not.
    notify("printer_psu", "on");
    ps.print_state().set_print_start_state(helix::PrintStartPhase::BED_MESH, "", 0);
    drain();
    REQUIRE(status_text() == "LOCKED");
    CHECK(icon_rgb() == muted_variant_rgb(test_screen()));
    CHECK(badge_rgb() == rgb(theme_manager_get_color("text_muted")));

    ps.print_state().reset_print_start_state();
    drain();
}

TEST_CASE_METHOD(PowerTileFixture, "Power tile: a picked colour is saved and applied live",
                 "[power_device_widget][tile_color][picker]") {
    PowerDeviceState::instance().set_devices({{"printer_psu", "gpio", "on", false}});

    // Seed the layout the widget saves into: PanelWidgetConfig keeps config
    // only for widget ids present on a loaded page.
    const nlohmann::json tile_config = {{"device", "printer_psu"}, {"icon", "power_plug"}};
    nlohmann::json layout;
    layout["pages"].push_back({{"id", "main"},
                               {"widgets", nlohmann::json::array({{{"id", "power_device:1"},
                                                                   {"enabled", true},
                                                                   {"config", tile_config}}})}});
    auto* cfg = Config::get_instance();
    REQUIRE(cfg != nullptr);
    cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + kPanel, layout);
    auto& wc = PanelWidgetManager::instance().get_widget_config(kPanel);
    wc.mark_dirty();
    wc.load();

    auto& widget = make_tile(tile_config);
    widget.set_panel_id(kPanel);
    Access::set_screen(widget, test_screen(), harness_->root());
    Access::show_picker(widget);
    lv_obj_t* backdrop = Access::backdrop(test_screen());
    REQUIRE(backdrop != nullptr);

    lv_subject_t* selected = lv_xml_get_subject(nullptr, "tile_color_selected");
    REQUIRE(selected != nullptr);
    CHECK(lv_subject_get_int(selected) == tile_color::palette_index(0));

    lv_obj_t* blue = lv_obj_find_by_name(backdrop, "tile_color_swatch_9");
    REQUIRE(blue != nullptr);
    REQUIRE(tile_color::palette_at(9) == kBlue);
    lv_obj_send_event(blue, LV_EVENT_CLICKED, nullptr);
    drain();

    // Live: the tile repaints and the card stays up for another pick.
    CHECK(icon_rgb() == kBlue);
    CHECK(Access::picker_visible(widget));
    CHECK(lv_subject_get_int(selected) == 9);

    // Saved beside the device and icon, and read back by a fresh tile.
    const nlohmann::json saved = wc.get_widget_config("power_device:1");
    CHECK(saved.value("color", 0u) == kBlue);
    CHECK(saved.value("device", "") == "printer_psu");
    CHECK(saved.value("icon", "") == "power_plug");

    Access::hide_picker(widget);
    process_lvgl(50);
    make_tile(saved);
    CHECK(icon_rgb() == kBlue);

    // "No color" removes the key, so the tile is back on the state colors.
    auto& again = harness_->widget();
    again.set_panel_id(kPanel);
    Access::set_screen(again, test_screen(), harness_->root());
    Access::show_picker(again);
    lv_obj_t* none = lv_obj_find_by_name(Access::backdrop(test_screen()), "tile_color_swatch_15");
    REQUIRE(none != nullptr);
    lv_obj_send_event(none, LV_EVENT_CLICKED, nullptr);
    drain();
    CHECK_FALSE(wc.get_widget_config("power_device:1").contains("color"));
    CHECK(icon_rgb() == rgb(theme_manager_get_color("danger")));
    Access::hide_picker(again);
    process_lvgl(50);
}

#if HELIX_HAS_IMAGE_ICONS
TEST_CASE_METHOD(PowerTileFixture, "Power tile: a color icon leaves the tile on its theme colours",
                 "[power_device_widget][tile_color][picker][user_icons]") {
    helix::test::ScopedTempDir dir("power_color_icon");
    const std::string icons = dir.file("icons");
    std::filesystem::create_directories(icons);
    REQUIRE(helix::test::write_color_png(icons + "/logo.png", 32, 32));
    REQUIRE(helix::test::write_square_png(icons + "/ink.png", 32, 32, true));
    helix::ui::user_icons::init(icons, dir.file("cache"));
    struct Unhook {
        ~Unhook() {
            helix::ui::user_icons::shutdown();
        }
    } unhook;
    const uint32_t danger = rgb(theme_manager_get_color("danger"));

    // A saved color on a color icon: badge and ON line keep the theme's.
    PowerDeviceState::instance().set_devices({{"printer_psu", "gpio", "on", false}});
    auto& widget =
        make_tile({{"device", "printer_psu"}, {"icon", "custom:logo"}, {"color", kBlue}});
    Access::set_screen(widget, test_screen(), harness_->root());
    Access::show_picker(widget);
    lv_obj_t* backdrop = Access::backdrop(test_screen());
    REQUIRE(backdrop != nullptr);
    lv_obj_t* swatch = lv_obj_find_by_name(backdrop, "tile_color_swatch_9");
    lv_obj_t* hint = lv_obj_find_by_name(backdrop, "tile_color_icon_colors_hint");
    lv_obj_t* grid = lv_obj_find_by_name(backdrop, "icon_grid");
    REQUIRE(swatch != nullptr);
    REQUIRE(hint != nullptr);
    REQUIRE(grid != nullptr);
    // The user's icons close the grid in name order: ink (mono), then logo (color).
    const uint32_t n = lv_obj_get_child_count(grid);

    struct Row {
        const char* name;
        int pick; ///< grid child tapped, -1 for none
        bool color_off;
        uint32_t paint;
    };
    const Row rows[] = {
        {"opened on the color icon", -1, true, danger},
        {"a built-in icon", 0, false, kBlue},
        {"the color icon", static_cast<int>(n - 1), true, danger},
        {"the mono icon", static_cast<int>(n - 2), false, kBlue},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        if (row.pick >= 0) {
            lv_obj_send_event(lv_obj_get_child(grid, row.pick), LV_EVENT_CLICKED, nullptr);
            drain();
        }
        // The color choice is off exactly when the line saying why shows.
        CHECK(lv_obj_has_state(swatch, LV_STATE_DISABLED) == row.color_off);
        CHECK(lv_obj_is_hidden(hint) == !row.color_off);
        CHECK(badge_rgb() == row.paint);
        lv_obj_t* label = harness_->child("power_device_status");
        REQUIRE(label != nullptr);
        CHECK(rgb(lv_obj_get_style_text_color(label, LV_PART_MAIN)) == row.paint);
    }
    Access::hide_picker(widget);
    process_lvgl(50);
}
#endif

// A device that left discovery while the picker was open has no state to show
// yet, so the tile names it and shows no ON/OFF rather than the last device's.
TEST_CASE_METHOD(PowerTileFixture, "Power tile: a picked device with no state reads unknown",
                 "[power_device_widget][select_device]") {
    PowerDeviceState::instance().set_devices(
        {{"bed_lamp", "gpio", "off", false}, {"printer_psu", "gpio", "on", false}});
    auto& widget = make_tile({{"device", "printer_psu"}});
    REQUIRE(status_text() == "ON");

    Access::set_screen(widget, test_screen(), harness_->root());
    Access::show_picker(widget);
    lv_obj_t* list = lv_obj_find_by_name(Access::backdrop(test_screen()), "device_list");
    REQUIRE(list != nullptr);
    lv_obj_t* lamp_row = lv_obj_get_child(list, 1); // after All Devices, sorted
    REQUIRE(lamp_row != nullptr);

    PowerDeviceState::instance().set_devices({{"printer_psu", "gpio", "on", false}});
    lv_obj_send_event(lamp_row, LV_EVENT_CLICKED, nullptr);
    drain();

    REQUIRE(Access::device_name(widget) == "bed_lamp");
    CHECK(status_text().empty());
    lv_obj_t* name = harness_->child("power_device_name");
    REQUIRE(name != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(name));
    CHECK(std::string(lv_label_get_text(name)) ==
          helix::get_display_name("bed_lamp", helix::DeviceType::POWER_DEVICE));
}

namespace {

/// Drawn: present, and neither it nor any ancestor is hidden.
bool shown(lv_obj_t* obj) {
    if (!obj)
        return false;
    for (lv_obj_t* o = obj; o; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_hidden(o))
            return false;
    }
    return true;
}

/// The pages a swipe reaches on the carousel holding @p obj, or 0 when none holds it.
int reachable_pages(lv_obj_t* obj) {
    for (lv_obj_t* o = obj; o; o = lv_obj_get_parent(o)) {
        if (CarouselState* state = ui_carousel_get_state(o)) {
            int n = 0;
            for (lv_obj_t* tile : state->real_tiles) {
                n += lv_obj_is_hidden(tile) ? 0 : 1;
            }
            return n;
        }
    }
    return 0;
}

const SensorInfo kMeter{
    "ina219_psu", "PSU meter", "INA219", {"power", "voltage", "current", "energy"}};
const SensorInfo kOtherMeter{"ina219_bed", "Bed meter", "INA219", {"power"}};

} // namespace

TEST_CASE_METHOD(PowerTileFixture, "Power tile: an energy sensor adds a page of its readings",
                 "[power_device_widget][energy]") {
    PowerDeviceState::instance().set_devices({{"printer_psu", "gpio", "on", false}});
    SensorState::instance().set_sensors(
        {kMeter, kOtherMeter},
        {{"ina219_psu", {{"power", 42.5}, {"voltage", 24.1}, {"current", 1.75}, {"energy", 3.2}}},
         {"ina219_bed", {{"power", 99.0}}}});
    // No sensor chosen and two meters to choose from: the device page alone.
    make_tile({{"device", "printer_psu"}});
    CHECK_FALSE(shown(harness_->child("energy_power_label")));
    REQUIRE(shown(harness_->child("power_badge")));
    CHECK(reachable_pages(harness_->child("power_badge")) <= 1);

    auto& widget = make_tile({{"device", "printer_psu"}, {"sensor", "ina219_psu"}});

    lv_obj_t* power = harness_->child("energy_power_label");
    REQUIRE(shown(power));
    CHECK(std::string(lv_label_get_text(power)) ==
          SensorState::format_value("power", SensorState::to_centi_units("power", 42.5)));
    CHECK(std::string(lv_label_get_text(harness_->child("energy_current_label"))) ==
          SensorState::format_value("current", SensorState::to_centi_units("current", 1.75)));
    CHECK(shown(harness_->child("power_badge")));
    CHECK(reachable_pages(harness_->child("power_badge")) == 2);
    CHECK(reachable_pages(power) == 2);

    // Another meter reads its own values; a reading it lacks is not the last meter's.
    Access::select_sensor(widget, "ina219_bed");
    drain();
    power = harness_->child("energy_power_label");
    REQUIRE(shown(power));
    CHECK(std::string(lv_label_get_text(power)) ==
          SensorState::format_value("power", SensorState::to_centi_units("power", 99.0)));
    CHECK(std::string(lv_label_get_text(harness_->child("energy_voltage_label"))) == "-- V");

    // No sensor: the device page alone, the readings gone.
    Access::select_sensor(widget, "");
    drain();
    CHECK_FALSE(shown(harness_->child("energy_power_label")));
    REQUIRE(shown(harness_->child("power_badge")));
    CHECK(reachable_pages(harness_->child("power_badge")) <= 1);
}

// The power device picker acts on the widget that raised it, and on no
//        widget once that one is gone
//
// Several power_device tiles can share a home page, and they share one XML
// component and one active-menu registry. A row tap has to reach the tile whose
// picker is open, and a tile torn down with its picker up (PanelWidget instances
// are detached and recycled on every rebuild) must take the card with it.

namespace {

class PowerPickerFixture : public LVGLUITestFixture {
  public:
    PowerPickerFixture() {
        // show_device_picker() returns early when no power devices exist.
        PowerDeviceState::instance().set_devices({
            PowerDevice{"printer_psu", "gpio", "off", false},
            PowerDevice{"chamber_light", "gpio", "on", false},
        });
    }

    ~PowerPickerFixture() override {
        PowerDeviceState::instance().deinit_subjects();
    }

    std::unique_ptr<PowerDeviceWidget> make_widget(const char* id) {
        auto widget = std::make_unique<PowerDeviceWidget>(id);
        Access::set_screen(*widget, test_screen(), lv_obj_create(test_screen()));
        return widget;
    }

    /// Tap the open picker's row labelled @p label.
    void tap_row(const char* label) {
        lv_obj_t* backdrop = Access::backdrop(test_screen());
        REQUIRE(backdrop != nullptr);
        lv_obj_t* row = row_with_label(backdrop, label);
        REQUIRE(row != nullptr);
        lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(PowerPickerFixture,
                 "Power device picker: a row tap configures the widget that "
                 "opened it",
                 "[power_device_widget][picker]") {
    auto first = make_widget("power_device:1");
    auto second = make_widget("power_device:2");

    // Opening the second tile's picker closes the first's: one card at a time.
    Access::show_picker(*first);
    REQUIRE(Access::picker_visible(*first));
    Access::show_picker(*second);
    CHECK_FALSE(Access::picker_visible(*first));
    REQUIRE(Access::picker_visible(*second));
    REQUIRE(ContextMenu::active() == Access::picker(*second));
    process_lvgl(50); // the first card's deferred delete

    tap_row(get_display_name("printer_psu", DeviceType::POWER_DEVICE).c_str());

    CHECK(Access::device_name(*second) == "printer_psu");
    CHECK(Access::device_name(*first).empty());
    CHECK_FALSE(Access::picker_visible(*second));
    CHECK(ContextMenu::active() == nullptr);
    process_lvgl(50);
}

TEST_CASE_METHOD(PowerPickerFixture,
                 "Power device picker: a widget detached or destroyed takes its card with it",
                 "[power_device_widget][picker][teardown][uaf]") {
    // The manager detaches and recycles instances on every rebuild; a card left
    // up would route its taps into a widget with no tile.
    const bool destroyed = GENERATE(false, true);
    CAPTURE(destroyed);
    auto widget = make_widget("power_device:1");
    Access::show_picker(*widget);
    lv_obj_t* backdrop = Access::backdrop(test_screen());
    REQUIRE(backdrop != nullptr);

    if (destroyed) {
        widget.reset();
    } else {
        widget->detach();
        CHECK_FALSE(Access::picker_visible(*widget));
    }

    // The card dies on LVGL's async pass without reaching back into the widget.
    CHECK(ContextMenu::active() == nullptr);
    process_lvgl(50);
    CHECK_FALSE(helix::test::widget_in_tree(backdrop));
}

TEST_CASE_METHOD(PowerPickerFixture,
                 "Power device picker: a backdrop killed with its screen clears the picker",
                 "[power_device_widget][picker][teardown]") {
    auto widget = make_widget("power_device:1");
    Access::show_picker(*widget);
    lv_obj_t* backdrop = Access::backdrop(test_screen());
    REQUIRE(backdrop != nullptr);

    lv_obj_delete(backdrop);

    CHECK_FALSE(Access::picker_visible(*widget));
    CHECK(ContextMenu::active() == nullptr);

    // And it opens again afterwards.
    Access::show_picker(*widget);
    CHECK(Access::picker_visible(*widget));
    widget.reset();
    process_lvgl(50);
}

// List and picker rows that C++ creates per item press with the shared wash
//
// Each of these rows is an XML component instantiated from C++ once per item.
// Its pressed feedback is styles.press_wash (ui_xml/styles.xml), so every row
// here must paint exactly that while pressed and something else at rest
// (prestonbrown/helixscreen#1297). The widget catalog row and the material
// temperatures row are covered through their own screens, in
// test_widget_catalog_categories.cpp and test_material_temps_edit.cpp.

namespace {

lv_obj_t* create_row(lv_obj_t* parent, const char* component, const char** attrs = nullptr) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, component, attrs));
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A job queue row starts its job and its trash icon removes it",
                 "[press_wash][job_queue][1297]") {
    JobQueueOverlayTestAccess::register_row_callbacks();
    lv_event_cb_t start = lv_xml_get_event_cb(nullptr, "on_jq_row_start");
    lv_event_cb_t remove = lv_xml_get_event_cb(nullptr, "on_jq_row_delete");
    REQUIRE(start != nullptr);
    REQUIRE(remove != nullptr);

    lv_obj_t* row = create_row(test_screen(), "job_queue_row");
    REQUIRE(row != nullptr);
    CHECK(has_own_click_handler(row, start));

    // The trash icon reads its job from the row it sits directly in, and stops
    // its own tap so removing a job never also starts it.
    lv_obj_t* trash = lv_obj_find_by_name(row, "job_delete");
    REQUIRE(trash != nullptr);
    CHECK(lv_obj_get_parent(trash) == row);
    CHECK(has_own_click_handler(trash, remove));
    CHECK(lv_obj_is_clickable(trash));
    CHECK_FALSE(lv_obj_is_event_bubble(trash));
}
