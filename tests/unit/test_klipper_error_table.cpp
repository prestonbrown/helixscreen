// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "klipper_error_table.h"

#include "catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ErrorSeverity;
using helix::printer::klipper_error_classify;
using helix::printer::klipper_error_lookup;
using helix::printer::klipper_error_modal_title;
using helix::printer::KlipperErrorEntry;

// This file is deliberately NOT guarded by HELIX_HAS_CFS. The codes below
// arrive on Klipper's gcode-error channel, which every printer has, and the
// consumer is the application-layer error router. A build with no filament
// hardware compiled in still has to translate them.

TEST_CASE("each Klipper error code has its level, severity, title and recovery",
          "[klipper][errors]") {
    struct Row {
        const char* code;
        bool in_table;
        ErrorSeverity severity;
        const char* title;  ///< nullptr: not asserted
        const char* action; ///< recovery button label, "" for none
        const char* gcode;
        const char* log_tag;
    };
    constexpr auto Toast = ErrorSeverity::WARNING;
    constexpr auto Blocks = ErrorSeverity::CRITICAL;
    const Row rows[] = {
        // Machine-wide Klipper faults, reported with no filament box present.
        {"key111", true, Toast, "", "", "", ""},
        {"key585", true, Toast, "", "", "", ""},
        {"key777", false, Toast, "", "", "", ""},
        {"key298", true, Toast, nullptr, "Recover", "",
         helix::printer::kKlipperErrorRecoveryServiceTag},
        // Box faults.
        {"key835", true, Blocks, "Filament System Error", "", "", ""},
        {"key899", false, Blocks, "Filament System Error", "", "", ""},
        {"key839", true, Toast, nullptr, "", "", ""},
        {"key843", true, Toast, nullptr, "", "", ""},
        {"key840", true, Toast, nullptr, "Reset CFS", "BOX_ERROR_CLEAR",
         "error_classify::key840_reset"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.code);
        const KlipperErrorEntry* entry = klipper_error_lookup(row.code);
        if (row.in_table) {
            REQUIRE(entry != nullptr);
            CHECK_FALSE(std::string(entry->message).empty());
        }
        const auto c = klipper_error_classify(row.code);
        CHECK(c.severity == row.severity);
        if (row.title)
            CHECK(c.title == row.title);
        if (std::string(row.action).empty()) {
            CHECK(c.recovery_actions.empty());
        } else {
            REQUIRE(c.recovery_actions.size() == 1);
            CHECK(c.recovery_actions[0].label == row.action);
            CHECK(c.recovery_actions[0].gcode == row.gcode);
            CHECK(c.recovery_actions[0].log_tag == row.log_tag);
        }
    }
    CHECK(klipper_error_lookup("key899") == nullptr);
    CHECK(klipper_error_classify("key835").source == helix::ErrorSource::CFS);
    for (const char* code : {"key111", "key298", "key585"}) {
        CAPTURE(code);
        CHECK(klipper_error_lookup(code)->level == helix::AmsAlertLevel::SYSTEM);
    }
    CHECK(klipper_error_modal_title("key111") == nullptr);
    REQUIRE(klipper_error_modal_title("key899") != nullptr);
    CHECK(std::string(klipper_error_modal_title("key899")) == "Filament System Error");

    const KlipperErrorEntry* preheat = klipper_error_lookup("key111");
    CHECK(std::string(preheat->message) == "Pre-heat the extruder first");
    CHECK(std::string(preheat->hint).find("minimum extrude temperature") != std::string::npos);

    // A hardware code addresses a bay: `!! {"code":"key849","values":[1,"B"]}`.
    const KlipperErrorEntry* slot = klipper_error_lookup("key849");
    REQUIRE(slot != nullptr);
    CHECK(slot->level == helix::AmsAlertLevel::SLOT);
    REQUIRE(slot->format_values != nullptr);
    CHECK(slot->format_values(nlohmann::json::array({1, "B"})) == " in unit 1 slot B");

    for (const char* unknown : {"key000", "", "not-a-code"}) {
        CAPTURE(unknown);
        CHECK(klipper_error_lookup(unknown) == nullptr);
    }
}
