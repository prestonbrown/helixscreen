// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "afc_defaults.h"

#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;

TEST_CASE("AFC default sections and actions are consistent", "[defaults][afc]") {
    std::set<std::string> sections;
    for (const auto& s : afc_default_sections()) {
        INFO("section: " << s.id);
        CHECK(sections.insert(s.id).second);
    }

    std::set<std::string> actions;
    for (const auto& a : afc_default_actions()) {
        INFO("action: " << a.id);
        CHECK(actions.insert(a.id).second);
        CHECK(sections.count(a.section) == 1);
        if (a.type == ActionType::SLIDER) {
            CHECK(a.min_value < a.max_value);
            CHECK(a.current_value.has_value());
        }
    }
}
