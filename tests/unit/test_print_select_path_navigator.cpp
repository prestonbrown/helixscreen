// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_select_path_navigator.h"

#include "../catch_amalgamated.hpp"

using helix::ui::PrintSelectPathNavigator;

TEST_CASE("[PathNavigator] walks down and up the folders") {
    PrintSelectPathNavigator nav;
    auto at = [&nav](const std::string& path) {
        CHECK(nav.current_path() == path);
        CHECK(nav.is_at_root() == path.empty());
    };
    at("");
    nav.navigate_to("a");
    at("a");
    nav.navigate_to("b");
    at("a/b");
    nav.navigate_up();
    at("a");
    nav.navigate_up();
    at("");
    nav.navigate_up();
    at("");
    nav.navigate_to("a");
    nav.navigate_to("b");
    nav.reset();
    at("");
}
