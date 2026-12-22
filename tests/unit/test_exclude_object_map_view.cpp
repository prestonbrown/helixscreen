// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_exclude_object_map_view.h"

#include "../test_fixtures.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

using helix::ui::ExcludeObjectMapView;
using helix::ui::ExcludeTapMode;

TEST_CASE("Coordinate mapping: mm to pixels", "[exclude_map][coords]") {
    SECTION("square bed in square viewport") {
        auto mapper = ExcludeObjectMapView::CoordMapper(235.0f, 235.0f, 400, 400);
        auto [px, py] = mapper.mm_to_px(0.0f, 0.0f);
        REQUIRE_THAT(px, Catch::Matchers::WithinAbs(0.0f, 0.5f));
        REQUIRE_THAT(py, Catch::Matchers::WithinAbs(400.0f, 0.5f));

        auto [cx, cy] = mapper.mm_to_px(117.5f, 117.5f);
        REQUIRE_THAT(cx, Catch::Matchers::WithinAbs(200.0f, 0.5f));
        REQUIRE_THAT(cy, Catch::Matchers::WithinAbs(200.0f, 0.5f));
    }

    SECTION("rectangular bed — width-limited") {
        auto mapper = ExcludeObjectMapView::CoordMapper(350.0f, 200.0f, 400, 400);
        auto [cx, cy] = mapper.mm_to_px(175.0f, 100.0f);
        REQUIRE_THAT(cx, Catch::Matchers::WithinAbs(200.0f, 0.5f));
        REQUIRE_THAT(cy, Catch::Matchers::WithinAbs(200.0f, 0.5f));
    }

    SECTION("bbox_to_rect") {
        auto mapper = ExcludeObjectMapView::CoordMapper(235.0f, 235.0f, 470, 470);
        auto rect = mapper.bbox_to_rect({10.0f, 10.0f}, {60.0f, 40.0f});
        REQUIRE_THAT(rect.w, Catch::Matchers::WithinAbs(100.0f, 0.5f));
        REQUIRE_THAT(rect.h, Catch::Matchers::WithinAbs(60.0f, 0.5f));
    }

    SECTION("minimum rect size enforced") {
        auto mapper = ExcludeObjectMapView::CoordMapper(350.0f, 350.0f, 400, 400);
        auto rect = mapper.bbox_to_rect({100.0f, 100.0f}, {101.0f, 101.0f});
        REQUIRE(rect.w >= 28.0f);
        REQUIRE(rect.h >= 28.0f);
    }
}

#include "core/update_queue.h"
#include "printer_excluded_objects_state.h"

namespace {
// Seed a handful of objects with bounding boxes so create() allocates the
// canvas draw buffer and draws first-layer outlines into it.
void seed_objects(helix::PrinterExcludedObjectsState& st) {
    using ObjectInfo = helix::PrinterExcludedObjectsState::ObjectInfo;
    std::vector<ObjectInfo> objs;
    for (int i = 0; i < 3; ++i) {
        ObjectInfo o;
        o.name = "OBJ_" + std::to_string(i);
        float base = 20.0f + static_cast<float>(i) * 40.0f;
        o.bbox_min = {base, base};
        o.bbox_max = {base + 30.0f, base + 30.0f};
        o.center = {base + 15.0f, base + 15.0f};
        o.has_bbox = true;
        o.has_center = true;
        // Triangle polygon so draw_first_layer_outlines renders to the canvas.
        o.polygon = {{base, base}, {base + 30.0f, base}, {base + 15.0f, base + 30.0f}};
        objs.push_back(std::move(o));
    }
    st.set_defined_objects_with_geometry(objs);
}
} // namespace

class ExcludeObjectMapViewTestAccess {
  public:
    static lv_obj_t* rect_for(const ExcludeObjectMapView& view, const std::string& name) {
        for (const auto& r : view.object_rects_) {
            if (r.name == name) {
                return r.rect;
            }
        }
        return nullptr;
    }
    /// Strongest outline alpha drawn within 2px of the bed point (x_mm, y_mm).
    static int outline_alpha_near(const ExcludeObjectMapView& view, float x_mm, float y_mm) {
        return alpha_within(view, x_mm, y_mm, 2, nullptr);
    }
    /// Strongest alpha within @p radius px of the point; @p lit counts the pixels drawn.
    static int alpha_within(const ExcludeObjectMapView& view, float x_mm, float y_mm, int radius,
                            int* lit) {
        lv_obj_t* canvas = view.canvas_;
        if (!canvas || !view.mapper_) {
            return -1;
        }
        const auto [px, py] = view.mapper_->mm_to_px(x_mm, y_mm);
        const int32_t w = lv_obj_get_width(canvas);
        const int32_t h = lv_obj_get_height(canvas);
        int best = 0;
        if (lit) {
            *lit = 0;
        }
        for (int32_t dy = -radius; dy <= radius; ++dy) {
            for (int32_t dx = -radius; dx <= radius; ++dx) {
                const int32_t x = static_cast<int32_t>(px) + dx;
                const int32_t y = static_cast<int32_t>(py) + dy;
                if (x < 0 || y < 0 || x >= w || y >= h) {
                    continue;
                }
                const int alpha = lv_canvas_get_px(canvas, x, y).alpha;
                best = std::max(best, alpha);
                if (lit && alpha > 0) {
                    ++*lit;
                }
            }
        }
        return best;
    }
    static int canvas_width(const ExcludeObjectMapView& view) {
        return view.canvas_ ? lv_obj_get_width(view.canvas_) : -1;
    }
    static const lv_draw_buf_t* canvas_buf(const ExcludeObjectMapView& view) {
        return view.canvas_buf_;
    }
    static size_t rect_count(const ExcludeObjectMapView& view) {
        return view.object_rects_.size();
    }
};

namespace {

struct MapFixture : XMLTestFixture {
    helix::PrinterExcludedObjectsState* st = nullptr;
    const helix::BedDimensions bed = helix::bed_dimensions_from_volume(0.0f, 235.0f, 0.0f, 235.0f);

    MapFixture() {
        REQUIRE(register_component("components/exclude_object_map"));
        REQUIRE(register_component("components/exclude_object_rect"));
        REQUIRE(register_component("components/exclude_object_map_mini"));
        st = &state().excluded_objects_state();
        seed_objects(*st);
    }

    void open(ExcludeObjectMapView& view, ExcludeTapMode mode = ExcludeTapMode::ExcludeOnly,
              std::function<void(const std::string&)> on_tap = {}, lv_obj_t* parent = nullptr,
              helix::ui::ExcludeMapMode map_mode = helix::ui::ExcludeMapMode::Interactive) {
        view.create(parent ? parent : test_screen(), st, bed, on_tap, mode, nullptr, map_mode);
        process_lvgl(50);
    }

    void exclude(const char* name) {
        st->set_excluded_objects({name});
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
    }
};

lv_obj_t* make_host(int w, int h) {
    lv_obj_t* host = lv_obj_create(lv_screen_active());
    lv_obj_set_size(host, w, h);
    lv_obj_set_style_pad_all(host, 0, 0);
    lv_obj_set_flex_flow(host, LV_FLEX_FLOW_COLUMN);
    return host;
}

} // namespace

TEST_CASE_METHOD(MapFixture, "ExcludeObjectMapView create/destroy roundtrip is crash-free",
                 "[exclude_map][lifecycle]") {
    auto view = std::make_unique<ExcludeObjectMapView>();
    open(*view);
    REQUIRE(view->is_active());
    lv_obj_t* close = lv_obj_find_by_name(view->root(), "close_btn");
    REQUIRE(close != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(close));

    // The root is deleted asynchronously, so destroy() severs the canvas from its draw buffer
    // before freeing it; the view reports inactive at once.
    view->destroy();
    REQUIRE_FALSE(view->is_active());
    process_lvgl(50);

    view->destroy(); // idempotent
    REQUIRE_FALSE(view->is_active());

    // An owner can hide the close button.
    view->set_close_visible(false);
    open(*view);
    close = lv_obj_find_by_name(view->root(), "close_btn");
    REQUIRE(close != nullptr);
    CHECK(lv_obj_is_hidden(close));

    view.reset();
    process_lvgl(20);
}

TEST_CASE_METHOD(MapFixture, "ExcludeObjectMapView destructor cleans up without explicit destroy",
                 "[exclude_map][lifecycle]") {
    const uint32_t baseline_children = lv_obj_get_child_count(test_screen());
    {
        ExcludeObjectMapView view;
        open(view);
        REQUIRE(view.is_active());
        REQUIRE(lv_obj_get_child_count(test_screen()) > baseline_children);
    }
    process_lvgl(50);
    // Only destroy() removes root_ from the screen and frees the draw buffer.
    REQUIRE(lv_obj_get_child_count(test_screen()) == baseline_children);
}

TEST_CASE_METHOD(MapFixture, "A rect tap follows the tap mode, excluded or not",
                 "[exclude_map][pre_start_exclude]") {
    const bool toggle = GENERATE(true, false);
    CAPTURE(toggle);
    std::vector<std::string> taps;
    ExcludeObjectMapView view;
    open(view, toggle ? ExcludeTapMode::Toggle : ExcludeTapMode::ExcludeOnly,
         [&](const std::string& name) { taps.push_back(name); });
    exclude("OBJ_1");

    lv_obj_t* rect = ExcludeObjectMapViewTestAccess::rect_for(view, "OBJ_1");
    REQUIRE(rect != nullptr);
    CHECK(lv_obj_is_clickable(rect) == toggle);
    if (toggle) {
        lv_obj_send_event(rect, LV_EVENT_CLICKED, nullptr);
        CHECK(taps == std::vector<std::string>{"OBJ_1"});
    }
    view.destroy();
    process_lvgl(20);
}

TEST_CASE_METHOD(MapFixture, "A tap or close reaches only the map view it is on",
                 "[exclude_map][pre_start_exclude]") {
    std::vector<std::string> first_taps;
    std::vector<std::string> second_taps;
    int first_closed = 0;
    int second_closed = 0;
    ExcludeObjectMapView first;
    ExcludeObjectMapView second;
    first.set_close_callback([&] { ++first_closed; });
    second.set_close_callback([&] { ++second_closed; });
    open(first, ExcludeTapMode::Toggle,
         [&](const std::string& name) { first_taps.push_back(name); });
    open(second, ExcludeTapMode::Toggle,
         [&](const std::string& name) { second_taps.push_back(name); });

    lv_obj_t* rect = ExcludeObjectMapViewTestAccess::rect_for(second, "OBJ_2");
    REQUIRE(rect);
    lv_obj_send_event(rect, LV_EVENT_CLICKED, nullptr);
    CHECK(first_taps.empty());
    CHECK(second_taps == std::vector<std::string>{"OBJ_2"});

    lv_obj_send_event(lv_obj_find_by_name(first.root(), "close_btn"), LV_EVENT_CLICKED, nullptr);
    CHECK(first_closed == 1);
    CHECK(second_closed == 0);
    lv_obj_send_event(lv_obj_find_by_name(second.root(), "close_btn"), LV_EVENT_CLICKED, nullptr);
    CHECK(second_closed == 1);

    first.destroy();
    second.destroy();
    process_lvgl(20);
}

TEST_CASE_METHOD(MapFixture,
                 "Map outlines come from the map's own copy once the source parse is gone",
                 "[exclude_map][pre_start_exclude]") {
    // Only the parse knows OBJ_1's outline.
    {
        using ObjectInfo = helix::PrinterExcludedObjectsState::ObjectInfo;
        std::vector<ObjectInfo> objs;
        for (const auto& name : st->get_defined_objects()) {
            ObjectInfo o = *st->get_object_geometry(name);
            o.polygon.clear();
            objs.push_back(std::move(o));
        }
        st->set_defined_objects_with_geometry(objs);
    }

    auto parsed = std::make_unique<helix::gcode::ParsedGCodeFile>();
    helix::gcode::Layer layer0;
    const int16_t idx = parsed->intern_object_name("OBJ_1");
    const std::vector<glm::vec3> square = {
        {60, 60, 0.2f}, {90, 60, 0.2f}, {90, 90, 0.2f}, {60, 90, 0.2f}};
    for (size_t i = 0; i < square.size(); ++i) {
        helix::gcode::ToolpathSegment seg;
        seg.start = square[i];
        seg.end = square[(i + 1) % square.size()];
        seg.is_extrusion = true;
        seg.object_name_index = idx;
        layer0.segments.push_back(seg);
    }
    parsed->layers.push_back(std::move(layer0));

    ExcludeObjectMapView view;
    view.create(test_screen(), st, bed, {}, ExcludeTapMode::Toggle, parsed.get());
    process_lvgl(50);
    // Midpoint of the hull's bottom edge, (60,60)-(90,60).
    REQUIRE(ExcludeObjectMapViewTestAccess::outline_alpha_near(view, 75.0f, 60.0f) > 0);

    // The viewer frees its parse on clear while the map stays open.
    parsed.reset();
    exclude("OBJ_1");

    const int picked = ExcludeObjectMapViewTestAccess::outline_alpha_near(view, 75.0f, 60.0f);
    CHECK(picked > 0);
    CHECK(picked <= static_cast<int>(helix::ui::object_badge_opa(true)));

    view.destroy();
    process_lvgl(20);
}

TEST_CASE_METHOD(MapFixture, "Every object rect and its badge fit inside the map's plate",
                 "[exclude_map][fit]") {
    using ObjectInfo = helix::PrinterExcludedObjectsState::ObjectInfo;
    std::vector<ObjectInfo> objs;
    // Objects at the corners of their extent, long names as slicers emit them.
    const std::vector<std::pair<glm::vec2, glm::vec2>> boxes = {
        {{10, 10}, {40, 40}}, {{95, 10}, {125, 40}}, {{10, 76}, {40, 106}}, {{95, 76}, {125, 106}}};
    for (size_t i = 0; i < boxes.size(); ++i) {
        ObjectInfo o;
        o.name = "Cylinder_id_" + std::to_string(i) + "_copy_0_with_a_long_slicer_name";
        o.bbox_min = boxes[i].first;
        o.bbox_max = boxes[i].second;
        o.center = (o.bbox_min + o.bbox_max) * 0.5f;
        o.has_bbox = true;
        o.has_center = true;
        o.polygon = {o.bbox_min, {o.bbox_max.x, o.bbox_min.y}, o.bbox_max};
        objs.push_back(std::move(o));
    }
    st->set_defined_objects_with_geometry(objs);

    lv_obj_t* card = lv_obj_create(test_screen());
    lv_obj_set_size(card, 420, 160);
    ExcludeObjectMapView view;
    open(view, ExcludeTapMode::Toggle, {}, card);
    REQUIRE(view.is_active());
    lv_obj_update_layout(test_screen());

    lv_obj_t* plate = lv_obj_find_by_name(view.root(), "plate_area");
    REQUIRE(plate);
    lv_area_t plate_area;
    lv_obj_get_coords(plate, &plate_area);

    for (size_t i = 0; i < boxes.size(); ++i) {
        const std::string name = "obj_rect_" + std::to_string(i);
        INFO(name);
        lv_obj_t* rect = lv_obj_find_by_name(view.root(), name.c_str());
        REQUIRE(rect);
        lv_obj_t* disc = lv_obj_get_child(rect, 0);
        REQUIRE(disc);
        for (lv_obj_t* obj : {rect, disc}) {
            lv_area_t a;
            lv_obj_get_coords(obj, &a);
            REQUIRE(lv_area_get_width(&a) > 0);
            CHECK(a.x1 >= plate_area.x1);
            CHECK(a.y1 >= plate_area.y1);
            CHECK(a.x2 <= plate_area.x2);
            CHECK(a.y2 <= plate_area.y2);
        }
    }

    view.destroy();
    process_lvgl(20);
}

TEST_CASE_METHOD(MapFixture, "Mini map follows a skip and offers nothing to tap",
                 "[exclude_map][mini]") {
    ExcludeObjectMapView view;
    open(view, ExcludeTapMode::ExcludeOnly, {}, make_host(160, 140),
         helix::ui::ExcludeMapMode::Mini);
    REQUIRE(view.is_active());

    CHECK_FALSE(lv_obj_is_ignore_layout(view.root()));
    CHECK(lv_obj_get_width(view.root()) == 160);
    CHECK(lv_obj_get_height(view.root()) == 140);
    CHECK(ExcludeObjectMapViewTestAccess::rect_count(view) == 0);
    CHECK(lv_obj_find_by_name(view.root(), "close_btn") == nullptr);
    CHECK(lv_obj_find_by_name(view.root(), "plate_dims_label") == nullptr);
    CHECK(ExcludeObjectMapViewTestAccess::canvas_width(view) == 160);

    // The midpoint of OBJ_1's bottom edge, (60,60)-(90,60).
    const int before = ExcludeObjectMapViewTestAccess::outline_alpha_near(view, 75.0f, 60.0f);
    CHECK(before > 0);
    st->set_current_object("OBJ_1");
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    CHECK(ExcludeObjectMapViewTestAccess::outline_alpha_near(view, 75.0f, 60.0f) > before);

    int lit = 0;
    ExcludeObjectMapViewTestAccess::alpha_within(view, 75.0f, 70.0f, 3, &lit);
    CHECK(lit == 0);
    exclude("OBJ_1");
    ExcludeObjectMapViewTestAccess::alpha_within(view, 75.0f, 70.0f, 3, &lit);
    CHECK(lit > 0);

    view.destroy();
    process_lvgl(20);
}

TEST_CASE_METHOD(MapFixture, "Map view rebuilds its surface when its slot is resized",
                 "[exclude_map][mini][resize]") {
    const bool mini = GENERATE(true, false);
    CAPTURE(mini);
    lv_obj_t* host = mini ? make_host(120, 100) : lv_obj_create(test_screen());
    if (!mini) {
        lv_obj_set_size(host, 300, 240);
    }
    ExcludeObjectMapView view;
    open(view, ExcludeTapMode::ExcludeOnly, {}, host,
         mini ? helix::ui::ExcludeMapMode::Mini : helix::ui::ExcludeMapMode::Interactive);
    const size_t rects = mini ? 0 : 3;
    REQUIRE(ExcludeObjectMapViewTestAccess::rect_count(view) == rects);
    const lv_draw_buf_t* first_buf = ExcludeObjectMapViewTestAccess::canvas_buf(view);
    REQUIRE(ExcludeObjectMapViewTestAccess::outline_alpha_near(view, 75.0f, 60.0f) > 0);

    if (mini) {
        view.resize(); // an unchanged slot keeps its buffer
        CHECK(ExcludeObjectMapViewTestAccess::canvas_buf(view) == first_buf);
    }
    lv_obj_set_size(host, mini ? 240 : 400, mini ? 200 : 300);
    view.resize();
    if (mini) {
        CHECK(ExcludeObjectMapViewTestAccess::canvas_width(view) == 240);
        CHECK(ExcludeObjectMapViewTestAccess::canvas_buf(view) != first_buf);
    } else {
        CHECK(lv_obj_find_by_name(view.root(), "close_btn") != nullptr);
    }
    CHECK(ExcludeObjectMapViewTestAccess::rect_count(view) == rects);
    CHECK(ExcludeObjectMapViewTestAccess::outline_alpha_near(view, 75.0f, 60.0f) > 0);

    view.destroy();
    process_lvgl(20);
}

TEST_CASE_METHOD(MapFixture, "ExcludeObjectMapView destroy runs no queued callback",
                 "[exclude_map][lifecycle][drain_reentrancy]") {
    auto view = std::make_unique<ExcludeObjectMapView>();
    open(*view);

    bool ran = false;
    helix::ui::UpdateQueue::instance().queue("test::drain_canary", [&ran]() { ran = true; });
    view->destroy();
    CHECK_FALSE(ran);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(ran);
    view.reset();
    process_lvgl(20);
}

TEST_CASE_METHOD(MapFixture, "Map rects show the printing and excluded objects through states",
                 "[exclude_map]") {
    st->set_current_object("OBJ_0");
    ExcludeObjectMapView view;
    open(view);
    lv_obj_t* current = ExcludeObjectMapViewTestAccess::rect_for(view, "OBJ_0");
    lv_obj_t* excluded = ExcludeObjectMapViewTestAccess::rect_for(view, "OBJ_1");
    lv_obj_t* idle = ExcludeObjectMapViewTestAccess::rect_for(view, "OBJ_2");
    REQUIRE(current);
    REQUIRE(excluded);
    REQUIRE(idle);

    exclude("OBJ_1");
    // An exclusion restates the rects it already has.
    CHECK(ExcludeObjectMapViewTestAccess::rect_for(view, "OBJ_1") == excluded);
    CHECK(lv_obj_has_state(current, LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(current, LV_STATE_USER_1));
    CHECK(lv_obj_has_state(excluded, LV_STATE_USER_1));
    CHECK_FALSE(lv_obj_has_state(excluded, LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(idle, LV_STATE_CHECKED));
    CHECK_FALSE(lv_obj_has_state(idle, LV_STATE_USER_1));

    view.destroy();
    process_lvgl(20);
}
