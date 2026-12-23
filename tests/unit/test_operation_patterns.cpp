// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "capability_overrides.h"
#include "config.h"
#include "macro_patterns.h"
#include "operation_patterns.h"
#include "printer_discovery.h"
#include "standard_macros.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("operation_patterns - match_parameter_to_category", "[operation_patterns][param]") {
    using Cat = OperationCategory;
    constexpr auto kIn = ParameterSemantic::OPT_IN, kOut = ParameterSemantic::OPT_OUT;
    struct Row {
        const char* param;
        std::optional<Cat> category; // unset = no match
        ParameterSemantic semantic;
    };
    const Row rows[] = {
        {"PERFORM_BED_MESH", Cat::BED_MESH, kIn},
        {"DO_BED_MESH", Cat::BED_MESH, kIn},
        {"FORCE_LEVELING", Cat::BED_MESH, kIn},
        {"SKIP_BED_MESH", Cat::BED_MESH, kOut},
        {"skip_bed_mesh", Cat::BED_MESH, kOut},
        {"Skip_Bed_Mesh", Cat::BED_MESH, kOut},
        {"SKIP_QGL", Cat::QGL, kOut},
        {"PERFORM_QGL", Cat::QGL, kIn},
        {"SKIP_Z_TILT", Cat::Z_TILT, kOut},
        {"PERFORM_Z_TILT", Cat::Z_TILT, kIn},
        // The unified bed-level name serves QGL and Z_TILT; QGL is asked first.
        {"SKIP_BED_LEVEL", Cat::QGL, kOut},
        {"SKIP_NOZZLE_CLEAN", Cat::NOZZLE_CLEAN, kOut},
        {"SKIP_PURGE", Cat::PURGE_LINE, kOut},
        {"DISABLE_PRIMING", Cat::PURGE_LINE, kOut},
        {"CLEAN_NOZZLE", std::nullopt, kIn}, // a command name, not a parameter
        {"UNKNOWN_PARAM", std::nullopt, kIn},
        {"BED_TEMP", std::nullopt, kIn},
        {"EXTRUDER_TEMP", std::nullopt, kIn},
    };
    for (const Row& row : rows) {
        INFO(row.param);
        const auto result = match_parameter_to_category(row.param);
        REQUIRE(result.has_value() == row.category.has_value());
        if (result) {
            CHECK(result->category == *row.category);
            CHECK(result->semantic == row.semantic);
        }
    }
}

// The nozzle_clean capability sees the user's own macro assignment (#1354), and
//        PrinterDiscovery and StandardMacros read one name table (macro_patterns.h).

using json = nlohmann::json;

namespace {

/**
 * Config sandboxing comes from HelixTestFixture (reset_config_singleton() gives
 * every test an empty, temp-path Config). StandardMacros is a process singleton
 * whose configured_macro survives reset() by design — it is user config — so the
 * destructor clears it through the same config path init() reads, rather than
 * leaving "CLEAN" latched for every later test in the shard.
 */
class NozzleCleanCapabilityFixture : public HelixTestFixture {
  public:
    NozzleCleanCapabilityFixture() {
        assign_clean_nozzle("");
    }

    ~NozzleCleanCapabilityFixture() override {
        assign_clean_nozzle("");
        helix::PrinterDiscovery empty;
        StandardMacros::instance().init(empty);
        StandardMacros::instance().reset();
    }

    /// Write the user's slot assignment the way Settings > Macro Buttons does.
    static void assign_clean_nozzle(const std::string& macro) {
        helix::Config* cfg = helix::Config::get_instance();
        cfg->set<std::string>("/standard_macros/clean_nozzle", macro);
    }

    /// Build a discovery from a list of Klipper object names.
    static helix::PrinterDiscovery discover(const std::vector<std::string>& objects) {
        helix::PrinterDiscovery hardware;
        json list = json::array();
        for (const auto& name : objects) {
            list.push_back(name);
        }
        hardware.parse_objects(list);
        return hardware;
    }

    /// Run the production resolution order: StandardMacros first, then capabilities.
    static bool resolve_nozzle_clean(const helix::PrinterDiscovery& hardware) {
        StandardMacros::instance().init(hardware);
        CapabilityOverrides overrides;
        overrides.bind_hardware(hardware);
        return overrides.has_nozzle_clean();
    }
};

} // namespace

TEST_CASE_METHOD(NozzleCleanCapabilityFixture,
                 "nozzle_clean - capability from a macro name or the user's assignment",
                 "[1354][printer][overrides][standard_macros]") {
    struct Row {
        const char* name;
        const char* defined;  // the printer's macro
        const char* assigned; // the user's slot assignment
        bool detected, granted, missing;
    };
    const Row rows[] = {
        {"a recognised name", "CLEAN_NOZZLE", "", true, true, false},
        {"a user-assigned macro", "CLEAN", "CLEAN", false, true, false},
        // Presets seed assignments from a template machine; granting one of these
        // advertises a button that only answers "Unknown command".
        {"an assignment the printer lacks", "SOMETHING_ELSE", "CLEAN", false, false, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        StandardMacros::instance().reset();
        assign_clean_nozzle(row.assigned);
        auto hardware =
            discover({"extruder", "heater_bed", std::string("gcode_macro ") + row.defined});

        CHECK(hardware.has_nozzle_clean_macro() == row.detected);
        CHECK(resolve_nozzle_clean(hardware) == row.granted);
        const auto& slot = StandardMacros::instance().get(StandardMacroSlot::CleanNozzle);
        CHECK(slot.has_missing_macro() == row.missing);
        if (row.granted && *row.assigned) {
            CHECK(slot.get_macro() == row.assigned);
            CHECK(slot.get_source() == MacroSource::CONFIGURED);
        }
        CHECK(StandardMacros::instance().has_configured_macro(
                  StandardMacroSlot::CleanNozzle, hardware) == (row.granted && *row.assigned));

        // A DISABLE override wins over either source.
        CapabilityOverrides overrides;
        overrides.bind_hardware(hardware);
        overrides.set_override(capability::NOZZLE_CLEAN, OverrideState::DISABLE);
        CHECK_FALSE(overrides.has_nozzle_clean());
    }
}
