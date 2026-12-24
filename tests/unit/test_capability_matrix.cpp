// SPDX-License-Identifier: GPL-3.0-or-later

#include "capability_matrix.h"
#include "capability_overrides.h"
#include "config.h"
#include "gcode_ops_detector.h"
#include "operation_patterns.h"
#include "pre_print_option.h"
#include "print_start_analyzer.h"
#include "printer_detector.h"
#include "printer_discovery.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::gcode;

namespace {

using Cat = OperationCategory;
using Origin = CapabilityOrigin;
using Semantic = ParameterSemantic;

PrePrintOptionSet database_option(const std::string& id, const std::string& param,
                                  const std::string& skip_val = "false",
                                  const std::string& enable_val = "true") {
    PrePrintOption opt;
    opt.id = id;
    opt.strategy_kind = PrePrintStrategyKind::MacroParam;
    opt.strategy = PrePrintStrategyMacroParam{param, enable_val, skip_val, ""};
    PrePrintOptionSet set;
    set.macro_name = "START_PRINT";
    set.options.push_back(opt);
    return set;
}

PrintStartAnalysis analysis_op(Cat category, const std::string& skip_param,
                               Semantic semantic = Semantic::OPT_OUT) {
    PrintStartOperation op;
    op.category = category;
    op.has_skip_param = !skip_param.empty();
    op.skip_param_name = skip_param;
    op.param_semantic = semantic;
    PrintStartAnalysis analysis;
    analysis.found = true;
    analysis.operations.push_back(op);
    return analysis;
}

ScanResult scan_op(Cat type, OperationEmbedding embedding, const std::string& param = "",
                   size_t line = 15) {
    DetectedOperation op;
    op.type = type;
    op.embedding = embedding;
    op.param_name = param;
    op.line_number = line;
    ScanResult scan;
    scan.operations.push_back(op);
    return scan;
}

} // namespace

TEST_CASE("CapabilityMatrix: what each source means by on and off",
          "[capability_matrix][print_preparation]") {
    enum class From { Database, Macro, ScanParam, ScanDirect, ScanNotFound };
    struct Row {
        const char* name;
        From from;
        const char* param; // empty on a Macro row: no skip parameter found
        Semantic declared; // what the macro analysis reports
        bool added;
        Semantic semantic;
        const char* skip;
        const char* enable;
    };
    const Row rows[] = {
        {"database keeps its own values", From::Database, "FORCE_LEVELING", Semantic::OPT_OUT, true,
         Semantic::OPT_IN, "false", "true"},
        {"database without a param", From::Database, "", Semantic::OPT_OUT, false,
         Semantic::OPT_OUT, "", ""},
        {"macro opt-out", From::Macro, "SKIP_BED_MESH", Semantic::OPT_OUT, true, Semantic::OPT_OUT,
         "1", "0"},
        {"macro opt-in", From::Macro, "PERFORM_BED_MESH", Semantic::OPT_IN, true, Semantic::OPT_IN,
         "0", "1"},
        {"macro without a skip param", From::Macro, "", Semantic::OPT_OUT, false, Semantic::OPT_OUT,
         "", ""},
        {"file FORCE_ parameter", From::ScanParam, "FORCE_LEVELING", Semantic::OPT_OUT, true,
         Semantic::OPT_IN, "0", "1"},
        {"file SKIP_ parameter", From::ScanParam, "SKIP_BED_MESH", Semantic::OPT_OUT, true,
         Semantic::OPT_OUT, "1", "0"},
        {"file direct command", From::ScanDirect, "", Semantic::OPT_OUT, true, Semantic::OPT_OUT,
         "", ""},
        {"file not found", From::ScanNotFound, "", Semantic::OPT_OUT, false, Semantic::OPT_OUT, "",
         ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CapabilityMatrix matrix;
        Origin origin = Origin::FILE_SCAN;
        size_t line = 0;
        switch (row.from) {
        case From::Database:
            origin = Origin::DATABASE;
            matrix.add_from_database(database_option("bed_mesh", row.param));
            break;
        case From::Macro:
            origin = Origin::MACRO_ANALYSIS;
            matrix.add_from_macro_analysis(analysis_op(Cat::BED_MESH, row.param, row.declared));
            break;
        case From::ScanParam:
            line = 15;
            matrix.add_from_file_scan(
                scan_op(Cat::BED_MESH, OperationEmbedding::MACRO_PARAMETER, row.param));
            break;
        case From::ScanDirect:
            line = 15;
            matrix.add_from_file_scan(scan_op(Cat::BED_MESH, OperationEmbedding::DIRECT_COMMAND));
            break;
        case From::ScanNotFound:
            matrix.add_from_file_scan(scan_op(Cat::BED_MESH, OperationEmbedding::NOT_FOUND));
            break;
        }

        CHECK(matrix.is_controllable(Cat::BED_MESH) == row.added);
        CHECK(matrix.has_any_controllable() == row.added);
        const auto source = matrix.get_best_source(Cat::BED_MESH);
        REQUIRE(source.has_value() == row.added);
        const auto skip = matrix.get_skip_param(Cat::BED_MESH);
        // Without a parameter the only way to skip is to edit the file.
        REQUIRE(skip.has_value() == (row.added && *row.param != '\0'));
        if (skip) {
            CHECK(skip->first == row.param);
            CHECK(skip->second == row.skip);
        }
        if (!source)
            continue;
        CHECK(source->origin == origin);
        CHECK(source->param_name == row.param);
        CHECK(source->semantic == row.semantic);
        CHECK(source->skip_value == row.skip);
        CHECK(source->enable_value == row.enable);
        CHECK(source->line_number == line);
    }
}

TEST_CASE("CapabilityMatrix: the database outranks the macro, which outranks the file",
          "[capability_matrix][print_preparation][priority]") {
    struct Row {
        const char* name;
        bool database;
        bool macro;
        std::vector<Origin> order;
        const char* skip_param; // of the winning source; empty: none
    };
    const Row rows[] = {
        {"all three",
         true,
         true,
         {Origin::DATABASE, Origin::MACRO_ANALYSIS, Origin::FILE_SCAN},
         "FORCE_LEVELING"},
        {"no database", false, true, {Origin::MACRO_ANALYSIS, Origin::FILE_SCAN}, "SKIP_BED_MESH"},
        {"file only", false, false, {Origin::FILE_SCAN}, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        CapabilityMatrix matrix;
        // Added lowest priority first, so the order below is the matrix's own.
        matrix.add_from_file_scan(scan_op(Cat::BED_MESH, OperationEmbedding::DIRECT_COMMAND));
        if (row.macro)
            matrix.add_from_macro_analysis(analysis_op(Cat::BED_MESH, "SKIP_BED_MESH"));
        if (row.database)
            matrix.add_from_database(database_option("bed_mesh", "FORCE_LEVELING"));

        const auto sources = matrix.get_all_sources(Cat::BED_MESH);
        REQUIRE(sources.size() == row.order.size());
        for (size_t i = 0; i < sources.size(); ++i)
            CHECK(sources[i].origin == row.order[i]);
        REQUIRE(matrix.get_best_source(Cat::BED_MESH).has_value());
        CHECK(matrix.get_best_source(Cat::BED_MESH)->origin == row.order.front());
        const auto skip = matrix.get_skip_param(Cat::BED_MESH);
        CHECK((skip ? skip->first : std::string()) == row.skip_param);
    }
}

TEST_CASE("CapabilityMatrix: one printer's operations build up from all sources and clear",
          "[capability_matrix][print_preparation]") {
    CapabilityMatrix matrix;
    CHECK_FALSE(matrix.has_any_controllable());
    CHECK(matrix.get_controllable_operations().empty());
    CHECK(matrix.get_all_sources(Cat::BED_MESH).empty());
    CHECK_FALSE(matrix.get_best_source(Cat::BED_MESH).has_value());
    CHECK_FALSE(matrix.get_skip_param(Cat::BED_MESH).has_value());

    matrix.add_from_database(database_option("bed_mesh", "FORCE_LEVELING"));
    matrix.add_from_database(database_option("purge_line", "SKIP_PURGE", "1", "0"));
    matrix.add_from_macro_analysis(analysis_op(Cat::QGL, "SKIP_QGL"));
    matrix.add_from_file_scan(scan_op(Cat::NOZZLE_CLEAN, OperationEmbedding::MACRO_CALL));

    const auto ops = matrix.get_controllable_operations();
    CHECK(ops.size() == 4);
    for (const Cat c : {Cat::BED_MESH, Cat::PURGE_LINE, Cat::QGL, Cat::NOZZLE_CLEAN}) {
        CAPTURE(int(c));
        CHECK(matrix.is_controllable(c));
        CHECK(std::count(ops.begin(), ops.end(), c) == 1);
    }
    CHECK_FALSE(matrix.is_controllable(Cat::Z_TILT));
    CHECK(matrix.get_best_source(Cat::BED_MESH)->origin == Origin::DATABASE);
    CHECK(matrix.get_best_source(Cat::QGL)->origin == Origin::MACRO_ANALYSIS);
    CHECK(matrix.get_best_source(Cat::NOZZLE_CLEAN)->origin == Origin::FILE_SCAN);

    matrix.clear();
    CHECK_FALSE(matrix.has_any_controllable());
    CHECK(matrix.get_controllable_operations().empty());
    matrix.add_from_database(database_option("nozzle_clean", "CLEAN_NOZZLE"));
    CHECK(matrix.is_controllable(Cat::NOZZLE_CLEAN));
    CHECK_FALSE(matrix.is_controllable(Cat::BED_MESH));
}

using json = nlohmann::json;

// Three-State Logic Tests

TEST_CASE("CapabilityOverrides - speaker and LED overrides", "[printer][overrides]") {
    struct Row {
        const char* capability;
        const char* detected_object;
        bool (CapabilityOverrides::*has)() const;
    };
    const Row rows[] = {
        {capability::SPEAKER, "output_pin beeper", &CapabilityOverrides::has_speaker},
        {capability::LED, "led chamber_light", &CapabilityOverrides::has_led},
    };
    for (const auto& row : rows) {
        INFO(row.capability);
        CapabilityOverrides overrides;
        helix::PrinterDiscovery with, without;
        with.parse_objects(json{row.detected_object});
        without.parse_objects(json{"bed_mesh"});

        // AUTO follows detection (unit tests have no sound backend to add a speaker).
        overrides.set_override(row.capability, OverrideState::AUTO);
        overrides.bind_hardware(with);
        CHECK((overrides.*row.has)());
        overrides.bind_hardware(without);
        CHECK_FALSE((overrides.*row.has)());

        overrides.set_override(row.capability, OverrideState::ENABLE);
        CHECK((overrides.*row.has)());
        CHECK(overrides.is_forced_on(row.capability));

        overrides.bind_hardware(with);
        overrides.set_override(row.capability, OverrideState::DISABLE);
        CHECK_FALSE((overrides.*row.has)());
    }
}

TEST_CASE("CapabilityOverrides - a saved override loads back from the printer's config",
          "[printer][overrides]") {
    CapabilityOverrides overrides;
    helix::Config* cfg = helix::Config::get_instance();
    const std::string path = cfg->df() + "capability_overrides/led";
    const std::string before = cfg->get<std::string>(path, "auto");
    cfg->set<std::string>(path, "disable");
    overrides.load_from_config();
    cfg->set<std::string>(path, before);
    CHECK(overrides.get_override(capability::LED) == OverrideState::DISABLE);
}
