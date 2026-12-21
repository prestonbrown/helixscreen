// SPDX-License-Identifier: GPL-3.0-or-later

// The first open of a screen does its work once. Each case opens one overlay on the
// mock and fails if the open throws widgets away (a list or page built, then built
// again) or forces more layout passes than its budget. Counts, not times: a rebuild
// loop that costs seconds on a slow printer shows here as deleted widgets.

#include "ui_ams_edit_overlay.h"
#include "ui_nav_manager.h"
#include "ui_printer_manager_overlay.h"
#include "ui_settings_display.h"
#include "ui_settings_led.h"
#include "ui_settings_material_temps.h"
#include "ui_settings_sensors.h"
#include "ui_work_counter.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "led/led_auto_state.h"
#include "led/led_controller.h"
#include "lvgl/src/image/lv_image_decoder_private.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <array>
#include <functional>

#include "../catch_amalgamated.hpp"

using helix::ui::UiWork;

namespace {

/// Widgets an open may delete without rebuilding anything: the XML loader's scratch
/// parent for the overlay's tree.
constexpr uint32_t kOpenScratchWidgets = 1;

class FirstOpenFixture : public LVGLUITestFixture {
  protected:
    FirstOpenFixture() {
        for (auto& p : panels_)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels_.data());
    }
    ~FirstOpenFixture() override {
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }

    void settle() {
        for (int i = 0; i < 4; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(20);
        }
    }

    /// The work from just before `open` until the open's queued push, deferred loads
    /// and first frames have all run.
    UiWork measure(const std::function<void()>& open) {
        settle();
        lv_display_t* display = lv_display_get_default();
        const helix::ui::UiWorkSample before = helix::ui::sample_ui_work(display);
        open();
        settle();
        return helix::ui::ui_work_between(before, helix::ui::sample_ui_work(display));
    }

    static void check_budget(const UiWork& w, uint32_t forced_layout_budget) {
        INFO("created " << w.widgets_created << ", deleted " << w.widgets_deleted
                        << ", forced layouts " << w.forced_layouts << ", image decodes "
                        << w.image_decodes << " (" << w.repeat_image_decodes << " repeated)");
        // A screen that builds nothing is not being measured.
        REQUIRE(w.widgets_created > 20);
        CHECK(w.widgets_deleted <= kOpenScratchWidgets);
        CHECK(w.forced_layouts <= forced_layout_budget);
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "the work counter counts widgets and forced layouts only",
                 "[ui_work]") {
    lv_display_t* display = lv_display_get_default();
    const auto before = helix::ui::sample_ui_work(display);
    lv_obj_t* box = lv_obj_create(test_screen());
    lv_obj_create(box);
    lv_obj_create(box);
    lv_obj_update_layout(box);
    // A frame's own layout pass is not a forced one.
    lv_obj_invalidate(box);
    lv_refr_now(display);
    auto w = helix::ui::ui_work_between(before, helix::ui::sample_ui_work(display));
    CHECK(w.widgets_created == 3);
    CHECK(w.forced_layouts == 1);
    CHECK(w.widgets_deleted == 0);

    lv_obj_delete(box);
    w = helix::ui::ui_work_between(before, helix::ui::sample_ui_work(display));
    CHECK(w.widgets_deleted == 3);
}

TEST_CASE_METHOD(LVGLUITestFixture, "the work counter counts a second decode of one image file",
                 "[ui_work]") {
    lv_display_t* display = lv_display_get_default();
    auto decode = [](const char* src) {
        lv_image_decoder_dsc_t dsc;
        REQUIRE(lv_image_decoder_open(&dsc, src, nullptr) == LV_RESULT_OK);
        lv_image_decoder_close(&dsc);
    };
    auto before = helix::ui::sample_ui_work(display);
    decode("A:assets/images/folder.png");
    decode("A:assets/images/folder.png");
    decode("A:assets/images/large-extruder-icon.png");
    auto w = helix::ui::ui_work_between(before, helix::ui::sample_ui_work(display));
    CHECK(w.image_decodes == 3);
    CHECK(w.repeat_image_decodes == 1);

    // A new window: the first decode of the file in it is not a repeat.
    before = helix::ui::sample_ui_work(display);
    decode("A:assets/images/folder.png");
    w = helix::ui::ui_work_between(before, helix::ui::sample_ui_work(display));
    CHECK(w.image_decodes == 1);
    CHECK(w.repeat_image_decodes == 0);
}

TEST_CASE_METHOD(FirstOpenFixture, "first open: LED Settings", "[ui_work][first_open][led]") {
    auto& ctrl = helix::led::LedController::instance();
    ctrl.deinit();
    ctrl.init(nullptr, nullptr);
    const UiWork w = measure(
        [] { REQUIRE(helix::settings::get_led_settings_overlay().show(lv_screen_active())); });
    check_budget(w, 0);
    // Auto state is off: its per-state rows are not built.
    CHECK(w.widgets_created < 200);
    ctrl.deinit();
}

TEST_CASE_METHOD(FirstOpenFixture, "first open: Sensors", "[ui_work][first_open][sensors]") {
    const UiWork w = measure(
        [] { REQUIRE(helix::settings::get_sensor_settings_overlay().show(lv_screen_active())); });
    check_budget(w, 0);
}

TEST_CASE_METHOD(FirstOpenFixture, "first open: Display",
                 "[ui_work][first_open][display_settings]") {
    const UiWork w = measure(
        [] { REQUIRE(helix::settings::get_display_settings_overlay().show(lv_screen_active())); });
    // 4 or 6, by which cases ran first in the process.
    check_budget(w, 6);
}

TEST_CASE_METHOD(FirstOpenFixture, "first open: Material Temperatures",
                 "[ui_work][first_open][material_temps]") {
    const UiWork w = measure(
        [] { REQUIRE(helix::settings::get_material_temps_overlay().show(lv_screen_active())); });
    // Five text areas: each forces two layouts if it scrolls to its cursor before it has a size.
    check_budget(w, 0);
}

TEST_CASE_METHOD(FirstOpenFixture, "first open: Printer Manager",
                 "[ui_work][first_open][printer_manager]") {
    const UiWork w =
        measure([this] { REQUIRE(get_printer_manager_overlay().show(test_screen())); });
    check_budget(w, 0);
}

TEST_CASE_METHOD(EditorFixture, "first open: AMS Slot Editor on an empty lane lists spools once",
                 "[ui_work][first_open][ams_edit_overlay]") {
    PrinterState state;
    MoonrakerClientMock client;
    MoonrakerAPIMock api(client, state);
    // No lane from an earlier case links a spool, so the list renders once from the fetch.
    AmsState::instance().clear_backends();
    set_spoolman_available(true);
    auto settle = [this] {
        for (int i = 0; i < 4; ++i) {
            UpdateQueue::instance().drain();
            process_lvgl(20);
        }
    };
    settle();
    lv_display_t* display = lv_display_get_default();
    const auto before = helix::ui::sample_ui_work(display);
    auto& overlay = get_ams_edit_overlay();
    REQUIRE(overlay.show_for_slot(test_screen(), 0, SlotInfo{}, &api, nullptr));
    settle();
    const UiWork w = helix::ui::ui_work_between(before, helix::ui::sample_ui_work(display));
    // The list loaded: the open reached the list build.
    REQUIRE_FALSE(AmsEditOverlayViewTestAccess(overlay).listed_ids().empty());
    INFO("created " << w.widgets_created << ", deleted " << w.widgets_deleted << ", forced layouts "
                    << w.forced_layouts);
    // One list build deletes nothing; a second deletes every row of the first (well
    // over 100 here). Some orders of earlier cases leave 17 more widgets to delete
    // during this open, so the bound sits between the two.
    CHECK(w.widgets_deleted <= kOpenScratchWidgets + 30);
    CHECK(w.forced_layouts <= 1);
    close_editor_overlay();
    set_spoolman_available(false);
}
