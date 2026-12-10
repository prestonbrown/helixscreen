// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "test_fixtures.h"

#include "ui_button.h"
#include "ui_card.h"
#include "ui_dialog.h"
#include "ui_fault_path.h"
#include "ui_filament_motion_glyph.h"
#include "ui_gradient_canvas.h"
#include "ui_humidity_drop.h"
#include "ui_icon.h"
#include "ui_nav.h"
#include "ui_plate_glow.h"
#include "ui_print_render_view.h"
#include "ui_progress_bar.h"
#include "ui_swatch.h"
#include "ui_switch.h"
#include "ui_temp_display.h"
#include "ui_text.h"
#include "ui_text_input.h"
#include "ui_tile_rung.h"
#include "ui_unit_art.h"

#include "app_globals.h"
#include "material_settings_manager.h"
#include "preset_materials.h"
#include "spdlog/spdlog.h"
#include "test_helpers/printer_state_test_access.h"
#include "xml_registration.h"

// Forward declaration — defined in favorite_macro_widget.cpp, not exported in any header.
namespace helix {
void register_favorite_macro_widgets();
} // namespace helix

using namespace helix;

// ============================================================================
// MoonrakerTestFixture Implementation
// ============================================================================

MoonrakerTestFixture::MoonrakerTestFixture() {
    // Initialize printer state with subjects (skip XML registration for tests)
    m_state.init_subjects(false);

    // Create disconnected client - validation happens before network I/O
    m_client = std::make_unique<MoonrakerClient>();

    // Create API with client and state
    m_api = std::make_unique<MoonrakerAPI>(*m_client, m_state);

    spdlog::debug("[MoonrakerTestFixture] Initialized with disconnected client");
}

MoonrakerTestFixture::~MoonrakerTestFixture() {
    // Ensure API is destroyed before client (API holds reference to client)
    m_api.reset();
    m_client.reset();
    spdlog::debug("[MoonrakerTestFixture] Cleaned up");
}

// ============================================================================
// UITestFixture Implementation
// ============================================================================

UITestFixture::UITestFixture() {
    // Initialize UITest virtual input device
    UITest::init(test_screen());
    spdlog::debug("[UITestFixture] Initialized with virtual input device");
}

UITestFixture::~UITestFixture() {
    // Clean up virtual input device
    UITest::cleanup();
    spdlog::debug("[UITestFixture] Cleaned up virtual input device");
}

// ============================================================================
// FullMoonrakerTestFixture Implementation
// ============================================================================

FullMoonrakerTestFixture::FullMoonrakerTestFixture() {
    // Initialize UITest virtual input device
    // (MoonrakerTestFixture constructor already ran)
    UITest::init(test_screen());
    spdlog::debug("[FullMoonrakerTestFixture] Initialized with Moonraker + UITest");
}

FullMoonrakerTestFixture::~FullMoonrakerTestFixture() {
    // Clean up virtual input device
    UITest::cleanup();
    spdlog::debug("[FullMoonrakerTestFixture] Cleaned up");
}

// ============================================================================
// XMLTestFixture Implementation
// ============================================================================
//
// Per-instance PrinterState / MoonrakerClient / MoonrakerAPI. Subjects stay in
// the global LVGL XML scope: each test's init_subjects(true) overwrites the
// previous test's entries with valid pointers. The destructor tears down the
// test screen (and all its observers) BEFORE destroying the state, so no UI
// component outlives the subjects it references.
//
// One-time setup (XML widget classes, fonts, globals.xml, theme, event-cb
// no-ops) happens in setup_global_xml_registrations_once() behind a static
// guard — it's a process-wide side effect that only needs to run the first
// time a fixture is constructed.

bool XMLTestFixture::s_global_registered = false;

/**
 * No-op callback for optional event handlers in XML components.
 * When a component has an optional callback prop with default="",
 * LVGL tries to find a callback named "" which doesn't exist.
 * Registering this no-op callback silences those warnings.
 */
static void xml_test_noop_event_callback(lv_event_t* /*e*/) {
    // Intentionally empty - used for optional callbacks that weren't provided
}

XMLTestFixture::XMLTestFixture() : LVGLTestFixture(), m_state(get_printer_state()) {
    // The parent constructor created a test_screen, but theme initialization
    // (inside the one-time setup) wants no screens present to avoid hanging.
    // Delete it; we recreate a fresh screen below.
    if (m_test_screen != nullptr) {
        lv_obj_delete(m_test_screen);
        m_test_screen = nullptr;
    }

    setup_global_xml_registrations_once();

    // The global PrinterState, reset to a fresh session: the XML names and every
    // get_printer_state() caller under test see the same subjects, as in the app.
    helix::PrinterStateTestAccess::reset(m_state);
    m_state.init_subjects(true);
    HelixTestFixture::restart_printer_state_observers();

    // The app's global subjects (home_edit_mode, platform gates, ...) are live before
    // any XML is built. A fixture that tore them down leaves the names registered
    // against deinitialized subjects, which refuse the bindings built here.
    app_globals_init_subjects();

    // Quick-preset material subjects (preset_material_N_name/_temps). The
    // filament panel, all three temp panels, the temp graph overlay and the PID
    // panel bind these by name, so any XML test that builds one needs them
    // registered or every preset button label silently renders empty.
    helix::MaterialSettingsManager::instance().init();
    helix::presets::init_subjects();
    helix::presets::refresh_subjects();

    m_client = std::make_unique<MoonrakerClient>();
    m_api = std::make_unique<MoonrakerAPI>(*m_client, m_state);

    // Recreate the test screen (theme is already applied from the one-time setup).
    m_test_screen = lv_obj_create(nullptr);
    lv_screen_load(m_test_screen);

    spdlog::debug("[XMLTestFixture] Initialized on the global PrinterState");
}

XMLTestFixture::~XMLTestFixture() {
    // ORDER MATTERS: destroy screen/components FIRST so no observers or XML
    // bindings hold pointers into m_state's subjects when we tear them down.
    //
    // We handle screen deletion here rather than letting ~LVGLTestFixture do it
    // because (a) state cleanup must come after, and (b) we want to nullify
    // m_test_screen so the base dtor's screen-delete becomes a no-op.
    if (m_test_screen != nullptr) {
        // Mirror ~LVGLTestFixture: if our screen is active, swap to a temp
        // screen before deleting to avoid "deleting active screen" warnings.
        lv_obj_t* active = lv_screen_active();
        if (active == m_test_screen) {
            lv_obj_t* temp = lv_obj_create(nullptr);
            lv_screen_load(temp);
        }
        lv_obj_delete(m_test_screen);
        m_test_screen = nullptr;
    }

    // Reverse-construction-order teardown. API holds a reference to client and
    // state; client is standalone. The global state stays up, as it does in the app.
    m_api.reset();
    m_client.reset();

    spdlog::debug("[XMLTestFixture] Cleaned up");
}

void XMLTestFixture::setup_global_xml_registrations_once() {
    // Add new widget registrations, XML components, event-cb no-ops, or theme
    // setup calls here when introducing new test-only XML primitives. Everything
    // in this helper runs exactly once per process.
    if (s_global_registered)
        return;

    spdlog::debug("[XMLTestFixture] First-time initialization of global XML registrations");

    // 1. Register fonts (required before theme)
    AssetManager::register_all();

    // 2. Register globals.xml (required for constants - must come before theme)
    lv_xml_register_component_from_file("A:ui_xml/globals.xml");

    // 3. Initialize theme (uses globals constants, registers responsive values)
    theme_manager_init(lv_display_get_default(), false); // light mode for tests
    // What every case starts from; the first fixture to get here records it.
    helix::test::note_theme_baseline();

    // 3.5 Shared cross-file styles (ui_xml/styles.xml), same as production's
    // register_xml_components(): must run after theme init so #token values in
    // the styles resolve, and before any component that borrows a
    // styles.<name> reference - otherwise those references fail silently.
    lv_xml_register_component_from_file("A:ui_xml/styles.xml");

    // 4. Register custom widgets (must be done before loading components that use them)
    helix::ui::icon::register_widget(); // icon component
    helix::ui::register_unit_art_widget();
    helix::ui::register_humidity_drop_widget();         // humidity_drop
    helix::ui::register_print_render_view_widget();     // print_render_view
    ui_gradient_canvas_register();                      // ui_gradient_canvas
    helix::ui::register_filament_motion_glyph_widget(); // filament_motion_glyph
    helix::ui::register_plate_glow_widget();            // plate_glow
    helix::ui::register_tile_rung_binding();            // <bind_tile_rung>
    helix::ui::register_swatch_paint_widget();          // <swatch_paint>, inside color_swatch
    ui_text_init();         // text_heading, text_body, text_small, text_xs
    ui_text_input_init();   // text_input (textarea with bind_text support)
    ui_button_init();       // ui_button with bind_icon support
    ui_progress_bar_init(); // progress_bar (print progress, preview card)
    ui_card_register();     // ui_card
    ui_temp_display_init(); // temp_display

    // 5. Register no-op callbacks for event handlers in XML components
    lv_xml_register_event_cb(nullptr, "", xml_test_noop_event_callback);
    lv_xml_register_event_cb(nullptr, "on_header_back_clicked", xml_test_noop_event_callback);
    helix::nav::register_user_back_callback();

    // nozzle_temp_panel / bed_temp_panel are `<view extends="overlay_panel">` and
    // draw the heater glyph with <nozzle_icon>. An unregistered dependency makes
    // the whole component fail to parse, so without these two the panels create
    // as nullptr and every binding test against them fails on a bare nullptr.
    // Every header button is a <header_action>; an unregistered one would vanish
    // and hand its bindings to the actions slot.
    lv_xml_register_component_from_file("A:ui_xml/header_action.xml");
    lv_xml_register_component_from_file("A:ui_xml/overlay_panel.xml");
    lv_xml_register_component_from_file("A:ui_xml/components/nozzle_icon.xml");

    // The heater status area rides inside controls_panel and
    // temp_graph_overlay; an unregistered instance silently vanishes from the
    // tree and only the surrounding row renders.
    lv_xml_register_component_from_file("A:ui_xml/components/heater_status.xml");

    // Dependencies of print_status_preview_card. An unregistered component
    // name inside a parsed file makes that element (and only it) vanish from
    // the built tree - the card's two progress bars were silently absent from
    // every test that instantiated it until these were registered.
    lv_xml_register_component_from_file("A:ui_xml/components/preview_stack.xml");
    lv_xml_register_component_from_file("A:ui_xml/components/progress_bar.xml");

    // Register widgets needed by favorite_macro_config_modal
    ui_dialog_register();
    ui_switch_register();
    // Register favorite macro widget callbacks, subjects, and the new modal component
    helix::register_favorite_macro_widgets();
    // Register no-op for optional setting_toggle_row info button callback
    lv_xml_register_event_cb(nullptr, "on_setting_info_clicked", xml_test_noop_event_callback);
    // Register components used by the modal
    lv_xml_register_component_from_file("A:ui_xml/divider_horizontal.xml");
    lv_xml_register_component_from_file("A:ui_xml/setting_toggle_row.xml");
    // Options-tab action row. An unregistered component does not merely vanish:
    // the parser reparents its children onto the enclosing object, so its
    // visibility bind would pin section_options hidden (same trap info_note
    // documents above).
    lv_xml_register_component_from_file("A:ui_xml/setting_action_row.xml");
    // modal_header is a dependency of favorite_macro_config_modal (shared modal header).
    lv_xml_register_component_from_file("A:ui_xml/modal_header.xml");
    // <info_note> sits inside the modal's Options section, and an unregistered
    // component does not merely vanish: the parser reparents an unknown tag's
    // children onto the enclosing object, so info_note's
    // `bind_flag_if_eq fav_macro_require_confirm` would land on section_options
    // and pin that whole section hidden for as long as confirmation is on.
    lv_xml_register_component_from_file("A:ui_xml/info_note.xml");
    lv_xml_register_component_from_file("A:ui_xml/favorite_macro_config_modal.xml");
    // The defaults editor the config modal's "Default Parameters" row opens. Its
    // subjects and event callbacks register lazily from MacroParamModal itself;
    // only the component files need listing here (form_field is the label +
    // textarea row the editor builds its parameter inputs from).
    lv_xml_register_component_from_file("A:ui_xml/macro_param_modal.xml");
    lv_xml_register_component_from_file("A:ui_xml/form_field.xml");

    // <fault_path> + the fault_path_segment subject it binds. Embedded by
    // ams_loading_error_modal.xml and action_prompt_modal.xml, both of which
    // tests register directly (#1184).
    helix::ui::fault_path_register();

    // <context_menu_backdrop> is the root every context menu extends, so it has
    // to exist before a test registers any of them.
    lv_xml_register_component_from_file("A:ui_xml/components/context_menu_backdrop.xml");
    // <context_menu_card> is the card they all nest inside it, so it has to be
    // here for the same reason.
    lv_xml_register_component_from_file("A:ui_xml/components/context_menu_card.xml");
    // The rows plugin menu items add to any context menu.
    lv_xml_register_component_from_file("A:ui_xml/components/plugin_menu_heading.xml");
    lv_xml_register_component_from_file("A:ui_xml/components/plugin_menu_row.xml");
    lv_xml_register_component_from_file("A:ui_xml/components/plugin_menu_empty.xml");

    s_global_registered = true;
}

bool XMLTestFixture::register_component(const char* component_name) {
    char path[256];
    snprintf(path, sizeof(path), "A:ui_xml/%s.xml", component_name);
    lv_result_t result = lv_xml_register_component_from_file(path);
    if (result != LV_RESULT_OK) {
        spdlog::warn("[XMLTestFixture] Failed to register component '{}' from {}", component_name,
                     path);
        return false;
    }
    spdlog::debug("[XMLTestFixture] Registered component '{}'", component_name);
    return true;
}

lv_obj_t* XMLTestFixture::create_component(const char* component_name) {
    return create_component(component_name, nullptr);
}

lv_obj_t* XMLTestFixture::create_component(const char* component_name, const char** attrs) {
    lv_obj_t* obj = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), component_name, attrs));
    if (obj == nullptr) {
        spdlog::warn("[XMLTestFixture] Failed to create component '{}'", component_name);
    } else {
        spdlog::debug("[XMLTestFixture] Created component '{}'", component_name);
    }
    return obj;
}
