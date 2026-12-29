// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @brief The dryer overlay's lane chips and rotate chip: when they show, and which
 *        gates a start or stop names (prestonbrown/helixscreen#1026)
 */

#include "ui_ams_environment_overlay.h"
#include "ui_ams_slot.h"
#include "ui_dryer_halo.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "ams_backend_mock.h"
#include "ams_environment_zone.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <lvgl/lvgl.h>

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::printer;
using namespace helix::ui;

namespace {

/// The per-lane rig, recording what the overlay asks of it instead of running a cycle.
class RecordingLaneRig : public AmsBackendMock {
  public:
    explicit RecordingLaneRig(bool per_lane) : AmsBackendMock(4) {
        set_dryer_enabled(true);
        if (per_lane) {
            set_environment_mode("emu_dryer");
        }
    }

    AmsError start_drying_request(const DryingRequest& request) override {
        starts.push_back(request);
        return AmsErrorHelper::success();
    }

    AmsError stop_drying_gates(int, const std::vector<int>& gates) override {
        stops.push_back(gates);
        return AmsErrorHelper::success();
    }

    DryerInfo get_dryer_info(int unit) const override {
        DryerInfo d = AmsBackendMock::get_dryer_info(unit);
        d.active = report_active;
        if (shared_rotation) {
            d.supports_rotation = true;
        }
        return d;
    }

    std::vector<DryingRequest> starts;
    std::vector<std::vector<int>> stops;
    bool report_active = false;
    /// One shared heater that rotates its empty gates (Happy Hare 4.2).
    static inline bool shared_rotation = false;
};

void reset_overlay_singleton() {
    helix::ui::destroy_static_panels();
    helix::ui::UpdateQueue::instance().drain();
}

lv_obj_t* find_widget(const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(lv_screen_active(), name);
    REQUIRE(obj != nullptr);
    return obj;
}

int subject_int(const char* name) {
    lv_subject_t* subj = lv_xml_get_subject(nullptr, name);
    REQUIRE(subj != nullptr);
    return lv_subject_get_int(subj);
}

std::string subject_string(const char* name) {
    lv_subject_t* subj = lv_xml_get_subject(nullptr, name);
    REQUIRE(subj != nullptr);
    return lv_subject_get_string(subj);
}

/// show_beta_features, registered once: the XML subject registry is process-global and
/// never forgets an entry, so the subject has to outlive every test.
lv_subject_t* beta_subject() {
    static helix::Subject subject;
    static bool registered = false;
    if (!registered) {
        if (lv_subject_t* existing = lv_xml_get_subject(nullptr, "show_beta_features")) {
            return existing;
        }
        subject.init_int(1);
        lv_xml_register_subject(nullptr, "show_beta_features", &subject);
        registered = true;
    }
    return &subject;
}

RecordingLaneRig* show_overlay(bool per_lane) {
    // Choosing gates needs no beta features, so every case runs with them off.
    lv_subject_set_int(beta_subject(), 0);
    auto backend = std::make_unique<RecordingLaneRig>(per_lane);
    auto* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    auto zones = raw->get_environment_zones(0);
    REQUIRE_FALSE(zones.empty());
    get_ams_environment_overlay().show_zone(lv_screen_active(), std::move(zones), 0, false);
    helix::ui::UpdateQueue::instance().drain();
    return raw;
}

/// Tap the lane chip at @p index, the way a finger does.
void tap_chip(int index) {
    lv_obj_t* chips = find_widget("dry_gate_chips");
    REQUIRE(index < static_cast<int>(lv_obj_get_child_count(chips)));
    lv_obj_send_event(lv_obj_get_child(chips, index), LV_EVENT_CLICKED, nullptr);
}

void tap_rotate() {
    lv_obj_send_event(find_widget("dry_rotate_chip"), LV_EVENT_CLICKED, nullptr);
}

/// Press whichever of Start and Stop the page shows.
void press_start_stop() {
    lv_obj_t* start = find_widget("btn_start");
    lv_obj_t* button = lv_obj_is_hidden(start) ? find_widget("btn_stop") : start;
    REQUIRE_FALSE(lv_obj_is_hidden(button));
    lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
}

void finish() {
    reset_overlay_singleton();
    AmsState::instance().set_backend(nullptr);
    lv_subject_set_int(beta_subject(), 1);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "A shared-heater dryer that rotates spools offers Rotate alone",
                 "[ams][dryer][dry_gates][overlay][shared_rotation]") {
    reset_overlay_singleton();
    RecordingLaneRig::shared_rotation = true;
    auto* backend = show_overlay(false);

    CHECK(subject_int("env_dry_gate_count") == 0);
    CHECK(subject_int("env_dry_rotate_visible") == 1);
    // Rotate sits with the controls; the empty chip row keeps the picture's height.
    CHECK(lv_obj_is_hidden(find_widget("dry_gate_row")));
    CHECK_FALSE(lv_obj_is_hidden(find_widget("dry_rotate_wrap")));

    tap_rotate();
    press_start_stop();
    REQUIRE(backend->starts.size() == 1);
    CHECK(backend->starts[0].gates.empty());
    CHECK(backend->starts[0].rotate);
    finish();
    RecordingLaneRig::shared_rotation = false;
}

TEST_CASE_METHOD(XMLTestFixture, "A per-lane dryer offers a chip per lane, all selected",
                 "[ams][dryer][dry_gates][overlay]") {
    reset_overlay_singleton();
    auto* backend = show_overlay(true);
    auto& overlay = get_ams_environment_overlay();

    REQUIRE(subject_int("env_dry_gate_count") == 4);
    CHECK_FALSE(lv_obj_is_hidden(find_widget("dry_gate_row")));
    CHECK(lv_obj_is_hidden(find_widget("zone_slots_label")));
    // Named as the lane tabs name them.
    CHECK(subject_string("env_dry_gate_label_0") == lane_label(backend->lane_noun(), 0));
    CHECK(subject_string("env_dry_gate_label_3") == lane_label(backend->lane_noun(), 3));
    for (const char* sel : {"env_dry_gate_selected_0", "env_dry_gate_selected_1",
                            "env_dry_gate_selected_2", "env_dry_gate_selected_3"}) {
        CHECK(subject_int(sel) == 1);
    }
    CHECK(subject_int("env_dry_rotate_visible") == 1);
    CHECK(subject_int("env_dry_rotate_on") == 0);

    SECTION("every lane selected sends the plain whole-unit start") {
        press_start_stop();
        REQUIRE(backend->starts.size() == 1);
        CHECK(backend->starts[0].gates.empty());
        CHECK(backend->starts[0].unit == 0);
        CHECK_FALSE(backend->starts[0].rotate);
    }
    SECTION("a deselected lane is left out") {
        tap_chip(1);
        CHECK(subject_int("env_dry_gate_selected_1") == 0);
        press_start_stop();
        REQUIRE(backend->starts.size() == 1);
        CHECK(backend->starts[0].gates == std::vector<int>{0, 2, 3});
    }
    SECTION("a fresh showing starts with every lane selected again") {
        tap_chip(2);
        tap_rotate();
        REQUIRE(subject_int("env_dry_gate_selected_2") == 0);
        REQUIRE(subject_int("env_dry_rotate_on") == 1);

        // Shown again on the same instance, as a second tap on the box would.
        overlay.show_zone(lv_screen_active(), backend->get_environment_zones(0), 0, false);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(subject_int("env_dry_gate_count") == 4);
        CHECK(subject_int("env_dry_gate_selected_2") == 1);
        CHECK(subject_int("env_dry_rotate_on") == 0);
    }
    SECTION("reselecting a lane puts it back") {
        overlay.toggle_dry_gate(1);
        overlay.toggle_dry_gate(1);
        press_start_stop();
        REQUIRE(backend->starts.size() == 1);
        CHECK(backend->starts[0].gates.empty());
    }
    SECTION("the last selected lane stays selected") {
        overlay.toggle_dry_gate(0);
        overlay.toggle_dry_gate(1);
        overlay.toggle_dry_gate(2);
        overlay.toggle_dry_gate(3);
        CHECK(subject_int("env_dry_gate_selected_3") == 1);
        press_start_stop();
        REQUIRE(backend->starts.size() == 1);
        CHECK(backend->starts[0].gates == std::vector<int>{3});
    }
    SECTION("rotation rides the start") {
        tap_rotate();
        CHECK(subject_int("env_dry_rotate_on") == 1);
        overlay.toggle_dry_gate(0);
        press_start_stop();
        REQUIRE(backend->starts.size() == 1);
        CHECK(backend->starts[0].rotate);
        CHECK(backend->starts[0].gates == std::vector<int>{1, 2, 3});
    }
    SECTION("stop names the selected lanes, or none for all of them") {
        backend->report_active = true;
        overlay.refresh();
        CHECK(subject_int("ams_env_overlay_drying_active") == 1);
        press_start_stop();
        overlay.toggle_dry_gate(2);
        press_start_stop();
        REQUIRE(backend->stops.size() == 2);
        CHECK(backend->stops[0].empty());
        CHECK(backend->stops[1] == std::vector<int>{0, 1, 3});
        CHECK(backend->starts.empty());
    }
    finish();
}

TEST_CASE("A Stop on some lanes names the lanes it stopped", "[ams][dryer][dry_gates]") {
    CHECK(stopped_lanes_text({1, 2}, LaneNoun::Gate) == "Stopped drying Gate 2, Gate 3");
    CHECK(stopped_lanes_text({0}, LaneNoun::Lane) == "Stopped drying Lane 1");
}

using helix::AmsBackendMock;
using helix::AmsError;
using helix::AmsErrorHelper;
using helix::AmsResult;
using helix::AmsState;
using helix::DryingRequest;
using helix::printer::ZoneDryingState;

namespace {

/// Records which plain start the base request forwards to.
class ForwardingMock : public AmsBackendMock {
  public:
    ForwardingMock() : AmsBackendMock(4) {
        set_dryer_enabled(true);
        set_dryer_humidity_target(true);
    }
    AmsError start_drying(float, int, int, int unit) override {
        calls.push_back("plain unit=" + std::to_string(unit));
        return AmsErrorHelper::success();
    }
    AmsError start_drying_to_humidity(float, int, float pct, int, int unit) override {
        calls.push_back("humidity=" + std::to_string(static_cast<int>(pct)) +
                        " unit=" + std::to_string(unit));
        return AmsErrorHelper::success();
    }
    AmsError stop_drying(int unit) override {
        calls.push_back("stop unit=" + std::to_string(unit));
        return AmsErrorHelper::success();
    }
    std::vector<std::string> calls;
};

std::unique_ptr<AmsBackendMock> make_per_lane_rig() {
    auto mock = std::make_unique<AmsBackendMock>(4);
    mock->set_dryer_enabled(true);
    mock->set_environment_mode("emu_dryer");
    return mock;
}

lv_obj_t* create_ams_slot(lv_obj_t* parent, int slot_index) {
    const std::string index_str = std::to_string(slot_index);
    const char* attrs[] = {"slot_index", index_str.c_str(), nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "ams_slot", attrs));
}

bool shown(lv_obj_t* slot, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(slot, name);
    REQUIRE(obj != nullptr);
    return !lv_obj_is_hidden(obj);
}

} // namespace

TEST_CASE("A plain drying request is exactly the plain start", "[ams][dryer][dry_gates]") {
    ForwardingMock mock;

    CHECK(mock.start_drying_request({.temp_c = 50.0f, .duration_min = 60, .unit = 1}).success());
    CHECK(mock.start_drying_request(
                  {.temp_c = 50.0f, .duration_min = 60, .humidity_pct = 20.0f, .unit = 0})
              .success());
    CHECK(mock.stop_drying_gates(1, {}).success());
    CHECK(mock.calls ==
          std::vector<std::string>{"plain unit=1", "humidity=20 unit=0", "stop unit=1"});

    // A dryer that heats its gates together has no selection to honor.
    mock.calls.clear();
    CHECK(mock.start_drying_request({.temp_c = 50.0f, .duration_min = 60, .gates = {1}}).result ==
          AmsResult::NOT_SUPPORTED);
    DryingRequest rotate{.temp_c = 50.0f, .duration_min = 60};
    rotate.rotate = true;
    CHECK(mock.start_drying_request(rotate).result == AmsResult::NOT_SUPPORTED);
    CHECK(mock.stop_drying_gates(0, {1}).result == AmsResult::NOT_SUPPORTED);
    CHECK(mock.calls.empty());
    CHECK_FALSE(mock.get_dryer_info(0).supports_gate_selection);
    CHECK_FALSE(mock.get_dryer_info(0).supports_rotation);
}

TEST_CASE_METHOD(LVGLUITestFixture, "Each lane's drying state reaches its subject and slot badge",
                 "[ams][dryer][dry_gates][state][ui]") {
    ui_ams_slot_register();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto owned = make_per_lane_rig();
    AmsBackendMock* mock = owned.get();
    ams.set_backend(std::move(owned));

    lv_obj_t* slot = create_ams_slot(test_screen(), 1);
    REQUIRE(slot != nullptr);
    lv_subject_t* drying = ams.get_slot_drying_subject(1);
    REQUIRE(drying != nullptr);
    auto sync = [&ams] {
        ams.sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
    };

    REQUIRE(mock->start_drying_request(
                    {.temp_c = 50.0f, .duration_min = 60, .unit = 0, .gates = {1, 0}})
                .success());
    sync();
    CHECK(lv_subject_get_int(drying) == static_cast<int>(ZoneDryingState::Active));
    CHECK(lv_subject_get_int(ams.get_slot_drying_subject(0)) ==
          static_cast<int>(ZoneDryingState::Queued));
    CHECK(lv_subject_get_int(ams.get_slot_drying_subject(2)) ==
          static_cast<int>(ZoneDryingState::Idle));
    CHECK(ams.get_slot_drying_subject(-1) == nullptr);
    CHECK(ams.get_slot_drying_subject(AmsState::kMaxSlots) == nullptr);
    CHECK(shown(slot, "drying_badge_active"));
    REQUIRE(mock->stop_drying(0).success());
    sync();

    lv_subject_set_int(drying, static_cast<int>(ZoneDryingState::Idle));
    CHECK_FALSE(shown(slot, "drying_badge"));

    lv_subject_set_int(drying, static_cast<int>(ZoneDryingState::Queued));
    CHECK(shown(slot, "drying_badge"));
    CHECK(shown(slot, "drying_badge_queued"));
    CHECK_FALSE(shown(slot, "drying_badge_active"));

    lv_subject_set_int(drying, static_cast<int>(ZoneDryingState::Active));
    CHECK(shown(slot, "drying_badge_active"));
    CHECK_FALSE(shown(slot, "drying_badge_queued"));

    lv_subject_set_int(drying, static_cast<int>(ZoneDryingState::Complete));
    CHECK(shown(slot, "drying_badge_complete"));
    CHECK_FALSE(shown(slot, "drying_badge_active"));

    lv_subject_set_int(drying, static_cast<int>(ZoneDryingState::Cancelled));
    CHECK(shown(slot, "drying_badge_cancelled"));
    CHECK_FALSE(shown(slot, "drying_badge_complete"));

    // Moved to another lane, the badge follows that lane and no longer this one.
    ui_ams_slot_set_index(slot, 2);
    lv_subject_set_int(ams.get_slot_drying_subject(2), static_cast<int>(ZoneDryingState::Idle));
    CHECK_FALSE(shown(slot, "drying_badge"));
    lv_subject_set_int(drying, static_cast<int>(ZoneDryingState::Active));
    CHECK_FALSE(shown(slot, "drying_badge"));

    lv_subject_set_int(drying, static_cast<int>(ZoneDryingState::Idle));
    lv_obj_delete(slot);
    ams.clear_backends();
}

TEST_CASE_METHOD(LVGLUITestFixture, "The dryer page's halo breathes only while its unit dries",
                 "[ams][unit-art][glow][dryer_halo]") {
    using helix::ui::get_ams_environment_overlay;
    auto& display = DisplaySettingsManager::instance();
    const bool prev_animations = display.get_animations_enabled();
    display.set_animations_enabled(true);

    auto mock = std::make_unique<AmsBackendMock>(4);
    mock->set_ace_identity();
    mock->set_dryer_enabled(true);
    mock->set_environment_mode("dryer");
    REQUIRE(mock->start().success());
    auto* backend = mock.get();
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    auto& overlay = get_ams_environment_overlay();
    overlay.init_subjects();
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);
    const auto& halo = overlay.dryer_halo();
    // Shown, as a push leaves it: the halo runs nothing on a hidden page.
    lv_obj_set_hidden(root, false);

    const auto drain = [this]() {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(10);
    };
    overlay.on_activate();
    drain();
    CHECK_FALSE(halo.animating());

    REQUIRE(backend->start_drying(55.0f, 240, -1, 0).success());
    overlay.refresh();
    drain();
    CHECK(halo.animating());

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    drain();
    CHECK_FALSE(halo.animating());
    overlay.refresh(); // select_zone() and the keypad still publish on a closed overlay
    CHECK_FALSE(halo.animating());

    overlay.on_activate();
    drain();
    REQUIRE(halo.animating());
    REQUIRE(backend->stop_drying(0).success());
    overlay.refresh();
    drain();
    CHECK_FALSE(halo.animating());

    // Destroying the widgets while drying leaves no timer behind.
    REQUIRE(backend->start_drying(55.0f, 240, -1, 0).success());
    overlay.refresh();
    drain();
    REQUIRE(halo.animating());
    lv_obj_delete(root);
    drain();
    CHECK_FALSE(halo.animating());

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    drain();
    AmsState::instance().set_backend(nullptr);
    display.set_animations_enabled(prev_animations);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "With no loaded material the dryer fields follow the shown preset",
                 "[ams][dryer]") {
    using helix::ui::get_ams_environment_overlay;
    auto mock = std::make_unique<AmsBackendMock>(4);
    mock->set_ace_identity();
    mock->set_dryer_enabled(true);
    mock->set_environment_mode("dryer");
    REQUIRE(mock->start().success());
    for (int i = 0; i < 4; ++i) {
        SlotInfo empty = mock->get_slot_info(i);
        empty.material.clear();
        REQUIRE(mock->apply_user_edit(i, empty).success());
    }
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    auto& overlay = get_ams_environment_overlay();
    overlay.init_subjects();
    overlay.register_callbacks();
    lv_obj_t* root = overlay.create(test_screen());
    REQUIRE(root != nullptr);
    lv_obj_t* dropdown = lv_obj_find_by_name(root, "preset_dropdown");
    lv_obj_t* temp = lv_obj_find_by_name(root, "temp_input");
    REQUIRE(dropdown != nullptr);
    REQUIRE(temp != nullptr);
    const auto shown_preset = [dropdown]() {
        char buf[64];
        lv_dropdown_get_selected_str(dropdown, buf, sizeof(buf));
        return std::string(buf);
    };
    const auto temp_text = [temp]() { return std::string(lv_textarea_get_text(temp)); };

    overlay.on_activate();
    overlay.refresh();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_dropdown_get_option_count(dropdown) > 1);
    // "PLA · 45°C · 4h": the field holds the same temperature the label names.
    CHECK(shown_preset().find(" " + temp_text()) != std::string::npos);

    // A refresh keeps the preset the user picked.
    lv_dropdown_set_selected(dropdown, 1);
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    overlay.refresh();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_dropdown_get_selected(dropdown) == 1);
    CHECK(shown_preset().find(" " + temp_text()) != std::string::npos);

    overlay.on_deactivate(DeactivateReason::NavigateAway);
    helix::ui::UpdateQueue::instance().drain();
    AmsState::instance().clear_backends();
}

// The detail env chip and the viewed unit's disconnected flag describe the
//        unit they name for ANY unit index, not only those with per-unit subjects.

namespace {

// Enough units that the last two sit past the per-unit subjects.
constexpr int kUnits = AmsState::kMaxUnits + 4;
constexpr int kLast = kUnits - 1;
// A unit past the per-unit subjects.
constexpr int kPast = AmsState::kMaxUnits + 2;

class FleetMock : public AmsBackendMock {
  public:
    FleetMock() : AmsBackendMock(kUnits * 4) {}

    float temp_of(int u) const {
        return 20.0f + static_cast<float>(u);
    }

    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        info.units.clear();
        for (int u = 0; u < kUnits; ++u) {
            AmsUnit unit;
            unit.unit_index = u;
            unit.name = "fleet_unit_" + std::to_string(u);
            unit.slot_count = 4;
            unit.first_slot_global_index = u * 4;
            unit.connected = !(u == disconnected_unit);
            EnvironmentData env;
            env.temperature_c = temp_of(u) + bump;
            env.humidity_pct = 30.0f + static_cast<float>(u);
            env.has_humidity = (u != kLast);
            unit.environment = env;
            for (int s = 0; s < 4; ++s) {
                SlotInfo slot;
                slot.slot_index = s;
                slot.global_index = u * 4 + s;
                unit.slots.push_back(slot);
            }
            info.units.push_back(unit);
        }
        info.total_slots = kUnits * 4;
        return info;
    }

    DryerInfo get_dryer_info(int unit = 0) const override {
        DryerInfo d;
        d.supported = true;
        d.active = (unit == drying_unit);
        d.remaining_min = remaining_min;
        return d;
    }

    int remaining_min = 135;
    int disconnected_unit = -1;
    int drying_unit = kPast;
    float bump = 0.0f;
};

FleetMock* install() {
    AmsState::instance().deinit_subjects();
    auto mock = std::make_unique<FleetMock>();
    FleetMock* raw = mock.get();
    REQUIRE(mock->start().success());
    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();
    return raw;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "The environment overlay of a unit past the per-unit subjects stays live",
                 "[ams][pages][env]") {
    FleetMock* mock = install();
    auto& ams = AmsState::instance();
    // The unit view points the env chip's mirror at the unit on screen, and its overlay
    // opens for that unit.
    ams.set_detail_env_unit(kPast);
    helix::ui::UpdateQueue::instance().drain();

    StaticPanelRegistry::instance().destroy_all();
    helix::ui::UpdateQueue::instance().drain();
    auto& overlay = helix::ui::get_ams_environment_overlay();
    overlay.show_zone(test_screen(), mock->get_environment_zones(kPast), 0, false);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);
    REQUIRE(subject_string("ams_env_overlay_temp_text").rfind(std::to_string(20 + kPast), 0) == 0);

    mock->bump = 5.0f;
    ams.sync_from_backend();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);
    CHECK(subject_string("ams_env_overlay_temp_text").rfind(std::to_string(25 + kPast), 0) == 0);

    NavigationManager::instance().go_back();
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(10);
    AmsState::instance().deinit_subjects();
}
