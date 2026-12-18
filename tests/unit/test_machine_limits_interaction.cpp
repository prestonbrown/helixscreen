// SPDX-License-Identifier: GPL-3.0-or-later
// Interaction tests for the Machine Limits overlay: which SET_VELOCITY_LIMIT goes out
// for a slider release, how edits debounce, and what Reset sends back.

#include "ui_nav_manager.h"
#include "ui_settings_machine_limits.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <array>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

struct MachineLimitsInteractionFixture : LVGLUITestFixture {
    std::array<lv_obj_t*, kUiPanelCount> panels{};
    PrinterState state;
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::GENERIC_COREXY};
    std::unique_ptr<MoonrakerAPI> api;

    MachineLimitsInteractionFixture() {
        for (auto& p : panels) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels.data());
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPI>(client, state);
        auto& overlay = helix::settings::get_machine_limits_overlay();
        overlay.set_api(api.get());
        REQUIRE(overlay.show(lv_screen_active()));
        pump(5, 20);
        client.clear_gcode_script_history();
    }

    ~MachineLimitsInteractionFixture() {
        helix::settings::get_machine_limits_overlay().set_api(nullptr);
        StaticPanelRegistry::instance().destroy_all();
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }

    void pump(int rounds, int ms) {
        for (int i = 0; i < rounds; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(ms);
        }
    }

    lv_obj_t* named(const char* name) {
        lv_obj_t* o = lv_obj_find_by_name(lv_screen_active(), name);
        REQUIRE(o != nullptr);
        return o;
    }

    /// Moves a slider the way a drag does: new value, then the release the XML listens for.
    void release_slider_at(const char* name, int pos) {
        lv_obj_t* s = named(name);
        lv_slider_set_value(s, pos, LV_ANIM_OFF);
        lv_obj_send_event(s, LV_EVENT_RELEASED, nullptr);
    }

    std::vector<std::string> limit_scripts() {
        std::vector<std::string> out;
        for (const auto& g : client.gcode_script_history()) {
            if (g.rfind("SET_VELOCITY_LIMIT", 0) == 0) {
                out.push_back(g);
            }
        }
        return out;
    }
};

} // namespace

TEST_CASE_METHOD(MachineLimitsInteractionFixture,
                 "Machine Limits: releasing the velocity slider sends that velocity after the "
                 "debounce, not before",
                 "[machine_limits][ui_interaction]") {
    release_slider_at("max_velocity_slider", 333);

    // Debounced: nothing goes out while the user could still be adjusting.
    pump(1, 50);
    REQUIRE(limit_scripts().empty());

    pump(4, 100);
    const auto sent = limit_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].find("VELOCITY=333.0") != std::string::npos);
}

TEST_CASE_METHOD(MachineLimitsInteractionFixture,
                 "Machine Limits: several quick slider releases collapse to one command with the "
                 "last values",
                 "[machine_limits][ui_interaction]") {
    release_slider_at("max_velocity_slider", 200);
    pump(1, 50);
    release_slider_at("max_accel_slider", 4000);
    pump(1, 50);
    release_slider_at("max_velocity_slider", 250);
    pump(5, 100);

    const auto sent = limit_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].find("VELOCITY=250.0") != std::string::npos);
    CHECK(sent[0].find("ACCEL=4000.0") != std::string::npos);
}

TEST_CASE_METHOD(MachineLimitsInteractionFixture,
                 "Machine Limits: the square corner velocity slider sends real mm/s, not slider "
                 "tenths",
                 "[machine_limits][ui_interaction]") {
    lv_obj_t* scv = named("square_corner_velocity_slider");
    // 70 on the slider is 7.0 mm/s; the printer must see 7, never 70.
    REQUIRE(lv_slider_get_max_value(scv) >= 70);
    release_slider_at("square_corner_velocity_slider", 70);
    pump(5, 100);

    const auto sent = limit_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].find("SQUARE_CORNER_VELOCITY=7.0") != std::string::npos);
}

TEST_CASE_METHOD(MachineLimitsInteractionFixture,
                 "Machine Limits: Reset sends the printer's original values back at once",
                 "[machine_limits][ui_interaction]") {
    lv_obj_t* vel = named("max_velocity_slider");
    const int original = lv_slider_get_value(vel);
    const int moved = original == 333 ? 334 : 333;

    release_slider_at("max_velocity_slider", moved);
    pump(5, 100);
    REQUIRE(limit_scripts().size() == 1);
    client.clear_gcode_script_history();

    lv_obj_send_event(named("btn_reset"), LV_EVENT_CLICKED, nullptr);
    pump(2, 20); // well inside the debounce window: Reset applies immediately

    const auto sent = limit_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].find("VELOCITY=" + std::to_string(original) + ".0") != std::string::npos);
    CHECK(lv_slider_get_value(vel) == original);
}

TEST_CASE_METHOD(MachineLimitsInteractionFixture,
                 "Machine Limits: a slider edit still pending when the overlay closes is flushed",
                 "[machine_limits][ui_interaction]") {
    release_slider_at("max_accel_slider", 5000);
    REQUIRE(limit_scripts().empty());

    NavigationManager::instance().go_back();
    pump(2, 20);

    const auto sent = limit_scripts();
    REQUIRE(sent.size() == 1);
    CHECK(sent[0].find("ACCEL=5000.0") != std::string::npos);
}
