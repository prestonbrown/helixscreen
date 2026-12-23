// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "error_event.h"

#include <string>

#include "catch_amalgamated.hpp"

using helix::ErrorEvent;
using helix::ErrorSeverity;
using helix::ErrorSource;

#include "error_classify.h"
using helix::ClassifyContext;
using helix::error_classify::classify;

TEST_CASE("uncoded jam !! while paused is CRITICAL", "[error-center][classify]") {
    ClassifyContext ctx;
    ctx.is_paused = true;
    auto e = classify("!! Toolhead runout detected by tool_end sensor, but upstream "
                      "sensors still detect filament. Possible filament break or jam "
                      "at the toolhead. Please clear the jam and reload filament "
                      "manually, then resume the print.",
                      ctx);
    REQUIRE(e.has_value());
    REQUIRE(e->severity == helix::ErrorSeverity::CRITICAL);
    REQUIRE(e->source == helix::ErrorSource::GENERIC);
    REQUIRE(e->code.empty());
    REQUIRE(e->detail.find("reload filament manually") != std::string::npos);
    REQUIRE(e->detail.size() > 80);
}

TEST_CASE("uncoded !! while paused carries Resume plus a dismiss", "[error-center][classify]") {
    ClassifyContext ctx;
    ctx.is_paused = true;
    auto e = classify("!! Some fault nobody classified", ctx);
    REQUIRE(e.has_value());
    REQUIRE(e->severity == helix::ErrorSeverity::CRITICAL);
    // Attribution is unchanged: these actions belong to no backend. Source stays
    // GENERIC and the title stays empty so modal_title_for() reads "Printer Error".
    REQUIRE(e->source == helix::ErrorSource::GENERIC);
    REQUIRE(e->title.empty());

    REQUIRE(e->recovery_actions.size() == 2);
    REQUIRE(e->recovery_actions[0].label == "Resume");
    REQUIRE(e->recovery_actions[0].gcode == "RESUME");
    // The second action is the way OUT. ActionPromptModal has no intrinsic close
    // affordance, so a lone Resume would trap a user who does not want to resume.
    REQUIRE(e->recovery_actions[1].label == "OK");
    // An EMPTY gcode is the dismiss spelling: the modal closes and sends
    // nothing. create_buttons() never sends the LABEL as a command for a blank
    // gcode, so it need not be a Klipper comment (#1172).
    REQUIRE(e->recovery_actions[1].gcode.empty());

    // Neither button is styled primary: the cause is unknown, so the UI must not
    // visually push the user toward resuming.
    for (const auto& a : e->recovery_actions) {
        REQUIRE(a.style != "primary");
        REQUIRE(a.style.empty()); // neutral, not danger either
    }
}

TEST_CASE("uncoded !! while printing but not paused offers nothing", "[error-center][classify]") {
    // There is nothing to resume while the print is still running, and no
    // filament move belongs on a line whose cause is unknown. Severity is
    // unchanged from the pre-#1152 rule.
    ClassifyContext ctx;
    ctx.is_printing = true;
    auto e = classify("!! Some fault nobody classified", ctx);
    REQUIRE(e.has_value());
    REQUIRE(e->severity == helix::ErrorSeverity::CRITICAL);
    REQUIRE(e->recovery_actions.empty());
}

TEST_CASE("uncoded !! while idle is unchanged by the Resume affordance",
          "[error-center][classify]") {
    ClassifyContext ctx; // neither paused nor printing
    auto e = classify("!! Timer too close", ctx);
    REQUIRE(e.has_value());
    REQUIRE(e->severity == helix::ErrorSeverity::WARNING); // no escalation
    REQUIRE(e->recovery_actions.empty());
    REQUIRE_FALSE(e->sticky);
}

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

TEST_CASE("raw_detail keeps Klipper's wording, worded or not", "[error-center][classify]") {
    // The RPC channel records Klipper's exact string through record_caller_handled(), so the
    // cross-source dedup matches on raw_detail.
    for (const bool worded : {true, false}) {
        CAPTURE(worded);
        const std::string text =
            worded ? "Must home axis first" : "PRINT_START: chamber not at temperature";
        const auto e = classify("!! " + text, ClassifyContext{});
        REQUIRE(e.has_value());
        CHECK(e->raw_detail == text);
        CHECK((e->detail == text) != worded);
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

TEST_CASE("a code key holding a non-table code classifies like an uncoded !!",
          "[error-center][classify][firmware_error_envelope]") {
    ClassifyContext printing;
    printing.is_printing = true;
    auto e = classify(R"(!! {"code":"E0011","msg":"x"})", printing);
    REQUIRE(e.has_value());
    CHECK(e->code == "E0011");
    CHECK(e->source == helix::ErrorSource::GENERIC);
    CHECK(e->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(e->detail == "x");
}

TEST_CASE("Command interrupted is quiet when this host interrupted, a toast otherwise",
          "[error-center][classify][2249]") {
    ClassifyContext ctx;
    ctx.is_printing = true;

    SECTION("our cancel's HEATER_INTERRUPT") {
        ctx.interrupt_requested = true;
        auto e = classify("!! Command interrupted", ctx);
        REQUIRE(e.has_value());
        CHECK(e->severity == helix::ErrorSeverity::INFO);
        CHECK_FALSE(e->sticky);
    }

    SECTION("another client or a macro asked for it") {
        auto e = classify("!! Command interrupted", ctx);
        REQUIRE(e.has_value());
        CHECK(e->severity == helix::ErrorSeverity::WARNING);
        CHECK_FALSE(e->sticky);
        CHECK(e->detail == "Command interrupted");
    }
}

TEST_CASE("non-error line yields nullopt", "[error-center][classify]") {
    ClassifyContext ctx;
    REQUIRE_FALSE(classify("// AFC_Brush: Clean Nozzle", ctx).has_value());
    REQUIRE_FALSE(classify("ok T:210", ctx).has_value());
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

TEST_CASE("a generic !! Warning while printing stays CRITICAL: only a backend that owns the line "
          "downgrades it",
          "[error-center][classify][error_classify]") {
    ClassifyContext ctx;
    ctx.is_printing = true;
    const auto ev = classify("!! Warning: something a Klipper macro printed", ctx);
    REQUIRE(ev.has_value());
    CHECK(ev->severity == ErrorSeverity::CRITICAL);
}
