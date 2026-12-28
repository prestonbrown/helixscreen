// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_camera_toggle.cpp
 * @brief The Print Status preview card's camera toggle
 *
 * The camera button shows only where the More menu's Camera row does (a
 * webcam, a remote screen). It swaps the preview for the live camera, the
 * choice persists, the stream runs only while the camera shows on an active
 * panel, and the G-code viewer pauses underneath it.
 */

#include "ui_gcode_viewer.h"
#include "ui_nav_manager.h"
#include "ui_panel_print_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/camera_widget_test_access.h"
#include "../test_helpers/navigation_manager_test_access.h"
#include "../test_helpers/print_status_panel_test_access.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "paused_more_rows.h"
#include "printer_capabilities_state.h"
#include "printer_discovery.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Print status pushed as the app pushes it, with a webcam whose URLs refuse
/// connections, so a stream starts and stops without a camera.
class CameraToggleFixture : public LVGLUITestFixture {
  public:
    CameraToggleFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        DisplaySettingsManager::instance().set_print_status_show_camera(false);

        // This fixture re-creates PrinterState's subjects, which ends the
        // observers a panel built in an earlier case holds on them.
        PrintStatusPanel::destroy_cached_overlay(
            helix::ui::PrintStatusTreeDestroyCause::PanelRegistryTeardown);
        drain();
        panel().deinit_subjects();
        panel().init_subjects();

        home_widget_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = home_widget_;
        NavigationManager::instance().set_panels(panels);
    }

    ~CameraToggleFixture() override {
        NavigationManagerTestAccess::set_panel_stack(NavigationManager::instance(), {home_widget_});
        PrintStatusPanel::destroy_cached_overlay(
            helix::ui::PrintStatusTreeDestroyCause::PanelRegistryTeardown);
        drain();
        process_lvgl(20);
        get_printer_state().capabilities_state().set_webcam_available(false);
        get_printer_state().set_moonraker_is_remote(false);
        DisplaySettingsManager::instance().set_print_status_show_camera(false);
        drain();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static void set_webcam(bool present) {
        get_printer_state().capabilities_state().set_webcam_available(
            present, "http://127.0.0.1:9/stream", "http://127.0.0.1:9/snapshot.jpg");
        drain();
    }
    static void set_remote(bool remote) {
        get_printer_state().set_moonraker_is_remote(remote);
        drain();
    }

    static PrintStatusPanel& panel() {
        return get_global_print_status_panel();
    }

    void open() {
        REQUIRE(PrintStatusPanel::push_overlay(test_screen()));
        drain();
        REQUIRE(PrintStatusPanelTestAccess::is_active(panel()));
    }

    static lv_obj_t* find(const char* name) {
        lv_obj_t* root = PrintStatusPanel::get_cached_overlay();
        REQUIRE(root != nullptr);
        lv_obj_t* obj = lv_obj_find_by_name(root, name);
        REQUIRE(obj != nullptr);
        return obj;
    }
    static bool hidden(lv_obj_t* obj) {
        return lv_obj_is_hidden(obj);
    }
    static int subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    void tap_camera_button() {
        lv_obj_send_event(find("btn_camera_toggle"), LV_EVENT_CLICKED, nullptr);
        drain();
    }

    /// The More menu's Camera row, with the menu raised below the More button.
    lv_obj_t* more_menu_camera_row() {
        PrintStatusPanelTestAccess::open_more_menu(panel(), find("btn_more"));
        drain();
        lv_obj_t* row = lv_obj_find_by_name(lv_obj_get_screen(find("btn_more")), "btn_more_camera");
        REQUIRE(row != nullptr);
        return row;
    }

  private:
    lv_obj_t* home_widget_ = nullptr;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(CameraToggleFixture,
                 "Print status camera button needs a webcam and a screen that may show it",
                 "[print_status][camera]") {
    open();
    lv_obj_t* button = find("btn_camera_toggle");
    lv_subject_t* board_allows = lv_xml_get_subject(nullptr, "platform_print_camera");
    REQUIRE(board_allows != nullptr);
    const int board_was = lv_subject_get_int(board_allows);
    const std::tuple<bool, bool, bool> cases[] = {
        {true, true, false}, {true, false, false}, {true, false, true}, {false, true, true}};
    for (const auto& [webcam, remote, board] : cases) {
        CAPTURE(webcam, remote, board);
        lv_subject_set_int(board_allows, board ? 1 : 0);
        set_webcam(webcam);
        set_remote(remote);
        const bool shown = webcam && (remote || board);
        CHECK(subject("print_status_camera_available") == (shown ? 1 : 0));
        CHECK(hidden(button) == !shown);
        lv_obj_t* row = more_menu_camera_row();
        CHECK(hidden(row) == !shown);
    }
    lv_subject_set_int(board_allows, board_was);
}

TEST_CASE_METHOD(CameraToggleFixture,
                 "Print status camera button swaps the preview for the camera and back",
                 "[print_status][camera]") {
    set_webcam(true);
    set_remote(true);
    open();
    PrintStatusPanelTestAccess::show_gcode_viewer(panel(), true);
    drain();
    lv_obj_t* camera = find("preview_camera");
    lv_obj_t* view_toggle = find("btn_view_toggle");
    REQUIRE(hidden(camera));
    REQUIRE_FALSE(hidden(view_toggle));

    tap_camera_button();
    CHECK(DisplaySettingsManager::instance().get_print_status_show_camera());
    CHECK(subject("print_status_camera_showing") == 1);
    CHECK_FALSE(hidden(camera));
    CHECK(hidden(view_toggle));

    // The connecting indicator stays up until a frame is on screen.
    lv_obj_t* connecting = find("preview_camera_connecting");
    CHECK_FALSE(hidden(connecting));
    lv_subject_set_int(lv_xml_get_subject(nullptr, "print_status_camera_has_frame"), 1);
    CHECK(hidden(connecting));

    tap_camera_button();
    CHECK_FALSE(DisplaySettingsManager::instance().get_print_status_show_camera());
    CHECK(subject("print_status_camera_showing") == 0);
    CHECK(hidden(camera));
    CHECK_FALSE(hidden(view_toggle));
}

#if HELIX_HAS_CAMERA
TEST_CASE_METHOD(CameraToggleFixture,
                 "Print status camera streams only while it shows on an active panel",
                 "[print_status][camera]") {
    set_webcam(true);
    set_remote(true);
    open();
    REQUIRE_FALSE(PrintStatusPanelTestAccess::camera_streaming(panel()));

    tap_camera_button();
    CHECK(PrintStatusPanelTestAccess::camera_streaming(panel()));

    SECTION("deactivating stops it and activating restarts it") {
        panel().on_deactivate(DeactivateReason::NavigateAway);
        drain();
        CHECK_FALSE(PrintStatusPanelTestAccess::camera_streaming(panel()));
        panel().on_activate();
        drain();
        CHECK(PrintStatusPanelTestAccess::camera_streaming(panel()));
    }
    SECTION("toggling back to the preview stops it") {
        tap_camera_button();
        CHECK_FALSE(PrintStatusPanelTestAccess::camera_streaming(panel()));
    }
    SECTION("losing the webcam stops it and shows the preview, keeping the choice") {
        set_webcam(false);
        CHECK_FALSE(PrintStatusPanelTestAccess::camera_streaming(panel()));
        CHECK(subject("print_status_camera_showing") == 0);
        CHECK(hidden(find("preview_camera")));
        CHECK(DisplaySettingsManager::instance().get_print_status_show_camera());
    }
}
#endif

#if HELIX_HAS_CAMERA
TEST_CASE_METHOD(CameraToggleFixture,
                 "Print status More > Camera opens the fullscreen view on the card's stream",
                 "[print_status][camera]") {
    set_webcam(true);
    set_remote(true);
    open();
    tap_camera_button();
    REQUIRE(PrintStatusPanelTestAccess::camera_streaming(panel()));

    PrintStatusPanelTestAccess::more_action(panel(), helix::ui::PrintStatusMoreMenu::kActionCamera);
    CHECK(CameraWidgetTestAccess::standalone_view() != nullptr);

    drain();
    helix::nav::go_back();
    drain();
}
#endif

TEST_CASE_METHOD(CameraToggleFixture, "Print status G-code viewer stays paused while not on show",
                 "[print_status][camera][print_render]") {
    set_webcam(true);
    set_remote(true);
    open();
    lv_obj_t* viewer = PrintStatusPanelTestAccess::gcode_viewer(panel());
    REQUIRE(viewer != nullptr);
    PrintStatusPanelTestAccess::show_gcode_viewer(panel(), true);
    drain();
    REQUIRE_FALSE(helix::ui::gcode_viewer_is_paused(viewer));

    tap_camera_button();
    CHECK(helix::ui::gcode_viewer_is_paused(viewer));

    // The preview controller re-showing it keeps it paused; the preview toggle resumes it.
    PrintStatusPanelTestAccess::show_gcode_viewer(panel(), true);
    CHECK(helix::ui::gcode_viewer_is_paused(viewer));
    tap_camera_button();
    CHECK_FALSE(helix::ui::gcode_viewer_is_paused(viewer));

    // So does a hidden panel, when a G-code load lands on it.
    panel().on_deactivate(DeactivateReason::NavigateAway);
    drain();
    REQUIRE(helix::ui::gcode_viewer_is_paused(viewer));
    PrintStatusPanelTestAccess::show_gcode_viewer(panel(), true);
    CHECK(helix::ui::gcode_viewer_is_paused(viewer));
    panel().on_activate();
    drain();
    PrintStatusPanelTestAccess::show_gcode_viewer(panel(), true);
    CHECK_FALSE(helix::ui::gcode_viewer_is_paused(viewer));
}

TEST_CASE("Paused More rows show only what a paused print can run", "[print_status][paused_more]") {
    using S = MacroButtonState;
    const std::array<S, 3> slots{S::Ready, S::Unavailable, S::Ready};
    const std::array<std::string, 2> picked{"WIPE", "ABSENT"};
    const auto rows = decide_paused_more_rows(true, false, slots, picked, {"WIPE"});
    CHECK(rows.filament == std::array<bool, 3>{true, false, true});
    CHECK(rows.macros == std::array<std::string, 2>{"WIPE", ""});
    CHECK(decide_paused_more_rows(true, true, slots, picked, {"WIPE"}).count() == 1);
    CHECK(decide_paused_more_rows(false, false, slots, picked, {"WIPE"}).count() == 0);
}

TEST_CASE_METHOD(CameraToggleFixture, "Paused More closes and empties when the pause ends",
                 "[print_status][paused_more]") {
    PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"gcode_macro LOAD_FILAMENT"}));
    StandardMacros::instance().init(hw);
    open();
    get_printer_state().update_from_status({{"print_stats", {{"state", "paused"}}}});
    drain();
    more_menu_camera_row();
    CHECK(subject("print_more_load_shown") == 1);
    get_printer_state().update_from_status({{"print_stats", {{"state", "printing"}}}});
    drain();
    CHECK_FALSE(helix::ui::ContextMenu::active_as<helix::ui::PrintStatusMoreMenu>());
    CHECK(helix::ui::PrintStatusMoreMenu::current_paused_rows().count() == 0);
    StandardMacros::instance().reset();
}
