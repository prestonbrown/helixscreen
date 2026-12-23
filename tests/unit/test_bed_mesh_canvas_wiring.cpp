// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// BedMeshPanel::canvas_ survives the in-place rebuild an orientation flip makes of
// overlay_content (#1229): the old widgets are deleted async, so a late delete must not
// clear a canvas_ already rewired. Hand-built trees stand in for the XML.

#include "ui_panel_bed_mesh.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/bed_mesh_panel_test_access.h"
#include "ui/ui_widget_helpers.h"

#include "../catch_amalgamated.hpp"

using helix::ui::BedMeshPanelTestAccess;

namespace {

lv_obj_t* make_named(lv_obj_t* parent, const char* name) {
    lv_obj_t* obj = lv_obj_create(parent);
    lv_obj_set_name(obj, name);
    return obj;
}

bool has_event_cb(lv_obj_t* obj, lv_event_cb_t cb) {
    for (uint32_t i = 0; i < lv_obj_get_event_count(obj); ++i) {
        if (lv_event_dsc_get_cb(lv_obj_get_event_dsc(obj, i)) == cb) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a STALE canvas's delete does not clobber an already-rewired canvas_",
                 "[bed_mesh][canvas][1229]") {
    // TEST_MIRROR_OK: the re-wire itself is NOT reimplemented — every wire below
    // goes through BedMeshPanelTestAccess::wire(), i.e. the production
    // wire_canvas_and_content() that rewire_after_orientation_flip() calls. Only
    // the surrounding XML <if> rebuild is staged by hand, since it needs a live
    // overlay_root_ + Moonraker API.
    // Mirrors what a real orientation flip does: rewire_after_orientation_flip()
    // re-wires canvas_ to a brand-new widget SYNCHRONOUSLY (LVGL's FIFO
    // observer order guarantees this runs right after the XML <if>'s own
    // rebuild), but the OLD canvas's condemned-sink deletion is asynchronous
    // and lands on a LATER tick. That late delete must leave the CURRENT,
    // perfectly valid canvas_ alone.
    BedMeshPanel panel;
    lv_obj_t* content_a = make_named(test_screen(), "overlay_content");
    lv_obj_t* old_canvas = make_named(content_a, "bed_mesh_canvas");
    REQUIRE(BedMeshPanelTestAccess::wire(panel, content_a));
    REQUIRE(BedMeshPanelTestAccess::canvas(panel) == old_canvas);

    // Simulate the rebuild: a fresh overlay_content/bed_mesh_canvas pair, as
    // xml_frag_expand builds for the other <if> branch, wired the same way
    // rewire_after_orientation_flip() does.
    lv_obj_t* content_b = make_named(test_screen(), "overlay_content");
    lv_obj_t* new_canvas = make_named(content_b, "bed_mesh_canvas");
    REQUIRE(BedMeshPanelTestAccess::wire(panel, content_b));
    REQUIRE(BedMeshPanelTestAccess::canvas(panel) == new_canvas);

    // The OLD canvas's delete arrives late (as it would from the condemned
    // sink's async delete) - it must not affect the already-rewired canvas_.
    lv_obj_delete(old_canvas);
    CHECK(BedMeshPanelTestAccess::canvas(panel) == new_canvas);

    // Sanity: the NEW (current) canvas's own delete still correctly nulls it.
    lv_obj_delete(new_canvas);
    CHECK(BedMeshPanelTestAccess::canvas(panel) == nullptr);

    lv_obj_delete(content_a);
    lv_obj_delete(content_b);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a wired overlay_content outliving the panel keeps no callback into it",
                 "[bed_mesh][canvas][1229]") {
    // wire_canvas_and_content() registers on_content_size_changed with
    // user_data=this. Whenever overlay_content outlives the panel, that
    // registration is a dangling `this`: the next layout pass to resize the
    // widget calls apply_portrait_canvas_height() on freed memory, reads
    // overlay_root_ out of it, and writes through whatever that garbage
    // resolves to — heap corruption that detonates far from here.
    // overlay_root_ is null on every path that wires without create() and on
    // any teardown that clears the root first, so the destructor cannot find
    // the registration through it.
    lv_obj_t* content = make_named(test_screen(), "overlay_content");
    make_named(content, "bed_mesh_canvas");

    {
        BedMeshPanel panel;
        REQUIRE(BedMeshPanelTestAccess::wire(panel, content));
        REQUIRE(has_event_cb(content, BedMeshPanelTestAccess::content_size_changed_cb()));
    } // panel destroyed; content deliberately outlives it

    CHECK_FALSE(has_event_cb(content, BedMeshPanelTestAccess::content_size_changed_cb()));
}
