// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file panel_lifecycle.h
 * @brief Common lifecycle interface for panels and overlays
 *
 * Defines the minimal interface that both PanelBase and OverlayBase
 * implement for NavigationManager to dispatch lifecycle events.
 *
 * ## Implemented by:
 * - PanelBase: Main UI panels (enum-indexed, setup() pattern)
 * - OverlayBase: Modal overlays (widget-indexed, create() pattern)
 *
 * ## Lifecycle Contract:
 * - on_deactivate(reason) called BEFORE a panel/overlay becomes hidden
 * - on_activate() called AFTER animation completes and panel/overlay is visible
 * - get_name() used for debugging/logging only
 *
 * ## Async Lifetime Contract:
 * ViewLifecycleBase (below) owns the two AsyncLifetimeGuards every panel and
 * overlay gets, and owns the deactivation sequence. Subclasses override
 * on_deactivating(DeactivateReason), which the base calls before it invalidates
 * the screen-scoped guard — there is no base call to forget.
 *
 * @threading Main thread only
 */

#pragma once

#include "async_lifetime_guard.h"

#include <utility>

/**
 * @enum DeactivateReason
 * @brief Why a view is being deactivated
 *
 * Deactivation is one notification with three meanings, and a view that reacts
 * to it usually cares which. The reason arrives as a parameter so no view has
 * to query NavigationManager to find out.
 */
// NAMESPACE_OK: joins the global view-lifecycle API (prestonbrown/helixscreen#1516)
enum class DeactivateReason {
    /// Another view is taking the screen. This one stays constructed and gets
    /// on_activate() again if the user comes back.
    NavigateAway,
    /// The application is tearing down. Nothing will reactivate this view, and
    /// an operation started here has no UI left to report into.
    Shutdown,
    /// The view's widget tree is being re-created: an XML hot-reload, or a
    /// layout change such as a rotation. Every widget pointer the view holds is
    /// about to dangle; the view object itself survives and create()/setup()
    /// runs again immediately. An open view is rebuilt this way only when it
    /// says rebuild_safe().
    Rebuild,
    /// The screen went idle - the screensaver is up, the display slept, or the
    /// app moved to the background - or a view that opens by itself
    /// (opens_unasked()) covers this one. The view stays on the stack and gets
    /// on_activate() again on the next wake or when the cover closes, so an
    /// operation started here still has a UI to report into. A view must NOT
    /// cancel in-flight work on this: nobody walked away, and the work outlives
    /// the blanked or covered screen. Leaving from there arrives as a second
    /// deactivation, with NavigateAway. It MUST
    /// still stop timers, animations and polling - a suspended view that keeps
    /// drawing burns the CPU the suspend exists to free. Guard per statement,
    /// not per function: the two jobs live in the same on_deactivating().
    Suspended,
};

/// Human-readable reason, for log lines that need to say which one fired.
// NAMESPACE_OK: joins the global view-lifecycle API (prestonbrown/helixscreen#1516)
inline const char* deactivate_reason_name(DeactivateReason reason) {
    switch (reason) {
    case DeactivateReason::NavigateAway:
        return "navigate-away";
    case DeactivateReason::Shutdown:
        return "shutdown";
    case DeactivateReason::Rebuild:
        return "rebuild";
    case DeactivateReason::Suspended:
        return "suspended";
    }
    return "unknown";
}

/**
 * @class IPanelLifecycle
 * @brief Common lifecycle interface for NavigationManager dispatch
 *
 * This interface enables NavigationManager to handle both panels and overlays
 * polymorphically for lifecycle event dispatch.
 */
class IPanelLifecycle {
  public:
    virtual ~IPanelLifecycle() = default;

    /**
     * @brief Called when panel/overlay becomes visible
     *
     * Used to start background operations (scanning, subscriptions, timers).
     * Safe to call multiple times (implementations should be idempotent).
     */
    virtual void on_activate() = 0;

    /**
     * @brief Called when panel/overlay is being hidden
     *
     * Used to stop background operations before animation starts.
     * Safe to call multiple times (implementations should be idempotent).
     *
     * Panels and overlays inherit this through ViewLifecycleBase, which makes
     * it final and dispatches to on_deactivating(reason) instead.
     *
     * @param reason Why the view is going away
     */
    virtual void on_deactivate(DeactivateReason reason) = 0;

    /**
     * @brief Tear down and re-create this view from its XML component definition
     *
     * Dev-only hook called by NavigationManager after XML hot-reload re-registers
     * a component. Default is a no-op for lifecycles that wrap non-XML or
     * non-rebuildable widgets. Concrete panel/overlay bases override to rebuild.
     *
     * @return true if rebuilt, false if skipped (not yet shown, not this instance, etc.)
     */
    virtual bool rebuild() {
        return false;
    }

    /**
     * @brief Whether a layout rebuild may tear this view down while it is open
     *
     * A layout rebuild deactivates an open view with DeactivateReason::Rebuild,
     * re-creates its tree and activates it again. Many views treat any
     * deactivation as the user leaving: they cancel a calibration, send an
     * abort, end a shell session or drop edits. NavigationManager holds a layout
     * rebuild while any open view (the active main panel or an overlay on the
     * stack) does not return true here.
     *
     * Return true only after checking that on_deactivate(Rebuild) sends no
     * printer command, cancels nothing and loses no state the new tree cannot
     * rebuild. It may depend on the view's state (false while a menu is open).
     */
    [[nodiscard]] virtual bool rebuild_safe() const {
        return false;
    }

    /**
     * @brief Take the user's Back to ask them first
     *
     * NavigationManager calls it when the user's Back (the header arrow, a backdrop
     * tap, Escape) is about to pop this overlay. A view holding edits that a pop
     * would lose returns true after raising its own question: the pop does not
     * happen, and the view closes itself with nav::go_back() once the user answers.
     * A close that is not the user's (the view's own Save, a navigation elsewhere)
     * never asks.
     */
    virtual bool hold_user_back() {
        return false;
    }

    /**
     * @brief Take the user's navigation bar tap to ask them first
     *
     * The same question as hold_user_back(), for a tap on a navigation bar button
     * (@p panel_id is the PanelId it leads to) while this view is the top overlay. On
     * "discard" the view goes to that panel with nav::request_panel(); on "keep editing"
     * nothing moves. Only a tap by the user comes here: a printer switch, a lost
     * connection and code-driven navigation never ask.
     */
    virtual bool hold_user_navigation(int panel_id) {
        (void)panel_id;
        return false;
    }

    /**
     * @brief Whether this view is a destination rather than a transient layer
     *
     * Destinations render full width (screen - nav) and occlude the backdrop;
     * their drill-downs inherit that. Transient layers render gapped
     * (screen - nav - space_lg) so the backdrop shows at the leading edge,
     * signalling "you opened this and will return."
     *
     * Default false — most overlays are tools you return from. Override to true
     * only for screens users park on for long stretches (AMS, AMS Overview,
     * Print Status). Declaring it here rather than at the push site means the
     * promotion travels with the panel: AmsPanel is reachable from Home, the
     * Printer Manager overlay and the AMS Overview, and must be full width from
     * all three.
     *
     * NavigationManager::push_overlay() reads this. See include/overlay_class.h
     * and prestonbrown/helixscreen#1178.
     */
    virtual bool is_destination() const {
        return false;
    }

    /**
     * @brief Whether this view keeps the full width on an ultrawide screen
     *
     * Panels and overlays are capped at content_max_width (2.4 x screen height,
     * include/content_width_cap.h) and kept against the nav bar, which only
     * binds on ultrawide screens. Override to true for views whose content is
     * built to fill the width: a widget grid, a file card grid that reflows
     * into more columns, a canvas or 3D view. NavigationManager reads this for
     * main panels and pushed overlays alike.
     */
    virtual bool uses_full_content_width() const {
        return false;
    }

    /**
     * @brief A fixed id telemetry reports for this view in place of its root name
     *
     * nullptr (the default) reports the root's XML name. Views whose root is
     * named by someone else's text (a plugin's component) return a fixed id,
     * so that text never leaves the device.
     */
    virtual const char* telemetry_id() const {
        return nullptr;
    }

    /**
     * @brief Whether this view opens by itself rather than on the user's request
     *
     * A view it covers is told Suspended instead of NavigateAway: nobody left
     * it, so a calibration goes on and an edit is kept. NavigationManager sends
     * NavigateAway once the user does leave from the cover.
     */
    virtual bool opens_unasked() const {
        return false;
    }

    /**
     * @brief Whether a view this one covers keeps running under it
     *
     * The same hand-off as opens_unasked(): the covered view is told Suspended, so a run
     * goes on and an edit is kept, and NavigateAway follows once the user leaves from
     * this view. True for a view that opens by itself, and for a page opened from
     * a screen's own control, which that screen resumes when the page closes.
     */
    virtual bool keeps_covered_view_running() const {
        return opens_unasked();
    }

    /**
     * @brief A printer fault's dialog opened over this view, which stays on screen
     *
     * Nothing the user started here may finish by itself behind the fault: drop a step
     * that waits to be sent. NavigationManager calls it on every view on the stack. A
     * fault shown as a panel covers the view instead, which is told Suspended.
     */
    virtual void on_fault_raised() {}

    /// A dialog was pushed while this view is on the stack. NavigationManager calls
    /// it on every view there.
    virtual void on_dialog_opened() {}

    /// The title of the printer fault this view shows, nullptr (the default) for a view
    /// that shows none. While it is on top, an alert with that title would repeat it.
    virtual const char* fault_title() const {
        return nullptr;
    }

    /**
     * @brief Re-apply C++-side content to a freshly rebuilt widget tree
     *
     * rebuild() re-runs setup()/create() and nothing else, so it reproduces
     * exactly what the XML describes. Content a view writes into its widgets
     * afterwards is not in the XML and does not come back on its own: dropdown
     * option lists, imperatively built rows, text set with lv_textarea_set_text,
     * colors applied to a swatch. Views that populate from a separate entry
     * point — a show_for_*(), a click handler — override this to re-apply that
     * content from the state they already hold, and must not re-seed that state
     * (doing so would discard the user's in-progress edits).
     *
     * Nothing is needed here for content bound to a subject: the rebuilt widgets
     * read the subject's current value when they bind. Nothing is needed either
     * for content populated inside create()/setup() or on_activate(), both of
     * which rebuild() already re-runs.
     *
     * Called after the new tree exists and before on_activate(). Dev-only path,
     * reached only via XML hot-reload.
     */
    virtual void repopulate() {}

    /**
     * @brief Get human-readable name for logging
     * @return Panel/overlay name (e.g., "Motion Panel", "Network Settings")
     */
    virtual const char* get_name() const = 0;
};

namespace helix {
/// Whether @p view's content is capped on an ultrawide screen. A view with no
/// lifecycle has declared nothing, so it is capped.
inline bool content_capped(const IPanelLifecycle* view) {
    return !view || !view->uses_full_content_width();
}
} // namespace helix

/**
 * @class ViewLifecycleBase
 * @brief Shared async-lifetime contract for PanelBase and OverlayBase
 *
 * Owns both lifetime guards and the deactivation sequence, so the two bases
 * agree on what deactivation costs a subclass's in-flight work.
 *
 * ## Which guard
 *
 * Every view gets two, and the choice is about what the callback is *for*:
 *
 * - `lifetime_` — the screen. The result only matters while the user is
 *   looking at this view: a fetch that populates visible widgets, a debounced
 *   repaint, an animation step. Dropped on every deactivation but Suspended,
 *   which leaves the view on the stack to wake into;
 *   on_activate() re-arms whatever still matters.
 * - `object_lifetime_` — the object. The view owes the completion to the
 *   machine rather than to the screen: an abort the printer must acknowledge,
 *   a settings write, a power-off handshake. It survives navigation and dies
 *   with the view, so its callbacks must be safe to run off screen — they may
 *   touch members, but must not assume any widget is visible.
 *
 * Reaching for `object_lifetime_` to stop a callback from being cancelled is
 * the wrong reason; reach for it when the work is genuinely not the screen's.
 *
 * ## Deactivation sequence
 *
 * on_deactivate() is final. It calls on_deactivating(reason) — the subclass's
 * one chance to act while its in-flight work is still live — and only then
 * invalidates `lifetime_`, for every reason but Suspended. A subclass that wants to schedule work
 * from inside the hook must park it on `object_lifetime_`, or the invalidation that follows will
 * drop it.
 *
 * @threading Main thread only
 */
// NAMESPACE_OK: joins the global view-lifecycle API (prestonbrown/helixscreen#1516)
class ViewLifecycleBase : public IPanelLifecycle {
  public:
    void on_deactivate(DeactivateReason reason) final {
        suspended_ = reason == DeactivateReason::Suspended;
        on_deactivating(reason);
        // A suspended view is still on the stack and wakes into on_activate():
        // work it started is still the screen's, so its results must land.
        if (!suspended_) {
            lifetime_.invalidate();
        }
        on_view_hidden();
    }

  protected:
    /**
     * @brief React to this view leaving the screen
     *
     * Stop scanning, cancel pending operations, pause timers. Runs before
     * `lifetime_` is invalidated, so anything this hook cancels by hand is
     * still live when it does so.
     *
     * @param reason Why the view is going away
     */
    virtual void on_deactivating(DeactivateReason reason) {
        (void)reason;
    }

    /// @see ViewLifecycleBase class docs — screen-scoped.
    helix::AsyncLifetimeGuard lifetime_;

    /// @see ViewLifecycleBase class docs — object-scoped.
    helix::AsyncLifetimeGuard object_lifetime_;

    /// Behind the screensaver, or a view that opened by itself, now:
    /// deactivated with Suspended and not yet woken. Work that would draw waits for the wake.
    [[nodiscard]] bool suspended() const {
        return suspended_;
    }

    /**
     * @brief Whether this on_activate() ends a Suspended deactivation
     *
     * Call once, from on_activate(): it answers and clears. A wake resumes what
     * the view showed - an in-flight run, a half-filled form, a result - where
     * any other activation may start fresh.
     */
    [[nodiscard]] bool take_wake() {
        return std::exchange(suspended_, false);
    }

  private:
    bool suspended_ = false;

    /**
     * @brief Base-class bookkeeping, after the subclass hook and the invalidate
     *
     * Private so that only PanelBase and OverlayBase implement it: a view
     * overrides on_deactivating() instead, and cannot displace the tracking
     * its own base does here.
     */
    virtual void on_view_hidden() {}
};
