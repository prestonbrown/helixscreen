// SPDX-License-Identifier: GPL-3.0-or-later

// The side list rebuilds rows only when the defined object set changes; exclusions and the
// printing object, which changes many times a layer, restyle rows in place.

#include "ui_exclude_object_side_list.h"
#include "ui_gcode_viewer.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/gcode_layer_renderer_test_access.h"
#include "core/update_queue.h"
#include "gcode_layer_renderer.h"
#include "gcode_parser.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_excluded_objects_state.h"
#include "printer_state.h"
#include "theme_manager.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

std::vector<std::string> object_names(int n, const char* prefix = "obj_") {
    std::vector<std::string> names;
    for (int i = 0; i < n; ++i) {
        names.push_back(prefix + std::to_string(i));
    }
    return names;
}

std::vector<lv_obj_t*> rows_of(lv_obj_t* container) {
    std::vector<lv_obj_t*> rows;
    const uint32_t n = lv_obj_get_child_count(container);
    for (uint32_t i = 0; i < n; ++i) {
        rows.push_back(lv_obj_get_child(container, static_cast<int32_t>(i)));
    }
    return rows;
}

/// Whether @p row shows a visible label reading @p text. Checks what the user
/// sees, not how the row is built.
bool shows_text(lv_obj_t* row, const char* text) {
    const uint32_t n = lv_obj_get_child_count(row);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* child = lv_obj_get_child(row, static_cast<int32_t>(i));
        if (lv_obj_is_hidden(child) || lv_obj_get_style_opa(child, LV_PART_MAIN) == LV_OPA_TRANSP) {
            continue;
        }
        if (lv_obj_check_type(child, &lv_label_class)) {
            const char* t = lv_label_get_text(child);
            if (t && std::strcmp(t, text) == 0) {
                return true;
            }
        }
        if (shows_text(child, text)) {
            return true;
        }
    }
    return false;
}

class SideListFixture : public LVGLUITestFixture {
  public:
    SideListFixture() {
        objects().set_defined_objects(object_names(20));
        objects().set_current_object("obj_0");
        open(ExcludeTapMode::ExcludeOnly, exclude_side_list_geometry(false));
    }

    ~SideListFixture() override {
        list.destroy();
        objects().clear_objects();
        settle();
    }

    void open(ExcludeTapMode mode, SideListGeometry geom) {
        list.destroy();
        settle();
        list.create(
            test_screen(), &objects(), [this](const std::string& name) { taps.push_back(name); },
            mode, geom);
        settle();
        container = lv_obj_find_by_name(list.root(), "rows_container");
    }

    PrinterExcludedObjectsState& objects() {
        return state().excluded_objects_state();
    }

    void settle() {
        UpdateQueue::instance().drain();
        process_lvgl(400);
    }

    ExcludeObjectSideList list;
    lv_obj_t* container = nullptr;
    std::vector<std::string> taps;
};

} // namespace

TEST_CASE_METHOD(SideListFixture,
                 "Side list keeps its rows and scroll position when the printing object changes",
                 "[exclude_side_list]") {
    REQUIRE(container != nullptr);
    const auto before = rows_of(container);
    REQUIRE(before.size() == 20);

    lv_obj_scroll_to_y(container, 60, LV_ANIM_OFF);
    REQUIRE(lv_obj_get_scroll_y(container) == 60);

    objects().set_current_object("obj_5");
    settle();

    REQUIRE(rows_of(container) == before);
    CHECK(lv_obj_get_scroll_y(container) == 60);
    CHECK(shows_text(before[5], "Printing now"));
    CHECK_FALSE(shows_text(before[0], "Printing now"));
}

TEST_CASE_METHOD(SideListFixture, "Side list restyles an excluded row in place",
                 "[exclude_side_list]") {
    REQUIRE(container != nullptr);
    const auto before = rows_of(container);
    REQUIRE(before.size() == 20);
    REQUIRE(lv_obj_is_clickable(before[3]));
    REQUIRE(lv_obj_get_style_opa(before[3], LV_PART_MAIN) == LV_OPA_COVER);

    objects().set_excluded_objects({"obj_3"});
    settle();

    REQUIRE(rows_of(container) == before);
    CHECK_FALSE(lv_obj_is_clickable(before[3]));
    CHECK(lv_obj_get_style_opa(before[3], LV_PART_MAIN) == 150);
    CHECK(shows_text(before[3], "Excluded"));
    CHECK(lv_obj_is_clickable(before[4]));
    CHECK_FALSE(shows_text(before[4], "Excluded"));
}

TEST_CASE_METHOD(SideListFixture, "Side list rebuilds its rows when the defined objects change",
                 "[exclude_side_list]") {
    REQUIRE(container != nullptr);
    const auto before = rows_of(container);
    REQUIRE(before.size() == 20);

    objects().set_defined_objects(object_names(3, "part_"));
    settle();

    const auto after = rows_of(container);
    REQUIRE(after.size() == 3);
    for (lv_obj_t* row : after) {
        CHECK(std::find(before.begin(), before.end(), row) == before.end());
    }
    lv_obj_t* empty = lv_obj_find_by_name(list.root(), "empty_state");
    CHECK(lv_obj_is_hidden(empty));

    // No objects shows the empty state.
    objects().set_defined_objects({});
    settle();
    CHECK_FALSE(lv_obj_is_hidden(empty));
}

TEST_CASE_METHOD(SideListFixture, "Side list rows keep their height as the printing object moves",
                 "[exclude_side_list]") {
    const bool portrait_layout = GENERATE(false, true);
    CAPTURE(portrait_layout);
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    const int was = lv_subject_get_int(portrait);
    lv_subject_set_int(portrait, portrait_layout ? 1 : 0);
    open(ExcludeTapMode::ExcludeOnly, exclude_side_list_geometry(portrait_layout));
    REQUIRE(container != nullptr);

    // A short name, and one too long to fit beside a status.
    for (const size_t len : {4, 64}) {
        const std::string name = "Part_" + std::string(len, 'm');
        CAPTURE(len);
        objects().set_defined_objects({name, "obj_1"});
        objects().set_current_object("");
        settle();
        auto rows = rows_of(container);
        REQUIRE(rows.size() == 2);
        lv_obj_update_layout(container);
        const int32_t idle_h = lv_obj_get_height(rows[0]);

        objects().set_current_object(name);
        settle();
        lv_obj_update_layout(container);
        CHECK(lv_obj_get_height(rows[0]) == idle_h);

        objects().set_excluded_objects({name});
        settle();
        lv_obj_update_layout(container);
        CHECK(lv_obj_get_height(rows[0]) == idle_h);
        objects().set_excluded_objects({});
    }

    lv_subject_set_int(portrait, was);
}

namespace {
struct StateWatch {
    lv_obj_t* container = nullptr;
    std::vector<std::string> row_names_at_publish;
};

void record_rows(lv_observer_t* observer, lv_subject_t*) {
    auto* w = static_cast<StateWatch*>(lv_observer_get_user_data(observer));
    std::string names;
    const uint32_t n = lv_obj_get_child_count(w->container);
    for (uint32_t i = 0; i < n; ++i) {
        lv_obj_t* label = lv_obj_find_by_name(
            lv_obj_get_child(w->container, static_cast<int32_t>(i)), "object_name");
        names += label ? lv_label_get_text(label) : "?";
        names += ",";
    }
    w->row_names_at_publish.push_back(names);
}
} // namespace

TEST_CASE_METHOD(SideListFixture, "Side list never publishes a new object's state onto an old row",
                 "[exclude_side_list]") {
    REQUIRE(container != nullptr);
    objects().set_defined_objects({"old_a", "old_b"});
    objects().set_current_object("old_a");
    settle();
    REQUIRE(rows_of(container).size() == 2);

    lv_subject_t* row1 = lv_xml_get_subject(nullptr, "exclude_row_state_1");
    REQUIRE(row1 != nullptr);
    StateWatch watch{container, {}};
    lv_observer_t* obs = lv_subject_add_observer(row1, record_rows, &watch);
    watch.row_names_at_publish.clear(); // the add fires once

    // The excluded-version observer is queued before the defined-version one,
    // so it runs while the rows still show the old list.
    objects().set_excluded_objects({"new_d"});
    objects().set_defined_objects({"new_c", "new_d"});
    settle();
    lv_observer_delete(obs);

    REQUIRE_FALSE(watch.row_names_at_publish.empty());
    for (const auto& names : watch.row_names_at_publish) {
        INFO("rows when row 1's state was published: " << names);
        CHECK(names.find("old_") == std::string::npos);
    }
    CHECK(shows_text(rows_of(container)[1], "Excluded"));
}

TEST_CASE_METHOD(SideListFixture,
                 "A row whose name the font cannot draw reads Object <n> and taps the real name",
                 "[exclude_side_list][object_display_name]") {
    const std::string cjk = "\xE7\xAB\x8B\xE6\x96\xB9\xE4\xBD\x93"; // 立方体
    objects().set_defined_objects({"Cube_id_0", cjk});
    settle();
    const auto rows = rows_of(container);
    REQUIRE(rows.size() == 2);

    CHECK(shows_text(rows[0], "Cube_id_0"));
    CHECK(shows_text(rows[1], "Object 2"));
    CHECK_FALSE(shows_text(rows[1], cjk.c_str()));

    lv_obj_send_event(rows[1], LV_EVENT_CLICKED, nullptr);
    REQUIRE(taps.size() == 1);
    CHECK(taps[0] == cjk);
}

TEST_CASE_METHOD(SideListFixture, "In toggle mode a picked row reads Excluded and stays tappable",
                 "[exclude_side_list][pre_start_exclude]") {
    objects().set_current_object("");
    open(ExcludeTapMode::Toggle, exclude_side_list_geometry(false));
    REQUIRE(container != nullptr);

    objects().set_excluded_objects({"obj_3"});
    settle();

    const auto rows = rows_of(container);
    CHECK(lv_obj_is_clickable(rows[3]));
    CHECK(lv_obj_get_style_opa(rows[3], LV_PART_MAIN) == 150);
    CHECK(shows_text(rows[3], "Excluded"));
    CHECK_FALSE(shows_text(rows[4], "Excluded"));

    lv_obj_send_event(rows[3], LV_EVENT_CLICKED, nullptr);
    REQUIRE(taps.size() == 1);
    CHECK(taps[0] == "obj_3");
}

TEST_CASE_METHOD(LVGLUITestFixture, "Each open side list's close button closes only that list",
                 "[exclude_side_list][pre_start_exclude]") {
    PrinterExcludedObjectsState first_state;
    PrinterExcludedObjectsState second_state;
    first_state.init_subjects(false);
    second_state.init_subjects(false);
    first_state.set_defined_objects({"a0", "a1"});
    second_state.set_defined_objects({"b0", "b1"});

    int first_closed = 0;
    int second_closed = 0;
    {
        ExcludeObjectSideList first;
        ExcludeObjectSideList second;
        first.set_close_callback([&] { ++first_closed; });
        second.set_close_callback([&] { ++second_closed; });
        first.create(test_screen(), &first_state, {}, ExcludeTapMode::ExcludeOnly,
                     exclude_side_list_geometry(false));
        second.create(test_screen(), &second_state, {}, ExcludeTapMode::ExcludeOnly,
                      exclude_side_list_geometry(false));
        UpdateQueue::instance().drain();

        lv_obj_send_event(lv_obj_find_by_name(first.root(), "close_btn"), LV_EVENT_CLICKED,
                          nullptr);
        CHECK(first_closed == 1);
        CHECK(second_closed == 0);

        lv_obj_send_event(lv_obj_find_by_name(second.root(), "close_btn"), LV_EVENT_CLICKED,
                          nullptr);
        CHECK(second_closed == 1);

        first.destroy();
        second.destroy();
        UpdateQueue::instance().drain();
        process_lvgl(50);
    }
    first_state.deinit_subjects();
    second_state.deinit_subjects();
}

namespace {
/// A 2D viewer drawing one segment for "obj_4", so a highlight has an object to land on.
lv_obj_t* make_viewer_with_obj_4(helix::gcode::GCodeLayerRenderer*& renderer) {
    auto file = std::make_unique<helix::gcode::ParsedGCodeFile>();
    helix::gcode::Layer layer;
    layer.z_height = 0.2f;
    helix::gcode::ToolpathSegment seg;
    seg.start = {10.0f, 10.0f, 0.2f};
    seg.end = {50.0f, 10.0f, 0.2f};
    seg.is_extrusion = true;
    seg.object_name_index = file->intern_object_name("obj_4");
    layer.segments.push_back(seg);
    layer.bounding_box.expand(seg.start);
    layer.bounding_box.expand(seg.end);
    file->global_bounding_box = layer.bounding_box;
    layer.segment_count_extrusion = 1;
    file->layers.push_back(std::move(layer));
    file->total_segments = 1;

    lv_obj_t* viewer = helix::ui::gcode_viewer_create(lv_screen_active());
    lv_obj_set_size(viewer, 200, 200);
    lv_obj_update_layout(viewer);
    helix::ui::gcode_viewer_set_render_mode(viewer, helix::GcodeViewerRenderMode::Layer2D);
    renderer = helix::test_access::gcode_viewer_show_2d(viewer, std::move(file));
    return viewer;
}
} // namespace

TEST_CASE_METHOD(SideListFixture, "Only exclude-only mode highlights a tapped row in the viewer",
                 "[exclude_side_list][pre_start_exclude]") {
    const bool toggle = GENERATE(false, true);
    INFO((toggle ? "toggle" : "exclude-only"));
    open(toggle ? ExcludeTapMode::Toggle : ExcludeTapMode::ExcludeOnly,
         exclude_side_list_geometry(false));
    REQUIRE(container != nullptr);

    helix::gcode::GCodeLayerRenderer* renderer = nullptr;
    lv_obj_t* viewer = make_viewer_with_obj_4(renderer);
    REQUIRE(renderer != nullptr);
    list.set_gcode_viewer(viewer);

    lv_obj_send_event(rows_of(container)[4], LV_EVENT_CLICKED, nullptr);
    REQUIRE(taps.size() == 1);

    const auto& highlighted =
        helix::gcode::GCodeLayerRendererTestAccess::selection(*renderer).highlighted();
    if (toggle) {
        CHECK(highlighted.empty());
    } else {
        CHECK(highlighted == std::unordered_set<std::string>{"obj_4"});
    }

    list.set_gcode_viewer(nullptr);
    lv_obj_delete(viewer);
}

TEST_CASE_METHOD(SideListFixture, "A destroyed list's rows deliver no taps before they are deleted",
                 "[exclude_side_list][pre_start_exclude]") {
    REQUIRE(container != nullptr);
    lv_obj_t* row = rows_of(container)[2];
    list.destroy();
    // The rows are deleted asynchronously, so this one is still alive here.
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    CHECK(taps.empty());
    settle();
}
