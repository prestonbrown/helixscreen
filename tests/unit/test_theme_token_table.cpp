// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Parity gate: the generated table must be indistinguishable from the live
// runtime scan over the real ui_xml/. A failure here means ui_xml tokens
// changed without regenerating — run: make regen-tokens
#include "theme_manager.h"
#include "theme_token_table.h"

#include "../catch_amalgamated.hpp"

static const char* kTypes[] = {"color", "px", "string"};
static const char* kSuffixes[] = {"_light",  "_dark",  "_micro",  "_tiny",   "_small",
                                  "_medium", "_large", "_xlarge", "_xxlarge"};

TEST_CASE("token table matches runtime scan (element and suffix maps)", "[theme][tokens]") {
    // Fail loudly if HELIX_TOKEN_TABLE leaked into the test environment: the
    // "scanned" side would hit the fast path too and compare the table with itself.
    REQUIRE_FALSE(helix::theme_tokens::enabled());
    for (const char* type : kTypes) {
        INFO("type=" << type << " — if this fails, run: make regen-tokens");
        REQUIRE(helix::theme_tokens::for_element(type) ==
                theme_manager_parse_all_xml_for_element("ui_xml", type));
        for (const char* suffix : kSuffixes) {
            INFO("suffix=" << suffix);
            REQUIRE(helix::theme_tokens::for_suffix(type, suffix) ==
                    theme_manager_parse_all_xml_for_suffix("ui_xml", type, suffix));
        }
    }
}

TEST_CASE("the table answers only covered types in the canonical dir", "[theme][tokens]") {
    // enabled() is false in every test build, so the guard is only reachable
    // through the pure predicate.
    using helix::theme_tokens::answers_from_table;
    const char* canonical = "ui_xml";
    for (const char* type : kTypes) {
        INFO("type=" << type);
        REQUIRE(helix::theme_tokens::covers(type));
        REQUIRE(answers_from_table(true, type, canonical, canonical));
    }
    // ui_xml defines these and the generator does not emit them: a scan is the
    // only source of an answer.
    for (const char* type : {"str", "int", "percentage"}) {
        INFO("type=" << type);
        REQUIRE_FALSE(helix::theme_tokens::covers(type));
        REQUIRE_FALSE(answers_from_table(true, type, canonical, canonical));
        REQUIRE_FALSE(theme_manager_parse_all_xml_for_element("ui_xml", type).empty());
    }
    // FIXED_TMP_OK: read-only input: the directory is scanned and holds nothing
    REQUIRE_FALSE(answers_from_table(true, "color", "/tmp/some-other-dir", canonical));
    REQUIRE_FALSE(answers_from_table(false, "color", canonical, canonical));
}
