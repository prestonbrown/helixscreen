// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "lvgl_ui_test_fixture.h"

#include "active_print_render.h"

// Asset management
#include "asset_manager.h"

// Theme
#include "theme_manager.h"

// Custom widgets (must be registered before XML components that use them)
#include "ui_text_input.h"

// XML registration
#include "ui_overlay_temp_graph.h"

#include "target_tool.h"
#include "tool_heads_model.h"
#include "tool_picker.h"
#include "xml_registration.h"

// Subject initialization
#include "ui_nav_manager.h"
#include "ui_notification_manager.h"
#include "ui_settings_display.h"
#include "ui_wizard.h"

#include "app_globals.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_state.h"

// Event callbacks
#include "ui_emergency_stop.h"
#include "ui_panel_input_shaper.h"
#include "ui_panel_screws_tilt.h"

// Moonraker (for API/client - disconnected mode)
#include "moonraker_api.h"
#include "moonraker_client.h"

#include <spdlog/spdlog.h>

#include "catch_amalgamated.hpp"

using namespace helix;

LVGLUITestFixture::LVGLUITestFixture() {
    spdlog::debug("[LVGLUITestFixture] Starting initialization...");

    // The parent constructor (LVGLTestFixture) creates a test screen.
    // We need to delete it temporarily because theme_manager_init() hangs
    // if called when screens exist. We'll recreate it after theme init.
    if (m_test_screen != nullptr) {
        lv_obj_delete(m_test_screen);
        m_test_screen = nullptr;
    }

    // Strict bindings cover phase 6 too: a <subject_expr> resolves its operands
    // when its component is registered.
    lv_xml_set_strict(kStrictXmlBindings);
    lv_xml_reset_unresolved_count();

    // Phase 1: Assets (fonts, images)
    init_assets();

    // Phase 2: Theme (needs assets, no screens present)
    init_theme();

    // Phase 3: Custom widgets (needed by XML components)
    register_widgets();

    // Phase 4: Subjects (MUST be before XML components per L004)
    init_subjects();

    // Phase 5: Event callbacks (MUST be before XML components per L013)
    register_event_callbacks();

    // Phase 6: XML components (now subjects and callbacks are ready)
    register_xml_components();

    // Phase 7: panel widget subjects, after component registration as in the app
    helix::test::init_panel_widget_subjects();

    // Recreate test screen (with theme applied)
    m_test_screen = lv_obj_create(nullptr);
    if (m_test_screen != nullptr) {
        lv_screen_load(m_test_screen);
    }

    if (kStrictXmlBindings) {
        CHECK(take_unresolved_xml_bindings() == 0);
    }

    m_fully_initialized = true;
    spdlog::info("[LVGLUITestFixture] Fully initialized");
}

uint32_t LVGLUITestFixture::take_unresolved_xml_bindings() {
    const uint32_t count = lv_xml_get_unresolved_count();
    lv_xml_reset_unresolved_count();
    return count;
}

LVGLUITestFixture::~LVGLUITestFixture() {
    cleanup();
}

PrinterState& LVGLUITestFixture::state() {
    return get_printer_state();
}

MoonrakerClient* LVGLUITestFixture::client() {
    return m_client.get();
}

MoonrakerAPI* LVGLUITestFixture::api() {
    return m_api.get();
}

void LVGLUITestFixture::init_assets() {
    spdlog::debug("[LVGLUITestFixture] Registering assets...");
    AssetManager::register_all();
    m_assets_initialized = true;
    spdlog::debug("[LVGLUITestFixture] Assets registered");
}

void LVGLUITestFixture::init_theme() {
    spdlog::debug("[LVGLUITestFixture] Initializing theme...");

    // Once per process. A theme already up for this display, at this size and in
    // light mode, is the one an earlier case initialized, and everything its
    // repeat path would redo is already done: restore_theme() put the theme,
    // the mode, glass and the palette back when that case ended, and
    // reclaim_display() republished the layout subjects and px tokens if the
    // geometry or the tier moved. That repeat path re-reads every ui_xml file
    // for the px tokens, which is most of a case's setup.
    lv_display_t* display = lv_display_get_default();
    if (theme_manager_init_is_current(display, false) &&
        lv_xml_component_get_scope("globals") != nullptr) {
        helix::test::restore_theme();
        m_theme_initialized = true;
        return;
    }

    // globals.xml must be registered before theme (provides constants)
    lv_xml_register_component_from_file("A:ui_xml/globals.xml");

    // Initialize theme in light mode for test consistency
    // (dark mode can make screenshots harder to compare)
    theme_manager_init(display, false);
    m_theme_initialized = true;
    // What every case starts from; the first fixture to get here records it.
    helix::test::note_theme_baseline();
    spdlog::debug("[LVGLUITestFixture] Theme initialized");
}

void LVGLUITestFixture::register_widgets() {
    spdlog::debug("[LVGLUITestFixture] Registering custom widgets...");

    // The boots' own list, so a component a test builds finds the widgets it
    // extends exactly as the app does.
    helix::register_custom_widgets();
    ui_text_input_init();

    m_widgets_registered = true;
    spdlog::debug("[LVGLUITestFixture] Custom widgets registered");
}

void LVGLUITestFixture::init_subjects() {
    spdlog::debug("[LVGLUITestFixture] Initializing subjects...");

    // Force a clean slate: earlier tests in the shard may have called
    // init_subjects(false) (no XML registration) and left subjects_initialized_
    // set.  That guard would cause our init_subjects(true) to skip XML
    // registration, leaving bindings unresolved (0 observers).
    get_printer_state().deinit_subjects();

    // Core subjects (must be first)
    app_globals_init_subjects();
    NavigationManager::instance().init();
    helix::ui::notification_init_subjects();

    // PrinterState subjects (panels depend on these)
    // Pass true to enable XML subject registration
    get_printer_state().init_subjects(true);
    HelixTestFixture::restart_printer_state_observers();
    // print_render_ready: the home Print Status tile binds it.
    helix::ui::ActivePrintRender::instance().init_subjects();

    // Wizard subjects (needed for wizard components)
    ui_wizard_init_subjects();

    // Emergency stop overlay subjects (recovery dialog bindings)
    EmergencyStopOverlay::instance().init_subjects();

    // The target tool, the per-head data and the tool picker the temperature
    // and filament surfaces bind, as SubjectInitializer starts them. A fresh
    // selection per case: none survives from an earlier one.
    helix::ui::TargetTool::instance().deinit_subjects();
    helix::ui::TargetTool::instance().attach(get_printer_state());
    helix::ui::ToolHeadsModel::instance().attach(get_printer_state());
    helix::ui::ToolPicker::init_subjects();
    helix::settings::init_screensaver_row_subjects();

    // Create disconnected client and API for tests that need them
    m_client = std::make_unique<MoonrakerClient>();
    m_api = std::make_unique<MoonrakerAPI>(*m_client, get_printer_state());

    m_subjects_initialized = true;
    spdlog::debug("[LVGLUITestFixture] Subjects initialized");
}

void LVGLUITestFixture::register_event_callbacks() {
    spdlog::debug("[LVGLUITestFixture] Registering event callbacks...");

    // Wizard callbacks (for navigation buttons)
    ui_wizard_register_event_callbacks();

    // Notification callbacks (for status icons)
    helix::ui::notification_register_callbacks();

    // Heater rows open the temperature graph
    helix::ui::register_heater_row_callbacks();

    // Calibration panel callbacks
    ui_panel_screws_tilt_register_callbacks();
    ui_panel_input_shaper_register_callbacks();

    m_callbacks_registered = true;
    spdlog::debug("[LVGLUITestFixture] Event callbacks registered");
}

void LVGLUITestFixture::register_xml_components() {
    spdlog::debug("[LVGLUITestFixture] Registering XML components...");

    // Use production registration function - registers ALL components
    // in correct dependency order
    helix::register_xml_components();
    // A component registers its #tokens once. One an earlier case loaded on
    // first use, under a plain LVGLTestFixture with no theme, kept empty styles;
    // dropping the idle ones makes them register again against this theme.
    helix::unregister_idle_xml_components();

    m_xml_registered = true;
    spdlog::debug("[LVGLUITestFixture] XML components registered");
}

void LVGLUITestFixture::cleanup() {
    spdlog::debug("[LVGLUITestFixture] Starting cleanup...");

    // The switch outlives lv_xml_deinit(); the next fixture must not inherit it.
    lv_xml_set_strict(LV_XML_STRICT_BINDINGS_DEFAULT);
    lv_xml_reset_unresolved_count();

    // Cleanup follows reverse initialization order (per L041)

    // Destroy API before client (API holds reference to client)
    m_api.reset();
    m_client.reset();

    // Deinitialize subjects
    if (m_subjects_initialized) {
        // Emergency stop overlay subjects
        EmergencyStopOverlay::instance().deinit_subjects();

        // Wizard subjects
        ui_wizard_deinit_subjects();

        // PrinterState subjects, reset first: with them down,
        // HelixTestFixture::reset_all() can no longer clear the fan list or end
        // a print this case started, and the next case inherits both.
        reset_printer_state();
        helix::ui::ToolHeadsModel::instance().deinit_subjects();
        helix::ui::TargetTool::instance().deinit_subjects();
        helix::ui::ActivePrintRender::instance().deinit_subjects();
        get_printer_state().deinit_subjects();

        // Core singleton subjects - must be deinitialized to clear observers
        // before widgets are destroyed, otherwise style broadcasts will hit
        // stale observers pointing to deleted objects
        helix::ui::notification_deinit_subjects();
        app_globals_deinit_subjects();
        NavigationManager::instance().deinit_subjects();

        m_subjects_initialized = false;
    }

    // XML subjects cleanup
    if (m_xml_registered) {
        helix::deinit_xml_subjects();
        m_xml_registered = false;
    }

    // safe_delete_deferred_raw() reparents a child onto lv_layer_top() and hands
    // it to lv_obj_delete_async(). LVGL drains that list from lv_timer_handler(),
    // which the app calls continuously and a test need never call - so without
    // this the object stays on the top layer holding a raw lv_style_t* into the
    // component scope that the next registration frees. Two passes: the first
    // can schedule more deletes as parents go away.
    process_lvgl(5);
    process_lvgl(5);

    m_fully_initialized = false;
    spdlog::debug("[LVGLUITestFixture] Cleanup complete");
}
