// SPDX-License-Identifier: GPL-3.0-or-later

// The plugin's file analysis record as the screen's first source: it wins wherever it answers,
// and the file read fills whatever it leaves open.

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/planted_gcode.h"
#include "../test_helpers/scoped_cache_dir.h"
#include "app_globals.h"
#include "async_lifetime_guard.h"
#include "core/update_queue.h"
#include "file_analysis.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "motor_ripple_store.h"
#include "print_start_inputs.h"
#include "printer_plugin_status_state.h"
#include "printer_state.h"

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::FileAnalysisReply;
using helix::FileAnalysisSource;
using helix::FileStartFacts;
using helix::PluginFeatureEntry;
using helix::PluginFeatureMap;
using helix::PluginFeatureState;
using json = nlohmann::json;

namespace {

PluginFeatureMap feature_map(int version, bool available, bool enabled) {
    PluginFeatureEntry e;
    e.version = version;
    e.available = available;
    e.enabled = enabled;
    return {{helix::kFileAnalysisFeature, e}};
}

FileAnalysisSource source_for(bool plugin, const PluginFeatureMap& features,
                              const std::string& file = "part.gcode") {
    return helix::file_analysis_source(helix::plugin_feature_state(plugin, features,
                                                                   helix::kFileAnalysisFeature,
                                                                   helix::kFileAnalysisMinVersion),
                                       file);
}

json record_json() {
    return json{{"schema", 1},
                {"filename", "part.gcode"},
                {"file_size", 1234},
                {"file_mtime", 1760000000.5},
                {"tools", json::array({json{{"tool", 2},
                                            {"mm", 40.0},
                                            {"grams", 0.12},
                                            {"color", "#0000FF"},
                                            {"material", "PETG"}},
                                       json{{"tool", 0},
                                            {"mm", 120.5},
                                            {"grams", 0.36},
                                            {"color", "#FF8800"},
                                            {"material", "PLA"}}})},
                {"objects",
                 {{"source", "label"},
                  {"list", json::array({json{{"name", "Box A"},
                                             {"center", {12.5, 12.5}},
                                             {"polygon", {{10, 10}, {15, 10}, {15, 15}}}}})}}},
                {"layers", {{"count", 3}, {"index", ".helix_index/part.gcode.layers.jsonl"}}},
                {"pauses", 1}};
}

json ready(json record) {
    return json{{"filename", "part.gcode"}, {"status", "ready"}, {"analysis", std::move(record)}};
}

} // namespace

// Decision

TEST_CASE("a .3mf or no file has no record, even with the feature ready",
          "[plugin_file_analysis]") {
    CHECK(source_for(true, feature_map(1, true, true)) == FileAnalysisSource::Plugin);
    for (const char* file : {"part.gcode.3mf", ""}) {
        INFO(file);
        CHECK(source_for(true, feature_map(1, true, true), file) == FileAnalysisSource::Fallback);
    }
}

// Reply

TEST_CASE("a ready reply carries the record", "[plugin_file_analysis]") {
    json sent = record_json();
    sent["bed"] = {
        {"settings", {{"curr_bed_type", "Cool Plate"}, {"support_multi_bed_types", "1"}}},
        {"lines", json::array({json{{"line", 7}, {"text", "M140 S35 ; bed"}, {"layer", 0}}})},
        {"commands", json::array({"M140", "G28"})},
        {"complete", true}};
    const FileAnalysisReply reply = helix::parse_file_analysis_reply(ready(sent));
    REQUIRE(reply.status == FileAnalysisReply::Status::Ready);
    REQUIRE(reply.record.has_value());
    const auto& rec = *reply.record;
    CHECK(rec.filename == "part.gcode");
    CHECK(rec.file_size == 1234);
    REQUIRE(rec.tools.size() == 2);
    CHECK(rec.tools[0].tool == 0); // ascending whatever the order sent
    CHECK(rec.tools[1].tool == 2);
    CHECK(rec.tools[1].grams == std::optional<double>(0.12));
    CHECK(rec.tools[1].color == "#0000FF");
    CHECK(rec.objects_source == "label");
    REQUIRE(rec.objects.size() == 1);
    CHECK(rec.objects[0].polygon.size() == 3);
    REQUIRE(rec.objects[0].center.has_value());
    CHECK(rec.objects[0].center->first == 12.5);
    CHECK(rec.layer_count == 3);
    CHECK(rec.layer_index == ".helix_index/part.gcode.layers.jsonl");
    CHECK(rec.pauses == 1);
    CHECK(rec.plate.slicer_name == "Cool Plate");
    REQUIRE(rec.bed_scan);
    CHECK(rec.bed_scan->complete);
    CHECK(rec.bed_scan->layer_count == 3);
    REQUIRE(rec.bed_scan->lines.size() == 1);
    CHECK(rec.bed_scan->lines[0].line_number == 7);
    CHECK(rec.bed_scan->lines[0].text == "M140 S35 ; bed");
    CHECK(rec.bed_scan->commands == std::set<std::string>{"G28", "M140"});

    // A line with no number cannot be edited, so the list no longer covers the file.
    sent["bed"]["lines"][0].erase("line");
    CHECK_FALSE(helix::parse_file_analysis_reply(ready(sent)).record->bed_scan->complete);
    // An older plugin's record has no bed lines at all.
    CHECK_FALSE(helix::parse_file_analysis_reply(ready(record_json())).record->bed_scan);
}

TEST_CASE("a record's lists keep their valid entries and drop the rest", "[plugin_file_analysis]") {
    json rec = record_json();
    rec["commanded_tools"] = json::array({0, 2, -1, 300, 1.5, "x", 3});
    rec["manual_change_tools"] = json::array({1, 7, "y", -2});
    rec["tool_select_macros"] = true;
    rec["header"] = {{"printer_model", "X1C"},
                     {"nozzle_diameters", json::array({0.4, "x", 0.6})},
                     {"nozzle_volume_types", json::array({"High Flow", 5, "weird", "Standard"})}};
    rec["objects"]["list"][0]["polygon"] = json::array({{1, 2}, {3}, {4, 5}, "x"});

    const auto reply = helix::parse_file_analysis_reply(ready(rec));
    REQUIRE(reply.record.has_value());
    const auto& r = *reply.record;
    CHECK(r.objects[0].polygon == std::vector<std::pair<double, double>>{{1, 2}, {4, 5}});
    REQUIRE(r.fit.sent.has_value());
    CHECK(r.fit.sent->tools == std::set<int>{0, 2, 3});
    CHECK(r.fit.sent->manual_change_tools == std::set<int>{1, 7});
    CHECK(r.fit.sent->tool_select_macros);
    CHECK(r.fit.printer_model == "X1C");
    CHECK(r.fit.nozzle_diameters == std::vector<double>{0.4, 0.6});
    CHECK(r.fit.nozzle_volume_types == std::vector<std::string>{"high_flow", "", "", "standard"});
}

TEST_CASE("a record's unknown or wrongly typed values stay unknown",
          "[plugin_file_analysis][lane_pa]") {
    json rec = record_json();
    rec["tools"] = json::array(
        {json{{"tool", 0}, {"mm", nullptr}, {"grams", "3"}, {"color", nullptr}, {"material", 5}}});
    const auto reply = helix::parse_file_analysis_reply(ready(rec));
    REQUIRE(reply.record.has_value());
    const auto& t = reply.record->tools.at(0);
    CHECK_FALSE(t.mm.has_value());
    CHECK_FALSE(t.grams.has_value());
    CHECK(t.color.empty());
    CHECK(t.material.empty());

    const auto sets_pa = [&rec] {
        return helix::parse_file_analysis_reply(ready(rec)).record->sets_pressure_advance;
    };
    CHECK_FALSE(sets_pa().has_value());
    rec["sets_pressure_advance"] = true;
    CHECK(sets_pa() == std::optional<bool>(true));
    rec["sets_pressure_advance"] = false;
    CHECK(sets_pa() == std::optional<bool>(false));
    rec["sets_pressure_advance"] = "yes";
    CHECK_FALSE(sets_pa().has_value());
}

TEST_CASE("pending, disabled and unreadable replies carry no record", "[plugin_file_analysis]") {
    CHECK(helix::parse_file_analysis_reply(json{{"status", "pending"}}).status ==
          FileAnalysisReply::Status::Pending);
    CHECK(helix::parse_file_analysis_reply(json{{"status", "disabled"}}).status ==
          FileAnalysisReply::Status::Disabled);
    json other_schema = record_json();
    other_schema["schema"] = 2;
    const auto newer = helix::parse_file_analysis_reply(ready(other_schema));
    CHECK(newer.status == FileAnalysisReply::Status::Invalid);
    CHECK_FALSE(newer.record.has_value());
    CHECK(helix::parse_file_analysis_reply(json::array()).status ==
          FileAnalysisReply::Status::Invalid);
    CHECK(helix::parse_file_analysis_reply(json{{"status", "ready"}}).status ==
          FileAnalysisReply::Status::Invalid);
}

// Merge

TEST_CASE("the record answers per field; what it leaves open keeps the metadata's",
          "[plugin_file_analysis]") {
    const auto apply = [](FileStartFacts& facts, const json& rec) {
        const auto reply = helix::parse_file_analysis_reply(ready(rec));
        REQUIRE(reply.record.has_value());
        helix::apply_file_analysis(facts, *reply.record);
    };
    FileStartFacts facts;
    facts.palette.colors = {"#111111", "#222222", "#333333"};
    facts.palette.materials = {"ABS", "ABS", "ABS"};
    facts.tools_used = {1};
    json rec = record_json();
    rec["tools"][0]["color"] = nullptr; // tool 2 has no color in the record
    apply(facts, rec);
    CHECK(facts.tools_used == std::set<int>{0, 2});
    CHECK(facts.palette.colors == std::vector<std::string>{"#FF8800", "#222222", "#333333"});
    CHECK(facts.palette.materials == std::vector<std::string>{"PLA", "ABS", "PETG"});
    CHECK(facts.tool_grams == std::vector<double>{0.36, 0.0, 0.12});

    // Grams are taken only when every printing tool has them.
    FileStartFacts no_grams;
    rec["tools"][0]["grams"] = nullptr;
    apply(no_grams, rec);
    CHECK(no_grams.tool_grams.empty());
    CHECK(no_grams.tools_used == std::set<int>{0, 2});

    // A record with no tools changes nothing.
    rec["tools"] = json::array();
    apply(facts, rec);
    CHECK(facts.tools_used == std::set<int>{0, 2});
    CHECK(facts.palette.colors.at(0) == "#FF8800");
}

// FileStartFactsLoader

namespace {

constexpr const char* kFooter = "; filament_type = ABS;ABS;ABS\n"
                                "; filament_colour = #111111;#222222;#333333\n"
                                "G28\n"
                                "T1\n"
                                "; filament used [g] = 0.00, 9.00, 0.00\n";

void drain() {
    for (int i = 0; i < 8; ++i) {
        helix::ui::UpdateQueue::instance().drain();
    }
}

struct AnalysisLoaderFixture : LVGLUITestFixture {
    AnalysisLoaderFixture() : client(MoonrakerClientMock::PrinterType::VORON_24) {
        client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPIMock>(client, get_printer_state());
    }
    ~AnalysisLoaderFixture() override {
        get_printer_state().plugin_status_state().set_features({});
        get_printer_state().set_helix_plugin_installed(false);
        drain();
        api.reset();
        client.disconnect();
    }

    void plugin(bool installed, PluginFeatureMap features) {
        get_printer_state().set_helix_plugin_installed(installed);
        drain();
        get_printer_state().plugin_status_state().set_features(std::move(features));
    }

    std::optional<FileStartFacts> load(const std::string& name) {
        helix::FileStartFactsLoader loader(api.get());
        std::optional<FileStartFacts> answer;
        loader.load(
            name, [&answer](FileStartFacts facts) { answer = std::move(facts); },
            [](helix::SharedCallback<void(bool, const std::string&)> done) { done(false, {}); });
        drain();
        return answer;
    }

    helix::test::ScopedCacheDir cache;
    MoonrakerClientMock client;
    std::unique_ptr<MoonrakerAPIMock> api;
};

} // namespace

TEST_CASE_METHOD(AnalysisLoaderFixture, "the loader takes the record before the footer",
                 "[plugin_file_analysis][print_start_inputs][loader]") {
    helix::PlantedGcode file("analysis_first.gcode", "", kFooter);
    plugin(true, feature_map(1, true, true));
    json rec = record_json();
    rec["filename"] = file.name();
    client.set_mock_file_analysis(file.name(), ready(rec));

    const auto answer = load(file.name());
    REQUIRE(answer.has_value());
    CHECK(client.call_count(helix::kFileAnalysisRpc) == 1);
    CHECK(answer->tools_used == std::set<int>{0, 2});
    CHECK(answer->tool_grams == std::vector<double>{0.36, 0.0, 0.12});
    CHECK(answer->palette.colors.at(0) == "#FF8800");
    CHECK(answer->palette.materials.at(2) == "PETG");
}

TEST_CASE_METHOD(AnalysisLoaderFixture, "what the record leaves open the footer fills",
                 "[plugin_file_analysis][print_start_inputs][loader]") {
    helix::PlantedGcode file("analysis_partial.gcode", "", kFooter);
    plugin(true, feature_map(1, true, true));
    // A partial record names the tool and has no grams; a pending one says nothing yet.
    const bool pending = GENERATE(false, true);
    CAPTURE(pending);
    if (!pending) {
        json rec = record_json();
        rec["tools"] = json::array({json{{"tool", 1},
                                         {"mm", 30.0},
                                         {"grams", nullptr},
                                         {"color", nullptr},
                                         {"material", nullptr}}});
        client.set_mock_file_analysis(file.name(), ready(rec));
    }

    const auto answer = load(file.name());
    REQUIRE(answer.has_value());
    CHECK(client.call_count(helix::kFileAnalysisRpc) == 1);
    CHECK(answer->tools_used == std::set<int>{1});
    CHECK(answer->tool_grams == std::vector<double>{0.0, 9.0, 0.0});
}

TEST_CASE_METHOD(AnalysisLoaderFixture, "without the feature the plugin is never asked",
                 "[plugin_file_analysis][print_start_inputs][loader]") {
    struct Row {
        const char* name;
        bool installed;
        PluginFeatureMap features;
    };
    const Row row = GENERATE_COPY(values<Row>({
        {"no plugin", false, feature_map(1, true, true)},
        {"no features map", true, {}},
        {"switched off", true, feature_map(1, true, false)},
        {"a contract below the minimum", true, feature_map(0, true, true)},
        {"unavailable", true, feature_map(1, false, true)},
    }));
    INFO(row.name);
    helix::PlantedGcode file("analysis_absent.gcode", "", kFooter);
    plugin(row.installed, row.features);
    client.set_mock_file_analysis(file.name(), ready(record_json()));

    const auto answer = load(file.name());
    REQUIRE(answer.has_value());
    CHECK(client.call_count(helix::kFileAnalysisRpc) == 0);
    CHECK(answer->tools_used == std::set<int>{1});
}

TEST_CASE_METHOD(AnalysisLoaderFixture,
                 "saved motor ripple bands send the loader back to the footer for the wall speed",
                 "[plugin_file_analysis][print_start_inputs][loader][2044]") {
    // The plugin's record answers every other question the footer could.
    constexpr const char* kWallSpeedFooter = "; filament_type = ABS;ABS;ABS\n"
                                             "; filament_colour = #111111;#222222;#333333\n"
                                             "G28\n"
                                             "T1\n"
                                             "; filament used [g] = 0.00, 9.00, 0.00\n"
                                             "; outer_wall_speed = 86\n";
    using helix::calibration::ripple::MotorId;
    using helix::calibration::ripple::RippleBand;
    using helix::calibration::ripple::RippleResultCache;
    using helix::calibration::ripple::SweepResult;
    RippleResultCache::instance().clear();
    struct ClearBands {
        ~ClearBands() {
            RippleResultCache::instance().clear();
        }
    } clear_bands;

    helix::PlantedGcode file("analysis_wall_speed.gcode", "", kWallSpeedFooter);
    plugin(true, feature_map(1, true, true));
    json rec = record_json();
    rec["filename"] = file.name();
    client.set_mock_file_analysis(file.name(), ready(rec));

    SECTION("no sweep saved: the record settles the file and the footer is not read") {
        const auto answer = load(file.name());
        REQUIRE(answer.has_value());
        CHECK_FALSE(answer->outer_wall_speed_mm_s.has_value());
    }
    SECTION("a sweep saved: the footer is read for its outer wall speed") {
        SweepResult saved;
        saved.bands.push_back(
            RippleBand{MotorId::StepperY, 41.6f, 44.9f, 4, 43.2f, 905.0f, 216.0f});
        RippleResultCache::instance().save(*api, saved);
        REQUIRE_FALSE(RippleResultCache::instance().bands().empty());

        const auto answer = load(file.name());
        REQUIRE(answer.has_value());
        REQUIRE(answer->outer_wall_speed_mm_s.has_value());
        CHECK(*answer->outer_wall_speed_mm_s == 86.0f);
    }
}

// Layer index sidecar fetch

TEST_CASE_METHOD(AnalysisLoaderFixture, "the sidecar the record names reaches the load",
                 "[plugin_file_analysis][layer_index]") {
    helix::PlantedGcode file("sidecar_owner.gcode", "", kFooter);
    // The mock serves a download by its basename from the planted root.
    helix::PlantedGcode sidecar("sidecar_owner.gcode.layers.jsonl", "", "{\"format\":1}\n");
    json rec = record_json();
    rec["layers"]["index"] = ".helix_index/sidecar_owner.gcode.layers.jsonl";
    client.set_mock_file_analysis(file.name(), ready(rec));
    helix::AsyncLifetimeGuard guard;

    std::optional<std::string> got;
    helix::with_layer_index_sidecar(api.get(), PluginFeatureState::Ready, file.name(),
                                    /*wanted=*/true, guard.token(),
                                    [&got](std::string s) { got = std::move(s); });
    for (int i = 0; i < 50 && !got; ++i) {
        drain();
        process_lvgl(10);
    }
    REQUIRE(got.has_value());
    CHECK(*got == "{\"format\":1}\n");
}

TEST_CASE_METHOD(AnalysisLoaderFixture, "no record, no sidecar",
                 "[plugin_file_analysis][layer_index]") {
    helix::PlantedGcode file("sidecar_none.gcode", "", kFooter);
    helix::AsyncLifetimeGuard guard;
    std::optional<std::string> got;

    SECTION("feature not ready: answered at once, plugin not asked") {
        helix::with_layer_index_sidecar(api.get(), PluginFeatureState::Disabled, file.name(),
                                        /*wanted=*/true, guard.token(),
                                        [&got](std::string s) { got = std::move(s); });
        REQUIRE(got.has_value());
        CHECK(client.call_count(helix::kFileAnalysisRpc) == 0);
    }
    SECTION("a load that will not stream: answered at once, plugin not asked") {
        helix::with_layer_index_sidecar(api.get(), PluginFeatureState::Ready, file.name(),
                                        /*wanted=*/false, guard.token(),
                                        [&got](std::string s) { got = std::move(s); });
        REQUIRE(got.has_value());
        CHECK(client.call_count(helix::kFileAnalysisRpc) == 0);
    }
    SECTION("pending") {
        helix::with_layer_index_sidecar(api.get(), PluginFeatureState::Ready, file.name(),
                                        /*wanted=*/true, guard.token(),
                                        [&got](std::string s) { got = std::move(s); });
        drain();
        REQUIRE(got.has_value());
        CHECK(client.call_count(helix::kFileAnalysisRpc) == 1);
    }
    CHECK(got->empty());
}
