// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The Print Status tile never draws past its card. Every span the grid offers
// at the test display is built from the real XML, laid out in both states, and
// every part left showing must sit inside the card's content box. The decision
// header is tested against synthetic sizes; this is the same rule measured on
// what the theme actually draws.

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/job_queue_state_test_access.h"
#include "../test_helpers/job_queue_subjects_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "panel_widget_size.h"
#include "print_start_phase.h"
#include "printer_capabilities_state.h"
#include "printer_excluded_objects_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/print_status_widget.h"

#include <cstdlib>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

bool shown(lv_obj_t* obj, lv_obj_t* root) {
    for (lv_obj_t* o = obj; o && o != root; o = lv_obj_get_parent(o)) {
        if (lv_obj_is_hidden(o))
            return false;
    }
    return true;
}

/// The first shown descendant of @p root drawn outside its content box, named
/// with how far; empty when everything fits.
std::string first_overrun(lv_obj_t* root) {
    lv_area_t box;
    lv_obj_get_content_coords(root, &box);
    std::string found;
    const auto walk = [&](auto&& self, lv_obj_t* obj) -> void {
        const uint32_t n = lv_obj_get_child_count(obj);
        for (uint32_t i = 0; i < n && found.empty(); ++i) {
            lv_obj_t* child = lv_obj_get_child(obj, static_cast<int32_t>(i));
            if (!shown(child, root))
                continue;
            lv_area_t a;
            lv_obj_get_coords(child, &a);
            // One pixel of rounding either way is the grid's, not the tile's.
            if (a.x1 < box.x1 - 1 || a.y1 < box.y1 - 1 || a.x2 > box.x2 + 1 || a.y2 > box.y2 + 1) {
                const char* name = lv_obj_get_name(child);
                found = std::string(name ? name : "(unnamed)") + " at " +
                        std::to_string(a.x1 - box.x1) + "," + std::to_string(a.y1 - box.y1) +
                        " to " + std::to_string(a.x2 - box.x1) + "," +
                        std::to_string(a.y2 - box.y1) + " in a " +
                        std::to_string(box.x2 - box.x1 + 1) + "x" +
                        std::to_string(box.y2 - box.y1 + 1) + " box";
                return;
            }
            self(self, child);
        }
    };
    walk(walk, root);
    return found;
}

/// A printer that can skip objects, printing three of them; or neither.
void set_skippable_objects(bool on) {
    auto& state = get_printer_state();
    lv_subject_set_int(state.capabilities_state().subject(Capability::HasExcludeObject),
                       on ? 1 : 0);
    if (on)
        state.excluded_objects_state().set_defined_objects({"A", "B", "C"});
    else
        state.excluded_objects_state().clear_objects();
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "print status tile draws inside its card at every span",
                 "[print_status_widget][layout][fit][slow]") {
    // [slow]: one full XML layout per span and state, a few hundred of them.
    const UiBreakpoint bp = widget_size::current_breakpoint();
    const float track = static_cast<float>(GridLayout::GRID_CELL[to_int(bp)]);
    const int gutter = GridLayout::gutter_px();

    // A job waits in the queue, so every state may also show the up-next row.
    JobQueueState jqs(nullptr, nullptr);
    ScopedJobQueueSubjects subject_guard;
    jqs.init_subjects();
    JobQueueStateTestAccess::deliver_status(jqs, status_with(2));

    PrintStatusWidget widget(PrintStatusWidget::kWidgetId);
    std::vector<const char*> attrs = widget.component_attrs();
    lv_obj_t* comp = static_cast<lv_obj_t*>(
        lv_xml_create(test_screen(), "panel_widget_print_status", attrs.data()));
    REQUIRE(comp != nullptr);
    widget.attach_tile(comp, test_screen());

    struct Case {
        const char* name;
        PrintJobState wire;
        PrintStartPhase phase;
        bool objects; ///< a print with objects to skip: Skip joins Pause and Stop
    };
    // Preparing shows the phase bar and a message long enough to wrap where the
    // tile is narrow; paused adds the badge beside the name.
    const Case cases[] = {
        {"idle", PrintJobState::STANDBY, PrintStartPhase::IDLE, false},
        {"printing", PrintJobState::PRINTING, PrintStartPhase::IDLE, false},
        {"printing objects", PrintJobState::PRINTING, PrintStartPhase::IDLE, true},
        {"paused", PrintJobState::PAUSED, PrintStartPhase::IDLE, true},
        {"preparing", PrintJobState::PRINTING, PrintStartPhase::HEATING_NOZZLE, false},
    };

    int checked = 0;
    int refused = 0;
    std::string overrun;
    for (const Case& c : cases) {
        helix::test::set_wire_state(get_printer_state(), c.wire);
        get_printer_state().print_state().set_print_start_state(
            c.phase, "Heating the nozzle and the bed to print temperature", 40);
        set_skippable_objects(c.objects);
        for (int cols = 2; cols <= 16 && overrun.empty(); ++cols) {
            for (int rows = 2; rows <= 10 && overrun.empty(); ++rows) {
                const int w = static_cast<int>(grid_track_extent(track, gutter, cols));
                const int h = static_cast<int>(grid_track_extent(track, gutter, rows));
                if (!widget.fits_at(w, h)) {
                    ++refused;
                    continue;
                }
                lv_obj_set_size(comp, w, h);
                widget.notify_size_changed(cols, rows, w, h);
                process_lvgl(5);
                lv_obj_update_layout(comp);
                ++checked;
                const std::string where = first_overrun(comp);
                if (!where.empty()) {
                    overrun = std::string(c.name) + " " + std::to_string(cols) + "x" +
                              std::to_string(rows) + " tracks: " + where;
                    // The rotating tip is drawn at random: name the one that overran.
                    if (lv_obj_t* tip = lv_obj_find_by_name(comp, "status_text_label"))
                        overrun += std::string(" (tip \"") + lv_label_get_text(tip) + "\")";
                }
            }
        }
    }
    get_printer_state().print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
    set_skippable_objects(false);
    widget.detach_tile();
    lv_obj_delete(comp);

    // The sweep reached both refused and accepted sizes, so it measured something.
    CHECK(refused > 0);
    CHECK(checked > 250);
    CHECK(overrun == std::string{});
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "print status tile: Pause, Stop and Skip share the row side by side",
                 "[print_status_widget][layout][fit]") {
    PrintStatusWidget widget(PrintStatusWidget::kWidgetId);
    std::vector<const char*> attrs = widget.component_attrs();
    lv_obj_t* comp = static_cast<lv_obj_t*>(
        lv_xml_create(test_screen(), "panel_widget_print_status", attrs.data()));
    REQUIRE(comp != nullptr);
    widget.attach_tile(comp, test_screen());
    helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_obj_set_size(comp, 460, 230);
    widget.notify_size_changed(8, 4, 460, 230);
    process_lvgl(5);
    lv_obj_update_layout(comp);
    REQUIRE(widget.verdict().show_controls);

    lv_obj_t* pause = lv_obj_find_by_name(comp, "btn_primary");
    lv_obj_t* stop = lv_obj_find_by_name(comp, "btn_stop");
    REQUIRE(pause != nullptr);
    REQUIRE(stop != nullptr);
    lv_area_t p;
    lv_area_t s;
    lv_obj_get_coords(pause, &p);
    lv_obj_get_coords(stop, &s);
    // One row, Stop after Pause, each taking about half of it.
    CHECK(p.y1 == s.y1);
    CHECK(p.x2 < s.x1);
    CHECK(lv_area_get_width(&p) > 460 / 3);
    CHECK(lv_area_get_width(&s) > 460 / 3);
    lv_obj_t* skip = lv_obj_find_by_name(comp, "btn_skip");
    REQUIRE(skip != nullptr);
    CHECK(lv_obj_is_hidden(skip));

    // A print with objects to skip: Skip joins them, three equal buttons in one row.
    set_skippable_objects(true);
    process_lvgl(5);
    lv_obj_update_layout(comp);
    REQUIRE_FALSE(lv_obj_is_hidden(skip));
    lv_area_t k;
    lv_obj_get_coords(pause, &p);
    lv_obj_get_coords(stop, &s);
    lv_obj_get_coords(skip, &k);
    CHECK(k.y1 == p.y1);
    CHECK(p.x2 < s.x1);
    CHECK(s.x2 < k.x1);
    CHECK(std::abs(lv_area_get_width(&k) - lv_area_get_width(&p)) <= 1);
    CHECK(std::abs(lv_area_get_width(&s) - lv_area_get_width(&p)) <= 1);
    set_skippable_objects(false);

    widget.detach_tile();
    lv_obj_delete(comp);
}
