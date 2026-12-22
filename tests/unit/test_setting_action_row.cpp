// SPDX-License-Identifier: GPL-3.0-or-later
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/sample_checks.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <string>

#include "../catch_amalgamated.hpp"

namespace {

struct ActionRowFixture : LVGLUITestFixture {
    lv_subject_t* bp_ = nullptr;
    int saved_bp_ = 0;
    helix::Subject bound_{};
    char bound_buf_[32] = "0.8 mm";

    ActionRowFixture() {
        bp_ = lv_xml_get_subject(nullptr, "ui_breakpoint");
        REQUIRE(bp_ != nullptr);
        saved_bp_ = lv_subject_get_int(bp_);
        lv_xml_register_event_cb(nullptr, "test_action_row_noop", [](lv_event_t*) {});
        bound_.init_string(bound_buf_, nullptr, sizeof(bound_buf_), bound_buf_);
        lv_xml_register_subject(nullptr, "test_action_row_bound", &bound_);
    }
    ~ActionRowFixture() override {
        lv_subject_set_int(bp_, saved_bp_);
        helix::ui::UpdateQueue::instance().drain();
    }

    lv_obj_t* make(const char* description, const char* bind, const char* min_bp) {
        const char* attrs[] = {"name",
                               "row_under_test",
                               "label",
                               "Row",
                               "icon",
                               "cog",
                               "callback",
                               "test_action_row_noop",
                               "description",
                               description,
                               bind ? "bind_description" : nullptr,
                               bind,
                               bind ? "description_min_bp" : nullptr,
                               min_bp,
                               nullptr};
        auto* row =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "setting_action_row", attrs));
        REQUIRE(row != nullptr);
        process_lvgl(5);
        return row;
    }

    // Hidden if the widget or any ancestor up to `row` carries HIDDEN.
    static bool shown(lv_obj_t* row, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(row, name);
        REQUIRE(obj != nullptr);
        for (lv_obj_t* o = obj; o && o != row; o = lv_obj_get_parent(o)) {
            if (lv_obj_is_hidden(o))
                return false;
        }
        return true;
    }
};

} // namespace

TEST_CASE_METHOD(
    ActionRowFixture,
    "setting_action_row: description, status and info button follow text and breakpoint",
    "[xml][settings][setting_action_row]") {
    struct Row {
        const char* name;
        int created_bp;
        int bp; // set after creation
        const char* text;
        bool bound;
        bool description;
        bool status;
        bool info;
    };
    static constexpr Row kRows[] = {
        {"no description, small", 0, 0, "", false, false, false, false},
        {"no description, large", 3, 3, "", false, false, false, false},
        {"no description, shrunk", 3, 0, "", false, false, false, false},
        {"no description, grown", 0, 5, "", false, false, false, false},
        {"description, large", 3, 3, "Explains the row", false, true, false, false},
        {"description, shrunk", 3, 0, "Explains the row", false, false, false, true},
        {"bound status offers no empty popup", 0, 0, "", true, false, true, false},
    };
    for (const Row& r : kRows) {
        INFO(r.name);
        lv_subject_set_int(bp_, r.created_bp);
        lv_obj_t* row =
            make(r.text, r.bound ? "test_action_row_bound" : nullptr, r.bound ? "0" : nullptr);
        lv_subject_set_int(bp_, r.bp);
        process_lvgl(5);
        CHECK(shown(row, "description") == r.description);
        CHECK(shown(row, "status") == r.status);
        CHECK(shown(row, "info_btn") == r.info);
        if (r.bound) {
            CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(row, "status"))) == "0.8 mm");
        }
        lv_obj_delete(row);
    }
}

// A press must land on the row itself, or on the info button where it shows.
// When anything else inside takes it, PRESSED reaches the row only by bubbling,
// and LVGL clears it from the pointer's own target when a scroll starts: the
// row keeps its pressed transform for the whole drag and renders through a
// transform layer every frame.
TEST_CASE_METHOD(ActionRowFixture,
                 "setting_action_row: a press hits the row, or the info button where it shows",
                 "[setting_action_row]") {
    // Breakpoint 0 hides the description and shows the info button; 3 is the reverse.
    const int breakpoint = GENERATE(0, 3);
    CAPTURE(breakpoint);
    lv_subject_set_int(bp_, breakpoint);

    const char* attrs[] = {"label",       "Row",       "icon",
                           "cog",         "callback",  "test_action_row_noop",
                           "description", "Some help", nullptr};
    auto* row = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "setting_action_row", attrs));
    REQUIRE(row != nullptr);
    lv_obj_set_width(row, 600);
    process_lvgl(5);
    lv_obj_update_layout(test_screen());

    lv_obj_t* info = lv_obj_find_by_name(row, "info_btn");
    REQUIRE(info != nullptr);
    bool info_shown = true;
    for (lv_obj_t* o = info; o && o != row; o = lv_obj_get_parent(o))
        info_shown = info_shown && !lv_obj_is_hidden(o);
    REQUIRE(info_shown == (breakpoint == 0));
    lv_area_t info_area;
    lv_obj_get_coords(info, &info_area);

    lv_area_t a;
    lv_obj_get_coords(row, &a);
    bool hit_info = false;
    helix::test::SampleChecks samples;
    std::size_t probed = 0;
    for (int32_t x = a.x1 + 1; x < a.x2; x += 4) {
        for (int32_t y = a.y1 + 1; y < a.y2; y += 4) {
            lv_point_t p{x, y};
            lv_obj_t* hit = lv_indev_search_obj(row, &p);
            const bool over_info = info_shown && x >= info_area.x1 && x <= info_area.x2 &&
                                   y >= info_area.y1 && y <= info_area.y2;
            const std::string at = std::to_string(x) + "," + std::to_string(y);
            ++probed;
            if (over_info) {
                // The info button's own icon passes its press up to the button.
                SAMPLE_REQUIRE(samples, (hit == info || lv_obj_get_parent(hit) == info), at);
                hit_info = true;
            } else {
                SAMPLE_REQUIRE(samples, hit == row, at);
            }
        }
    }
    samples.done(probed);
    CHECK(hit_info == info_shown);

    lv_obj_delete(row);
}
