// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "ui_obj_flags.h"

#include "instance_subjects.h"
#include "json_fwd.h"
#include "lvgl/lvgl.h"

#include <functional>
#include <string>
#include <vector>

// NAMESPACE_OK: names the global view base, include/overlay_base.h
class OverlayBase;

namespace helix {

class TileSizing;

/// Marks the root object of a home panel widget tile, set once at the single
/// creation site in PanelWidgetManager::populate_widgets(). A tile is sized by
/// the home grid and scrolled by dragging it, so page-level affordances do not
/// belong anywhere inside one: PageScrollAutoInject cuts its tree walk here
/// rather than descending into a tile's scrollable innards.
///
/// LVGL gives us four user flag bits. Before claiming one, check the ledger:
///   USER_1  free
///   USER_2  ui_utils.h           kEditClickSuppressedFlag, clicks edit mode took
///   USER_3  here                 home panel widget tile
///   USER_4  ui_button            click_sound="false": no tap sound
/// USER_3 deliberately over USER_2: helix-xml's flag_to_enum() maps user_1 and
/// user_2 for <bind_flag_if_*>, so USER_3 is the one XML cannot reach.
constexpr lv_obj_flag_t kPanelWidgetTileFlag = LV_OBJ_FLAG_USER_3;

/// Base class for home widget instances: behavior, sizing and lifecycle hooks.
/// A def with no factory (ams) is created as pure XML with no instance; tiles
/// without a class of their own get a sizing-only TileWidget.
class PanelWidget {
  public:
    virtual ~PanelWidget();

    PanelWidget(const PanelWidget&) = delete;
    PanelWidget& operator=(const PanelWidget&) = delete;

    /// Called BEFORE lv_xml_create() — create and register any LVGL subjects
    /// that XML bindings depend on. Default is no-op.
    virtual void init_subjects() {}

    /// Set per-widget config from PanelWidgetEntry. Called after factory
    /// creation, before get_component_name() and attach().
    virtual void set_config(const nlohmann::json& config) {
        (void)config;
    }

    /// Return the XML component name to use for this widget. Allows widgets
    /// to select different XML layouts based on their config (e.g. carousel
    /// vs stack mode). Default returns "panel_widget_<type id>", one component
    /// for every copy.
    virtual std::string get_component_name() const;

    /// Called after XML obj is created. Wire observers, animators, callbacks.
    /// @param widget_obj  The root lv_obj from lv_xml_create()
    /// @param parent_screen  Screen for lazy overlay creation
    virtual void attach(lv_obj_t* widget_obj, lv_obj_t* parent_screen) = 0;

    /// Called before widget destruction. Clean up observers and state.
    virtual void detach() = 0;

    /// Bind @p root as this widget's tile root, then attach(). Every caller that
    /// hands a widget a tree goes through here, so the root's user_data
    /// back-pointer (what panel_widget_from_event<T> reads) is set before
    /// attach() on every reuse and no widget sets it itself.
    void attach_tile(lv_obj_t* root, lv_obj_t* parent_screen);

    /// detach(), then clear the root binding. Safe when the root was already
    /// deleted out from under the widget.
    void detach_tile();

    /// The tile root between attach_tile() and detach_tile(); null once the tree
    /// is deleted.
    lv_obj_t* root() const {
        return root_;
    }

    /// Called when the owning panel becomes visible.
    virtual void on_activate() {}

    /// Called when the owning panel goes offscreen.
    virtual void on_deactivate() {}

    /// Called when home edit mode ends, after it gave back CLICKABLE to every
    /// object it took it from. A widget that turns its own controls clickable
    /// or not at runtime re-applies that here: a change it made during the
    /// session is overwritten by the restore.
    virtual void on_edit_mode_exited() {}

    /// Called after grid cell placement and whenever the widget is resized.
    /// Widgets can adapt their content layout based on available space.
    /// @param colspan  Grid columns spanned
    /// @param rowspan  Grid rows spanned
    /// @param width_px  Actual pixel width of the widget
    /// @param height_px  Actual pixel height of the widget
    virtual void on_size_changed(int colspan, int rowspan, int width_px, int height_px) {
        (void)colspan;
        (void)rowspan;
        (void)width_px;
        (void)height_px;
    }

    /// Record the granted cell size, then hand it to on_size_changed().
    ///
    /// PanelWidgetManager calls THIS, never on_size_changed() directly. The grid
    /// announces a size once per attach, but a widget whose contents arrive later
    /// -- tools discovered over the network, sensors registering -- rebuilds after
    /// that announcement and has no size to lay the new objects out against. Every
    /// widget that measures needs the last granted size, so the base keeps it
    /// rather than each widget carrying its own copy
    /// (prestonbrown/helixscreen#1490).
    /// Record which home page this tile sits on and whether it covers that whole
    /// page while it is not the main page (cell_fills_extra_page()). The manager
    /// calls this right before every notify_size_changed(), so on_size_changed()
    /// reads the placement it belongs to.
    void set_page_placement(int page_index, bool fills_extra_page) {
        page_index_ = page_index;
        fills_extra_page_ = fills_extra_page;
    }

    void notify_size_changed(int colspan, int rowspan, int width_px, int height_px) {
        granted_colspan_ = colspan;
        granted_rowspan_ = rowspan;
        granted_width_px_ = width_px;
        granted_height_px_ = height_px;
        has_granted_size_ = true;
        on_size_changed(colspan, rowspan, width_px, height_px);
    }

    /// Whether this widget currently has an overlay open (e.g. fullscreen camera).
    /// Gate observer rebuilds must not run while an overlay is open — detach()
    /// would destroy the overlay's LVGL objects mid-display.
    virtual bool has_overlay_open() const {
        return false;
    }

    /// Whether this widget's C++ instance can be reused across rebuilds.
    /// When true, detach() must be lightweight (clear LVGL pointers only),
    /// preserving expensive state like camera streams. The destructor
    /// handles full cleanup. Default: true. Override to return false if
    /// the widget's detach() is irreversible or cannot be re-attached.
    virtual bool supports_reuse() const {
        return true;
    }

    /// Attributes to hand this instance's component at creation, as the flat
    /// nullptr-terminated key/value list lv_xml_create() takes. Returning
    /// nullptr creates the component with no attributes, which is what a widget
    /// that binds nothing per-instance wants.
    ///
    /// This is how a tile's per-instance subject NAMES reach its XML. They must
    /// exist before the component is parsed, so whatever supplies them is
    /// constructed with the widget, not in attach().
    virtual const char** xml_attrs() const {
        return nullptr;
    }

    /// The tile's sizing helper, for widgets that have one. The manager hands
    /// it the created root so the verdict is computed against the box the
    /// content really draws in rather than the tile's outer box.
    virtual TileSizing* tile_sizing() {
        return nullptr;
    }

    /// Whether this widget can render its identifying content in a box of this
    /// size. Edit mode's resize clamp and the load path both ask before
    /// offering a size, and a widget that returns false at a size is never
    /// given it. Default true, so a widget that has not opted in keeps exactly
    /// its registry limits.
    ///
    /// Pixels are the grid's arithmetic extent for the span
    /// (grid_track_extent), not laid-out geometry: the same numbers
    /// on_size_changed() carries, and available before any layout pass runs.
    ///
    /// Must be MONOTONIC. A widget that fits at a size fits at every larger
    /// size on both axes, because the clamp walks outward assuming the first
    /// accepting size is the nearest one.
    virtual bool fits_at(int width_px, int height_px) const {
        (void)width_px;
        (void)height_px;
        return true;
    }

    /// Whether this widget supports configuration in edit mode.
    /// Override to return true to show the configure (gear) button.
    virtual bool has_edit_configure() const {
        return false;
    }

    /// Called when the configure button is pressed in edit mode. Return true
    /// if handled (triggers rebuild). Widgets can toggle display modes, open
    /// config modals, etc.
    virtual bool on_edit_configure() {
        return false;
    }

    /// Edit mode installs this as Configure is pressed: it re-creates the tile from its
    /// saved config, on a later tick. For a tile whose choice is made in its own picker,
    /// after on_edit_configure() has returned.
    void set_rebuild_request(std::function<void()> request) {
        rebuild_request_ = std::move(request);
    }

    /// This tile's settings panel, ready to edit this copy, or nullptr for a tile
    /// configured by on_edit_configure() instead. GridEditMode shows it and keeps
    /// the edit session and its selection until the panel closes, however that
    /// happens. The panel saves each change as it is made
    /// (PanelWidgetManager::save_widget_config). As the home screen comes back the
    /// tile is re-created from the saved config, so a tile owes it nothing more than
    /// set_config() before attach() asks of it anyway, and the panel must not keep a pointer to the
    /// tile.
    virtual OverlayBase* edit_settings_overlay() {
        return nullptr;
    }

    /// This copy's id as the layout stores it: the registry id for the first
    /// copy ("fan"), "<registry id>:<n>" for each later one ("fan:2").
    const char* id() const {
        return instance_id_.c_str();
    }

    /// The registry id this copy was made from (PanelWidgetDef::id): the
    /// instance id up to its ':'.
    const std::string& type_id() const {
        return type_id_;
    }

    /// The attributes the manager hands this copy's component: xml_attrs(),
    /// plus `inst` naming this copy's subject prefix once it publishes any
    /// instance_subjects(). The pointers live as long as this widget does and
    /// its xml_attrs() list stays unchanged.
    std::vector<const char*> component_attrs() const;

    /// Panel ID this widget belongs to. Set by PanelWidgetManager before attach().
    const std::string& panel_id() const {
        return panel_id_;
    }
    void set_panel_id(const std::string& panel_id) {
        panel_id_ = panel_id;
    }

    /// Persist per-widget config through the PanelWidgetManager.
    /// Widgets call this instead of reaching into PanelWidgetManager directly.
    void save_widget_config(const nlohmann::json& config);

  protected:
    /// @p instance_id is the id the factory was handed. Every copy of a widget
    /// is told apart by it, so a factory forwards it unchanged.
    explicit PanelWidget(std::string instance_id);

    /// This copy's own subjects, published as "<prefix>_<suffix>" and bound in
    /// XML as `${inst}_<suffix>` (InstanceSubjects). Add them from the
    /// constructor: the component is parsed before attach().
    InstanceSubjects& instance_subjects() {
        return instance_subjects_;
    }

    /// Call from widget event callbacks to track user interactions for telemetry
    void record_interaction();

    /**
     * @brief Install the raw-delete hook on this widget's tile root.
     *
     * Call from attach() once the root object is known. detach() is called by
     * every CURRENT deletion path before the tree is condemned, but a raw
     * lv_obj_delete() of the home page container (screen teardown) gives the
     * widget no call: the async-guard tokens stay live and the cached child
     * pointers dangle, so the next UpdateQueue drain writes into freed widgets
     * (#776 family — the PowerPanel/PrintStatusPanel LV_EVENT_DELETE hook,
     * lifted into the base so every PanelWidget gets it once).
     *
     * Safe across rebuilds: removes the hook from a previously hooked root
     * first, so a recycled instance never leaves one behind on the tree it was
     * detached from (or re-attached away from).
     */
    void install_delete_hook(lv_obj_t* root);

    /// The cell size the grid last granted. Zero until on_size_changed() has run,
    /// which has_granted_size() distinguishes from a genuine zero.
    bool has_granted_size() const {
        return has_granted_size_;
    }
    int granted_colspan() const {
        return granted_colspan_;
    }
    int granted_rowspan() const {
        return granted_rowspan_;
    }
    int granted_width_px() const {
        return granted_width_px_;
    }
    int granted_height_px() const {
        return granted_height_px_;
    }
    /// The home page the manager last placed this tile on (set_page_placement()).
    int page_index() const {
        return page_index_;
    }
    /// Whether the tile covers a whole page other than the main page.
    bool fills_extra_page() const {
        return fills_extra_page_;
    }

    /// Re-run the layout decision against the last granted size.
    ///
    /// Call at the end of any rebuild that recreates the objects on_size_changed()
    /// lays out; without it those objects keep whatever the XML gave them. A no-op
    /// before the first size arrives, so an early rebuild is harmless. Do not call
    /// it from on_size_changed() itself.
    ///
    /// These accessors serve the REPLAY, and only notify_size_changed() fills
    /// them: an override reached by a direct on_size_changed() call still sees
    /// zeroes here. So an override must work from its own parameters and keep
    /// whatever it needs later in its own members, exactly as ToolSwitcherWidget
    /// does — reading these instead is a silent dependency on which caller you
    /// arrived through.
    void relayout_for_granted_size() {
        if (has_granted_size_) {
            on_size_changed(granted_colspan_, granted_rowspan_, granted_width_px_,
                            granted_height_px_);
        }
    }

    /**
     * @brief Remove the hook installed by install_delete_hook().
     *
     * Call from detach(). The destructor calls it too, so a tile tree that
     * outlives the widget (manager dropping a non-reused instance, app
     * shutdown destroying panels before lv_deinit()) can never fire the hook
     * on freed memory.
     */
    void uninstall_delete_hook();

    /**
     * @brief Override to drop cached child pointers when the tile tree dies
     *        by anything other than detach().
     *
     * Runs inside LVGL's delete event, mid-teardown of the tree: pointer drops
     * and async-guard expiry ONLY. Never reset observers or reparent/clean
     * widgets from here — those need a live tree and a non-delete context
     * (detach() and the destructor still run later on the normal paths).
     * The one exception is a subtree the tile borrowed from an owner that
     * outlives it (FullPageContent::host_deleting()): the event fires before
     * LVGL deletes the children, so handing it back here is what keeps it.
     */
    virtual void on_hooked_root_deleted() {}

  private:
    static void on_root_deleted_event(lv_event_t* e);
    static void on_bound_root_deleted(lv_event_t* e);
    void bind_root(lv_obj_t* obj);
    void unbind_root();

    lv_obj_t* root_ = nullptr;

    /// Where the delete hook is currently installed. Kept separately from any
    /// widget-owned root pointer because those are cleared by paths that
    /// detach the tree before its deferred deletion runs.
    lv_obj_t* delete_hook_root_ = nullptr;

  protected:
    void request_rebuild() {
        if (rebuild_request_) {
            rebuild_request_();
        }
    }

  private:
    std::string instance_id_;
    std::string type_id_;
    InstanceSubjects instance_subjects_;
    std::function<void()> rebuild_request_;
    std::string panel_id_;
    bool has_granted_size_ = false;
    int granted_colspan_ = 0;
    int granted_rowspan_ = 0;
    int granted_width_px_ = 0;
    int granted_height_px_ = 0;
    int page_index_ = 0;
    bool fills_extra_page_ = false;
};

/// Safe recovery of PanelWidget pointer from event callback: the widget bound to
/// the tile that holds the widget that fired. A ui_button in the tile keeps its own
/// user_data, so a tile answers for all its children through its root. A widget
/// outside every tile carries its owner in its own user_data. Returns nullptr if the
/// widget was detached or there is no owner.
template <typename T> T* panel_widget_from_event(lv_event_t* e) {
    auto* obj = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    if (!obj)
        return nullptr;
    for (lv_obj_t* o = obj; o; o = lv_obj_get_parent(o)) {
        if (helix::ui::obj_has_flags(o, kPanelWidgetTileFlag)) {
            return static_cast<T*>(lv_obj_get_user_data(o));
        }
    }
    return static_cast<T*>(lv_obj_get_user_data(obj));
}

} // namespace helix
