// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// TEST_MIRROR_OK: drives lib/lvgl as patched by patches/lvgl_label_wrap_at_spaces.patch and the
// TEST_MIRROR_OK: renders through the shipped lib/lv_markdown

#include "ui_fonts.h"
#include "ui_text.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "lv_markdown.h"
#include "lvgl/lvgl.h"
#include "lvgl/src/misc/lv_text_private.h"
#include "lvgl_test_fixture.h"
#include "theme_manager.h"
#include "utf8_validation.h"

#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "catch_amalgamated.hpp"

// The "Animations" preference must reach scrolling labels.
//
// A label with long_mode="scroll_circular" whose text overflows runs an
// LV_ANIM_REPEAT_INFINITE offset animation, and every step of that animation
// calls lv_obj_invalidate(). One such label repaints its area at the display
// refresh rate for as long as it is on screen, driving both the render and the
// blend threads on hardware that has no cycles to spare.
//
// The print-status cards are where this bites: during a print the slicer's M117
// text fills display_message, it overflows the card, and it scrolls for the
// whole job. The animations_enabled preference is consulted at ~30 explicit
// call sites, none of which touch label long_mode, so a user who turned
// animations off still paid for this.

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

// A dotted label holds exactly one line of its own font.
//
// LVGL's DOTS mode ellipsizes only when the wrapped text is taller than the
// label. A label at content height grows to fit whatever it wraps to, so it
// never ellipsizes: the text wraps onto two or three lines and pushes its
// siblings out of the way (prestonbrown/helixscreen#1775). text_* and ui_button
// cap a dotted label with lv_label_set_max_lines() (prestonbrown/helixscreen#2110).
// These tests pin the height that cap gives, and the cases that opt out of it.

namespace {

/// Far wider than any test container in any font the suite loads.
constexpr const char* kLongText =
    "An extremely long spool name that cannot possibly fit on one line of a narrow row";

/// Registers a one-off component from an XML string and instantiates it.
/// Returns the named child, or nullptr.
lv_obj_t* build(XMLTestFixture& fx, const char* comp_name, const std::string& body,
                const char* child_name) {
    const std::string xml = "<component><view extends=\"lv_obj\" width=\"160\" height=\"300\""
                            " style_pad_all=\"0\" flex_flow=\"column\">" +
                            body + "</view></component>";
    lv_xml_component_unregister(comp_name);
    if (lv_xml_register_component_from_data(comp_name, xml.c_str()) != LV_RESULT_OK)
        return nullptr;
    lv_obj_t* root = fx.create_component(comp_name);
    if (!root)
        return nullptr;
    lv_obj_update_layout(root);
    return lv_obj_find_by_name(root, child_name);
}

int32_t line_height(const char* font_const) {
    const lv_font_t* font = theme_manager_get_font(font_const);
    REQUIRE(font != nullptr);
    return lv_font_get_line_height(font);
}

bool ends_with_dots(lv_obj_t* label) {
    const char* text = lv_label_get_text(label);
    const size_t len = text ? strlen(text) : 0;
    return len >= 3 && strcmp(text + len - 3, "...") == 0;
}

void settle(lv_obj_t* label) {
    lv_obj_update_layout(lv_obj_get_screen(label));
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "a dotted label's height cap and the ways out of it",
                 "[ui_text][one_line][max_lines][ui_button]") {
    struct Row {
        const char* tag;
        const char* attrs;
        const char* text;
        const char* font; ///< theme font the label must have, or nullptr for its own
        int lines;        ///< 0: wraps past one line
        int px;           ///< explicit height that wins, or 0
        bool dots;
    };
    const char* const dots = "width=\"100%\" long_mode=\"dots\"";
    const Row rows[] = {
        {"text_small", dots, kLongText, "font_small", 1, 0, true},
        {"text_body", "width=\"100%\" height=\"content\" long_mode=\"dots\"", kLongText,
         "font_body", 1, 0, true},
        {"text_small", "width=\"100%\" height=\"57\" long_mode=\"dots\"", kLongText, nullptr, 1, 57,
         true},
        {"text_small", "width=\"100%\" style_max_height=\"200\" long_mode=\"dots\"", kLongText,
         "font_small", 0, 0, false},
        {"text_small", "width=\"100%\" long_mode=\"dots\" max_lines=\"2\"", kLongText, "font_small",
         2, 0, true},
        {"text_small", "width=\"100%\" long_mode=\"dots\" max_lines=\"2\"", "Short", "font_small",
         1, 0, false},
        {"text_small", "width=\"100%\" long_mode=\"dots\" max_lines=\"0\"", kLongText, "font_small",
         1, 0, true},
        {"text_small", "width=\"100%\" height=\"57\" long_mode=\"dots\" max_lines=\"2\"", kLongText,
         nullptr, 2, 57, true},
        {"text_small",
         "width=\"100%\" long_mode=\"dots\" style_pad_top=\"5\" style_pad_bottom=\"3\"", kLongText,
         "font_small", 1, 0, true},
        {"text_button", "width=\"100%\" long_mode=\"dots\" max_lines=\"2\"", kLongText, nullptr, 2,
         0, true},
        {"ui_button", "width=\"90\" height=\"80\" long_mode=\"dots\"", kLongText, nullptr, 1, 0,
         true},
        {"text_small", "width=\"100%\" long_mode=\"wrap\"", kLongText, "font_small", 0, 0, false},
        {"text_small", "width=\"100%\" long_mode=\"scroll\"", kLongText, "font_small", -1, 0,
         false},
    };
    int index = 0;
    for (const Row& row : rows) {
        const std::string xml = std::string("<") + row.tag + " name=\"l\" " + row.attrs +
                                " text=\"" + row.text + "\"/>";
        CAPTURE(xml);
        const std::string component = "one_line_row_" + std::to_string(index++);
        lv_obj_t* label = build(*this, component.c_str(), xml, "l");
        REQUIRE(label != nullptr);
        if (!lv_obj_check_type(label, &lv_label_class)) {
            lv_obj_t* button = label;
            label = nullptr;
            for (uint32_t i = 0; i < lv_obj_get_child_count(button); ++i) {
                lv_obj_t* child = lv_obj_get_child(button, static_cast<int32_t>(i));
                if (lv_obj_check_type(child, &lv_label_class))
                    label = child;
            }
            REQUIRE(label != nullptr);
        }
        settle(label);

        const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
        REQUIRE(font != nullptr);
        const int32_t line = row.font ? line_height(row.font) : lv_font_get_line_height(font);
        const int32_t pad = lv_obj_get_style_space_top(label, LV_PART_MAIN) +
                            lv_obj_get_style_space_bottom(label, LV_PART_MAIN);
        if (row.px) {
            CHECK(lv_obj_get_height(label) == row.px);
            CHECK(lv_label_get_max_lines(label) == 0);
            continue;
        }
        if (row.lines > 0) {
            CHECK(lv_obj_get_height(label) ==
                  line * row.lines +
                      lv_obj_get_style_text_line_space(label, LV_PART_MAIN) * (row.lines - 1) +
                      pad);
        } else {
            // wrap and scroll are left at content height
            CHECK(lv_obj_get_style_height(label, LV_PART_MAIN) == LV_SIZE_CONTENT);
            if (row.lines == 0)
                CHECK(lv_obj_get_height(label) > line);
        }
        CHECK(ends_with_dots(label) == row.dots);
    }
}

// helix-xml label parser
//
// Every wrapping label breaks only at spaces and hyphens (LV_TXT_BREAK_CHARS in lv_conf.h), so a
// number such as "3.00" or an identifier such as "[save_variables]" stays whole. A label set to
// wrap at spaces (lv_label_set_wrap_at_spaces, XML wrap_at_spaces) also keeps a hyphenated word
// whole, and the height the label measures for itself matches the lines it lays out.

namespace {

int32_t laid_text_width(const lv_font_t* font, const char* txt) {
    lv_point_t size = {0, 0};
    lv_text_get_size(&size, txt, font, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_EXPAND);
    return size.x;
}

lv_point_t letter_pos(lv_obj_t* label, uint32_t byte_id) {
    lv_point_t p = {0, 0};
    lv_label_get_letter_pos(label, byte_id, &p);
    return p;
}

// A wrapping label as wide as `fit`, a prefix of `text` that ends mid-word.
lv_obj_t* make_label(lv_obj_t* parent, const char* text, const char* fit) {
    lv_obj_t* label = lv_label_create(parent);
    lv_obj_set_style_pad_all(label, 0, LV_PART_MAIN);
    lv_label_set_long_mode(label, LV_LABEL_LONG_MODE_WRAP);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    lv_obj_set_width(label, laid_text_width(font, fit));
    lv_obj_set_height(label, LV_SIZE_CONTENT);
    lv_label_set_text(label, text);
    lv_obj_update_layout(label);
    return label;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "A wrapping label starts its lines where its rule allows",
                 "[label][wrap_at_spaces]") {
    struct Probe {
        uint32_t byte; ///< offset into the text
        int line;
        bool starts_line;
    };
    struct Row {
        const char* name;
        const char* text;
        const char* fit;  ///< the label is as wide as this prefix, which ends mid-word
        const char* over; ///< a longer prefix that must not fit
        bool at_spaces;
        int lines; ///< 0: height not asserted
        std::vector<Probe> probes;
    };
    constexpr const char* kCode = "after 3.00 mm [save_variables]";
    constexpr const char* kHyphen = "Turn on auto-home first";
    // Byte offsets in kCode: 6 '3' of "3.00", 8 the '0' after its '.', 14 '[', 20 'v' after '_'.
    // In kHyphen: 8 'a' of "auto-home", 13 'h' after the '-', 18 'f' of "first".
    const Row row = GENERATE_COPY(values<Row>({
        {"a number keeps its decimal point",
         kCode,
         "after 3.",
         "after 3.0",
         false,
         0,
         {{6, 1, true}, {8, 1, false}}},
        {"an identifier keeps its underscore",
         kCode,
         "after 3.00 mm [save_",
         "after 3.00 mm [save_v",
         false,
         0,
         {{14, 1, true}, {20, 1, false}}},
        {"stock wrapping breaks after a hyphen",
         kHyphen,
         "Turn on auto-",
         "Turn on auto-h",
         false,
         2,
         {{8, 0, false}, {13, 1, true}, {18, 1, false}}},
        {"at spaces, the hyphenated word moves down whole",
         kHyphen,
         "Turn on auto-",
         "Turn on auto-h",
         true,
         3,
         {{8, 1, true}, {13, 1, false}, {18, 2, true}}},
        {"at spaces, a word wider than the label still breaks",
         "[save_variables]",
         "[save_var",
         "[save_vari",
         true,
         2,
         {{9, 1, true}}},
    }));
    INFO(row.name);
    lv_obj_t* label = make_label(test_screen(), row.text, row.fit);
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t line_h = lv_font_get_line_height(font);
    lv_label_set_wrap_at_spaces(label, row.at_spaces);
    lv_obj_update_layout(label);
    REQUIRE(laid_text_width(font, row.over) > lv_obj_get_content_width(label));

    if (row.lines)
        CHECK(lv_obj_get_height(label) == row.lines * line_h);
    for (const Probe& probe : row.probes) {
        CAPTURE(probe.byte);
        CHECK(letter_pos(label, probe.byte).y == probe.line * line_h);
        CHECK((letter_pos(label, probe.byte).x == 0) == probe.starts_line);
    }
}

TEST_CASE_METHOD(XMLTestFixture, "wrap_at_spaces in XML sets the label's wrap rule",
                 "[label][wrap_at_spaces][xml]") {
    const char* xml = R"(<component>
  <view extends="lv_obj" width="400" height="300">
    <lv_label name="plain_on" text="x" wrap_at_spaces="true"/>
    <text_body name="body_on" text="x" wrap_at_spaces="true"/>
    <text_small name="small_off" text="x" wrap_at_spaces="false"/>
    <text_body name="body_default" text="x"/>
  </view>
</component>)";
    REQUIRE(lv_xml_register_component_from_data("wrap_at_spaces_probe", xml) == LV_RESULT_OK);
    lv_obj_t* root = create_component("wrap_at_spaces_probe");
    REQUIRE(root != nullptr);

    CHECK(lv_label_get_wrap_at_spaces(lv_obj_find_by_name(root, "plain_on")));
    CHECK(lv_label_get_wrap_at_spaces(lv_obj_find_by_name(root, "body_on")));
    CHECK_FALSE(lv_label_get_wrap_at_spaces(lv_obj_find_by_name(root, "small_off")));
    CHECK_FALSE(lv_label_get_wrap_at_spaces(lv_obj_find_by_name(root, "body_default")));
}

TEST_CASE_METHOD(LVGLTestFixture, "lv_markdown widgets stack in a flex column",
                 "[markdown][layout]") {
    lv_obj_t* container = lv_obj_create(test_screen());
    lv_obj_set_width(container, 400);
    lv_obj_set_height(container, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(container, 0, 0);
    lv_obj_set_style_pad_row(container, 0, 0);

    lv_obj_t* spacer = lv_obj_create(container);
    lv_obj_set_width(spacer, LV_PCT(100));
    lv_obj_set_height(spacer, 50);
    lv_obj_t* md1 = lv_markdown_create(container);
    lv_markdown_set_text(md1, "# First\n\nParagraph one.");
    lv_obj_t* md2 = lv_markdown_create(container);
    lv_markdown_set_text(md2, "## Second\n\n- Item 1\n- Item 2\n\n> A blockquote");
    lv_obj_update_layout(container);

    CHECK(lv_obj_get_y(md1) >= 50);
    CHECK(lv_obj_get_height(md1) > 0);
    CHECK(lv_obj_get_height(md2) > 0);
    CHECK(lv_obj_get_y(md2) >= lv_obj_get_y(md1) + lv_obj_get_height(md1));
}
