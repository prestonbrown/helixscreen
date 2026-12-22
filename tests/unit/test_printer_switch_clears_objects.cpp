// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_switch_clears_objects.cpp
 * @brief exclude_object state is dropped when the active printer changes
 *
 * Run with: ./build/bin/helix-tests "[exclude_object][printer_switch]"
 *
 * PrinterState outlives every printer switch, and a status frame refreshes exclude_object
 * state only when it carries the object, so the switch itself clears it, through the
 * PrinterCacheRegistry invalidator.
 */

#include "../lvgl_ui_test_fixture.h"
#include "printer_cache_registry.h"
#include "printer_excluded_objects_state.h"
#include "printer_state.h"

#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

/// Two objects with geometry, one of them excluded and one printing — the state a
/// printer mid-print leaves behind.
void seed_two_objects(helix::PrinterExcludedObjectsState& eo) {
    std::vector<helix::PrinterExcludedObjectsState::ObjectInfo> objects = {
        {"benchy", {100.0f, 100.0f}, {80.0f, 80.0f}, {120.0f, 120.0f}, {}, true, true},
        {"cube", {200.0f, 150.0f}, {180.0f, 130.0f}, {220.0f, 170.0f}, {}, true, true},
    };
    eo.set_defined_objects_with_geometry(objects);
    eo.set_excluded_objects({"benchy"});
    eo.set_current_object("cube");
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "switching printers clears every exclude_object field",
                 "[exclude_object][printer_switch]") {
    auto* eo = &state().excluded_objects_state();
    seed_two_objects(*eo);
    REQUIRE(eo->has_objects());
    REQUIRE(eo->get_object_geometry("benchy").has_value());
    auto defined_version = [eo] {
        return lv_subject_get_int(eo->get_defined_objects_version_subject());
    };
    auto excluded_version = [eo] {
        return lv_subject_get_int(eo->get_excluded_objects_version_subject());
    };
    const int defined_before = defined_version();
    const int excluded_before = excluded_version();

    // The real path PrinterSession::switch_printer() takes.
    helix::PrinterCacheRegistry::instance().invalidate_all();

    CHECK(eo->get_defined_objects().empty());
    CHECK(eo->get_excluded_objects().empty());
    CHECK(eo->get_current_object().empty());
    CHECK_FALSE(eo->has_objects());
    // Geometry is a separate map from the name list, and the map view draws from it.
    CHECK_FALSE(eo->get_object_geometry("benchy").has_value());
    CHECK_FALSE(eo->get_object_geometry("cube").has_value());
    // Without a version bump the map view keeps drawing the old objects.
    CHECK(defined_version() > defined_before);
    CHECK(excluded_version() > excluded_before);

    // A switch with nothing to clear wakes no observer.
    const int defined_after = defined_version();
    helix::PrinterCacheRegistry::instance().invalidate_all();
    CHECK(defined_version() == defined_after);
}

TEST_CASE_METHOD(LVGLUITestFixture, "an excluded-object set bumps its version only when it changes",
                 "[exclude_object][excluded_objects]") {
    auto& eo = state().excluded_objects_state();
    lv_subject_t* version = eo.get_excluded_objects_version_subject();
    const int start = lv_subject_get_int(version);

    eo.set_excluded_objects({"Part_1"});
    CHECK(lv_subject_get_int(version) == start + 1);

    // An identical set, even a fresh container, wakes no observer.
    eo.set_excluded_objects({"Part_1"});
    CHECK(lv_subject_get_int(version) == start + 1);

    // Adding, removing and replacing each count as a change.
    eo.set_excluded_objects({"Part_1", "Part_2"});
    CHECK(lv_subject_get_int(version) == start + 2);
    eo.set_excluded_objects({"Part_2"});
    CHECK(lv_subject_get_int(version) == start + 3);
    eo.set_excluded_objects({"NewObject_A", "NewObject_B"});
    CHECK(lv_subject_get_int(version) == start + 4);
}
