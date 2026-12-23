// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "error_event.h"

#include <string>

#include "catch_amalgamated.hpp"

using helix::ErrorSeverity;
using helix::ErrorSource;

#include "error_classify.h"
using helix::ClassifyContext;
using helix::error_classify::classify;

// A paused job never gets a button-less modal (#1152). CFS key8xx codes are CRITICAL except the
// ones that clear themselves or restate a runout prompt (#1387, #1388), where CRITICAL with no
// actions would stack a blocking modal.
TEST_CASE("coded !! lines take severity and action from the code",
          "[error-center][classify][1387][1388]") {
    struct Row {
        const char* code;
        bool paused;
        ErrorSeverity severity;
        int actions;       ///< -1 = not pinned
        const char* gcode; ///< the one action's
    };
    const auto kCrit = ErrorSeverity::CRITICAL;
    const auto kWarn = ErrorSeverity::WARNING;
    const Row rows[] = {
        {"key849", false, kCrit, -1, ""},
        {"key843", false, kWarn, 0, ""},
        {"key839", false, kWarn, 0, ""},
        {"key840", false, kWarn, 1, "BOX_ERROR_CLEAR"},
        // The generic Resume is for uncoded lines only: nothing is appended or displaced.
        {"key840", true, kWarn, 1, "BOX_ERROR_CLEAR"},
        {"key298", false, kWarn, 1, ""},
    };
    for (const Row& row : rows) {
        CAPTURE(row.code, row.paused);
        ClassifyContext ctx;
        ctx.is_paused = row.paused;
        const auto e = classify(std::string(R"(!! {"code":")") + row.code +
                                    R"(","msg":"box fault","values":[1,"B"]})",
                                ctx);
        REQUIRE(e.has_value());
        CHECK(e->code == row.code);
        CHECK(e->source == ErrorSource::CFS);
        CHECK(e->severity == row.severity);
        if (std::string(row.code) == "key839") {
            CHECK_FALSE(e->sticky);
        }
        if (row.actions >= 0) {
            REQUIRE(e->recovery_actions.size() == static_cast<size_t>(row.actions));
        }
        if (row.actions == 1) {
            CHECK(e->recovery_actions[0].gcode == row.gcode);
        }
    }
}

TEST_CASE("Error: command error is a warning toast without buttons", "[error-center][classify]") {
    // A button would route it to the key298 recovery presenter.
    for (const bool paused : {false, true}) {
        CAPTURE(paused);
        ClassifyContext ctx;
        ctx.is_paused = paused;
        const auto e = classify("Error: Must home axis first", ctx);
        REQUIRE(e.has_value());
        CHECK(e->source == ErrorSource::KLIPPER);
        CHECK(e->severity == ErrorSeverity::WARNING);
        CHECK(e->recovery_actions.empty());
    }
}

TEST_CASE("an opaque firmware code is shown but classifies like an uncoded !!",
          "[error-center][classify][firmware_error_envelope]") {
    // A dashed numeric code carries no error-table meaning: it must not read as
    // CFS, and a mid-print fault must still block rather than toast.
    const std::string line =
        R"(!! {"coded": "0003-0522-0002-0008", "oneshot": 0, "msg":"Lost communication with MCU 'e0'"})";
    ClassifyContext printing;
    printing.is_printing = true;
    auto e = classify(line, printing);
    REQUIRE(e.has_value());
    CHECK(e->code == "0003-0522-0002-0008");
    CHECK(e->source != helix::ErrorSource::CFS);
    CHECK(e->severity == helix::ErrorSeverity::CRITICAL);
    // The envelope's prose is Klipper's own sentence, so it reads worded.
    CHECK(e->detail != "Lost communication with MCU 'e0'");
    CHECK(e->title.find("e0") != std::string::npos);
    CHECK(e->raw_detail.find("\"coded\"") != std::string::npos);

    ClassifyContext paused;
    paused.is_paused = true;
    auto p = classify(line, paused);
    REQUIRE(p.has_value());
    // The uncoded paused arm's Resume + dismiss, not a code-keyed action.
    REQUIRE(p->recovery_actions.size() == 2);
    CHECK(p->recovery_actions[0].gcode == "RESUME");
}

// Translation reaches the table, not just the hard-coded fallbacks

#include "../lvgl_test_fixture.h"
#include "translation_loader.h"

/**
 * clean_error_text() composes its output from KlipperErrorTable's message and
 * hint plus a runtime locator. All three are separate lv_tr() sites, and a
 * composed string is no longer a translation key, so each has to resolve
 * before concatenation. Asserting German proves the tags reach the loaded pack
 * rather than falling through to the English tag, which is what an un-wired
 * table would silently do.
 */
TEST_CASE_METHOD(LVGLTestFixture, "Klipper error table text and locator translate",
                 "[error-center][classify][i18n]") {
    helix::ui::ensure_translation_loaded("de");
    lv_translation_set_language("de");

    ClassifyContext ctx;

    auto plain = classify(R"(!! {"code":"key585","msg":"Move out of range"})", ctx);
    REQUIRE(plain.has_value());
    REQUIRE(plain->detail.find("Bewegung außerhalb des Bereichs") != std::string::npos);
    REQUIRE(plain->detail.find("Die angeforderte Position") != std::string::npos);

    // The [unit, slot] locator is welded onto the message before the hint, so
    // an untranslated formatter would leave English inside a German sentence.
    auto located = classify(R"(!! {"code":"key849","values":[1,"B"]})", ctx);
    REQUIRE(located.has_value());
    REQUIRE(located->detail.find("in Einheit 1 Slot B") != std::string::npos);

    lv_translation_set_language("en");
}
