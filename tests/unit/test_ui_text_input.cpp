// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_text_input.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/subject.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "theme_manager.h"

#include <cstring>
#include <string>

#include "catch_amalgamated.hpp"

/**
 * @brief Unit tests for ui_text_input.cpp, registered as <text_input> by the shipped code.
 */

/**
 * @brief Helper to create a text_input widget with attributes
 * @param parent Parent object
 * @param attrs NULL-terminated key-value pairs
 * @return Created text_input widget or nullptr
 */
static lv_obj_t* create_text_input(lv_obj_t* parent, const char** attrs) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "text_input", attrs));
}

// placeholder_tag Translation Tests

#if LV_USE_TRANSLATION

#endif // LV_USE_TRANSLATION

// Two-way bind_text, multiline ordering, clear button, keyboard hint

namespace {

int g_clear_cb_calls = 0;

void test_clear_callback(lv_event_t* /*e*/) {
    ++g_clear_cb_calls;
}

} // namespace

class TextInputBindingFixture : public LVGLUITestFixture {
  public:
    TextInputBindingFixture() {
        std::memset(text_buf_, 0, sizeof(text_buf_));
        text_subject_.init_string(text_buf_, nullptr, sizeof(text_buf_), "initial");
        lv_xml_register_subject(nullptr, "ti_text_subject", &text_subject_);

        // A deliberately wrong type: bind_text must refuse it rather than
        // reinterpret an int subject's value as a char*.
        int_subject_.init_int(7);
        lv_xml_register_subject(nullptr, "ti_int_subject", &int_subject_);

        g_clear_cb_calls = 0;
        lv_xml_register_event_cb(nullptr, "ti_clear_cb", test_clear_callback);
    }

    ~TextInputBindingFixture() override {
        text_subject_.reset();
        int_subject_.reset();
    }

    lv_subject_t* text_subject() {
        return &text_subject_;
    }

  private:
    char text_buf_[64]{};
    helix::Subject text_subject_{};
    helix::Subject int_subject_{};
};

TEST_CASE_METHOD(TextInputBindingFixture,
                 "text_input with max_length takes a whole subject value, not its first character",
                 "[text_input][xml][bind_text]") {
    const char* attrs[] = {"bind_text", "ti_text_subject", "max_length", "12", nullptr};
    lv_obj_t* ta = create_text_input(test_screen(), attrs);
    REQUIRE(ta != nullptr);

    lv_subject_set_string(text_subject(), "7.5");
    CHECK(std::string(lv_textarea_get_text(ta)) == "7.5");
    CHECK(std::string(lv_subject_get_string(text_subject())) == "7.5");
}

TEST_CASE_METHOD(TextInputBindingFixture, "text_input bind_text refuses a bad subject",
                 "[text_input][xml][bind_text]") {
    SECTION("an unknown subject name leaves the widget usable but unbound") {
        const char* attrs[] = {"bind_text", "no_such_subject", nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        REQUIRE(ta != nullptr); // warns and continues, must not abort the parse

        lv_textarea_set_text(ta, "still editable");
        lv_obj_send_event(ta, LV_EVENT_VALUE_CHANGED, nullptr);
        CHECK(std::string(lv_textarea_get_text(ta)) == "still editable");
    }

    SECTION("an int subject is rejected rather than read as a char*") {
        // Binding this would hand lv_textarea_set_text() the integer 7 as a
        // pointer on the very first notify.
        const char* attrs[] = {"bind_text", "ti_int_subject", nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        REQUIRE(ta != nullptr);
        CHECK(std::string(lv_textarea_get_text(ta)).empty());
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "text_input fits one line of text inside a fixed height",
                 "[text_input][xml][padding]") {
    const int32_t space_md = theme_manager_get_spacing("space_md");
    REQUIRE(space_md > 2);

    SECTION("a fixed height shorter than a padded line shrinks the padding") {
        lv_obj_t* probe = create_text_input(test_screen(), nullptr);
        REQUIRE(probe != nullptr);
        const int32_t line_h =
            lv_font_get_line_height(lv_obj_get_style_text_font(probe, LV_PART_MAIN));
        const int32_t border = lv_obj_get_style_border_width(probe, LV_PART_MAIN);
        lv_obj_delete(probe);

        const std::string height = std::to_string(line_h + 2 * border + 4);
        const char* attrs[] = {"height", height.c_str(), nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        REQUIRE(ta != nullptr);
        lv_obj_update_layout(ta);
        lv_textarea_set_text(ta, "ZMorph EVO");

        CHECK(lv_obj_get_style_pad_top(ta, LV_PART_MAIN) == 2);
        CHECK(lv_obj_get_style_pad_bottom(ta, LV_PART_MAIN) == 2);
        CHECK(lv_obj_get_content_height(ta) >= line_h);
        // Without room for a line, the cursor-follow scroll never settles.
        for (int i = 0; i < 6; ++i) {
            process_lvgl(150);
            CHECK(lv_obj_get_scroll_y(ta) == 0);
        }
    }

    SECTION("a short multiline input keeps the full padding") {
        const char* attrs[] = {"multiline", "true", "height", "20", nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        REQUIRE(ta != nullptr);
        lv_obj_update_layout(ta);
        REQUIRE(lv_obj_get_height(ta) == 20);
        CHECK(lv_obj_get_style_pad_top(ta, LV_PART_MAIN) == space_md);
    }

    SECTION("a tall fixed height keeps the full padding") {
        const char* attrs[] = {"height", "400", nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        REQUIRE(ta != nullptr);
        lv_obj_update_layout(ta);
        CHECK(lv_obj_get_style_pad_top(ta, LV_PART_MAIN) == space_md);
    }
}

TEST_CASE_METHOD(TextInputBindingFixture,
                 "text_input clear button empties the field and calls back",
                 "[text_input][xml][clear_button]") {
    const char* none[] = {nullptr};
    lv_obj_t* bare = create_text_input(test_screen(), none);
    REQUIRE(bare != nullptr);
    CHECK(lv_obj_find_by_name(bare, "text_input_clear_btn") == nullptr);

    // A panel repopulates from the callback; an unknown name leaves the button working.
    const struct {
        const char* callback;
        int calls;
    } rows[] = {{"ti_clear_cb", 1}, {"no_such_cb", 0}};
    for (const auto& row : rows) {
        CAPTURE(row.callback);
        g_clear_cb_calls = 0;
        const char* attrs[] = {"show_clear_button", "true", "clear_callback", row.callback,
                               nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        lv_obj_t* btn = lv_obj_find_by_name(ta, "text_input_clear_btn");
        REQUIRE(btn != nullptr);
        CHECK(lv_obj_is_hidden(btn));

        lv_textarea_set_text(ta, "query");
        lv_obj_send_event(ta, LV_EVENT_VALUE_CHANGED, nullptr);
        REQUIRE_FALSE(lv_obj_is_hidden(btn));

        lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        CHECK(std::string(lv_textarea_get_text(ta)).empty());
        CHECK(lv_obj_is_hidden(btn));
        CHECK(g_clear_cb_calls == row.calls);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "text_input keyboard_hint comes only from a text_input's own tag",
                 "[text_input][xml][keyboard_hint]") {
    const struct {
        const char* value; ///< nullptr: no attribute
        KeyboardHint hint;
    } rows[] = {{"numeric", KeyboardHint::NUMERIC},
                {"text", KeyboardHint::TEXT},
                {nullptr, KeyboardHint::TEXT},
                {"emoji", KeyboardHint::TEXT}};
    for (const auto& row : rows) {
        CAPTURE(row.value ? row.value : "(absent)");
        const char* attrs[] = {row.value ? "keyboard_hint" : nullptr, row.value, nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        CHECK(ui_text_input_get_keyboard_hint(ta) == row.hint);
        lv_obj_delete(ta);
    }

    // user_data is shared territory (ui_button keeps a pointer there): without the
    // magic value, a foreign pointer's low bits would read as a hint.
    CHECK(ui_text_input_get_keyboard_hint(nullptr) == KeyboardHint::TEXT);
    lv_obj_t* foreign = lv_textarea_create(test_screen());
    CHECK(ui_text_input_get_keyboard_hint(foreign) == KeyboardHint::TEXT);
    int owner_payload = 0;
    lv_obj_set_user_data(foreign, &owner_payload);
    CHECK(ui_text_input_get_keyboard_hint(foreign) == KeyboardHint::TEXT);
}

// Suffix

namespace {

lv_area_t coords_of(lv_obj_t* obj) {
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    return a;
}

/// Right edge of the area the textarea's own text may occupy.
int32_t text_right_edge(lv_obj_t* ta) {
    return coords_of(ta).x2 - lv_obj_get_style_pad_right(ta, LV_PART_MAIN);
}

} // namespace

TEST_CASE_METHOD(TextInputBindingFixture, "text_input suffix sits inside the field after the text",
                 "[text_input][xml][suffix]") {
    SECTION("no suffix label unless asked for") {
        const char* attrs[] = {nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        REQUIRE(ta != nullptr);
        CHECK(lv_obj_find_by_name(ta, "text_input_suffix") == nullptr);
    }

    SECTION("static suffix: between the text area and the field's right edge") {
        const char* attrs[] = {"width", "300", "suffix", "mm/s", nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        REQUIRE(ta != nullptr);
        lv_obj_t* suffix = lv_obj_find_by_name(ta, "text_input_suffix");
        REQUIRE(suffix != nullptr);
        lv_obj_update_layout(ta);

        REQUIRE(std::string(lv_label_get_text(suffix)) == "mm/s");
        REQUIRE(lv_obj_get_width(suffix) > 0);
        const lv_area_t field = coords_of(ta);
        const lv_area_t label = coords_of(suffix);
        CHECK(label.x1 > text_right_edge(ta));
        CHECK(label.x2 <= field.x2);
    }

    SECTION("with a clear button: text, then suffix, then the button") {
        const char* attrs[] = {"width", "300",  "suffix", "mm", "show_clear_button",
                               "true",  nullptr};
        lv_obj_t* ta = create_text_input(test_screen(), attrs);
        REQUIRE(ta != nullptr);
        lv_textarea_set_text(ta, "12");
        lv_obj_send_event(ta, LV_EVENT_VALUE_CHANGED, nullptr);
        lv_obj_update_layout(ta);

        const lv_area_t label = coords_of(lv_obj_find_by_name(ta, "text_input_suffix"));
        const lv_area_t clear = coords_of(lv_obj_find_by_name(ta, "text_input_clear_btn"));
        CHECK(label.x1 > text_right_edge(ta));
        CHECK(label.x2 <= clear.x1);
        CHECK(clear.x2 <= coords_of(ta).x2);
    }
}

TEST_CASE_METHOD(TextInputBindingFixture, "text_input bind_suffix resizes the reserve to the unit",
                 "[text_input][xml][suffix]") {
    const char* plain_attrs[] = {"width", "300", nullptr};
    lv_obj_t* plain = create_text_input(test_screen(), plain_attrs);
    lv_obj_update_layout(plain);
    const int32_t base_pad = lv_obj_get_style_pad_right(plain, LV_PART_MAIN);

    lv_subject_set_string(text_subject(), "C");
    const char* attrs[] = {"width", "300", "bind_suffix", "ti_text_subject", nullptr};
    lv_obj_t* ta = create_text_input(test_screen(), attrs);
    REQUIRE(ta != nullptr);
    lv_obj_update_layout(ta);
    const int32_t narrow_pad = lv_obj_get_style_pad_right(ta, LV_PART_MAIN);
    CHECK(narrow_pad > base_pad);

    lv_subject_set_string(text_subject(), "mm/s mm/s");
    lv_obj_update_layout(ta);
    CHECK(lv_obj_get_style_pad_right(ta, LV_PART_MAIN) > narrow_pad);

    lv_subject_set_string(text_subject(), "");
    lv_obj_update_layout(ta);
    CHECK(lv_obj_get_style_pad_right(ta, LV_PART_MAIN) == base_pad);
}

TEST_CASE_METHOD(TextInputBindingFixture,
                 "text_input bind_text clips textarea when typing past subject buffer capacity",
                 "[text_input][xml][string_dedup]") {
    char small_buf[8]{};
    helix::Subject small_subject;
    small_subject.init_string(small_buf, nullptr, sizeof(small_buf), "");
    lv_xml_register_subject(nullptr, "ti_small_cap_subject", &small_subject);

    const char* attrs[] = {"width", "300", "bind_text", "ti_small_cap_subject", nullptr};
    lv_obj_t* ta = create_text_input(test_screen(), attrs);
    REQUIRE(ta != nullptr);

    // Fill the subject right up to its 7-char capacity.
    lv_textarea_set_text(ta, "abcdefg");
    lv_obj_send_event(ta, LV_EVENT_VALUE_CHANGED, nullptr);
    REQUIRE(std::string(lv_subject_get_string(&small_subject)) == "abcdefg");
    REQUIRE(std::string(lv_textarea_get_text(ta)) == "abcdefg");

    // Typing past capacity truncates at the subject; the truncating set_string
    // must still notify so textarea_text_observer_cb writes the clipped text back.
    lv_textarea_set_text(ta, "abcdefghij");
    lv_obj_send_event(ta, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK(std::string(lv_subject_get_string(&small_subject)) == "abcdefg");
    CHECK(std::string(lv_textarea_get_text(ta)) == "abcdefg");

    lv_obj_delete(ta);
    small_subject.reset();
}
