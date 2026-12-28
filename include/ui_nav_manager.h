// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_nav.h"
#include "ui_nav_backdrop.h"
#include "ui_nav_panel_registry.h"
#include "ui_nav_printer_badge.h"
#include "ui_navbar_button.h"
#include "ui_widget_ref.h"

#include "core/coalesced_timer.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "lvgl/lvgl.h"
#include "memory_utils.h"
#include "panel_lifecycle.h"
#include "subject_managed_panel.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Forward declarations for lifecycle dispatch
class PanelBase;
class OverlayBase;

namespace helix {
enum class LayoutChange : uint8_t; // layout_manager.h
} // namespace helix

/**
 * @brief Singleton manager for navigation and panel management
 *
 * Manages the navigation system including:
 * - Panel switching via navbar buttons
 * - Overlay panel stack with slide animations
 * - Backdrop visibility for modal dimming
 * - Connection gating (redirect to home when disconnected)
 *
 * Uses RAII observer guards for automatic cleanup and LVGL subjects
 * for reactive XML bindings.
 *
 * Usage:
 *   NavigationManager::instance().init();  // Before XML creation
 *   // Create XML...
 *   NavigationManager::instance().wire_events(navbar);
 *   NavigationManager::instance().set_panels(panel_widgets);
 */
class NavigationManager {
    friend class NavigationManagerTestAccess;

  public:
    /// Release what closed overlays leave behind once closes settle,
    /// kHeapTrimSettleMs after the last close: the XML component definitions no
    /// live widget uses (unregister_idle_xml_components(), where
    /// kReleaseClosedUi), then the freed heap, returned to the OS on a worker at
    /// most once per kHeapTrimMinIntervalMs where the libc has malloc_trim().
    /// Also for a screen that frees a large working set without closing.
    void request_heap_trim();

    /**
     * @brief Get singleton instance
     * @return Reference to the NavigationManager singleton
     */
    static NavigationManager& instance();

    /**
     * @brief Check if singleton has been destroyed
     *
     * Guards against Static Destruction Order Fiasco. During program shutdown,
     * static objects are destroyed in undefined order across translation units.
     * This allows destructors to safely skip operations that require the
     * NavigationManager singleton.
     *
     * @return true if singleton has been destroyed, false if still valid
     */
    static bool is_destroyed();

    // Non-copyable, non-movable (singleton)
    NavigationManager(const NavigationManager&) = delete;
    NavigationManager& operator=(const NavigationManager&) = delete;
    NavigationManager(NavigationManager&&) = delete;
    NavigationManager& operator=(NavigationManager&&) = delete;

    /**
     * @brief Initialize navigation system with reactive subjects
     *
     * Sets up reactive subjects for icon colors and panel visibility.
     * MUST be called BEFORE creating navigation bar XML.
     */
    void init();

    /**
     * @brief Initialize overlay backdrop widget
     *
     * Creates a shared backdrop widget used by all overlay panels.
     * Should be called after screen is available.
     *
     * @param screen Screen to add backdrop to
     */
    void init_overlay_backdrop(lv_obj_t* screen);

    /**
     * @brief Set app_layout widget reference
     *
     * Stores reference to prevent hiding app_layout when dismissing
     * overlay panels.
     *
     * @param app_layout Main application layout widget
     */
    void set_app_layout(lv_obj_t* app_layout);

    /**
     * @brief Register the full-screen setup page that sits beside the app layout
     *
     * The setup wizard is a screen child that is neither an overlay nor a main panel. Closing
     * a panel opened over it must leave it showing, not sweep it away as a stale overlay.
     * Held weakly; nullptr clears it.
     */
    void set_setup_screen(lv_obj_t* setup_screen);

    /**
     * @brief Wire up event handlers to navigation bar widget
     *
     * Attaches click handlers to navbar icons for panel switching.
     * Call this after creating navigation_bar component from XML.
     *
     * @param navbar Navigation bar widget created from XML
     */
    void wire_events(lv_obj_t* navbar);

    /// Registers on_nav_clicked, the navbar buttons' XML callback. Each button's
    /// user_data is its PanelId; the switch is queued like any panel request.
    static void register_navbar_callback();

    /// The panel button under @p point, or nullptr. How a tap on the
    /// backdrop over the navbar reaches the live navbar under an overlay.
    [[nodiscard]] static lv_obj_t* navbar_target_at(lv_obj_t* navbar, const lv_point_t& point);

    /// The keyboard's top edge in screen coordinates while it is open, or -1
    /// once it closes. Beside a side navbar the E-stop moves up the navbar column
    /// to clear it and back to its slot after; under a portrait bottom navbar the
    /// keyboard covers it.
    void set_navbar_estop_keyboard_top(int32_t top);

    /// The navigation bar wire_events() was given, or nullptr before then.
    [[nodiscard]] lv_obj_t* navbar() const {
        return navbar_widget_;
    }

    /// The overlay on top of the nav stack, or nullptr while a main panel is on top.
    [[nodiscard]] lv_obj_t* top_overlay() const;

    /// The fault_title() of the overlay on top, or nullptr when it shows no fault.
    [[nodiscard]] const char* top_overlay_fault_title() const;
    /// Tell the active main panel and every open overlay that a printer fault's dialog
    /// came up over them (IPanelLifecycle::on_fault_raised()).
    void tell_views_fault_raised();
    /// Tell the same views that a dialog opened (IPanelLifecycle::on_dialog_opened()).
    void tell_views_dialog_opened();

    /// True when @p obj is an overlay backdrop this manager tracks.
    [[nodiscard]] bool is_overlay_backdrop(const lv_obj_t* obj) const {
        return backdrop_.holds(obj);
    }

    /// The app layout set_app_layout() was given (navbar and panel slots), or nullptr.
    [[nodiscard]] lv_obj_t* app_layout() const {
        return app_layout_widget_.get();
    }

    /// The E-stop kept over the navbar's nav_estop_slot, or nullptr.
    [[nodiscard]] lv_obj_t* navbar_estop() const {
        return navbar_estop_.widget();
    }

    /// The spools-on-the-bed button kept over the navbar's nav_drying_slot, or nullptr.
    [[nodiscard]] lv_obj_t* navbar_drying() const {
        return navbar_drying_.widget();
    }

    /**
     * @brief Wire up status icons in navbar
     *
     * Applies responsive scaling and theming to status icons.
     *
     * @param navbar Navigation bar widget containing status icons
     */
    void wire_status_icons(lv_obj_t* navbar);

    /**
     * @brief Set active panel
     *
     * Updates active panel state and triggers reactive icon color updates.
     * Also calls on_deactivate() on old panel and on_activate() on new panel
     * if C++ panel instances have been registered.
     *
     * @param panel_id Panel identifier to activate
     */
    void set_active(helix::PanelId panel_id);

    /// How the caller wants the panel switch itself run. An LVGL event callback
    /// must queue it — mutating widgets mid-render corrupts the draw. A caller
    /// already inside an UpdateQueue callback (RemoteControlServer's
    /// execute_on_ui_thread) is in exactly the context switch_to_panel_impl()
    /// is written for and runs it inline, so the state it changes is readable
    /// the moment the call returns.
    enum class SwitchDispatch { Queued, Inline };

    /// What request_panel() did, so a programmatic caller can tell a real
    /// switch from a request that was silently declined.
    enum class PanelRequest {
        Switched,              ///< The panel switch ran (or was queued)
        AlreadyActive,         ///< Already there with nothing stacked over it
        HomeRetapped,          ///< Already on Home — the carousel reset instead
        BlockedDisconnected,   ///< Panel needs a printer connection
        BlockedKlippyNotReady, ///< Panel needs Klipper ready
    };

    /**
     * @brief Do what tapping this panel's navbar button does
     *
     * The whole navbar-tap decision: the already-there special cases (a second
     * tap on Home resets the carousel), the connection/Klipper gating, and the
     * switch — which clears any open overlay stack, unlike set_active(), whose
     * job is to swap the base panel *underneath* whatever is stacked on it.
     *
     * Shared so `helix-screen ctl navigate` and a finger produce the same
     * result; they differ only in @p dispatch.
     */
    PanelRequest request_panel(helix::PanelId panel_id, SwitchDispatch dispatch);

    /**
     * @brief Register C++ panel instance for lifecycle callbacks
     *
     * Associates a PanelBase-derived instance with a panel ID. When panels
     * are switched via set_active(), the corresponding on_activate() and
     * on_deactivate() methods will be called automatically.
     *
     * @param id Panel identifier
     * @param panel Pointer to PanelBase-derived instance (may be nullptr)
     */
    void register_panel_instance(helix::PanelId id, PanelBase* panel);

    /**
     * @brief Find the PanelId owned by a given PanelBase instance
     *
     * Searches the registered panel instances for a matching pointer. Used by
     * hot-reload rebuild to let panels locate themselves without
     * needing per-subclass get_panel_id() overrides.
     *
     * @param panel Pointer to compare against registered instances
     * @return PanelId if found, PanelId::Count if not registered
     */
    helix::PanelId find_panel_id(const PanelBase* panel) const;

    /**
     * @brief Replace the cached widget pointer for a panel
     *
     * Used by hot-reload rebuild. Does NOT free the old widget;
     * caller is responsible for teardown (via safe_delete_deferred).
     *
     * @param id Panel identifier
     * @param new_widget New widget to register as panel @p id
     */
    void replace_panel_widget(helix::PanelId id, lv_obj_t* new_widget);

    /**
     * @brief Get the cached widget pointer for a panel
     *
     * @param id Panel identifier
     * @return Widget pointer, or nullptr if id is out of range or panel
     *         not yet registered via set_panels()/replace_panel_widget()
     */
    lv_obj_t* get_panel_widget(helix::PanelId id) const;

    /**
     * @brief Lend main panel @p id's widget tree to @p container
     *
     * A home full page (prestonbrown/helixscreen#1931) shows a main panel's own
     * tree: built first if deferred, moved under @p container and shown, with its
     * observers and callbacks as they are. Panel switches leave a lent tree alone
     * until reclaim_panel(), and a switch to @p id itself reclaims it first.
     *
     * @return false, moving nothing, for the active panel, a panel already lent,
     *         or one that has no tree
     */
    bool lend_panel(helix::PanelId id, lv_obj_t* container);

    /// Move a lent tree back under the panel container, hidden; no-op when not lent.
    void reclaim_panel(helix::PanelId id);

    /// The container panel @p id is lent to, or nullptr.
    lv_obj_t* panel_lent_to(helix::PanelId id) const;

    /**
     * @brief Register a builder for panels that are instantiated lazily.
     *
     * On the ESP32 firmware only the home panel is built at boot (app_layout
     * defers the rest — see build_deferred_panel). When navigation targets a
     * panel whose widget slot is still null, switch_to_panel_impl() invokes this
     * builder to construct it on first use. The builder must create the panel,
     * call setup(), and register it via replace_panel_widget() +
     * register_panel_instance() so the slot is filled before the switch shows it.
     * Never set on desktop (all panels are resident), so the deferred path is
     * inert there.
     *
     * @param builder Callable taking the panel id (int); empty to disable.
     */
    void set_deferred_panel_builder(std::function<void(int)> builder);

    /**
     * @brief Re-key overlay maps: swap old_widget → new_widget for the same lifecycle.
     *
     * Used by hot-reload overlay rebuild. Touches overlay_instances_,
     * persistent_overlay_instances_, the nested backdrops, overlay_close_callbacks_,
     * panel_stack_ and queued operations. Does NOT free either widget —
     * caller handles old widget teardown.
     */
    void rekey_overlay_widget(lv_obj_t* old_widget, lv_obj_t* new_widget);

    /**
     * @brief Rebuild every on-screen widget tree (active panel + all overlays + top modal)
     *
     * Called by XmlHotReloader's after-reload callback. Iterates:
     * - the active main panel
     * - every overlay in overlay_instances_ (visible or hidden)
     * - every overlay in persistent_overlay_instances_
     * - the top modal
     *
     * Safe to call on the LVGL main thread only.
     */
    void rebuild_active_views();

    /**
     * @brief Rebuild for a layout the views were not built at (a resize across a tier)
     *
     * Marks every built main panel stale; set_active() rebuilds a stale panel
     * before it shows it. The visible panel and the closed overlays are rebuilt
     * once nothing is in use: no overlay open or closing, no modal, no keyboard,
     * not suspended, and every open view rebuild_safe(). Until then a timer
     * retries, so an open dialog, a running measurement or a half-typed field is
     * never torn down. After a Rotation an open overlay no longer waits when
     * every open view says it is rebuild_safe(): the open stack is rebuilt in
     * place, in order, each view keeping its scroll,
     * field text and key focus by widget name (helix::ui::ViewStateCarry). Call
     * after the tokens are refreshed and the components re-registered.
     *
     * @param change What the resize moved (classify_layout_change())
     */
    void rebuild_for_layout_change(helix::LayoutChange change);

    /**
     * @brief Activate the initial panel after all panels are registered
     *
     * Calls on_activate() on the current active panel. This should be called
     * once after all panel instances have been registered via register_panel_instance().
     * This is needed because set_panels() doesn't call on_activate() (instances
     * aren't registered yet at that point).
     */
    void activate_initial_panel();

    /// The id panel_usage reports @p overlay under: the lifecycle's telemetry_id()
    /// when it fixes one, else overlay_telemetry_id() of its root name.
    static std::string overlay_usage_id(lv_obj_t* overlay, const IPanelLifecycle* lc);
    /// The lifecycle paired with @p overlay, persistent or not; nullptr when none.
    const IPanelLifecycle* lifecycle_of(lv_obj_t* overlay) const;

    /**
     * @brief Register C++ overlay instance for lifecycle callbacks
     *
     * Associates an IPanelLifecycle-implementing instance with its root widget.
     * When overlays are pushed/popped, the corresponding on_activate() and
     * on_deactivate() methods will be called automatically.
     *
     * Call this after create() returns the overlay's root widget. The pairing
     * lives as long as the widget does: a navbar panel switch does not drop it,
     * and the widget's delete hook removes it. One call per created overlay is
     * enough, and repeat calls are harmless.
     *
     * @param widget Root widget of the overlay (from create())
     * @param overlay Pointer to IPanelLifecycle-implementing instance (OverlayBase or PanelBase)
     */
    void register_overlay_instance(lv_obj_t* widget, IPanelLifecycle* overlay,
                                   bool persistent = false);

    /**
     * @brief Enable strict overlay-registration checking (dev/test only).
     *
     * When enabled, push_overlay() on a widget that was never passed to
     * register_overlay_instance() (the "unreg" case — caller forgot to
     * register, so on_deactivate() will never fire on dismiss) aborts with a
     * diagnostic instead of merely logging a warning. Mirrors the L081
     * HELIX_STRICT_BG_THREAD_CHECK pattern: opt-in via the
     * HELIX_STRICT_OVERLAY_CHECK=1 env var or this setter; compiled out
     * entirely in release builds (HELIX_RELEASE_BUILD) so a stray opt-in can
     * never crash a user. HelixTestFixture enables it so any new unregistered
     * push fails the test suite. Intentional lifecycle-less overlays must
     * register with a null lifecycle (register_overlay_instance(widget,
     * nullptr)) to opt out — that is the "anon" case and is not flagged.
     */
    static void set_overlay_registration_strict(bool enabled) noexcept;

    /**
     * @brief Unregister C++ overlay instance
     *
     * Removes association between widget and overlay instance.
     * Call this before destroying an overlay.
     *
     * @param widget Root widget of the overlay
     */
    void unregister_overlay_instance(lv_obj_t* widget);

    /**
     * @brief Suspend the currently active panel/overlay lifecycle
     *
     * Calls on_deactivate() on whatever is currently visible (topmost overlay
     * or active main panel). Used by DisplayManager when the screensaver starts
     * to stop widget timers and prevent background redraws from bleeding through.
     *
     * Safe to call multiple times — tracks suspended state internally.
     */
    void suspend_active(DeactivateReason reason = DeactivateReason::Suspended);

    /**
     * @brief Resume the previously suspended panel/overlay lifecycle
     *
     * Calls on_activate() on the view suspend_active() put to sleep, and only
     * if it is still the one visible. Navigation keeps running while suspended:
     * each view it brings on screen is activated by that navigation and then
     * suspended again, so it becomes the one this wakes. A view covered or
     * closed while asleep was deactivated as a navigation and is left alone.
     * Used by DisplayManager when the screensaver stops to restart widget timers.
     *
     * No-op if not currently suspended.
     */
    void resume_active();

    /// The view the next resume_active() wakes; null when awake or when that
    /// view has been unregistered or destroyed since.
    [[nodiscard]] const IPanelLifecycle* suspended_view() const {
        return suspended_view_;
    }

    /**
     * @brief Get current active panel
     * @return Currently active panel identifier
     */
    helix::PanelId get_active() const;

    /**
     * @brief Names of the overlays currently stacked on top of the base panel,
     *        bottom to top. Read-only; used by the remote-control breadcrumb.
     * @return Resolved widget names of panel_stack_ entries above the base.
     */
    std::vector<std::string> overlay_stack_names() const;

    /**
     * @brief Get the active panel subject for observation
     * @return Pointer to the LVGL subject tracking active panel ID
     */
    lv_subject_t* get_active_panel_subject() {
        return &active_panel_subject_;
    }

    /**
     * @brief Death signal for the subjects this NavigationManager owns.
     *
     * Pass to observe_*() from anything that can outlive this object's
     * deinit_subjects(): that path frees every observer node without bumping
     * the ObserverGuard invalidation epoch, so a guard without the token
     * dereferences a freed observer on its next reset().
     */
    [[nodiscard]] SubjectLifetime get_subjects_lifetime() const {
        return subjects_.get_subjects_lifetime();
    }

    /**
     * @brief Register panel widgets for show/hide management
     *
     * @param panels Array of panel widgets (size: kUiPanelCount)
     */
    void set_panels(lv_obj_t** panels);

    /**
     * @brief Push overlay panel onto navigation history stack
     *
     * Shows the overlay panel and pushes it onto history stack.
     *
     * @param overlay_panel Overlay panel widget to show
     * @param hide_previous If true (default), hide the previous panel. If false, keep it visible.
     */
    void push_overlay(lv_obj_t* overlay_panel, bool hide_previous = true);

    /**
     * @brief Whether this deactivation is the active panel being covered by
     * an overlay rather than left for another screen.
     *
     * push_overlay() deactivates the main panel it covers — the panel's own
     * on_deactivating() then runs with NavigateAway just like a real leave,
     * so state that must survive its own overlay (an in-flight open of the
     * detail view) needs this to tell the two apart. True only between the
     * cover and the next main-panel activation.
     */
    bool main_panel_deactivated_for_overlay() const {
        return main_panel_deactivated_for_overlay_;
    }

    /**
     * @brief Re-apply every live overlay's width after a resolution change
     *
     * Overlays cache their root widget across show/hide cycles, so a width
     * applied at push time goes stale when the canvas resizes (rotation, or an
     * Android navigation bar insetting the LVGL surface — #941). Each overlay's
     * resolved class is remembered, so this re-derives the pixel width from the
     * freshly-registered constants rather than guessing it back from the
     * current width. The ultrawide content cap of every overlay and main panel
     * is re-derived with it. Call after theme_manager_refresh_layout_constants().
     * #1178
     */
    void reapply_overlay_widths();

    /**
     * @brief Exempt an overlay from push-time width management
     *
     * For overlays whose width is a deliberate design choice rather than one of
     * the two navigation classes — widget_catalog_overlay is 70% so the grid
     * stays visible behind it while you drag a widget out of the list. Call
     * once after creating the widget; push_overlay() then leaves its width
     * alone. #1178
     */
    void set_overlay_width_unmanaged(lv_obj_t* overlay);

    /**
     * @brief Register a callback to be called when an overlay is closed
     *
     * The callback is invoked when the overlay is popped from the stack
     * (via go_back or backdrop click). Useful for cleanup like freeing memory.
     *
     * @param overlay_panel The overlay panel to monitor
     * @param callback Function to call when the overlay closes
     */
    void register_overlay_close_callback(lv_obj_t* overlay_panel,
                                         helix::OverlayCloseCallback callback);

    /// True when a close callback is registered for @p overlay_panel.
    bool has_overlay_close_callback(lv_obj_t* overlay_panel) const {
        return overlay_close_callbacks_.count(overlay_panel) > 0;
    }

    /**
     * @brief Remove a registered close callback for an overlay
     *
     * @param overlay_panel The overlay panel to stop monitoring
     */
    void unregister_overlay_close_callback(lv_obj_t* overlay_panel);

    /**
     * @brief Navigate back to previous panel
     *
     * @return true if navigation occurred, false if history empty
     */
    bool go_back();

    /// The user pressed a back control (the header's back button) on the top
    /// overlay. A go_back() or close_overlay() of that overlay asked for in the
    /// same click is recorded as a close the user made; any other is the app's own.
    void mark_user_back();

    /**
     * @brief Pop a specific overlay, decided in queue order
     *
     * Like go_back(), the decision runs deferred, when the operation's turn in
     * the UpdateQueue comes: by then other pushes may have landed on top of
     * `overlay_panel`. If it is still on top it is popped with the normal
     * back animation and restore path; if it is buried it is removed from the
     * stack without disturbing what covers it; if it already left the stack
     * (or was deleted) this is a no-op. Either removal path fires its
     * registered close callback.
     *
     * @param overlay_panel the overlay root to remove
     */
    void close_overlay(lv_obj_t* overlay_panel);

    /**
     * @brief Run @p build, which blocks the UI thread to create an overlay, under
     * the "Loading..." pill a slow panel switch paints
     *
     * On the limited tiers only: a standard-tier build finishes inside a frame. The
     * pill is painted before @p build starts and lifted from the UpdateQueue, after
     * the push and on_activate() that @p build queued have run. A pill already up
     * for a panel switch covers the build instead.
     */
    void build_under_loading_pill(const std::function<void()>& build);

    /**
     * @brief Check if a panel is in the overlay stack
     *
     * Used to determine if a specific panel (like PrintStatusPanel) is currently
     * visible as an overlay.
     *
     * @param panel Panel widget to check for
     * @return true if panel is in the overlay stack
     */
    bool is_panel_in_stack(lv_obj_t* panel) const;

    /// True while the app is taking every overlay down (a lost connection), so a
    /// view being deactivated can tell that from the user leaving it.
    bool is_sweeping() const {
        return sweeping_;
    }

    /// True from push_overlay(panel) until its queued push runs. A caller that
    /// guards against opening twice must ask this too: until then the panel is
    /// neither visible nor in the stack.
    bool is_push_pending(lv_obj_t* panel) const;

    /**
     * @brief Check if a panel is the top of the overlay stack
     *
     * Stronger than is_panel_in_stack(): answers "will go_back() pop THIS
     * panel?". Any deferred callback that navigates on behalf of a screen it
     * pushed earlier must ask this first — by the time it runs, the user may
     * have navigated on, and a blind go_back() would pop whatever they are
     * looking at now (#1221).
     *
     * @param panel Panel widget to check for
     * @return true if panel is the topmost entry in the overlay stack
     */
    bool is_panel_on_top(lv_obj_t* panel) const;

    /**
     * @brief Check if any overlays are currently open
     * @return true if there are overlay panels on the stack
     */
    bool has_open_overlays() const;

    /**
     * @brief Consume the "on-screen keyboard was visible when the dismiss-
     * backdrop was pressed" latch.
     *
     * Overlays sit over a full-screen clickable dismiss-backdrop; a tap that
     * lands on the backdrop while the keyboard is up should dismiss the keyboard
     * only, not pop the overlay behind it. LVGL fires LV_EVENT_PRESSED before the
     * click-focus DEFOCUS that hides the keyboard, so backdrop_click_event_cb
     * latches visibility at PRESSED and consults it here at CLICKED (by which
     * point is_visible() would already read false).
     *
     * @return true (once) if that tap should be consumed for the keyboard
     *         dismiss; the caller must keep the overlay. Cleared on read.
     */
    bool take_backdrop_keyboard_dismiss();

    /**
     * @brief Mark that the next DISCONNECTED is expected (e.g. app backgrounding)
     *
     * Arms a one-shot consumed by the next CONNECTED→DISCONNECTED transition, so
     * the disconnect queued by disconnect() (drained on resume) does not clear
     * the overlay stack and bounce to Home (#1245). Immune to callback ordering:
     * a still-undrained CONNECTED apply cannot clear it, because it is not
     * carried in previous_connection_state_.
     */
    void mark_disconnect_expected();

    /**
     * @brief Shutdown navigation system during application exit
     *
     * Deactivates current overlay/panel and clears all registries.
     * Called from Application::shutdown() before StaticPanelRegistry::destroy_all().
     * This ensures UI is cleanly deactivated before panels are destroyed.
     */
    void shutdown();

    /// True after shutdown() is called — overlays should skip destructive actions
    [[nodiscard]] bool is_shutting_down() const {
        return shutting_down_;
    }

    /**
     * @brief Deinitialize subjects for clean shutdown
     *
     * Must be called before lv_deinit() to prevent observer corruption.
     */
    void deinit_subjects();

    /**
     * @brief Set overlay backdrop visibility
     *
     * Updates the overlay_backdrop_visible subject which controls the
     * modal dimming backdrop visibility via XML binding.
     *
     * @param visible true to show backdrop, false to hide
     */
    void set_backdrop_visible(bool visible);

    /// Callback type for printer switch/add actions from the navbar badge menu
    using PrinterSwitchCallback = helix::ui::PrinterBadgeMenu::SwitchCallback;
    using AddPrinterCallback = helix::ui::PrinterBadgeMenu::AddCallback;

    /**
     * @brief Register callbacks for printer switching from navbar badge menu
     *
     * Application registers these during init so NavigationManager can trigger
     * printer switch and add-printer actions without depending on Application directly.
     *
     * @param switch_cb Called with printer_id when user selects a different printer
     * @param add_cb Called when user clicks "Add Printer" in the menu
     */
    void set_printer_callbacks(PrinterSwitchCallback switch_cb, AddPrinterCallback add_cb);

    /**
     * @brief Trigger a printer switch via the registered callback
     *
     * Used by overlays (PrinterListOverlay) that need to trigger printer switching
     * without depending on Application directly.
     *
     * @param printer_id The printer ID to switch to
     */
    void trigger_printer_switch(const std::string& printer_id);

    /**
     * @brief Trigger the add-printer wizard via the registered callback
     *
     * Used by overlays (PrinterListOverlay) that need to launch the setup wizard
     * without depending on Application directly.
     */
    void trigger_add_printer();

    /// Open or close the printer switch menu under the navbar's printer badge.
    void toggle_printer_menu();

  private:
    void tell_views(void (IPanelLifecycle::*notice)());
    // Private constructor/destructor for singleton
    NavigationManager() = default;
    ~NavigationManager(); // Defined in .cpp - sets g_nav_manager_destroyed flag

    // Panel ID to name mapping for E-Stop visibility
    static const char* panel_id_to_name(helix::PanelId id);

    // Check if panel requires Moonraker connection
    static bool panel_requires_connection(helix::PanelId panel);

    // Check if printer is connected
    bool is_printer_connected() const;

    // Check if klippy is in READY state
    bool is_klippy_ready() const;

    // Tear down what an overlay leaving the stack owns: its nested-overlay
    // backdrop is deleted and its close callback runs, both on the next tick.
    void retire_overlay(lv_obj_t* overlay);
    /// Arm the settle timer; a trim not yet due re-arms it without a new release.
    void schedule_heap_trim();

    // Run @p callback on the next tick, unless @p overlay's owner unregistered
    // in the meantime.
    void defer_close_callback(helix::OverlayCloseCallback callback, lv_obj_t* overlay);
    bool is_overlay_registered(lv_obj_t* overlay) const;

    // Clear overlay stack (used during connection loss)
    void clear_overlay_stack();
    bool sweeping_ = false;

    // Internal panel switch implementation (called via queue_update)
    void switch_to_panel_impl(int panel_id);

    // The body behind go_back()'s queued operation: pop panel_stack_.back()
    // with the full deactivate/animate/restore sequence. Runs on the UI thread
    // inside a queue callback (go_back, close_overlay).
    /// @p user_target: the overlay a user's back press asked to pop, if any. The
    /// pop is the user's only when that overlay is the one on top.
    void go_back_now(lv_obj_t* user_target = nullptr);

    // Cancel every queued push of @p panel and retire it as if it had closed.
    void cancel_pending_push(lv_obj_t* panel);

    // Animation helpers
    void overlay_animate_slide_in(lv_obj_t* panel);
    void overlay_animate_slide_out(lv_obj_t* panel);
    static void overlay_slide_out_complete_cb(lv_anim_t* anim);

    // Activate the panel/overlay an overlay close restored, at most once per
    // close. go_back() arms restore_activation_pending_ and consumes it after
    // un-hiding the restored panel; the animation-completion callback consumes
    // it only if that never happened. Clears the latch before dispatching, so a
    // re-entrant navigation from on_activate() can arm a fresh close cleanly.
    void activate_restored_target();

    // Rebuild every overlay, and the active panel and the top modal if asked.
    void rebuild_views(bool rebuild_panel, bool rebuild_top_modal);
    /// The root @p inst is registered under, else nullptr.
    lv_obj_t* root_of(const IPanelLifecycle* inst) const;
    // Nothing on screen is in use, so a layout rebuild loses nothing.
    bool layout_rebuild_is_safe() const;
    // Run a pending layout rebuild now if it is safe, else retry shortly.
    void try_layout_rebuild();
    // The lifecycle on screen now: the topmost overlay's, else the active
    // main panel's. Null when the top overlay has none.
    IPanelLifecycle* visible_lifecycle();
    // Called after a navigation activated `view`: while suspended, a view that
    // came on screen is suspended again so it stops drawing, and becomes the
    // one resume_active() wakes.
    void keep_suspended(IPanelLifecycle* view);
    // Drop the wake record if it names `view`, which is going away.
    void forget_suspended_view(const IPanelLifecycle* view);

    /// The lifecycle of the stack entry at @p index: the active main panel at 0,
    /// a registered overlay above it. nullptr when it has none.
    IPanelLifecycle* lifecycle_at(size_t index);

    /// Whether only views that keep the view below running
    /// (keeps_covered_view_running()) cover the entry at @p index: it was told Suspended, and is
    /// owed a NavigateAway if it goes without coming back on top.
    bool held_under_unasked(size_t index);

    /// Deactivate the view on top for a push over it. @p unasked: the pushed view
    /// opened by itself, so the one it covers is Suspended.
    void deactivate_covered(bool unasked);

    // Observer handlers (used by factory-created observers)
    void handle_active_panel_change(int32_t new_active_panel);
    void handle_connection_state_change(int state);
    void handle_klippy_state_change(int state);

    // Resolve overlay lifecycle instance, checking persistent map as fallback.
    // Restores persistent overlay registrations that survived panel switches.
    IPanelLifecycle* resolve_overlay_lifecycle(lv_obj_t* overlay_panel);

    // Self-healing against out-of-band widget deletion (bundle ZW6ATWSL).
    // When LVGL deletes a tracked widget through ANY path (e.g. a teardown that
    // bypasses go_back), LV_EVENT_DELETE fires synchronously just before the
    // memory is freed. scrub_deleted_widget() erases the widget from every
    // widget-keyed bookkeeping container, so panel_stack_.back() on the next
    // push_overlay() cannot dereference freed memory. The scalars
    // (app_layout_widget_, the panel slots) are WidgetRefs
    // and clear themselves.
    void scrub_deleted_widget(lv_obj_t* widget);

    /// Publish the top overlay's telemetry id (telemetry_context::set_top_overlay),
    /// "" when only the base panel shows. Called after every panel_stack_ change
    /// that can move its top.
    void publish_top_overlay() const;
    // Attach the LV_EVENT_DELETE scrub callback to a widget exactly once.
    void ensure_delete_hook(lv_obj_t* widget);
    static void overlay_delete_event_cb(lv_event_t* e);
    // Create the dim layer over `screen` and adopt it as the primary backdrop,
    // wiring its click handlers. The backdrop is a child of `screen`, so any path
    // that deletes the screen frees it without going through go_back(); the
    // backdrop clears itself when that happens.
    void adopt_overlay_backdrop(lv_obj_t* screen);

    /// Have every open modal re-take the picture behind it once this navigation
    /// has settled: on a 32-bit build its backdrop is a picture of the screen it
    /// opened over. A dim layer has nothing to re-take.
    void refresh_modal_backdrops_after_settle();

    helix::ui::NavbarButton navbar_estop_{"nav_estop_slot", "navbar_estop", "nav_btn_estop", true};
    helix::ui::NavbarButton navbar_drying_{"nav_drying_slot", "navbar_drying", "nav_btn_drying",
                                           false};

    // Event callbacks
    static void backdrop_click_event_cb(lv_event_t* e);

    /**
     * @brief Resolve and apply an overlay's width class at push time
     *
     * Destinations render full width, transient layers render gapped. Which one
     * an overlay gets depends on how the user reached it — the same
     * fan_control_overlay is a transient layer from Controls and a drill-down
     * from Settings > Devices > Fans — so this cannot live in XML. See
     * include/overlay_class.h and prestonbrown/helixscreen#1178.
     *
     * Must be called BEFORE the overlay is pushed onto panel_stack_, while
     * panel_stack_.back() is still the widget beneath it.
     *
     * @param overlay          Widget being pushed.
     * @param is_first_overlay True when nothing but the root panel is on the
     *                         stack, so the class comes from the nav root.
     * @return resolved class (true = destination), also stored in
     *         overlay_geometry_.
     */
    bool apply_overlay_width(lv_obj_t* overlay, bool is_first_overlay);

    // What an overlay's geometry is derived from. is_destination is the
    // resolved width class (#1178). base_pad_right is the right padding the
    // widget was built with, read on its first push: the ultrawide content cap
    // adds its overflow on top, and a resize re-derives that sum from it.
    struct OverlayGeometry {
        bool is_destination = false;
        int32_t base_pad_right = 0;
    };

    /// Write @p geometry onto @p overlay: its class width, then the ultrawide
    /// content cap unless its lifecycle opts out (uses_full_content_width()).
    void write_overlay_geometry(lv_obj_t* overlay, const OverlayGeometry& geometry);
    static void nav_button_clicked_cb(lv_event_t* event);
    /// The top overlay, if it holds edits, asks before a navigation bar tap to @p panel_id.
    bool hold_user_navigation(int panel_id);

    // Active panel tracking
    helix::Subject active_panel_subject_{};
    helix::PanelId active_panel_ = helix::PanelId::Home;
    bool suspended_ = false; // True when screensaver has suspended lifecycle
    bool layout_rebuild_pending_ = false;
    bool layout_rebuild_rotation_ = false; ///< the pending rebuild follows a rotation
    helix::ui::CoalescedTimer layout_rebuild_retry_{250};
    helix::ui::CoalescedTimer heap_trim_timer_{helix::kHeapTrimSettleMs};
    std::optional<uint32_t> last_heap_trim_ms_;
    bool idle_xml_release_pending_ = false; ///< a close since the last component release
    DeactivateReason suspend_reason_ = DeactivateReason::Suspended;
    IPanelLifecycle* suspended_view_ = nullptr; // what resume_active() wakes

    // Main panel widgets, their lifecycle instances and the lazy builder
    helix::ui::PanelRegistry panels_;
    // Outermost-transition guard for the ESP32 nav busy scrim (NavTransitionScrim
    // in ui_nav_manager.cpp): switch_to_panel_impl can cascade into
    // handle_active_panel_change, and only the outer one owns/tears down a scrim.
    bool nav_scrim_active_ = false;

    // C++ overlay instances for lifecycle dispatch (on_activate/on_deactivate)
    std::unordered_map<lv_obj_t*, IPanelLifecycle*> overlay_instances_;

    // Persistent overlay instances — survive panel switches (navbar navigation).
    // Used by overlays that cache their widget tree across navigations (e.g., PrintStatusPanel).
    std::unordered_map<lv_obj_t*, IPanelLifecycle*> persistent_overlay_instances_;

    // App layout widget reference
    helix::ui::WidgetRef app_layout_widget_;
    /// The setup wizard's page while one runs, else null.
    helix::ui::WidgetRef setup_screen_;

    // Panel stack: tracks ALL visible panels in z-order
    std::vector<lv_obj_t*> panel_stack_;
    // push_overlay() targets not yet pushed. A queued push runs only while its
    // serial is still listed, so removing an entry cancels that push.
    struct PendingPush {
        helix::ui::WeakWidget panel;
        uint64_t serial;
    };
    std::vector<PendingPush> pending_pushes_;
    uint64_t next_push_serial_ = 0;

    // Overlay close callbacks (called when overlay is popped from stack)
    std::unordered_map<lv_obj_t*, helix::OverlayCloseCallback> overlay_close_callbacks_;

    // The dismiss backdrop behind the overlay stack, and its bookkeeping
    helix::ui::OverlayBackdrop backdrop_;

    // Per overlay, written by apply_overlay_width() on every push, read by the
    // next push to inherit and by Application's resize handler to re-apply the
    // width and cap without guessing from the current pixels. Erased with the
    // widget by scrub_deleted_widget().
    std::unordered_map<lv_obj_t*, OverlayGeometry> overlay_geometry_;

    // Overlays exempt from push-time width management (deliberate custom
    // widths, e.g. the 70% widget catalog). #1178
    std::unordered_set<lv_obj_t*> overlay_width_unmanaged_;

    // The widgets queued close and cancel operations name, by ticket.
    // rekey_overlay_widget() rewrites them, so an operation queued before a rebuild
    // reaches the rebuilt root; a deleted widget reads nullptr.
    std::unordered_map<uint64_t, helix::ui::WeakWidget> queued_targets_;
    uint64_t next_queued_target_ = 0;
    uint64_t track_queued_target(lv_obj_t* widget);
    /// The ticket's widget, or nullptr once deleted. Ends the ticket.
    lv_obj_t* take_queued_target(uint64_t id);

    // Widgets that already have the LV_EVENT_DELETE scrub hook attached.
    // Prevents double-registering the callback and is itself scrubbed on delete.
    std::unordered_set<lv_obj_t*> delete_hooked_;

    // Navbar widget reference (for z-order management)
    lv_obj_t* navbar_widget_ = nullptr;

    // RAII observer guards
    ObserverGuard active_panel_observer_;
    ObserverGuard connection_state_observer_;
    ObserverGuard klippy_state_observer_;
    ObserverGuard printer_switcher_observer_;
    ObserverGuard estop_slot_observer_;
    ObserverGuard drying_slot_observer_;
    ObserverGuard theme_observer_;
    /// The palette the open modals' backdrops were last asked to show.
    std::string modal_palette_key_;

    // Track previous states for detecting transitions
    int previous_connection_state_ = -1;
    int previous_klippy_state_ = -1;

    // One-shot: the next CONNECTED→DISCONNECTED transition is expected and must
    // not clear the overlay stack. Set by mark_disconnect_expected().
    bool disconnect_expected_ = false;

    // Exactly-once latch for the restored panel/overlay activation of one
    // overlay close. See activate_restored_target().
    bool restore_activation_pending_ = false;

    /// The overlay a back press in the current click was on; cleared by the
    /// next pop request and at the next queue drain.
    helix::ui::WeakWidget user_back_target_;
    /// The pending back-press target, cleared.
    lv_obj_t* take_user_back();

    // True while the active main panel sits deactivated underneath an overlay.
    // Set when the first overlay covers it, cleared by whoever activates a main
    // panel next. switch_to_panel_impl() needs it because a navbar tap onto the
    // panel you are already on makes set_active() a no-op, leaving nothing else
    // to re-activate it; the flag says whether that re-activation is owed, so a
    // panel that set_active() already activated under the overlay (the
    // connection-change path) is not activated a second time.
    bool main_panel_deactivated_for_overlay_ = false;

    // Animation constants
    static constexpr uint32_t kOverlayAnimDurationMs = 200;
    static constexpr int32_t kOverlaySlideOffset = 400;
    /// The overlay slide (kOverlayAnimDurationMs) and the navbar's 180ms
    /// crossfade both end inside this, with a frame to spare.
    static constexpr uint32_t kModalBackdropSettleMs = 250;

    // Subject management via RAII
    SubjectManager subjects_;
    bool subjects_initialized_ = false;

    // Overlay backdrop visibility subject (for modal dimming)
    helix::Subject overlay_backdrop_visible_subject_{};

    // Shutdown flag — overlays should skip destructive actions (e.g. ABORT)
    bool shutting_down_ = false;

    // Printer badge: connection dot and the switch/add menu
    helix::ui::PrinterBadgeMenu printer_badge_;
};
