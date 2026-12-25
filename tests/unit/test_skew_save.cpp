// SPDX-License-Identifier: GPL-3.0-or-later

// skew_save: what saving a measured XY skew changes in a printer's config, what it refuses,
// and that removal gives the config back byte for byte.

#include "../test_helpers/afc_test_access.h"
#include "../test_helpers/happy_hare_test_access.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "klipper_config_editor.h"
#include "printer_discovery.h"
#include "skew_save.h"

#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::skew_save;
using helix::AmsBackendAfc;
using helix::AmsBackendHappyHare;
using helix::ams::SkewSupport;
using helix::system::KlipperConfigEditor;
using Files = std::map<std::string, std::string>;

namespace {

const std::string kSaveConfig =
    "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
    "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
    "#*#\n"
    "#*# [bed_mesh default]\n"
    "#*# version = 1\n";

const std::string kBlock = "#HelixScreen skew correction: begin\n"
                           "\n"
                           "[skew_correction]\n"
                           "\n"
                           "[skew_correction helixscreen]\n"
                           "xy_skew: 0.001200\n"
                           "xz_skew: 0.000000\n"
                           "yz_skew: 0.000000\n"
                           "#HelixScreen skew correction: end\n";

const std::string kLoad = "  SKEW_PROFILE LOAD=helixscreen  # HelixScreen skew correction\n";
const std::string kClear = "  SET_SKEW CLEAR=1  # HelixScreen skew correction\n";

const std::string kPlainMacros = "[gcode_macro START_PRINT]\n"
                                 "gcode:\n"
                                 "  G28\n"
                                 "  M109 S200\n"
                                 "\n"
                                 "[gcode_macro END_PRINT]\n"
                                 "gcode:\n"
                                 "  G1 Z50\n"
                                 "  M104 S0\n"
                                 "\n"
                                 "[gcode_macro CANCEL_PRINT]\n"
                                 "gcode:\n"
                                 "  M104 S0\n";

// A K2-style config: Jinja blocks, comments with '#', one of them at the left edge, a
// purge line behind a helper, and a cancel that ends through END_PRINT.
const std::string kK2Head = "[gcode_macro START_PRINT]\n"
                            "gcode:\n"
                            "  {% set BED = params.BED_TEMP|default(60)|float %}\n"
                            "# home first; the value goes on past this line\n"
                            "  G28                            # home all\n"
                            "  M190 S{BED}\n"
                            "  {% if printer.configfile.settings.bed_mesh is defined %}\n"
                            "    BED_MESH_CALIBRATE PROBE_COUNT=9,9\n"
                            "  {% endif %}\n"
                            "  M109 S{params.EXTRUDER_TEMP|default(220)|float}\n";
const std::string kK2Tail = "  {% if params.PURGE|default(1)|int %}\n"
                            "    _PURGE_LINE\n"
                            "  {% endif %}\n"
                            "  G92 E0\n"
                            "\n"
                            "[gcode_macro _PURGE_LINE]\n"
                            "gcode:\n"
                            "  G1 Z0.3 F600\n"
                            "  G1 X200 E15 F1500\n"
                            "\n"
                            "[gcode_macro END_PRINT]\n"
                            "gcode:\n";
const std::string kK2Rest = "  G91\n"
                            "  G1 E-2 Z10 F600\n"
                            "  TURN_OFF_HEATERS\n"
                            "\n"
                            "[gcode_macro CANCEL_PRINT]\n"
                            "rename_existing: BASE_CANCEL_PRINT\n"
                            "gcode:\n"
                            "  END_PRINT\n"
                            "  BASE_CANCEL_PRINT\n";

PrinterConfig config_of(const Files& files) {
    PrinterConfig config;
    config.files = files;
    return config;
}

PrinterConfig single(const std::string& macros) {
    return config_of({{"printer.cfg", "[printer]\nkinematics: corexy\n\n" + macros}});
}

PrinterConfig k2_config() {
    return config_of({{"printer.cfg", "[include gcode_macro.cfg]\n\n" + kSaveConfig},
                      {"gcode_macro.cfg", kK2Head + kK2Tail + kK2Rest}});
}

BedLimits bed350() {
    return {{0, 350, 0, 350}, {0, 350, 0, 355}};
}

Files applied(const PrinterConfig& config, const Plan& plan) {
    Files files = config.files;
    for (const auto& file : plan.files) {
        REQUIRE(files.at(file.path) == file.before);
        files[file.path] = file.after;
    }
    return files;
}

Plan planned(const PrinterConfig& config, double skew = 0.0012,
             const std::vector<SkewSupport>& filament = {}) {
    const Outcome outcome = plan(config, skew, bed350(), filament);
    CAPTURE(static_cast<int>(outcome.refusal), outcome.detail);
    REQUIRE(outcome.plan);
    return *outcome.plan;
}

Files removed(const Files& files) {
    const PrinterConfig config = config_of(files);
    const Outcome outcome = remove(config);
    REQUIRE(outcome.plan);
    return applied(config, *outcome.plan);
}

Refusal refusal_of(const PrinterConfig& config, double skew = 0.0012,
                   const std::vector<SkewSupport>& filament = {}) {
    const Outcome outcome = plan(config, skew, bed350(), filament);
    CHECK_FALSE(outcome.plan);
    return outcome.refusal;
}

std::string replaced(std::string text, const std::string& from, const std::string& to) {
    const size_t at = text.find(from);
    REQUIRE(at != std::string::npos);
    return text.replace(at, from.size(), to);
}

} // namespace

TEST_CASE("skew save writes the profile and one line in each macro", "[calibration][skew_save]") {
    const PrinterConfig config = single(kPlainMacros);
    const Plan result = planned(config);

    std::string expected = "[printer]\nkinematics: corexy\n\n" + kPlainMacros;
    expected = replaced(expected, "  M109 S200\n", "  M109 S200\n" + kLoad);
    expected = replaced(expected, "gcode:\n  G1 Z50\n", "gcode:\n" + kClear + "  G1 Z50\n");
    expected = replaced(expected, "gcode:\n  M104 S0\n", "gcode:\n" + kClear + "  M104 S0\n");
    CHECK(applied(config, result).at("printer.cfg") == expected + kBlock);

    CHECK(result.needs_restart());
    CHECK(result.start_macro == "START_PRINT");
    CHECK(result.end_macro == "END_PRINT");
    CHECK(result.cancel_macro == "CANCEL_PRINT");
    CHECK(result.sections_added ==
          std::vector<std::string>{"skew_correction", "skew_correction helixscreen"});
    CHECK(removed(applied(config, result)) == config.files);
}

TEST_CASE("skew save loads before the K2-style purge and adds no line to its cancel",
          "[calibration][skew_save]") {
    const PrinterConfig config = k2_config();
    const Plan result = planned(config);
    const Files after = applied(config, result);

    CHECK(after.at("gcode_macro.cfg") == kK2Head + kLoad + kK2Tail + kClear + kK2Rest);
    CHECK(after.at("printer.cfg") == "[include gcode_macro.cfg]\n\n" + kBlock + kSaveConfig);

    REQUIRE(result.macros.size() == 2);
    CHECK(result.macros[0].macro == "START_PRINT");
    CHECK(result.macros[0].file == "gcode_macro.cfg");
    CHECK(result.macros[0].line == "SKEW_PROFILE LOAD=helixscreen  # HelixScreen skew correction");
    CHECK(result.macros[0].line_number == 11);
    CHECK(result.macros[0].previous == "M109 S{params.EXTRUDER_TEMP|default(220)|float}");
    CHECK(result.macros[0].next == "{% if params.PURGE|default(1)|int %}");

    CHECK(removed(after) == config.files);
}

TEST_CASE("skew save finds its own lines on a second save", "[calibration][skew_save]") {
    const PrinterConfig config = k2_config();
    const Files first = applied(config, planned(config));

    const Plan same = planned(config_of(first));
    CHECK_FALSE(same.needs_restart());
    CHECK(same.macros.empty());

    const Plan changed = planned(config_of(first), -0.002);
    CHECK(changed.macros.empty());
    const Files second = applied(config_of(first), changed);
    CHECK(second.at("gcode_macro.cfg") == first.at("gcode_macro.cfg"));
    CHECK(second.at("printer.cfg") ==
          replaced(first.at("printer.cfg"), "xy_skew: 0.001200", "xy_skew: -0.002000"));
    CHECK(removed(second) == config.files);
}

TEST_CASE("skew removal gives back a config that ends without a newline",
          "[calibration][skew_save]") {
    std::string text = "[printer]\r\nkinematics: corexy\r\n" + std::string() +
                       "[gcode_macro END_PRINT]\r\ngcode:\r\n  M84\r\n"
                       "[gcode_macro CANCEL_PRINT]\r\ngcode:\r\n  M84\r\n"
                       "[gcode_macro START_PRINT]\r\ngcode:\r\n  G1 X5 E5\r\n\r\n  G28";
    const PrinterConfig config = config_of({{"printer.cfg", text}});
    const Files after = applied(config, planned(config));
    CHECK(after.at("printer.cfg").find("  G28\r\n  SKEW_PROFILE") != std::string::npos);
    CHECK(removed(after) == config.files);

    // A line appended to the very end of an included file takes its newline with it.
    const PrinterConfig included =
        config_of({{"printer.cfg", "[include macros.cfg]\n"},
                   {"macros.cfg", "[gcode_macro END_PRINT]\ngcode:\n  M84\n"
                                  "[gcode_macro CANCEL_PRINT]\ngcode:\n  M84\n"
                                  "[gcode_macro START_PRINT]\ngcode:\n  G28"}});
    const Files appended = applied(included, planned(included));
    CHECK(appended.at("macros.cfg").back() != '\n');
    CHECK(removed(appended) == included.files);
}

TEST_CASE("skew load goes into the macro a slicer calls", "[calibration][skew_save]") {
    const std::string ends = "[gcode_macro PRINT_END]\ngcode:\n  M84\n"
                             "[gcode_macro CANCEL_PRINT]\ngcode:\n  M84\n";
    const PrinterConfig config =
        single("[gcode_macro START_PRINT]\ngcode:\n  G28\n  M109 S200\n"
               "[gcode_macro PRINT_START]\ngcode:\n  START_PRINT\n  G1 X100 E10\n" +
               ends);
    const Plan result = planned(config);
    CHECK(result.start_macro == "PRINT_START");
    CHECK(result.other_macros.empty());
    CHECK(applied(config, result)
              .at("printer.cfg")
              .find("  START_PRINT\n" + kLoad + "  G1 X100 E10\n") != std::string::npos);
}

TEST_CASE("skew load goes after all homing and heating, else last", "[calibration][skew_save]") {
    const std::string ends = "[gcode_macro END_PRINT]\ngcode:\n  M84\n"
                             "[gcode_macro CANCEL_PRINT]\ngcode:\n  M84\n";
    const auto start_of = [&](const std::string& body) {
        const PrinterConfig config = single("[gcode_macro START_PRINT]\ngcode:\n" + body + ends);
        return applied(config, planned(config)).at("printer.cfg");
    };
    // A prime with no XY travel is no printing move, and neither is a retraction.
    CHECK(start_of("  G28\n  M109 S200\n  G1 E5 F300\n  G1 X5 E-1\n  G1 X50 E5\n")
              .find("  G1 X5 E-1\n" + kLoad + "  G1 X50 E5\n") != std::string::npos);
    // A purge ahead of more heating does not take the load with it.
    CHECK(start_of("  G28\n  G1 X50 E5\n  M109 S200\n").find("  M109 S200\n" + kLoad) !=
          std::string::npos);
    // Heating inside a helper the macro calls counts.
    CHECK(start_of("  _HEAT\n  G1 X50 E5\n[gcode_macro _HEAT]\ngcode:\n  M190 S60\n")
              .find("  _HEAT\n" + kLoad + "  G1 X50 E5\n") != std::string::npos);
    // Jinja that does not close: no place inside is known to be safe.
    CHECK(start_of("  G28\n  G1 X50 E5\n  {% if 1 %}\n").find("  {% if 1 %}\n" + kLoad) !=
          std::string::npos);
}

TEST_CASE("skew clear is added to a cancel that the end macro does not cover",
          "[calibration][skew_save]") {
    const std::string head = "[gcode_macro START_PRINT]\ngcode:\n  G28\n"
                             "[gcode_macro END_PRINT]\ngcode:\n  M84\n"
                             "[gcode_macro CANCEL_PRINT]\ngcode:\n";
    const auto cancel_lines = [&](const std::string& body) {
        const PrinterConfig config = single(head + body);
        const Plan result = planned(config);
        size_t count = 0;
        for (const auto& edit : result.macros)
            count += edit.macro == "CANCEL_PRINT";
        return count;
    };
    CHECK(cancel_lines("  END_PRINT\n") == 0);
    CHECK(cancel_lines("  M104 S0\n  END_PRINT\n") == 0);
    CHECK(cancel_lines("  G1 Z10\n  END_PRINT\n") == 1);
    CHECK(cancel_lines("  {% if params.PARK %}\n    END_PRINT\n  {% endif %}\n") == 1);
    CHECK(cancel_lines("  M84\n") == 1);
    // An end macro that gets no line of its own covers nothing.
    CHECK(cancel_lines("  PRINT_END\n[gcode_macro PRINT_END]\ngcode:\n  M84\n") == 1);
}

TEST_CASE("skew save reports the user's own skew commands", "[calibration][skew_save]") {
    const auto with = [](const std::string& start, const std::string& end) {
        return single("[gcode_macro START_PRINT]\ngcode:\n  G28\n" + start +
                      "[gcode_macro END_PRINT]\ngcode:\n  M84\n" + end +
                      "[gcode_macro CANCEL_PRINT]\ngcode:\n  M84\n");
    };
    CHECK(refusal_of(with("  SET_SKEW XY=140,141,99\n", "")) == Refusal::Conflict);
    CHECK(refusal_of(with("  SKEW_PROFILE LOAD=mine\n", "")) == Refusal::Conflict);
    CHECK(refusal_of(with("  SET_SKEW CLEAR=1\n", "")) == Refusal::Conflict);
    CHECK(refusal_of(with("", "  SKEW_PROFILE LOAD=helixscreen\n")) == Refusal::Conflict);
    const Outcome outcome = plan(with("  SKEW_PROFILE LOAD=mine\n", ""), 0.001, bed350(), {});
    CHECK(outcome.detail == "START_PRINT: SKEW_PROFILE LOAD=mine");

    // Commented out, and the lines we would add ourselves, are no conflict.
    const Plan result =
        planned(with("  # SET_SKEW CLEAR=1\n  SKEW_PROFILE LOAD=helixscreen\n", ""));
    CHECK(result.macros.size() == 2);
}

TEST_CASE("skew save refuses what it cannot do and names the lines to add",
          "[calibration][skew_save]") {
    const std::string start = "[gcode_macro START_PRINT]\ngcode:\n  G28\n";
    const std::string end = "[gcode_macro END_PRINT]\ngcode:\n  M84\n";
    const std::string cancel = "[gcode_macro CANCEL_PRINT]\ngcode:\n  M84\n";

    CHECK(refusal_of(single(end + cancel)) == Refusal::NoStartMacro);
    CHECK(refusal_of(single(start + cancel)) == Refusal::NoEndMacro);
    CHECK(refusal_of(single(start + end)) == Refusal::NoCancelMacro);
    CHECK(refusal_of(single(kPlainMacros), 0.2) == Refusal::ImplausibleSkew);
    CHECK(refusal_of(config_of({})) == Refusal::NoConfig);

    const Outcome none = plan(single(end + cancel), 0.001, bed350(), {});
    REQUIRE(none.by_hand.size() == 3);
    CHECK(none.by_hand[0].line == "SKEW_PROFILE LOAD=helixscreen");
    CHECK(none.by_hand[1].line == "SET_SKEW CLEAR=1");

    PrinterConfig outside = single(end + cancel);
    outside.loaded_macros = {"START_PRINT", "END_PRINT", "CANCEL_PRINT"};
    CHECK(refusal_of(outside) == Refusal::NotEditable);

    PrinterConfig locked = k2_config();
    locked.read_only = {"gcode_macro.cfg"};
    CHECK(refusal_of(locked) == Refusal::NotEditable);
    // A read-only file that already holds its lines has nothing to write.
    PrinterConfig done = k2_config();
    done.files = applied(done, planned(done));
    done.read_only = {"gcode_macro.cfg"};
    CHECK_FALSE(planned(done).needs_restart());

    PrinterConfig staged = k2_config();
    staged.save_config_pending = true;
    CHECK(refusal_of(staged) == Refusal::UnsavedResults);
}

TEST_CASE("skew corners are run through Klipper's correction", "[calibration][skew_save]") {
    // skew_correction.py: x' = x - y * xy. Back-left of a 350 bed at 0.001: 0 - 0.35.
    const CornerFit right_lean = corners_fit(0.001, bed350());
    CHECK(right_lean.missing_low_mm == Catch::Approx(0.35));
    CHECK(right_lean.missing_high_mm == 0.0);
    // Back-right at -0.002: 350 + 0.7.
    const CornerFit left_lean = corners_fit(-0.002, bed350());
    CHECK(left_lean.missing_low_mm == 0.0);
    CHECK(left_lean.missing_high_mm == Catch::Approx(0.7));
    CHECK_FALSE(left_lean.fits());
    CHECK(corners_fit(0.002, {{0, 350, 0, 350}, {-5, 355, 0, 355}}).fits());
}

TEST_CASE("skew save leaves an xz from SAVE_CONFIG in force", "[calibration][skew_save]") {
    PrinterConfig config = single(kPlainMacros);
    config.files["printer.cfg"] += "[skew_correction]\n\n" + kSaveConfig +
                                   "#*#\n#*# [skew_correction helixscreen]\n"
                                   "#*# xy_skew = 0.005\n#*# xz_skew = 0.002\n";
    const Plan result = planned(config);
    const std::string after = applied(config, result).at("printer.cfg");
    CHECK(after.find("xy_skew: 0.001200\nyz_skew: 0.000000\n") != std::string::npos);
    CHECK(after.find("xz_skew: ") == std::string::npos);
    CHECK(result.sections_added == std::vector<std::string>{"skew_correction helixscreen"});
    CHECK(removed(applied(config, result)) == config.files);
}

// COSMOS on the Centauri Carbon, from its klipper-readonly/shared-macros.cfg: updates put the
// file back, though Moonraker reports it writable.
TEST_CASE("skew save on a firmware that loads its own profile writes only that profile",
          "[calibration][skew_save]") {
    const std::string shared = "# PLEASE DO NOT EDIT THIS FILE. EDIT printer.cfg INSTEAD.\n"
                               "[gcode_macro PRINT_START]\ngcode:\n    G28\n    LINE_PURGE\n"
                               "    LOAD_SKEW_IF_EXISTS\n\n"
                               "[gcode_macro PRINT_END]\ngcode:\n"
                               "    {% set cancel = params.CANCEL|default('false') %}\n"
                               "    CLEAR_SKEW_IF_EXISTS\n    G1 Z50\n\n"
                               "[gcode_macro CANCEL_PRINT]\nrename_existing: CANCEL_PRINT_BASE\n"
                               "gcode:\n    CANCEL_PRINT_BASE\n    PRINT_END CANCEL=true\n\n"
                               "[gcode_macro LOAD_SKEW_IF_EXISTS]\ngcode:\n"
                               "  {% set profile = params.PROFILE|default('my_skew_profile') %}\n"
                               "  SKEW_PROFILE LOAD={profile}\n\n"
                               "[gcode_macro CLEAR_SKEW_IF_EXISTS]\ngcode:\n  SET_SKEW CLEAR=1\n";
    const std::string path = "klipper-readonly/shared-macros.cfg";
    PrinterConfig config = config_of(
        {{"printer.cfg", "[include klipper-readonly/*.cfg]\n\n" + kSaveConfig}, {path, shared}});
    CHECK_FALSE(saved_skew(config));

    const Plan result = planned(config);
    const Files after = applied(config, result);
    CHECK(result.macros.empty());
    CHECK(after.at(path) == shared);
    CHECK(as_change(result).expected.at(0).section == "skew_correction my_skew_profile");
    CHECK(saved_skew(config_of(after)) == 0.0012);
    CHECK(removed(after) == config.files);
    // AFC loads the last profile again by name, which this firmware's clear leaves in place.
    CHECK(refusal_of(config, 0.0012,
                     {{SkewSupport::Kind::TurnsOff, "gcode_macro _afc_global_vars",
                       "variable_disable_skew_correction"}}) == Refusal::FilamentSystem);

    // The user's own profile, saved by Klipper: ours goes ahead of it, and removal leaves
    // correction off with the rest of theirs kept.
    config.files["printer.cfg"] += "#*#\n#*# [skew_correction my_skew_profile]\n"
                                   "#*# xy_skew = 0.005\n#*# xz_skew = 0.002\n#*# yz_skew = 0.0\n";
    CHECK(saved_skew(config) == 0.005);
    const Files replaced_own = applied(config, planned(config));
    CHECK(saved_skew(config_of(replaced_own)) == 0.0012);
    const Files off = removed(replaced_own);
    CHECK_FALSE(saved_skew(config_of(off)));
    CHECK(off.at("printer.cfg").find("#*# xz_skew = 0.002") != std::string::npos);
    // SAVE_CONFIG drops an option printer.cfg sets as well. Klipper needs xy_skew to start.
    Files resaved = replaced_own;
    resaved["printer.cfg"] = replaced(resaved["printer.cfg"], "#*# xy_skew = 0.005\n", "");
    CHECK(removed(resaved).at("printer.cfg").find("\nxy_skew: 0.000000\n") != std::string::npos);

    // A START_PRINT of the user's own around the firmware's macro changes nothing.
    PrinterConfig wrapped = config;
    wrapped.files["printer.cfg"].insert(0, "[gcode_macro START_PRINT]\ngcode:\n  PRINT_START\n\n");
    CHECK(planned(wrapped).macros.empty());
    // One that loads another profile is the user's own correction.
    wrapped.files["printer.cfg"].insert(
        0, "[gcode_macro PRINT_START]\ngcode:\n  LOAD_SKEW_IF_EXISTS PROFILE=petg\n\n");
    wrapped.files[path] = replaced(shared, "[gcode_macro PRINT_START]", "[gcode_macro UNUSED]");
    CHECK(refusal_of(wrapped) == Refusal::Conflict);

    // Without the firmware's calls its file is still not ours to edit.
    config.files[path] = replaced(shared, "    LOAD_SKEW_IF_EXISTS\n", "");
    CHECK(plan(config, 0.0012, bed350(), {}).reset_by_updates);
}

TEST_CASE("skew removal turns off a profile typed in by hand", "[calibration][skew_save]") {
    const std::string profile = "[skew_correction]\n\n[skew_correction helixscreen]\n"
                                "xy_skew: 0.0012\nxz_skew: 0\nyz_skew: 0\n\n";
    const PrinterConfig config = single(
        profile + "[gcode_macro START_PRINT]\ngcode:\n  G28\n  SKEW_PROFILE LOAD=helixscreen\n");
    CHECK(saved_skew(config) == 0.0012);
    CHECK_FALSE(saved_skew(config_of(removed(config.files))));
}

TEST_CASE("skew removal keeps the section another profile needs", "[calibration][skew_save]") {
    const PrinterConfig config = single(kPlainMacros);
    Files after = applied(config, planned(config));
    after["printer.cfg"] += kSaveConfig + "#*#\n#*# [skew_correction mine]\n#*# xy_skew = 0.001\n";
    const std::string back = removed(after).at("printer.cfg");
    CHECK(back.find("[skew_correction]\n") != std::string::npos);
    CHECK(back.find("[skew_correction helixscreen]") == std::string::npos);
    CHECK(back.find("SET_SKEW") == std::string::npos);
}

TEST_CASE("skew save does what the filament system needs", "[calibration][skew_save]") {
    PrinterConfig config = single(kPlainMacros);

    SECTION("one that may not cope is refused") {
        CHECK(refusal_of(config, 0.0012, {SkewSupport{}}) == Refusal::FilamentSystem);
    }
    SECTION("one that corrects its own moves needs nothing") {
        const Plan result =
            planned(config, 0.0012, {{SkewSupport::Kind::CorrectsOwnMoves, "", ""}});
        CHECK(result.values.size() == 1);
    }
    SECTION("AFC's variable is switched on, and back off on removal") {
        config.files["printer.cfg"] =
            "[include AFC/AFC_Macro_Vars.cfg]\n" + config.files["printer.cfg"];
        const std::string vars = "[gcode_macro _AFC_GLOBAL_VARS]\n"
                                 "gcode: # Leave Empty\n"
                                 "variable_disable_skew_correction  : False      # skew #1\n";
        config.files["AFC/AFC_Macro_Vars.cfg"] = vars;
        const SkewSupport afc{SkewSupport::Kind::TurnsOff, "gcode_macro _afc_global_vars",
                              "variable_disable_skew_correction"};
        const Plan result = planned(config, 0.0012, {afc});
        const Files after = applied(config, result);
        CHECK(after.at("AFC/AFC_Macro_Vars.cfg") == replaced(vars, "False      #", "True       #"));
        CHECK(removed(after) == config.files);
        CHECK_FALSE(planned(config_of(after), 0.0012, {afc}).needs_restart());
    }
    SECTION("Blobifier's margin covers the shift at the far edge") {
        const std::string vars = "[gcode_macro _BLOBIFIER_VARS]\n"
                                 "variable_skew_correction : 0 # mm\n"
                                 "gcode:\n";
        config.files["printer.cfg"] += vars;
        const SkewSupport margin{SkewSupport::Kind::NeedsMargin, "gcode_macro _blobifier_vars",
                                 "variable_skew_correction"};
        // 0.0005 * 355 = 0.178, to the next 0.1.
        const Files after = applied(config, planned(config, 0.0005, {margin}));
        CHECK(after.at("printer.cfg").find("variable_skew_correction : 0.2 # mm\n") !=
              std::string::npos);
        CHECK(removed(after) == config.files);

        // A second save raises it and still remembers the line from before the first.
        const Files again = applied(config_of(after), planned(config_of(after), -0.0012, {margin}));
        CHECK(again.at("printer.cfg").find("variable_skew_correction : 0.5 # mm\n") !=
              std::string::npos);
        CHECK(removed(again) == config.files);
        CHECK(refusal_of(config, 0.003, {margin}) == Refusal::FilamentSystem);

        config.files["printer.cfg"] = replaced(config.files["printer.cfg"], ": 0 # mm", ": 2 # mm");
        CHECK(planned(config, 0.0012, {margin}).values.size() == 1);
    }
}

TEST_CASE("AFC and Happy Hare answer for skew from their config", "[calibration][skew_save][ams]") {
    using Kind = SkewSupport::Kind;
    const auto response = [](const nlohmann::json& settings) {
        return nlohmann::json{{"result", {{"status", {{"configfile", {{"settings", settings}}}}}}}};
    };
    AmsBackendAfc afc(nullptr, nullptr);
    helix::AfcTestAccess::apply_configfile_topology(
        afc,
        AmsBackendAfc::parse_configfile_topology(response(
            {{"gcode_macro _afc_global_vars", {{"variable_disable_skew_correction", "False"}}}})));
    REQUIRE(afc.as<helix::ISkewSupport>());
    CHECK(afc.as<helix::ISkewSupport>()->skew_support().kind == Kind::TurnsOff);
    CHECK_FALSE(AmsBackendAfc::parse_configfile_topology(
                    response({{"gcode_macro _afc_global_vars", {{"variable_accel", "2000"}}}}))
                    .disables_skew);

    AmsBackendHappyHare happy_hare(nullptr, nullptr);
    // Reached the way the screen reaches it.
    auto* support = happy_hare.as<helix::ISkewSupport>();
    REQUIRE(support);
    CHECK(support->skew_support().kind == Kind::Unknown);
    nlohmann::json settings = {
        {"gcode_macro _blobifier_vars", {{"variable_skew_correction", "0"}}}};
    helix::HappyHareTestAccess::apply_blobifier_config(happy_hare, settings);
    CHECK(happy_hare.skew_support().kind == Kind::Unknown); // the vars alone: no Blobifier
    settings["gcode_macro blobifier"] = {{"gcode", ""}};
    helix::HappyHareTestAccess::apply_blobifier_config(happy_hare, settings);
    CHECK(happy_hare.skew_support().kind == Kind::NeedsMargin);
    CHECK(happy_hare.skew_support().section == "gcode_macro _blobifier_vars");
    CHECK(happy_hare.skew_support().option == "variable_skew_correction");
}

TEST_CASE("skew is turned off by name for a filament system that restores by name",
          "[calibration][skew_save]") {
    PrinterConfig config = single(kPlainMacros);
    config.files["printer.cfg"] += "[gcode_macro _AFC_GLOBAL_VARS]\ngcode:\n"
                                   "variable_disable_skew_correction: False\n";
    const SkewSupport afc{SkewSupport::Kind::TurnsOff, "gcode_macro _afc_global_vars",
                          "variable_disable_skew_correction"};
    const std::string off_line =
        "  SKEW_PROFILE LOAD=helixscreen_off  # HelixScreen skew correction\n";

    const Plan with_afc = planned(config, 0.0012, {afc});
    const Files afc_files = applied(config, with_afc);
    const std::string& text = afc_files.at("printer.cfg");
    CHECK(text.find("[skew_correction helixscreen_off]\nxy_skew: 0.000000\n"
                    "xz_skew: 0.000000\nyz_skew: 0.000000\n") != std::string::npos);
    CHECK(text.find("gcode:\n" + off_line + "  G1 Z50\n") != std::string::npos);
    CHECK(text.find("gcode:\n" + off_line + "  M104 S0\n") != std::string::npos);
    CHECK(text.find("SET_SKEW") == std::string::npos);
    CHECK(removed(afc_files) == config.files);
    CHECK_FALSE(planned(config_of(afc_files), 0.0012, {afc}).needs_restart());

    // Saved first without it, then with it: the line is swapped, never doubled.
    const Files plain = applied(config, planned(config));
    const Plan swap = planned(config_of(plain), 0.0012, {afc});
    const Files swapped = applied(config_of(plain), swap);
    REQUIRE(swap.macros.size() == 2);
    CHECK(swap.macros[0].line ==
          "SKEW_PROFILE LOAD=helixscreen_off  # HelixScreen skew correction");
    CHECK(swap.macros[0].replaces == "SET_SKEW CLEAR=1  # HelixScreen skew correction");
    CHECK(swap.macros[0].macro == "END_PRINT");
    CHECK(swapped.at("printer.cfg").find("SET_SKEW") == std::string::npos);
    CHECK(removed(swapped) == config.files);
}

TEST_CASE("lines to add by hand come with everything they need", "[calibration][skew_save]") {
    const PrinterConfig no_cancel = single(
        "[gcode_macro START_PRINT]\ngcode:\n  G28\n[gcode_macro END_PRINT]\ngcode:\n  M84\n");
    const SkewSupport afc{SkewSupport::Kind::TurnsOff, "gcode_macro _afc_global_vars",
                          "variable_disable_skew_correction"};
    const Outcome o = plan(no_cancel, 0.0012, bed350(), {afc});
    REQUIRE(o.refusal == Refusal::NoCancelMacro);
    CHECK(o.by_hand_config ==
          std::vector<std::string>{
              "[skew_correction]", "", "[skew_correction helixscreen]", "xy_skew: 0.001200",
              "xz_skew: 0.000000", "yz_skew: 0.000000", "", "[skew_correction helixscreen_off]",
              "xy_skew: 0.000000", "xz_skew: 0.000000", "yz_skew: 0.000000", "",
              "[gcode_macro _afc_global_vars]", "variable_disable_skew_correction: True"});
    REQUIRE(o.by_hand.size() == 3);
    CHECK(o.by_hand[1].line == "SKEW_PROFILE LOAD=helixscreen_off");
    CHECK(o.by_hand[2].line == "SKEW_PROFILE LOAD=helixscreen_off");
}

TEST_CASE("CFS corrects its own moves only with the zone transform and a new enough box",
          "[calibration][skew_save][ams]") {
    using Kind = SkewSupport::Kind;
    struct Cfs : helix::printer::AmsBackendCfs {
        Cfs() : AmsBackendCfs(nullptr, nullptr) {}
        using AmsBackendCfs::handle_status_update;
    };
    const auto kind = [](bool zone, int revision) {
        Cfs cfs;
        nlohmann::json objects = nlohmann::json::array({"box"});
        if (zone)
            objects.push_back("extended_zone_transform");
        helix::PrinterDiscovery hw;
        hw.parse_objects(objects);
        cfs.set_discovery(hw);
        const nlohmann::json box = {
            {"api_version", 1}, {"api_revision", revision}, {"slots", nlohmann::json::array()}};
        cfs.handle_status_update({{"params", nlohmann::json::array({{{"box", box}}, 0})}});
        auto* support = cfs.as<helix::ISkewSupport>();
        REQUIRE(support);
        return support->skew_support().kind;
    };
    CHECK(kind(true, 6) == Kind::CorrectsOwnMoves);
    CHECK(kind(true, 7) == Kind::CorrectsOwnMoves);
    CHECK(kind(true, 5) == Kind::Unknown);
    CHECK(kind(false, 6) == Kind::Unknown);
}
