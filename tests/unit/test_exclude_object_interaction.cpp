// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_exclude_mode_controller.h"
#include "ui_gcode_viewer.h"

#include "../../include/core/update_queue.h"
#include "../../include/moonraker_api.h"
#include "../../include/printer_state.h"
#include "../../include/ui_print_exclude_object_manager.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "printer_excluded_objects_state.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// Exclude mode is one controller owned by both print status and print
// details: the object list over the host's columns, the top-down map over the
// card in thumbnail mode, numbered badges on the render otherwise, and every
// tap routed to the host's callback.

using namespace helix;
using namespace helix::ui;

namespace {

class ExcludeModeFixture : public LVGLUITestFixture {
  public:
    ExcludeModeFixture() {
        objects.init_subjects(false);
        objects.set_defined_objects({"A", "B", "C"});
        map_active.init_int(0);

        columns = lv_obj_create(test_screen());
        lv_obj_set_size(columns, 800, 400);
        lv_obj_set_flex_flow(columns, LV_FLEX_FLOW_ROW);
        card = lv_obj_create(columns);
        lv_obj_set_size(card, 400, 380);
        controls = lv_obj_create(columns);
        lv_obj_set_size(controls, 300, 380);
        lv_obj_set_name(controls, "controls_section");

        targets.card = card;
        targets.columns = columns;
        targets.controls_name = "controls_section";
        targets.map_active = &map_active;
        targets.thumbnail_mode = true;
        targets.bed = helix::bed_dimensions_from_volume(0.0f, 235.0f, 0.0f, 235.0f);
    }

    ~ExcludeModeFixture() override {
        controller.hide();
        settle();
        objects.deinit_subjects();
        map_active.reset();
    }

    void settle() {
        UpdateQueue::instance().drain();
        process_lvgl(50);
    }

    void show(ExcludeTapMode mode) {
        controller.show(targets, &objects, mode,
                        [this](const std::string& name) { taps.push_back(name); });
        settle();
    }

    std::vector<lv_obj_t*> rows() const {
        std::vector<lv_obj_t*> out;
        lv_obj_t* container = lv_obj_find_by_name(columns, "rows_container");
        if (!container) {
            return out;
        }
        for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
            out.push_back(lv_obj_get_child(container, static_cast<int32_t>(i)));
        }
        return out;
    }

    PrinterExcludedObjectsState objects;
    helix::Subject map_active{};
    lv_obj_t* columns = nullptr;
    lv_obj_t* card = nullptr;
    lv_obj_t* controls = nullptr;
    ExcludeModeTargets targets;
    ExcludeModeController controller;
    std::vector<std::string> taps;
};

/// Create widgets with @p make until one lands at @p freed, the address LVGL
/// just released, so a stale pointer to the deleted widget would hit it.
/// Returns nullptr when the allocator never hands it back.
template <typename Make> lv_obj_t* allocate_at(lv_obj_t* freed, Make make) {
    for (int i = 0; i < 64; ++i) {
        lv_obj_t* obj = make();
        if (obj == freed) {
            return obj;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(ExcludeModeFixture,
                 "Thumbnail mode lays the map over the card and the list over the columns",
                 "[exclude_mode][pre_start_exclude]") {
    show(ExcludeTapMode::ExcludeOnly);
    CHECK(controller.is_open());
    CHECK(lv_subject_get_int(&map_active) == 1);
    CHECK(lv_obj_find_by_name(card, "plate_area") != nullptr);
    CHECK(rows().size() == 3);

    controller.hide();
    settle();
    CHECK_FALSE(controller.is_open());
    CHECK(lv_subject_get_int(&map_active) == 0);
    CHECK(lv_obj_find_by_name(columns, "rows_container") == nullptr);
    CHECK(lv_obj_find_by_name(card, "plate_area") == nullptr);
}

TEST_CASE_METHOD(ExcludeModeFixture, "A picked row reaches the host; excluded ones only in toggle",
                 "[exclude_mode][pre_start_exclude]") {
    const bool toggle = GENERATE(true, false);
    CAPTURE(toggle);
    show(toggle ? ExcludeTapMode::Toggle : ExcludeTapMode::ExcludeOnly);
    objects.set_excluded_objects({"B"});
    settle();
    const auto r = rows();
    REQUIRE(r.size() == 3);
    CHECK(lv_obj_is_clickable(r[1]) == toggle);
    if (toggle) {
        lv_obj_send_event(r[1], LV_EVENT_CLICKED, nullptr);
        CHECK(taps == std::vector<std::string>{"B"});
    }
}

TEST_CASE_METHOD(ExcludeModeFixture,
                 "Render mode routes viewer taps and badges while open, and drops them on hide",
                 "[exclude_mode][pre_start_exclude]") {
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(card);
    REQUIRE(viewer != nullptr);
    targets.gcode_viewer = viewer;
    targets.thumbnail_mode = false;

    show(ExcludeTapMode::Toggle);
    CHECK(lv_obj_find_by_name(card, "plate_area") == nullptr); // no map over a render
    CHECK(helix::test_access::gcode_viewer_excluded_badges_pickable(viewer));
    CHECK(helix::test_access::gcode_viewer_object_badges(viewer).size() == 3);
    helix::test_access::gcode_viewer_fire_object_tap(viewer, "C");
    REQUIRE(taps.size() == 1);
    CHECK(taps[0] == "C");

    objects.set_excluded_objects({"A"});
    settle();
    CHECK(helix::test_access::gcode_viewer_object_badges(viewer)[0].excluded);

    controller.hide();
    settle();
    CHECK_FALSE(helix::test_access::gcode_viewer_excluded_badges_pickable(viewer));
    CHECK(helix::test_access::gcode_viewer_object_badges(viewer).empty());
    helix::test_access::gcode_viewer_fire_object_tap(viewer, "A");
    CHECK(taps.size() == 1);
}

// A host's tree can be deleted under an open exclude mode (an overlay whose
// screen went away). LVGL may hand the freed address to the next widget, so
// teardown must recognise the deletion, not test the address.

TEST_CASE_METHOD(ExcludeModeFixture,
                 "Hiding after the viewer was deleted leaves a widget at its address untouched",
                 "[exclude_mode][pre_start_exclude]") {
    lv_obj_t* viewer = helix::ui::gcode_viewer_create(card);
    REQUIRE(viewer != nullptr);
    targets.gcode_viewer = viewer;
    targets.thumbnail_mode = false;
    show(ExcludeTapMode::Toggle);
    REQUIRE(controller.is_open());

    lv_obj_delete(viewer);
    // A plain widget reaches the freed address first; freeing it again leaves
    // that address next in line for the new viewer's object.
    lv_obj_t* probe = allocate_at(viewer, [this] { return lv_obj_create(card); });
    if (!probe) {
        SKIP("allocator never reused the deleted viewer's address");
    }
    lv_obj_delete(probe);
    lv_obj_t* fresh = helix::ui::gcode_viewer_create(card);
    if (fresh != viewer) {
        SKIP("the new viewer did not land at the deleted viewer's address");
    }
    helix::ui::gcode_viewer_set_excluded_badges_pickable(fresh, true);
    helix::ui::gcode_viewer_set_object_badges(fresh, compute_object_badges(objects, nullptr));
    REQUIRE(helix::test_access::gcode_viewer_object_badges(fresh).size() == 3);

    controller.hide();
    settle();
    CHECK(helix::test_access::gcode_viewer_excluded_badges_pickable(fresh));
    CHECK(helix::test_access::gcode_viewer_object_badges(fresh).size() == 3);
}

TEST_CASE_METHOD(ExcludeModeFixture,
                 "Destroying a side list whose root was deleted leaves a widget at its address",
                 "[exclude_side_list][pre_start_exclude]") {
    ExcludeObjectSideList list;
    list.create(columns, &objects, nullptr, ExcludeTapMode::ExcludeOnly,
                exclude_side_list_geometry(false));
    lv_obj_t* root = list.root();
    REQUIRE(root != nullptr);

    lv_obj_delete(root);
    CHECK_FALSE(list.is_active());
    lv_obj_t* fresh = allocate_at(root, [this] { return lv_obj_create(columns); });
    if (!fresh) {
        SKIP("allocator never reused the deleted root's address");
    }

    list.destroy();
    settle();
    CHECK(helix::test::widget_in_tree(fresh));
    objects.set_excluded_objects({"A"}); // no observer may reach the deleted rows
    settle();
}

TEST_CASE_METHOD(ExcludeModeFixture,
                 "Destroying a map view whose root was deleted leaves a widget at its address",
                 "[exclude_map][pre_start_exclude]") {
    ExcludeObjectMapView map;
    map.create(card, &objects, helix::bed_dimensions_from_volume(0.0f, 235.0f, 0.0f, 235.0f),
               nullptr, ExcludeTapMode::ExcludeOnly);
    lv_obj_t* root = map.root();
    REQUIRE(root != nullptr);

    lv_obj_delete(root);
    CHECK_FALSE(map.is_active());
    lv_obj_t* fresh = allocate_at(root, [this] { return lv_obj_create(card); });
    if (!fresh) {
        SKIP("allocator never reused the deleted root's address");
    }

    map.destroy();
    settle();
    CHECK(helix::test::widget_in_tree(fresh));
    objects.set_defined_objects({"A", "B"}); // no observer may reach the deleted rects
    settle();
}

using Catch::Approx;

TEST_CASE("exclude_object status parse", "[exclude_object][geometry]") {
    PrinterExcludedObjectsState state;
    state.init_subjects(false);

    state.update_from_status(nlohmann::json::parse(R"({"exclude_object": {
        "objects": [
            {"name": "part_a", "center": [10, 20], "polygon": [[0, 0], ["x", 5], [30, 40]]},
            {"name": "part_b"},
            {"name": "part_c", "center": [1, 1], "polygon": [["x", "y"]]},
            {"center": [1, 1]},
            7
        ],
        "excluded_objects": ["part_a", 3],
        "current_object": "part_a"
    }})"));

    REQUIRE(state.get_defined_objects().size() == 3);
    CHECK(state.get_excluded_objects() == std::unordered_set<std::string>{"part_a"});
    CHECK(state.get_current_object() == "part_a");

    auto a = state.get_object_geometry("part_a");
    REQUIRE(a.has_value());
    CHECK(a->has_center);
    CHECK(a->center.x == Approx(10.0f));
    CHECK(a->center.y == Approx(20.0f));
    // The non-numeric point is skipped: it neither throws nor moves the bbox.
    CHECK(a->has_bbox);
    CHECK(a->polygon.size() == 2);
    CHECK(a->bbox_min.x == Approx(0.0f));
    CHECK(a->bbox_min.y == Approx(0.0f));
    CHECK(a->bbox_max.x == Approx(30.0f));
    CHECK(a->bbox_max.y == Approx(40.0f));

    auto b = state.get_object_geometry("part_b");
    REQUIRE(b.has_value());
    CHECK_FALSE(b->has_center);
    CHECK_FALSE(b->has_bbox);

    // A polygon with no usable point gives no bbox.
    auto c = state.get_object_geometry("part_c");
    REQUIRE(c.has_value());
    CHECK(c->has_center);
    CHECK_FALSE(c->has_bbox);

    SECTION("a null current_object clears it") {
        state.update_from_status(
            nlohmann::json::parse(R"({"exclude_object": {"current_object": null}})"));
        CHECK(state.get_current_object().empty());
        CHECK(state.get_defined_objects().size() == 3);
    }

    SECTION("a frame without exclude_object changes nothing") {
        state.update_from_status(nlohmann::json::parse(R"({"toolhead": {}})"));
        CHECK(state.get_current_object() == "part_a");
        CHECK(state.get_defined_objects().size() == 3);
    }

    state.deinit_subjects();
}

namespace {

std::vector<glm::vec2> square(float x, float y, float side) {
    return {{x, y}, {x + side, y}, {x + side, y + side}, {x, y + side}};
}

} // namespace

TEST_CASE("Excluded work share", "[exclude_object][geometry][eta]") {
    PrinterExcludedObjectsState state;
    state.init_subjects();

    SECTION("nothing defined is nothing excluded") {
        state.set_excluded_objects({"ghost"});
        CHECK(state.excluded_work_share() == 0.0);
    }

    SECTION("outlines weight the share by footprint") {
        // 100 mm2 beside 400 mm2: the small part is a fifth of the work, not half.
        state.set_defined_objects_with_geometry({
            PrinterExcludedObjectsState::make_object_info("small", std::nullopt, square(0, 0, 10)),
            PrinterExcludedObjectsState::make_object_info("large", std::nullopt,
                                                          square(50, 50, 20)),
        });
        state.set_excluded_objects({"small"});
        CHECK(state.excluded_work_share() == Approx(0.2));
    }

    SECTION("one missing outline falls back to counting objects") {
        state.set_defined_objects_with_geometry({
            PrinterExcludedObjectsState::make_object_info("small", std::nullopt, square(0, 0, 10)),
            PrinterExcludedObjectsState::make_object_info("large", std::nullopt,
                                                          square(50, 50, 20)),
            PrinterExcludedObjectsState::make_object_info("bare", std::nullopt, {}),
            PrinterExcludedObjectsState::make_object_info("other", std::nullopt, {}),
        });
        state.set_excluded_objects({"small", "bare", "other"});
        CHECK(state.excluded_work_share() == Approx(0.75));
    }
}

// PrintExcludeObjectManager::handle_object_long_press(): what opens the confirmation, and how
// every way of closing it resolves the pending guard.

namespace {

/// Real manager over the fixture's PrinterState/API. gcode_viewer is nullptr —
/// every viewer-touching branch is guarded by `if (gcode_viewer_)`, which keeps
/// the test out of the widget graph without changing any decision under test.
struct LongPressHarness {
    LVGLUITestFixture& fx;
    std::unique_ptr<PrintExcludeObjectManager> manager;

    explicit LongPressHarness(LVGLUITestFixture& f) : fx(f) {
        manager = std::make_unique<PrintExcludeObjectManager>(fx.api(), fx.state(), nullptr);
        manager->init();
        // observe<int> defers its initial-value callback through UpdateQueue;
        // drain it so the first real drain isn't carrying a STANDBY fire-on-subscribe.
        UpdateQueue::instance().drain();
    }

    ~LongPressHarness() {
        manager->clear_excluded_objects();
        manager->deinit();
        manager.reset();
        // state() is the GLOBAL PrinterState, and the defined/excluded object sets
        // are plain members that init_subjects() does not touch, so anything left
        // here survives into the next test (and into unrelated ones), where a
        // manager syncs it on init and silently rejects a long-press.
        fx.state().excluded_objects_state().set_excluded_objects({});
        fx.state().excluded_objects_state().set_defined_objects({});
        UpdateQueue::instance().drain();
    }

    /// Populate what the slicer's EXCLUDE_OBJECT_DEFINE markers would have set.
    void define_objects(const std::vector<std::string>& names) {
        fx.state().excluded_objects_state().set_defined_objects(names);
        UpdateQueue::instance().drain();
    }
};

lv_obj_t* open_dialog() {
    return Modal::get_top();
}

void click(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "a dismissed exclude confirm does not lock exclusion",
                 "[exclude_object][long_press][dismiss]") {
    LongPressHarness h(*this);
    h.define_objects({"Part_1", "Part_2"});

    h.manager->handle_object_long_press("Part_1");
    process_lvgl(20);
    lv_obj_t* first = open_dialog();
    REQUIRE(first != nullptr);
    REQUIRE(h.manager->get_pending_object() == "Part_1");
    // The allocator may hand the next dialog the freed one's address, so its
    // deletion is what proves the second confirmation is a new one. Static, so
    // a dialog that outlives the case still has a flag to write to.
    static bool first_deleted;
    first_deleted = false;
    lv_obj_add_event_cb(
        first, [](lv_event_t* e) { *static_cast<bool*>(lv_event_get_user_data(e)) = true; },
        LV_EVENT_DELETE, &first_deleted);

    SECTION("backdrop tap") {
        click(ModalStack::instance().backdrop_for(first));
    }
    SECTION("ESC key") {
        uint32_t key = LV_KEY_ESC;
        lv_obj_send_event(ModalStack::instance().backdrop_for(first), LV_EVENT_KEY, &key);
    }
    SECTION("programmatic hide") {
        Modal::hide(first);
    }
    SECTION("hot-reload rebuild") {
        Modal::rebuild_top();
    }
    SECTION("Cancel button") {
        click(lv_obj_find_by_name(first, "btn_secondary"));
    }
    process_lvgl(400);

    CHECK(h.manager->get_pending_object().empty());
    CHECK_FALSE(h.manager->has_pending_timer());

    // The next request reaches a fresh confirmation.
    h.manager->handle_object_long_press("Part_2");
    process_lvgl(20);
    CHECK(h.manager->get_pending_object() == "Part_2");
    lv_obj_t* second = open_dialog();
    REQUIRE(second != nullptr);
    CHECK(first_deleted);
}

TEST_CASE_METHOD(LVGLUITestFixture, "confirming the exclude still starts the undo window",
                 "[exclude_object][long_press][dismiss]") {
    LongPressHarness h(*this);
    h.define_objects({"Part_1", "Part_2"});

    h.manager->handle_object_long_press("Part_1");
    process_lvgl(20);
    lv_obj_t* dialog = open_dialog();
    REQUIRE(dialog != nullptr);

    click(lv_obj_find_by_name(dialog, "btn_primary"));
    process_lvgl(400);

    // The close that follows Confirm must not be read as a cancel.
    CHECK(h.manager->get_pending_object() == "Part_1");
    CHECK(h.manager->has_pending_timer());
    CHECK_FALSE(Modal::any_visible());
}
