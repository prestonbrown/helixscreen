// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_label_scroll_motion.cpp
 * @brief The "Animations" preference must reach scrolling labels.
 *
 * A label with long_mode="scroll_circular" whose text overflows runs an
 * LV_ANIM_REPEAT_INFINITE offset animation, and every step of that animation
 * calls lv_obj_invalidate(). One such label repaints its area at the display
 * refresh rate for as long as it is on screen, driving both the render and the
 * blend threads on hardware that has no cycles to spare.
 *
 * The print-status cards are where this bites: during a print the slicer's M117
 * text fills display_message, it overflows the card, and it scrolls for the
 * whole job. The animations_enabled preference is consulted at ~30 explicit
 * call sites, none of which touch label long_mode, so a user who turned
 * animations off still paid for this.
 */

#include "ui_fonts.h"
#include "ui_text.h"

#include "../test_fixtures.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/misc/lv_text_private.h"
#include "utf8_validation.h"

#include <cstring>
#include <optional>
#include <string>

#include "../catch_amalgamated.hpp"

namespace {

/// A slicer M117 banner long enough to overflow any of the print-status cards.
constexpr const char* kLongMessage =
    "Printing layer 42 of 900 - remaining 3h12m - EXTREMELY LONG STATUS BANNER";

/// Mirrors the production markup: a bound, width-constrained, scrolling label.
constexpr const char* kScrollProbeXml =
    "<component>"
    "  <view extends=\"lv_obj\" width=\"240\" height=\"80\" style_pad_all=\"0\">"
    "    <text_body name=\"scroller\" width=\"120\" bind_text=\"display_message\""
    "               long_mode=\"scroll_circular\"/>"
    "  </view>"
    "</component>";

/// The two jobs from prestonbrown/helixscreen#1440, extension already stripped
/// the way get_display_filename() hands them to the card. Tail-cut to a card
/// they read "Delta filament barrel base_Hyp" and "Logo filament barrel base_Hype":
/// the material and the duration, the only parts that differ, are the parts lost.
constexpr const char* kDeltaJob = "Delta filament barrel base_Hyper PLA_49m";
constexpr const char* kLogoJob = "Logo filament barrel base_Hyper PLA_54m";

/// U+2026 HORIZONTAL kEllipsis, the glyph the shortener joins the two ends with.
constexpr const char* kEllipsis = "\xE2\x80\xA6";

/// True when LVGL is running any animation against @p obj — i.e. the label is
/// invalidating itself every frame.
bool is_animating(lv_obj_t* obj) {
    return lv_anim_get(obj, nullptr) != nullptr;
}

/// Drawn width of @p text in @p font, the same measure lv_draw_label lays it out with.
int32_t drawn_width(const std::string& text, const lv_font_t* font) {
    lv_text_attributes_t attributes = {};
    attributes.max_width = LV_COORD_MAX;
    return lv_text_get_width(text.c_str(), static_cast<uint32_t>(text.size()), font, &attributes);
}

using helix::text_io::is_valid_utf8;

/// Captures the text of the label draw task LVGL is about to hand a draw unit.
void capture_drawn_text(lv_event_t* e) {
    lv_draw_task_t* task = lv_event_get_draw_task(e);
    if (!task || lv_draw_task_get_type(task) != LV_DRAW_TASK_TYPE_LABEL) {
        return;
    }
    auto* out = static_cast<std::optional<std::string>*>(lv_event_get_user_data(e));
    *out = lv_draw_task_get_label_dsc(task)->text;
}

class ScrollMotionFixture : public XMLTestFixture {
  public:
    ScrollMotionFixture() {
        animations_.init_int(1);
        lv_xml_register_subject(nullptr, "settings_animations_enabled", &animations_);

        message_.init_string(message_buf_, nullptr, sizeof(message_buf_), kLongMessage);
        lv_xml_register_subject(nullptr, "display_message", &message_);

        REQUIRE(lv_xml_register_component_from_data("scroll_motion_probe", kScrollProbeXml) ==
                LV_RESULT_OK);
    }

    ~ScrollMotionFixture() override {
        lv_xml_component_unregister("scroll_motion_probe");
        lv_xml_unregister_subject(nullptr, "display_message");
        lv_xml_unregister_subject(nullptr, "settings_animations_enabled");
        message_.reset();
        animations_.reset();
    }

    /// Flip the preference, then let LVGL settle.
    ///
    /// lv_label_set_long_mode() stops any running animation at once but only
    /// MARKS the text for refresh; LVGL re-evaluates overflow (and restarts a
    /// scroll) on LV_EVENT_UPDATE_LAYOUT_COMPLETED. In the app that is the next
    /// frame — here it has to be asked for.
    void set_animations(bool on) {
        lv_subject_set_int(&animations_, on ? 1 : 0);
        lv_obj_update_layout(test_screen());
    }

    /// What the label puts on screen: the text of the draw task it emits when the
    /// display is refreshed. That descriptor is what the draw unit renders, so a
    /// string captured here is the string a user sees, whatever
    /// lv_label_get_text() says. Empty when the label emitted no draw-task event,
    /// which is how a label that is not hooked at all reads.
    std::optional<std::string> rendered_text(lv_obj_t* label) {
        std::optional<std::string> drawn;
        lv_obj_add_event_cb(label, capture_drawn_text, LV_EVENT_DRAW_TASK_ADDED, &drawn);
        // The suite's displays render into a buffer nobody reads, and some are
        // created without a flush callback, so a refresh of one never completes
        // its flush. Give this one a callback that reports the flush done.
        lv_display_t* display = lv_obj_get_display(label);
        lv_display_set_flush_cb(display, [](lv_display_t* d, const lv_area_t*, uint8_t*) {
            lv_display_flush_ready(d);
        });
        lv_obj_invalidate(label);
        lv_refr_now(display);
        lv_obj_remove_event_cb_with_user_data(label, capture_drawn_text, &drawn);
        return drawn;
    }

    /// Replace the bound message and let the binding reach the label.
    void set_message(const char* text) {
        lv_subject_set_string(&message_, text);
        lv_obj_update_layout(test_screen());
    }

    /// Build the probe and hand back its scrolling label, laid out.
    lv_obj_t* build_probe() {
        auto* view =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "scroll_motion_probe", nullptr));
        REQUIRE(view != nullptr);
        lv_obj_update_layout(view);
        lv_obj_t* label = lv_obj_find_by_name(view, "scroller");
        REQUIRE(label != nullptr);
        return label;
    }

  private:
    helix::Subject animations_{};
    helix::Subject message_{};
    char message_buf_[256]{};
};

} // namespace

// A scrolling mode measures its text unwrapped, so the label is one line tall and the layout
// around it is built for that. CLIP is the only still mode that keeps that: DOTS wraps and
// pushes what sits below out of its container (#1286), and rewrites the label's own text
// buffer, so lv_label_get_text() stops returning what was set.
TEST_CASE_METHOD(ScrollMotionFixture, "toggling the animations preference reaches a live label",
                 "[ui_text][label][scroll][1440]") {
    lv_obj_t* label = build_probe();
    REQUIRE(lv_label_get_long_mode(label) == LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    REQUIRE(is_animating(label));
    const int32_t line_height =
        lv_font_get_line_height(lv_obj_get_style_text_font(label, LV_PART_MAIN));
    REQUIRE(lv_obj_get_height(label) == line_height);

    set_animations(false);
    lv_obj_update_layout(label);
    CHECK(lv_label_get_long_mode(label) == LV_LABEL_LONG_MODE_CLIP);
    CHECK_FALSE(is_animating(label));
    CHECK(lv_obj_get_height(label) == line_height);
    CHECK(std::string(lv_label_get_text(label)) == kLongMessage);

    set_animations(true);
    CHECK(lv_label_get_long_mode(label) == LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    CHECK(is_animating(label));
}

// Middle ellipsis (prestonbrown/helixscreen#1441)
//
// With animations off a still label clips, so a filename that overflows is cut
// mid-glyph at the label's edge. The shortener keeps both ends instead: the
// prefix that names the job and the suffix that tells it from its neighbours.

TEST_CASE_METHOD(ScrollMotionFixture,
                 "middle ellipsis keeps both ends, within the width, on glyph boundaries",
                 "[ui_text][label][ellipsis][1441]") {
    const lv_font_t* font = LV_FONT_DEFAULT;
    const std::string latin = "Benchy for checking the printer_PLA_49m";
    const std::string cyrillic = "Кораблик для проверки принтера_PLA_49m";
    REQUIRE(cyrillic.size() > latin.size()); // two bytes a glyph: width is measured, not counted

    struct Row {
        std::string text;
        int32_t width;
        const char* head; ///< nullptr: fits, so comes back whole
        const char* tail;
    };
    const Row rows[] = {
        {"benchy", drawn_width("benchy", font), nullptr, nullptr},
        {"benchy", drawn_width("benchy", font) * 4, nullptr, nullptr},
        {"", drawn_width("benchy", font), nullptr, nullptr},
        {kDeltaJob, drawn_width(kDeltaJob, font) / 2, "D", "m"},
        {cyrillic, drawn_width(latin, font) / 2, "Кора", "_49m"},
        // Two jobs that differ only in their suffix stay apart on the same card (#1441).
        {kDeltaJob, drawn_width(kDeltaJob, font) * 2 / 3, "Delta", "PLA_49m"},
        {kLogoJob, drawn_width(kDeltaJob, font) * 2 / 3, "Logo", "PLA_54m"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.text, row.width);
        const std::string fitted = helix::ui::middle_ellipsize(row.text.c_str(), row.width, font);
        CAPTURE(fitted);
        if (!row.head) {
            CHECK(fitted == row.text);
            continue;
        }
        CHECK(drawn_width(fitted, font) <= row.width);
        CHECK(is_valid_utf8(fitted));
        const size_t cut = fitted.find(kEllipsis);
        REQUIRE(cut != std::string::npos);
        const std::string head = fitted.substr(0, cut);
        const std::string tail = fitted.substr(cut + std::strlen(kEllipsis));
        CHECK(row.text.compare(0, head.size(), head) == 0);
        CHECK(row.text.compare(row.text.size() - tail.size(), tail.size(), tail) == 0);
        CHECK(head.rfind(row.head, 0) == 0);
        REQUIRE(tail.size() >= std::strlen(row.tail));
        CHECK(tail.compare(tail.size() - std::strlen(row.tail), std::string::npos, row.tail) == 0);
        // Split roughly evenly: neither end is starved to feed the other.
        CHECK(drawn_width(head, font) >= row.width / 3);
        CHECK(drawn_width(tail, font) >= row.width / 3);
    }
}

// The wiring: what the still label draws, read off the draw task LVGL hands the draw unit,
// while the label's own text and height stay put.
TEST_CASE_METHOD(ScrollMotionFixture,
                 "a still label draws elided text, a fitting or scrolling one whole",
                 "[ui_text][label][ellipsis][1441]") {
    set_animations(false);
    lv_obj_t* label = build_probe();
    REQUIRE(lv_label_get_long_mode(label) == LV_LABEL_LONG_MODE_CLIP);
    CHECK_FALSE(is_animating(label));
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);

    auto drawn = rendered_text(label);
    REQUIRE(drawn.has_value());
    INFO("drawn: " << *drawn);
    const size_t cut = drawn->find(kEllipsis);
    REQUIRE(cut != std::string::npos);
    const std::string head = drawn->substr(0, cut);
    const std::string tail = drawn->substr(cut + std::strlen(kEllipsis));
    const std::string source = kLongMessage;
    CHECK_FALSE(head.empty());
    CHECK_FALSE(tail.empty());
    CHECK(source.compare(0, head.size(), head) == 0);
    CHECK(source.compare(source.size() - tail.size(), tail.size(), tail) == 0);
    CHECK(drawn_width(*drawn, font) <= lv_obj_get_content_width(label));
    CHECK(std::string(lv_label_get_text(label)) == kLongMessage);
    CHECK(lv_obj_get_height(label) == lv_font_get_line_height(font));

    // The bound subject changes mid-print; the hook follows the new text.
    set_message("Layer 42");
    drawn = rendered_text(label);
    REQUIRE(drawn.has_value());
    CHECK(*drawn == "Layer 42");

    set_message(kLongMessage);
    set_animations(true);
    REQUIRE(is_animating(label));
    // Ask for the draw-task event ourselves: while scrolling, the hook must leave the
    // descriptor alone even when it hears about the task.
    lv_obj_set_send_draw_task_events(label, true);
    drawn = rendered_text(label);
    REQUIRE(drawn.has_value());
    CHECK(*drawn == kLongMessage);
}

// The card is re-laid out on rotation and breakpoint changes, and the font tier changes with
// the display size.
TEST_CASE_METHOD(ScrollMotionFixture, "middle ellipsis is recomputed for a new width or font",
                 "[ui_text][label][ellipsis][1441]") {
    set_animations(false);
    lv_obj_t* label = build_probe();
    const auto narrow = rendered_text(label);
    REQUIRE(narrow.has_value());
    REQUIRE(narrow->find(kEllipsis) != std::string::npos);

    lv_obj_set_width(lv_obj_get_parent(label), kTestDisplayWidth);
    lv_obj_set_width(label, kTestDisplayWidth / 2);
    lv_obj_update_layout(label);
    const auto wide = rendered_text(label);
    REQUIRE(wide.has_value());
    INFO("narrow: " << *narrow << "  wide: " << *wide);
    CHECK(wide->size() > narrow->size());
    REQUIRE(wide->find(kEllipsis) != std::string::npos);
    CHECK(std::string(lv_label_get_text(label)) == kLongMessage);

    const lv_font_t* large = &noto_sans_28;
    REQUIRE(lv_font_get_line_height(large) >
            lv_font_get_line_height(lv_obj_get_style_text_font(label, LV_PART_MAIN)));
    lv_obj_set_style_text_font(label, large, LV_PART_MAIN);
    lv_obj_update_layout(label);
    const auto in_large = rendered_text(label);
    REQUIRE(in_large.has_value());
    INFO("large: " << *in_large);
    CHECK(in_large->find(kEllipsis) != std::string::npos);
    CHECK(in_large->size() < wide->size());
    CHECK(drawn_width(*in_large, large) <= lv_obj_get_content_width(label));
}
