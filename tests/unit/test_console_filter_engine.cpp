// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "console_filter_engine.h"
#include "printer_detector.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::ConsoleFilterEngine;

namespace {

// Real samples captured from a Creality K2 Plus running stock firmware (Apr 2026).
// These are the format strings emitted by motor_control_wrapper.cpython-39.so via
// gcode.respond_info() — Klipper prepends "// " when broadcasting on the GCode console.
constexpr const char* kK2NoiseSamples[] = {
    "// data_send:b'\\x83\\x05\\x00\\x06\\x02F' "
    "recv_result:b'\\xf7\\x83\\x07\\x00\\x06\\x00\\x00\\x96C\\t'",
    "// "
    "sys\xe5\x8f\x82\xe6\x95\xb0\xe6\x93\x8d\xe4\xbd\x9c-\xe8\xaf\xbb\xe5\x8f\x96:b'"
    "\\x00\\x00\\x96C' value:300.0",
    "// "
    "sys\xe5\x8f\x82\xe6\x95\xb0\xe6\x93\x8d\xe4\xbd\x9c-"
    "\xe5\x86\x99\xe5\x85\xa5\xe6\x88\x90\xe5\x8a\x9f:b'F' value:100.0",
    "// send float_bytes:b'\\x00\\x00\\xc8B'",
    "// recv_result:b'\\xf7\\x83\\x07\\x00\\x06B`\\xe5<\\x9c'",
};

// Lines that must NEVER be filtered (real GCode responses).
constexpr const char* kGcodeKeepSamples[] = {
    "ok",
    "ok T:210.0 /210.0 B:60.0 /60.0",
    "// probe at 50.000,50.000 is z=0.123",
    "!! Move out of range",
    "Klipper state: Printer is ready",
    "// Done",
};

} // namespace

TEST_CASE("ConsoleFilter: add() takes only well-formed specs", "[console_filter]") {
    using Type = ConsoleFilterEngine::Type;
    struct Row {
        const char* spec;
        bool accepted;
        Type type;
        const char* text;
    };
    const Row rows[] = {
        {"prefix:// foo", true, Type::Prefix, "// foo"},
        {"substring:LOAD_AI_DEAL", true, Type::Substring, "LOAD_AI_DEAL"},
        {"regex:^// config_ioRemap", true, Type::Regex, "^// config_ioRemap"},
        {"", false, {}, ""},
        {"nocolon", false, {}, ""},
        {":missing-kind", false, {}, ""},
        {"prefix:", false, {}, ""},
        {"unknown_kind:foo", false, {}, ""},
        {"regex:[invalid(", false, {}, ""},
    };
    ConsoleFilterEngine eng;
    size_t added = 0;
    for (const Row& row : rows) {
        CAPTURE(row.spec);
        CHECK(eng.add(row.spec) == row.accepted);
        added += row.accepted;
        CHECK(eng.size() == added);
        if (row.accepted) {
            Type type{};
            std::string text;
            REQUIRE(ConsoleFilterEngine::parse(row.spec, type, text));
            CHECK(type == row.type);
            CHECK(text == row.text);
        }
    }
}

TEST_CASE("ConsoleFilter: remove drops only exact (type, text) match", "[console_filter]") {
    ConsoleFilterEngine eng;
    eng.add("prefix:// data_send:");
    eng.add("substring:// data_send:"); // same text, different type
    eng.add("prefix:// recv_result:");
    REQUIRE(eng.size() == 3);

    eng.remove("prefix:// data_send:");
    CHECK(eng.size() == 2);

    // The substring entry with the same text remains.
    CHECK(eng.should_filter("xx // data_send:foo"));
}

TEST_CASE("ConsoleFilter: prefix, substring and regex matching", "[console_filter]") {
    struct Row {
        const char* spec;
        const char* line;
        bool filtered;
    };
    const Row rows[] = {
        {"prefix:// foo", "// foo bar", true},
        {"prefix:// foo", "xx // foo bar", false},
        {"prefix:// foo", "// fo", false},
        {"prefix:// data_send:", "// data_send:foo\r\n", true},
        {"prefix:// data_send:", "// data_send:bar\n", true},
        {"substring:LOAD_AI_DEAL", "// LOAD_AI_DEAL: ...", true},
        {"substring:LOAD_AI_DEAL", "xxx LOAD_AI_DEAL xxx", true},
        {"substring:LOAD_AI_DEAL", "// load_ai_deal", false},
        {"regex:^// config_ioRemap oid=[0-9]+", "// config_ioRemap oid=42 src_pin=PB1", true},
        {"regex:^// config_ioRemap oid=[0-9]+", "// config_ioRemap", false},
        {"regex:^// config_ioRemap oid=[0-9]+", "xx // config_ioRemap oid=1", false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.spec, row.line);
        ConsoleFilterEngine eng;
        REQUIRE(eng.add(row.spec));
        CHECK(eng.should_filter(row.line) == row.filtered);
    }
}

// Patterns are read from assets/config/printer_database.json, as the app does.

namespace {
/// Build an engine from a printer's shipped patterns, failing loudly if the
/// database no longer has any for that model.
ConsoleFilterEngine shipped_engine_for(const char* printer_name) {
    ConsoleFilterEngine eng;
    const std::vector<std::string> specs =
        PrinterDetector::get_console_filter_patterns(printer_name);
    INFO("printer: " << printer_name);
    REQUIRE_FALSE(specs.empty());
    for (const auto& spec : specs) {
        INFO("spec: " << spec);
        REQUIRE(eng.add(spec));
    }
    return eng;
}
} // namespace

// klipper_verbose_probe is referenced by no printer: per-point probe output is
// what you want to read while debugging a mesh.
TEST_CASE("ConsoleFilter: shipped presets filter vendor noise and keep real responses",
          "[console_filter][preset]") {
    struct Row {
        const char* printer;
        const char* line;
        bool filtered;
    };
    std::vector<Row> rows;
    for (const char* line : kK2NoiseSamples) {
        rows.push_back({"Creality K2 Plus", line, true});
    }
    // Python bytes reprs cover the whole RS-485 bus family.
    for (const char* line :
         {"// MDL_NAME: belt_x", "// ACK_mdl_info", "// ACK_mdl_pos", "// halversion: 1.2.3",
          "// softversion: 4.5.6", "// reset:start error", "// times:42",
          "// config_ioRemap oid=1 src_pin=PB1", "// operation_ioRemap oid=1 operation=2",
          "// ai_switch = 1, ai_waste_switch = 0", "// WILL LOAD_AI_DEAL",
          "// LOAD_AI_DEAL: response", "// get motor addr:b'\\x01'",
          "// get motor extruder addr:b'\\x02'", "// read vals:b'\\xff\\xff'"}) {
        rows.push_back({"Creality K2 Plus", line, true});
    }
    for (const char* line : kGcodeKeepSamples) {
        rows.push_back({"Creality K2 Plus", line, false});
    }
    // The "times:" regex must not eat user macros, nor the repr match a byte count.
    for (const char* line :
         {"// times: completed", "// times: ", "// times:", "// EEPROM read complete"}) {
        rows.push_back({"Creality K2 Plus", line, false});
    }
    for (const char* line :
         {"// can_break_flag = 0", "// x_axes: xyz", "// x_axes is NULL", "// wait temp start",
          "// wait temp end", "// x_park = -104.5", "// y_park = 104.5", "// move xy",
          "// [CLEAR_NOZZLE_QUICK] src_pos[0]:10.0", "// Run Current: 0.56A Hold Current: 0.56A",
          "// pressure_advance: 0.02"}) {
        rows.push_back({"Creality K1C", line, true});
    }
    for (const char* printer : {"Creality K2 Plus", "Creality K1C"}) {
        for (const char* line :
             {"// probe at 50.000,50.000 is z=0.123", "// Mesh Bed Leveling Complete",
              "// Bed Mesh state has been saved to profile [default]"}) {
            rows.push_back({printer, line, false});
        }
    }

    const ConsoleFilterEngine k2 = shipped_engine_for("Creality K2 Plus");
    const ConsoleFilterEngine k1 = shipped_engine_for("Creality K1C");
    for (const Row& row : rows) {
        CAPTURE(row.printer, row.line);
        const bool is_k2 = std::string(row.printer) == "Creality K2 Plus";
        CHECK((is_k2 ? k2 : k1).should_filter(row.line) == row.filtered);
    }
}
