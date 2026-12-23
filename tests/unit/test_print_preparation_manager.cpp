// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_busy_overlay.h"
#include "ui_pre_print_options_renderer.h"
#include "ui_print_preparation_manager.h"

#include "../fake_moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/moonraker_client_mock_test_access.h"
#include "../test_helpers/moonraker_manager_test_access.h"
#include "../test_helpers/planted_gcode.h"
#include "../test_helpers/preprint_config_scope.h"
#include "../test_helpers/print_preparation_manager_test_access.h"
#include "../test_helpers/print_start_collector_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "capability_matrix.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "gcode_edit_list.h"
#include "gcode_file_modifier.h"
#include "gcode_ops_detector.h"
#include "macro_param_cache.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"
#include "moonraker_manager.h"
#include "operation_registry.h"
#include "pre_start_exclude.h"
#include "preprint_predictor.h"
#include "print_start_analyzer.h"
#include "print_start_collector.h"
#include "print_start_phase_label.h"
#include "printer_composite_visibility_state.h"
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_profile_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "storage_report.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {
/// The pre-start block carries a line per applicable PreStartGcode option, so a
/// test about one option must not assert the whole vector's shape — the K2 Plus
/// also emits its bed_mesh macro. Returns the single line containing `needle`.
std::string line_containing(const std::vector<std::string>& lines, const std::string& needle) {
    std::string found;
    for (const auto& l : lines) {
        if (l.find(needle) != std::string::npos) {
            REQUIRE(found.empty()); // exactly one match expected
            found = l;
        }
    }
    return found;
}
} // namespace

TEST_CASE_METHOD(HelixTestFixture, "PrintPreparationManager: can_modify_gcode",
                 "[print_preparation][safety]") {
    lv_init_safe();
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);

    PrintPreparationManager manager;

    SECTION("the plugin is the whole answer") {
        manager.set_dependencies(nullptr, &printer_state);

        // Unknown must not read as permission: the probe answers after first
        // paint, and a rewrite sent before it lands cannot be un-filed from
        // history afterwards.
        CHECK_FALSE(manager.can_modify_gcode());

        printer_state.set_helix_plugin_installed(false);
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(manager.can_modify_gcode());

        printer_state.set_helix_plugin_installed(true);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(manager.can_modify_gcode());
    }

    SECTION("a transport that keeps no local copy declines even with the plugin") {
        // The rewrite streams through a downloaded copy; asking for one on such a
        // transport fails the start instead of printing the original.
        MockPrinter mock_printer;
        manager.set_dependencies(&mock_printer.api, &printer_state);
        printer_state.set_helix_plugin_installed(true);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(manager.can_modify_gcode());

        mock_printer.api.transfers_mock().mock_no_local_copies();
        manager.set_dependencies(&mock_printer.api, &printer_state); // asks the transport
        CHECK_FALSE(manager.can_modify_gcode());
        manager.set_dependencies(nullptr, nullptr);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: dropped modifications name the device, not the plugin, "
                 "when the transport keeps no copy",
                 "[print_preparation][safety]") {
    lv_init_safe();
    MockPrinter mock_printer;
    PrintPreparationManager manager;
    manager.set_dependencies(&mock_printer.api, &mock_printer.state);
    mock_printer.state.set_helix_plugin_installed(true);
    helix::ui::UpdateQueue::instance().drain();

    std::vector<std::string> shown;
    set_test_notification_warning_hook([&shown](const std::string& m) { shown.push_back(m); });
    struct HookReset {
        ~HookReset() {
            set_test_notification_warning_hook(nullptr);
        }
    } reset;
    auto warned = [&manager, &shown]() {
        shown.clear();
        manager.warn_modifications_dropped({});
        return shown.size() == 1 ? shown[0] : std::string();
    };

    SECTION("a transport without local copies") {
        mock_printer.api.transfers_mock().mock_no_local_copies();
        manager.set_dependencies(&mock_printer.api, &mock_printer.state);
        REQUIRE(manager.gcode_rewrite_block() == helix::GcodeRewriteBlock::NoLocalCopies);
        CHECK(warned() ==
              "Modifying G-code is not available on this device. Printing original file.");
    }
    SECTION("a missing plugin, for contrast") {
        mock_printer.state.set_helix_plugin_installed(false);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(warned() == "Modifying G-code needs the HelixPrint plugin. Printing original file.");
    }
    manager.set_dependencies(nullptr, nullptr);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: rewrite-gated macro rows do not show the options card "
                 "on a transport without local copies",
                 "[print_preparation][safety]") {
    lv_init_safe();
    MockPrinter mock_printer;
    PrinterState& state = mock_printer.state;
    PrintPreparationManager manager;
    manager.set_dependencies(&mock_printer.api, &state);
    state.set_helix_plugin_installed(true);
    helix::ui::UpdateQueue::instance().drain();

    // A generic profile whose PRINT_START offers one skip, a MacroParam with no
    // pre-start block: disabling it rewrites the job.
    PrintStartAnalysis analysis;
    analysis.found = true;
    analysis.macro_name = "PRINT_START";
    PrintStartOperation op;
    op.name = "BED_MESH_CALIBRATE";
    op.category = PrintStartOpCategory::BED_MESH;
    op.has_skip_param = true;
    op.skip_param_name = "SKIP_BED_MESH";
    op.param_semantic = ParameterSemantic::OPT_OUT;
    analysis.operations.push_back(op);

    auto card = [&state]() {
        // The plugin lands through the queue and its observer queues the count.
        helix::ui::UpdateQueue::instance().drain_until_empty();
        return lv_subject_get_int(
            state.composite_visibility_state().get_has_any_preprint_options_subject());
    };

    manager.set_macro_analysis(analysis);
    REQUIRE(card() == 1);

    // The row hides on this transport, so the card has nothing to show.
    mock_printer.api.transfers_mock().mock_no_local_copies();
    manager.set_dependencies(&mock_printer.api, &state);
    CHECK(card() == 0);

    // The plugin changing republishes the count too.
    mock_printer.api.transfers_mock().mock_no_local_copies(false);
    manager.set_dependencies(&mock_printer.api, &state);
    state.set_helix_plugin_installed(false);
    CHECK(card() == 0);
    state.set_helix_plugin_installed(true);
    CHECK(card() == 1);
    manager.set_dependencies(nullptr, nullptr);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: a queued plugin change after the API is freed reads "
                 "nothing of it",
                 "[print_preparation][preparation][lifecycle]") {
    lv_init_safe();
    PrinterState& state = get_printer_state();
    PrinterStateTestAccess::reset(state);
    state.init_subjects(false);

    auto device = std::make_unique<MockPrinter>();
    PrintPreparationManager manager;
    manager.set_dependencies(&device->api, &state);
    helix::ui::UpdateQueue::instance().drain();

    // The plugin answer lands through the queue, and its observer queues the
    // option-count publish behind it. The owner frees the API in between.
    state.set_helix_plugin_installed(true);
    helix::ui::UpdateQueue::instance().drain();
    device.reset();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(manager.gcode_rewrite_block() == helix::GcodeRewriteBlock::None);

    // Clearing the dependencies drops the observer, so a later change queues
    // nothing for this manager.
    manager.set_dependencies(nullptr, nullptr);
    state.set_helix_plugin_installed(false);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

/// The option-state callback over a map: 1 on, 0 off, -1 (or absent) no row for that id.
struct MockOptionState {
    std::map<std::string, int> values;

    /// Mark `id` as ENABLED (visible + checked).
    void enable(const std::string& id) {
        values[id] = 1;
    }
    /// Mark `id` as DISABLED (visible + unchecked).
    void disable(const std::string& id) {
        values[id] = 0;
    }

    /// Build a callable provider that closes over this map.
    [[nodiscard]] std::function<int(const std::string&)> provider() {
        return [this](const std::string& id) -> int {
            auto it = values.find(id);
            return (it != values.end()) ? it->second : -1;
        };
    }
};

namespace {

/// The six option ids PrePrintOptions carries, with the field each one fills.
struct OptionField {
    const char* id;
    bool PrePrintOptions::*field;
};
const OptionField kOptionFields[] = {
    {"bed_mesh", &PrePrintOptions::bed_mesh},     {"qgl", &PrePrintOptions::qgl},
    {"z_tilt", &PrePrintOptions::z_tilt},         {"nozzle_clean", &PrePrintOptions::nozzle_clean},
    {"purge_line", &PrePrintOptions::purge_line}, {"timelapse", &PrePrintOptions::timelapse},
};

} // namespace

TEST_CASE("PrintPreparationManager: the option-state provider decides each option's state",
          "[print_preparation][options]") {
    // No printer DB is attached, so nothing falls back to a database default.
    lv_init_safe();
    PrintPreparationManager manager;
    for (const auto& f : kOptionFields) {
        INFO(f.id);
        CHECK_FALSE(manager.read_options_from_subjects().*(f.field)); // no provider
    }
    MockOptionState state;
    manager.set_option_state_provider(state.provider());

    const std::pair<int, PrePrintOptionState> values[] = {
        {1, PrePrintOptionState::ENABLED},
        {0, PrePrintOptionState::DISABLED},
        {-1, PrePrintOptionState::NOT_APPLICABLE},
    };
    for (const auto& [value, expected] : values) {
        for (const auto& f : kOptionFields) {
            state.values[f.id] = value;
        }
        const auto options = manager.read_options_from_subjects();
        for (const auto& f : kOptionFields) {
            INFO(f.id << " = " << value);
            CHECK(options.*(f.field) == (value == 1));
            CHECK(manager.get_option_state(f.id) == expected);
        }
    }

    // One id on, the rest off: each field reads its own id.
    for (const auto& on : kOptionFields) {
        for (const auto& f : kOptionFields) {
            state.values[f.id] = std::string(f.id) == on.id ? 1 : 0;
        }
        const auto options = manager.read_options_from_subjects();
        for (const auto& f : kOptionFields) {
            INFO(on.id << " on, reading " << f.id);
            CHECK(options.*(f.field) == (std::string(f.id) == on.id));
        }
    }
    CHECK(manager.get_option_state("nonexistent_op") == PrePrintOptionState::NOT_APPLICABLE);
}

namespace {

/// Known heating rates for the estimate tests, cleared again on the way out.
struct EstimateRatesScope {
    EstimateRatesScope() {
        auto& rates = ThermalRateManager::instance();
        rates.reset();
        rates.get_model("extruder").set_default_rate(0.5f);
        rates.get_model("heater_bed").set_default_rate(2.0f);
    }
    ~EstimateRatesScope() {
        ThermalRateManager::instance().reset();
    }
};

FileMetadata file_at(double bed_c, double nozzle_c) {
    FileMetadata m;
    m.filename = "estimate.gcode";
    m.first_layer_bed_temp = bed_c;
    m.first_layer_extr_temp = nozzle_c;
    return m;
}

void set_temps(PrinterState& ps, int bed_c, int nozzle_c) {
    lv_subject_set_int(ps.temperature_state().get_bed_temp_subject(), bed_c * 10);
    lv_subject_set_int(ps.temperature_state().get_active_extruder_temp_subject(), nozzle_c * 10);
}

int sum_of_default_phases() {
    const auto homing = static_cast<int>(helix::PrintStartPhase::HOMING);
    int total = 0;
    for (const auto& [phase, secs] : helix::PreprintPredictor::default_phase_durations()) {
        total +=
            phase == homing ? std::max(secs, helix::PreprintPredictor::kMinHomingSeconds) : secs;
    }
    return total;
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: estimate heats to the file's temperatures",
                 "[print_preparation][estimate]") {
    lv_init_safe();
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);

    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);
    lv_subject_t* const estimate = manager.get_preprint_estimate_subject();
    PreprintConfigScope config;
    EstimateRatesScope rates;
    auto& thermal = ThermalRateManager::instance();
    const FileMetadata file = file_at(60, 220);

    SECTION("no metadata yet: no estimate") {
        set_temps(printer_state, 25, 25);
        lv_subject_set_int(estimate, 123);
        manager.recalculate_estimate(nullptr, file.filename);
        REQUIRE(lv_subject_get_int(estimate) == 0);
    }

    SECTION("cold printer, no history: the full heat-up plus every default phase") {
        set_temps(printer_state, 25, 25);
        manager.recalculate_estimate(&file, file.filename);
        const float heat = thermal.estimate_heating_seconds("extruder", 25.0f, 220.0f) +
                           thermal.estimate_heating_seconds("heater_bed", 25.0f, 60.0f);
        REQUIRE(heat > 100.0f);
        REQUIRE(lv_subject_get_int(estimate) == static_cast<int>(heat + sum_of_default_phases()));
        REQUIRE(lv_subject_get_int(estimate) > 300);
    }

    SECTION("a printer with its own default phases uses them") {
        const std::string name = "Elegoo Centauri Carbon";
        PreprintConfigScope typed(name);
        printer_state.set_printer_type_sync(name);
        set_temps(printer_state, 25, 25);
        manager.invalidate_predictor_cache();
        manager.recalculate_estimate(&file, file.filename);
        const float heat = thermal.estimate_heating_seconds("extruder", 25.0f, 220.0f) +
                           thermal.estimate_heating_seconds("heater_bed", 25.0f, 60.0f);
        REQUIRE(sum_of_default_phases() != 260);
        REQUIRE(lv_subject_get_int(estimate) == static_cast<int>(heat + sum_of_default_phases()));
    }

    SECTION("history: the recorded wall clock, heating included") {
        helix::PreprintEntry e;
        e.total_seconds = 400;
        e.timestamp = 1000;
        e.temp_bucket = 1;
        e.window = helix::PreprintWindow::PrinterEdge;
        e.phase_durations = {{static_cast<int>(helix::PrintStartPhase::HOMING), 30},
                             {static_cast<int>(helix::PrintStartPhase::BED_MESH), 120}};
        helix::PreprintPredictor::append_to_config(e);
        set_temps(printer_state, 25, 25);
        manager.invalidate_predictor_cache();
        manager.recalculate_estimate(&file, file.filename);
        REQUIRE(lv_subject_get_int(estimate) == 400);

        SECTION("a toggle turned off subtracts its phase") {
            manager.set_option_state_provider(
                [](const std::string& id) { return id == "bed_mesh" ? 0 : -1; });
            manager.recalculate_estimate(&file, file.filename);
            REQUIRE(lv_subject_get_int(estimate) == 280);
        }

        SECTION("a toggle left on keeps its phase") {
            manager.set_option_state_provider(
                [](const std::string& id) { return id == "bed_mesh" ? 1 : -1; });
            manager.recalculate_estimate(&file, file.filename);
            REQUIRE(lv_subject_get_int(estimate) == 400);
        }
    }

    SECTION("history that never named a phase: a toggle left on adds nothing") {
        // AD5M-style: the start meshes, the matcher never mapped it, so the
        // mesh is already inside the recorded 400s.
        helix::PreprintEntry e;
        e.total_seconds = 400;
        e.timestamp = 1000;
        e.temp_bucket = 1;
        e.window = helix::PreprintWindow::PrinterEdge;
        e.phase_durations = {{static_cast<int>(helix::PrintStartPhase::HOMING), 30}};
        helix::PreprintPredictor::append_to_config(e);
        set_temps(printer_state, 25, 25);
        manager.invalidate_predictor_cache();
        manager.set_option_state_provider([](const std::string& id) {
            return id == "bed_mesh" || id == "qgl" || id == "z_tilt" || id == "nozzle_clean" ||
                           id == "purge_line"
                       ? 1
                       : -1;
        });
        manager.recalculate_estimate(&file, file.filename);
        REQUIRE(lv_subject_get_int(estimate) == 400);
    }
}

TEST_CASE_METHOD(
    HelixTestFixture,
    "PrintPreparationManager: recalculate before any getter still computes an estimate",
    "[print_preparation][estimate]") {
    // The detail view's first open calls recalculate_estimate() before
    // anything has fetched the estimate subject, so the recalculation must
    // initialize the subject itself rather than read back the initial 0.
    lv_init_safe();
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);

    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);

    PreprintConfigScope config;
    EstimateRatesScope rates;
    set_temps(printer_state, 25, 25);
    const FileMetadata file = file_at(60, 220);
    manager.recalculate_estimate(&file, file.filename);

    auto& thermal = ThermalRateManager::instance();
    const float heat = thermal.estimate_heating_seconds("extruder", 25.0f, 220.0f) +
                       thermal.estimate_heating_seconds("heater_bed", 25.0f, 60.0f);
    lv_subject_t* const estimate = manager.get_preprint_estimate_subject();
    REQUIRE(lv_subject_get_int(estimate) == static_cast<int>(heat + sum_of_default_phases()));
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: capabilities update when PrinterState type changes",
                 "[print_preparation][capabilities][lt1]") {
    // Initialize LVGL for PrinterState subjects
    lv_init_safe();

    // Create PrinterState and initialize subjects
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);

    // Create manager and set dependencies
    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);

    const auto& options = [&]() -> const auto& {
        return printer_state.profile_state().pre_print_option_set();
    };
    for (const char* unknown : {"Generic Unknown Printer XYZ", ""}) {
        CAPTURE(unknown);
        printer_state.set_printer_type_sync("FlashForge Adventurer 5M Pro");
        REQUIRE(options().macro_name == "START_PRINT");
        REQUIRE(options().find("bed_mesh") != nullptr);

        printer_state.set_printer_type_sync(unknown);
        CHECK(options().empty());
        CHECK(options().macro_name.empty());
    }
}

// The database's option ids must be category_to_string()'s, which macro analysis keys on.
TEST_CASE("PrintPreparationManager: option id keys are consistent",
          "[print_preparation][option_keys]") {
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::BED_MESH)) == "bed_mesh");
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::QGL)) == "qgl");
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::Z_TILT)) == "z_tilt");
    REQUIRE(std::string(category_to_string(PrintStartOpCategory::NOZZLE_CLEAN)) == "nozzle_clean");

    auto caps = PrinterDetector::get_pre_print_option_set("FlashForge Adventurer 5M Pro");
    REQUIRE_FALSE(caps.empty());
    REQUIRE(caps.find("bed_mesh") != nullptr);
    REQUIRE(caps.find("bed_leveling") == nullptr);
}

/**
 * Input shaping is not a pre-print step: a U1 start offers no shaper option
 * and sends no SHAPER_CALIBRATE preference.
 */
TEST_CASE_METHOD(HelixTestFixture, "PrintPreparationManager: a U1 start sends no SHAPER_CALIBRATE",
                 "[print_preparation][pre_print_options][snapmaker_u1]") {
    lv_init_safe();

    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);
    printer_state.set_printer_type_sync("Snapmaker U1");

    REQUIRE(printer_state.profile_state().pre_print_option_set().find("shaper_calibrate") ==
            nullptr);

    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);
    // Even a provider answering "on" for a shaper id it was never offered
    // changes nothing.
    manager.set_option_state_provider([](const std::string&) { return 1; });

    auto lines = PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(manager);
    REQUIRE(line_containing(lines, "SHAPER").empty());
    REQUIRE(line_containing(lines, "BED_LEVEL") == "SET_PRINT_PREFERENCES BED_LEVEL=1");
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: U1 flow calibration needs every used slot's material",
                 "[print_preparation][pre_print_options][snapmaker_u1][preflight]") {
    lv_init_safe();

    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);
    printer_state.set_printer_type_sync("Snapmaker U1");
    const PrePrintOption* flow =
        printer_state.profile_state().pre_print_option_set().find("flow_calibrate");
    REQUIRE(flow != nullptr);
    REQUIRE(flow->needs_material);

    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);
    int flow_state = 1;
    manager.set_option_state_provider(
        [&flow_state](const std::string& id) { return id == "flow_calibrate" ? flow_state : 1; });
    CHECK(manager.enabled_options_need_material());
    flow_state = 0;
    CHECK_FALSE(manager.enabled_options_need_material());

    // A queued job's saved choice is asked first.
    CHECK(manager.enabled_options_need_material([](const std::string&) { return 1; }));
    flow_state = 1;
    CHECK_FALSE(manager.enabled_options_need_material(
        [](const std::string& id) { return id == "flow_calibrate" ? 0 : -1; }));
    // A saved set that does not name the option falls through to the live state.
    CHECK(manager.enabled_options_need_material([](const std::string&) { return -1; }));
}

TEST_CASE("PrintPreparationManager: build_pre_start_gcode_block (join contract)",
          "[print_preparation][pre_print_options][gcode_join]") {
    const struct {
        const char* setup;
        std::vector<std::string> lines;
        bool emit_setup;
        const char* joined;
    } rows[] = {
        {"PRINT_PREPARED", {"LOAD_AI_RUN SWITCH=1"}, true, "PRINT_PREPARED\nLOAD_AI_RUN SWITCH=1"},
        {"PRINT_PREPARED", {"LOAD_AI_RUN SWITCH=0"}, false, "LOAD_AI_RUN SWITCH=0"},
        {"", {"LOAD_AI_RUN SWITCH=1"}, true, "LOAD_AI_RUN SWITCH=1"},
        {"PRINT_PREPARED", {"A", "B", "C"}, true, "PRINT_PREPARED\nA\nB\nC"},
        {"PRINT_PREPARED", {}, true, "PRINT_PREPARED"},
        {"PRINT_PREPARED", {}, false, ""},
        {"", {}, true, ""},
    };
    for (const auto& row : rows) {
        CAPTURE(row.setup, row.lines, row.emit_setup);
        CHECK(PrintPreparationManagerTestAccess::build_pre_start_gcode_block(
                  row.setup, row.lines, row.emit_setup) == row.joined);
    }
}

// A hidden option is not "turned off by the user": emitting its skip param would skip a step
// nobody was asked about.
TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: which skip param an option's state sends",
                 "[print_preparation][option_state][p3]") {
    enum class Source { MacroOptOut, MacroOptIn, Database };
    const struct {
        const char* name;
        Source source;
        int state;         // the provider's answer: 1 on, 0 off, -1 hidden or unset
        const char* param; // "": nothing is sent
        const char* value;
    } rows[] = {
        {"opt-out on", Source::MacroOptOut, 1, "", ""},
        {"opt-out off", Source::MacroOptOut, 0, "SKIP_BED_MESH", "1"},
        {"opt-out hidden", Source::MacroOptOut, -1, "", ""},
        {"opt-in off", Source::MacroOptIn, 0, "FORCE_BED_MESH", "0"},
        {"database on", Source::Database, 1, "", ""},
        {"database off", Source::Database, 0, "SKIP_LEVELING", "1"},
        {"database unset keeps its default, on", Source::Database, -1, "", ""},
    };
    lv_init_safe();
    for (const auto& row : rows) {
        INFO(row.name);
        PrintPreparationManager manager;
        manager.set_option_state_provider([&row](const std::string&) { return row.state; });
        if (row.source == Source::Database) {
            PrinterState& printer_state = get_printer_state();
            PrinterStateTestAccess::reset(printer_state);
            printer_state.init_subjects(false);
            printer_state.set_printer_type_sync("FlashForge Adventurer 5M Pro");
            manager.set_dependencies(nullptr, &printer_state);
        } else {
            const bool opt_in = row.source == Source::MacroOptIn;
            PrintStartAnalysis analysis;
            analysis.found = true;
            analysis.macro_name = "PRINT_START";
            PrintStartOperation op;
            op.name = "BED_MESH_CALIBRATE";
            op.category = PrintStartOpCategory::BED_MESH;
            op.has_skip_param = true;
            op.skip_param_name = opt_in ? "FORCE_BED_MESH" : "SKIP_BED_MESH";
            op.param_semantic = opt_in ? ParameterSemantic::OPT_IN : ParameterSemantic::OPT_OUT;
            analysis.operations.push_back(op);
            manager.set_macro_analysis(analysis);
        }

        const auto params = PrintPreparationManagerTestAccess::get_skip_params(manager);
        if (*row.param == '\0') {
            CHECK(params.empty());
        } else {
            REQUIRE(params.size() == 1);
            CHECK(params[0].first == row.param);
            CHECK(params[0].second == row.value);
        }
    }
}

TEST_CASE_METHOD(HelixTestFixture, "PrintPreparationManager: build_capability_matrix",
                 "[print_preparation][p3]") {
    lv_init_safe();
    PrintPreparationManager manager;
    CHECK_FALSE(manager.build_capability_matrix().has_any_controllable());

    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);
    printer_state.set_printer_type_sync("FlashForge Adventurer 5M Pro"); // bed_mesh only
    manager.set_dependencies(nullptr, &printer_state);

    PrintStartAnalysis analysis;
    analysis.found = true;
    analysis.macro_name = "PRINT_START";
    PrintStartOperation qgl;
    qgl.name = "QUAD_GANTRY_LEVEL";
    qgl.category = PrintStartOpCategory::QGL;
    qgl.has_skip_param = true;
    qgl.skip_param_name = "SKIP_QGL";
    qgl.param_semantic = ParameterSemantic::OPT_OUT;
    analysis.operations.push_back(qgl);
    analysis.controllable_count = 1;
    analysis.is_controllable = true;
    manager.set_macro_analysis(analysis);

    gcode::ScanResult scan;
    gcode::DetectedOperation clean;
    clean.type = gcode::OperationType::NOZZLE_CLEAN;
    clean.embedding = gcode::OperationEmbedding::MACRO_CALL;
    clean.macro_name = "CLEAN_NOZZLE";
    clean.line_number = 25;
    scan.operations.push_back(clean);
    manager.set_cached_scan_result(scan, "test_file.gcode");

    const auto matrix = manager.build_capability_matrix();
    const auto best = [&](OperationCategory category) {
        const auto source = matrix.get_best_source(category);
        REQUIRE(source.has_value());
        return *source;
    };
    CHECK(best(OperationCategory::BED_MESH).origin == CapabilityOrigin::DATABASE);
    CHECK(best(OperationCategory::BED_MESH).param_name == "SKIP_LEVELING");
    CHECK(best(OperationCategory::QGL).origin == CapabilityOrigin::MACRO_ANALYSIS);
    CHECK(best(OperationCategory::QGL).param_name == "SKIP_QGL");
    CHECK(best(OperationCategory::NOZZLE_CLEAN).origin == CapabilityOrigin::FILE_SCAN);
    CHECK(best(OperationCategory::NOZZLE_CLEAN).line_number == 25);
}

// The operation registry: the one list of controllable operations
//
// Adding a controllable operation means an OperationCategory value, an
// OperationRegistry entry, keyword patterns, skip/perform parameter variations,
// category_key()/category_name(), and printer database entries. Source priority
// and OPT_IN/OPT_OUT semantics are test_capability_matrix.cpp's.

TEST_CASE("PrepManager: the operation registry lists every controllable operation once",
          "[print_preparation][p5]") {
    const std::pair<OperationCategory, const char*> controllable[] = {
        {OperationCategory::BED_MESH, "bed_mesh"},
        {OperationCategory::QGL, "qgl"},
        {OperationCategory::Z_TILT, "z_tilt"},
        {OperationCategory::NOZZLE_CLEAN, "nozzle_clean"},
        {OperationCategory::PURGE_LINE, "purge_line"}};
    for (const auto& [category, key] : controllable) {
        INFO(key);
        const auto info = OperationRegistry::get(category);
        REQUIRE(info.has_value());
        CHECK(info->capability_key == key);
        CHECK(std::string(category_key(category)) == key);
        CHECK(info->friendly_name == category_name(category));
        const auto by_key = OperationRegistry::get_by_key(key);
        REQUIRE(by_key.has_value());
        CHECK(by_key->category == category);
        // Detection in macros needs a skip or perform spelling for it.
        CHECK(
            (!get_skip_variations(category).empty() || !get_perform_variations(category).empty()));
    }

    // The capability matrix accepts every registry operation from either source.
    PrintStartAnalysis analysis;
    analysis.found = true;
    PrePrintOptionSet db_caps;
    db_caps.macro_name = "START_PRINT";
    for (const auto& info : OperationRegistry::all()) {
        PrintStartOperation op;
        op.name = info.capability_key;
        op.category = static_cast<PrintStartOpCategory>(info.category);
        op.has_skip_param = true;
        op.skip_param_name = "SKIP_" + info.capability_key;
        op.param_semantic = ParameterSemantic::OPT_OUT;
        analysis.operations.push_back(op);

        PrePrintOption opt;
        opt.id = info.capability_key;
        opt.strategy_kind = PrePrintStrategyKind::MacroParam;
        opt.strategy = PrePrintStrategyMacroParam{"PARAM_" + info.capability_key, "1", "0", ""};
        db_caps.options.push_back(opt);
    }
    CapabilityMatrix from_macro;
    from_macro.add_from_macro_analysis(analysis);
    CapabilityMatrix from_database;
    from_database.add_from_database(db_caps);
    for (const auto& info : OperationRegistry::all()) {
        INFO(info.capability_key);
        CHECK(from_macro.is_controllable(info.category));
        CHECK(from_database.is_controllable(info.category));
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: timelapse option synthesized when plugin available",
                 "[print_preparation][timelapse][p4]") {
    lv_init_safe();
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);
    printer_state.set_printer_type_sync("Creality K2 Plus");
    const auto timelapse = [&] {
        return printer_state.profile_state().pre_print_option_set().find("timelapse");
    };
    const auto set_available = [&](bool available) {
        printer_state.set_timelapse_available(available);
        helix::ui::UpdateQueue::instance().drain();
    };
    REQUIRE(timelapse() == nullptr);

    set_available(true);
    const PrePrintOption* tl = timelapse();
    REQUIRE(tl != nullptr);
    CHECK(tl->category == PrePrintCategory::Monitoring);
    CHECK_FALSE(tl->default_enabled);
    CHECK(tl->strategy_kind == PrePrintStrategyKind::RuntimeCommand);
    const auto* cmd = std::get_if<PrePrintStrategyRuntimeCommand>(&tl->strategy);
    REQUIRE(cmd != nullptr);
    CHECK(cmd->command_enabled == "timelapse:on");
    CHECK(cmd->command_disabled == "timelapse:off");

    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);
    manager.set_option_state_provider(
        [](const std::string& id) { return id == "timelapse" ? 1 : -1; });
    CHECK(manager.get_option_state("timelapse") == PrePrintOptionState::ENABLED);

    set_available(false);
    CHECK(timelapse() == nullptr);
}

TEST_CASE_METHOD(
    HelixTestFixture,
    "PrintPreparationManager: collect_pre_start_gcode_lines emits ai_detect for K2 Plus",
    "[print_preparation][ai_detect][p4]") {
    lv_init_safe();
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);
    printer_state.set_printer_type_sync("Creality K2 Plus");

    // ai_detect is gated by requires_macro=LOAD_AI_RUN. Mark the macro as
    // registered so this K2 Plus test fixture exercises the macro-present path.
    MacroParamCache::instance().clear();
    nlohmann::json config = nlohmann::json::object();
    config["gcode_macro LOAD_AI_RUN"] = {{"gcode", "{action_respond_info('ai run')}"}};
    MacroParamCache::instance().populate_from_configfile(config, {"LOAD_AI_RUN"});

    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);
    const auto ai_line = [&]() {
        return line_containing(
            PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(manager), "LOAD_AI_RUN");
    };

    // The option is sent whether it is on or off; its default is off.
    for (const int answer : {1, 0, -1}) {
        CAPTURE(answer);
        manager.set_option_state_provider(
            [answer](const std::string& id) { return id == "ai_detect" ? answer : -1; });
        CHECK(ai_line() == (answer == 1 ? "LOAD_AI_RUN SWITCH=1" : "LOAD_AI_RUN SWITCH=0"));
    }

    MacroParamCache::instance().clear(); // the printer has no LOAD_AI_RUN
    manager.set_option_state_provider(
        [](const std::string& id) { return id == "ai_detect" ? 1 : -1; });
    CHECK(ai_line().empty());
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: collect_ops_to_disable returns ops user disabled",
                 "[print_preparation][gcode][framework]") {
    // collect_ops_to_disable() resolves user intent through get_option_state()
    // (provider-driven) for the embedded-op skip set.
    lv_init_safe();
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);
    printer_state.set_printer_type_sync("FlashForge Adventurer 5M Pro");

    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);

    // Mock a file scan that contains BED_MESH embedded.
    gcode::ScanResult scan;
    gcode::DetectedOperation op;
    op.type = gcode::OperationType::BED_MESH;
    op.embedding = gcode::OperationEmbedding::DIRECT_COMMAND;
    op.line_number = 5;
    scan.operations.push_back(op);
    manager.set_cached_scan_result(scan, "test.gcode");

    const auto ops = [&] { return PrintPreparationManagerTestAccess::get_ops_to_disable(manager); };
    CHECK(ops().empty()); // bed_mesh defaults to on

    manager.set_option_state_provider(
        [](const std::string& id) { return id == "bed_mesh" ? 0 : -1; });
    CHECK(ops() == std::vector<gcode::OperationType>{gcode::OperationType::BED_MESH});

    manager.set_cached_scan_result(gcode::ScanResult{}, "test.gcode"); // the file has no mesh
    CHECK(ops().empty());
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: K2 bed_mesh runs the mesh macro only when enabled",
                 "[print_preparation][framework][k2_plus]") {
    // The K2's mesh lives in BED_MESH_CALIBRATE_START_PRINT, which START_PRINT
    // never calls. A PREPARE param would not do: the pipeline deliberately
    // never sends it (it is only a visibility sentinel), so the toggle would
    // home and wipe the nozzle and never produce a mesh.
    //
    // The macro has no "off" form, so disabled must emit nothing rather than a
    // zero — hence emit_when_disabled=false. GCODE_FILE keeps the sweep trimmed
    // to the object.
    MacroParamCache::instance().clear();
    nlohmann::json config = nlohmann::json::object();
    config["gcode_macro BED_MESH_CALIBRATE_START_PRINT"] = {{"gcode", "G28"}};
    MacroParamCache::instance().populate_from_configfile(config, {});
    lv_init_safe();
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);
    printer_state.set_printer_type_sync("Creality K2 Plus");

    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);

    SECTION("enabled emits the adaptive mesh macro") {
        manager.set_option_state_provider(
            [](const std::string& id) { return id == "bed_mesh" ? 1 : -1; });
        auto lines =
            PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(manager, "part.gcode");
        bool found = false;
        for (const auto& l : lines) {
            if (l.find("BED_MESH_CALIBRATE_START_PRINT") != std::string::npos) {
                found = true;
                REQUIRE(l.find("GCODE_FILE='part.gcode'") != std::string::npos);
            }
        }
        REQUIRE(found);
    }

    SECTION("disabled emits nothing for bed_mesh") {
        manager.set_option_state_provider(
            [](const std::string& id) { return id == "bed_mesh" ? 0 : -1; });
        auto lines =
            PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(manager, "part.gcode");
        for (const auto& l : lines) {
            REQUIRE(l.find("BED_MESH_CALIBRATE_START_PRINT") == std::string::npos);
        }
    }

    SECTION("a printer without the macro is sent nothing, however the toggle is set") {
        MacroParamCache::instance().clear();
        manager.set_option_state_provider(
            [](const std::string& id) { return id == "bed_mesh" ? 1 : -1; });
        for (const auto& l :
             PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(manager, "part.gcode")) {
            REQUIRE(l.find("BED_MESH_CALIBRATE_START_PRINT") == std::string::npos);
        }
    }

    SECTION("no PREPARE skip param is emitted any more") {
        manager.set_option_state_provider(
            [](const std::string& id) { return id == "bed_mesh" ? 0 : -1; });
        for (const auto& [k, v] : PrintPreparationManagerTestAccess::get_skip_params(manager)) {
            REQUIRE(k != "PREPARE");
        }
    }

    SECTION("job temps come from the file's own START_PRINT call") {
        // The gcode file's START_PRINT line is the source of truth for temps
        // (Moonraker metadata lies on multi-material files). The scanner
        // extracts them into print_start, and the start hands the renderer
        // its own file's call.
        gcode::ScanResult scan;
        scan.print_start.found = true;
        scan.print_start.macro_name = "START_PRINT";
        scan.print_start.raw_line = "START_PRINT EXTRUDER_TEMP=260 BED_TEMP=105";
        scan.print_start.extruder_temp = 260;
        scan.print_start.bed_temp = 105;

        manager.set_option_state_provider(
            [](const std::string& id) { return id == "bed_mesh" ? 1 : -1; });
        auto lines = PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(
            manager, "part.gcode", &scan);
        bool found = false;
        for (const auto& l : lines) {
            if (l.find("BED_MESH_CALIBRATE_START_PRINT") != std::string::npos) {
                found = true;
                REQUIRE(l.find("BED_TEMP=105") != std::string::npos);
                REQUIRE(l.find("EXTRUDER_TEMP=260") != std::string::npos);
            }
        }
        REQUIRE(found);

        // A start that changes the bed for the plate heats to the same value here.
        PrintPreparationManagerTestAccess::set_start_bed(manager, {90.0, 95.0});
        lines = PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(manager, "part.gcode",
                                                                             &scan);
        CHECK(std::any_of(lines.begin(), lines.end(), [](const std::string& l) {
            return l.find("BED_TEMP=90") != std::string::npos;
        }));
    }

    SECTION("the file's own mesh call replaces the pre-start one") {
        // A slicer start sequence that calls BED_MESH_CALIBRATE_START_PRINT
        // meshes on its own; sending the macro ahead of the job meshes twice.
        manager.set_option_state_provider(
            [](const std::string& id) { return id == "bed_mesh" ? 1 : -1; });
        const auto sends_mesh = [&](const std::string& start_gcode) {
            const gcode::ScanResult scan = gcode::GCodeOpsDetector().scan_content(start_gcode);
            for (const auto& l : PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(
                     manager, "part.gcode", &scan)) {
                if (l.find("BED_MESH_CALIBRATE_START_PRINT") != std::string::npos) {
                    return true;
                }
            }
            return false;
        };

        CHECK_FALSE(sends_mesh("G28\n"
                               "BED_MESH_CALIBRATE_START_PRINT EXTRUDER_TEMP=250 BED_TEMP=80\n"
                               "START_PRINT EXTRUDER_TEMP=250 BED_TEMP=80\n"
                               "G1 X10 Y10 E5\n"));
        CHECK_FALSE(sends_mesh("  bed_mesh_calibrate_start_print\n"
                               "G1 X10 Y10 E5\n"));
        // Other mesh lines ahead of the call do not hide it.
        CHECK_FALSE(sends_mesh("BED_MESH_CLEAR\n"
                               "BED_MESH_CALIBRATE_START_PRINT EXTRUDER_TEMP=250 BED_TEMP=80\n"
                               "G1 X10 Y10 E5\n"));
        CHECK_FALSE(sends_mesh("BED_MESH_PROFILE LOAD=default\n"
                               "G28\n"
                               "BED_MESH_CALIBRATE_START_PRINT\n"
                               "G1 X10 Y10 E5\n"));

        // Lines that use a stored mesh or only ask for one do not mesh.
        CHECK(sends_mesh("BED_MESH_PROFILE LOAD=default\n"
                         "START_PRINT EXTRUDER_TEMP=250 BED_TEMP=80\n"
                         "G1 X10 Y10 E5\n"));
        CHECK(sends_mesh("BED_MESH_CLEAR\n"
                         "G1 X10 Y10 E5\n"));
        CHECK(sends_mesh("START_PRINT EXTRUDER_TEMP=250 BED_TEMP=80 FORCE_LEVELING=true\n"
                         "G1 X10 Y10 E5\n"));
        CHECK(sends_mesh("G28\n"
                         "G1 X10 Y10 E5\n"));
    }

    SECTION("temps render 0 when the start has no START_PRINT call of its own") {
        // The shown file's scan is not the started file's.
        gcode::ScanResult scan;
        scan.print_start.found = true;
        scan.print_start.bed_temp = 105;
        scan.print_start.extruder_temp = 260;
        manager.set_cached_scan_result(scan, "part.gcode");

        manager.set_option_state_provider(
            [](const std::string& id) { return id == "bed_mesh" ? 1 : -1; });
        auto lines =
            PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(manager, "part.gcode");
        for (const auto& l : lines) {
            if (l.find("BED_MESH_CALIBRATE_START_PRINT") != std::string::npos) {
                // 0 lets the firmware macro keep its own default (>= 50 guard)
                REQUIRE(l.find("BED_TEMP=0") != std::string::npos);
                REQUIRE(l.find("EXTRUDER_TEMP=0") != std::string::npos);
            }
        }
    }
}

// disabling_option_requires_plugin — pre-print toggle plugin-gating predicate
//
// A pre-print toggle is hidden (via the renderer's visibility subject) when
// DISABLING it does nothing without the HelixPrint plugin. It still does
// something when it is a PreStartGcode option (its line is emitted either way)
// or a MacroParam whose skip rides a pre-start block (setup_gcode, or any
// PreStartGcode line). Otherwise it is hidden when:
//
//   (b) it is a MacroParam whose skip must be rewritten into START_PRINT, OR
//   (a) a file-embeddable op (bed_mesh/qgl/z_tilt/nozzle_clean) is embedded in
//       the sliced file: every start path drops that strip without the plugin.
//
// The K2 Plus PREPARE case (MacroParam bed_mesh + setup_gcode) MUST stay
// visible: its native START_PRINT/PRINT_PREPARED handles the skip without the
// plugin.

namespace {

PrePrintOption make_macro_param_opt(const std::string& id) {
    PrePrintOption o;
    o.id = id;
    o.category = PrePrintCategory::Mechanical;
    o.default_enabled = true;
    o.strategy_kind = PrePrintStrategyKind::MacroParam;
    o.strategy = PrePrintStrategyMacroParam{"SKIP_" + id, "0", "1", "0"};
    return o;
}

PrePrintOption make_pre_start_gcode_opt(const std::string& id) {
    PrePrintOption o;
    o.id = id;
    o.category = PrePrintCategory::Monitoring;
    o.default_enabled = true;
    o.strategy_kind = PrePrintStrategyKind::PreStartGcode;
    // Empty requires_macro -> never gated by MacroParamCache, so it always
    // emits a line (making the printer "have a pre-start mechanism").
    o.strategy = PrePrintStrategyPreStartGcode{"AI_RUN SWITCH={value}"};
    return o;
}

PrePrintOption make_runtime_command_opt(const std::string& id) {
    PrePrintOption o;
    o.id = id;
    o.category = PrePrintCategory::Monitoring;
    o.default_enabled = true;
    o.strategy_kind = PrePrintStrategyKind::RuntimeCommand;
    o.strategy = PrePrintStrategyRuntimeCommand{id + ":on", id + ":off"};
    return o;
}

gcode::ScanResult scan_with_embedded_op(gcode::OperationType type) {
    gcode::ScanResult scan;
    gcode::DetectedOperation op;
    op.type = type;
    op.embedding = gcode::OperationEmbedding::DIRECT_COMMAND;
    op.line_number = 5;
    scan.operations.push_back(op);
    return scan;
}

// Fresh singleton PrinterState with the given option set injected (bypasses the
// printer DB) and a manager wired to it.
struct GateFixture {
    PrinterState& ps = get_printer_state();
    PrintPreparationManager manager;

    explicit GateFixture(PrePrintOptionSet set) {
        lv_init_safe();
        PrinterStateTestAccess::reset(ps);
        ps.init_subjects(false);
        PrinterStateTestAccess::set_option_set(ps, std::move(set));
        manager.set_dependencies(nullptr, &ps);
    }

    bool requires_plugin(const std::string& id) {
        const PrePrintOption* opt = ps.profile_state().pre_print_option_set().find(id);
        REQUIRE(opt != nullptr);
        return manager.disabling_option_requires_plugin(*opt);
    }
};

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "disabling_option_requires_plugin: only where nothing but the plugin honors it",
                 "[print_preparation][preprint][plugin_gate]") {
    enum class Kind { MacroParam, PreStart, Runtime };
    const struct {
        const char* name;
        Kind kind;
        const char* id;
        const char* setup_gcode;
        bool pre_start_sibling;
        bool file_embeds_mesh;
        bool needs_plugin;
    } rows[] = {
        // The K2 Plus macro honors the skip itself, whatever the file embeds.
        {"K2 PREPARE", Kind::MacroParam, "bed_mesh", "PRINT_PREPARED", false, false, false},
        {"K2 PREPARE, mesh in file", Kind::MacroParam, "bed_mesh", "PRINT_PREPARED", false, true,
         false},
        // Nothing but a rewrite of the file's START_PRINT call passes the param.
        {"Voron", Kind::MacroParam, "bed_mesh", "", false, false, true},
        {"Voron, mesh in file", Kind::MacroParam, "bed_mesh", "", false, true, true},
        {"embedded mesh alone", Kind::Runtime, "bed_mesh", "", false, true, true},
        {"nothing embedded", Kind::Runtime, "bed_mesh", "", false, false, false},
        // A sibling's pre-start line takes the start past the param check, but not past the
        // strip of the file's own mesh.
        {"sibling drops the param", Kind::MacroParam, "bed_mesh", "", true, false, false},
        {"sibling, mesh in file", Kind::Runtime, "bed_mesh", "", true, true, true},
        {"pre-start option", Kind::PreStart, "ai_detect", "PRINT_PREPARED", false, false, false},
        {"runtime command", Kind::Runtime, "timelapse", "", false, false, false},
        // Snapmaker U1: the option writes a firmware preference, which needs no rewrite.
        {"preference, mesh in file", Kind::PreStart, "bed_mesh", "", false, true, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrePrintOptionSet set;
        set.macro_name = "START_PRINT";
        set.setup_gcode = row.setup_gcode;
        set.options.push_back(row.kind == Kind::MacroParam ? make_macro_param_opt(row.id)
                              : row.kind == Kind::PreStart ? make_pre_start_gcode_opt(row.id)
                                                           : make_runtime_command_opt(row.id));
        if (row.pre_start_sibling) {
            set.options.push_back(make_pre_start_gcode_opt("ai_detect"));
        }
        GateFixture fx(std::move(set));
        if (row.file_embeds_mesh) {
            fx.manager.set_cached_scan_result(scan_with_embedded_op(gcode::OperationType::BED_MESH),
                                              "f.gcode");
        }
        CHECK(fx.requires_plugin(row.id) == row.needs_plugin);
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "disabling_option_requires_plugin: a firmware-held option never needs it",
                 "[print_preparation][preprint][plugin_gate][firmware_seeded]") {
    // RuntimeCommand isolates the file-embedded term (see the case above).
    PrePrintOptionSet set;
    set.macro_name = "START_PRINT";
    set.options.push_back(make_runtime_command_opt("bed_mesh"));
    GateFixture fx(std::move(set));
    fx.manager.set_cached_scan_result(scan_with_embedded_op(gcode::OperationType::BED_MESH),
                                      "f.gcode");
    PrinterStateTestAccess::merge_firmware_option_defaults(fx.ps, {{"bed_mesh", true}});
    helix::ui::UpdateQueue::instance().drain();
    fx.manager.set_option_state_provider([](const std::string&) { return 0; });

    REQUIRE(PrintPreparationManagerTestAccess::get_ops_to_disable(fx.manager).empty());
    REQUIRE(fx.requires_plugin("bed_mesh") == false);
}

// An option whose value a self-storing firmware holds strips no embedded op,
// however it came to be off: that firmware skips the file's own command when
// its setting is off.

TEST_CASE_METHOD(HelixTestFixture, "collect_ops_to_disable: a firmware-held option strips nothing",
                 "[print_preparation][preprint][firmware_seeded]") {
    PrePrintOptionSet set;
    set.macro_name = "START_PRINT";
    set.options.push_back(make_pre_start_gcode_opt("bed_mesh"));
    GateFixture fx(std::move(set));
    fx.manager.set_cached_scan_result(scan_with_embedded_op(gcode::OperationType::BED_MESH),
                                      "u1.gcode");

    auto ops = [&]() { return PrintPreparationManagerTestAccess::get_ops_to_disable(fx.manager); };
    auto seed_firmware = [&](bool enabled) {
        PrinterStateTestAccess::merge_firmware_option_defaults(fx.ps, {{"bed_mesh", enabled}});
        helix::ui::UpdateQueue::instance().drain();
    };

    SECTION("firmware stores it off and the user left it alone") {
        seed_firmware(false);
        REQUIRE(fx.manager.get_option_state("bed_mesh") == PrePrintOptionState::DISABLED);
        REQUIRE(ops().empty());
    }

    SECTION("same, with the dialog's row reporting the seeded state") {
        seed_firmware(false);
        fx.manager.set_option_state_provider([](const std::string&) { return 0; });
        REQUIRE(ops().empty());
    }

    SECTION("firmware stores it on and the user turned it off") {
        seed_firmware(true);
        fx.manager.set_option_state_provider([](const std::string&) { return 0; });
        REQUIRE(fx.manager.get_option_state("bed_mesh") == PrePrintOptionState::DISABLED);
        REQUIRE(ops().empty());
        // Nothing to drop, so the start path has no plugin warning to give.
        REQUIRE(fx.manager.describe_dropped_modifications(ops()).empty());
    }

    SECTION("a printer with no persisted-prefs provider strips the embedded op") {
        // No firmware defaults were merged: a database default off is a user
        // choice, and it strips the embedded op.
        PrePrintOptionSet db;
        db.macro_name = "START_PRINT";
        db.options.push_back(make_pre_start_gcode_opt("bed_mesh"));
        db.options.back().default_enabled = false;
        PrinterStateTestAccess::set_option_set(fx.ps, std::move(db));
        REQUIRE(ops() == std::vector<gcode::OperationType>{gcode::OperationType::BED_MESH});
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "collect_ops_to_disable: a printer switched to keeps none of the last one's "
                 "stored settings",
                 "[print_preparation][preprint][firmware_seeded]") {
    GateFixture fx(PrePrintOptionSet{});
    auto hardware = [](const std::vector<std::string>& names) {
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json(names));
        return hw;
    };

    // A U1 whose firmware stores bed_mesh off.
    fx.ps.set_printer_type_sync("Snapmaker U1");
    fx.ps.set_hardware(hardware({"print_task_config", "bed_mesh"}));
    PrinterStateTestAccess::merge_firmware_option_defaults(fx.ps, {{"bed_mesh", false}});
    helix::ui::UpdateQueue::instance().drain();

    // Switch to a printer that stores nothing, type first as a rediscovery does.
    fx.ps.set_printer_type_sync("FlashForge Adventurer 5M");
    fx.ps.set_hardware(hardware({"bed_mesh"}));
    helix::ui::UpdateQueue::instance().drain();

    const PrePrintOption* opt = fx.ps.profile_state().pre_print_option_set().find("bed_mesh");
    REQUIRE(opt != nullptr);
    CHECK_FALSE(opt->default_from_firmware);
    CHECK(opt->default_enabled);

    fx.manager.set_option_state_provider(
        [](const std::string& id) { return id == "bed_mesh" ? 0 : -1; });
    fx.manager.set_cached_scan_result(scan_with_embedded_op(gcode::OperationType::BED_MESH),
                                      "ad5m.gcode");
    REQUIRE(PrintPreparationManagerTestAccess::get_ops_to_disable(fx.manager) ==
            std::vector<gcode::OperationType>{gcode::OperationType::BED_MESH});
}

TEST_CASE_METHOD(HelixTestFixture,
                 "collect_ops_to_disable: a stored setting read off the previous printer does "
                 "not land on the next",
                 "[print_preparation][preprint][firmware_seeded]") {
    GateFixture fx(PrePrintOptionSet{});
    auto hardware = [](const std::vector<std::string>& names) {
        PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json(names));
        return hw;
    };

    fx.ps.set_printer_type_sync("Snapmaker U1");
    fx.ps.set_hardware(hardware({"print_task_config", "bed_mesh"}));
    helix::ui::UpdateQueue::instance().drain();

    // The U1's last frame is read, and its merge is still queued when the
    // switch to a printer that stores nothing replaces the hardware.
    PrinterStateTestAccess::merge_firmware_option_defaults(fx.ps, {{"bed_mesh", false}});
    fx.ps.set_printer_type_sync("FlashForge Adventurer 5M");
    fx.ps.set_hardware(hardware({"bed_mesh"}));
    helix::ui::UpdateQueue::instance().drain();

    const PrePrintOption* opt = fx.ps.profile_state().pre_print_option_set().find("bed_mesh");
    REQUIRE(opt != nullptr);
    CHECK_FALSE(opt->default_from_firmware);
    CHECK(opt->default_enabled);
}

// A start that dies inside the manager must retire the preparing job: nothing else can, and a
// leaked job keeps `print_in_progress` and job_holds_machine set until the watchdog.
TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: a start that dies inside the manager retires the "
                 "preparing job",
                 "[print_preparation][lifecycle][preparing]") {
    // modify_and_print()'s two synchronous exits: no API, and no cached scan.
    const bool has_api = GENERATE(false, true);
    CAPTURE(has_api);
    MockPrinter printer;
    auto& state = printer.state;
    PrintPreparationManager manager;
    manager.set_dependencies(has_api ? &printer.api : nullptr, &state);

    state.print_state().begin_preparing(helix::PrintJobRef{"doomed.gcode", "gcodes", ""});
    REQUIRE(state.print_state().has_preparing_job());

    std::optional<bool> completed;
    PrintPreparationManagerTestAccess::modify_and_print(
        manager, "doomed.gcode", nullptr,
        [&completed](bool success, const std::string&) { completed = success; });

    REQUIRE_FALSE(state.print_state().has_preparing_job());
    CHECK(lv_subject_get_int(state.print_state().get_print_in_progress_subject()) == 0);
    CHECK(lv_subject_get_int(state.print_state().get_job_holds_machine_subject()) == 0);
    CHECK(state.print_state().last_preparing_exit() == helix::PreparingExit::Failed);
    REQUIRE(completed.has_value()); // the caller waiting on the start learns it ended
    CHECK_FALSE(*completed);
}

// modify_and_print_with_remap(): download -> rewrite -> upload -> plugin start
//
// Every hop is asynchronous through the UpdateQueue, and each deferred stage
// enqueues the next one, so a single drain() only advances the chain by one
// step. The helpers below drive it to quiescence and read back what the mocks
// were asked to do.

namespace {

/// Run queued callbacks until nothing new is enqueued. Each drain() swaps out
/// one batch, and these stages enqueue their successor from inside a batch.
void drain_until_quiet() {
    UpdateQueue::instance().drain_until_empty(16);
}

/// Number of lines equal to @p want once any trailing CR is stripped.
size_t count_exact_lines(const std::string& content, const std::string& want) {
    size_t n = 0;
    std::istringstream in(content);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line == want) {
            ++n;
        }
    }
    return n;
}

std::string read_whole_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

/// The four-colour U1 fixture the file-transfer mock resolves by basename.
constexpr const char* kRemapFixture = "u1_4color_ring.gcode";

/// A mock printer with a job to arm, and the error toasts it raised.
struct RemapFixture : public HelixTestFixture {
    std::vector<std::string> errors;
    std::optional<bool> completed;
    MockPrinter mock_printer;
    helix::PrinterState& state = mock_printer.state;
    MoonrakerAPIMock& api = mock_printer.api;
    PrintPreparationManager manager;

    RemapFixture() {
        lv_init_safe();
        // A started remap stamps the original's name on the global state.
        PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        helix::ui::set_test_notification_error_hook(
            [this](const std::string& msg) { errors.push_back(msg); });
    }
    ~RemapFixture() override {
        helix::ui::set_test_notification_error_hook(nullptr);
    }

    void arm(const std::string& file = kRemapFixture) {
        manager.set_dependencies(&api, &state);
        state.print_state().begin_preparing(PrintJobRef{file, "gcodes", ""});
    }
    void offer_server_edits(bool enabled = true) {
        state.set_helix_plugin_installed(true);
        PluginFeatureEntry entry;
        entry.version = gcode::kServerEditsMinVersion;
        entry.available = true;
        entry.enabled = enabled;
        state.plugin_status_state().set_features({{gcode::kServerEditsFeature, entry}});
        drain_until_quiet();
    }
    helix::ui::PrintCompletionCallback on_done() {
        return [this](bool ok, const std::string&) { completed = ok; };
    }
    size_t starts_sent() {
        return api.job_mock().started_prints().size() + api.job_mock().modified_prints().size();
    }
};

} // namespace

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a remap uploads the rewritten bytes and starts the "
                 "print under the original name",
                 "[print_preparation][remap]") {
    PrintPreparationManager manager;
    // An earlier start, refused before it sent anything, leaves its parameters.
    manager.start_print(kRemapFixture, "", nullptr, nullptr, {}, {{"plateindex", "3"}});
    manager.set_dependencies(&api, &state);
    state.print_state().begin_preparing(PrintJobRef{kRemapFixture, "gcodes", ""});

    const std::string original =
        read_whole_file("assets/test_gcodes/" + std::string(kRemapFixture));
    REQUIRE_FALSE(original.empty());
    REQUIRE(count_exact_lines(original, "T1") == 11);
    REQUIRE(count_exact_lines(original, "T2") == 5);

    manager.modify_and_print_with_remap(kRemapFixture, {{1, 2}}, nullptr);
    drain_until_quiet();

    // The rewritten bytes are what left the machine, not the original.
    const auto& uploads = api.transfers_mock().path_uploads();
    REQUIRE(uploads.size() == 1);
    REQUIRE(uploads[0].root == "gcodes");
    CHECK(uploads[0].content != original);
    CHECK(count_exact_lines(uploads[0].content, "T1") == 0);
    CHECK(count_exact_lines(uploads[0].content, "T2") == 16);

    // The staged path is the one shape the consumer helpers recognise, and it
    // still resolves back to the user's filename.
    CHECK(gcode::is_uploaded_rewrite_path(uploads[0].dest_path));
    CHECK(gcode::resolve_gcode_filename(uploads[0].dest_path) == kRemapFixture);

    // History is keyed on the ORIGINAL name; the temp copy is only what runs.
    const auto& starts = api.job_mock().modified_prints();
    REQUIRE(starts.size() == 1);
    CHECK(starts[0].original_filename == kRemapFixture);
    CHECK(starts[0].temp_file_path == uploads[0].dest_path);
    CHECK(starts[0].modifications == std::vector<std::string>{"remap_T1_to_T2"});
    CHECK(starts[0].extra_params.count("plateindex") == 0);

    // Neither local copy outlives the flow.
    const auto& downloads = api.transfers_mock().download_destinations();
    REQUIRE(downloads.size() == 1);
    CHECK_FALSE(std::filesystem::exists(downloads[0]));
    CHECK_FALSE(std::filesystem::exists(uploads[0].local_path));
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a remap cancelled during the transfer never starts",
                 "[print_preparation][remap][preparing_cancel]") {
    arm();

    // T1 -> T2 rewrites and uploads a copy; T5 is not in the file, so the
    // original starts unchanged.
    const bool rewritten = GENERATE(true, false);
    CAPTURE(rewritten);
    const std::map<int, int> remap =
        rewritten ? std::map<int, int>{{1, 2}} : std::map<int, int>{{5, 6}};
    const bool withdraw = GENERATE(true, false);
    CAPTURE(withdraw);

    manager.modify_and_print_with_remap(kRemapFixture, remap, nullptr, on_done());
    if (withdraw) {
        // Stop while the copy is still on its way.
        state.print_state().retire_preparing(helix::PreparingExit::Cancelled);
    }
    drain_until_quiet();

    CHECK(starts_sent() == (withdraw ? 0u : 1u));
    if (withdraw) {
        REQUIRE(completed.has_value());
        CHECK_FALSE(*completed);
        if (rewritten) {
            // The uploaded copy goes with the start it was made for.
            const auto& uploads = api.transfers_mock().path_uploads();
            REQUIRE(uploads.size() == 1);
            const auto& deleted = api.files_mock().deleted_files();
            CHECK(std::find(deleted.begin(), deleted.end(), "gcodes/" + uploads[0].dest_path) !=
                  deleted.end());
        }
    } else {
        CHECK(state.print_state().preparing_start() == helix::PreparingStart::Accepted);
    }
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a plugin fallback for a cancelled job never starts",
                 "[print_preparation][remap][plugin_server_edits][preparing_cancel]") {
    // The fallback rewrites on the screen, minutes after the job was armed. It
    // must stay bound to that job rather than adopt "no job" and print.

    offer_server_edits();
    api.job_mock().mock_edited_print_error(MoonrakerError::from_json_rpc(
        {{"code", 503}, {"message", "Feature unavailable"}}, "server.helix.print_edited"));

    arm();
    manager.set_cached_file_size(123456);
    manager.modify_and_print_with_remap(kRemapFixture, {{1, 2}}, nullptr, on_done());
    REQUIRE(api.job_mock().edited_prints().size() == 1);
    CHECK(state.print_state().preparing_start() == helix::PreparingStart::InFlight);
    const bool withdraw = GENERATE(true, false);
    CAPTURE(withdraw);
    if (!withdraw) {
        // The fallback runs first: the plugin refused, so nothing reached the
        // printer and Stop must not cancel there while the copy is rewritten.
        UpdateQueue::instance().drain();
        CHECK(state.print_state().preparing_start() == helix::PreparingStart::None);
        drain_until_quiet();
        CHECK(starts_sent() == 1);
        return;
    }
    // Stop while the plugin's refusal is on its way back.
    state.print_state().retire_preparing(helix::PreparingExit::Cancelled);
    drain_until_quiet();

    CHECK(api.transfers_mock().download_destinations().empty());
    CHECK(api.job_mock().started_prints().empty());
    CHECK(api.job_mock().modified_prints().empty());
    REQUIRE(completed.has_value());
    CHECK_FALSE(*completed);
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a staged start that loses its answer stays preparing",
                 "[print_preparation][remap][preparing_cancel][1898]") {
    // A timeout means Klipper is busy running the start: the job stays
    // preparing, Stop or no Stop, and the copy it is printing is not deleted.

    // The plugin's print_edited path, or the upload path's print_modified.
    const bool edited = GENERATE(true, false);
    CAPTURE(edited);
    const MoonrakerError lost = MoonrakerError::timeout("server.helix.print", 600000);
    if (edited) {
        offer_server_edits();
        api.job_mock().mock_edited_print_error(lost);
    } else {
        api.job_mock().mock_modified_print_error(lost);
    }

    const bool stop_waiting = GENERATE(true, false);
    CAPTURE(stop_waiting);

    arm();
    if (stop_waiting) {
        state.print_state().note_preparing_cancel_requested();
    }
    manager.set_cached_file_size(123456);
    manager.modify_and_print_with_remap(kRemapFixture, {{1, 2}}, nullptr, on_done());
    drain_until_quiet();

    REQUIRE(api.job_mock().edited_prints().size() + api.job_mock().modified_prints().size() == 1);
    CHECK(state.print_state().has_preparing_job());
    CHECK(state.print_state().preparing_start() == helix::PreparingStart::Unanswered);
    CHECK_FALSE(completed.has_value());
    CHECK(api.files_mock().deleted_files().empty());
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a remap on a transport without local copies is refused",
                 "[print_preparation][remap]") {
    api.transfers_mock().mock_no_local_copies();

    arm();

    manager.modify_and_print_with_remap(kRemapFixture, {{1, 2}}, nullptr);
    drain_until_quiet();

    // Printing the original would run the job on the tools the user remapped
    // away from: nothing is downloaded and nothing starts.
    CHECK(api.transfers_mock().download_destinations().empty());
    CHECK(api.job_mock().started_prints().empty());
    CHECK(api.job_mock().modified_prints().empty());
    CHECK_FALSE(state.print_state().has_preparing_job());
    CHECK(state.print_state().last_preparing_exit() == helix::PreparingExit::Failed);
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a remap travels to the plugin as an edit list when "
                 "server_edits is ready",
                 "[print_preparation][remap][plugin_server_edits]") {
    const bool enabled = GENERATE(true, false);
    CAPTURE(enabled);
    offer_server_edits(enabled);
    arm();

    manager.set_cached_file_size(123456);
    manager.modify_and_print_with_remap(kRemapFixture, {{1, 2}}, nullptr);
    drain_until_quiet();

    const auto& edited = api.job_mock().edited_prints();
    if (enabled) {
        // Nothing crosses the wire but the edit list.
        CHECK(api.transfers_mock().download_destinations().empty());
        CHECK(api.transfers_mock().path_uploads().empty());
        CHECK(api.job_mock().modified_prints().empty());
        REQUIRE(edited.size() == 1);
        CHECK(edited[0].original_filename == kRemapFixture);
        CHECK(gcode::is_uploaded_rewrite_path(edited[0].temp_file_path));
        CHECK(gcode::resolve_gcode_filename(edited[0].temp_file_path) == kRemapFixture);
        CHECK(edited[0].edits == *gcode::to_server_edits(gcode::EditList{{}, {{1, 2}}}));
        CHECK(edited[0].modifications == std::vector<std::string>{"remap_T1_to_T2"});
        CHECK(edited[0].file_size == 123456);
    } else {
        // Switched off, the screen rewrites the file as it always has.
        CHECK(edited.empty());
        CHECK(api.transfers_mock().path_uploads().size() == 1);
        CHECK(api.job_mock().modified_prints().size() == 1);
    }
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a failed print_edited falls back only when the "
                 "plugin cannot do the edit",
                 "[print_preparation][remap][plugin_server_edits]") {
    offer_server_edits();

    auto rpc = [](int code, const char* message) {
        return MoonrakerError::from_json_rpc({{"code", code}, {"message", message}},
                                             "server.helix.print_edited");
    };
    MoonrakerError lost;
    lost.type = MoonrakerErrorType::CONNECTION_LOST;

    struct Case {
        const char* what;
        MoonrakerError error;
        bool falls_back;
        const char* message; // how the error toast starts; nullptr: not judged
    };
    const Case cases[] = {
        {"timeout", MoonrakerError::timeout("server.helix.print_edited", 1000), false, nullptr},
        {"connection lost", lost, false, nullptr},
        {"file changed", rpc(409, "Refusing to edit: line 3 is not the line the scan found"), false,
         "Failed to start print: "},
        {"no room on the printer", rpc(storage::kNoSpaceRpcCode, "Refused"), false,
         storage::kNoUploadSpaceMessage},
        {"method not found", rpc(-32601, "Method not found"), true, nullptr},
        {"edit kind the plugin lacks", rpc(400, "Invalid edit list: edit 0: unknown action"), true,
         nullptr},
    };
    for (const auto& c : cases) {
        CAPTURE(c.what);
        errors.clear();
        api.job_mock().mock_edited_print_error(c.error);
        const size_t edited_before = api.job_mock().edited_prints().size();
        const size_t downloads_before = api.transfers_mock().download_destinations().size();
        const size_t modified_before = api.job_mock().modified_prints().size();
        const size_t deletes_before = api.files_mock().deleted_files().size();

        completed.reset();
        arm();
        manager.modify_and_print_with_remap(kRemapFixture, {{1, 2}}, nullptr, on_done());
        drain_until_quiet();

        CHECK(api.job_mock().edited_prints().size() == edited_before + 1);
        if (c.message != nullptr) {
            REQUIRE(errors.size() == 1);
            CHECK(errors[0].rfind(c.message, 0) == 0);
        }
        // The plugin removes its own copy; nothing here deletes a file it may be printing.
        CHECK(api.files_mock().deleted_files().size() == deletes_before);
        if (c.falls_back) {
            CHECK(api.transfers_mock().download_destinations().size() == downloads_before + 1);
            CHECK(api.job_mock().modified_prints().size() == modified_before + 1);
        } else {
            // No second start: after a timeout the plugin may still start this one.
            CHECK(api.transfers_mock().download_destinations().size() == downloads_before);
            CHECK(api.job_mock().modified_prints().size() == modified_before);
            CHECK(api.job_mock().started_prints().empty());
            // A timeout leaves the job for the printer to settle; a dropped
            // connection with no Stop waiting, like a refusal, fails it.
            const bool lost_answer = c.error.command_may_still_run();
            CHECK(state.print_state().has_preparing_job() == lost_answer);
            CHECK(completed.has_value() == !lost_answer);
            if (completed) {
                CHECK_FALSE(*completed);
            }
        }
        state.print_state().retire_preparing(helix::PreparingExit::Failed);
    }
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a start that cannot carry its bed change starts nothing",
                 "[print_preparation][build_plate][plugin_server_edits]") {
    helix::build_plate::BedChange bed;
    bed.temps = {60.0, 60.0};
    bed.edits = {{128, "M140 S55", 55.0, 60.0}};

    struct Case {
        const char* what;
        bool offered;                        // the plugin edits files
        std::optional<MoonrakerError> error; // what print_edited answers
        size_t edits_sent;
    };
    const auto rpc = [](int code, const char* message) {
        return MoonrakerError::from_json_rpc({{"code", code}, {"message", message}},
                                             "server.helix.print_edited");
    };
    const Case cases[] = {
        {"accepted", true, std::nullopt, 1},
        {"the file changed", true, rpc(409, "Refusing to edit: line 128 is not"), 1},
        {"method not found", true, rpc(-32601, "Method not found"), 1},
        {"switched off as it was sent", true, rpc(503, "Feature unavailable"), 1},
        {"switched off before", false, std::nullopt, 0},
    };
    size_t sent = 0;
    for (const auto& c : cases) {
        CAPTURE(c.what);
        completed.reset();
        offer_server_edits(c.offered);
        api.job_mock().mock_edited_print_error(c.error);
        arm();
        manager.start_print(kRemapFixture, "", nullptr, on_done(), {}, {}, bed);
        drain_until_quiet();

        const auto& edited = api.job_mock().edited_prints();
        sent += c.edits_sent;
        REQUIRE(edited.size() == sent);
        if (c.edits_sent > 0) {
            CHECK(edited.back().edits[0]["line_number"] == 128);
            CHECK(edited.back().edits[0]["args"]["gcode"] == "M140 S60");
        }
        // Neither the file as sliced nor a copy the screen rewrote.
        CHECK(starts_sent() == 0);
        CHECK(api.transfers_mock().download_destinations().empty());
        if (c.error || !c.offered) {
            CHECK_FALSE(state.print_state().has_preparing_job());
            REQUIRE(completed);
            CHECK_FALSE(*completed);
        }
        state.print_state().retire_preparing(helix::PreparingExit::Failed);
    }
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a printer that cannot print from a dot-directory "
                 "gets its copies staged in the visible directory",
                 "[print_preparation][remap][staging]") {
    // The printer reports only the staged name; after a restart it is all there is to recover
    // the original, folder included, from.
    const std::string original = std::string("parts/") + kRemapFixture;
    arm(original);

    const bool forgex = GENERATE(true, false);
    const std::string route = GENERATE(std::string("remap"), std::string("modify"));
    CAPTURE(forgex, route);
    REQUIRE(state.profile_state().set_printer_type(
        forgex ? "FlashForge Adventurer 5M (ForgeX)" : "FlashForge Adventurer 5M", true, false));
    const std::string root = forgex ? "helix_staging/modified_" : ".helix_temp/modified_";
    if (route == "remap") {
        manager.modify_and_print_with_remap(original, {{1, 2}}, nullptr);
    } else {
        manager.set_cached_scan_result(gcode::ScanResult{}, original);
        PrintPreparationManagerTestAccess::modify_and_print(manager, original);
    }
    drain_until_quiet();

    const auto& uploads = api.transfers_mock().path_uploads();
    REQUIRE(uploads.size() == 1);
    CHECK(uploads[0].dest_path.rfind(root, 0) == 0);
    CHECK(gcode::resolve_gcode_filename(uploads[0].dest_path) == original);
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a remap that changes nothing prints the original",
                 "[print_preparation][remap]") {
    arm();

    // The fixture uses T0-T3, so remapping T7 rewrites no line at all.
    manager.modify_and_print_with_remap(kRemapFixture, {{7, 8}}, nullptr);
    drain_until_quiet();

    CHECK(api.transfers_mock().path_uploads().empty());
    CHECK(api.job_mock().modified_prints().empty());
    REQUIRE(api.job_mock().started_prints().size() == 1);
    CHECK(api.job_mock().started_prints()[0] == kRemapFixture);

    // Both local copies are gone even though neither was uploaded.
    const auto& downloads = api.transfers_mock().download_destinations();
    REQUIRE(downloads.size() == 1);
    CHECK_FALSE(std::filesystem::exists(downloads[0]));
}

// BusyOverlay is process-wide, so the transfer error that hides it is bound to
// no object: it must still run when the manager that showed it is gone.
TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: a failed download hides the busy overlay after the "
                 "manager is destroyed",
                 "[print_preparation][remap][lifetime]") {
    {
        PrintPreparationManager manager;
        manager.set_dependencies(&api, &state);
        state.print_state().begin_preparing(PrintJobRef{"no_such_file.gcode", "gcodes", ""});
        manager.modify_and_print_with_remap("no_such_file.gcode", {{1, 2}}, nullptr);
        REQUIRE(BusyOverlay::is_pending());
    }

    drain_until_quiet();
    CHECK_FALSE(BusyOverlay::is_pending());
    CHECK_FALSE(BusyOverlay::is_visible());
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: the remap download lands where the sweeper reaps it",
                 "[print_preparation][remap]") {
    // A crash between the download and its delete leaves a full copy of the job
    // behind. GCodeFileModifier::cleanup_temp_files() is the only sweeper, and
    // it matches on the mod_ prefix inside the gcode_mod cache, so the download
    // has to be named into that shape or nothing ever collects it.

    arm();

    manager.modify_and_print_with_remap(kRemapFixture, {{1, 2}}, nullptr);
    drain_until_quiet();

    const auto& downloads = api.transfers_mock().download_destinations();
    REQUIRE(downloads.size() == 1);

    // Model the leak: put a file back at the download's path and age it past
    // the sweeper's cutoff, so only this file is eligible and a concurrently
    // running shard's fresh temp files are not.
    {
        std::ofstream leaked(downloads[0], std::ios::binary);
        leaked << "G28\n";
    }
    REQUIRE(std::filesystem::exists(downloads[0]));
    std::filesystem::last_write_time(downloads[0], std::filesystem::file_time_type::clock::now() -
                                                       std::chrono::hours(2));

    gcode::GCodeFileModifier::cleanup_temp_files(3600);

    CHECK_FALSE(std::filesystem::exists(downloads[0]));
}

TEST_CASE_METHOD(RemapFixture,
                 "PrintPreparationManager: every remap failure retires the preparing job",
                 "[print_preparation][remap][preparing]") {
    enum class Fault { NoApi, Download, Upload, Refused, DiskFull, RefusedForSpace };
    struct Row {
        const char* name;
        Fault fault;
        size_t uploads;
        size_t modified;
        bool space_message;
    };
    const Row row = GENERATE(Row{"no API", Fault::NoApi, 0, 0, false},
                             Row{"download fails", Fault::Download, 0, 0, false},
                             Row{"upload fails", Fault::Upload, 1, 0, false},
                             Row{"plugin refuses", Fault::Refused, 1, 1, false},
                             Row{"no room for the copy", Fault::DiskFull, 0, 0, true},
                             Row{"refused for space", Fault::RefusedForSpace, 1, 1, true});
    INFO(row.name);
    // Nothing under assets/test_gcodes/ resolves the missing file, so the mock errors.
    const std::string file = row.fault == Fault::Download ? "no_such_file.gcode" : kRemapFixture;
    if (row.fault == Fault::Upload) {
        api.transfers_mock().mock_fail_path_uploads();
    } else if (row.fault == Fault::Refused) {
        api.job_mock().mock_fail_modified_prints();
    } else if (row.fault == Fault::DiskFull) {
        MoonrakerClientMockTestAccess::report_full_disk(mock_printer.client);
    } else if (row.fault == Fault::RefusedForSpace) {
        api.job_mock().mock_modified_print_error(MoonrakerError::from_json_rpc(
            {{"code", storage::kNoSpaceRpcCode}, {"message", "Not enough free space"}},
            "server.helix.print_modified"));
    }
    arm(file);
    if (row.fault == Fault::NoApi) {
        manager.set_dependencies(nullptr, &state);
    }
    REQUIRE(state.print_state().has_preparing_job());

    int answers = 0;
    bool answered_success = true;
    manager.modify_and_print_with_remap(file, {{1, 2}}, nullptr,
                                        [&](bool success, const std::string&) {
                                            ++answers;
                                            answered_success = success;
                                        });
    drain_until_quiet();

    REQUIRE_FALSE(state.print_state().has_preparing_job());
    CHECK(lv_subject_get_int(state.print_state().get_print_in_progress_subject()) == 0);
    CHECK(state.print_state().last_preparing_exit() == PreparingExit::Failed);
    CHECK(lv_subject_get_int(state.print_state().get_job_holds_machine_subject()) == 0);
    REQUIRE(api.transfers_mock().path_uploads().size() == row.uploads);
    CHECK(api.job_mock().modified_prints().size() == row.modified);
    if (row.fault == Fault::Download) {
        // The caller learns to re-enable Print: answered once, as a failure.
        CHECK(answers == 1);
        CHECK_FALSE(answered_success);
    } else if (row.fault == Fault::Upload) {
        CHECK_FALSE(std::filesystem::exists(api.transfers_mock().path_uploads()[0].local_path));
    } else if (row.fault == Fault::Refused) {
        // The staged copy is already on the printer, so it has to be reclaimed.
        const auto& deleted = api.files_mock().deleted_files();
        REQUIRE(deleted.size() == 1);
        CHECK(deleted[0] == "gcodes/" + api.transfers_mock().path_uploads()[0].dest_path);
    }
    if (row.space_message) {
        CHECK(errors == std::vector<std::string>{storage::kNoUploadSpaceMessage});
    }
}
// A pre-start ack can arrive minutes late. Time alone cannot tell a slow macro (a K2 Plus bed
// mesh runs 494s) from a print the user gave up on, so the preparing job the block was sent for
// decides. With no job captured, only the age of the send is left.
TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: a pre-start ack starts only the job still armed for it",
                 "[preparation][stale][preprint]") {
    enum class Then { Nothing, Cancel, Replace };
    struct Row {
        const char* name;
        bool armed;
        Then then;
        int seconds_since_send;
        bool starts;
    };
    const Row row =
        GENERATE(Row{"still armed after 8 minutes", true, Then::Nothing, 480, true},
                 Row{"cancelled", true, Then::Cancel, 1, false},
                 Row{"replaced by another job", true, Then::Replace, 1, false},
                 Row{"no job captured, 4 minutes old", false, Then::Nothing, 240, false});
    INFO(row.name);
    lv_init_safe();
    MockPrinter printer;
    PrintPreparationManager manager;
    manager.set_dependencies(&printer.api, &printer.state);
    auto& print = printer.state.print_state();

    if (row.armed) {
        print.begin_preparing(helix::PrintJobRef{"first.gcode", "gcodes", ""});
        const int epoch = lv_subject_get_int(print.get_preparing_epoch_subject());
        REQUIRE(epoch != 0);
        PrintPreparationManagerTestAccess::set_pre_start_epoch(manager, epoch);
    }
    if (row.then == Then::Cancel) {
        print.retire_preparing(helix::PreparingExit::Cancelled);
    } else if (row.then == Then::Replace) {
        print.retire_preparing(helix::PreparingExit::Superseded);
        print.begin_preparing(helix::PrintJobRef{"second.gcode", "gcodes", ""});
    }
    PrintPreparationManagerTestAccess::set_pre_start_sent_ago(
        manager, std::chrono::seconds(row.seconds_since_send));

    std::optional<bool> completed;
    PrintPreparationManagerTestAccess::continue_print_start(
        manager, "first.gcode", [&completed](bool ok, const std::string&) { completed = ok; });
    drain_until_quiet();

    REQUIRE(completed.has_value());
    CHECK(*completed == row.starts);
    CHECK(printer.api.job_mock().started_prints().size() == (row.starts ? 1u : 0u));
}

// Detail-view rows from PRINT_START analysis

namespace {

PrintStartAnalysis analysis_with_qgl(const std::string& param, ParameterSemantic semantic) {
    PrintStartAnalysis analysis;
    analysis.found = true;
    analysis.macro_name = "PRINT_START";
    PrintStartOperation op;
    op.name = "QUAD_GANTRY_LEVEL";
    op.category = PrintStartOpCategory::QGL;
    op.has_skip_param = true;
    op.skip_param_name = param;
    op.param_semantic = semantic;
    analysis.operations.push_back(op);
    return analysis;
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: displayed_options fills rows from the macro "
                 "when the database declares none",
                 "[print_preparation][macro_rows]") {
    lv_init_safe();
    PrinterState& printer_state = get_printer_state();
    PrinterStateTestAccess::reset(printer_state);
    printer_state.init_subjects(false);
    PrintPreparationManager manager;
    manager.set_dependencies(nullptr, &printer_state);
    MockOptionState state;
    manager.set_option_state_provider(state.provider());

    SECTION("the row's contents, and what turning it off sends") {
        const struct {
            const char* param;
            ParameterSemantic semantic;
            const char* skip_value;
        } rows_of[] = {
            {"SKIP_QGL", ParameterSemantic::OPT_OUT, "1"},
            {"PERFORM_QGL", ParameterSemantic::OPT_IN, "0"},
        };
        printer_state.set_printer_type_sync("Voron 2.4");
        for (const auto& row : rows_of) {
            CAPTURE(row.param);
            state.enable("qgl");
            manager.set_macro_analysis(analysis_with_qgl(row.param, row.semantic));

            const auto rows = manager.displayed_options();
            REQUIRE(rows.options.size() == 1);
            const PrePrintOption& qgl = rows.options[0];
            CHECK(qgl.id == "qgl");
            CHECK(qgl.default_enabled);
            CHECK(PrePrintOptionsRenderer::label_for(qgl) == "Quad gantry level");
            const auto* param = std::get_if<PrePrintStrategyMacroParam>(&qgl.strategy);
            REQUIRE(param);
            CHECK(param->param_name == row.param);
            CHECK(param->skip_value == row.skip_value);

            state.disable("qgl");
            CHECK(PrintPreparationManagerTestAccess::get_skip_params(manager) ==
                  std::vector<std::pair<std::string, std::string>>{{row.param, row.skip_value}});
        }
    }

    SECTION("a database set wins") {
        printer_state.set_printer_type_sync("FlashForge Adventurer 5M Pro");
        manager.set_macro_analysis(analysis_with_qgl("SKIP_QGL", ParameterSemantic::OPT_OUT));

        const auto rows = manager.displayed_options();
        REQUIRE(rows.find("qgl") == nullptr);
        REQUIRE(rows.options.size() ==
                printer_state.profile_state().pre_print_option_set().options.size());
    }

    SECTION("the card follows whether the macro gave any row") {
        printer_state.set_printer_type_sync("Voron 2.4");
        printer_state.set_helix_plugin_installed(true);
        auto aggregate = [&] {
            UpdateQueue::instance().drain();
            return lv_subject_get_int(
                printer_state.composite_visibility_state().get_has_any_preprint_options_subject());
        };

        manager.set_macro_analysis(analysis_with_qgl("SKIP_QGL", ParameterSemantic::OPT_OUT));
        REQUIRE(manager.displayed_options().options.size() == 1);
        REQUIRE(aggregate() == 1);

        // QGL found but run unconditionally: no skip param, so no row and no card.
        PrintStartAnalysis unskippable = analysis_with_qgl("SKIP_QGL", ParameterSemantic::OPT_OUT);
        unskippable.operations[0].has_skip_param = false;
        unskippable.operations[0].skip_param_name.clear();
        manager.set_macro_analysis(unskippable);
        REQUIRE(manager.displayed_options().options.empty());
        REQUIRE(aggregate() == 0);
    }

    SECTION("a re-analysis drops the macro rows from the card until it lands") {
        printer_state.set_printer_type_sync("Voron 2.4");
        printer_state.set_helix_plugin_installed(true);
        auto aggregate = [&] {
            UpdateQueue::instance().drain();
            return lv_subject_get_int(
                printer_state.composite_visibility_state().get_has_any_preprint_options_subject());
        };

        manager.set_macro_analysis(analysis_with_qgl("SKIP_QGL", ParameterSemantic::OPT_OUT));
        REQUIRE(aggregate() == 1);

        PrintPreparationManagerTestAccess::refresh_macro_analysis(manager);
        REQUIRE(manager.displayed_options().options.empty());
        REQUIRE(aggregate() == 0);
    }

    SECTION("no switch, no row") {
        printer_state.set_printer_type_sync("Voron 2.4");
        CHECK(manager.displayed_options().options.empty()); // no analysis

        PrintStartAnalysis analysis;
        analysis.found = true;
        analysis.macro_name = "PRINT_START";
        manager.set_macro_analysis(analysis); // no operations
        CHECK(manager.displayed_options().options.empty());
    }
}

namespace {
/// The details scan over the mock, whose partial download serves planted files.
struct ObjectScanFixture : public LVGLTestFixture {
    MockPrinter mock_printer;
    helix::ui::PrintPreparationManager manager;

    ObjectScanFixture() {
        manager.set_dependencies(&mock_printer.api, &mock_printer.state);
    }
    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};
} // namespace

TEST_CASE_METHOD(ObjectScanFixture,
                 "The file scan collects EXCLUDE_OBJECT_DEFINE objects in file order",
                 "[print_preparation][pre_start_exclude]") {
    helix::PlantedGcode file("scan_objects.gcode", "",
                             "; HEADER\n"
                             "EXCLUDE_OBJECT_DEFINE NAME=Cone_id_0 CENTER=25.5,-4.1 "
                             "POLYGON=[[20,-9],[31,-9],[31,1],[20,1]]\n"
                             "EXCLUDE_OBJECT_DEFINE NAME=Cube_id_1 CENTER=-36,6\n"
                             "START_PRINT\n"
                             "G1 X10 Y10 E1\n");
    manager.scan_file_for_operations(file.name(), "");
    settle();

    REQUIRE(manager.has_scan_result_for(file.name()));
    const auto& objects = manager.get_scan_result()->objects;
    REQUIRE(objects.size() == 2);
    CHECK(objects[0].name == "Cone_id_0");
    CHECK(objects[0].polygon.size() == 4);
    CHECK(objects[1].name == "Cube_id_1");
}

TEST_CASE_METHOD(ObjectScanFixture, "Definitions past the scan window are not in the scan",
                 "[print_preparation][pre_start_exclude]") {
    std::string content = "; HEADER\n";
    content += std::string(helix::kPrinterStopScanBytes, ';') + "\n";
    content += "EXCLUDE_OBJECT_DEFINE NAME=Late_A CENTER=1,1\n";
    content += "EXCLUDE_OBJECT_DEFINE NAME=Late_B CENTER=9,9\n";
    helix::PlantedGcode file("late_defines.gcode", "", content);
    manager.scan_file_for_operations(file.name(), "");
    settle();

    REQUIRE(manager.has_scan_result_for(file.name()));
    CHECK(manager.get_scan_result()->objects.empty());
}

// The plugin-modified start confirms through the same navigate callback the
// direct start uses, so object picks wrapped around it follow the print.
TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: a plugin-modified start sends the picks it was handed",
                 "[print_preparation][pre_start_exclude]") {
    lv_init_safe();
    PrinterStateTestAccess::reset(get_printer_state());
    get_printer_state().init_subjects(false);

    MockPrinter mock_printer;
    mock_printer.client.connect("ws://mock/websocket", []() {}, []() {});
    mock_printer.state.set_klippy_state_sync(helix::KlippyState::READY);
    set_moonraker_api(&mock_printer.api);
    PrintPreparationManager manager;
    manager.set_dependencies(&mock_printer.api, &mock_printer.state);
    manager.set_cached_scan_result(gcode::ScanResult{}, kRemapFixture);
    mock_printer.client.clear_gcode_script_history();

    int navigated = 0;
    PrintPreparationManagerTestAccess::modify_and_print(
        manager, kRemapFixture,
        helix::ui::with_pre_start_exclusions([&navigated]() { ++navigated; }, {"Cube_id_1"}));
    drain_until_quiet();

    CHECK(mock_printer.api.transfers_mock().path_uploads().size() == 1); // the modified copy
    CHECK(navigated == 1);
    std::vector<std::string> exclusions;
    for (const auto& line : mock_printer.client.gcode_script_history()) {
        if (line.rfind("EXCLUDE_OBJECT NAME=", 0) == 0) {
            exclusions.push_back(line);
        }
    }
    CHECK(exclusions == std::vector<std::string>{"EXCLUDE_OBJECT NAME=Cube_id_1"});
    set_moonraker_api(nullptr);
    mock_printer.client.disconnect();
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: estimate reads the history window the start will run in",
                 "[print_preparation][estimate]") {
    // The pre-start line exists only once the extruder temperature is known,
    // which for this file only its scanned START_PRINT call states. A start
    // sends it, so the collector measures the host-pre-start window.
    PrePrintOption ext_only = make_pre_start_gcode_opt("ai_detect");
    ext_only.strategy = PrePrintStrategyPreStartGcode{"{?ext}AI_RUN T={extruder_temp}{/?}"};
    PrePrintOptionSet set;
    set.macro_name = "START_PRINT";
    set.options.push_back(ext_only);
    GateFixture fx(std::move(set));

    PreprintConfigScope config;
    for (const auto& [window, total] : {std::pair{helix::PreprintWindow::HostPreStart, 500},
                                        std::pair{helix::PreprintWindow::PrinterEdge, 300}}) {
        helix::PreprintEntry e;
        e.total_seconds = total;
        e.timestamp = 1000;
        e.temp_bucket = 1;
        e.window = window;
        helix::PreprintPredictor::append_to_config(e);
    }

    gcode::ScanResult scan;
    scan.print_start.found = true;
    scan.print_start.macro_name = "START_PRINT";
    scan.print_start.extruder_temp = 220;
    scan.print_start.bed_temp = 60;
    const FileMetadata file = file_at(60, 220);
    PrintPreparationManagerTestAccess::keep_scan(fx.manager, file.filename, scan);

    set_temps(fx.ps, 25, 25);
    fx.manager.recalculate_estimate(&file, file.filename);
    REQUIRE(lv_subject_get_int(fx.manager.get_preprint_estimate_subject()) == 500);
}

TEST_CASE_METHOD(HelixTestFixture,
                 "PrintPreparationManager: starting a print hands its phase toggles to the "
                 "collector",
                 "[print_preparation][estimate]") {
    lv_init_safe();
    MoonrakerManager moonraker;
    MoonrakerManagerTestAccess::install_client(
        moonraker, std::make_unique<helix::test::FakeMoonrakerClient>());
    moonraker.init_print_start_collector();
    const auto collector = moonraker.print_start_collector();
    REQUIRE(collector);
    set_moonraker_manager(&moonraker);
    struct Uninstall {
        ~Uninstall() {
            set_moonraker_manager(nullptr);
        }
    } uninstall;
    REQUIRE_FALSE(PrintStartCollectorTestAccess::phase_overrides(*collector).has_value());

    MockPrinter mock_printer;
    PrintPreparationManager manager;
    manager.set_dependencies(&mock_printer.api, &mock_printer.state);
    // bed_mesh off, qgl on, the rest not shown.
    manager.set_option_state_provider([](const std::string& id) {
        return id == "bed_mesh" ? 0 : id == "qgl" ? 1 : -1;
    });

    // The file's own scan, so the start can act on the steps turned off.
    PrintPreparationManagerTestAccess::keep_scan(manager, "part.gcode", gcode::ScanResult{});

    manager.start_print("part.gcode", "", []() {}, [](bool, const std::string&) {});
    helix::ui::UpdateQueue::instance().drain();

    const auto told = PrintStartCollectorTestAccess::phase_overrides(*collector);
    REQUIRE(told.has_value());
    CHECK(*told ==
          helix::PreprintPhaseOverrides{{static_cast<int>(helix::PrintStartPhase::BED_MESH), false},
                                        {static_cast<int>(helix::PrintStartPhase::QGL), true}});
    manager.set_dependencies(nullptr, nullptr);
}

TEST_CASE_METHOD(
    HelixTestFixture,
    "PrintPreparationManager: a start the plugin rewrites carries the print's tool map",
    "[print_preparation][plugin_server_edits][2038]") {
    lv_init_safe();
    get_printer_state().init_subjects(false);

    MockPrinter mock_printer;
    auto& state = mock_printer.state;
    auto& api = mock_printer.api;
    state.set_helix_plugin_installed(true);

    const std::string transport =
        GENERATE(std::string("modified"), std::string("edited"), std::string("edit refused"));
    CAPTURE(transport);
    if (transport != "modified") {
        PluginFeatureEntry entry;
        entry.version = gcode::kServerEditsMinVersion;
        entry.available = true;
        entry.enabled = true;
        state.plugin_status_state().set_features({{gcode::kServerEditsFeature, entry}});
    }
    if (transport == "edit refused") {
        api.job_mock().mock_edited_print_error(MoonrakerError::from_json_rpc(
            {{"code", 503}, {"message", "Feature unavailable"}}, "server.helix.print_edited"));
    }
    drain_until_quiet();

    PrintPreparationManager manager;
    manager.set_dependencies(&api, &state);
    // The file meshes the bed itself; turning that off makes the start rewrite it.
    const auto scan =
        gcode::GCodeOpsDetector().scan_file(std::string("assets/test_gcodes/") + kRemapFixture);
    REQUIRE(scan.has_operation(gcode::OperationType::BED_MESH));
    manager.set_cached_scan_result(scan, kRemapFixture);
    manager.set_option_state_provider(
        [](const std::string& id) { return id == "bed_mesh" ? 0 : -1; });
    state.print_state().begin_preparing(PrintJobRef{kRemapFixture, "gcodes", ""});

    const helix::PrintStartParams tools{{"tools", "2,,1"}};
    manager.start_print(kRemapFixture, "", []() {}, [](bool, const std::string&) {}, "", tools);
    drain_until_quiet();

    const auto& modified = api.job_mock().modified_prints();
    const auto& edited = api.job_mock().edited_prints();
    if (transport == "modified") {
        REQUIRE(modified.size() == 1);
        CHECK(edited.empty());
        CHECK(modified[0].extra_params == tools);
    } else if (transport == "edited") {
        REQUIRE(edited.size() == 1);
        CHECK(modified.empty());
        CHECK(edited[0].extra_params == tools);
    } else {
        // Refused before anything ran: the screen's own rewrite starts it, map and all.
        REQUIRE(edited.size() == 1);
        CHECK(edited[0].extra_params == tools);
        REQUIRE(modified.size() == 1);
        CHECK(modified[0].extra_params == tools);
    }
    manager.set_dependencies(nullptr, nullptr);
}

// Heat soak: the printer's soak macro, run ahead of the start when switched on

namespace {

PrinterDiscovery hardware_with_objects(const std::vector<std::string>& names) {
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json(names));
    return hw;
}

const std::vector<std::string> kSoakPrinter = {"gcode_macro PRINT_START", "gcode_macro HEAT_SOAK"};

helix::PrintStartAnalysis start_macro_with(helix::OperationCategory category) {
    helix::PrintStartAnalysis analysis;
    analysis.found = true;
    analysis.macro_name = "PRINT_START";
    helix::PrintStartOperation op;
    op.name = "STEP";
    op.category = category;
    analysis.operations = {op};
    return analysis;
}

int card_shown(PrinterState& ps) {
    helix::ui::UpdateQueue::instance().drain();
    return lv_subject_get_int(
        ps.composite_visibility_state().get_has_any_preprint_options_subject());
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "Heat soak option: offered only on a printer with a soak macro",
                 "[print_preparation][preprint][heat_soak]") {
    SECTION("no soak macro, no row") {
        GateFixture fx(PrePrintOptionSet{});
        fx.ps.set_hardware(hardware_with_objects({"gcode_macro PRINT_START"}));
        CHECK(fx.manager.get_option_state("heat_soak") == PrePrintOptionState::NOT_APPLICABLE);
    }

    SECTION("a detected soak macro gives a row that runs that macro") {
        GateFixture fx(PrePrintOptionSet{});
        fx.ps.set_hardware(hardware_with_objects({"gcode_macro SOAK"}));
        const PrePrintOptionSet displayed = fx.manager.displayed_options();
        const PrePrintOption* soak = displayed.find("heat_soak");
        REQUIRE(soak != nullptr);
        CHECK(render_pre_start_gcode(*soak, true) == "SOAK");
        CHECK(PrePrintOptionsRenderer::label_for(*soak) == "Heat soak");
        CHECK(helix::print_start_phase_of_option("heat_soak") == helix::PrintStartPhase::SOAKING);
    }

    SECTION("a database option for the capability wins") {
        PrePrintOptionSet db;
        db.options.push_back(make_macro_param_opt("chamber_soak"));
        db.options.back().capability = "heat_soak";
        GateFixture fx(std::move(db));
        fx.ps.set_hardware(hardware_with_objects(kSoakPrinter));
        CHECK(fx.ps.profile_state().pre_print_option_set().find("heat_soak") == nullptr);
    }
}

TEST_CASE_METHOD(HelixTestFixture, "Heat soak option: what reaches the start for on and off",
                 "[print_preparation][preprint][heat_soak]") {
    GateFixture fx(PrePrintOptionSet{});
    fx.ps.set_hardware(hardware_with_objects(kSoakPrinter));
    int state = -1;
    fx.manager.set_option_state_provider(
        [&](const std::string& id) { return id == "heat_soak" ? state : -1; });
    const auto sends_soak = [&](const std::string& file_start = {}) {
        const gcode::ScanResult scan = gcode::GCodeOpsDetector().scan_content(file_start);
        const auto lines = PrintPreparationManagerTestAccess::get_pre_start_gcode_lines(
            fx.manager, "part.gcode", &scan);
        return std::find(lines.begin(), lines.end(), "HEAT_SOAK") != lines.end();
    };

    // Left at its default the macro is not run; switched on it is.
    CHECK_FALSE(sends_soak());
    state = 1;
    CHECK(sends_soak());
    // A file that soaks itself is not soaked twice.
    CHECK_FALSE(sends_soak("HEAT_SOAK\nPRINT_START\n"));

    SECTION("a queued job's saved choice reaches its start") {
        state = -1;
        fx.manager.set_start_option_override(
            [](const std::string& id) { return id == "heat_soak" ? 1 : -1; });
        CHECK(sends_soak());
    }

    SECTION("a PRINT_START that soaks on its own hides the row") {
        REQUIRE(card_shown(fx.ps) == 1);
        fx.manager.set_macro_analysis(start_macro_with(helix::OperationCategory::CHAMBER_SOAK));
        CHECK(card_shown(fx.ps) == 0); // it was the only row
        CHECK(fx.manager.get_option_state("heat_soak") == PrePrintOptionState::NOT_APPLICABLE);
        CHECK(fx.manager.displayed_options().find("heat_soak") == nullptr);
        CHECK_FALSE(sends_soak());
    }

    SECTION("a PRINT_START with other steps keeps the row") {
        fx.manager.set_macro_analysis(start_macro_with(helix::OperationCategory::BED_MESH));
        CHECK(fx.manager.displayed_options().find("heat_soak") != nullptr);
        CHECK(sends_soak());
    }
}

TEST_CASE_METHOD(HelixTestFixture,
                 "Print options card: hidden when none of the declared rows would render",
                 "[print_preparation][preprint][heat_soak][composite_visibility]") {
    // A row whose required macro is missing is not a row.
    PrePrintOptionSet db;
    db.options.push_back(make_pre_start_gcode_opt("ai_detect"));
    db.options.back().requires_macro = "HELIX_TEST_NEVER_REGISTERED";
    GateFixture fx(std::move(db));
    fx.ps.set_hardware(hardware_with_objects({"gcode_macro PRINT_START"}));
    CHECK(card_shown(fx.ps) == 0);
}
