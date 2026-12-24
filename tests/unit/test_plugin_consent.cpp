// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "plugin_consent.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;

namespace {
MenuItemDecl menu_item(const char* id, MenuKind k) {
    MenuItemDecl d;
    d.id = id;
    d.menu = k;
    return d;
}
} // namespace

TEST_CASE("the consent message lists new permissions and ends with the menu targets",
          "[plugin][consent]") {
    Manifest m;
    m.name = "Orca";
    m.version = "1.2.0";
    CHECK(menu_targets_line(m).empty());
    const std::string plain = consent_message(m, {});
    CHECK(plain.find("no special permissions") != std::string::npos);
    CHECK(plain.find("Adds to") == std::string::npos);

    // An update lists only what it adds.
    m.permissions = {Permission::Gcode, Permission::Http};
    const std::string update = consent_message(m, {Permission::Http});
    CHECK(update.find("new permissions") != std::string::npos);
    CHECK(update.find("internet") != std::string::npos);
    CHECK(update.find("full control") == std::string::npos);

    // Each menu once, in menu order.
    m.menu_items = {menu_item("a", MenuKind::FilamentSlot), menu_item("b", MenuKind::PrintFile),
                    menu_item("c", MenuKind::FilamentSlot)};
    CHECK(menu_targets_line(m) == "Adds to: Print details, Filament slot menu");
    m.menu_items.push_back(menu_item("d", MenuKind::Tile));
    m.menu_items.push_back(menu_item("e", MenuKind::Spool));
    const std::string targets =
        "Adds to: Print details, Filament slot menu, Spool menu, Its home tile";
    CHECK(menu_targets_line(m) == targets);

    for (const std::string& msg :
         {consent_message(m, {}), consent_message(m, {Permission::Http})}) {
        CHECK(msg.find("internet") < msg.find(targets));
        CHECK(msg.substr(msg.rfind('\n') + 1) == targets);
    }
}

#endif // HELIX_HAS_PLUGINS
