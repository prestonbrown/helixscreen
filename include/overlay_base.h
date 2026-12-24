// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file overlay_base.h
 * @brief Abstract base class for overlay panels with lifecycle hooks
 *
 * @pattern Two-phase init (init_subjects -> XML -> callbacks); lifecycle hooks via
 * NavigationManager
 * @threading Main thread only
 *
 * OverlayBase provides lifecycle management for overlay panels:
 * - on_activate() called when overlay becomes visible (slide-in complete)
 * - on_deactivate() called when overlay is being hidden (before slide-out)
 *
 * ## Lifecycle Flow
 *
 * ### Overlay pushed:
 * 1. If first overlay: main panel's on_deactivate() is called
 * 2. If nested: previous overlay's on_deactivate() is called
 * 3. Overlay shows with slide-in animation
 * 4. Overlay's on_activate() is called
 *
 * ### Overlay popped (go_back):
 * 1. Overlay's on_deactivate() is called
 * 2. Slide-out animation plays
 * 3. If returning to main panel: main panel's on_activate() is called
 * 4. If returning to previous overlay: previous overlay's on_activate() is called
 *
 * ## Usage Pattern:
 *
 * A behaviour-free overlay is its name and XML component; show() does the rest
 * (subjects once, callbacks + create on each build, register + push):
 *
 * @code
 * class MyOverlay : public OverlayBase {
 *   public:
 *     const char* get_name() const override { return "My Overlay"; }
 *     const char* xml_component() const override { return "my_overlay"; }
 * };
 * MyOverlay& get_my_overlay() { return helix::lazy_global<MyOverlay>("MyOverlay"); }
 *
 * get_my_overlay().show(parent_screen);
 * @endcode
 *
 * Override init_subjects() for owned subjects, register_callbacks() for XML
 * callbacks, before_show() for per-open work that needs the root, and
 * on_ui_destroyed() to drop cached widgets when the tree is freed on close.
 *
 * @see NetworkSettingsOverlay for reference implementation
 */

#pragma once

#include "ui_widget_ref.h"

#include "full_page_content.h"
#include "helix_type_tag.h"
#include "lvgl/lvgl.h"
#include "panel_lifecycle.h"

#include <spdlog/spdlog.h>

#include <functional>
#include <optional>
#include <string>
// Include for SubjectManager (needed for deinit_subjects_base)
#include "subject_managed_panel.h"

/**
 * @class OverlayBase
 * @brief Abstract base class for overlay panels with lifecycle management
 *
 * Provides shared infrastructure for overlay panels including:
 * - Lifecycle hooks (on_activate/on_deactivating) called by NavigationManager
 * - Two-phase initialization (init_subjects -> create -> register_callbacks)
 * - Async-safe cleanup pattern
 *
 * @implements IPanelLifecycle for NavigationManager dispatch
 * @see ViewLifecycleBase for the two lifetime guards and which one to use
 */
class OverlayBase : public ViewLifecycleBase, public helix::FullPageContent {
  public:
    /**
     * @brief Virtual destructor for proper cleanup
     */
    virtual ~OverlayBase();

    // Non-copyable (unique overlay instances)
    OverlayBase(const OverlayBase&) = delete;
    OverlayBase& operator=(const OverlayBase&) = delete;

    //
    // Core Interface (must implement)
    //

    /**
     * @brief Initialize LVGL subjects for XML data binding
     *
     * Runs BEFORE create() so bindings resolve. show() calls it once and sets
     * subjects_initialized_; the default has nothing to initialize.
     */
    virtual void init_subjects() {}

    /**
     * @brief Create overlay UI
     *
     * Default: create_overlay_from_xml(parent, xml_component()). Override when
     * the overlay passes attributes to lv_xml_create or builds its own rows.
     *
     * @param parent Parent widget to attach overlay to (usually screen)
     * @return Root object of overlay, or nullptr on failure
     *
     * Implementations should store result in overlay_root_.
     */
    virtual lv_obj_t* create(lv_obj_t* parent);

    /**
     * @brief XML component the default create() instantiates
     * @return Component name, or nullptr when the subclass overrides create()
     */
    virtual const char* xml_component() const {
        return nullptr;
    }

    /**
     * @brief Free the widget tree when show()'s overlay is popped
     *
     * The object (subjects, state) survives and the next show() re-creates the
     * tree (#1329, #1246). While memory allows, helix::ui::OverlayRetention
     * keeps the closed tree instead and the next show() pushes it unbuilt, so
     * on_activate() must refresh what the tree shows. An overlay whose widgets must outlive the pop
     * that takes it off the stack returns false and keeps its tree for the session.
     */
    virtual bool destroy_on_close() const {
        return true;
    }

    /**
     * @brief Whether helix::ui::OverlayRetention may keep the closed tree
     *
     * An overlay that seeds per-open state in create() (an editor opened on
     * one item, a wizard's step, a form) returns false, so every open builds
     * a fresh tree. Only consulted while destroy_on_close() is true.
     */
    virtual bool keep_tree_when_closed() const {
        return true;
    }

    /**
     * @brief Open this overlay: the one lazy-create-and-push sequence
     *
     * Initializes subjects once, and on each build registers callbacks (XML
     * callback slots are last-write-wins) and calls create(). Then runs
     * before_show(), registers the lifecycle and pushes. With
     * destroy_on_close(), registers the close callback that frees the tree.
     *
     * For overlays that own their root for the session. An overlay whose
     * object is owned elsewhere and dies with its screen (plugin settings
     * screens) is pushed by its owner, whose close callback deletes it:
     * NavigationManager keeps one close callback per root, so show() refuses a
     * root that already carries someone else's (abort in --test and unit
     * tests, error log in release).
     *
     * @param parent_screen Screen to build on
     * @return false (after a toast) when the root could not be created
     */
    bool show(lv_obj_t* parent_screen);

    /**
     * @brief Build the tree ahead of the first open, as a closed kept tree
     *
     * What show() builds, hidden and unpushed, handed to
     * helix::ui::OverlayRetention so the next show() pushes it without a build.
     * The tree is freed at once when the budget refuses it. For the idle prewarm.
     *
     * @return true when a tree was built and kept; false when one already
     *         exists, the overlay keeps its own tree (destroy_on_close() false)
     *         or opts out (keep_tree_when_closed() false), or the build or the
     *         budget refused
     */
    bool prebuild(lv_obj_t* parent_screen);

    /**
     * @brief Build this overlay's tree inside @p container, off the navigation stack
     *
     * The full-page form of a home widget (prestonbrown/helixscreen#1931) hosts the
     * overlay it would otherwise open: the same create(), callbacks and subjects,
     * parented to the page instead of the screen. The root fills the container, the
     * header's back affordance is disarmed (there is nothing to go back to), and the
     * overlay is activated. Nothing is pushed or registered with NavigationManager.
     *
     * @return false, building nothing, while the overlay's tree already exists (it is
     *         open on the stack, or embedded elsewhere)
     */
    bool embed(lv_obj_t* container) override;

    /**
     * @brief Deactivate and free a tree embed() built; no-op when none is embedded
     */
    void release_embed() override;

    /// The root embed() built, or nullptr.
    lv_obj_t* embedded_root() const override {
        return is_embedded() ? overlay_root_.get() : nullptr;
    }

    /// The tree dies with the page, so only the deactivate and the cleanup are
    /// left: they run on the next tick, unless a page has embedded it again by then.
    void host_deleting() override;

    /// Whether embed() keeps the header bar. An overlay whose header carries
    /// only its title returns false: on a home page the title repeats the tile,
    /// and the page needs the height for the controls under it.
    virtual bool embed_keeps_header() const {
        return true;
    }

    /// Whether the current tree was built by embed().
    bool is_embedded() const {
        return embedded_ && overlay_root_;
    }

    /**
     * @brief Close this overlay through NavigationManager::close_overlay()
     *
     * Pops it when on top, drops it silently when buried, no-op when it is
     * already gone; safe to call whatever the stack looks like.
     */
    void close();

    /**
     * @brief Run @p fn once when the coming open ends, whatever ends it
     *
     * Set before show(). Runs after on_dismissed(), so only for an overlay that
     * frees its tree on close (destroy_on_close()). For the opener, which cannot
     * override on_dismissed(); @p fn outlives nothing by itself, so gate it with
     * the opener's lifetime token. An empty @p fn withdraws it.
     */
    void on_next_dismissal(std::function<void()> fn) {
        next_dismissal_ = std::move(fn);
    }

    /**
     * @brief Put this overlay on top of the navigation stack
     *
     * Re-pushes it when another screen buried it (Print Status opens itself
     * on every print start, over a tuner whose test print it is). A buried
     * overlay is dropped first and pushed again once the navigation manager
     * has let go of it, retrying up to @p attempts_left ticks.
     *
     * @return true when the overlay is on its way back on top (shown, or taken
     *         off the stack to be pushed again), so an on_activate() follows;
     *         false when it already was on top, or the retries ran out
     */
    bool raise_to_top(int attempts_left = kRaiseAttempts);
    static constexpr int kRaiseAttempts = 60;

    /// raise_to_top() has taken this overlay off the stack to push it again
    /// and has neither pushed it nor given up yet: a deactivation now is the
    /// raise, not the user leaving.
    bool raise_in_progress() const {
        return raise_in_progress_;
    }

    /**
     * @brief The open overlay whose widget tree the event's widget sits in
     *
     * XML event callbacks are registered once per process and carry no `this`;
     * this is how they find their overlay. An overlay is open from the create
     * inside show() until its tree is destroyed or cleanup() runs, on top of
     * the stack or buried under another. nullptr when the widget is in no open
     * overlay's tree.
     */
    static OverlayBase* from_event(lv_event_t* e);

    /**
     * @brief from_event(), narrowed to a `T`
     *
     * Exact-type match through kind_tag(): a subclass declares
     * HELIX_KIND_TAG(Self) in its body, or no typed lookup resolves it (the
     * base's tag is helix::kUndeclaredKind, which matches no T, and the
     * mismatch is logged).
     */
    template <typename T> static T* from_event(lv_event_t* e) {
        return static_cast<T*>(from_event_of_kind(e, helix::type_tag<T>()));
    }

    /**
     * @brief This overlay's concrete type as a helix::type_tag<T>() value
     *
     * The RTTI-free stand-in for typeid(*this) that from_event<T>() compares.
     * Declared with HELIX_KIND_TAG(Self); a subclass without it keeps the
     * base's helix::kUndeclaredKind.
     */
    [[nodiscard]] virtual std::size_t kind_tag() const {
        return helix::kUndeclaredKind;
    }

    /**
     * @brief Get human-readable overlay name
     *
     * Used in logging and debugging.
     *
     * @return Overlay name (e.g., "Network Settings")
     */
    const char* get_name() const override = 0;

    //
    // Optional Hooks (override as needed)
    //

    /**
     * @brief Register event callbacks with lv_xml system
     *
     * Called after create() to register XML event callbacks.
     * Default implementation does nothing.
     */
    virtual void register_callbacks() {}

    /**
     * @brief Called when overlay becomes visible
     *
     * Override to start scanning, refresh data, begin animations, etc.
     * Called by NavigationManager after slide-in animation starts.
     * Default implementation sets visible_ = true.
     */
    void on_activate() override;

    /**
     * @brief Rebuild this overlay's widget tree from its XML component
     *
     * Dev-only. Called by NavigationManager after XML hot-reload re-registers
     * a component. Deactivates with DeactivateReason::Rebuild to drop state,
     * calls create() for a new widget, rekeys NavigationManager maps, restores
     * visibility, and schedules async deletion of the old widget. A closed tree
     * kept by OverlayRetention is freed instead, with no deactivation.
     *
     * @return true if rebuilt, false if no current widget, a kept tree was
     *         freed, or create() failed
     */
    bool rebuild() override;

    /**
     * @brief Clean up resources for async-safe destruction
     *
     * Call this before destroying the overlay to handle any pending
     * async callbacks safely. Invalidates BOTH lifetime guards — including
     * object_lifetime_, whose whole point is surviving deactivation — and sets
     * cleanup_called_.
     */
    virtual void cleanup();

    //
    // State Queries
    //

    /**
     * @brief Check if overlay is currently visible
     * @return true if overlay is visible
     */
    bool is_visible() const {
        return visible_;
    }

    /**
     * @brief Check if cleanup has been called
     * @return true if cleanup() was called
     */
    bool cleanup_called() const {
        return cleanup_called_;
    }

    /**
     * @brief Get root overlay widget
     * @return Root widget, or nullptr if not created
     */
    lv_obj_t* get_root() const {
        return overlay_root_;
    }

    /// get_root() under the name OpenInstances<T>::owner_of() reads.
    lv_obj_t* root() const {
        return overlay_root_;
    }

    /**
     * @brief Destroy overlay widget tree to free memory
     *
     * Called by the close callback show() registers when destroy_on_close()
     * is true. Performs:
     * 1. Drains UpdateQueue (process pending deferred callbacks)
     * 2. Unregisters close callback from NavigationManager
     * 3. Unregisters overlay instance from NavigationManager
     * 4. Defers widget-tree deletion via safe_delete_deferred() — sync
     *    deletion inside an overlay close callback corrupts LVGL's global
     *    event list when chained from a UpdateQueue batch (#776, #840)
     * 5. Calls on_ui_destroyed() to null derived class widget pointers
     *    (child widgets are still valid at this point, just hidden and
     *    reparented to top layer; actual deletion runs on the next tick)
     *
     * The overlay object (subjects, state) survives — only the widget tree
     * is destroyed. The next show() re-creates it.
     *
     * @param cached_panel A caller's second copy of the root, nulled too
     */
    void destroy_overlay_ui(lv_obj_t*& cached_panel);

    /// destroy_overlay_ui() for an overlay no caller keeps a second copy of.
    void destroy_overlay_ui() {
        lv_obj_t* no_cache = nullptr;
        destroy_overlay_ui(no_cache);
    }

    /// destroy_overlay_ui() for a closed tree kept for a fast reopen
    /// (helix::ui::OverlayRetention): the teardown stops when the work it
    /// drains has pushed the tree again.
    void release_kept_tree();
    /// Palette key the current tree was built in; empty with no tree.
    const std::string& built_palette() const {
        return built_palette_;
    }

    /// Free the tree now when it is a closed one OverlayRetention keeps, so
    /// another host (a home page, a side band) can build its own.
    /// @return true when a kept tree was freed
    bool drop_kept_tree();

    /**
     * @brief Check if subjects have been initialized
     * @return true if init_subjects() was called
     */
    bool are_subjects_initialized() const {
        return subjects_initialized_;
    }

    /// Runs init_subjects() unless it already ran: what show() does, for code that
    /// needs the subjects before the overlay is shown.
    void ensure_subjects() {
        if (!subjects_initialized_) {
            init_subjects();
            subjects_initialized_ = true;
        }
    }

  protected:
    /**
     * @brief Default constructor (protected - use derived classes)
     */
    OverlayBase() = default;

    /**
     * @brief Create overlay from XML with standard setup
     *
     * Helper method that consolidates common overlay creation boilerplate:
     * - Sets parent_screen_ and resets cleanup_called_
     * - Creates overlay from XML using lv_xml_create()
     * - Applies standard overlay setup (header, content padding)
     * - Hides overlay initially
     *
     * @param parent Parent widget to attach overlay to (usually screen)
     * @param component_name XML component name to create (e.g., "console_panel")
     * @return Root object of overlay, or nullptr on failure
     *
     * @code
     * lv_obj_t* MyOverlay::create(lv_obj_t* parent) {
     *     if (!create_overlay_from_xml(parent, "my_overlay")) {
     *         return nullptr;
     *     }
     *     // Find additional widgets and setup panel-specific state...
     *     return overlay_root_;
     * }
     * @endcode
     */
    lv_obj_t* create_overlay_from_xml(lv_obj_t* parent, const char* component_name);

    //
    // Protected State
    //

    helix::ui::WidgetRef overlay_root_; ///< Root widget of overlay UI
    lv_obj_t* parent_screen_ = nullptr; ///< Parent screen (for overlay setup)
    bool subjects_initialized_ = false; ///< True after init_subjects() called
    bool visible_ = false;              ///< True when overlay is visible
    bool cleanup_called_ = false;       ///< True after cleanup() called
    bool raise_in_progress_ = false;    ///< See raise_in_progress()

    /**
     * @brief Per-open work that needs the root (populate, seed state)
     *
     * show() runs it on every open, after create() and before the push.
     */
    virtual void before_show() {}

    /**
     * @brief Called when a destroy_on_close() overlay leaves the stack
     *
     * Runs from the close callback show() registers, whatever popped the
     * overlay (its own Back, a backdrop tap, another screen's navigation),
     * before the tree is destroyed. An overlay that is shown again while
     * its slide-out is still running stays open, and its next close runs
     * this once.
     *
     * Default implementation does nothing.
     */
    virtual void on_dismissed() {}

    /**
     * @brief Called after widget tree is destroyed by destroy_overlay_ui() or rebuild()
     *
     * Override to null derived-class widget pointers so that create()
     * works correctly when re-invoked. The base overlay_root_ is already
     * nulled before this is called.
     *
     * rebuild() calls it on every layout change, for closed cached overlays
     * too, and create() follows at once: work the view owns (a pending
     * command, a download, queued state) must survive it. rebuilding_tree()
     * tells the two cases apart.
     *
     * Default implementation does nothing.
     */
    virtual void on_ui_destroyed() {}

    /// True while rebuild() tears the tree down to create it again at once.
    [[nodiscard]] bool rebuilding_tree() const {
        return rebuilding_tree_;
    }

    //
    // Subject Init/Deinit Guards
    //

    /**
     * @brief Execute init function with guard against double initialization
     *
     * Wraps the actual subject initialization code with a guard that prevents
     * double initialization and logs appropriately.
     *
     * @tparam Func Callable type (typically lambda)
     * @param init_func Function to execute if not already initialized
     * @return true if initialization was performed, false if already initialized
     *
     * Example:
     * @code
     * void MyOverlay::init_subjects() {
     *     init_subjects_guarded([this]() {
     *         UI_MANAGED_SUBJECT_INT(my_subject_, 0, "my_subject", subjects_);
     *     });
     * }
     * @endcode
     */
    template <typename Func> bool init_subjects_guarded(Func&& init_func) {
        if (subjects_initialized_) {
            spdlog::warn("[{}] init_subjects() called twice - ignoring", get_name());
            return false;
        }
        init_func();
        subjects_initialized_ = true;
        spdlog::debug("[{}] Subjects initialized", get_name());
        return true;
    }

    /**
     * @brief Deinitialize subjects via SubjectManager with guard
     *
     * Checks subjects_initialized_ flag before deinitializing.
     * Resets the flag after cleanup.
     *
     * @param subjects Reference to the overlay's SubjectManager
     *
     * Example:
     * @code
     * void MyOverlay::deinit_subjects() {
     *     deinit_subjects_base(subjects_);
     * }
     * @endcode
     */
    void deinit_subjects_base(SubjectManager& subjects) {
        if (!subjects_initialized_) {
            return;
        }
        subjects.deinit_all();
        subjects_initialized_ = false;
        spdlog::trace("[{}] Subjects deinitialized", get_name());
    }

  private:
    std::function<void()> next_dismissal_; ///< See on_next_dismissal()
    bool rebuilding_tree_ = false;         ///< set by rebuild() around on_ui_destroyed()
    void on_view_hidden() override;
    void report_foreign_close_callback() const;
    /// destroy_overlay_ui() and release_kept_tree(); @p unless_reshown stops the
    /// teardown when its drain pushed the tree again.
    void teardown_tree(lv_obj_t*& cached_panel, bool unless_reshown);
    /// rebuild() of a closed tree kept for a reopen: free it now instead. A closed
    /// overlay is not deactivated again, and its next show() builds at the new layout.
    void drop_closed_tree_for_rebuild();
    /// Records the palette the tree just built by create() was painted in.
    void stamp_built_palette();

    /// from_event() when the overlay's kind_tag() is @p kind, else nullptr.
    static OverlayBase* from_event_of_kind(lv_event_t* e, std::size_t kind);

    /// The root show() last pushed, and a handle LVGL nulls when it is deleted:
    /// a root freed with its screen still reads non-null in overlay_root_.
    lv_obj_t* shown_root_ = nullptr;
    helix::ui::WidgetRef shown_root_ref_;

    /// Palette key of the tree in overlay_root_ (active_palette_key() at its build).
    std::string built_palette_;

    /// The tree was built by embed(); show() releases it before building its own.
    bool embedded_ = false;
    /// parent_screen_ as it was before embed() pointed it at the host container.
    helix::ui::WidgetRef screen_before_embed_;

    /// Expires only with this object: destroy_overlay_ui() hands it to
    /// teardown_overlay_ui() as the owner that must outlive its drain.
    helix::AsyncLifetimeGuard teardown_owner_;
};

/**
 * @namespace helix::ui
 * @brief Shared overlay teardown sequence
 */
namespace helix::ui {

/**
 * @enum TeardownDelete
 * @brief How teardown_overlay_ui() frees the widget tree
 */
enum class TeardownDelete {
    /**
     * Reparent the root to the top layer and async-delete it. The plain
     * overlay path: the root carries no grid/flex layout of its own, so a
     * racing ancestor relayout cannot corrupt anything.
     */
    Deferred,

    /**
     * Detach the root into a hidden, layout-less condemned container first,
     * then async-delete. For roots containing grid/flex layouts whose
     * grid_update/flex_update must be structurally unable to race teardown
     * (#983) — detaching off-tree makes an ancestor relayout of the original
     * parent incapable of iterating the doomed subtree.
     */
    DetachSubtree,
};

/**
 * @struct TeardownHooks
 * @brief The two owner callbacks teardown_overlay_ui() runs, named at the
 *        call site
 *
 * The slots differ only in when they run relative to the free, and that
 * difference is the whole point: a hook that drops widgets the subtree owns
 * has to run while the tree is still attached. Putting it in the other slot
 * reaches into an already-condemned subtree (#776/#983) and is the same type,
 * so build through before()/after() and the slot is spelled where the hook
 * is written.
 */
struct TeardownHooks {
    /// Step 4 — every pointer still valid, tree still attached.
    std::function<void()> before_delete;
    /// Step 7 — free already queued; tree hidden and off-tree but still alive.
    std::function<void()> after_delete;
    /// The object @p root lives in. It must outlive the step-1 drain: the
    /// teardown keeps writing through @p root and runs the hooks after it. An
    /// owner freed by the drain is a UI contract breach, and the teardown stops
    /// there. Every OverlayBase passes its own (destroy_overlay_ui()), which
    /// covers the heap-owned ones such as PluginSettingsOverlay, held by
    /// PluginHost.
    std::optional<helix::LifetimeToken> owner{};
    /// Asked right after the step-1 drain: true stops the teardown and keeps the
    /// tree. A drop of a hidden tree passes one, since the drained work can open
    /// the tree again.
    std::function<bool()> keep_after_drain{};

    static TeardownHooks before(std::function<void()> fn) {
        return {std::move(fn), nullptr};
    }
    static TeardownHooks after(std::function<void()> fn) {
        return {nullptr, std::move(fn)};
    }
};

/**
 * @brief The one overlay teardown sequence — drain, unregister, breadcrumb,
 *        owner hooks, deferred free, pointer null-out
 *
 * OverlayBase::destroy_overlay_ui() and the AMS destroy_*_panel_ui() sites
 * all run this sequence; a site differs only in its delete strategy and in
 * which owner hooks it needs, never in the sequence itself. Re-implementing
 * it per site is how the copies drift.
 *
 * Performs, in order:
 * 1. Drains the UpdateQueue under a scoped freeze while all pointers are
 *    still valid (observe<int> callbacks capture raw panel pointers), and
 *    stops there when that drain tore the same root down (leaving @p root
 *    null, or pointing at a tree re-created after it)
 * 2. Unregisters the close callback and overlay instance from
 *    NavigationManager (before deletion, so a manual destroy while the panel
 *    is still stacked cannot double-invoke)
 * 3. Breadcrumbs "ovrl_dst" so crashes in the close path can be pinned to
 *    the overlay being torn down
 * 4. Runs hooks.before_delete while every pointer is still valid AND the tree
 *    is still attached — owners whose sub-objects own widgets in the subtree
 *    (AMS sidebars, context menus, modals) drop them here
 * 5. Deletes per @p how (both strategies defer the actual free — sync
 *    deletion inside an overlay close callback corrupts LVGL's global event
 *    list when chained from an UpdateQueue batch, #776/#840)
 * 6. Nulls @p root, and @p cached_panel when the caller passed one (it may
 *    point at @p root itself)
 * 7. Runs hooks.after_delete — the widget tree is still alive (hidden,
 *    off-tree) until the async tick, so owners can null child-widget
 *    pointers that must stay dereferenceable during teardown
 *
 * The owner object (subjects, state) survives — only the widget tree is
 * destroyed; the next open re-creates it.
 *
 * The owner must outlive the step-1 drain: @p root and the hooks point into it.
 * An owner that passes TeardownHooks::owner is checked after the drain. The AMS
 * panel teardowns pass none: their roots live in file statics and their hooks
 * look the panel up again, so no drain can free what they write through.
 *
 * @param root Root widget to tear down; nulled on return
 * @param owner_name Logged and breadcrumbed owner name
 * @param how Delete strategy (see TeardownDelete)
 * @param cached_panel Caller's cached copy of the root, nulled on return;
 *                     null when the caller keeps no second copy, and may
 *                     point at @p root itself
 * @param hooks Owner hooks for steps 4 and 7 (either may be empty)
 * @return true if a teardown happened; false when @p root was null, or a
 *         teardown the drain ran completed it first (no hooks run here in
 *         either case)
 */
bool teardown_overlay_ui(WidgetRef& root, const char* owner_name, TeardownDelete how,
                         lv_obj_t** cached_panel = nullptr, TeardownHooks hooks = {});

} // namespace helix::ui
