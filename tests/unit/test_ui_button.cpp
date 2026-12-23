// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_button.cpp
 * @brief Unit tests for ui_button XML widget
 *
 * Tests bind_icon attribute functionality and other ui_button features.
 */

#include "ui_button.h"
#include "ui_fonts.h"
#include "ui_icon_codepoints.h"
#include "ui_variant.h"

#include "../test_fixtures.h"
#include "../test_helpers/invalidation_count.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/scoped_theme_mode.h"
#include "../test_helpers/widget_in_tree.h"
#include "../ui_test_utils.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "theme_manager.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

class UiButtonTestFixture : public XMLTestFixture {
  public:
    UiButtonTestFixture() : XMLTestFixture() {
        strncpy(icon_buf_, "light", sizeof(icon_buf_) - 1);
        icon_buf_[sizeof(icon_buf_) - 1] = '\0';

        icon_subject_.init_string(icon_buf_, nullptr, sizeof(icon_buf_), icon_buf_);
        lv_xml_register_subject(nullptr, "test_icon_subject", &icon_subject_);

        text_subject_.init_string(text_buf_, nullptr, sizeof(text_buf_), "Close");
        lv_xml_register_subject(nullptr, "test_text_subject", &text_subject_);

        spdlog::debug("[UiButtonTestFixture] Initialized with test subjects");
    }

    ~UiButtonTestFixture() override {
        icon_subject_.reset();
        text_subject_.reset();
        spdlog::debug("[UiButtonTestFixture] Cleaned up");
    }

    lv_subject_t* icon_subject() {
        return &icon_subject_;
    }

    void set_icon_name(const char* name) {
        lv_subject_set_string(&icon_subject_, name);
    }

    void set_text(const char* text) {
        lv_subject_set_string(&text_subject_, text);
    }

    /**
     * @brief Find the label child of a button (first lv_label child)
     */
    lv_obj_t* find_button_label(lv_obj_t* btn) {
        uint32_t count = lv_obj_get_child_count(btn);
        for (uint32_t i = 0; i < count; i++) {
            lv_obj_t* child = lv_obj_get_child(btn, i);
            if (lv_obj_check_type(child, &lv_label_class)) {
                return child;
            }
        }
        return nullptr;
    }

    /**
     * @brief Index of the first lv_label child whose text equals @p text
     * @return Child index, or -1 if no such child exists
     */
    int32_t find_child_index_with_text(lv_obj_t* btn, const char* text) {
        if (!text) {
            return -1;
        }
        uint32_t count = lv_obj_get_child_count(btn);
        for (uint32_t i = 0; i < count; i++) {
            lv_obj_t* child = lv_obj_get_child(btn, i);
            if (!lv_obj_check_type(child, &lv_label_class)) {
                continue;
            }
            const char* child_text = lv_label_get_text(child);
            if (child_text && strcmp(child_text, text) == 0) {
                return static_cast<int32_t>(i);
            }
        }
        return -1;
    }

    /**
     * @brief Create a ui_button via XML with given attributes
     * @param attrs NULL-terminated array of key-value attribute pairs
     * @return Created button, or nullptr on failure
     */
    lv_obj_t* create_button(const char** attrs) {
        return static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ui_button", attrs));
    }

  protected:
    helix::Subject icon_subject_;
    char icon_buf_[64];

    helix::Subject text_subject_;
    char text_buf_[64];
};

// A solid variant is an accent fill: the label starts from the palette text
// colour and shifts toward its own pole only as far as 4:1 contrast needs. On
// fills where no tint on that side can reach 4:1 (the light theme's dark text
// on its dark navy primary), the label falls back to the readable pole.
TEST_CASE_METHOD(UiButtonTestFixture, "ui_button solid variant label is readable on its fill",
                 "[ui_button][contrast][quick][1648]") {
    ScopedThemeMode mode;
    for (bool dark : {false, true}) {
        mode.set(dark);
        for (const char* variant : {"primary", "warning", "success"}) {
            const char* attrs[] = {"text", "Go", "variant", variant, nullptr};
            lv_obj_t* btn = create_button(attrs);
            REQUIRE(btn != nullptr);
            helix::ui::UpdateQueue::instance().drain_until_empty();

            lv_obj_t* label = nullptr;
            for (uint32_t i = 0; i < lv_obj_get_child_count(btn); ++i) {
                lv_obj_t* child = lv_obj_get_child(btn, i);
                if (lv_obj_check_type(child, &lv_label_class)) {
                    label = child;
                    break;
                }
            }
            REQUIRE(label != nullptr);

            lv_color_t fill = lv_obj_get_style_bg_color(btn, LV_PART_MAIN);
            lv_color_t text = lv_obj_get_style_text_color(label, LV_PART_MAIN);
            lv_color_t palette_text = theme_manager_get_color("text");
            CAPTURE(dark, variant, lv_color_to_u32(fill) & 0xFFFFFF,
                    lv_color_to_u32(text) & 0xFFFFFF, lv_color_to_u32(palette_text) & 0xFFFFFF);
            CHECK(wcag::contrast(text, fill) >= 4.0);
            // The shift stays on the palette text's side of the fill whenever
            // that side can reach 4:1 at all; flipping to the opposite pole is
            // what a pure black-or-white picker does.
            if (wcag::own_pole_reaches_4_1(palette_text, fill)) {
                CHECK((wcag::luminance(text) > wcag::luminance(fill)) ==
                      (wcag::luminance(palette_text) > wcag::luminance(fill)));
            }
        }
    }
}

TEST_CASE_METHOD(UiButtonTestFixture, "ui_button bind_icon updates icon from subject",
                 "[ui_button][xml][slow]") { // .slow: hangs in the CI environment
    // With or without a static icon=, the glyph shown is the subject's.
    for (const bool static_icon : {false, true}) {
        CAPTURE(static_icon);
        set_icon_name("light");
        const char* plain[] = {"text", "Test", "bind_icon", "test_icon_subject", nullptr};
        const char* both[] = {"text", "Test", "icon", "settings", "bind_icon", "test_icon_subject",
                              nullptr};
        lv_obj_t* btn = create_button(static_icon ? both : plain);
        REQUIRE(btn != nullptr);
        process_lvgl(10);
        lv_obj_t* icon = ui_button_get_icon(btn);
        REQUIRE(icon != nullptr);
        CHECK(strcmp(lv_label_get_text(icon), helix::ui::icon::lookup_codepoint("light")) == 0);

        set_icon_name("light_off");
        process_lvgl(10);
        CHECK(strcmp(lv_label_get_text(icon), helix::ui::icon::lookup_codepoint("light_off")) == 0);
        lv_obj_delete(btn);
    }
}

// bind_op_state: an int subject drives idle/busy/done icon-slot rendering.
//   0 = idle: original icon glyph visible, no spinner
//   1 = busy: glyph label hidden, animated spinner arc visible in the icon slot
//   2 = done: "check" glyph visible, no spinner

TEST_CASE_METHOD(UiButtonTestFixture, "ui_button bind_op_state renders idle/busy/done states",
                 "[ui_button][xml][op_state][quick]") {
    // Dedicated int subject for op-state binding (0 idle / 1 busy / 2 done)
    helix::Subject op_subject;
    op_subject.init_int(0);
    lv_xml_register_subject(nullptr, "test_op_subject", &op_subject);

    const char* idle_cp = helix::ui::icon::lookup_codepoint("light");
    const char* check_cp = helix::ui::icon::lookup_codepoint("check");
    REQUIRE(idle_cp != nullptr);
    REQUIRE(check_cp != nullptr); // 'check' glyph must exist in the MDI font

    const char* attrs[] = {"text",          "Light",           "icon", "light",
                           "bind_op_state", "test_op_subject", nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);
    process_lvgl(10);

    // The widget exposes its icon glyph label and (lazily-created) spinner arc.
    lv_obj_t* icon = ui_button_get_icon(btn);
    REQUIRE(icon != nullptr);

    // --- State 0: idle — original icon glyph visible, spinner hidden/absent ---
    INFO("idle: icon glyph should be the original 'light' codepoint");
    REQUIRE(strcmp(lv_label_get_text(icon), idle_cp) == 0);
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    {
        lv_obj_t* arc = ui_button_get_op_spinner(btn);
        // Spinner may not be created yet, or if created must be hidden in idle.
        if (arc) {
            REQUIRE(lv_obj_is_hidden(arc));
        }
    }

    // --- State 1: busy — glyph label hidden, spinner arc visible ---
    lv_subject_set_int(&op_subject, 1);
    process_lvgl(10);
    INFO("busy: glyph label must be hidden");
    REQUIRE(lv_obj_is_hidden(icon));
    lv_obj_t* arc = ui_button_get_op_spinner(btn);
    INFO("busy: spinner arc must exist and be visible");
    REQUIRE(arc != nullptr);
    REQUIRE(lv_obj_check_type(arc, &lv_arc_class));
    REQUIRE_FALSE(lv_obj_is_hidden(arc));

    // --- State 2: done — 'check' glyph visible, spinner hidden ---
    lv_subject_set_int(&op_subject, 2);
    process_lvgl(10);
    INFO("done: icon glyph should be the 'check' codepoint");
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    REQUIRE(strcmp(lv_label_get_text(icon), check_cp) == 0);
    REQUIRE(lv_obj_is_hidden(arc));

    // --- Back to idle — original glyph restored, spinner hidden ---
    lv_subject_set_int(&op_subject, 0);
    process_lvgl(10);
    INFO("idle (return): original 'light' glyph restored");
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    REQUIRE(strcmp(lv_label_get_text(icon), idle_cp) == 0);
    REQUIRE(lv_obj_is_hidden(arc));

    // LV_STATE_USER_4 marks a button showing its icon and no label; the busy
    // spinner holds the icon's slot, so the state holds through busy and idle.
    const char* bare[] = {"icon", "refresh", "bind_op_state", "test_op_subject", nullptr};
    lv_subject_set_int(&op_subject, 1);
    lv_obj_t* icon_only = create_button(bare);
    REQUIRE(icon_only != nullptr);
    REQUIRE(ui_button_get_op_spinner(icon_only) != nullptr);
    for (const int state : {1, 0, 1}) {
        CAPTURE(state);
        lv_subject_set_int(&op_subject, state);
        CHECK(lv_obj_has_state(icon_only, LV_STATE_USER_4));
    }
    lv_obj_delete(icon_only);

    lv_obj_delete(btn);
    process_lvgl(5);
}

TEST_CASE_METHOD(UiButtonTestFixture, "ui_button op state keeps a hidden icon hidden",
                 "[ui_button][xml][op_state][quick]") {
    helix::Subject op_subject;
    op_subject.init_int(0);
    lv_xml_register_subject(nullptr, "test_op_hidden_subject", &op_subject);

    const char* attrs[] = {
        "text", "Unload", "icon", "light", "bind_op_state", "test_op_hidden_subject", nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);
    process_lvgl(10);
    lv_obj_t* icon = ui_button_get_icon(btn);
    REQUIRE(icon != nullptr);

    ui_button_set_icon_hidden(btn, true);
    REQUIRE(lv_obj_is_hidden(icon));

    for (int state : {1, 2, 0, 1, 0}) {
        lv_subject_set_int(&op_subject, state);
        process_lvgl(10);
        INFO("op state " << state);
        REQUIRE(lv_obj_is_hidden(icon));
        lv_obj_t* arc = ui_button_get_op_spinner(btn);
        if (arc) {
            REQUIRE(lv_obj_is_hidden(arc));
        }
    }

    // Un-hiding while idle shows the glyph; while done it shows the check.
    ui_button_set_icon_hidden(btn, false);
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    lv_subject_set_int(&op_subject, 2);
    process_lvgl(10);
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    REQUIRE(strcmp(lv_label_get_text(icon), helix::ui::icon::lookup_codepoint("check")) == 0);
    lv_subject_set_int(&op_subject, 0);
    process_lvgl(10);
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    REQUIRE(strcmp(lv_label_get_text(icon), helix::ui::icon::lookup_codepoint("light")) == 0);

    // Hiding while busy leaves no spinner; un-hiding while busy brings it back.
    lv_subject_set_int(&op_subject, 1);
    process_lvgl(10);
    lv_obj_t* arc = ui_button_get_op_spinner(btn);
    REQUIRE(arc != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(arc));
    ui_button_set_icon_hidden(btn, true);
    REQUIRE(lv_obj_is_hidden(arc));
    REQUIRE(lv_obj_is_hidden(icon));
    ui_button_set_icon_hidden(btn, false);
    REQUIRE_FALSE(lv_obj_is_hidden(arc));
    REQUIRE(lv_obj_is_hidden(icon));

    lv_obj_delete(btn);
    process_lvgl(5);
}

TEST_CASE_METHOD(UiButtonTestFixture, "ui_button icon_fit auto shows the icon only where it fits",
                 "[ui_button][xml][icon_fit][quick]") {
    helix::Subject op_subject;
    op_subject.init_int(0);
    lv_xml_register_subject(nullptr, "test_op_fit_subject", &op_subject);

    const char* attrs[] = {"width",    "300",      "text", "Unload",        "icon",
                           "arrow_up", "icon_fit", "auto", "bind_op_state", "test_op_fit_subject",
                           nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);
    auto settle = [&] {
        process_lvgl(10);
        lv_obj_update_layout(btn);
    };
    settle();
    lv_obj_t* icon = ui_button_get_icon(btn);
    REQUIRE(icon != nullptr);
    lv_obj_t* label = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(btn); ++i) {
        if (lv_obj_check_type(lv_obj_get_child(btn, i), &lv_label_class) &&
            lv_obj_get_child(btn, i) != icon) {
            label = lv_obj_get_child(btn, i);
        }
    }
    REQUIRE(label != nullptr);

    // Wide: the icon sits beside the label, and busy draws the spinner in its place.
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    lv_subject_set_int(&op_subject, 1);
    settle();
    lv_obj_t* arc = ui_button_get_op_spinner(btn);
    REQUIRE(arc != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(arc));
    lv_subject_set_int(&op_subject, 0);
    settle();

    // Narrower than icon + label but still wide enough for the label alone:
    // label only, and the label is not clipped.
    const int32_t label_w = lv_obj_get_self_width(label);
    lv_obj_set_width(btn, label_w + 8);
    settle();
    REQUIRE(lv_obj_is_hidden(icon));

    // The op state does not bring a non-fitting icon, its check or its spinner back.
    for (int state : {1, 2, 0}) {
        lv_subject_set_int(&op_subject, state);
        settle();
        REQUIRE(lv_obj_is_hidden(icon));
        REQUIRE(lv_obj_is_hidden(arc));
    }

    // Widening again restores it.
    lv_obj_set_width(btn, 300);
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(icon));

    // Padding that leaves no room hides it too.
    lv_obj_set_style_pad_hor(btn, 120, LV_PART_MAIN);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    settle();
    REQUIRE(lv_obj_is_hidden(icon));
    lv_obj_set_style_pad_hor(btn, 4, LV_PART_MAIN);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(icon));

    // So does a label that grows: here there is room for the icon and "Go".
    lv_label_set_text(label, "Go");
    settle();
    const int32_t chrome = lv_obj_get_style_space_left(btn, LV_PART_MAIN) +
                           lv_obj_get_style_space_right(btn, LV_PART_MAIN);
    lv_obj_set_width(btn, lv_obj_get_self_width(icon) +
                              lv_obj_get_style_pad_column(btn, LV_PART_MAIN) +
                              lv_obj_get_self_width(label) + chrome + 6);
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    lv_label_set_text(label, "Unload filament now");
    settle();
    REQUIRE(lv_obj_is_hidden(icon));

    // A collapsed label leaves an icon-only button, which always shows its icon.
    ui_button_set_label_hidden(btn, true);
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(icon));

    lv_obj_delete(btn);
    process_lvgl(5);
}

TEST_CASE_METHOD(UiButtonTestFixture,
                 "ui_button icon_fit icon keeps the icon and shows the label only where it fits",
                 "[ui_button][xml][icon_fit][quick]") {
    helix::Subject op_subject;
    op_subject.init_int(0);
    lv_xml_register_subject(nullptr, "test_op_fit_icon_subject", &op_subject);

    const char* attrs[] = {
        "width",    "300",      "text", "Unload",        "icon",
        "arrow_up", "icon_fit", "icon", "bind_op_state", "test_op_fit_icon_subject",
        nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);
    auto settle = [&] {
        process_lvgl(10);
        lv_obj_update_layout(btn);
    };
    settle();
    lv_obj_t* icon = ui_button_get_icon(btn);
    lv_obj_t* label = ui_button_get_label(btn);
    REQUIRE(icon != nullptr);
    REQUIRE(label != nullptr);

    // Wide: icon and label sit side by side.
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    REQUIRE_FALSE(lv_obj_is_hidden(label));

    // Narrow, but wide enough for the icon: the label goes, the icon stays, and
    // a busy op state still draws its spinner in the icon slot.
    const int32_t chrome = lv_obj_get_style_space_left(btn, LV_PART_MAIN) +
                           lv_obj_get_style_space_right(btn, LV_PART_MAIN);
    lv_obj_set_width(btn, lv_obj_get_self_width(icon) + chrome + 4);
    settle();
    REQUIRE(lv_obj_is_hidden(label));
    REQUIRE_FALSE(lv_obj_is_hidden(icon));
    lv_subject_set_int(&op_subject, 1);
    settle();
    lv_obj_t* arc = ui_button_get_op_spinner(btn);
    REQUIRE(arc != nullptr);
    REQUIRE_FALSE(lv_obj_is_hidden(arc));
    REQUIRE(lv_obj_is_hidden(label));
    lv_subject_set_int(&op_subject, 0);
    settle();

    // Widening restores the label.
    lv_obj_set_width(btn, 300);
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(label));

    // A longer label re-decides: it no longer fits at this width.
    lv_obj_set_width(btn, lv_obj_get_self_width(icon) +
                              lv_obj_get_style_pad_column(btn, LV_PART_MAIN) +
                              lv_obj_get_self_width(label) + chrome + 6);
    settle();
    REQUIRE_FALSE(lv_obj_is_hidden(label));
    lv_label_set_text(label, "Unload filament now");
    settle();
    REQUIRE(lv_obj_is_hidden(label));
    REQUIRE_FALSE(lv_obj_is_hidden(icon));

    lv_obj_delete(btn);
    process_lvgl(5);
}

// bind_text: always resolves as a subject name

TEST_CASE_METHOD(UiButtonTestFixture,
                 "ui_button bind_text binds a subject or falls back to its name",
                 "[ui_button][xml][bind_text][quick]") {
    const struct {
        const char* bind_text;
        const char* text; // text= creates the label first, or nullptr
        const char* shown;
        const char* after_change; // once test_text_subject reads "Other"
    } rows[] = {
        {"Save", nullptr, "Save", "Save"},
        {"test_text_subject", nullptr, "Close", "Other"},
        {"@test_text_subject", nullptr, "Close", "Other"},
        {"@nonexistent_subject", nullptr, "nonexistent_subject", "nonexistent_subject"},
        {"test_text_subject", "Initial", "Close", "Other"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.bind_text);
        set_text("Close");
        const char* bound[] = {"bind_text", row.bind_text, nullptr};
        const char* with_text[] = {"text", row.text, "bind_text", row.bind_text, nullptr};
        lv_obj_t* btn = create_button(row.text ? with_text : bound);
        REQUIRE(btn != nullptr);
        process_lvgl(10);
        lv_obj_t* label = find_button_label(btn);
        REQUIRE(label != nullptr);
        CHECK(std::string(lv_label_get_text(label)) == row.shown);

        set_text("Other");
        process_lvgl(10);
        CHECK(std::string(lv_label_get_text(label)) == row.after_change);
        lv_obj_delete(btn);
    }
}

// Deferred contrast after delete (#924): a STYLE_CHANGED event defers
// update_button_text_contrast through the UpdateQueue; if the button is
// destroyed before the queue drains, the deferred recompute must be skipped
// rather than crashing.

TEST_CASE_METHOD(UiButtonTestFixture,
                 "ui_button deferred contrast on a deleted button is safely skipped",
                 "[ui_button][crash][quick]") {
    const char* attrs[] = {"text", "Doomed", nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);

    // Drain any create-time deferred contrast passes first.
    helix::ui::UpdateQueue::instance().drain_until_empty();

    // STYLE_CHANGED enqueues a deferred contrast recompute; destroy the button
    // before the queue drains. helix::test::widget_in_tree() must reject the stale pointer.
    lv_obj_send_event(btn, LV_EVENT_STYLE_CHANGED, nullptr);
    lv_obj_delete(btn);

    // Must not crash; the captured (now invalid) widget pointer is skipped.
    REQUIRE_NOTHROW(helix::ui::UpdateQueue::instance().drain_until_empty());
}

// icon_position + bind_icon
//
// A button that declares icon_position="top"/"bottom" but has no static icon=
// attribute gets its icon created later, by the bind_icon apply pass. That pass
// must honour the declared position rather than forcing a row.

TEST_CASE_METHOD(UiButtonTestFixture, "ui_button bind_icon honours icon_position",
                 "[ui_button][xml][quick]") {
    const struct {
        const char* position; // nullptr: not declared
        lv_flex_flow_t flow;
        bool icon_first;
    } rows[] = {
        {"top", LV_FLEX_FLOW_COLUMN, true},
        {"bottom", LV_FLEX_FLOW_COLUMN, false},
        {nullptr, LV_FLEX_FLOW_ROW, true},
        {"right", LV_FLEX_FLOW_ROW, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.position ? row.position : "(none)");
        const char* attrs[] = {"text",          "Light",      "bind_icon", "test_icon_subject",
                               "icon_position", row.position, nullptr};
        if (!row.position) {
            attrs[4] = nullptr;
        }
        lv_obj_t* btn = create_button(attrs);
        REQUIRE(btn != nullptr);
        process_lvgl(10);

        const int32_t icon_idx =
            find_child_index_with_text(btn, helix::ui::icon::lookup_codepoint("light"));
        const int32_t label_idx = find_child_index_with_text(btn, "Light");
        REQUIRE(icon_idx >= 0);
        REQUIRE(label_idx >= 0);
        CHECK(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == row.flow);
        CHECK((icon_idx < label_idx) == row.icon_first);
        lv_obj_delete(btn);
    }
}

// label_hidden_subject / label_hidden_if_bp_eq

namespace {
/// The button's text label: the label child that is not its icon glyph.
lv_obj_t* text_label(lv_obj_t* btn) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(btn); ++i) {
        lv_obj_t* child = lv_obj_get_child(btn, static_cast<int32_t>(i));
        if (lv_obj_check_type(child, &lv_label_class) && child != ui_button_get_icon(btn)) {
            return child;
        }
    }
    return nullptr;
}
} // namespace

TEST_CASE_METHOD(UiButtonTestFixture,
                 "ui_button label follows label_hidden_subject, _cond and _if_bp_eq",
                 "[ui_button][xml][label_hidden]") {
    // Static: the XML scope keeps the names after the test, so the storage must outlive it.
    static helix::Subject labels{};
    static helix::Subject portrait{};
    static helix::Subject tier{};
    labels.init_int(1);
    portrait.init_int(0);
    tier.init_int(2);
    lv_xml_register_subject(nullptr, "test_labels_subject", &labels);
    lv_xml_register_subject(nullptr, "test_cond_portrait", &portrait);
    lv_xml_register_subject(nullptr, "test_cond_tier", &tier);
    lv_subject_t* bp = lv_xml_get_subject(nullptr, "ui_breakpoint");
    REQUIRE(bp != nullptr);
    const int32_t saved = lv_subject_get_int(bp);

    const struct {
        std::vector<const char*> attrs;
        lv_subject_t* hide_by;
        int hide_value;
        lv_subject_t* show_by;
        int show_value;
    } rows[] = {
        {{"label_hidden_subject", "test_labels_subject", "label_hidden_if_eq", "0"},
         &labels,
         0,
         &labels,
         1},
        {{"label_hidden_cond", "test_cond_portrait eq 1 and test_cond_tier lt 4"},
         &portrait,
         1,
         &tier,
         5},
        {{"label_hidden_if_bp_eq", "1"}, bp, 1, bp, 3},
    };
    for (const auto& row : rows) {
        CAPTURE(row.attrs[0]);
        std::vector<const char*> attrs{"icon", "stop", "text", "Stop"};
        attrs.insert(attrs.end(), row.attrs.begin(), row.attrs.end());
        attrs.push_back(nullptr);
        lv_obj_t* btn = create_button(attrs.data());
        REQUIRE(btn != nullptr);
        lv_obj_t* label = text_label(btn);
        REQUIRE(label != nullptr);

        lv_subject_set_int(row.hide_by, row.hide_value);
        CHECK(lv_obj_is_hidden(label));
        lv_subject_set_int(row.show_by, row.show_value);
        CHECK_FALSE(lv_obj_is_hidden(label));
        lv_obj_delete(btn);
    }

    lv_subject_set_int(bp, saved);
    labels.reset();
    portrait.reset();
    tier.reset();
}

// stacked_subject + stacked_if_eq: stacked while an int subject equals the ref,
// row layout otherwise, at the height the button declared.
TEST_CASE_METHOD(UiButtonTestFixture,
                 "ui_button stacked_subject restacks while the subject equals the ref",
                 "[ui_button][xml][quick]") {
    static helix::Subject stack_when;
    stack_when.init_int(1);
    lv_xml_register_subject(nullptr, "test_button_stack_when", &stack_when);
    for (const bool declared : {false, true}) {
        CAPTURE(declared);
        lv_subject_set_int(&stack_when, 1);
        lv_obj_t* box = lv_obj_create(test_screen());
        lv_obj_set_size(box, 200, 90);
        const char* attrs[] = {"icon",
                               "tune",
                               "text",
                               "Tune",
                               "stacked_subject",
                               "test_button_stack_when",
                               "stacked_if_eq",
                               "1",
                               declared ? "height" : nullptr,
                               "100%",
                               nullptr};
        lv_obj_t* btn = static_cast<lv_obj_t*>(lv_xml_create(box, "ui_button", attrs));
        REQUIRE(btn != nullptr);
        lv_obj_t* label = UITest::button_label(btn);
        REQUIRE(label != nullptr);
        CHECK(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
        CHECK(lv_obj_get_index(label) == 1);

        lv_subject_set_int(&stack_when, 0);
        CHECK(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
        CHECK(lv_obj_get_style_height(btn, LV_PART_MAIN) ==
              (declared ? lv_pct(100) : theme_manager_get_spacing("button_height")));

        lv_subject_set_int(&stack_when, 1);
        CHECK(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
        lv_obj_delete(box);
    }
    stack_when.reset();
}

// stacked_if_bp_lte: at ui_breakpoint <= N the button restacks icon-over-label
// and fills its parent's height; above N it keeps the row layout it declared at
// create time. Pinned by the print status action grid at 480x320, where the
// row layout clips the labels.
TEST_CASE_METHOD(UiButtonTestFixture,
                 "ui_button stacked_if_bp_lte restacks at or below threshold and restores above",
                 "[ui_button][xml][quick]") {
    const char* attrs[] = {"icon", "tune", "text", "Tune", "stacked_if_bp_lte", "1", nullptr};

    // Created while tiny: stacked from the first layout pass. The text label
    // is the LAST lv_label child: the icon glyph is an lv_label too and sits
    // first once stacked.
    {
        helix::test::ScopedBreakpoint tiny(UiBreakpoint::Tiny);
        lv_obj_t* btn = create_button(attrs);
        REQUIRE(btn != nullptr);
        lv_obj_t* label = UITest::button_label(btn);
        REQUIRE(label != nullptr);

        REQUIRE(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
        REQUIRE(lv_obj_get_index(label) == 1); // icon first, label under it
        REQUIRE(lv_obj_get_style_height(btn, LV_PART_MAIN) == lv_pct(100));

        // Crossing the threshold live restacks and restores the same button.
        {
            helix::test::ScopedBreakpoint medium(UiBreakpoint::Medium);
            REQUIRE(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
            REQUIRE(lv_obj_get_style_height(btn, LV_PART_MAIN) ==
                    theme_manager_get_spacing("button_height"));
        }
        REQUIRE(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);
    }

    // Created while medium: the row layout it declared at create time.
    {
        helix::test::ScopedBreakpoint medium(UiBreakpoint::Medium);
        lv_obj_t* btn = create_button(attrs);
        REQUIRE(btn != nullptr);
        REQUIRE(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) == LV_FLEX_FLOW_ROW);
        REQUIRE(lv_obj_get_style_height(btn, LV_PART_MAIN) ==
                theme_manager_get_spacing("button_height"));
    }
}

// A style applied after the button's own setup (a component's styles, a
// binding) queues its contrast pass. That pass lands before the next frame
// draws, so the frame after does not repaint every button of a freshly built
// panel.
TEST_CASE_METHOD(UiButtonTestFixture, "ui_button: the next frame draws the contrast text colour",
                 "[ui_button][contrast]") {
    const char* attrs[] = {"text", "Go", "variant", "primary", nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_obj_t* label = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(btn) && !label; ++i)
        if (lv_obj_check_type(lv_obj_get_child(btn, i), &lv_label_class))
            label = lv_obj_get_child(btn, i);
    REQUIRE(label != nullptr);
    const uint32_t before = lv_color_to_u32(lv_obj_get_style_text_color(label, LV_PART_MAIN));

    static lv_style_t white_fill;
    lv_style_init(&white_fill);
    lv_style_set_bg_color(&white_fill, lv_color_white());
    lv_style_set_bg_opa(&white_fill, LV_OPA_COVER);
    lv_obj_add_style(btn, &white_fill, LV_PART_MAIN);

    lv_refr_now(nullptr); // no UpdateQueue drain
    const uint32_t drawn = lv_color_to_u32(lv_obj_get_style_text_color(label, LV_PART_MAIN));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const uint32_t settled = lv_color_to_u32(lv_obj_get_style_text_color(label, LV_PART_MAIN));
    CAPTURE(before & 0xFFFFFF, drawn & 0xFFFFFF, settled & 0xFFFFFF);
    REQUIRE(settled != before); // the new fill does change the text colour
    CHECK(drawn == settled);
    lv_obj_remove_style(btn, &white_fill, LV_PART_MAIN);
}

// A text colour the author binds onto the button wins over the contrast pick; the
// variant's own styles do not count, and removing the bound style restores contrast.
TEST_CASE_METHOD(UiButtonTestFixture, "ui_button: an authored text colour beats contrast",
                 "[ui_button][contrast]") {
    const char* attrs[] = {"text", "Stop", "variant", "outline", nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    lv_obj_t* label = lv_obj_get_child_by_type(btn, 0, &lv_label_class);
    REQUIRE(label != nullptr);
    const auto label_color = [label] {
        return lv_color_to_u32(lv_obj_get_style_text_color(label, LV_PART_MAIN)) & 0xFFFFFF;
    };
    const uint32_t contrast = label_color();
    const uint32_t danger = lv_color_to_u32(theme_manager_get_color("danger")) & 0xFFFFFF;
    REQUIRE(contrast != danger);

    static lv_style_t quiet_stop;
    lv_style_init(&quiet_stop);
    lv_style_set_text_color(&quiet_stop, theme_manager_get_color("danger"));
    lv_obj_add_style(btn, &quiet_stop, LV_PART_MAIN);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(label_color() == danger);

    lv_obj_remove_style(btn, &quiet_stop, LV_PART_MAIN);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(label_color() == contrast);
}

// A shell button that lays its content out through a wrapper still gives that
// content contrast; an icon with an accent variant of its own keeps it.
TEST_CASE_METHOD(UiButtonTestFixture, "ui_button: contrast reaches content inside a layout wrapper",
                 "[ui_button][contrast]") {
    const char* attrs[] = {"variant", "primary", nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);
    lv_obj_t* wrap = lv_obj_create(btn);
    lv_obj_t* label = lv_label_create(wrap);
    lv_obj_t* text_icon = lv_label_create(wrap);
    lv_obj_set_style_text_font(text_icon, &mdi_icons_24, LV_PART_MAIN);
    helix::ui::apply_variant_text_style(text_icon, helix::ui::Variant::NONE);
    lv_obj_t* accent_icon = lv_label_create(wrap);
    lv_obj_set_style_text_font(accent_icon, &mdi_icons_24, LV_PART_MAIN);
    helix::ui::apply_variant_text_style(accent_icon, helix::ui::Variant::SUCCESS);
    const uint32_t accent_before =
        lv_color_to_u32(lv_obj_get_style_text_color(accent_icon, LV_PART_MAIN));

    static lv_style_t white_fill;
    lv_style_init(&white_fill);
    lv_style_set_bg_color(&white_fill, lv_color_white());
    lv_style_set_bg_opa(&white_fill, LV_OPA_COVER);
    lv_obj_add_style(btn, &white_fill, LV_PART_MAIN);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    const uint32_t expected = lv_color_to_u32(theme_manager_get_contrast_adjusted_text(
        theme_manager_get_color("text"), lv_color_white()));
    CHECK(lv_obj_has_style_prop(label, LV_PART_MAIN, LV_STYLE_TEXT_COLOR));
    CHECK(lv_color_to_u32(lv_obj_get_style_text_color(label, LV_PART_MAIN)) == expected);
    CHECK(lv_color_to_u32(lv_obj_get_style_text_color(text_icon, LV_PART_MAIN)) == expected);
    CHECK(lv_color_to_u32(lv_obj_get_style_text_color(accent_icon, LV_PART_MAIN)) == accent_before);
    lv_obj_remove_style(btn, &white_fill, LV_PART_MAIN);
}

// The contrast pass runs on every style and state change; one that finds the
// colours already applied must not repaint the button.
TEST_CASE_METHOD(UiButtonTestFixture,
                 "ui_button: a contrast pass with nothing to change repaints nothing",
                 "[ui_button][contrast]") {
    const char* attrs[] = {"text", "Go", "variant", "primary", nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);
    CHECK(helix::test::invalidations_during(
              btn, [&] { lv_obj_send_event(btn, LV_EVENT_STATE_CHANGED, nullptr); }) == 0);
}

// Rows that share space by content (prestonbrown/helixscreen#1307)

namespace {
/// A flex row of fixed width, the shape of the Home and filament-op rows.
lv_obj_t* make_button_row(lv_obj_t* parent, int32_t width) {
    lv_obj_t* row = lv_obj_create(parent);
    lv_obj_set_size(row, width, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(row, 0, LV_PART_MAIN);
    lv_obj_set_style_pad_column(row, 0, LV_PART_MAIN);
    lv_obj_set_style_border_width(row, 0, LV_PART_MAIN);
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    return row;
}

lv_obj_t* make_sharing_button(lv_obj_t* row, const char* text) {
    const char* attrs[] = {"width",   "0",    "flex_grow", "1",    "style_min_width",
                           "content", "text", text,        nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(row, "ui_button", attrs));
}

bool label_inside(lv_obj_t* btn) {
    lv_area_t b;
    lv_area_t l;
    lv_obj_get_coords(btn, &b);
    lv_obj_get_coords(UITest::button_label(btn), &l);
    return l.x1 >= b.x1 && l.x2 <= b.x2;
}
} // namespace

// A label longer than its even share takes its width from the row, and the short
// neighbours give it up, including a label that grows after layout (a language
// switch, a bound text).
TEST_CASE_METHOD(UiButtonTestFixture, "ui_button row re-shares when a label grows",
                 "[ui_button][xml][quick]") {
    lv_obj_t* row = make_button_row(test_screen(), 420);
    lv_obj_t* a = make_sharing_button(row, "Go");
    lv_obj_t* b = make_sharing_button(row, "Stop");
    lv_obj_t* c = make_sharing_button(row, "X");
    lv_obj_update_layout(test_screen());
    REQUIRE(lv_obj_get_width(b) == 140);

    ui_button_set_text(b, "Firmware Restart Now");
    lv_obj_update_layout(test_screen());
    REQUIRE(lv_obj_get_width(UITest::button_label(b)) > 140);
    CHECK(lv_obj_get_width(b) > 140);
    CHECK(label_inside(a));
    CHECK(label_inside(b));
    CHECK(label_inside(c));
    CHECK(lv_obj_get_width(a) < 140);
    CHECK(lv_obj_get_width(a) + lv_obj_get_width(b) + lv_obj_get_width(c) == 420);
}

namespace {

/// One line of the label's font plus its own vertical padding.
int32_t one_line_height(lv_obj_t* label) {
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    return lv_font_get_line_height(font) + lv_obj_get_style_space_top(label, LV_PART_MAIN) +
           lv_obj_get_style_space_bottom(label, LV_PART_MAIN);
}

/// A button in a 60px box whose stacking follows @p subject_name.
lv_obj_t* make_flip_button(lv_obj_t* box, const char* subject_name, const char* long_mode) {
    const char* attrs[] = {
        "icon",          "tune",      "text",    "Firmware Restart Now", "width",
        "100%",          "long_mode", long_mode, "stacked_subject",      subject_name,
        "stacked_if_eq", "1",         nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(box, "ui_button", attrs));
}

} // namespace

// A dotted label holds one line of its font beside its icon and under it, so text
// too long for the button ellipsizes. A wrap-mode label under its icon takes its
// text's own height, including after it has been held to one line beside the icon.
TEST_CASE_METHOD(UiButtonTestFixture, "ui_button label height follows long_mode across a restack",
                 "[ui_button][xml][quick]") {
    static helix::Subject stack_when;
    stack_when.init_int(0);
    lv_xml_register_subject(nullptr, "test_button_stack_mode", &stack_when);
    for (const bool wraps : {false, true}) {
        CAPTURE(wraps);
        lv_subject_set_int(&stack_when, 0);
        lv_obj_t* box = lv_obj_create(test_screen());
        lv_obj_set_size(box, 60, 200);
        lv_obj_t* btn = make_flip_button(box, "test_button_stack_mode", wraps ? "wrap" : "dots");
        REQUIRE(btn != nullptr);
        lv_obj_t* label = UITest::button_label(btn);
        lv_obj_update_layout(test_screen());
        REQUIRE(lv_obj_get_height(label) == one_line_height(label));

        for (const int stacked : {1, 0, 1}) {
            CAPTURE(stacked);
            lv_subject_set_int(&stack_when, stacked);
            // A style landing after the restack must not change the rule.
            lv_obj_set_style_text_letter_space(label, stacked, LV_PART_MAIN);
            lv_obj_update_layout(test_screen());
            REQUIRE(lv_obj_get_style_flex_flow(btn, LV_PART_MAIN) ==
                    (stacked ? LV_FLEX_FLOW_COLUMN : LV_FLEX_FLOW_ROW));
            if (!wraps) {
                CHECK(lv_obj_get_height(label) == one_line_height(label));
                CHECK(label_inside(btn));
            } else if (stacked) {
                CHECK(lv_obj_get_style_height(label, LV_PART_MAIN) == LV_SIZE_CONTENT);
                CHECK(lv_obj_get_height(label) > one_line_height(label));
            }
        }
        lv_obj_delete(box);
    }
    stack_when.reset();
}

// A column button cannot hold style_min_width="content" (LVGL measures a column's
// content from its centered items, which feeds back into the width). However the
// minimum arrives, the button holds the wider of its icon and label plus its
// padding instead, and a stacked one returns to content when it unstacks.
TEST_CASE_METHOD(UiButtonTestFixture, "ui_button column holds a measured minimum, not content",
                 "[ui_button][xml][quick]") {
    static helix::Subject stack_when;
    stack_when.init_int(0);
    lv_xml_register_subject(nullptr, "test_button_stack_min", &stack_when);
    static lv_style_t content_min;
    lv_style_init(&content_min);
    lv_style_set_min_width(&content_min, LV_SIZE_CONTENT);

    enum class Arrives { Restack, Attribute, LateStyle };
    for (const Arrives how : {Arrives::Restack, Arrives::Attribute, Arrives::LateStyle}) {
        CAPTURE(static_cast<int>(how));
        lv_subject_set_int(&stack_when, 0);
        lv_obj_t* row = make_button_row(test_screen(), 300);
        std::vector<const char*> attrs{"width", "0",    "flex_grow", "1",
                                       "icon",  "tune", "text",      "Firmware Restart Now"};
        if (how != Arrives::LateStyle) {
            attrs.insert(attrs.end(), {"style_min_width", "content"});
        }
        if (how == Arrives::Restack) {
            attrs.insert(attrs.end(),
                         {"stacked_subject", "test_button_stack_min", "stacked_if_eq", "1"});
        } else {
            attrs.insert(attrs.end(), {"icon_position", "top"});
        }
        attrs.push_back(nullptr);
        lv_obj_t* btn = static_cast<lv_obj_t*>(lv_xml_create(row, "ui_button", attrs.data()));
        REQUIRE(btn != nullptr);
        make_sharing_button(row, "X");
        make_sharing_button(row, "Y");
        if (how == Arrives::Restack) {
            lv_subject_set_int(&stack_when, 1);
        }
        lv_obj_update_layout(test_screen());
        if (how == Arrives::LateStyle) {
            lv_obj_add_style(btn, &content_min, LV_PART_MAIN);
            helix::ui::UpdateQueue::instance().drain_until_empty();
            lv_refr_now(nullptr);
            lv_obj_update_layout(test_screen());
        }
        const int32_t measured = lv_obj_get_width(UITest::button_label(btn)) +
                                 lv_obj_get_style_space_left(btn, LV_PART_MAIN) +
                                 lv_obj_get_style_space_right(btn, LV_PART_MAIN);
        CHECK(lv_obj_get_style_min_width(btn, LV_PART_MAIN) == measured);
        CHECK(lv_obj_get_width(btn) >= measured);
        CHECK(label_inside(btn));

        if (how == Arrives::Restack) {
            lv_subject_set_int(&stack_when, 0);
            lv_obj_update_layout(test_screen());
            CHECK(lv_obj_get_style_min_width(btn, LV_PART_MAIN) == LV_SIZE_CONTENT);
        }
        lv_obj_delete(row);
    }
    stack_when.reset();
}

// A bound style (bind_style) dims an enabled button: the contrast pass keeps a
// local opacity only for the disabled look, which would otherwise outrank it.
TEST_CASE_METHOD(UiButtonTestFixture, "ui_button honors a style's opacity while enabled",
                 "[ui_button][contrast][quick]") {
    const char* attrs[] = {"text", "PLA", nullptr};
    lv_obj_t* btn = create_button(attrs);
    REQUIRE(btn != nullptr);

    static lv_style_t dim;
    static bool dim_ready = false;
    if (!dim_ready) {
        lv_style_init(&dim);
        lv_style_set_opa(&dim, LV_OPA_40);
        dim_ready = true;
    }
    lv_obj_add_style(btn, &dim, LV_PART_MAIN);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(10);
    CHECK(lv_obj_get_style_opa(btn, LV_PART_MAIN) == LV_OPA_40);

    // Disabled still reads as disabled, and enabling hands opacity back.
    lv_obj_add_state(btn, LV_STATE_DISABLED);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(10);
    CHECK(lv_obj_get_style_opa(btn, LV_PART_MAIN) == LV_OPA_50);
    lv_obj_remove_state(btn, LV_STATE_DISABLED);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    process_lvgl(10);
    CHECK(lv_obj_get_style_opa(btn, LV_PART_MAIN) == LV_OPA_40);
    lv_obj_remove_style(btn, &dim, LV_PART_MAIN);
}
