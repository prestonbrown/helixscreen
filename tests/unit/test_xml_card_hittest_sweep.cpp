// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// A component whose root takes a click handler must not have decorative children that
// swallow the press: a plain <lv_obj> is CLICKABLE by default and lv_indev_search_obj()
// returns the deepest hit, so those carry clickable="false" event_bubble="true" (#1101).

#include "ui_swatch.h"

#include "../test_fixtures.h"
#include "core/subject.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

lv_obj_t* hit_at(lv_obj_t* screen, int32_t x, int32_t y) {
    lv_point_t p{x, y};
    return lv_indev_search_obj(screen, &p);
}

std::string name_of(lv_obj_t* obj) {
    if (obj == nullptr)
        return "<null>";
    const char* n = lv_obj_get_name(obj);
    return n != nullptr ? n : "<unnamed>";
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "a tap on a card's decorative parts reaches the card's root",
                 "[xml][hittest][sweep]") {
    helix::ui::register_swatch_paint_widget();
    // notification_history_item binds its row to subjects named by its props; with
    // has_action set the row is clickable.
    helix::Subject severity{}, has_message{}, has_action{}, title_subj{}, message_subj{},
        time_subj{};
    char title_buf[32], message_buf[32], time_buf[16];
    severity.init_int(0);
    has_message.init_int(1);
    has_action.init_int(1);
    title_subj.init_string(title_buf, nullptr, sizeof(title_buf), "Filament runout");
    message_subj.init_string(message_buf, nullptr, sizeof(message_buf), "Slot 1");
    time_subj.init_string(time_buf, nullptr, sizeof(time_buf), "12:01");
    struct Named {
        const char* name;
        lv_subject_t* subject;
    };
    const Named subjects[] = {
        {"hittest_row_severity", &severity},     {"hittest_row_has_message", &has_message},
        {"hittest_row_has_action", &has_action}, {"hittest_row_title", &title_subj},
        {"hittest_row_message", &message_subj},  {"hittest_row_time", &time_subj}};
    for (const auto& s : subjects) {
        lv_xml_register_subject(nullptr, s.name, s.subject);
    }

    struct Row {
        const char* component;
        std::vector<const char*> files; // under ui_xml/
        std::vector<const char*> attrs;
        int width; // as its container gives it; 0 keeps its own
        std::vector<const char*> parts;
    };
    const Row rows[] = {
        {"timelapse_video_card",
         {"timelapse_video_card"},
         {"filename", "some_timelapse_video.mp4", "file_info", "12 MB · today"},
         200,
         {"metadata_overlay", "filename_label", "file_info_label", "image_area"}},
        {"nozzle_temp_row",
         {"components/nozzle_temp_row"},
         {"tool_name", "T0", "tool_short", "Tool 1", "tool_number", "1"},
         300,
         {"value_group", "temp_label", "tool_left_group", "tool_label_long"}},
        {"nozzle_temp_bed_row",
         {"components/nozzle_temp_bed_row"},
         {},
         300,
         {"bed_left_group", "value_group"}},
        {"ams_current_tool",
         {"components/color_swatch", "components/color_dot", "ams_current_tool"},
         {},
         0,
         {"color_swatch"}},
        {"notification_history_item",
         {"notification_history_item"},
         {"severity_subject", "hittest_row_severity", "title_subject", "hittest_row_title",
          "message_subject", "hittest_row_message", "has_message_subject",
          "hittest_row_has_message", "timestamp_subject", "hittest_row_time", "has_action_subject",
          "hittest_row_has_action"},
         400,
         {"item_title", "item_message"}},
    };

    for (const auto& row : rows) {
        INFO(row.component);
        for (const char* file : row.files) {
            REQUIRE(register_component(file));
        }
        std::vector<const char*> attrs = row.attrs;
        attrs.push_back(nullptr);
        lv_obj_t* root = create_component(row.component, attrs.data());
        REQUIRE(root != nullptr);
        if (row.width > 0) {
            lv_obj_set_width(root, row.width);
        }
        // ams_current_tool hides itself unless an AMS tool is active.
        lv_obj_set_hidden(root, false);
        lv_obj_update_layout(root);

        for (const char* part : row.parts) {
            CAPTURE(part);
            lv_obj_t* target = lv_obj_find_by_name(root, part);
            REQUIRE(target != nullptr);
            lv_area_t a;
            lv_obj_get_coords(target, &a);
            lv_obj_t* got = hit_at(test_screen(), (a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2);
            INFO("tap resolved to: " << name_of(got));
            CHECK(got == root);
        }
        lv_obj_delete(root);
    }

    for (const auto& s : subjects) {
        lv_xml_unregister_subject(nullptr, s.name);
        helix::subject_reset(s.subject);
    }
}
