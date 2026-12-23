// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../../include/pause_cause.h"
#include "../../include/snapmaker_resume.h"
#include "ams_status_json.h"
#include "snapmaker_channel_state.h"
#include "snapmaker_exceptions.h"
#include "snapmaker_feed_mode.h"
#include "snapmaker_print_preferences.h"
#include "snapmaker_status_parse.h"
#include "start_block_steps.h"

#include <fstream>
#include <iterator>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::snapmaker;
using namespace helix::snapmaker::feed_mode;
using json = nlohmann::json;
using helix::classify_pause;
using helix::PauseCause;
using helix::PauseSignals;
using helix::scan_start_block;
using helix::snapmaker_terminal_matchers;
using Kind = helix::StartBlockStepKind;

// The Snapmaker U1 channel_state classifier and the op-outcome resolver. Pure:
// no backend, no LVGL.

TEST_CASE("channel state: the table and its prefix and suffix fallback",
          "[snapmaker][channel_state]") {
    enum class Latch { Keep, Sets, Clears };
    struct Row {
        const char* state;
        AmsAction action;
        int phase;
        bool terminal;
        bool fail;
        Latch latch = Latch::Keep;
    };
    // Literal expectations: load/manual/preload phases are Home 0, Select 1,
    // Feed 2, Heat 3, Extrude 4, Purge 5; unload is Home 0, Select 1, Heat 2,
    // Retract 3.
    const Row rows[] = {
        // Table states.
        {"load_finish", AmsAction::IDLE, -1, true, false, Latch::Sets},
        {"unload_finish", AmsAction::IDLE, -1, true, false, Latch::Clears},
        // Rests the channel and clears the latch but ends no op.
        {"preload_finish", AmsAction::IDLE, -1, false, false, Latch::Clears},
        // A finished manual extrude is not a load.
        {"manual_sta_finish", AmsAction::IDLE, -1, true, false},
        {"preload_fail", AmsAction::ERROR, -1, false, true},
        {"load_fail", AmsAction::ERROR, -1, false, true},
        {"unload_fail", AmsAction::ERROR, -1, false, true},
        {"manual_sta_prepare_fail", AmsAction::ERROR, -1, false, true},
        {"manual_sta_extrude_fail", AmsAction::ERROR, -1, false, true},
        {"manual_sta_flush_fail", AmsAction::ERROR, -1, false, true},
        {"manual_sta_fail", AmsAction::ERROR, -1, false, true},
        // Fallback by prefix and suffix.
        {"load_future_homing", AmsAction::LOADING, 0, false, false},
        {"load_future_prepare", AmsAction::LOADING, 0, false, false},
        {"load_future_picking", AmsAction::LOADING, 1, false, false},
        {"load_future_feeding", AmsAction::LOADING, 2, false, false},
        {"load_future_heating", AmsAction::LOADING, 3, false, false},
        {"load_future_extruding", AmsAction::LOADING, 4, false, false},
        {"load_future_flushing", AmsAction::LOADING, 5, false, false},
        {"load_future_spinning", AmsAction::LOADING, -1, false, false},
        {"preload_future_feeding", AmsAction::LOADING, 2, false, false},
        {"manual_sta_future_heating", AmsAction::LOADING, 3, false, false},
        {"unload_future_homing", AmsAction::UNLOADING, 0, false, false},
        {"unload_future_picking", AmsAction::UNLOADING, 1, false, false},
        {"unload_future_heating", AmsAction::UNLOADING, 2, false, false},
        {"unload_future_pulling", AmsAction::UNLOADING, 3, false, false},
        {"load_future_fail", AmsAction::ERROR, -1, false, true},
        {"unload_future_fail", AmsAction::ERROR, -1, false, true},
        {"load_future_finish", AmsAction::IDLE, -1, true, false},
        {"unload_future_finish", AmsAction::IDLE, -1, true, false},
        {"something_else", AmsAction::IDLE, -1, false, false},
        // A bare suffix names no op.
        {"_fail", AmsAction::IDLE, -1, false, false},
        {"_finish", AmsAction::IDLE, -1, false, false},
        {"", AmsAction::IDLE, -1, false, false},
    };
    for (const auto& r : rows) {
        CAPTURE(r.state);
        const auto info = classify_channel_state(r.state);
        CHECK(info.action == r.action);
        CHECK(info.phase == r.phase);
        CHECK(info.is_terminal == r.terminal);
        CHECK(info.is_fail == r.fail);
        CHECK(info.sets_loaded == (r.latch == Latch::Sets));
        CHECK(info.clears_loaded == (r.latch == Latch::Clears));
        CHECK_FALSE(info.ignore);
    }

    // The factory self-test is ignored.
    CHECK(classify_channel_state("test").ignore);
    CHECK(classify_channel_state("test").action == AmsAction::IDLE);
}

TEST_CASE("channel_state_in_progress: only load and unload steps count",
          "[snapmaker][channel_state]") {
    CHECK(channel_state_in_progress("load_heating"));
    CHECK(channel_state_in_progress("unload_doing"));
    CHECK(channel_state_in_progress("preload_feeding"));
    CHECK(channel_state_in_progress("manual_sta_flushing"));
    CHECK(channel_state_in_progress("unload_novel_retracting"));
    for (const char* s : {"", "none", "inited", "wait_insert", "load_finish", "load_fail",
                          "preload_finish", "test"}) {
        CAPTURE(s);
        CHECK_FALSE(channel_state_in_progress(s));
    }
}

TEST_CASE("resolve_op_outcome: an op's end is reported once, when the channel rests",
          "[snapmaker][channel_state]") {
    struct Row {
        const char* state;
        const char* last_action;
        const char* action;
        const char* held_in;
        const char* outcome; // "": none
        const char* held;
    };
    const Row rows[] = {
        // channel_state kept the resting state while the action moved to the op's end.
        {"wait_insert", "load_extruding", "load_finish", "", "load_finish", ""},
        {"preload_finish", "load_feeding", "load_fail", "", "load_fail", ""},
        // Still stepping: held until the channel settles, with no further action change.
        {"load_flushing", "load_extruding", "load_finish", "", "", "load_finish"},
        {"wait_insert", "load_finish", "load_finish", "load_finish", "load_finish", ""},
        // A new step drops a held outcome.
        {"unload_heating", "load_finish", "unload_prepare", "load_finish", "", ""},
        // First value, or unchanged: an op that ended before anyone watched.
        {"wait_insert", "", "load_finish", "", "", ""},
        {"wait_insert", "load_finish", "load_finish", "", "", ""},
        // The channel reports the end itself.
        {"load_finish", "load_flushing", "load_finish", "", "", ""},
        {"load_fail", "load_feeding", "load_fail", "", "", ""},
        // The factory test state and a blank channel hold it.
        {"test", "load_extruding", "load_finish", "", "", "load_finish"},
        {"", "load_extruding", "load_finish", "", "", "load_finish"},
    };
    for (const Row& r : rows) {
        CAPTURE(r.state, r.last_action, r.action, r.held_in);
        const auto result = resolve_op_outcome(r.state, r.last_action, r.action, r.held_in);
        CHECK(result.outcome.value_or("") == r.outcome);
        CHECK(result.held == r.held);
    }
}

TEST_CASE("every standing fault is read, not just the first", "[snapmaker][exceptions]") {
    // The list is read entry by entry; the array is never flattened into one
    // payload, which would lose everything after the first fault.
    nlohmann::json s = nlohmann::json::object();
    s["exception_manager"] = {{"exceptions",
                               {{{"id", 530},
                                 {"index", 0},
                                 {"code", 11},
                                 {"level", 3},
                                 {"message", "The plate has not been removed"},
                                 {"is_persistent", false}},
                                {{"id", 531},
                                 {"index", 0},
                                 {"code", 16},
                                 {"level", 2},
                                 {"message", "Cannot change while printing"},
                                 {"is_persistent", 1}}}}};
    auto v = read_active_exceptions(s);
    REQUIRE(v.size() == 2);
    REQUIRE(v[1].code.id == 531);
    REQUIRE(v[1].code.level == 2);
    REQUIRE(v[1].persistent == true);
}

TEST_CASE("a fault with a missing level or a text code keeps the firmware's message",
          "[snapmaker][exceptions]") {
    // A missing level reads 0, which maps to Cancel; a payload's shape is data, so a
    // string where a number belongs is skipped, never parsed.
    nlohmann::json s = nlohmann::json::object();
    s["exception_manager"] = {{"exceptions",
                               {{{"id", 999},
                                 {"index", 0},
                                 {"code", "0011"},
                                 {"message", "Firmware's own words"},
                                 {"is_persistent", true}}}}};
    const auto v = read_active_exceptions(s);
    REQUIRE(v.size() == 1);
    CHECK(v[0].message == "Firmware's own words");
    CHECK(v[0].code.code == 0);
    CHECK(v[0].code.level == 0);
    CHECK(severity_of(v[0].code.level) == ExceptionSeverity::Cancel);
    CHECK(v[0].persistent);
}

TEST_CASE("feed mode: the stock wiring names each head's module and channel",
          "[snapmaker][feed_mode]") {
    CHECK(stock_channel(0) == FeedChannel{"left", 1});
    CHECK(stock_channel(1) == FeedChannel{"left", 0});
    CHECK(stock_channel(2) == FeedChannel{"right", 0});
    CHECK(stock_channel(3) == FeedChannel{"right", 1});
    CHECK_FALSE(stock_channel(-1).has_value());
    CHECK_FALSE(stock_channel(4).has_value());
}

TEST_CASE("feed mode: the macro's sequences decide the map", "[snapmaker][feed_mode]") {
    const nlohmann::json macro = {{"module_sequence", {"right", "right", "left", "left"}},
                                  {"channel_sequence", {0, 1, 1, 0}}};
    const FeedChannelMap map = read_channel_map(&macro);
    CHECK(map[0] == FeedChannel{"right", 0});
    CHECK(map[1] == FeedChannel{"right", 1});
    CHECK(map[2] == FeedChannel{"left", 1});
    CHECK(map[3] == FeedChannel{"left", 0});
}

TEST_CASE("feed mode: the command names the module, the channel and the mode",
          "[snapmaker][feed_mode]") {
    CHECK(auto_mode_gcode({"left", 1}, true) == "FEED_AUTO MODULE=left CHANNEL=1 AUTO=1");
    CHECK(auto_mode_gcode({"right", 0}, false) == "FEED_AUTO MODULE=right CHANNEL=0 AUTO=0");
}

TEST_CASE("Snapmaker status parse reads only the extruder fields a frame carries",
          "[snapmaker][status_parse]") {
    const auto d = snapmaker::parse_extruder_delta(json{{"temperature", 215.5}});
    CHECK_FALSE(d.park_pin);

    const auto named = snapmaker::parse_extruder_delta(
        json{{"park_pin", false}, {"extruder_offset", json::array({1.5})}});
    REQUIRE(named.park_pin);
    CHECK(*named.park_pin == false);
    REQUIRE(named.extruder_offset[0]);
    CHECK_FALSE(named.extruder_offset[1]);
}

TEST_CASE("Snapmaker status parse refuses fields of the wrong type", "[snapmaker][status_parse]") {
    const auto d = snapmaker::parse_extruder_delta(
        json{{"state", 3}, {"park_pin", "yes"}, {"switch_count", "7"}, {"extruder_offset", "x"}});
    CHECK_FALSE(d.state);
    CHECK_FALSE(d.park_pin);
    CHECK_FALSE(d.switch_count);
    CHECK_FALSE(d.extruder_offset[0]);
}

TEST_CASE("Snapmaker status parse reads print_task_config without inventing what it omits",
          "[snapmaker][status_parse]") {
    const auto none = snapmaker::parse_status(json::object());
    CHECK_FALSE(none.print_task_config);

    const auto d = snapmaker::parse_status(
        json{{"print_task_config", json{{"extruder_map_table", json::array({2, 7, "x", -1, 3})},
                                        {"extruders_used", json::array({true, 1, false})},
                                        {"filament_exist", json::array({true, false})},
                                        {"filament_type", json::array({"PLA", 5, "PETG"})},
                                        {"filament_color_rgba", json::array({"112233FF", "FFF"})},
                                        {"auto_replenish_filament", true}}}});
    REQUIRE(d.print_task_config);
    const auto& ptc = *d.print_task_config;

    // Out-of-range and non-integer heads are -1, never clamped to head 0.
    REQUIRE(ptc.extruder_map_table);
    CHECK(*ptc.extruder_map_table == std::vector<int>{2, -1, -1, -1, 3});
    REQUIRE(ptc.extruders_used);
    CHECK(*ptc.extruders_used == std::vector<bool>{true, false, false});

    CHECK(ptc.filament_exist[0] == true);
    CHECK(ptc.filament_exist[1] == false);
    CHECK_FALSE(ptc.filament_exist[2]);
    CHECK(ptc.filament_type[0] == "PLA");
    CHECK_FALSE(ptc.filament_type[1]);
    CHECK(ptc.filament_type[2] == "PETG");
    CHECK_FALSE(ptc.filament_vendor[0]);
    CHECK(ptc.preferences.auto_replenish == true);
    CHECK_FALSE(ptc.preferences.end_led_turn_off);

    CHECK_FALSE(snapmaker::parse_status(json{{"print_task_config", json::object()}})
                    .print_task_config->extruder_map_table);
}

// Exception 532 is the defect_detection family: code 1 dirty bed, 2 noodle, 3 residue,
// 4 dirty nozzle. The firmware PAUSEs for all four, so only the hardware-verified
// dirty-bed code (#991) is Terminal. Runout also deactivates virtual_sdcard, so the
// matchers must not key on sdcard state.
TEST_CASE("snapmaker_terminal_matchers classify a pause", "[pause][snapmaker]") {
    struct Row {
        int id;
        int code;
        const char* message;
        bool sdcard_active;
        bool runout;
        PauseCause cause;
    };
    const Row rows[] = {
        {532, 1, "detected dirty bed", true, false, PauseCause::Terminal},
        {532, 2, "detected noodle", false, false, PauseCause::Recoverable},
        {532, 3, "detected residue", false, false, PauseCause::Recoverable},
        {532, 4, "detected dirty nozzle", false, false, PauseCause::Recoverable},
        {-1, -1, "detected dirty bed", true, false, PauseCause::Terminal}, // message only
        {523, -1, "e1_filament runout", false, true, PauseCause::Recoverable},
        {-1, -1, "", true, false, PauseCause::Unknown}, // user pause
    };
    for (const Row& r : rows) {
        CAPTURE(r.id, r.code, r.message);
        PauseSignals s;
        s.exception_id = r.id;
        s.exception_code = r.code;
        s.message = r.message;
        s.sdcard_active = r.sdcard_active;
        s.runout_tripped = r.runout;
        CHECK(classify_pause(s, snapmaker_terminal_matchers()) == r.cause);
    }
}

namespace {
nlohmann::json ptc(const nlohmann::json& fields) {
    nlohmann::json s = nlohmann::json::object();
    s["print_task_config"] = fields;
    return s;
}
} // namespace

TEST_CASE("snapmaker prefs: top-level fields read, omitted ones stay unset", "[snapmaker][prefs]") {
    auto p = read_print_preferences(ptc({
        {"auto_replenish_filament", true},
        {"replenish_ignore_color", false},
        {"filament_entangle_detect", true},
        {"filament_entangle_sen", "medium"},
        {"end_led_turn_off", true},
        {"end_unload_filament", {false, true, false, true}},
    }));
    CHECK(p.auto_replenish == true);
    CHECK(p.replenish_ignore_color == false);
    CHECK(p.filament_entangle_detect == true);
    CHECK(p.filament_entangle_sen == "medium");
    CHECK(p.end_led_turn_off == true);
    CHECK(p.end_unload_filament == std::vector<bool>{false, true, false, true});

    // A delta frame, with integer spellings. The nested reprint_info copy carries
    // same-named fields that are not the stored preferences.
    const auto delta = read_print_preferences(ptc({
        {"filament_entangle_detect", 0},
        {"end_led_turn_off", 1},
        {"reprint_info",
         {{"end_unload_filament", {true, true, true, true}}, {"auto_replenish_filament", true}}},
    }));
    CHECK(delta.filament_entangle_detect == false);
    CHECK(delta.end_led_turn_off == true);
    CHECK_FALSE(delta.auto_replenish.has_value()); // silence is not an off
    CHECK_FALSE(delta.filament_entangle_sen.has_value());
    CHECK(delta.end_unload_filament.empty());

    CHECK(read_print_preferences({{"toolhead", {{"homed_axes", "xyz"}}}}).empty());
}

TEST_CASE("snapmaker prefs: the per-head soft-filament flags read and survive a delta",
          "[snapmaker][prefs][end_unload]") {
    // The end macro never unloads a soft-filament head, whatever the list says.
    auto held = read_print_preferences(ptc({{"filament_soft", {false, true, 0, 1}}}));
    REQUIRE(held.filament_soft == std::vector<bool>{false, true, false, true});
    // A flag about the loaded filament is not a setting to offer.
    REQUIRE(held.empty());

    held.auto_replenish = true;
    held.filament_entangle_sen = "low";
    held.merge(read_print_preferences(ptc({{"filament_entangle_sen", "high"}})));
    CHECK(held.auto_replenish == true);
    CHECK(held.filament_entangle_sen == "high");

    held.merge(read_print_preferences(ptc({{"end_led_turn_off", true}})));
    REQUIRE(held.filament_soft == std::vector<bool>{false, true, false, true});
    held.merge(read_print_preferences(ptc({{"filament_soft", {true, false, false, false}}})));
    REQUIRE(held.filament_soft == std::vector<bool>{true, false, false, false});

    // Read-only: the write never carries it.
    PrintPreferences changes;
    changes.filament_soft = {true};
    REQUIRE(write_print_preferences_gcode(changes).empty());
}

// SET_PRINT_PREFERENCES is a setter: an omitted parameter keeps its stored value, so
// only what changed is sent, and nothing to change renders no command.
TEST_CASE("snapmaker prefs: the write sends only what changed", "[snapmaker][prefs]") {
    PrintPreferences entangle;
    entangle.filament_entangle_detect = true;
    PrintPreferences sensitivity;
    sensitivity.auto_replenish = false;
    sensitivity.filament_entangle_sen = "high";
    PrintPreferences per_tool;
    per_tool.end_unload_filament = {true, false, true, false};
    const std::pair<PrintPreferences, const char*> rows[] = {
        {entangle, "SET_PRINT_PREFERENCES FILAMENT_ENTANGLE_DETECT=1"},
        {sensitivity, "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0 FILAMENT_ENTANGLE_SEN=high"},
        {per_tool, "SET_PRINT_PREFERENCES END_UNLOAD_FILAMENT=[1,0,1,0]"},
        {PrintPreferences{}, ""},
    };
    for (const auto& [changes, command] : rows) {
        CAPTURE(command);
        CHECK(write_print_preferences_gcode(changes) == command);
    }
}

namespace {

std::string fixture(const std::string& name) {
    std::string src = __FILE__;
    const auto pos = src.rfind("/tests/unit/");
    const std::string dir =
        pos != std::string::npos ? src.substr(0, pos) + "/tests/fixtures/" : "tests/fixtures/";
    std::ifstream f(dir + name, std::ios::binary);
    REQUIRE(f.is_open());
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

/// The U1 start block of tests/fixtures/u1_bmcu_start.gcode at its real byte
/// offsets: the file's first 12744 bytes (header, thumbnails, object list) are
/// blank lines here.
std::string u1_bmcu_head() {
    return std::string(12744, '\n') + fixture("u1_bmcu_start.gcode");
}

} // namespace

TEST_CASE("start block: every step of a real U1 start block, at its byte",
          "[start_block][snapmaker]") {
    const auto steps = scan_start_block(u1_bmcu_head(), false);
    struct Want {
        uint64_t offset;
        Kind kind;
        bool runs_on_its_line;
    };
    const Want want[] = {
        {12961, Kind::HomeAxes, true},     // G28 X Y
        {13756, Kind::CleanNozzle, false}, // ROUGHLY_CLEAN_NOZZLE_WITH_DISCARD
        {13824, Kind::ProbeZ, true},       // G28 Z I140 J140
        {14002, Kind::CleanNozzle, false}, // ROUGHLY_CLEAN_NOZZLE
        {14057, Kind::CleanNozzle, false}, // FINELY_CLEAN_NOZZLE_STAGE_1
        {14142, Kind::CleanNozzle, false}, // ROUGHLY_CLEAN_NOZZLE
        {14197, Kind::CleanNozzle, false}, // FINELY_CLEAN_NOZZLE_STAGE_2
        {14316, Kind::ProbeZ, true},       // G28 Z
        {14559, Kind::BedMesh, true},      // BED_MESH_CALIBRATE ... ADAPTIVE=0
        {14840, Kind::Purge, false},       // G1 X110 E15 F360, the prime line
    };
    REQUIRE(steps.size() == std::size(want));
    for (size_t i = 0; i < steps.size(); ++i) {
        CAPTURE(i, steps[i].offset);
        CHECK(steps[i].offset == want[i].offset);
        CHECK(steps[i].kind == want[i].kind);
        CHECK(steps[i].runs_on_its_line == want[i].runs_on_its_line);
    }
}

TEST_CASE("start block: what a line runs decides its step", "[start_block]") {
    const auto kinds = [](const std::string& head) {
        std::vector<Kind> out;
        for (const auto& step : scan_start_block(head, false)) {
            out.push_back(step.kind);
        }
        return out;
    };

    SECTION("G28 naming Z alone probes Z; any other homes the axes") {
        CHECK(kinds("G28\n") == std::vector{Kind::HomeAxes});
        CHECK(kinds("G28 X Y Z\n") == std::vector{Kind::HomeAxes});
        CHECK(kinds("g28 z ; touch\n") == std::vector{Kind::ProbeZ});
        CHECK(kinds("G28 Z0 I140 J140\n") == std::vector{Kind::ProbeZ});
    }
    SECTION("a stored mesh loaded or cleared is no calibration") {
        CHECK(kinds("BED_MESH_PROFILE LOAD=default\nBED_MESH_CLEAR\n").empty());
        CHECK(kinds("G29\n") == std::vector{Kind::BedMesh});
    }
    SECTION("a chamber soak is no step: temperature detection owns SOAKING") {
        CHECK(kinds("HEAT_SOAK\nG28\n") == std::vector{Kind::HomeAxes});
        CHECK(kinds("SET_HEATER_TEMPERATURE HEATER=chamber TARGET=50\n").empty());
    }
    SECTION("a keyword in a comment or a later token runs nothing") {
        CHECK(kinds("M109 S260 ; before CLEAN_NOZZLE\n").empty());
        CHECK(kinds("; G1 X10 E5\nG1 X5 F600 ; E5\n").empty());
        CHECK(kinds("G1 E-1.5 F1800\n").empty());
    }
    SECTION("each step on its own line, the first extrusion once") {
        CHECK(kinds("CLEAN_NOZZLE\nCLEAN_NOZZLE\nG1 X1 E2\nG1 X2 E2\n") ==
              std::vector{Kind::CleanNozzle, Kind::CleanNozzle, Kind::Purge});
    }
    SECTION("the block ends at the first layer") {
        CHECK(kinds("G28\n;LAYER_CHANGE\nCLEAN_NOZZLE\nG1 X1 E2\n") == std::vector{Kind::HomeAxes});
    }
    SECTION("CRLF lines keep their real offsets") {
        const auto steps = scan_start_block("M104 S0\r\nG28 Z\r\nCLEAN_NOZZLE\r\n", false);
        REQUIRE(steps.size() == 2);
        CHECK(steps[0].offset == 9);
        CHECK(steps[0].kind == Kind::ProbeZ);
        CHECK(steps[0].command == "G28");
        CHECK(steps[1].offset == 16);
        CHECK(steps[1].command == "CLEAN_NOZZLE");
    }
    SECTION("a read cut mid-line drops that line") {
        const auto steps = scan_start_block("G28\nBED_MESH_CALIBR", true);
        REQUIRE(steps.size() == 1);
        CHECK(steps[0].kind == Kind::HomeAxes);
    }
}
