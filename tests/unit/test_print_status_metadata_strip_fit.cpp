// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_metadata_strip_fit.cpp
 * @brief The metadata strip's rows must degrade when their labels do not fit.
 *
 * LVGL computes a space_between row's inter-item gap as
 * (row_width - content_width) / (n-1) with no clamp at zero (lv_flex.c
 * place_content), so a row whose items are together wider than it gets a
 * negative gap and adjacent items render on top of each other. On a K2 Plus
 * (800x480) mid-print the layer/objects/filament row is 363px and "Layer 474 /
 * 1334 (55.4mm)" + "12 of 12 objects" + "92.6m used" would measure 393px, so
 * each pair would overlap by 15px.
 *
 * The strip (print_status_preview_card.xml) is icon clusters over bare values
 * (language-neutral widths), with the layer cluster growing and dotting as the
 * overflow floor. The
 * contract these tests pin: no cluster ever starts before its left neighbor
 * ends, whatever the data, and an overflowing layer value yields instead of
 * interpenetrating. The strings below mirror that print at this fixture's
 * 800x480.
 *
 * The strip's time line (print_status_strip.xml) has the same class of
 * hazard: the times sit at the line's right edge, and the finish time takes
 * only what the other times leave and dots, so a long elapsed/remaining pair
 * shrinks it instead of pushing the elapsed time past the progress block.
 */

#include "ui_panel_print_status.h"

#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"

using helix::ui::UpdateQueue;

#include "ui_breakpoint.h"

#include "../lvgl_ui_test_fixture.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"

#include <cstdlib>
#include <lvgl.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// Owns a real PrintStatusPanel built from production XML (same shape as
/// test_print_status_header_action_button.cpp's fixture).
///
/// A local PrintStatusPanel whose destructor runs leaves its helix-xml
/// subject registrations dangling for the rest of the process. Poking
/// production's process-lifetime singleton re-registers every name against
/// stable storage, healing the entries this fixture's teardown dangles.
struct MetadataStripFixture : public LVGLUITestFixture {
    MetadataStripFixture() {
        heal_global_print_status_panel_subjects();
        panel_ = std::make_unique<PrintStatusPanel>(state(), nullptr);
        panel_->init_subjects();
        root_ = panel_->create(test_screen());
    }

    ~MetadataStripFixture() override {
        if (eta_saved_) {
            if (lv_subject_t* subject = lv_xml_get_subject(nullptr, "print_eta")) {
                lv_subject_set_string(subject, saved_eta_.c_str());
            }
        }
        if (root_ && helix::test::widget_in_tree(root_)) {
            lv_obj_delete(root_);
        }
        root_ = nullptr;
        UpdateQueue::instance().drain();
        panel_.reset();
        UpdateQueue::instance().drain();
        heal_global_print_status_panel_subjects();
    }

    lv_obj_t* label(const char* name) const {
        lv_obj_t* found = lv_obj_find_by_name(root_, name);
        REQUIRE(found != nullptr);
        return found;
    }

    /// Right edge of a widget in its parent's content coordinates, where all
    /// row siblings are directly comparable.
    static int right_edge(const lv_obj_t* w) {
        return lv_obj_get_x(w) + lv_obj_get_width(w);
    }

    /// Screen-absolute edges, comparable across different parents.
    static int right_edge_screen(const lv_obj_t* w) {
        lv_area_t a;
        lv_obj_get_coords(w, &a);
        return a.x2;
    }

    static int left_edge_screen(const lv_obj_t* w) {
        lv_area_t a;
        lv_obj_get_coords(w, &a);
        return a.x1;
    }

    /// The unwrapped width of `text` in the label's font.
    static int32_t text_width(lv_obj_t* label, const char* text) {
        lv_point_t size;
        lv_text_get_size(&size, text, lv_obj_get_style_text_font(label, LV_PART_MAIN),
                         lv_obj_get_style_text_letter_space(label, LV_PART_MAIN), 0, LV_COORD_MAX,
                         LV_TEXT_FLAG_NONE);
        return size.x;
    }

    static lv_area_t area_of(const lv_obj_t* w) {
        lv_area_t a;
        lv_obj_get_coords(w, &a);
        return a;
    }

    /// The box a widget's background draws in: its coords grown by its
    /// transform width and height.
    static lv_area_t drawn_area(lv_obj_t* w) {
        lv_area_t a = area_of(w);
        lv_area_increase(&a, lv_obj_get_style_transform_width(w, LV_PART_MAIN),
                         lv_obj_get_style_transform_height(w, LV_PART_MAIN));
        return a;
    }

    /// The finish time is shown by a label and measured by an invisible copy,
    /// both bound to print_eta, so a case sets the subject, not one label.
    /// The fixture puts the original back.
    void set_eta(const char* text) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, "print_eta");
        REQUIRE(subject != nullptr);
        if (!eta_saved_) {
            const char* now = lv_subject_get_string(subject);
            saved_eta_ = now ? now : "";
            eta_saved_ = true;
        }
        lv_subject_set_string(subject, text);
    }

    void heal_global_print_status_panel_subjects() {
        auto& global = get_global_print_status_panel();
        if (!global.are_subjects_initialized()) {
            global.init_subjects();
        }
    }

    std::unique_ptr<PrintStatusPanel> panel_;
    lv_obj_t* root_ = nullptr;
    std::string saved_eta_;
    bool eta_saved_ = false;
};

} // namespace

TEST_CASE_METHOD(MetadataStripFixture,
                 "Metadata strip: long texts never overlap or leave the block",
                 "[print_status][metadata_strip]") {
    lv_obj_t* layer = label("layer_progress_label");
    lv_obj_t* objects = label("objects_count_label");
    lv_obj_t* filament = label("filament_used_label");
    // The row's flex behavior is under test, not the binding that shows the objects cluster.
    lv_obj_t* objects_cluster = label("objects_cluster");
    lv_obj_set_hidden(objects_cluster, false);
    lv_label_set_text(layer, "474 / 1334 · 55.4mm");
    lv_label_set_text(objects, "12/12");
    lv_label_set_text(filament, "92.6m");

    // A multi-day print's time line.
    lv_obj_t* elapsed = label("print_elapsed");
    lv_obj_t* eta = label("print_eta");
    lv_obj_t* line = label("ps_strip_print_line");
    lv_label_set_text(elapsed, "2d 16h 03m");
    lv_label_set_text(label("print_remaining"), "2d 08h 26m");
    set_eta("(~10:06 PM +1d)");
    lv_obj_update_layout(root_);

    REQUIRE(left_edge_screen(objects_cluster) >= right_edge_screen(layer));
    REQUIRE(left_edge_screen(filament) >= right_edge_screen(objects));
    // The eta yields: it ends before the elapsed time, which ends inside the line.
    REQUIRE(lv_obj_get_width(line) > 0);
    REQUIRE(right_edge_screen(eta) <= left_edge_screen(elapsed));
    REQUIRE(right_edge_screen(elapsed) <= right_edge_screen(line));
    CHECK(lv_obj_get_width(eta) < lv_obj_get_width(label("print_eta_measure")));

    // An overflowing layer value dots. A dotted label rewrites its own text, so the full
    // width is measured from the string that was set.
    const char* overflowing = "474 / 13340 · 554.4mm plus a pathological tail";
    lv_label_set_text(layer, overflowing);
    lv_obj_update_layout(root_);
    REQUIRE(lv_label_get_long_mode(layer) == LV_LABEL_LONG_MODE_DOTS);
    REQUIRE(lv_obj_get_width(layer) < text_width(layer, overflowing));
    REQUIRE(left_edge_screen(filament) >= right_edge_screen(objects));
}

TEST_CASE_METHOD(MetadataStripFixture,
                 "Strip: micro and tiny give the layer count the filament's room and drop elapsed",
                 "[print_status][metadata_strip][micro_declutter]") {
    lv_subject_t* breakpoint = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(breakpoint != nullptr);
    const int32_t original = lv_subject_get_int(breakpoint);
    REQUIRE(original == to_int(UiBreakpoint::Medium));

    lv_obj_t* filament = label("filament_cluster");
    lv_obj_t* layer = label("layer_progress_label");
    lv_obj_t* elapsed = label("print_elapsed");
    lv_obj_t* eta = label("print_eta");
    lv_obj_t* toggle = label("btn_view_toggle");
    lv_obj_t* hint = label("layer_pause_hint");
    lv_obj_t* count = label("layer_count");
    lv_label_set_text(label("filament_used_label"), "92.6m");
    // Shown directly: their placement is under test, not the bindings that show them.
    lv_obj_set_hidden(label("preview_corner_buttons"), false);
    lv_obj_set_hidden(toggle, false);
    lv_obj_set_hidden(hint, false);
    lv_label_set_text(layer, "9 / 240");
    const char* touch_min_text = lv_xml_get_const(nullptr, "touch_target_min");
    REQUIRE(touch_min_text != nullptr);
    const int32_t touch_min = std::atoi(touch_min_text);

    // A finish time that fits shows whole after it shrinks and grows again.
    for (const char* text : {"(~10:06 PM)", "(~1 PM)", "(~10:06 PM)"}) {
        set_eta(text);
        lv_obj_update_layout(root_);
        CAPTURE(text);
        CHECK(lv_obj_get_width(eta) == lv_obj_get_width(label("print_eta_measure")));
    }
    CHECK_FALSE(lv_obj_is_hidden(filament));
    CHECK_FALSE(lv_obj_is_hidden(label("elapsed_icon")));
    CHECK_FALSE(lv_obj_is_hidden(elapsed));
    const lv_area_t toggle_at_medium = drawn_area(toggle);
    const int32_t toggle_medium = lv_area_get_width(&toggle_at_medium);
    const int32_t count_width_medium = lv_obj_get_width(count);

    for (const UiBreakpoint cramped : {UiBreakpoint::Micro, UiBreakpoint::Tiny}) {
        lv_subject_set_int(breakpoint, to_int(cramped));
        lv_obj_update_layout(root_);
        CAPTURE(to_int(cramped));
        CHECK(lv_obj_is_hidden(filament));
        CHECK(lv_obj_is_hidden(label("elapsed_icon")));
        CHECK(lv_obj_is_hidden(elapsed));
        CHECK(lv_obj_get_width(count) > count_width_medium);

        // The corner toggle draws smaller and still takes taps across a touch target.
        const lv_area_t drawn = drawn_area(toggle);
        lv_area_t hit;
        lv_obj_get_click_area(toggle, &hit);
        CHECK(lv_area_get_width(&drawn) < toggle_medium);
        CHECK(lv_area_get_width(&hit) >= touch_min);
        CHECK(lv_area_get_height(&hit) >= touch_min);

        // The pause glyph follows the count's text.
        CHECK(left_edge_screen(hint) > right_edge_screen(layer));
        CHECK(right_edge_screen(hint) < right_edge_screen(count));
    }

    // A count too long for its box ends in dots, and the glyph stays inside the box.
    lv_subject_set_int(breakpoint, to_int(UiBreakpoint::Micro));
    const char* overflowing = "474 / 13340 · 554.4mm plus a pathological tail";
    lv_label_set_text(layer, overflowing);
    lv_obj_update_layout(root_);
    CHECK(lv_obj_get_width(layer) < text_width(layer, overflowing));
    CHECK(left_edge_screen(hint) > right_edge_screen(layer));
    CHECK(right_edge_screen(hint) <= right_edge_screen(count));

    lv_subject_set_int(breakpoint, to_int(UiBreakpoint::Small));
    lv_obj_update_layout(root_);
    CHECK_FALSE(lv_obj_is_hidden(filament));
    CHECK_FALSE(lv_obj_is_hidden(elapsed));
    const lv_area_t toggle_small = drawn_area(toggle);
    CHECK(lv_area_get_width(&toggle_small) == toggle_medium);

    lv_subject_set_int(breakpoint, original);
}

namespace {

/// Sets the named int subjects for one case and restores them on scope exit.
class SubjectValues {
  public:
    void set(const char* name, int32_t value) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        saved_.emplace_back(subject, lv_subject_get_int(subject));
        lv_subject_set_int(subject, value);
    }
    ~SubjectValues() {
        for (auto it = saved_.rbegin(); it != saved_.rend(); ++it) {
            lv_subject_set_int(it->first, it->second);
        }
    }

  private:
    std::vector<std::pair<lv_subject_t*, int32_t>> saved_;
};

} // namespace

TEST_CASE_METHOD(MetadataStripFixture, "Strip: the filament line shows only what a user can act on",
                 "[print_status][metadata_strip][micro_declutter]") {
    struct Row {
        const char* name;
        std::vector<std::pair<const char*, int>> set;
        std::vector<const char*> shown, hidden;
    };
    const char* line = "filament_ams_status_row";
    const char* glyph = "filament_status_row";
    const char* lane = "ams_status_row";
    const char* changes = "toolchange_status";
    const char* next = "toolchange_next";
    const char* total = "toolchange_count";
    const int micro = to_int(UiBreakpoint::Micro);
    const int tiny = to_int(UiBreakpoint::Tiny);
    const int small = to_int(UiBreakpoint::Small);
    const std::pair<const char*, int> no_ams{"ams_slot_count", 0};
    const std::pair<const char*, int> ams{"ams_slot_count", 4};
    const std::pair<const char*, int> tool{"ams_current_tool", 0};
    const std::pair<const char*, int> named{"ams_current_has_material", 1};
    const std::pair<const char*, int> sensor{"filament_sensor_count", 1};
    const std::pair<const char*, int> no_sensor{"filament_sensor_count", 0};
    const std::pair<const char*, int> loaded{"filament_runout_scoped", 1};
    const std::pair<const char*, int> counting{"toolchange_visible", 1};
    const std::pair<const char*, int> to_next{"toolchange_next_shown", 1};
    const Row rows[] = {
        {"a lone loaded glyph", {no_ams, sensor, loaded}, {}, {line}},
        {"runout", {no_ams, sensor, {"filament_runout_scoped", 0}}, {line, glyph}, {}},
        {"sensor disabled", {no_ams, sensor, {"filament_runout_scoped", 2}}, {line, glyph}, {}},
        {"an unnamed lane",
         {ams, tool, sensor, loaded, {"ams_current_has_material", 0}},
         {},
         {line}},
        {"a named lane", {ams, tool, sensor, loaded, named}, {line, lane}, {glyph}},
        {"a tool change count", {no_ams, no_sensor, counting}, {line}, {}},
        {"nothing at all", {no_ams, no_sensor, {"toolchange_next_shown", 0}}, {}, {line, changes}},
        // No "N / M" without a total: the target stands in its place.
        {"a change with no total", {no_ams, no_sensor, to_next}, {line, changes, next}, {total}},
        {"a change with a total", {no_ams, no_sensor, to_next, counting}, {total, next}, {}},
        {"lane and count", {ams, tool, named, counting}, {changes}, {}},
        {"micro drops the count",
         {ams, tool, named, counting, {"ui_breakpoint", micro}},
         {lane},
         {changes}},
        {"tiny drops the count",
         {ams, tool, named, counting, {"ui_breakpoint", tiny}},
         {lane},
         {changes}},
        {"small keeps the count",
         {ams, tool, named, counting, {"ui_breakpoint", small}},
         {changes},
         {}},
        {"count alone", {no_ams, sensor, loaded, counting}, {line}, {}},
        {"count alone, micro",
         {no_ams, sensor, loaded, counting, {"ui_breakpoint", micro}},
         {},
         {line}},
        {"count alone, tiny",
         {no_ams, sensor, loaded, counting, {"ui_breakpoint", tiny}},
         {},
         {line}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.name);
        SubjectValues subjects; // restored after each row
        subjects.set("toolchange_visible", 0);
        for (const auto& [subject, value] : row.set) {
            subjects.set(subject, value);
        }
        for (const char* widget : row.shown) {
            CAPTURE(widget);
            CHECK_FALSE(lv_obj_is_hidden(label(widget)));
        }
        for (const char* widget : row.hidden) {
            CAPTURE(widget);
            CHECK(lv_obj_is_hidden(label(widget)));
        }
    }
}
