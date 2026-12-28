// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_nav_manager.h"

#include "ui_emergency_stop.h"
#include "ui_fonts.h"
#include "ui_key_nav.h"
#include "ui_keyboard_manager.h"
#include "ui_modal.h"
#include "ui_nav_switch_trace.h"
#include "ui_nav_transitions.h"
#include "ui_next_tick.h"
#include "ui_overlay_open_trace.h"
#include "ui_panel_base.h"
#include "ui_panel_home.h"
#include "ui_utils.h"
#include "ui_view_state_carry.h"

#include "app_globals.h"
#include "backdrop_blur.h"
#include "connection_state.h" // For ConnectionState enum
#include "core/http_executor.h"
#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "env_knobs.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "layout_manager.h"
#include "lvgl.h"
#include "overlay_base.h"
#include "overlay_class.h"
#include "page_scroll_auto_inject.h"
#include "platform_capabilities.h"
#include "printer_network_state.h"
#include "printer_state.h" // For KlippyState enum
#include "sound_manager.h"
#include "system/crash_handler.h"
#include "system/telemetry_manager.h"
#include "theme_manager.h"
#include "theme_paper.h"
#include "xml_registration.h"

#include <spdlog/spdlog.h>

using namespace helix;
using helix::ui::observe;

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <utility>
#include <vector>

using helix::nav::make_loading_scrim;
#if defined(HELIX_PLATFORM_ESP32)
using helix::nav::NavTransitionScrim;
#endif
using helix::nav::reset_overlay_transform;
using helix::nav::SwitchTrace;

// SINGLETON INSTANCE

// Flag set by NavigationManager destructor to detect static destruction.
// Using namespace-scope static ensures it's initialized before main() and
// outlives all function-local statics, including the singleton itself.
namespace {
bool g_nav_manager_destroyed = false;

// Strict overlay-registration check (dev/test only). Mirrors the L081
// HELIX_STRICT_BG_THREAD_CHECK machinery: opt-in via env or setter, compiled
// out in release builds. See NavigationManager::set_overlay_registration_strict.
std::atomic<bool> g_overlay_strict{false};
std::atomic<bool> g_overlay_strict_env_read{false};

bool overlay_registration_strict() {
#ifdef HELIX_RELEASE_BUILD
    return false;
#else
    if (!g_overlay_strict_env_read.load(std::memory_order_acquire)) {
        if (helix::env_flag("HELIX_STRICT_OVERLAY_CHECK")) {
            g_overlay_strict.store(true, std::memory_order_release);
        }
        g_overlay_strict_env_read.store(true, std::memory_order_release);
    }
    return g_overlay_strict.load(std::memory_order_acquire);
#endif
}

} // namespace

void NavigationManager::set_overlay_registration_strict(bool enabled) noexcept {
    g_overlay_strict.store(enabled, std::memory_order_release);
    // An explicit setter call wins over the env var — mark as resolved so a
    // later env read can't clobber the test's choice.
    g_overlay_strict_env_read.store(true, std::memory_order_release);
}

NavigationManager::~NavigationManager() {
    g_nav_manager_destroyed = true;
}

NavigationManager& NavigationManager::instance() {
    static NavigationManager inst;
    return inst;
}

bool NavigationManager::is_destroyed() {
    // Guard against Static Destruction Order Fiasco.
    // This flag is set by NavigationManager's destructor, so it accurately
    // reflects whether the singleton's internal data structures are valid.
    return g_nav_manager_destroyed;
}

// HELPER METHODS

const char* NavigationManager::panel_id_to_name(PanelId id) {
    static const char* names[] = {"home_panel",     "print_select_panel", "controls_panel",
                                  "filament_panel", "settings_panel",     "advanced_panel"};
    if (static_cast<int>(id) < kUiPanelCount) {
        return names[static_cast<int>(id)];
    }
    return "unknown_panel";
}

bool NavigationManager::panel_requires_connection(PanelId panel) {
    return panel == PanelId::Controls || panel == PanelId::Filament;
}

bool NavigationManager::is_printer_connected() const {
    auto* subject = get_printer_state().network_state().get_printer_connection_state_subject();
    return lv_subject_get_int(subject) == 2;
}

bool NavigationManager::is_klippy_ready() const {
    auto* subject = get_printer_state().network_state().get_klippy_state_subject();
    return lv_subject_get_int(subject) == 0; // KlippyState::READY
}

// Runs an overlay close callback on the next LVGL tick. Close callbacks delete
// widgets, and the paths that fire them run inside UpdateQueue drains or LVGL
// animation callbacks, where a synchronous delete corrupts LVGL's event list
// (prestonbrown/helixscreen#637). An overlay registered when it closes and
// unregistered by the tick lost its owner in between, and the callback captures
// that owner, so it is dropped.
void NavigationManager::defer_close_callback(OverlayCloseCallback callback, lv_obj_t* overlay) {
    const bool had_owner = is_overlay_registered(overlay);
    const uint64_t target = track_queued_target(overlay);
    helix::ui::run_next_tick([cb = std::move(callback), target, had_owner]() {
        if (g_nav_manager_destroyed) {
            return;
        }
        auto& mgr = NavigationManager::instance();
        if (lv_obj_t* live = mgr.take_queued_target(target);
            had_owner && !mgr.is_overlay_registered(live)) {
            spdlog::debug("[NavigationManager] Owner of an overlay left before its close "
                          "callback ran; dropping it");
            return;
        }
        cb();
    });
}

bool NavigationManager::is_overlay_registered(lv_obj_t* overlay) const {
    return overlay_instances_.count(overlay) > 0 ||
           persistent_overlay_instances_.count(overlay) > 0;
}

void NavigationManager::retire_overlay(lv_obj_t* overlay) {
    // Both run inside UpdateQueue drains or LVGL animation callbacks, where a
    // synchronous delete corrupts LVGL's event list (#637, #620).
    backdrop_.retire(overlay);
    request_heap_trim();

    auto callback_it = overlay_close_callbacks_.find(overlay);
    if (callback_it != overlay_close_callbacks_.end()) {
        spdlog::trace("[NavigationManager] Deferring close callback for overlay {}",
                      (void*)overlay);
        defer_close_callback(std::move(callback_it->second), overlay);
        overlay_close_callbacks_.erase(callback_it);
    }
}

void NavigationManager::request_heap_trim() {
    idle_xml_release_pending_ = helix::kReleaseClosedUi;
    schedule_heap_trim();
}

void NavigationManager::schedule_heap_trim() {
    // Trailing debounce: a burst of closes releases once, after the last one.
    heap_trim_timer_.schedule([this]() {
        // The closed overlays' component definitions go before the trim, so the
        // trim returns their pages too; the next open registers them again. Once
        // per settle: a trim retried below does not walk them again.
        if (idle_xml_release_pending_) {
            idle_xml_release_pending_ = false;
            helix::unregister_idle_xml_components();
        }
        if (!helix::heap_trim_supported())
            return;
        const uint32_t now = lv_tick_get();
        if (!helix::heap_trim_due(now, last_heap_trim_ms_)) {
            schedule_heap_trim();
            return;
        }
        last_heap_trim_ms_ = now;
        // malloc_trim walks every arena under its lock: never on the frame path.
        helix::http::HttpExecutor::fast().submit([] { helix::release_free_heap(); });
    });
}

void NavigationManager::clear_overlay_stack() {
    // L081 Mech D defense: cancel in-flight pointer input before bulk teardown.
    // Stale clicks queued in indev would otherwise dispatch to widgets we're
    // about to destroy, with the dispatch reading a freed event_dsc_t array.
    lv_indev_reset(nullptr, nullptr);
    crash_handler::breadcrumb::note("indev_rst", "clear_stack", 0);
    spdlog::debug("[NavigationManager] indev_rst:clear_stack");

    sweeping_ = true;
    // Hide all overlay panels immediately (no animation for connection loss)
    while (panel_stack_.size() > 1) {
        lv_obj_t* overlay = panel_stack_.back();
        lv_obj_set_hidden(overlay, true);
        reset_overlay_transform(overlay);

        // Deactivate the overlay to stop background work (camera, timers, etc.)
        // and invalidate lifetime tokens. Without this, overlays like QrScanner
        // keep their camera running after connection loss. (#632)
        auto inst_it = overlay_instances_.find(overlay);
        if (inst_it != overlay_instances_.end() && inst_it->second) {
            inst_it->second->on_deactivate(DeactivateReason::NavigateAway);
        }

        // clear_overlay_stack() is called from subject observers (connection
        // loss, klippy shutdown) which fire inside process_pending(), so the
        // overlay's teardown must not run synchronously here.
        retire_overlay(overlay);

        panel_stack_.pop_back();
        spdlog::trace("[NavigationManager] Cleared overlay {} from stack", (void*)overlay);
    }

    sweeping_ = false;

    // overlay_geometry_ and overlay_width_unmanaged_ are kept: they describe the
    // widget, not the stack, and a cached overlay comes back as it was. Its
    // recorded base padding is the only true one (it still carries the cap's
    // padding, so a fresh read would add the overflow twice), and an overlay
    // marked unmanaged once at creation stays unmanaged. Entries go with their
    // widget (scrub_deleted_widget).

    backdrop_.release_primary();
    publish_top_overlay();

    spdlog::trace("[NavigationManager] Overlay stack cleared (connection gating)");
}

void NavigationManager::activate_restored_target() {
    if (!restore_activation_pending_) {
        return;
    }
    // Clear BEFORE dispatching: on_activate() may navigate (PrintSelectPanel's
    // Print-Last flow calls set_active()), which can queue another go_back().
    restore_activation_pending_ = false;

    if (panel_stack_.size() == 1) {
        // Back to main panel - activate it
        main_panel_deactivated_for_overlay_ = false;
        if (panels_.instance(static_cast<int>(active_panel_))) {
            spdlog::trace("[NavigationManager] Activating main panel {} after overlay closed",
                          static_cast<int>(active_panel_));
            panels_.instance(static_cast<int>(active_panel_))->on_activate();
            keep_suspended(panels_.instance(static_cast<int>(active_panel_)));
        }
    } else if (panel_stack_.size() > 1) {
        // Back to previous overlay - activate it
        lv_obj_t* now_visible = panel_stack_.back();
        auto overlay_it = overlay_instances_.find(now_visible);
        if (overlay_it != overlay_instances_.end() && overlay_it->second) {
            spdlog::trace("[NavigationManager] Activating previous overlay {}",
                          overlay_it->second->get_name());
            overlay_it->second->on_activate();
            keep_suspended(overlay_it->second);
        }
    }
}

// OBSERVER HANDLERS (used by factory-created observers)

void NavigationManager::handle_active_panel_change(int32_t new_active_panel) {
#if defined(HELIX_PLATFORM_ESP32)
    // Busy scrim + input block for the whole transition (ESP32-only; no-op on the
    // nested inner change if switch_to_panel_impl cascaded here).
    NavTransitionScrim scrim_guard(nav_scrim_active_, panels_.needs_build(new_active_panel));
#endif
    // Deferred bring-up for writes to active_panel that bypass set_active() and
    // switch_to_panel_impl(). No-op on desktop and for already-built panels.
    panels_.ensure_built(new_active_panel);
    panels_.reclaim(new_active_panel);
    panels_.show_only(new_active_panel);
}

void NavigationManager::handle_connection_state_change(int state) {
    bool was_connected =
        (previous_connection_state_ == static_cast<int>(ConnectionState::CONNECTED));
    bool is_connected = (state == static_cast<int>(ConnectionState::CONNECTED));

    // Only redirect if we were previously connected and are now disconnected
    if (was_connected && !is_connected) {
        if (disconnect_expected_) {
            // Consume the one-shot ON THE FALLING EDGE, not on entry. The latch
            // cannot live in previous_connection_state_: every deferred
            // connection apply writes that field, so a CONNECTED apply still
            // undrained when the app backgrounds would overwrite it and the
            // synthetic DISCONNECTED behind it would read as real (#1245).
            disconnect_expected_ = false;
            spdlog::debug("[NavigationManager] Expected disconnect on panel {} - staying put",
                          static_cast<int>(active_panel_));
        } else if (panel_requires_connection(active_panel_)) {
            spdlog::info("[NavigationManager] Connection lost on panel {} - navigating to home",
                         static_cast<int>(active_panel_));

            clear_overlay_stack();
            set_active(PanelId::Home);
        }
    }

    previous_connection_state_ = state;
}

void NavigationManager::mark_disconnect_expected() {
    // Arm a one-shot that the next CONNECTED→DISCONNECTED transition consumes,
    // so the disconnect queued by on_enter_background() doesn't clear the
    // overlay stack when it drains on resume (#1245).
    disconnect_expected_ = true;
}

void NavigationManager::handle_klippy_state_change(int state) {
    bool was_ready = (previous_klippy_state_ == static_cast<int>(KlippyState::READY));
    bool is_ready = (state == static_cast<int>(KlippyState::READY));

    // A SAVE_CONFIG or user-initiated restart bounces Klipper through a transient
    // SHUTDOWN. Don't yank the user off their calibration panel to Home for it —
    // the panel is still valid and klippy returns to READY within seconds.
    if (was_ready && !is_ready && EmergencyStopOverlay::instance().is_expected_restart()) {
        spdlog::debug("[NavigationManager] Klippy left READY during expected restart on panel {} "
                      "- staying put",
                      static_cast<int>(active_panel_));
        previous_klippy_state_ = state;
        return;
    }

    // Redirect to home if klippy enters non-READY state (SHUTDOWN/ERROR) while on restricted panel
    if (was_ready && !is_ready && panel_requires_connection(active_panel_)) {
        const char* state_name = (state == static_cast<int>(KlippyState::SHUTDOWN)) ? "SHUTDOWN"
                                 : (state == static_cast<int>(KlippyState::ERROR))  ? "ERROR"
                                                                                    : "non-READY";
        spdlog::info("[NavigationManager] Klippy {} on panel {} - navigating to home", state_name,
                     static_cast<int>(active_panel_));

        clear_overlay_stack();
        set_active(PanelId::Home);
    }

    previous_klippy_state_ = state;
}

// EVENT CALLBACKS

void NavigationManager::backdrop_click_event_cb(lv_event_t* e) {
    lv_obj_t* target = static_cast<lv_obj_t*>(lv_event_get_target(e));
    lv_obj_t* current = static_cast<lv_obj_t*>(lv_event_get_current_target(e));

    // Only respond if the event was directly on the backdrop (not bubbled)
    if (target != current) {
        return;
    }

    auto& mgr = NavigationManager::instance();

    if (lv_event_get_code(e) == LV_EVENT_PRESSED) {
        // Capture keyboard visibility at PRESS time. LVGL's indev_proc_press
        // sends PRESSED before indev_click_focus, whose DEFOCUS hides the
        // keyboard — so by CLICKED, is_visible() would already read false.
        mgr.backdrop_.note_press(KeyboardManager::instance().is_visible());
        return;
    }

    // LV_EVENT_CLICKED — a tap that dismissed the on-screen keyboard must not
    // also dismiss (or navigate away from) the overlay behind it. Consume this
    // tap for the keyboard dismiss only; a second tap dismisses the overlay.
    if (mgr.backdrop_.take_keyboard_dismiss()) {
        spdlog::trace(
            "[NavigationManager] Backdrop tap dismissed on-screen keyboard; overlay kept");
        return;
    }

    // Only process if there's an overlay to close (stack > 1 means overlays exist)
    if (mgr.panel_stack_.size() <= 1) {
        return;
    }

    // Get click position to check if it's in the navbar area
    lv_point_t click_point;
    lv_indev_get_point(lv_indev_active(), &click_point);

    // Check if click is in navbar area and find which button was clicked.
    //
    // Tested against the bar's own coordinates rather than "x < navbar_width".
    // The width comparison assumes the bar is a full-height strip pinned to the
    // leading edge, which only holds in landscape. In portrait the bar lies along
    // the bottom at width="100%", where that test is true for every point on the
    // screen.
    if (mgr.navbar_widget_) {
        lv_area_t navbar_area;
        lv_obj_get_coords(mgr.navbar_widget_, &navbar_area);

        if (click_point.x >= navbar_area.x1 && click_point.x <= navbar_area.x2 &&
            click_point.y >= navbar_area.y1 && click_point.y <= navbar_area.y2) {
            if (lv_obj_t* target = navbar_target_at(mgr.navbar_widget_, click_point)) {
                spdlog::trace("[NavigationManager] Backdrop click forwarded to navbar '{}'",
                              lv_obj_get_name(target) ? lv_obj_get_name(target) : "?");
                // Simulate the navbar button click by sending a clicked event
                lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);
                return;
            }

            // Click was in navbar area but not on a button - just close overlay
            spdlog::trace("[NavigationManager] Backdrop clicked in navbar area (no button hit)");
        }
    }

    // Regular backdrop click - close topmost overlay
    spdlog::trace("[NavigationManager] Backdrop clicked, closing topmost overlay");
    mgr.mark_user_back();
    mgr.go_back();
}

bool NavigationManager::take_backdrop_keyboard_dismiss() {
    return backdrop_.take_keyboard_dismiss();
}

NavigationManager::PanelRequest NavigationManager::request_panel(PanelId panel_id,
                                                                 SwitchDispatch dispatch) {
    const int id = static_cast<int>(panel_id);

    // Already on this panel with no overlays: special handling per panel
    if (panel_id == active_panel_ && !has_open_overlays()) {
        if (panel_id == PanelId::Home) {
            // Tapping home while on home scrolls carousel to page 0
            spdlog::debug("[NavigationManager] Already on Home - navigating to main page");
            get_global_home_panel().go_to_main_page();
            return PanelRequest::HomeRetapped;
        }
        spdlog::debug("[NavigationManager] Skipping - already on panel {} with no overlays", id);
        return PanelRequest::AlreadyActive;
    }

    // Block navigation to connection-required panels when disconnected or klippy not ready
    if (panel_requires_connection(panel_id)) {
        if (!is_printer_connected()) {
            spdlog::info("[NavigationManager] Navigation to panel {} blocked - not connected", id);
            return PanelRequest::BlockedDisconnected;
        }
        if (!is_klippy_ready()) {
            spdlog::info("[NavigationManager] Navigation to panel {} blocked - klippy not ready",
                         id);
            return PanelRequest::BlockedKlippyNotReady;
        }
    }

    if (dispatch == SwitchDispatch::Queued) {
        // Queued: the switch runs in a later UpdateQueue drain, never during a render
        spdlog::trace("[NavigationManager] Queuing switch to panel {}", id);
        helix::ui::queue_update("NavigationManager::request_panel",
                                [id]() { NavigationManager::instance().switch_to_panel_impl(id); });
    } else {
        spdlog::trace("[NavigationManager] Switching to panel {} inline", id);
        switch_to_panel_impl(id);
    }
    return PanelRequest::Switched;
}

void NavigationManager::switch_to_panel_impl(int panel_id) {
    SwitchTrace trace(panel_id);
#if defined(HELIX_PLATFORM_ESP32)
    // Busy scrim + input block for the whole transition (ESP32-only). Outermost
    // owner; a cascade into handle_active_panel_change won't create a second one.
    NavTransitionScrim scrim_guard(nav_scrim_active_, panels_.needs_build(panel_id));
#endif
    spdlog::trace("[NavigationManager] switch_to_panel_impl executing for panel {}", panel_id);

    // Deferred bring-up (ESP32): build the target panel on first navigation so
    // the overlay/stack/show logic below sees a real widget. No-op on desktop
    // and for already-built panels. The builder paints a loading state before
    // the blocking create; see PanelFactory::build_deferred_panel.
    panels_.ensure_built(panel_id);
    // A home full page showing this panel's tree gives it back before it is shown.
    panels_.reclaim(panel_id);
    SwitchTrace::mark("build");

    // L081 Mech D defense: cancel in-flight pointer input before panel switch.
    // Sends LV_EVENT_INDEV_RESET to current act_obj while it's still alive,
    // then nulls indev->pointer.act_obj so the next dispatch can't target a
    // widget we're about to tear down.
    lv_indev_reset(nullptr, nullptr);
    crash_handler::breadcrumb::note("indev_rst", "switch_panel", panel_id);
    spdlog::debug("[NavigationManager] indev_rst:switch_panel({})", panel_id);

    // Hide ALL visible overlay panels
    lv_obj_t* screen = lv_screen_active();
    if (screen) {
        for (uint32_t i = 0; i < lv_obj_get_child_count(screen); i++) {
            lv_obj_t* child = lv_obj_get_child(screen, static_cast<int32_t>(i));
            if (lv_obj_is_hidden(child)) {
                continue;
            }

            // Screen chrome (the navbar E-stop) and open modals are not overlays.
            if (child == app_layout_widget_ || child == setup_screen_.get() ||
                helix::ui::is_screen_chrome(child) ||
                ModalStack::instance().backdrop_for_backdrop(child)) {
                continue;
            }

            if (!panels_.is_main_panel(child)) {
                lv_obj_set_hidden(child, true);
                reset_overlay_transform(child);
                spdlog::trace("[NavigationManager] Hiding overlay panel {} (nav button clicked)",
                              (void*)child);
            }
        }
    }

    panels_.show_only(-1);

    // Deactivate overlays, invoke close callbacks, and clean up backdrops
    // for any overlays being cleared (e.g., settings overlay needs on_deactivate to save).
    // Persistent overlays (e.g., PrintStatusPanel) are SKIPPED — they continue
    // collecting data (temperature history) in the background across navbar switches.
    // One held under an unasked cover is already deactivated, and is told it is left.
    for (size_t i = 0; i < panel_stack_.size(); ++i) {
        lv_obj_t* panel = panel_stack_[i];
        const bool is_persistent =
            persistent_overlay_instances_.count(panel) > 0 && !held_under_unasked(i);

        if (!is_persistent) {
            // Call on_deactivate() if this overlay has a registered instance
            auto inst_it = overlay_instances_.find(panel);
            if (inst_it != overlay_instances_.end() && inst_it->second) {
                spdlog::trace("[NavigationManager] Calling on_deactivate() for overlay {} (navbar)",
                              (void*)panel);
                inst_it->second->on_deactivate(DeactivateReason::NavigateAway);
            }
        } else {
            spdlog::trace(
                "[NavigationManager] Skipping on_deactivate() for persistent overlay {} (navbar)",
                (void*)panel);
        }

        // switch_to_panel_impl() can be called from subject observers inside
        // process_pending(), so the overlay's teardown must not run synchronously.
        retire_overlay(panel);
    }

    // Clear the panel stack and the per-open bookkeeping, but NOT the overlay
    // registrations. overlay_instances_ pairs a widget with its lifecycle for as
    // long as that widget exists; ensure_delete_hook() arms every registration so
    // scrub_deleted_widget() drops the entry when LVGL deletes the widget.
    // Clearing the map here unpairs every cached overlay, and the next push of one
    // then arrives with no lifecycle, so its on_deactivate() never runs. Whether
    // an overlay is open is answered by panel_stack_, not by this map.
    panel_stack_.clear();
    // What is left belongs to overlays already popped and still sliding out: their
    // callbacks would run when the slide-out ends, and that completion finds
    // nothing once the map is cleared. Run them now instead, so each overlay's
    // owner still tears it down.
    for (auto& [overlay, callback] : overlay_close_callbacks_) {
        defer_close_callback(std::move(callback), overlay);
    }
    overlay_close_callbacks_.clear();
    // Delete any remaining dynamic backdrops the loop above didn't reach
    // (orphaned entries not in panel_stack_).
    backdrop_.retire_all();
    spdlog::trace("[NavigationManager] Panel stack and overlay maps cleared (nav button clicked)");

    // The primary backdrop goes too: every overlay is being cleared
    backdrop_.release_primary();
    SwitchTrace::mark("overlays");

    // Show the clicked panel
    lv_obj_t* new_panel = panels_.widget(static_cast<int>(panel_id));
    if (new_panel) {
        lv_obj_set_hidden(new_panel, false);
        panel_stack_.push_back(new_panel);
        spdlog::trace("[NavigationManager] Showing panel {} (stack depth: {})", (void*)new_panel,
                      panel_stack_.size());
    }
    publish_top_overlay();

    // Opening an overlay never moved active_panel_ — push_overlay() only calls
    // on_deactivate() on the panel underneath. So a navbar tap onto the panel
    // we are already on lands here with that panel deactivated, and set_active()
    // below short-circuits on panel_id == active_panel_ without activating
    // anything. Re-activate it through the same latch go_back() uses, or the
    // panel stays visible-but-deactivated and everything on_activate() restarts
    // (CameraWidget::start_stream) never runs again.
    const bool activation_owed =
        (static_cast<PanelId>(panel_id) == active_panel_) && main_panel_deactivated_for_overlay_;

    set_active((PanelId)panel_id);

    if (activation_owed) {
        restore_activation_pending_ = true;
        activate_restored_target();
    }

    refresh_modal_backdrops_after_settle();
    SoundManager::instance().play("nav_forward");
}

// NAVIGATION MANAGER IMPLEMENTATION

void NavigationManager::init() {
    if (subjects_initialized_) {
        spdlog::warn("[NavigationManager] Subjects already initialized");
        return;
    }

    spdlog::trace("[NavigationManager] Initializing navigation reactive subjects...");

    UI_MANAGED_SUBJECT_INT(active_panel_subject_, static_cast<int>(PanelId::Home), "active_panel",
                           subjects_);

    // Overlay backdrop starts hidden
    UI_MANAGED_SUBJECT_INT(overlay_backdrop_visible_subject_, 0, "overlay_backdrop_visible",
                           subjects_);

    active_panel_observer_ = observe<int>(
        &active_panel_subject_, this,
        [](NavigationManager* mgr, int value) { mgr->handle_active_panel_change(value); },
        get_subjects_lifetime());

    subjects_initialized_ = true;

    // Self-register cleanup — ensures deinit runs before lv_deinit()
    StaticSubjectRegistry::instance().register_deinit(
        "NavigationManager", []() { NavigationManager::instance().deinit_subjects(); });

    spdlog::trace("[NavigationManager] Navigation subjects initialized successfully");
}

void NavigationManager::init_overlay_backdrop(lv_obj_t* screen) {
    // The dim-layer backdrop is created when the first overlay is pushed.
    // Nothing to pre-create.
    (void)screen;
    spdlog::trace("[NavigationManager] Overlay backdrop init (created on first push)");
}

void NavigationManager::set_app_layout(lv_obj_t* app_layout) {
    app_layout_widget_ = app_layout;
    spdlog::trace("[NavigationManager] App layout widget registered");
}

void NavigationManager::set_setup_screen(lv_obj_t* setup_screen) {
    setup_screen_ = setup_screen;
}

void NavigationManager::set_active(PanelId panel_id) {
    if (static_cast<int>(panel_id) >= kUiPanelCount) {
        spdlog::error("[NavigationManager] Invalid panel ID: {}", static_cast<int>(panel_id));
        return;
    }

    if (panel_id == active_panel_) {
        return;
    }

    SwitchTrace trace(static_cast<int>(panel_id));
#if defined(HELIX_PLATFORM_ESP32)
    NavTransitionScrim scrim_guard(nav_scrim_active_,
                                   panels_.needs_build(static_cast<int>(panel_id)));
#endif
    // A deferred panel must exist before the stack update and on_activate()
    // below: activation is what starts its data (PrintSelectPanel's file list).
    panels_.ensure_built(static_cast<int>(panel_id));
    // A home full page showing this panel's tree gives it back before it is shown.
    panels_.reclaim(static_cast<int>(panel_id));
    SwitchTrace::mark("build");

    // A panel built for an earlier layout is rebuilt while still hidden and
    // inactive, so the activation below is its only one.
    if (panels_.is_stale(static_cast<int>(panel_id))) {
        panels_.clear_stale(static_cast<int>(panel_id));
        if (PanelBase* stale = panels_.instance(static_cast<int>(panel_id))) {
            stale->rebuild();
        }
        SwitchTrace::mark("rebuild");
    }

    PanelId old_panel = active_panel_;

    // Replace only the base panel and keep any overlays above it: closing an
    // overlay must reveal the panel it was opened over, not Home.
    if (lv_obj_t* new_base = panels_.widget(static_cast<int>(panel_id))) {
        if (panel_stack_.empty()) {
            // Stack is empty - just push the new panel
            panel_stack_.push_back(new_base);
            spdlog::trace("[NavigationManager] Panel stack initialized with panel {}",
                          static_cast<int>(panel_id));
        } else if (panel_stack_.size() == 1) {
            // Only base panel in stack - replace it
            panel_stack_[0] = new_base;
            spdlog::trace("[NavigationManager] Panel stack base updated to panel {}",
                          static_cast<int>(panel_id));
        } else {
            // Overlays are present - update base panel but preserve overlays
            // This handles the case where connection changes while an overlay is open
            panel_stack_[0] = new_base;
            spdlog::trace("[NavigationManager] Panel stack base updated to panel {}, "
                          "preserving {} overlays",
                          static_cast<int>(panel_id), panel_stack_.size() - 1);
        }
    }

    // Call on_deactivate() BEFORE state update
    if (panels_.instance(static_cast<int>(old_panel))) {
        spdlog::trace("[NavigationManager] Calling on_deactivate() for panel {}",
                      static_cast<int>(old_panel));
        panels_.instance(static_cast<int>(old_panel))
            ->on_deactivate(DeactivateReason::NavigateAway);
    }
    SwitchTrace::mark("deactivate");

    // Update state
    lv_subject_set_int(&active_panel_subject_, static_cast<int>(panel_id));
    active_panel_ = panel_id;
    // The active_panel observer un-hides the panel too, but it runs queued. A
    // switch that paints before returning (the ESP32 loading pill lifts with a
    // forced refresh) would paint the old panel and repaint the new one a frame
    // later, and on_activate() would measure a hidden panel.
    panels_.show_only(static_cast<int>(panel_id));
    SwitchTrace::mark("show");
    // Publish for off-main memory_warning context (relaxed: telemetry only).
    helix::telemetry_context::active_panel_int.store(static_cast<int>(panel_id),
                                                     std::memory_order_relaxed);

    // Crash-diagnostic breadcrumb: records which panel transition was in flight
    // if we crash during on_activate/layout/first-paint.
    {
        const char* name = panels_.instance(static_cast<int>(panel_id))
                               ? panels_.instance(static_cast<int>(panel_id))->get_name()
                               : nullptr;
        crash_handler::breadcrumb::note("nav", name ? name : "", static_cast<long>(panel_id));
    }

    // Call on_activate() AFTER state update. This runs even when an overlay is
    // still covering the panel (the connection-change path), so it settles the
    // activation debt switch_to_panel_impl() would otherwise pay later.
    main_panel_deactivated_for_overlay_ = false;
    if (panels_.instance(static_cast<int>(panel_id))) {
        spdlog::trace("[NavigationManager] Calling on_activate() for panel {}",
                      static_cast<int>(panel_id));
        panels_.instance(static_cast<int>(panel_id))->on_activate();
        keep_suspended(panels_.instance(static_cast<int>(panel_id)));
    }
    SwitchTrace::mark("activate");

    if (lv_obj_t* root = get_panel_widget(panel_id)) {
        helix::ui::PageScrollAutoInject::instance().on_root_shown(root);
    }
    refresh_modal_backdrops_after_settle();
}

PanelId NavigationManager::get_active() const {
    return active_panel_;
}

std::vector<std::string> NavigationManager::overlay_stack_names() const {
    std::vector<std::string> names;
    // panel_stack_[0] is the base panel; entries above it are pushed overlays.
    for (size_t i = 1; i < panel_stack_.size(); ++i) {
        lv_obj_t* w = panel_stack_[i];
        if (!w) {
            continue;
        }
        char buf[128];
        lv_obj_get_name_resolved(w, buf, sizeof(buf));
        names.emplace_back(buf[0] != '\0' ? buf : "overlay");
    }
    return names;
}

void NavigationManager::set_panels(lv_obj_t** panels) {
    if (!panels) {
        spdlog::error("[NavigationManager] NULL panels array provided");
        return;
    }

    panels_.set_widgets(panels);
    for (int i = 0; i < kUiPanelCount; i++) {
        // The panel layer owns these trees; nothing tells nav when one dies.
        // The slot clears itself, but panel_stack_ holds the widget too and
        // needs the scrub.
        // DECLARATIVE_OK: LV_EVENT_DELETE cleanup has no declarative equivalent.
        ensure_delete_hook(panels_.widget(i));
    }

    // Hide all panels except active one
    panels_.show_only(static_cast<int>(active_panel_));

    // Initialize panel stack
    panel_stack_.clear();
    if (lv_obj_t* active_widget = panels_.widget(static_cast<int>(active_panel_))) {
        panel_stack_.push_back(active_widget);
        spdlog::trace("[NavigationManager] Panel stack initialized with active panel {}",
                      (void*)active_widget);
    }
    publish_top_overlay();

    spdlog::trace("[NavigationManager] Panel widgets registered for show/hide management");
}

void NavigationManager::register_panel_instance(PanelId id, PanelBase* panel) {
    if (static_cast<int>(id) >= kUiPanelCount) {
        spdlog::error("[NavigationManager] Invalid panel ID for registration: {}",
                      static_cast<int>(id));
        return;
    }
    if (panels_.instance(static_cast<int>(id)) != panel) {
        forget_suspended_view(panels_.instance(static_cast<int>(id)));
    }
    panels_.set_instance(static_cast<int>(id), panel);
    spdlog::trace("[NavigationManager] Registered panel instance for ID {}", static_cast<int>(id));
}

helix::PanelId NavigationManager::find_panel_id(const PanelBase* panel) const {
    return panels_.find(panel);
}

void NavigationManager::replace_panel_widget(helix::PanelId id, lv_obj_t* new_widget) {
    int idx = static_cast<int>(id);
    if (idx < 0 || idx >= kUiPanelCount)
        return;
    // An open overlay keeps the main panel beneath it in panel_stack_; go_back()
    // must reveal the successor, not the widget it displaced (#1294).
    if (lv_obj_t* displaced = panels_.replace_widget(idx, new_widget))
        std::replace(panel_stack_.begin(), panel_stack_.end(), displaced, new_widget);
    // The successor needs its own scrub hook for panel_stack_; the outgoing
    // widget's does not transfer. Same reasoning as rekey_overlay_widget().
    // DECLARATIVE_OK: LV_EVENT_DELETE cleanup has no declarative equivalent.
    ensure_delete_hook(new_widget);
    spdlog::debug("[NavigationManager] Panel widget for {} swapped to {}", panel_id_to_name(id),
                  (void*)new_widget);
}

void NavigationManager::set_deferred_panel_builder(std::function<void(int)> builder) {
    panels_.set_deferred_builder(std::move(builder));
}

lv_obj_t* NavigationManager::get_panel_widget(helix::PanelId id) const {
    return panels_.widget(static_cast<int>(id));
}

bool NavigationManager::lend_panel(helix::PanelId id, lv_obj_t* container) {
    const int idx = static_cast<int>(id);
    if (id == active_panel_ || idx < 0 || idx >= kUiPanelCount) {
        return false;
    }
    panels_.ensure_built(idx);
    if (!panels_.lend(idx, container)) {
        return false;
    }
    spdlog::debug("[NavigationManager] Panel {} lent to a page host", panel_id_to_name(id));
    return true;
}

void NavigationManager::reclaim_panel(helix::PanelId id) {
    if (panels_.reclaim(static_cast<int>(id))) {
        spdlog::debug("[NavigationManager] Panel {} reclaimed from its page host",
                      panel_id_to_name(id));
    }
}

lv_obj_t* NavigationManager::panel_lent_to(helix::PanelId id) const {
    return panels_.lent_to(static_cast<int>(id));
}

void NavigationManager::rekey_overlay_widget(lv_obj_t* old_widget, lv_obj_t* new_widget) {
    if (!old_widget || !new_widget || old_widget == new_widget)
        return;

    auto rekey_life = [&](std::unordered_map<lv_obj_t*, IPanelLifecycle*>& m) {
        auto it = m.find(old_widget);
        if (it != m.end()) {
            auto* inst = it->second;
            m.erase(it);
            m[new_widget] = inst;
        }
    };
    rekey_life(overlay_instances_);
    rekey_life(persistent_overlay_instances_);

    backdrop_.rekey(old_widget, new_widget);

    auto cb_it = overlay_close_callbacks_.find(old_widget);
    if (cb_it != overlay_close_callbacks_.end()) {
        auto cb = std::move(cb_it->second);
        overlay_close_callbacks_.erase(cb_it);
        overlay_close_callbacks_[new_widget] = std::move(cb);
    }

    if (overlay_width_unmanaged_.erase(old_widget) > 0) {
        overlay_width_unmanaged_.insert(new_widget);
    }

    auto wc_it = overlay_geometry_.find(old_widget);
    if (wc_it != overlay_geometry_.end()) {
        // The new root has its XML's geometry until told its width class, and
        // its own built padding is the base the content cap adds to.
        const OverlayGeometry geometry{wc_it->second.is_destination,
                                       helix::content_cap_base_pad(new_widget)};
        overlay_geometry_.erase(wc_it);
        overlay_geometry_[new_widget] = geometry;
        write_overlay_geometry(new_widget, geometry);
    }

    std::replace(panel_stack_.begin(), panel_stack_.end(), old_widget, new_widget);

    // Operations queued before this rebuild reach the rebuilt root.
    for (auto& push : pending_pushes_) {
        if (push.panel.get() == old_widget) {
            push.panel = new_widget;
        }
    }
    for (auto& [id, target] : queued_targets_) {
        if (target.get() == old_widget) {
            target = new_widget;
        }
    }

    // The new widget needs its own delete hook — the old widget's hook does not
    // transfer (it fires for the old object only).
    ensure_delete_hook(new_widget);

    spdlog::debug("[NavigationManager] Rekeyed overlay widget {} → {}", (void*)old_widget,
                  (void*)new_widget);
}

uint64_t NavigationManager::track_queued_target(lv_obj_t* widget) {
    const uint64_t id = ++next_queued_target_;
    queued_targets_.emplace(id, helix::ui::WeakWidget(widget));
    return id;
}

lv_obj_t* NavigationManager::take_queued_target(uint64_t id) {
    const auto it = queued_targets_.find(id);
    if (it == queued_targets_.end()) {
        return nullptr;
    }
    lv_obj_t* widget = it->second.get();
    queued_targets_.erase(it);
    return widget;
}

void NavigationManager::set_overlay_width_unmanaged(lv_obj_t* overlay) {
    if (overlay) {
        overlay_width_unmanaged_.insert(overlay);
    }
}

bool NavigationManager::apply_overlay_width(lv_obj_t* overlay, bool is_first_overlay) {
    // Deliberate custom width — not one of the two navigation classes.
    if (overlay_width_unmanaged_.count(overlay)) {
        return false;
    }

    // A promotion declared on the panel class travels with the panel, so a
    // long-dwell screen reachable from several places (AmsPanel: Home, Printer
    // Manager, AMS Overview) is full width from all of them.
    auto* lifecycle = resolve_overlay_lifecycle(overlay);
    const helix::OverlayClass requested = (lifecycle && lifecycle->is_destination())
                                              ? helix::OverlayClass::Destination
                                              : helix::OverlayClass::Inherit;

    // panel_stack_.back() is still the widget beneath this one — the caller has
    // not pushed yet. is_first_overlay guards the empty/root-only cases where
    // back() is the main panel rather than an overlay.
    bool parent_is_destination = false;
    if (!is_first_overlay && !panel_stack_.empty()) {
        auto it = overlay_geometry_.find(panel_stack_.back());
        if (it != overlay_geometry_.end()) {
            parent_is_destination = it->second.is_destination;
        }
    }

    const bool is_destination =
        helix::resolve_overlay_is_destination(requested, !is_first_overlay, parent_is_destination,
                                              helix::nav_root_is_destination(active_panel_));

    // The first push of a widget records the padding it was built with; a
    // cached widget pushed again already carries the cap's overflow in it.
    auto geometry_it =
        overlay_geometry_
            .try_emplace(overlay,
                         OverlayGeometry{is_destination, helix::content_cap_base_pad(overlay)})
            .first;
    geometry_it->second.is_destination = is_destination;

    // Re-applied on EVERY push, not just at creation: OverlayBase caches its
    // root widget across show/hide cycles, and the same cached widget can be
    // reached from a transient parent one time and a destination parent the
    // next.
    write_overlay_geometry(overlay, geometry_it->second);

    // LV_STATE_USER_1 == "this is a transient layer". overlay_panel.xml hangs a
    // leading-edge treatment off it so the panel reads as something sitting ON
    // TOP of what is behind it, rather than as a seam between two pieces of
    // chrome — the reporter's actual objection in #1178. Only the state bit is
    // set here; what it looks like stays in XML.
    if (is_destination) {
        lv_obj_remove_state(overlay, LV_STATE_USER_1);
    } else {
        lv_obj_add_state(overlay, LV_STATE_USER_1);
    }

    spdlog::trace("[NavigationManager] Overlay {} width class: {}", (void*)overlay,
                  is_destination ? "destination" : "transient");
    return is_destination;
}

void NavigationManager::write_overlay_geometry(lv_obj_t* overlay, const OverlayGeometry& geometry) {
    ui_set_overlay_geometry(overlay, geometry.is_destination);
    helix::apply_content_cap(overlay, geometry.base_pad_right,
                             helix::content_capped(resolve_overlay_lifecycle(overlay)));
}

void NavigationManager::reapply_overlay_widths() {
    for (const auto& [overlay, geometry] : overlay_geometry_) {
        // scrub_deleted_widget() erases an entry when its widget is deleted.
        write_overlay_geometry(overlay, geometry);
    }
    panels_.reapply_content_caps();
    spdlog::debug("[NavigationManager] Re-applied width to {} overlay(s)",
                  overlay_geometry_.size());
}

void NavigationManager::scrub_deleted_widget(lv_obj_t* widget) {
    if (!widget)
        return;

    // Erase from every widget-keyed bookkeeping container. Mirrors the canonical
    // list documented on rekey_overlay_widget(), but ERASES instead of rekeys.
    // Does NOT free anything — LVGL is mid-deletion and owns the memory. We only
    // drop the (now-dangling) references so the next push_overlay() can't deref
    // panel_stack_.back() after the memory is freed (bundle ZW6ATWSL).
    if (auto it = overlay_instances_.find(widget); it != overlay_instances_.end()) {
        forget_suspended_view(it->second);
    }
    overlay_instances_.erase(widget);
    persistent_overlay_instances_.erase(widget);
    // Drop the backdrop map entry only — out of scope to delete the backdrop here.
    backdrop_.scrub(widget);
    overlay_close_callbacks_.erase(widget);
    overlay_geometry_.erase(widget);
    overlay_width_unmanaged_.erase(widget);
    panel_stack_.erase(std::remove(panel_stack_.begin(), panel_stack_.end(), widget),
                       panel_stack_.end());
    publish_top_overlay();

    delete_hooked_.erase(widget);
    // A dead root's queued pushes have nothing left to show. Its own WeakWidget
    // hook may already have run, which leaves the entry reading null.
    pending_pushes_.erase(std::remove_if(pending_pushes_.begin(), pending_pushes_.end(),
                                         [widget](const PendingPush& p) {
                                             return !p.panel.get() || p.panel.get() == widget;
                                         }),
                          pending_pushes_.end());

    spdlog::trace("[NavigationManager] Scrubbed deleted widget {} from nav bookkeeping",
                  (void*)widget);
}

lv_obj_t* NavigationManager::top_overlay() const {
    if (panel_stack_.size() < 2) {
        return nullptr;
    }
    lv_obj_t* top = panel_stack_.back();
    return panels_.is_main_panel(top) ? nullptr : top;
}

const char* NavigationManager::top_overlay_fault_title() const {
    lv_obj_t* top = top_overlay();
    const IPanelLifecycle* view = top ? lifecycle_of(top) : nullptr;
    return view ? view->fault_title() : nullptr;
}

void NavigationManager::tell_views(void (IPanelLifecycle::*notice)()) {
    // A view may close itself from the call, which is queued: the stack holds still.
    if (IPanelLifecycle* panel = panels_.instance(static_cast<int>(active_panel_))) {
        (panel->*notice)();
    }
    for (lv_obj_t* entry : panel_stack_) {
        const auto it = overlay_instances_.find(entry);
        if (it != overlay_instances_.end() && it->second) {
            (it->second->*notice)();
        }
    }
}

void NavigationManager::tell_views_fault_raised() {
    tell_views(&IPanelLifecycle::on_fault_raised);
}

void NavigationManager::tell_views_dialog_opened() {
    tell_views(&IPanelLifecycle::on_dialog_opened);
}

void NavigationManager::publish_top_overlay() const {
    std::string id;
    if (panel_stack_.size() > 1 && panel_stack_.back()) {
        lv_obj_t* top = panel_stack_.back();
        id = overlay_usage_id(top, lifecycle_of(top));
    }
    // An empty stack is navigation teardown, which can run after the telemetry
    // singleton is gone; nothing shows then, so there is no screen time to move.
    if (!panel_stack_.empty()) {
        TelemetryManager::instance().notify_top_overlay_changed(id);
    }
    helix::telemetry_context::set_top_overlay(std::move(id));
    helix::ui::KeyNavigator::instance().scope_changed();
}

const IPanelLifecycle* NavigationManager::lifecycle_of(lv_obj_t* overlay) const {
    if (auto it = overlay_instances_.find(overlay); it != overlay_instances_.end()) {
        return it->second;
    }
    if (auto it = persistent_overlay_instances_.find(overlay);
        it != persistent_overlay_instances_.end()) {
        return it->second;
    }
    return nullptr;
}

std::string NavigationManager::overlay_usage_id(lv_obj_t* overlay, const IPanelLifecycle* lc) {
    if (lc && lc->telemetry_id()) {
        return lc->telemetry_id();
    }
    return helix::overlay_telemetry_id(lv_obj_get_name(overlay), lc ? lc->get_name() : nullptr);
}

void NavigationManager::overlay_delete_event_cb(lv_event_t* e) {
    if (NavigationManager::is_destroyed())
        return;
    auto* target = static_cast<lv_obj_t*>(lv_event_get_target(e));
    NavigationManager::instance().scrub_deleted_widget(target);
}

void NavigationManager::adopt_overlay_backdrop(lv_obj_t* screen) {
    backdrop_.adopt(screen, backdrop_click_event_cb);
}

void NavigationManager::set_navbar_estop_keyboard_top(int32_t top) {
    navbar_estop_.set_keyboard_top(top);
}

void NavigationManager::refresh_modal_backdrops_after_settle() {
    if (shutting_down_)
        return;
    ModalStack::instance().schedule_backdrop_refresh(kModalBackdropSettleMs);
}

void NavigationManager::ensure_delete_hook(lv_obj_t* widget) {
    if (!widget)
        return;
    if (delete_hooked_.count(widget))
        return;
    delete_hooked_.insert(widget);
    lv_obj_add_event_cb(widget, overlay_delete_event_cb, LV_EVENT_DELETE, nullptr);
}

void NavigationManager::rebuild_active_views() {
    rebuild_views(true, true);
}

void NavigationManager::rebuild_views(bool rebuild_panel, bool rebuild_top_modal) {
    if (shutting_down_) {
        spdlog::debug("[NavigationManager] rebuild_active_views: shutting down, skipping");
        return;
    }
    spdlog::info("[NavigationManager] Rebuilding active views");

    // Active main panel
    auto* p = rebuild_panel ? panels_.instance(static_cast<int>(active_panel_)) : nullptr;
    if (p) {
        const auto carry = helix::ui::ViewStateCarry::capture(get_panel_widget(active_panel_));
        if (p->rebuild()) {
            carry.restore(get_panel_widget(active_panel_));
        }
    }

    // All overlays — snapshot first because rebuild() mutates the maps via rekey.
    struct Snapshot {
        IPanelLifecycle* inst;
        lv_obj_t* root;
        bool hidden;
        helix::ui::ViewStateCarry carry;
    };
    std::vector<Snapshot> overlays;
    overlays.reserve(overlay_instances_.size() + persistent_overlay_instances_.size());
    auto snapshot = [&overlays](lv_obj_t* root, IPanelLifecycle* inst) {
        // A persistent overlay is in both maps and is rebuilt once.
        if (!inst || std::any_of(overlays.begin(), overlays.end(),
                                 [inst](const Snapshot& s) { return s.inst == inst; })) {
            return;
        }
        overlays.push_back(
            {inst, root, root && lv_obj_is_hidden(root), helix::ui::ViewStateCarry::capture(root)});
    };
    for (auto& [w, inst] : overlay_instances_) {
        snapshot(w, inst);
    }
    for (auto& [w, inst] : persistent_overlay_instances_) {
        snapshot(w, inst);
    }
    for (const Snapshot& s : overlays) {
        if (!s.inst->rebuild()) {
            continue;
        }
        lv_obj_t* root = root_of(s.inst);
        if (!root || root == s.root) {
            continue;
        }
        s.carry.restore(root);
        // An overlay left showing beneath the one above it stays showing.
        lv_obj_set_hidden(root, s.hidden);
        if (is_panel_in_stack(root)) {
            // push_overlay() makes an open root claim the taps that miss its children.
            lv_obj_set_clickable(root, true);
        }
    }
    // A rebuilt root is created on top of the screen, over the chrome (the
    // E-stop). Stack the open overlays back in navigation order, chrome above
    // them; rebuild_top() below brings the modals back above all of it.
    for (size_t i = 1; i < panel_stack_.size(); ++i) {
        helix::ui::bring_to_front(panel_stack_[i]);
    }
    if (!panel_stack_.empty()) {
        // The top layer is a new tree: page-scroll buttons and key focus move into it.
        helix::ui::PageScrollAutoInject::instance().on_root_shown(panel_stack_.back());
        helix::ui::KeyNavigator::instance().scope_changed();
    }

    // Top modal — rebuild via Modal::rebuild_top()
    if (rebuild_top_modal && ModalStack::instance().top_dialog()) {
        Modal::rebuild_top();
    }
}

lv_obj_t* NavigationManager::root_of(const IPanelLifecycle* inst) const {
    for (const auto* map : {&overlay_instances_, &persistent_overlay_instances_}) {
        for (const auto& [root, candidate] : *map) {
            if (candidate == inst) {
                return root;
            }
        }
    }
    return nullptr;
}

void NavigationManager::rebuild_for_layout_change(helix::LayoutChange change) {
    if (shutting_down_ || change == helix::LayoutChange::None) {
        return;
    }
    spdlog::debug("[NavigationManager] Layout change: {}",
                  change == helix::LayoutChange::Rotation ? "rotation" : "restyle");
    // Held until the rebuild runs: a restyle arriving after a rotation still has
    // the turned canvas under every open view.
    layout_rebuild_rotation_ = layout_rebuild_rotation_ || change == helix::LayoutChange::Rotation;
    panels_.mark_stale_except(-1);
    layout_rebuild_pending_ = true;
    try_layout_rebuild();
}

bool NavigationManager::layout_rebuild_is_safe() const {
    // A rebuild deactivates what it rebuilds, which expires the lifetime token
    // an open confirm checks, cancels a running measurement and drops edits.
    // After a rotation an open overlay is rebuilt in place rather than waited
    // for: it is the screen being looked at, laid out for the other orientation.
    const bool overlay_open = panel_stack_.size() > 1;
    if (suspended_ || (overlay_open && !layout_rebuild_rotation_) || !pending_pushes_.empty() ||
        !queued_targets_.empty() || !ModalStack::instance().stack_empty() ||
        KeyboardManager::instance().is_visible()) {
        return false;
    }
    // go_back() pops the stack before the slide-out; deleting a root mid-slide
    // cancels the animation that retires it.
    for (const auto* map : {&overlay_instances_, &persistent_overlay_instances_}) {
        for (const auto& [root, inst] : *map) {
            if (root && lv_anim_get(root, nullptr)) {
                return false;
            }
        }
    }
    // Every open view must say a rebuild is safe: deactivating one that does
    // not may cancel a calibration or send an abort. A stack entry with no
    // lifecycle (the numeric keypad) cannot say so and holds the rebuild too.
    // A closed view keeps the state its last run ended in (a result), which
    // must not hold the rebuild forever, so only open views are asked.
    for (size_t i = 1; i < panel_stack_.size(); ++i) {
        const IPanelLifecycle* open = lifecycle_of(panel_stack_[i]);
        if (!open || !open->rebuild_safe()) {
            return false;
        }
    }
    const auto* panel = panels_.instance(static_cast<int>(active_panel_));
    return !panel || panel->rebuild_safe();
}

void NavigationManager::try_layout_rebuild() {
    if (!layout_rebuild_pending_ || shutting_down_) {
        return;
    }
    if (!layout_rebuild_is_safe()) {
        layout_rebuild_retry_.schedule_once([] {
            if (!NavigationManager::is_destroyed()) {
                NavigationManager::instance().try_layout_rebuild();
            }
        });
        return;
    }
    layout_rebuild_pending_ = false;
    layout_rebuild_rotation_ = false;
    layout_rebuild_retry_.cancel();
    // No modal is open, so there is none to keep. A panel shown while the
    // rebuild waited was rebuilt by set_active().
    rebuild_views(panels_.is_stale(static_cast<int>(active_panel_)), false);
}

void NavigationManager::activate_initial_panel() {
    if (panels_.instance(static_cast<int>(active_panel_))) {
        spdlog::trace("[NavigationManager] Activating initial panel {}",
                      static_cast<int>(active_panel_));
        panels_.instance(static_cast<int>(active_panel_))->on_activate();
    }

    if (lv_obj_t* root = get_panel_widget(active_panel_)) {
        helix::ui::PageScrollAutoInject::instance().on_root_shown(root);
    }
}

IPanelLifecycle* NavigationManager::visible_lifecycle() {
    if (panel_stack_.size() > 1) {
        auto it = overlay_instances_.find(panel_stack_.back());
        return it != overlay_instances_.end() ? it->second : nullptr;
    }
    return panels_.instance(static_cast<int>(active_panel_));
}

void NavigationManager::keep_suspended(IPanelLifecycle* view) {
    // An on_activate() that navigated on has already put its successor here.
    if (!suspended_ || !view || view != visible_lifecycle()) {
        return;
    }
    spdlog::debug("[NavigationManager] {} came on screen while suspended; suspending it",
                  view->get_name());
    view->on_deactivate(suspend_reason_);
    suspended_view_ = view;
}

void NavigationManager::forget_suspended_view(const IPanelLifecycle* view) {
    if (view && view == suspended_view_) {
        suspended_view_ = nullptr;
    }
}

void NavigationManager::suspend_active(DeactivateReason reason) {
    if (suspended_) {
        return;
    }
    suspended_ = true;
    suspend_reason_ = reason;

    // Deactivate whatever is currently visible — topmost overlay or main panel
    suspended_view_ = visible_lifecycle();
    if (suspended_view_) {
        spdlog::debug("[NavigationManager] Suspending {}", suspended_view_->get_name());
        suspended_view_->on_deactivate(reason);
    }
}

void NavigationManager::resume_active() {
    if (!suspended_) {
        return;
    }
    suspended_ = false;
    IPanelLifecycle* view = std::exchange(suspended_view_, nullptr);

    // Wake only the view the suspend put to sleep. Anything else on screen was
    // brought there by a navigation that already activated it; activating it
    // again would double-start whatever its on_activate() starts (#2062).
    if (view && view == visible_lifecycle()) {
        spdlog::debug("[NavigationManager] Resuming {}", view->get_name());
        view->on_activate();
    }
}

void NavigationManager::register_overlay_instance(lv_obj_t* widget, IPanelLifecycle* overlay,
                                                  bool persistent) {
    if (!widget) {
        spdlog::error("[NavigationManager] Cannot register overlay with NULL widget");
        return;
    }
    ensure_delete_hook(widget);
    overlay_instances_[widget] = overlay;
    if (persistent) {
        persistent_overlay_instances_[widget] = overlay;
    }
    if (overlay) {
        spdlog::trace("[NavigationManager] Registered overlay instance {} for widget {}"
                      " (persistent={})",
                      overlay->get_name(), (void*)widget, persistent);
    } else {
        spdlog::trace("[NavigationManager] Registered overlay widget {} (no lifecycle)",
                      (void*)widget);
    }
}

void NavigationManager::unregister_overlay_instance(lv_obj_t* widget) {
    auto it = overlay_instances_.find(widget);
    if (it != overlay_instances_.end()) {
        spdlog::trace("[NavigationManager] Unregistered overlay instance for widget {}",
                      (void*)widget);
        forget_suspended_view(it->second);
        overlay_instances_.erase(it);
    }
    persistent_overlay_instances_.erase(widget);
}

IPanelLifecycle* NavigationManager::resolve_overlay_lifecycle(lv_obj_t* overlay_panel) {
    auto it = overlay_instances_.find(overlay_panel);
    if (it == overlay_instances_.end()) {
        // Check persistent map — overlay may have survived a panel switch
        auto pit = persistent_overlay_instances_.find(overlay_panel);
        if (pit != persistent_overlay_instances_.end()) {
            overlay_instances_[overlay_panel] = pit->second;
            spdlog::trace("[NavigationManager] Restored persistent overlay {} registration",
                          (void*)overlay_panel);
            return pit->second;
        }
        return nullptr;
    }
    return it->second;
}

IPanelLifecycle* NavigationManager::lifecycle_at(size_t index) {
    if (index == 0) {
        return panels_.instance(static_cast<int>(active_panel_));
    }
    auto it = overlay_instances_.find(panel_stack_[index]);
    return it != overlay_instances_.end() ? it->second : nullptr;
}

bool NavigationManager::held_under_unasked(size_t index) {
    if (index + 1 >= panel_stack_.size()) {
        return false;
    }
    for (size_t above = index + 1; above < panel_stack_.size(); ++above) {
        const IPanelLifecycle* cover = lifecycle_at(above);
        if (!cover || !cover->keeps_covered_view_running()) {
            return false;
        }
    }
    return true;
}

void NavigationManager::deactivate_covered(bool unasked) {
    const auto reason = unasked ? DeactivateReason::Suspended : DeactivateReason::NavigateAway;
    size_t index = panel_stack_.empty() ? 0 : panel_stack_.size() - 1;
    while (true) {
        IPanelLifecycle* view = lifecycle_at(index);
        // A view opened over an unasked cover leaves what the cover held, too.
        const bool holds_next = !unasked && index > 0 && view && view->keeps_covered_view_running();
        if (view) {
            spdlog::trace("[NavigationManager] Deactivating covered {} ({})", view->get_name(),
                          deactivate_reason_name(reason));
            view->on_deactivate(reason);
        }
        if (!holds_next) {
            return;
        }
        --index;
    }
}

void NavigationManager::push_overlay(lv_obj_t* overlay_panel, bool hide_previous) {
    if (!overlay_panel) {
        spdlog::error("[NavigationManager] Cannot push NULL overlay panel");
        return;
    }

    const uint64_t serial = ++next_push_serial_;
    pending_pushes_.push_back({helix::ui::WeakWidget(overlay_panel), serial});
    // Its delete hook is what cancels the push if the root dies first.
    ensure_delete_hook(overlay_panel);
    // Always queue - this is the safest pattern for overlay operations
    // which can be triggered from various contexts (events, observers, etc.)
    helix::ui::queue_update("NavigationManager::push_overlay", [serial, hide_previous]() {
        auto& pending = NavigationManager::instance().pending_pushes_;
        auto entry = std::find_if(pending.begin(), pending.end(),
                                  [serial](const PendingPush& p) { return p.serial == serial; });
        if (entry == pending.end()) {
            spdlog::debug("[NavigationManager] push_overlay: push was cancelled");
            return;
        }
        // Read when the push runs: a rebuild between the queueing and now
        // rewrites the entry, and a teardown nulls it (a print that fails Klipper
        // config validation tears its status overlay down before this drains).
        lv_obj_t* overlay_panel = entry->panel.get();
        pending.erase(entry);
        if (!overlay_panel) {
            spdlog::warn("[NavigationManager] push_overlay: target destroyed before deferred "
                         "push ran; skipping");
            return;
        }
        helix::nav::overlay_open_pushed(overlay_panel);

        auto& mgr = NavigationManager::instance();

        // Check for duplicate push
        if (std::find(mgr.panel_stack_.begin(), mgr.panel_stack_.end(), overlay_panel) !=
            mgr.panel_stack_.end()) {
            spdlog::warn("[NavigationManager] Overlay {} already in stack, ignoring duplicate push",
                         (void*)overlay_panel);
            return;
        }

        // <= 1 (not == 1) so an empty stack also counts as "first": the else
        // branch below derefs panel_stack_.back(), which is UB on an empty
        // vector. Production never pushes onto a truly empty stack (slot 0
        // always holds the active main panel), but a defensive guard here keeps
        // the empty case correct instead of undefined.
        bool is_first_overlay = (mgr.panel_stack_.size() <= 1);

        // Track overlay opens for telemetry panel_usage event.
        // Breadcrumb distinguishes three cases so crash analysis can tell
        // an intentional callback-based overlay from a missing-registration bug:
        //   - lifecycle present  -> use IPanelLifecycle::get_name()
        //   - registered w/ null -> "anon" (function-based, e.g. keypad,
        //                          notification, theme_explorer, factory_reset)
        //   - not registered     -> "unreg" (caller forgot register_overlay_instance)
        auto inst_it = mgr.overlay_instances_.find(overlay_panel);
        bool registered = inst_it != mgr.overlay_instances_.end() ||
                          mgr.persistent_overlay_instances_.count(overlay_panel) > 0;
        auto* lc = mgr.resolve_overlay_lifecycle(overlay_panel);
        std::string overlay_name = lc ? lc->get_name() : (registered ? "anon" : "unreg");
        if (!registered) {
            spdlog::warn("[NavigationManager] push_overlay({}): no register_overlay_instance "
                         "call before push — overlay invisible to lifecycle machinery",
                         (void*)overlay_panel);
#ifndef HELIX_RELEASE_BUILD
            // Strict mode (CI / test fixtures): abort so any new unregistered
            // push fails the build. Print loudly to stderr so the reason is
            // visible even at warn log level. Compiled out in release builds —
            // users only ever get the warning above + the "unreg" telemetry
            // breadcrumb below. Intentional lifecycle-less overlays register
            // with a null lifecycle and so never reach this branch.
            if (overlay_registration_strict()) {
                std::fprintf(stderr,
                             "\n[NavigationManager] STRICT MODE: push_overlay(%p) with no "
                             "register_overlay_instance() before push. Call "
                             "register_overlay_instance(widget, lifecycle) — or "
                             "register_overlay_instance(widget, nullptr) for an intentional "
                             "lifecycle-less overlay. See include/ui_nav_manager.h.\n",
                             (void*)overlay_panel);
                std::abort();
            }
#endif
        }
        std::string telemetry_id = overlay_usage_id(overlay_panel, lc);
        if (telemetry_id == "unnamed") {
            spdlog::warn("[NavigationManager] push_overlay({}): root has no name and no "
                         "lifecycle; panel_usage will record it as 'unnamed'. Name the XML root "
                         "or build it with create_xml_hidden().",
                         (void*)overlay_panel);
        }
        TelemetryManager::instance().notify_overlay_opened(telemetry_id);
        crash_handler::breadcrumb::note("overlay+", overlay_name.c_str());

        // Lifecycle: Deactivate what's currently visible before showing new overlay
        if (is_first_overlay) {
            mgr.main_panel_deactivated_for_overlay_ = true;
        }
        mgr.deactivate_covered(lc && lc->keeps_covered_view_running());

        lv_obj_t* screen = lv_obj_get_screen(overlay_panel);
        if (screen && is_first_overlay) {
            mgr.adopt_overlay_backdrop(screen);
        }

        // Resolve and apply the width class before the overlay becomes visible,
        // while panel_stack_.back() is still the widget beneath it. #1178
        const bool is_destination = mgr.apply_overlay_width(overlay_panel, is_first_overlay);

        // Optionally hide current top panel. The backdrop is a translucent dim
        // layer, so beside a transient overlay the base panel stays drawn
        // through it; a destination overlay covers it, and drawing it there
        // would cost frames for nothing.
        const bool base_shows_through = is_first_overlay && !is_destination;
        if (hide_previous && !mgr.panel_stack_.empty() && !base_shows_through) {
            lv_obj_t* current_top = mgr.panel_stack_.back();
            lv_obj_set_hidden(current_top, true);
        }

        // An overlay on the screen's own ground shows the same paper as the screen.
        helix::theme_paper_attach_if_ground(overlay_panel);

        // Show overlay
        lv_obj_set_hidden(overlay_panel, false);
        helix::ui::bring_to_front(overlay_panel);
        // Modals stay above any overlay, including one pushed while they show.
        ModalStack::instance().raise_visible_to_foreground();
        // Claim taps landing anywhere within the panel bounds. Overlays are
        // narrower than the screen and sit in front of a full-screen, clickable
        // dismiss-backdrop. Without this, a touch that misses an interactive
        // child (a gap between buttons, padding) falls through to the backdrop
        // and dismisses the whole overlay (#1066).
        lv_obj_set_clickable(overlay_panel, true);
        mgr.ensure_delete_hook(overlay_panel);
        mgr.panel_stack_.push_back(overlay_panel);
        mgr.publish_top_overlay();
        mgr.overlay_animate_slide_in(overlay_panel);

        // Lifecycle: Activate new overlay
        auto* lifecycle = mgr.resolve_overlay_lifecycle(overlay_panel);
        if (!lifecycle) {
            // Only warn if truly unregistered — overlays registered with nullptr
            // lifecycle (e.g. keypad) are intentionally function-based.
            bool registered = mgr.overlay_instances_.count(overlay_panel) ||
                              mgr.persistent_overlay_instances_.count(overlay_panel);
            if (!registered) {
                spdlog::warn("[NavigationManager] Overlay {} pushed without lifecycle registration",
                             (void*)overlay_panel);
            }
        } else {
            spdlog::trace("[NavigationManager] Activating overlay {}", lifecycle->get_name());
            lifecycle->on_activate();
            mgr.keep_suspended(lifecycle);
        }

        helix::ui::PageScrollAutoInject::instance().on_root_shown(overlay_panel);
        mgr.refresh_modal_backdrops_after_settle();

        SoundManager::instance().play("nav_forward");
        spdlog::trace("[NavigationManager] Pushed overlay {} (stack: {})", (void*)overlay_panel,
                      mgr.panel_stack_.size());
    });
}

void NavigationManager::register_overlay_close_callback(lv_obj_t* overlay_panel,
                                                        OverlayCloseCallback callback) {
    if (!overlay_panel || !callback) {
        return;
    }
    overlay_close_callbacks_[overlay_panel] = std::move(callback);
    spdlog::trace("[NavigationManager] Registered close callback for overlay {}",
                  (void*)overlay_panel);
}

void NavigationManager::unregister_overlay_close_callback(lv_obj_t* overlay_panel) {
    auto it = overlay_close_callbacks_.find(overlay_panel);
    if (it != overlay_close_callbacks_.end()) {
        overlay_close_callbacks_.erase(it);
        spdlog::trace("[NavigationManager] Unregistered close callback for overlay {}",
                      (void*)overlay_panel);
    }
}

void NavigationManager::mark_user_back() {
    user_back_target_ = panel_stack_.empty() ? nullptr : panel_stack_.back();
    // A back callback asks for its pop within this same click; one that
    // declines leaves nothing for a later close to claim.
    helix::ui::queue_update("NavigationManager::user_back_expires",
                            []() { NavigationManager::instance().user_back_target_.reset(); });
}

lv_obj_t* NavigationManager::take_user_back() {
    lv_obj_t* target = user_back_target_.get();
    user_back_target_.reset();
    return target;
}

bool NavigationManager::go_back() {
    // In queue order the newest pending push lands first and this pops it, so
    // that pair cancels out. A duplicate push of a stacked overlay is a no-op
    // when it lands, so the pop still has to run.
    lv_obj_t* user_target = take_user_back();
    if (!pending_pushes_.empty()) {
        lv_obj_t* newest = pending_pushes_.back().panel;
        if (!is_panel_in_stack(newest)) {
            cancel_pending_push(newest);
            return true;
        }
    }
    helix::ui::queue_update("NavigationManager::go_back",
                            [user_target = helix::ui::WeakWidget(user_target)]() {
                                NavigationManager::instance().go_back_now(user_target.get());
                            });
    return true;
}

void NavigationManager::build_under_loading_pill(const std::function<void()>& build) {
    if (helix::ui::full_style_effects_active() || nav_scrim_active_) {
        build();
        return;
    }
    lv_obj_t* pill = make_loading_scrim();
    lv_refr_now(lv_display_get_default());
    build();
    helix::ui::queue_update(
        "NavigationManager::build_under_loading_pill",
        [pill = helix::ui::WeakWidget(pill)]() mutable { helix::ui::safe_delete_deferred(pill); });
}

void NavigationManager::close_overlay(lv_obj_t* overlay_panel) {
    if (!overlay_panel) {
        spdlog::debug("[NavigationManager] close_overlay: no overlay to close");
        return;
    }
    cancel_pending_push(overlay_panel);
    const bool by_user = take_user_back() == overlay_panel;
    const uint64_t target = track_queued_target(overlay_panel);
    helix::ui::queue_update("NavigationManager::close_overlay", [target, by_user]() {
        // Decided here, in queue order: pushes queued ahead of this operation
        // have landed by now, so "on top" means what the user actually sees,
        // not what was on top when the caller asked.
        lv_obj_t* root = NavigationManager::instance().take_queued_target(target);
        if (!root) {
            return; // deleted before this operation ran
        }
        auto& mgr = NavigationManager::instance();
        auto it = std::find(mgr.panel_stack_.begin(), mgr.panel_stack_.end(), root);
        if (it == mgr.panel_stack_.end()) {
            return; // already left the stack some other way
        }
        if (mgr.panels_.is_main_panel(root)) {
            return; // a main panel is not an overlay to close
        }
        if (it == mgr.panel_stack_.end() - 1) {
            mgr.go_back_now(by_user ? root : nullptr); // on top: normal pop with restore path
            return;
        }
        // Buried: drop it from the stack and retire it without disturbing the
        // overlay that covers it (it is already hidden). One held under an
        // unasked cover has not been told it is left yet.
        const auto index = static_cast<size_t>(it - mgr.panel_stack_.begin());
        if (mgr.held_under_unasked(index)) {
            if (IPanelLifecycle* view = mgr.lifecycle_at(index)) {
                view->on_deactivate(DeactivateReason::NavigateAway);
            }
        }
        mgr.panel_stack_.erase(it);
        mgr.publish_top_overlay();
        mgr.retire_overlay(root);
    });
}

bool NavigationManager::hold_user_navigation(int panel_id) {
    // From the top down, to the first view that holds: a color page or a fault over a
    // half-filled form leaves the question to the form below it.
    for (size_t index = panel_stack_.size(); index-- > 0;) {
        if (panels_.is_main_panel(panel_stack_[index])) {
            return false;
        }
        IPanelLifecycle* view = lifecycle_at(index);
        if (view && view->hold_user_navigation(panel_id)) {
            return true;
        }
    }
    return false;
}

void NavigationManager::go_back_now(lv_obj_t* user_target) {
    auto& mgr = NavigationManager::instance();
    // A view holding edits asks before the user's Back takes them.
    if (user_target != nullptr && !mgr.panel_stack_.empty() &&
        mgr.panel_stack_.back() == user_target) {
        auto held = mgr.overlay_instances_.find(user_target);
        if (held != mgr.overlay_instances_.end() && held->second &&
            held->second->hold_user_back()) {
            return;
        }
    }
    {
        spdlog::trace("[NavigationManager] go_back executing, stack depth: {}",
                      mgr.panel_stack_.size());
        crash_handler::breadcrumb::note("nav", "go_back",
                                        static_cast<long>(mgr.panel_stack_.size()));

        // L081 Mech D defense: cancel in-flight pointer input before teardown.
        // Stale clicks queued in indev would otherwise dispatch to widgets the
        // overlay-pop is about to destroy.
        lv_indev_reset(nullptr, nullptr);
        crash_handler::breadcrumb::note("indev_rst", "go_back", 0);
        spdlog::debug("[NavigationManager] indev_rst:go_back");

        // Dismiss keyboard before navigation to restore screen position
        if (KeyboardManager::instance().is_visible()) {
            KeyboardManager::instance().hide();
        }

        lv_obj_t* current_top = mgr.panel_stack_.empty() ? nullptr : mgr.panel_stack_.back();

        // Check if current top is an overlay
        const bool is_overlay = current_top && !mgr.panels_.is_main_panel(current_top);

        // Only the pop the user's back press asked for, of the overlay it was on.
        const bool by_user = current_top && user_target == current_top;
        if (is_overlay) {
            TelemetryManager::instance().notify_overlay_closed(
                overlay_usage_id(current_top, mgr.lifecycle_of(current_top)), by_user);
        }

        // Lifecycle: Deactivate the closing overlay before animation
        if (is_overlay && current_top) {
            // Remove overlay from focus group BEFORE closing to prevent LVGL from
            // auto-focusing the next element (which triggers scroll-on-focus)
            lv_group_t* group = lv_group_get_default();
            if (group) {
                lv_group_remove_obj(current_top);
            }

            auto it = mgr.overlay_instances_.find(current_top);
            if (it != mgr.overlay_instances_.end() && it->second) {
                spdlog::trace("[NavigationManager] Deactivating closing overlay {}",
                              it->second->get_name());
                it->second->on_deactivate(DeactivateReason::NavigateAway);
            }

            // Arm the exactly-once activation latch for this close. Consumed
            // below (after the restored panel is un-hidden) regardless of which
            // animation path ran, so the panel is activated exactly once —
            // on_activate() handlers are not all idempotent (PrintSelectPanel's
            // Print-Last counter, FirstRunTour::maybe_start).
            mgr.restore_activation_pending_ = true;
        }

        // Pop stack and clean up backdrop BEFORE animation — the no-animation path
        // and the animation completion callback both expect the stack to already
        // reflect the post-pop state when activating the previous panel/overlay.
        if (!mgr.panel_stack_.empty()) {
            lv_obj_t* popped = mgr.panel_stack_.back();
            mgr.panel_stack_.pop_back();
            mgr.backdrop_.retire(popped);
        }
        mgr.publish_top_overlay();
        mgr.refresh_modal_backdrops_after_settle();

        // Determine the previous panel (what will be visible after pop)
        lv_obj_t* previous_panel = mgr.panel_stack_.empty() ? nullptr : mgr.panel_stack_.back();

        // Animate out if overlay
        if (is_overlay && current_top) {
            mgr.overlay_animate_slide_out(current_top);
            SoundManager::instance().play("nav_back");
        }

        // Hide stale overlays (but skip current_top, previous panel, and system widgets)
        lv_obj_t* screen = lv_screen_active();
        if (screen) {
            for (uint32_t i = 0; i < lv_obj_get_child_count(screen); i++) {
                lv_obj_t* child = lv_obj_get_child(screen, static_cast<int32_t>(i));
                if (child == mgr.app_layout_widget_ || child == mgr.setup_screen_.get() ||
                    child == mgr.backdrop_.primary() || child == current_top ||
                    child == previous_panel || helix::ui::is_screen_chrome(child) ||
                    ModalStack::instance().backdrop_for_backdrop(child)) {
                    continue;
                }
                if (!mgr.panels_.is_main_panel(child) && !lv_obj_is_hidden(child)) {
                    lv_obj_set_hidden(child, true);
                    reset_overlay_transform(child);
                }
            }
        }

        // Destroy backdrop if no more overlays
        if (mgr.panel_stack_.size() <= 1) {
            mgr.backdrop_.release_primary();
        }

        // Fallback to home if empty
        if (mgr.panel_stack_.empty()) {
            spdlog::trace("[NavigationManager] go_back stack empty, falling back to HOME");
            mgr.panels_.show_only(-1);
            if (lv_obj_t* home = mgr.panels_.widget(static_cast<int>(PanelId::Home))) {
                lv_obj_set_hidden(home, false);
                mgr.panel_stack_.push_back(home);
                mgr.active_panel_ = PanelId::Home;
                lv_subject_set_int(&mgr.active_panel_subject_, static_cast<int>(PanelId::Home));
            }
            mgr.activate_restored_target();
            return;
        }

        // Show previous panel
        lv_obj_t* prev = mgr.panel_stack_.back();
        const int prev_idx = mgr.panels_.index_of(prev);
        if (prev_idx >= 0) {
            mgr.panels_.show_only(prev_idx);
            mgr.active_panel_ = static_cast<PanelId>(prev_idx);
            lv_subject_set_int(&mgr.active_panel_subject_, prev_idx);
        }
        lv_obj_set_hidden(prev, false);

        // Lifecycle: re-activate what the close restored — the main panel or the
        // overlay beneath. Runs LAST, after the un-hide above, so an
        // on_activate() that navigates away (set_active) cannot be undone by it,
        // and runs unconditionally so live resources restart even when the
        // close animation's completion callback never fires: deleting the
        // overlay widget cancels its animation (#1245). The latch makes it
        // exactly once per close.
        mgr.activate_restored_target();
    }
}

bool NavigationManager::is_push_pending(lv_obj_t* panel) const {
    return std::any_of(pending_pushes_.begin(), pending_pushes_.end(),
                       [panel](const PendingPush& p) { return p.panel.get() == panel; });
}

void NavigationManager::cancel_pending_push(lv_obj_t* panel) {
    const auto before = pending_pushes_.size();
    pending_pushes_.erase(
        std::remove_if(pending_pushes_.begin(), pending_pushes_.end(),
                       [panel](const PendingPush& p) { return p.panel.get() == panel; }),
        pending_pushes_.end());
    if (pending_pushes_.size() == before) {
        return;
    }
    spdlog::debug("[NavigationManager] Cancelled pending push of overlay {}", (void*)panel);
    // The caller sees an overlay that opened and closed: owners prime state in
    // show() and release it in on_deactivate() and the close callback, so both
    // run, in queue order like any close. A stacked overlay's pending push was
    // a duplicate, and its own close delivers both.
    const uint64_t target = track_queued_target(panel);
    helix::ui::queue_update("NavigationManager::cancel_pending_push", [target]() {
        auto& mgr = NavigationManager::instance();
        lv_obj_t* root = mgr.take_queued_target(target);
        if (!root || mgr.is_panel_in_stack(root)) {
            return;
        }
        if (auto* lifecycle = mgr.resolve_overlay_lifecycle(root)) {
            lifecycle->on_deactivate(DeactivateReason::NavigateAway);
        }
        mgr.retire_overlay(root);
    });
}

bool NavigationManager::is_panel_in_stack(lv_obj_t* panel) const {
    if (!panel) {
        return false;
    }
    return std::find(panel_stack_.begin(), panel_stack_.end(), panel) != panel_stack_.end();
}

bool NavigationManager::is_panel_on_top(lv_obj_t* panel) const {
    if (!panel || panel_stack_.empty()) {
        return false;
    }
    return panel_stack_.back() == panel;
}

bool NavigationManager::has_open_overlays() const {
    // Only check the panel stack — it tracks what's actually open/visible.
    // overlay_instances_ is a registration map (persistent overlays survive
    // panel switches) and must NOT be used here, or persistent registrations
    // cause this to return true even when nothing is visibly open.
    return panel_stack_.size() > 1;
}

void NavigationManager::shutdown() {
    spdlog::trace("[NavigationManager] Shutting down...");
    shutting_down_ = true;
    layout_rebuild_pending_ = false;
    layout_rebuild_retry_.cancel();

    printer_badge_.shutdown();

    // Deactivate any overlays in the stack
    for (lv_obj_t* overlay_widget : panel_stack_) {
        auto it = overlay_instances_.find(overlay_widget);
        if (it != overlay_instances_.end() && it->second) {
            spdlog::trace("[NavigationManager] Deactivating overlay: {}", it->second->get_name());
            it->second->on_deactivate(DeactivateReason::Shutdown);
        }
    }

    // Clear overlay registry
    // Note: The actual panel objects are destroyed via StaticPanelRegistry,
    // we just clear our tracking references here
    overlay_instances_.clear();
    persistent_overlay_instances_.clear();
    suspended_view_ = nullptr;

    panels_.clear_instances();

    // Clear panel stack
    panel_stack_.clear();
    publish_top_overlay();
    pending_pushes_.clear();
    overlay_geometry_.clear();
    overlay_width_unmanaged_.clear();

    spdlog::trace("[NavigationManager] Shutdown complete");
}

void NavigationManager::set_backdrop_visible(bool visible) {
    if (!subjects_initialized_) {
        spdlog::warn(
            "[NavigationManager] Subjects not initialized, cannot set backdrop visibility");
        return;
    }

    lv_subject_set_int(&overlay_backdrop_visible_subject_, visible ? 1 : 0);
    spdlog::trace("[NavigationManager] Overlay backdrop visibility set to: {}", visible);
}

void NavigationManager::set_printer_callbacks(PrinterSwitchCallback switch_cb,
                                              AddPrinterCallback add_cb) {
    printer_badge_.set_callbacks(std::move(switch_cb), std::move(add_cb));
}

void NavigationManager::trigger_printer_switch(const std::string& printer_id) {
    printer_badge_.trigger_switch(printer_id);
}

void NavigationManager::trigger_add_printer() {
    printer_badge_.trigger_add();
}

void NavigationManager::deinit_subjects() {
    layout_rebuild_pending_ = false;
    layout_rebuild_retry_.cancel();
    if (!subjects_initialized_) {
        return;
    }

    // Reset observer guards BEFORE deiniting subjects - they hold references
    // to subjects that will become invalid. Also handles observers attached
    // to external subjects (PrinterState) that may be reset separately.
    active_panel_observer_.reset();
    connection_state_observer_.reset();
    klippy_state_observer_.reset();
    estop_slot_observer_.reset();
    drying_slot_observer_.reset();

    subjects_.deinit_all();

    // Reset widget pointers - they become invalid when LVGL is reinitialized
    panels_.reset();
    overlay_instances_.clear();
    persistent_overlay_instances_.clear();
    overlay_close_callbacks_.clear();
    overlay_geometry_.clear();
    overlay_width_unmanaged_.clear();
    delete_hooked_.clear();
    queued_targets_.clear();
    panel_stack_.clear();
    publish_top_overlay();
    pending_pushes_.clear();
    app_layout_widget_ = nullptr;
    backdrop_.reset();
    navbar_widget_ = nullptr;
    // The navbar buttons live on the screen, not in the app layout a printer
    // switch rebuilds, so they go explicitly or the rebuild leaves orphans.
    navbar_estop_.destroy();
    navbar_drying_.destroy();
    active_panel_ = PanelId::Home;
    previous_connection_state_ = -1;
    previous_klippy_state_ = -1;
    disconnect_expected_ = false;
    restore_activation_pending_ = false;
    main_panel_deactivated_for_overlay_ = false;

    // Allow re-initialization after soft restart (shutdown() sets this to true)
    shutting_down_ = false;

    subjects_initialized_ = false;
    spdlog::trace("[NavigationManager] Subjects deinitialized");
}

// helix::nav FORWARDS

namespace helix::nav {

void push_overlay(lv_obj_t* overlay, bool hide_previous) {
    NavigationManager::instance().push_overlay(overlay, hide_previous);
}

bool go_back() {
    return NavigationManager::instance().go_back();
}

bool go_back_then(const char* tag, std::function<void()> answer) {
    const bool popped = go_back();
    helix::ui::queue_update(tag, std::move(answer)); // QUEUE_TAG_OK: the caller's literal tag
    return popped;
}

bool go_back_by_user() {
    NavigationManager::instance().mark_user_back();
    return NavigationManager::instance().go_back();
}

void trigger_printer_switch(const std::string& printer_id) {
    NavigationManager::instance().trigger_printer_switch(printer_id);
}

void register_user_back_callback() {
    lv_xml_register_event_cb(nullptr, "on_header_back_user_input",
                             [](lv_event_t*) { NavigationManager::instance().mark_user_back(); });
}

void register_navbar_callback() {
    NavigationManager::register_navbar_callback();
}

void close_overlay(lv_obj_t* overlay) {
    NavigationManager::instance().close_overlay(overlay);
}

void register_overlay(lv_obj_t* widget, IPanelLifecycle* overlay, bool persistent) {
    NavigationManager::instance().register_overlay_instance(widget, overlay, persistent);
}

void unregister_overlay(lv_obj_t* widget) {
    if (!NavigationManager::is_destroyed()) {
        NavigationManager::instance().unregister_overlay_instance(widget);
    }
}

void on_close(lv_obj_t* overlay, OverlayCloseCallback callback) {
    NavigationManager::instance().register_overlay_close_callback(overlay, std::move(callback));
}

void clear_on_close(lv_obj_t* overlay) {
    if (!NavigationManager::is_destroyed()) {
        NavigationManager::instance().unregister_overlay_close_callback(overlay);
    }
}

void set_overlay_width_unmanaged(lv_obj_t* overlay) {
    NavigationManager::instance().set_overlay_width_unmanaged(overlay);
}

bool request_panel(PanelId panel_id) {
    return NavigationManager::instance().request_panel(panel_id,
                                                       NavigationManager::SwitchDispatch::Queued) ==
           NavigationManager::PanelRequest::Switched;
}

void set_active(PanelId panel_id) {
    NavigationManager::instance().set_active(panel_id);
}

void set_setup_screen(lv_obj_t* setup_screen) {
    NavigationManager::instance().set_setup_screen(setup_screen);
}

void shutdown() {
    NavigationManager::instance().shutdown();
}

lv_obj_t* top_overlay() {
    return NavigationManager::is_destroyed() ? nullptr
                                             : NavigationManager::instance().top_overlay();
}

const char* top_overlay_fault_title() {
    return NavigationManager::is_destroyed()
               ? nullptr
               : NavigationManager::instance().top_overlay_fault_title();
}

void tell_views_fault_raised() {
    if (!NavigationManager::is_destroyed()) {
        NavigationManager::instance().tell_views_fault_raised();
    }
}

void tell_views_dialog_opened() {
    if (!NavigationManager::is_destroyed()) {
        NavigationManager::instance().tell_views_dialog_opened();
    }
}

lv_obj_t* app_layout() {
    return NavigationManager::is_destroyed() ? nullptr : NavigationManager::instance().app_layout();
}

bool is_backdrop(lv_obj_t* obj) {
    if (obj == nullptr) {
        return false;
    }
    if (!NavigationManager::is_destroyed() &&
        NavigationManager::instance().is_overlay_backdrop(obj)) {
        return true;
    }
    return ModalStack::instance().backdrop_for_backdrop(obj);
}

bool is_on_top(lv_obj_t* panel) {
    return NavigationManager::instance().is_panel_on_top(panel);
}

void request_heap_trim() {
    NavigationManager::instance().request_heap_trim();
}

bool is_sweeping() {
    return NavigationManager::instance().is_sweeping();
}

bool is_in_stack(lv_obj_t* panel) {
    return NavigationManager::instance().is_panel_in_stack(panel);
}

void build_under_loading_pill(const std::function<void()>& build) {
    NavigationManager::instance().build_under_loading_pill(build);
}

bool is_push_pending(lv_obj_t* panel) {
    return NavigationManager::instance().is_push_pending(panel);
}

bool is_open(lv_obj_t* panel) {
    return panel && (is_in_stack(panel) || is_push_pending(panel));
}

bool is_showing(lv_obj_t* panel) {
    return is_open(panel) || (panel && !lv_obj_is_hidden(panel));
}

lv_subject_t* active_panel_subject() {
    return NavigationManager::instance().get_active_panel_subject();
}

std::shared_ptr<bool> subjects_lifetime() {
    return NavigationManager::instance().get_subjects_lifetime();
}

bool main_panel_covered() {
    return NavigationManager::instance().main_panel_deactivated_for_overlay();
}

bool has_open_overlays() {
    return NavigationManager::instance().has_open_overlays();
}

int side_navbar_width() {
    lv_obj_t* nav = NavigationManager::instance().navbar();
    // A bottom navbar (portrait) takes height, not width.
    if (!nav || !lv_obj_is_visible(nav) || lv_obj_get_height(nav) <= lv_obj_get_width(nav)) {
        return 0;
    }
    return lv_obj_get_width(nav);
}

} // namespace helix::nav
