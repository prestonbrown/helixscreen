// SPDX-License-Identifier: GPL-3.0-or-later

// The Tool Map editor's screen: a pick waits in the draft until Apply, Apply
// asks first when the printer's map moved under the draft, and a repaint
// closes the gate picker anchored to a cell it deletes.

#include "ui_ams_tool_map_overlay.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "../lvgl_ui_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "ui/ams_drawing_utils.h"

#include <lvgl/lvgl.h>

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using helix::ui::get_ams_tool_map_overlay;

namespace {

class ToolMapOverlayFixture : public LVGLUITestFixture {
  public:
    ToolMapOverlayFixture() {
        helix::ui::destroy_static_panels();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().deinit_subjects();
        auto owned = std::make_unique<AmsBackendMock>(4);
        owned->set_operation_delay(0);
        REQUIRE(owned->start().success());
        backend = owned.get();
        auto& ams = AmsState::instance();
        ams.set_backend(std::move(owned));
        ams.init_subjects(true);
        ams.sync_from_backend();

        auto& overlay = get_ams_tool_map_overlay();
        overlay.init_subjects();
        overlay.show(test_screen());
        settle();
    }

    ~ToolMapOverlayFixture() override {
        while (lv_obj_t* dialog = ModalStack::instance().top_dialog()) {
            Modal::hide(dialog);
            settle();
        }
        NavigationManager::instance().go_back();
        settle();
        helix::ui::destroy_static_panels();
        settle();
        AmsState::instance().set_backend(nullptr);
        settle();
    }

    void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
        process_lvgl(10);
    }

    static lv_obj_t* find(const std::string& name) {
        return lv_obj_find_by_name(lv_screen_active(), name.c_str());
    }

    void tap(lv_obj_t* obj) {
        REQUIRE(obj != nullptr);
        lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
        settle();
    }

    lv_obj_t* cell(int index) {
        lv_obj_t* grid = find("tool_map_grid");
        REQUIRE(grid != nullptr);
        REQUIRE(index < static_cast<int>(lv_obj_get_child_count(grid)));
        return lv_obj_get_child(grid, index);
    }

    /// Tap cell @p index, then the picker's row for gate @p gate.
    void pick(int index, int gate) {
        tap(cell(index));
        tap(find("filament_picker_row_" + std::to_string(gate)));
    }

    static bool disabled(const char* name) {
        lv_obj_t* obj = find(name);
        REQUIRE(obj != nullptr);
        return lv_obj_has_state(obj, LV_STATE_DISABLED);
    }

    AmsBackendMock* backend = nullptr;
};

} // namespace

TEST_CASE_METHOD(ToolMapOverlayFixture, "Tool Map: a picked gate waits in the draft until Apply",
                 "[ams][tool_map][tool_map_ui]") {
    REQUIRE(backend->get_tool_mapping().at(1) == 1);
    CHECK(disabled("btn_tool_map_apply"));
    CHECK(disabled("btn_tool_map_undo"));

    pick(1, 3);
    CHECK(backend->get_tool_mapping().at(1) == 1);
    CHECK_FALSE(disabled("btn_tool_map_apply"));
    CHECK_FALSE(disabled("btn_tool_map_undo"));
    lv_obj_t* ring = lv_obj_find_by_name(cell(1), "cell_changed_ring");
    REQUIRE(ring != nullptr);
    CHECK_FALSE(lv_obj_is_hidden(ring));

    tap(find("btn_tool_map_apply"));
    CHECK(backend->get_tool_mapping().at(1) == 3);
}

TEST_CASE_METHOD(ToolMapOverlayFixture,
                 "Tool Map: Apply asks first when the printer's map moved under the draft",
                 "[ams][tool_map][tool_map_ui]") {
    pick(1, 3);
    REQUIRE(backend->set_tool_mapping(2, 0).success());

    tap(find("btn_tool_map_apply"));
    CHECK(backend->get_tool_mapping().at(1) == 1);
    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);

    tap(lv_obj_find_by_name(dialog, "btn_primary"));
    CHECK(backend->get_tool_mapping().at(1) == 3);
}

TEST_CASE_METHOD(ToolMapOverlayFixture,
                 "Tool Map: a spool change closes the gate picker before the grid repaints",
                 "[ams][tool_map][tool_map_ui]") {
    tap(cell(0));
    REQUIRE(find("filament_picker_card") != nullptr);

    SlotInfo info = backend->get_slot_info(2);
    info.color_rgb ^= 0x00FFFFu;
    REQUIRE(backend->apply_user_edit(2, info).success());
    AmsState::instance().sync_from_backend();
    AmsState::instance().bump_data_revision();
    settle();

    CHECK(find("filament_picker_card") == nullptr);
}

TEST_CASE_METHOD(ToolMapOverlayFixture,
                 "Tool Map: a ghost gate dims the spool it remembers; an empty gate is an outline",
                 "[ams][tool_map][tool_map_ui]") {
    // The mock's gate 3 is empty but keeps its spool's identity: a ghost.
    backend->force_slot_cleared(2);
    AmsState::instance().sync_from_backend();
    settle();

    auto swatch_of = [&](int i) { return lv_obj_find_by_name(cell(i), "cell_swatch"); };
    auto caption_of = [&](int i) { return lv_obj_find_by_name(cell(i), "cell_caption"); };
    auto caption_text = [&](int i) { return std::string(lv_label_get_text(caption_of(i))); };
    REQUIRE(swatch_of(3) != nullptr);
    REQUIRE(caption_of(3) != nullptr);

    SECTION("a ghost shows its spool at the slot view's ghost strength") {
        CHECK(lv_obj_get_style_opa(swatch_of(3), LV_PART_MAIN) == ams_draw::kGhostOpa);
        CHECK(lv_obj_get_style_text_opa(caption_of(3), LV_PART_MAIN) == ams_draw::kGhostOpa);
        CHECK(caption_text(3) == backend->get_slot_info(3).material);
        CHECK_FALSE(helix::ui::swatch_paint_colors(swatch_of(3)).empty());
        // The badge over a ghost stays readable: only the spool is dimmed.
        CHECK(lv_obj_get_style_opa_recursive(lv_obj_find_by_name(cell(3), "cell_badge"),
                                             LV_PART_MAIN) == LV_OPA_COVER);
    }

    SECTION("an empty gate reads Empty, unfilled") {
        // The narrow caption may end the word in dots.
        CHECK(caption_text(2).rfind("Em", 0) == 0);
        CHECK(helix::ui::swatch_paint_colors(swatch_of(2)).empty());
        CHECK(lv_obj_get_style_opa(swatch_of(2), LV_PART_MAIN) == LV_OPA_COVER);
        // An empty bay draws the shared empty outline, heavier than a loaded swatch's edge.
        CHECK(lv_obj_get_style_border_width(swatch_of(2), LV_PART_MAIN) >
              lv_obj_get_style_border_width(swatch_of(0), LV_PART_MAIN));
    }

    SECTION("a loaded gate is at full strength") {
        CHECK(lv_obj_get_style_opa(swatch_of(0), LV_PART_MAIN) == LV_OPA_COVER);
        CHECK(lv_obj_get_style_text_opa(caption_of(0), LV_PART_MAIN) == LV_OPA_COVER);
        CHECK_FALSE(helix::ui::swatch_paint_colors(swatch_of(0)).empty());
    }
}
