// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filament_insert_policy.h"

#include <utility>

#include "../catch_amalgamated.hpp"

using helix::FilamentInsertContext;
using helix::should_open_editor_on_insert;

namespace {
FilamentInsertContext insertion() {
    FilamentInsertContext c;
    c.was_present = false;
    c.is_present = true;
    c.setting_enabled = true;
    return c;
}
} // namespace

TEST_CASE("insert policy: only an unguarded empty-to-present edge opens the editor",
          "[filament][insert_policy]") {
    REQUIRE(should_open_editor_on_insert(insertion()));

    using C = FilamentInsertContext;
    const std::pair<const char*, void (*)(C&)> suppressed[] = {
        {"setting off", [](C& c) { c.setting_enabled = false; }},
        {"print active or paused", [](C& c) { c.print_active = true; }},
        {"operation in progress", [](C& c) { c.operation_busy = true; }},
        {"editor already open", [](C& c) { c.editor_open = true; }},
        {"no prior state (startup, reconnect)", [](C& c) { c.was_present = std::nullopt; }},
        {"already present", [](C& c) { c.was_present = true; }},
        {"removal",
         [](C& c) {
             c.was_present = true;
             c.is_present = false;
         }},
        {"no reading now", [](C& c) { c.is_present = std::nullopt; }},
        {"still empty", [](C& c) { c.is_present = false; }},
    };
    for (const auto& [name, change] : suppressed) {
        INFO(name);
        C c = insertion();
        change(c);
        CHECK_FALSE(should_open_editor_on_insert(c));
    }
}

TEST_CASE("insert policy: manual load presence combines the entry and toolhead readings",
          "[filament][insert_policy]") {
    using helix::manual_load_presence;
    REQUIRE(manual_load_presence(1, 0) == true);
    REQUIRE(manual_load_presence(0, 1) == true);
    REQUIRE(manual_load_presence(-1, 1) == true);
    REQUIRE(manual_load_presence(0, -1) == false);
    REQUIRE(manual_load_presence(0, 0) == false);
    REQUIRE_FALSE(manual_load_presence(-1, -1).has_value());
}

TEST_CASE("insert policy: a lane's tag reader settles who identifies the spool",
          "[filament][insert_policy][entry_sensor]") {
    using helix::InsertEditorAction;
    using helix::InsertIdentity;
    using helix::lane_insert_action;
    SECTION("at the insert edge") {
        // No reader on the lane: the edge alone decides.
        CHECK(lane_insert_action(InsertIdentity::NotRead, false) == InsertEditorAction::Open);
        // The reader has not answered yet: hold the edge for its verdict.
        CHECK(lane_insert_action(InsertIdentity::Pending, false) == InsertEditorAction::Wait);
        // Answered in the same frame.
        CHECK(lane_insert_action(InsertIdentity::FromTag, false) == InsertEditorAction::Ignore);
        CHECK(lane_insert_action(InsertIdentity::NoTag, false) == InsertEditorAction::Open);
    }
    SECTION("while an edge waits on the reader") {
        CHECK(lane_insert_action(InsertIdentity::Pending, true) == InsertEditorAction::Wait);
        // The tag named the spool: nothing to ask.
        CHECK(lane_insert_action(InsertIdentity::FromTag, true) == InsertEditorAction::Ignore);
        // The reader found no tag: the person identifies it.
        CHECK(lane_insert_action(InsertIdentity::NoTag, true) == InsertEditorAction::Open);
        // The backend dropped the insert (a firmware feed, the spool left).
        CHECK(lane_insert_action(InsertIdentity::NotRead, true) == InsertEditorAction::Ignore);
    }
}
