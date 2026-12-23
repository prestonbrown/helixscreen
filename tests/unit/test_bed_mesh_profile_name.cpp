// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The name check the calibrate, save and rename dialogs share (#1360): an empty field
// must never mean "default".

#include "bed_mesh_profile_name.h"

#include "../catch_amalgamated.hpp"

using helix::ui::bed_mesh::check_profile_name;
using helix::ui::bed_mesh::ProfileNameVerdict;

namespace {
const std::vector<std::string> kStored = {"default", "cold", "PEI Sheet"};
}

TEST_CASE("An empty or blank field is rejected, never turned into 'default'",
          "[bed_mesh][profile_name][1360]") {
    for (const char* raw : {"", " ", "   ", "\t", "\n", " \t \n "}) {
        const auto check = check_profile_name(raw, kStored);
        INFO("raw = '" << raw << "'");
        REQUIRE(check.verdict == ProfileNameVerdict::Empty);
        REQUIRE(check.name.empty());
    }
}

TEST_CASE("A name holding a character Klipper cuts a command at is unusable",
          "[bed_mesh][profile_name]") {
    // Klipper ends a gcode line at ';' before any quoting is read, and a line
    // break starts another command, so neither can reach it inside a name.
    for (const char* raw : {"cold;hot", ";", "a\nb", "a\rb"}) {
        const auto check = check_profile_name(raw, kStored);
        INFO("raw = '" << raw << "'");
        CHECK(check.verdict == ProfileNameVerdict::Unusable);
    }
    // Quoting carries these, so they are ordinary names.
    for (const char* raw : {"PEI Sheet", "a#b", "say \"hi\"", "it's"}) {
        const auto check = check_profile_name(raw, kStored);
        INFO("raw = '" << raw << "'");
        CHECK(check.verdict != ProfileNameVerdict::Unusable);
    }
}

TEST_CASE("Trimming can reveal a clash with a stored profile", "[bed_mesh][profile_name][1360]") {
    // " default " would have been stored as a second, near-invisible profile.
    const auto check = check_profile_name(" default ", kStored);
    REQUIRE(check.verdict == ProfileNameVerdict::Overwrite);
    REQUIRE(check.name == "default");
}

TEST_CASE("Matching is case-sensitive, because Klipper's profile names are",
          "[bed_mesh][profile_name][1360]") {
    // SAVE=Default and SAVE=default are two profiles to Klipper. Calling this a
    // clash would refuse a save the printer would have accepted.
    const auto check = check_profile_name("Default", kStored);
    REQUIRE(check.verdict == ProfileNameVerdict::New);
    REQUIRE(check.name == "Default");
}
