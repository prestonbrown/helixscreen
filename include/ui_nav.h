// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <memory>
#include <string>

struct _lv_obj_t;
typedef struct _lv_obj_t lv_obj_t;
struct _lv_subject_t;
typedef struct _lv_subject_t lv_subject_t;

class IPanelLifecycle;

namespace helix {

/// Callback type for overlay close notifications
using OverlayCloseCallback = std::function<void()>;

/**
 * @brief Navigation panel identifiers
 *
 * Order matches app_layout.xml panel children for index-based access.
 */
enum class PanelId {
    Home = 0,    ///< Panel 0: Home
    PrintSelect, ///< Panel 1: Print Select (beneath Home)
    Controls,    ///< Panel 2: Controls
    Filament,    ///< Panel 3: Filament
    Settings,    ///< Panel 4: Settings
    Advanced,    ///< Panel 5: Advanced
    Count        ///< Total number of panels
};

/**
 * @brief Whether overlays pushed from a nav root are destinations by default.
 *
 * Settings is the one root users navigate *within* rather than launch things
 * from: Settings > Connection > Network is a sub-screen of Settings, not a layer
 * over it, so it renders at destination width (iOS push semantics). Every other root
 * launches tools you return from, which get the gapped transient width.
 *
 * See include/overlay_class.h and prestonbrown/helixscreen#1178.
 */
constexpr bool nav_root_is_destination(PanelId id) {
    return id == PanelId::Settings;
}

} // namespace helix

/// PanelId::Count as an int.
constexpr int kUiPanelCount = static_cast<int>(helix::PanelId::Count);

/// The navigation calls most callers need, without the NavigationManager class.
/// Each forwards to NavigationManager::instance(); include ui_nav_manager.h only
/// for the rest of its surface. A widget argument is nullptr or live: an owner
/// holds its root in a WidgetRef and passes that (prestonbrown/helixscreen#1983).
namespace helix::nav {

/// Show @p overlay on top of the stack. Queued; see NavigationManager::push_overlay().
void push_overlay(lv_obj_t* overlay, bool hide_previous = true);

/// Pop the top overlay. Queued; see NavigationManager::go_back().
bool go_back();

/// go_back(), then @p answer once the pop has run: the panel beneath is active again
/// by then, so an answer that starts work is not undone by that panel's on_activate().
bool go_back_then(const char* tag, std::function<void()> answer);

/// go_back() for a pop the user asked for (Escape, a back control): a form that holds
/// edits asks before it goes. See NavigationManager::mark_user_back().
bool go_back_by_user();

/// Switch the app to @p printer_id; see NavigationManager::trigger_printer_switch().
void trigger_printer_switch(const std::string& printer_id);

/// Registers the XML callback a back control fires before its own, so the pop
/// it causes counts as the user's (NavigationManager::mark_user_back()).
void register_user_back_callback();

/// Registers on_nav_clicked, the navbar buttons' XML callback: each button's
/// user_data is its PanelId, and the switch is queued like any panel request.
void register_navbar_callback();

/// Pop a specific overlay, decided in queue order. See NavigationManager::close_overlay().
void close_overlay(lv_obj_t* overlay);

/// Pair @p widget with its lifecycle. See NavigationManager::register_overlay_instance().
void register_overlay(lv_obj_t* widget, IPanelLifecycle* overlay, bool persistent = false);

/// Drop @p widget's lifecycle pairing; a no-op once NavigationManager is destroyed.
void unregister_overlay(lv_obj_t* widget);

/// Run @p callback when @p overlay closes. See
/// NavigationManager::register_overlay_close_callback().
void on_close(lv_obj_t* overlay, OverlayCloseCallback callback);

/// Drop @p overlay's close callback; a no-op once NavigationManager is destroyed.
void clear_on_close(lv_obj_t* overlay);

/// Leave @p overlay's width to its owner; push_overlay() will not resize it.
void set_overlay_width_unmanaged(lv_obj_t* overlay);

/// Swap the base panel. See NavigationManager::set_active().
void set_active(PanelId panel_id);

/// Register the full-screen setup page beside the app layout. See
/// NavigationManager::set_setup_screen().
void set_setup_screen(lv_obj_t* setup_screen);

/// Do what tapping @p panel_id's navigation bar button does, queued for a later
/// UpdateQueue drain, as an LVGL event callback needs. See
/// NavigationManager::request_panel(). True when the switch ran or was queued; false
/// when the request was declined (already there, printer disconnected, Klipper not ready).
bool request_panel(PanelId panel_id);

/// Deactivate the current panel and overlay and clear the navigation registries. See
/// NavigationManager::shutdown().
void shutdown();

/// True when @p panel is the topmost stack entry, so go_back() would pop it.
bool is_on_top(lv_obj_t* panel);

/// A screen freed a large working set without closing: release freed heap as closes do
/// (NavigationManager::request_heap_trim()).
void request_heap_trim();

/// True when @p panel is anywhere in the overlay stack.
bool is_in_stack(lv_obj_t* panel);
/// See NavigationManager::is_sweeping().
bool is_sweeping();

/// Build an overlay under the "Loading..." pill on the limited tiers. See
/// NavigationManager::build_under_loading_pill().
void build_under_loading_pill(const std::function<void()>& build);

/// True from push_overlay(@p panel) until its queued push runs.
bool is_push_pending(lv_obj_t* panel);

/// True while @p panel is open as an overlay: in the stack or queued for a push.
bool is_open(lv_obj_t* panel);

/// True while @p panel is on screen or about to be: queued for a push, in the
/// stack, or off the stack but still drawn as it slides out. A guard against
/// opening a panel twice asks this.
bool is_showing(lv_obj_t* panel);

/// The active main panel, a PanelId int, as NavigationManager publishes it.
lv_subject_t* active_panel_subject();

/// The lifetime to observe active_panel_subject() with.
std::shared_ptr<bool> subjects_lifetime();

/// True while an overlay covers the main panel: the push deactivated it.
bool main_panel_covered();

/// True while any overlay is open or on its way onto the stack.
bool has_open_overlays();

/// Open or close the printer switch menu under the navbar's printer badge.
void toggle_printer_menu();

/// The overlay on top of the nav stack; nullptr while a main panel is on top or after
/// navigation shut down.
lv_obj_t* top_overlay();

/// The title of the printer fault the overlay on top shows; nullptr when it shows none.
const char* top_overlay_fault_title();

/// Tell the active main panel and every open overlay that a printer fault's dialog came
/// up over them (IPanelLifecycle::on_fault_raised()).
void tell_views_fault_raised();

/// Tell the active main panel and every open overlay that a dialog opened
/// (IPanelLifecycle::on_dialog_opened()).
void tell_views_dialog_opened();

/// The app layout (navbar and panel slots); nullptr before it is set or after shutdown.
lv_obj_t* app_layout();

/// True when @p obj is an overlay's or a modal's backdrop, including one still fading out
/// with its modal: a dim layer with no controls of its own.
bool is_backdrop(lv_obj_t* obj);

/// Width in pixels of the navbar when it is a visible column beside the panels; 0
/// when it is hidden, along the bottom (portrait), or not built yet.
int side_navbar_width();

} // namespace helix::nav
