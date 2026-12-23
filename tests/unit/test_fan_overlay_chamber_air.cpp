// SPDX-License-Identifier: GPL-3.0-or-later

// The fan overlay's chamber air fans (shown while the accessory is fitted, never twice when the
// printer republishes one as a Klipper fan) and a fan card's tachometer reading.

#include "ui_fan_control_overlay.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_settings_fans.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/mock_printer.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "chamber_air_settings.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "printer_discovery.h"
#include "printer_fan_state.h"
#include "printer_state.h"
#include "ui/fan_spin_animation.h"

#include <array>
#include <memory>
#include <string>
#include <type_traits>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::PrinterDiscovery;
using nlohmann::json;

namespace {

void seed_nav_panels(lv_obj_t* screen) {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    for (auto& p : panels)
        p = lv_obj_create(screen);
    NavigationManager::instance().set_panels(panels.data());
}

void close_all() {
    helix::ui::UpdateQueue::instance().drain();
    NavigationManager::instance().shutdown();
}

struct FreshOverlays {
    FreshOverlays() {
        reset();
    }
    ~FreshOverlays() {
        close_all();
        get_printer_state().set_hardware(PrinterDiscovery{});
        reset();
    }
    static void reset() {
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
    }
};

void collect_labels(lv_obj_t* obj, std::vector<std::string>& out) {
    if (lv_obj_check_type(obj, &lv_label_class)) {
        out.emplace_back(lv_label_get_text(obj));
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        collect_labels(lv_obj_get_child(obj, static_cast<int32_t>(i)), out);
    }
}

/// Whether any label under @p root reads @p text. A dial draws its name more
/// than once (one label per layout it can take), so presence is what is asked.
bool has_label(lv_obj_t* root, const std::string& text) {
    std::vector<std::string> labels;
    collect_labels(root, labels);
    for (const auto& l : labels) {
        if (l == text) {
            return true;
        }
    }
    return false;
}

int fan_cards(lv_obj_t* root) {
    return static_cast<int>(lv_obj_get_child_count(lv_obj_find_by_name(root, "fans_container")));
}

PrinterDiscovery u1(std::initializer_list<const char*> extra = {}) {
    json objects = json::array({"purifier", "fm175xx_reader", "tool", "extruder", "fan"});
    for (const char* o : extra) {
        objects.push_back(o);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

void cover(bool fitted, int mode = 0, double exhaust_speed = 0.0) {
    get_printer_state().update_from_status(
        json{{"purifier",
              {{"power_detected", fitted},
               {"mode", mode},
               {"exhaust_fan", {{"speed", exhaust_speed}, {"speed_threshold", 0.6}}},
               {"inner_fan", {{"speed", 0.0}, {"speed_threshold", 0.6}}}}}});
}

/// The child @p child of the dial whose card reads @p name.
lv_obj_t* dial_child(lv_obj_t* root, const std::string& name, const char* child) {
    lv_obj_t* fans = lv_obj_find_by_name(root, "fans_container");
    for (uint32_t i = 0; fans && i < lv_obj_get_child_count(fans); ++i) {
        lv_obj_t* card = lv_obj_get_child(fans, static_cast<int32_t>(i));
        if (has_label(card, name)) {
            return lv_obj_find_by_name(card, child);
        }
    }
    return nullptr;
}

/// A finger turning @p arc to @p pct and lifting.
void turn(lv_obj_t* arc, int pct) {
    lv_arc_set_value(arc, pct);
    lv_obj_send_event(arc, LV_EVENT_VALUE_CHANGED, nullptr);
    lv_obj_send_event(arc, LV_EVENT_RELEASED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
}

/// Lets the deferred fan rebuilds an open queues run, so the dials found next are the live ones.
void settle() {
    for (int i = 0; i < 2; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        UITest::advance_ms(50);
    }
    helix::ui::UpdateQueue::instance().drain();
}

void drain_overlay() {
    helix::ui::UpdateQueue::instance().drain();
    UITest::advance_ms(50);
    helix::ui::UpdateQueue::instance().drain();
}

/// Fits or removes the cover and lets the overlay's deferred rebuild run.
void refit(bool fitted) {
    cover(fitted);
    drain_overlay();
}

/// A U1 with @p fans configured, the cover fitted in @p mode, and the fan overlay open.
lv_obj_t* open_on_u1(lv_obj_t* screen, std::initializer_list<const char*> extra_objects,
                     const std::vector<std::string>& fans, int mode = 0,
                     double exhaust_speed = 0.0) {
    get_printer_state().set_hardware(u1(extra_objects));
    get_printer_state().fan_state().init_fans(fans);
    cover(true, mode, exhaust_speed);
    seed_nav_panels(screen);
    lv_obj_t* root = helix::open_fan_control_overlay(screen);
    REQUIRE(root != nullptr);
    settle();
    return root;
}

uint32_t observers(lv_subject_t* s) {
    return lv_ll_get_len(&s->subs_ll);
}

/// The overlay's commands go to a mock printer for the test's lifetime.
struct RecordedApi {
    MockPrinter printer;
    RecordedApi() {
        set_moonraker_api(&printer.api);
    }
    ~RecordedApi() {
        set_moonraker_api(nullptr);
    }
    const std::vector<std::string>& sent() const {
        return printer.client.gcode_script_history();
    }
    bool sent_containing(const std::string& text) const {
        for (const auto& g : sent()) {
            if (g.find(text) != std::string::npos) {
                return true;
            }
        }
        return false;
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan overlay: the top cover's fans appear while fitted and go when removed",
                 "[fan_overlay][chamber_air]") {
    FreshOverlays fresh;
    lv_obj_t* root = open_on_u1(test_screen(), {}, {"fan"});
    CHECK(has_label(root, "Exhaust fan"));
    CHECK(has_label(root, "Recirculation fan"));
    lv_obj_t* row = lv_obj_find_by_name(root, "chamber_air_row");
    REQUIRE(row != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(row));

    refit(false);
    CHECK_FALSE(has_label(root, "Exhaust fan"));
    CHECK_FALSE(has_label(root, "Recirculation fan"));
    CHECK(lv_obj_is_hidden(row));

    refit(true);
    CHECK(has_label(root, "Exhaust fan"));
}

TEST_CASE_METHOD(LVGLUITestFixture, "fan overlay: a republished cover fan is not shown twice",
                 "[fan_overlay][chamber_air]") {
    FreshOverlays fresh;
    lv_obj_t* root =
        open_on_u1(test_screen(), {"fan_generic exhaust_fan"}, {"fan", "fan_generic exhaust_fan"});
    // The republished exhaust fan keeps its own dial; only recirculation is added.
    CHECK_FALSE(has_label(root, "Exhaust fan"));
    CHECK(has_label(root, "Recirculation fan"));
    // Part fan, the republished exhaust fan, the added recirculation fan.
    CHECK(fan_cards(root) == 3);

    // Without the cover the republished fan's dial goes too: its writes would be dropped.
    refit(false);
    CHECK(fan_cards(root) == 1);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan overlay: an air mode tap sends the targets the settings row stored",
                 "[fan_overlay][chamber_air]") {
    FreshOverlays fresh;
    RecordedApi api;
    Config* cfg = Config::get_instance();
    cfg->set<json>(cfg->df() + "chamber_air", json());
    lv_subject_set_int(lv_xml_get_subject(nullptr, "chamber_air_exhaust_target_pct"), 85);
    helix::settings::get_fan_settings_overlay().register_callbacks();
    lv_event_cb_t commit = lv_xml_get_event_cb(nullptr, "on_chamber_air_targets_commit");
    REQUIRE(commit != nullptr);
    commit(nullptr);
    CHECK(helix::chamber_air::load_targets().exhaust_pct == 85);

    lv_obj_t* root = open_on_u1(test_screen(), {}, {"fan"});
    lv_obj_send_event(lv_obj_find_by_name(root, "btn_chamber_air_exhaust"), LV_EVENT_CLICKED,
                      nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(api.sent_containing("SET_PURIFIER_MODE MODE=1 FAN_SPEED=0.85"));
    cfg->set<json>(cfg->df() + "chamber_air", json());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan overlay: a republished cover fan waits for the finger to lift",
                 "[fan_overlay][chamber_air]") {
    FreshOverlays fresh;
    set_moonraker_api(api());
    lv_obj_t* root =
        open_on_u1(test_screen(), {"fan_generic exhaust_fan"}, {"fan", "fan_generic exhaust_fan"});
    lv_subject_t* speed = state().fan_state().get_fan_speed_subject("fan_generic exhaust_fan");
    REQUIRE(speed != nullptr);

    lv_obj_t* fans = lv_obj_find_by_name(root, "fans_container");
    REQUIRE(lv_obj_get_child_count(fans) >= 2);
    lv_obj_t* arc = lv_obj_find_by_name(lv_obj_get_child(fans, 1), "dial_arc");
    REQUIRE(arc != nullptr);
    lv_obj_add_state(arc, LV_STATE_PRESSED);
    lv_arc_set_value(arc, 40);
    lv_obj_send_event(arc, LV_EVENT_VALUE_CHANGED, nullptr);
    process_lvgl(1600);
    // The send's optimistic update moves the printer's speed: still held, it has not.
    CHECK(lv_subject_get_int(speed) == 0);
    lv_obj_remove_state(arc, LV_STATE_PRESSED);
    process_lvgl(1200);
    CHECK(lv_subject_get_int(speed) == 40);
    set_moonraker_api(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan overlay: a refused or questioned cover fan change puts that dial back",
                 "[fan_overlay][chamber_air]") {
    FreshOverlays fresh;
    RecordedApi api;

    SECTION("recirculating refuses the exhaust fan") {
        lv_obj_t* root = open_on_u1(test_screen(), {}, {"fan"}, 3);
        lv_obj_t* exhaust = dial_child(root, "Exhaust fan", "dial_arc");
        REQUIRE(exhaust != nullptr);
        turn(exhaust, 40);
        CHECK(lv_arc_get_value(exhaust) == 0);
        CHECK(api.sent().empty());
    }
    SECTION("one lower-speed question at a time") {
        lv_obj_t* root = open_on_u1(test_screen(), {}, {"fan"}, 1, 0.8);
        lv_obj_t* exhaust = dial_child(root, "Exhaust fan", "dial_arc");
        REQUIRE(exhaust != nullptr);
        turn(exhaust, 30);
        lv_obj_t* question = ModalStack::instance().top_dialog();
        REQUIRE(question != nullptr);
        CHECK(api.sent().empty());
        turn(exhaust, 20);
        CHECK(ModalStack::instance().top_dialog() == question);
        CHECK(lv_arc_get_value(exhaust) == 80);
        Modal::hide(question);
        process_lvgl(50);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan overlay: rebuilding the fans and losing the tree leave no observer behind",
                 "[fan_overlay][chamber_air]") {
    FreshOverlays fresh;
    get_printer_state().set_hardware(u1({"heater_fan hotend_fan"}));
    state().fan_state().init_fans({"fan", "heater_fan hotend_fan"});
    cover(true);
    seed_nav_panels(test_screen());
    lv_subject_t* hotend = state().fan_state().get_fan_speed_subject("heater_fan hotend_fan");
    REQUIRE(hotend != nullptr);
    lv_subject_t* available = get_printer_state().chamber_air().available_subject();
    const uint32_t hotend_before = observers(hotend);
    const uint32_t available_before = observers(available);

    lv_obj_t* root = helix::open_fan_control_overlay(test_screen());
    REQUIRE(root != nullptr);
    settle();
    const uint32_t hotend_open = observers(hotend);
    CHECK(hotend_open > hotend_before);
    for (int i = 0; i < 2; ++i) {
        cover(false);
        helix::ui::UpdateQueue::instance().drain();
        cover(true);
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK(observers(hotend) == hotend_open);

    lv_obj_delete(root);
    CHECK(observers(available) == available_before);
}

namespace {

/// A printer with @p fans reporting @p status, and the fan overlay just opened.
lv_obj_t* open_with_status(lv_obj_t* screen, const std::vector<std::string>& fans,
                           const json& status) {
    json objects = json::array({"extruder"});
    for (const auto& f : fans) {
        objects.push_back(f);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    get_printer_state().set_hardware(hw);
    get_printer_state().fan_state().init_fans(fans);
    get_printer_state().update_from_status(status);
    seed_nav_panels(screen);
    lv_obj_t* root = helix::open_fan_control_overlay(screen);
    REQUIRE(root != nullptr);
    return root;
}

std::string fan_name(const char* object) {
    for (const auto& f : get_printer_state().fan_state().get_fans()) {
        if (f.object_name == object) {
            return f.display_name;
        }
    }
    return {};
}

bool shows(lv_obj_t* label, const char* text) {
    return label && !lv_obj_is_hidden(label) && std::string(lv_label_get_text(label)) == text;
}

} // namespace

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "fan overlay: a fan dial shows its tachometer reading, and none without one (#2082)",
    "[fan_overlay][rpm]") {
    FreshOverlays fresh;
    lv_obj_t* root =
        open_with_status(test_screen(), {"fan", "fan_generic aux"},
                         json{{"fan", {{"speed", 0.5}, {"rpm", 3200.0}}},
                              {"fan_generic aux", {{"speed", 0.5}, {"rpm", nullptr}}}});
    const std::string part_name = fan_name("fan");
    const std::string aux_name = fan_name("fan_generic aux");
    // No queue drain and no further status yet: a steady reading comes from the dial's build.
    CHECK(shows(dial_child(root, part_name, "rpm_label"), "3200 RPM"));
    drain_overlay();
    lv_obj_t* part = dial_child(root, part_name, "rpm_label");
    lv_obj_t* aux = dial_child(root, aux_name, "rpm_label");
    REQUIRE(part != nullptr);
    REQUIRE(aux != nullptr);
    CHECK(shows(part, "3200 RPM"));
    CHECK(lv_obj_is_hidden(aux));

    struct Row {
        json rpm;
        const char* shown; ///< nullptr: the label is hidden (no reading, or a stopped fan)
    };
    const Row rows[] = {{4100.0, "4100 RPM"}, {nullptr, nullptr}, {0.0, nullptr}};
    for (const Row& row : rows) {
        CAPTURE(row.rpm.dump());
        get_printer_state().update_from_status(json{{"fan", {{"rpm", 3200.0}}}});
        get_printer_state().update_from_status(json{{"fan", {{"rpm", row.rpm}}}});
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(50);
        if (row.shown) {
            CHECK(shows(part, row.shown));
        } else {
            CHECK(lv_obj_is_hidden(part));
        }
        CHECK(lv_obj_is_hidden(aux));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "fan overlay: an rpm-only refresh keeps an auto fan's icon spinning (#2071)",
                 "[fan_overlay][rpm]") {
    FreshOverlays fresh;
    // The fixture turns animations off; the subject is set directly so no Config is written.
    struct AnimationsOn {
        lv_subject_t* subject =
            helix::DisplaySettingsManager::instance().subject_animations_enabled();
        int32_t before = lv_subject_get_int(subject);
        AnimationsOn() {
            lv_subject_set_int(subject, 1);
        }
        ~AnimationsOn() {
            lv_subject_set_int(subject, before);
        }
    } animations_on;

    // A second auto fan's card keeps its own speed line.
    lv_obj_t* root =
        open_with_status(test_screen(), {"heater_fan hotend_fan", "controller_fan board"},
                         json{{"heater_fan hotend_fan", {{"speed", 0.5}, {"rpm", 3000.0}}},
                              {"controller_fan board", {{"speed", 0.25}}}});
    drain_overlay();

    lv_obj_t* icon = lv_obj_find_by_name(root, "fan_icon");
    REQUIRE(icon != nullptr);
    REQUIRE(lv_anim_get(icon, helix::ui::fan_spin_anim_cb) != nullptr);
    process_lvgl(1000);
    const int32_t turned = lv_obj_get_style_transform_rotation(icon, LV_PART_MAIN);
    REQUIRE(turned > 0);

    get_printer_state().update_from_status(json{{"heater_fan hotend_fan", {{"rpm", 3100.0}}}});
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(1);
    // The heading keeps the percentage alone; the reading sits on the line under it.
    REQUIRE(shows(dial_child(root, fan_name("heater_fan hotend_fan"), "rpm_label"), "3100 RPM"));
    CHECK(has_label(root, "50%"));
    CHECK(has_label(root, "25%"));
    CHECK(lv_anim_get(icon, helix::ui::fan_spin_anim_cb) != nullptr);
    CHECK(lv_obj_get_style_transform_rotation(icon, LV_PART_MAIN) >= turned);
}

TEST_CASE_METHOD(LVGLUITestFixture, "fan dial: a dial set to Off shows no rpm over its zero knob",
                 "[fan_overlay][rpm]") {
    FanDial dial(test_screen(), "Part Fan", "fan", 40);
    lv_obj_t* rpm = lv_obj_find_by_name(dial.get_root(), "rpm_label");
    REQUIRE(rpm != nullptr);
    dial.set_rpm(6857);
    REQUIRE(shows(rpm, "6857 RPM"));

    // A fan spinning down after M107 still reads RPM for a few seconds.
    dial.set_speed(0);
    CHECK(lv_obj_is_hidden(rpm));
    dial.set_rpm(3000);
    CHECK(lv_obj_is_hidden(rpm));

    dial.set_speed(25);
    CHECK(shows(rpm, "3000 RPM"));

    SECTION("the dial's own switch turned Off hides it at once") {
        lv_obj_t* sw = lv_obj_find_by_name(dial.get_root(), "onoff_switch");
        REQUIRE(sw != nullptr);
        REQUIRE(lv_obj_has_state(sw, LV_STATE_CHECKED));
        lv_obj_remove_state(sw, LV_STATE_CHECKED);
        lv_obj_send_event(sw, LV_EVENT_VALUE_CHANGED, nullptr);
        REQUIRE(dial.get_speed() == 0);
        CHECK(lv_obj_is_hidden(rpm));
    }
    SECTION("the dial's arc dragged to 0 hides it at once") {
        lv_obj_t* arc = lv_obj_find_by_name(dial.get_root(), "dial_arc");
        REQUIRE(arc != nullptr);
        lv_arc_set_value(arc, 0);
        lv_obj_send_event(arc, LV_EVENT_VALUE_CHANGED, nullptr);
        REQUIRE(dial.get_speed() == 0);
        CHECK(lv_obj_is_hidden(rpm));
    }
}
