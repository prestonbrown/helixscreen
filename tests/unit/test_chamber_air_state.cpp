// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_chamber_air_notices.h"

#include "../helix_test_fixture.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "chamber_air_modes.h"
#include "chamber_air_settings.h"
#include "chamber_air_state.h"
#include "config.h"
#include "printer_discovery.h"
#include "runtime_config.h"

#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ChamberAirState;
using helix::Config;
using helix::PrinterDiscovery;
using nlohmann::json;
namespace air = helix::chamber_air;
using air::AirMode;

namespace {

PrinterDiscovery hw_with(std::initializer_list<const char*> names) {
    json objects = json::array();
    for (const char* n : names) {
        objects.push_back(n);
    }
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

PrinterDiscovery u1() {
    return hw_with({"purifier", "fm175xx_reader", "tool", "extruder"});
}

air::Reading frame(const PrinterDiscovery& hw, json fields) {
    return air::read_status(hw, json{{"purifier", std::move(fields)}});
}

struct Fixture : HelixTestFixture {
    ChamberAirState state;
    std::vector<std::pair<bool, bool>> edges;
    Fixture() {
        state.init_subjects(false);
        state.set_presence_edge_handler(
            [this](bool present, bool at_startup) { edges.emplace_back(present, at_startup); });
    }
    ~Fixture() override {
        state.deinit_subjects();
    }
    int available() {
        return lv_subject_get_int(state.available_subject());
    }
    int mode() {
        return lv_subject_get_int(state.mode_subject());
    }
};

struct SettingsFixture : HelixTestFixture {
    SettingsFixture() {
        erase();
    }
    ~SettingsFixture() {
        erase();
    }
    /// As though this printer never stored targets: a null node reads as unset.
    static void erase() {
        Config* cfg = Config::get_instance();
        REQUIRE(cfg != nullptr);
        cfg->set<json>(cfg->df() + "chamber_air", json());
    }
};

} // namespace

TEST_CASE_METHOD(Fixture, "chamber air state: a frame that says nothing keeps every reading",
                 "[chamber_air_state]") {
    const PrinterDiscovery hw = u1();
    state.set_hardware(hw);
    state.apply(frame(hw, {{"power_detected", true},
                           {"mode", 1},
                           {"inner_fan_work_time", 3600.0},
                           {"exhaust_fan", {{"speed", 0.6}, {"speed_threshold", 0.4}}},
                           {"inner_fan", {{"speed", 0.0}, {"speed_threshold", 0.3}}}}));
    REQUIRE(available() == 1);
    state.apply(air::read_status(hw, json{{"toolhead", json::object()}}));
    CHECK(available() == 1);
    CHECK(mode() == static_cast<int>(AirMode::Exhaust));
    CHECK(state.filter_seconds() == Catch::Approx(3600.0));
    CHECK(lv_subject_get_int(state.exhaust_pct_subject()) == 60);
    CHECK(state.threshold_pct(air::FanRole::Exhaust) == 40);
    CHECK(state.threshold_pct(air::FanRole::Recirculate) == 30);
}

TEST_CASE_METHOD(Fixture, "chamber air state: removal hides control and fires an edge",
                 "[chamber_air_state]") {
    const PrinterDiscovery hw = u1();
    state.set_hardware(hw);
    state.apply(frame(hw, {{"power_detected", true}, {"mode", 1}}));
    state.apply(frame(hw, {{"power_detected", false}, {"mode", 0}}));
    CHECK(available() == 0);
    // No mode is shown while nothing can be controlled.
    CHECK(mode() == -1);
    REQUIRE(edges.size() == 2);
    CHECK(edges[0] == std::make_pair(true, true));
    CHECK(edges[1] == std::make_pair(false, false));
}

TEST_CASE_METHOD(Fixture, "chamber air state: the first reading is a startup edge, not a change",
                 "[chamber_air_state]") {
    const PrinterDiscovery hw = u1();
    state.set_hardware(hw);
    state.apply(frame(hw, {{"power_detected", false}}));
    REQUIRE(edges.size() == 1);
    CHECK(edges[0] == std::make_pair(false, true));
    // A repeat of the same reading is no edge.
    state.apply(frame(hw, {{"power_detected", false}}));
    CHECK(edges.size() == 1);
    state.apply(frame(hw, {{"power_detected", true}}));
    REQUIRE(edges.size() == 2);
    CHECK(edges[1] == std::make_pair(true, false));
}

TEST_CASE_METHOD(Fixture, "chamber air state: an always-present provider is available at once",
                 "[chamber_air_state]") {
    const PrinterDiscovery hw = hw_with({"extruder", "gcode_macro AIR_CIRCULATION_STOP"});
    state.set_hardware(hw);
    CHECK(available() == 1);
    CHECK(mode() == -1);
    CHECK(edges.empty());
}

TEST_CASE_METHOD(SettingsFixture,
                 "chamber air settings: the sliders' subjects load the stored targets",
                 "[chamber_air][settings]") {
    air::save_targets({38.0, 70, 40});
    ChamberAirState state;
    state.init_subjects(false);
    state.set_hardware(u1());
    const air::ModeTargets loaded = state.targets();
    CHECK(loaded.target_c == Catch::Approx(38.0));
    CHECK(loaded.exhaust_pct == 70);
    CHECK(loaded.recirculate_pct == 40);
    state.deinit_subjects();
}

using helix::ui::ChamberAirNotice;
using helix::ui::decide_chamber_air_notice;

TEST_CASE("chamber air notices: which notice a presence reading calls for",
          "[chamber_air][notices]") {
    // present, at_startup, first_fit_shown, print_active
    CHECK(decide_chamber_air_notice(true, false, false, false) == ChamberAirNotice::FirstFit);
    // Booting with the accessory already fitted still says so, once.
    CHECK(decide_chamber_air_notice(true, true, false, false) == ChamberAirNotice::FirstFit);
    CHECK(decide_chamber_air_notice(true, true, true, false) == ChamberAirNotice::None);
    CHECK(decide_chamber_air_notice(true, false, true, false) == ChamberAirNotice::None);
    // A first fit during a print waits for the print to end.
    CHECK(decide_chamber_air_notice(true, false, false, true) == ChamberAirNotice::None);
    // Removal is warned every time, mid-print included, but connecting without it is not
    // a removal.
    CHECK(decide_chamber_air_notice(false, false, true, false) == ChamberAirNotice::Removed);
    CHECK(decide_chamber_air_notice(false, false, false, true) == ChamberAirNotice::Removed);
    CHECK(decide_chamber_air_notice(false, true, false, false) == ChamberAirNotice::None);
}
