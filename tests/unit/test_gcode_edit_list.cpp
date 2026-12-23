// SPDX-License-Identifier: GPL-3.0-or-later

// The print_edited edit grammar: the golden fixtures moonraker-plugin's pytest
// suite also applies, the app's producers against them, and the choice
// between the plugin and the download-rewrite-upload path.

#include "gcode_edit_list.h"
#include "gcode_file_modifier.h"
#include "gcode_ops_detector.h"
#include "gcode_tool_remapper.h"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::gcode;
using json = nlohmann::json;

namespace {

std::string golden_dir() {
    std::string src = __FILE__;
    auto pos = src.rfind("/tests/unit/");
    const std::string root = pos != std::string::npos ? src.substr(0, pos) + "/" : "";
    return root + "tests/fixtures/gcode_edits";
}

std::string read_bytes(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

json read_spec(const std::string& name) {
    return json::parse(read_bytes(golden_dir() + "/" + name + "/edits.json"), nullptr, false);
}

std::vector<std::string> golden_cases() {
    std::vector<std::string> names;
    for (const auto& entry : std::filesystem::directory_iterator(golden_dir())) {
        if (entry.is_directory()) {
            names.push_back(entry.path().filename().string());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

/// What the app's rewriters make of @p input under @p list: the output bytes,
/// or nullopt for a refusal. @p streaming picks apply_streaming over apply().
std::optional<std::string> apply_list(const std::string& input, const EditList& list,
                                      bool streaming) {
    if (!list.remap.empty()) {
        const std::string out = "/tmp/helix_gcode_edit_list_" + std::to_string(getpid());
        const auto changed = GcodeToolRemapper::apply_to_file(input, out, list.remap);
        REQUIRE(changed.has_value());
        std::string bytes = read_bytes(out);
        std::filesystem::remove(out);
        return bytes;
    }
    GCodeFileModifier modifier;
    for (const auto& mod : list.modifications) {
        modifier.add_modification(mod);
    }
    const auto result = streaming ? modifier.apply_streaming(input) : modifier.apply(input);
    if (!result.success) {
        if (!result.modified_path.empty()) {
            std::filesystem::remove(result.modified_path);
        }
        return std::nullopt;
    }
    std::string bytes = read_bytes(result.modified_path);
    std::filesystem::remove(result.modified_path);
    return bytes;
}

} // namespace

TEST_CASE("gcode edit list: every golden case is byte-identical to its expected output",
          "[plugin_server_edits][gcode][modifier]") {
    const auto names = golden_cases();
    // An empty directory would pass by running nothing.
    REQUIRE(names.size() >= 10);

    for (const auto& name : names) {
        CAPTURE(name);
        const json spec = read_spec(name);
        REQUIRE(spec.is_object());
        const auto list = from_server_edits(spec["edits"]);
        REQUIRE(list.has_value());

        // The app writes exactly the list the plugin is handed.
        const auto round_trip = to_server_edits(*list);
        REQUIRE(round_trip.has_value());
        CHECK(*round_trip == spec["edits"]);

        const std::string input = golden_dir() + "/" + name + "/input.gcode";
        const bool refused =
            spec.contains("refused") && spec["refused"].is_boolean() && spec["refused"].get<bool>();
        for (const bool streaming : {true, false}) {
            CAPTURE(streaming);
            const auto out = apply_list(input, *list, streaming);
            if (refused) {
                CHECK_FALSE(out.has_value());
            } else {
                REQUIRE(out.has_value());
                CHECK(*out == read_bytes(golden_dir() + "/" + name + "/expected.gcode"));
            }
        }
    }
}

TEST_CASE("gcode edit list: the app's producers write the fixtures' lists",
          "[plugin_server_edits][gcode][modifier]") {
    auto scan_of = [](const std::string& name) {
        return GCodeOpsDetector{}.scan_content(
            read_bytes(golden_dir() + "/" + name + "/input.gcode"));
    };

    SECTION("a detected command commented out") {
        const auto scan = scan_of("comment_out");
        GCodeFileModifier modifier;
        modifier.disable_operations(scan, {OperationType::BED_MESH});
        CHECK(to_server_edits({modifier.modifications(), {}}) == read_spec("comment_out")["edits"]);
    }

    SECTION("skip parameters on the start macro") {
        const auto scan = scan_of("print_start_skip_params");
        GCodeFileModifier modifier;
        REQUIRE(modifier.add_print_start_skip_params(scan,
                                                     {{"SKIP_BED_MESH", "1"}, {"SKIP_QGL", "1"}}));
        CHECK(to_server_edits({modifier.modifications(), {}}) ==
              read_spec("print_start_skip_params")["edits"]);
    }

    SECTION("a macro parameter switched off") {
        const auto scan = scan_of("macro_param_rewrite");
        const auto op = scan.get_operation(OperationType::BED_MESH);
        REQUIRE(op.has_value());
        GCodeFileModifier modifier;
        REQUIRE(modifier.disable_operation(*op));
        CHECK(to_server_edits({modifier.modifications(), {}}) ==
              read_spec("macro_param_rewrite")["edits"]);
    }

    SECTION("a tool remap") {
        CHECK(to_server_edits({{}, {{0, 1}, {1, 0}}}) == read_spec("tool_remap")["edits"]);
    }
}

TEST_CASE("gcode edit list: a malformed list is refused as the plugin refuses it",
          "[plugin_server_edits][gcode]") {
    auto edit = [](json line, const char* action, json args) {
        return json{{"line_number", std::move(line)},
                    {"expect_raw_line", ""},
                    {"action", action},
                    {"args", std::move(args)}};
    };
    const json remap = edit(0, "tool_remap", {{"map", {{"0", 1}}}});

    CHECK_FALSE(from_server_edits(json::object()).has_value());
    CHECK_FALSE(from_server_edits(json::array({"x"})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(1, "explode", json::object())})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(1, "replace", json::object())})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(1, "delete", {{"gcode", "X"}})})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(0, "delete", json::object())})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(true, "delete", json::object())})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit("1", "delete", json::object())})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(3, "delete", {{"end_line", 2}})})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(1, "replace", {{"gcode", 7}})})).has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(0, "tool_remap", {{"map", {{"T0", 1}}}})}))
                    .has_value());
    CHECK_FALSE(from_server_edits(json::array({edit(0, "tool_remap", {{"map", {{"0", -1}}}})}))
                    .has_value());
    CHECK_FALSE(
        from_server_edits(json::array({edit(1, "tool_remap", {{"map", {{"0", 1}}}})})).has_value());
    CHECK_FALSE(
        from_server_edits(json::array({remap, edit(1, "delete", json::object())})).has_value());

    const auto parsed = from_server_edits(json::array({remap}));
    REQUIRE(parsed.has_value());
    CHECK(parsed->remap == std::map<int, int>{{0, 1}});
    CHECK(parsed->modifications.empty());
}

TEST_CASE("gcode edit list: the wait for print_edited grows with the file",
          "[plugin_server_edits][gcode]") {
    constexpr uint64_t kMiB = 1024 * 1024;
    CHECK(print_edited_timeout_ms(1) == kPrintEditedBaseTimeoutMs + kPrintEditedTimeoutMsPerMiB);
    CHECK(print_edited_timeout_ms(100 * kMiB) ==
          kPrintEditedBaseTimeoutMs + 100 * kPrintEditedTimeoutMsPerMiB);
    // Never shorter than the plugin's worker limit (600 s + 60 s/MiB) plus the start
    // it answers after, or the app gives up on a rewrite the plugin is still doing.
    for (const uint64_t size : {uint64_t{1}, 3 * kMiB / 2, 100 * kMiB, 900 * kMiB}) {
        INFO(size);
        const double plugin_limit_ms =
            1000.0 * (600.0 + 60.0 * static_cast<double>(size) / static_cast<double>(kMiB));
        CHECK(print_edited_timeout_ms(size) >= plugin_limit_ms + kPrintEditedStartMarginMs);
    }
    CHECK(print_edited_timeout_ms(0) == print_edited_timeout_ms(kPrintEditedAssumedBytes));
    CHECK(print_edited_timeout_ms(UINT64_MAX / 2) == UINT32_MAX);
}
