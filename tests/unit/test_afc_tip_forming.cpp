// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_afc_tip_forming.cpp
 * @brief AFC's tip forming capability: what it reads from configfile.settings, the
 *        commands a tune sends, and the AFC.cfg lines a save writes (#2187).
 *
 * Run with: ./build/bin/helix-tests "[afc_tip_forming]"
 */

#include "test_helpers/afc_test_fixtures.h"

using namespace helix;

namespace {

/// A configfile query answer holding [AFC] and [AFC_form_tip] as Klipper keys them.
nlohmann::json settings_response(const std::string& form_tip_cmd, bool with_section) {
    nlohmann::json settings = {{"afc", {{"form_tip_cmd", form_tip_cmd}}}};
    if (with_section) {
        settings["afc_form_tip"] = {
            {"cooling_moves", 4}, {"unloading_speed_start", 40.0}, {"unloading_speed", 15.0}};
    }
    return {{"result", {{"status", {{"configfile", {{"settings", settings}}}}}}}};
}

class TipBackend : public AmsBackendAfcTestHelper {
  public:
    TipBackend() {
        initialize_test_lanes(4);
    }
    bool toolhead_homed() const override {
        return true;
    }
    void answer(const std::string& form_tip_cmd, bool with_section) {
        AfcTestAccess::apply_configfile_topology(
            *this, parse_configfile_topology(settings_response(form_tip_cmd, with_section)));
    }
};

const char* kAfcCfg = R"([AFC]
form_tip: False

[AFC_form_tip]
cooling_moves: 4            # strokes
unloading_speed_start: 40
unloading_speed: 15
)";

tip::TipFormValues tuned() {
    tip::TipFormValues v = tip::values_from_settings(
        {{"cooling_moves", 4}, {"unloading_speed_start", 40.0}, {"unloading_speed", 15.0}});
    v.cooling_moves = 8;
    v.unloading_speed_start = 80;
    v.unloading_speed = 40;
    return v;
}

} // namespace

TEST_CASE("AFC reads its tip forming values and macro from configfile.settings",
          "[afc_tip_forming]") {
    const auto topo =
        AmsBackendAfc::parse_configfile_topology(settings_response("AFC", /*with_section=*/true));
    REQUIRE(topo.tip_form.has_value());
    CHECK(topo.tip_form->cooling_moves == 4);
    CHECK(topo.tip_form->unloading_speed == Catch::Approx(15.0f));
    CHECK(topo.form_tip_cmd == "AFC");
    CHECK_FALSE(AmsBackendAfc::parse_configfile_topology(settings_response("AFC", false))
                    .tip_form.has_value());
}

TEST_CASE("AFC tip forming is tunable only with its own routine configured", "[afc_tip_forming]") {
    TipBackend b;
    auto* tf = b.as<ITipForming>();
    REQUIRE(tf != nullptr);
    CHECK_FALSE(tf->tip_forming_unavailable_reason().empty()); // nothing read yet

    SECTION("no [AFC_form_tip]") {
        b.answer("AFC", false);
        CHECK_FALSE(tf->tip_forming_unavailable_reason().empty());
    }
    SECTION("AFC's own routine") {
        b.answer("AFC", true);
        CHECK(tf->tip_forming_unavailable_reason().empty());
        CHECK(tf->tip_forming_values().unloading_speed_start == Catch::Approx(40.0f));
    }
    SECTION("a custom macro") {
        b.answer("_MY_TIP", true);
        CHECK_FALSE(tf->tip_forming_unavailable_reason().empty());
    }
}

TEST_CASE("AFC tries values with SET_TIP_FORMING and switches unloads with AFC_TOGGLE_MACRO",
          "[afc_tip_forming]") {
    TipBackend b;
    b.answer("AFC", true);
    auto* tf = b.as<ITipForming>();
    tf->apply_tip_forming(tuned());
    CHECK(b.has_gcode(tip::set_command(tuned())));
    // A runtime try is not what the file holds.
    CHECK(tf->tip_forming_values().cooling_moves == 4);

    CHECK_FALSE(tf->tip_forming_enabled());
    tf->set_tip_forming_enabled(true);
    CHECK(b.has_gcode("AFC_TOGGLE_MACRO FORM_TIP=1"));
    CHECK(tf->tip_forming_enabled());
}

TEST_CASE("AFC runs a pass's steps on the lane and answers when each ends", "[afc_tip_forming]") {
    TipBackend b;
    auto* tf = b.as<ITipForming>();
    int answers = 0;
    bool last_ok = false;
    auto done = [&](bool ok, const std::string&) {
        ++answers;
        last_ok = ok;
    };

    tf->run_tip_forming_step(ITipForming::Step::Load, 1, done);
    CHECK(b.captured_gcodes.back() == "CHANGE_TOOL LANE=lane2");
    CHECK(answers == 0);
    REQUIRE(b.pending_gcode_complete);
    b.pending_gcode_complete();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(answers == 1);
    CHECK(last_ok);

    tf->run_tip_forming_step(ITipForming::Step::Unload, 1, done);
    CHECK(b.captured_gcodes.back() == "TOOL_UNLOAD LANE=lane2");
    tf->run_tip_forming_step(ITipForming::Step::Eject, 1, done);
    CHECK(b.captured_gcodes.back() == "LANE_UNLOAD LANE=lane2");
    REQUIRE(b.pending_gcode_error);
    MoonrakerError err;
    err.message = "Lane is loaded in toolhead";
    b.pending_gcode_error(err);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(last_ok);

    tf->run_tip_forming_step(ITipForming::Step::Load, 9, done);
    CHECK_FALSE(last_ok); // no such lane
}

TEST_CASE("AFC saves the changed values into AFC.cfg's tip forming section", "[afc_tip_forming]") {
    TipBackend b;
    b.answer("AFC", true);
    AfcTestAccess::afc_config(b) = std::make_unique<AfcConfigManager>(nullptr);
    AfcTestAccess::afc_config(b)->load_from_string(kAfcCfg, "AFC/AFC.cfg");

    b.as<ITipForming>()->save_tip_forming(tuned(), /*turn_on=*/true, nullptr);
    const std::string text = AfcTestAccess::afc_config(b)->parser().serialize();
    CHECK(text.find("cooling_moves: 8") != std::string::npos);
    CHECK(text.find("# strokes") != std::string::npos);
    CHECK(text.find("unloading_speed_start: 80") != std::string::npos);
    CHECK(text.find("unloading_speed: 40") != std::string::npos);
    CHECK(text.find("form_tip: True") != std::string::npos);
}

TEST_CASE("AFC with no tip forming section in AFC.cfg names the lines to add",
          "[afc_tip_forming]") {
    TipBackend b;
    b.answer("AFC", true);
    AfcTestAccess::afc_config(b) = std::make_unique<AfcConfigManager>(nullptr);
    AfcTestAccess::afc_config(b)->load_from_string("[AFC]\nform_tip: True\n", "AFC/AFC.cfg");
    bool ok = true;
    std::string error;
    b.as<ITipForming>()->save_tip_forming(tuned(), false, [&](bool o, const std::string& e) {
        ok = o;
        error = e;
    });
    CHECK_FALSE(ok);
    CHECK(error.find("[AFC_form_tip]") != std::string::npos);
    CHECK(error.find("cooling_moves: 8") != std::string::npos);
}
