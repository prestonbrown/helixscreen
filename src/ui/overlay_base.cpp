// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "overlay_base.h"

#include "ui_nav.h"
#include "ui_nav_backdrop.h"
#include "ui_nav_manager.h"
#include "ui_next_tick.h"
#include "ui_open_instances.h"
#include "ui_overlay_open_trace.h"
#include "ui_panel_common.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"
#include "ui_work_counter.h"

#include "core/update_queue.h"
#include "overlay_retention.h"
#include "system/crash_handler.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <string>
#include <utility>

namespace {

/// Every overlay with a widget tree, for from_event(). Never freed: an overlay
/// destroyed on the static-destruction path still removes itself here.
helix::ui::OpenInstances<OverlayBase>& open_overlays() {
    static auto* overlays = new helix::ui::OpenInstances<OverlayBase>();
    return *overlays;
}

} // namespace

OverlayBase* OverlayBase::from_event(lv_event_t* e) {
    if (!e) {
        return nullptr;
    }
    // Children stay clickable through a slide-out, and a callback must not act on an
    // overlay that has already run its deactivate hooks.
    OverlayBase* overlay = open_overlays().owner_of(lv_event_get_current_target_obj(e));
    return overlay && overlay->is_visible() ? overlay : nullptr;
}

OverlayBase* OverlayBase::from_event_of_kind(lv_event_t* e, std::size_t kind) {
    OverlayBase* overlay = from_event(e);
    if (!overlay) {
        return nullptr;
    }
    if (overlay->kind_tag() == helix::kUndeclaredKind) {
        spdlog::warn("[OverlayBase] from_event<T>: '{}' declares no kind (HELIX_KIND_TAG), so "
                     "no typed lookup can resolve it",
                     overlay->get_name());
        return nullptr;
    }
    return overlay->kind_tag() == kind ? overlay : nullptr;
}

OverlayBase::~OverlayBase() {
    open_overlays().remove(this);
    helix::ui::OverlayRetention::instance().forget(this);

    // Fallback unregister in case cleanup() wasn't called. A no-op once
    // NavigationManager is destroyed (static destruction order at shutdown).
    if (overlay_root_) {
        helix::nav::unregister_overlay(overlay_root_);
    }

    // During destroy_all() the widget must NOT be deleted here: deletion is
    // forbidden inside that window because LV_EVENT_DELETE would fire into the
    // half-destroyed panel set. Hand the root to the registry so destroy_all()'s
    // caller can free it once the window closes - on a printer switch nothing
    // else ever would, and the widget would stay a hidden screen child for the
    // rest of the session. No-op outside the window (destroy_overlay_ui() and
    // rebuilds own the widget there).
    if (overlay_root_ && !StaticPanelRegistry::is_destroyed()) {
        StaticPanelRegistry::instance().record_orphaned_widget(overlay_root_);
    }

    // Guard against Static Destruction Order Fiasco: spdlog may already be
    // destroyed if this overlay wasn't registered with StaticPanelRegistry.
    if (!NavigationManager::is_destroyed()) {
        spdlog::trace("[OverlayBase] Destroyed");
    }
}

void OverlayBase::on_activate() {
    spdlog::trace("[OverlayBase] on_activate() - {}", get_name());
    visible_ = true;
}

void OverlayBase::on_view_hidden() {
    spdlog::trace("[OverlayBase] deactivated - {}", get_name());
    visible_ = false;
}

void OverlayBase::cleanup() {
    spdlog::trace("[OverlayBase] cleanup() - {}", get_name());
    open_overlays().remove(this);
    helix::ui::OverlayRetention::instance().forget(this);
    lifetime_.invalidate();
    object_lifetime_.invalidate();
    cleanup_called_ = true;
    visible_ = false;
}

lv_obj_t* OverlayBase::create(lv_obj_t* parent) {
    const char* component = xml_component();
    if (!component) {
        spdlog::error("[{}] create(): no xml_component() and no create() override", get_name());
        return nullptr;
    }
    return create_overlay_from_xml(parent, component);
}

bool OverlayBase::show(lv_obj_t* parent_screen) {
    const auto requested_at = std::chrono::steady_clock::now();
    const helix::ui::UiWorkSample work_at_request =
        helix::ui::sample_ui_work(lv_display_get_default());
    // One tree at a time: a page hosting this overlay gives it up, and builds it
    // again the next time that page is shown.
    release_embed();
    if (parent_screen) {
        parent_screen_ = parent_screen;
    }
    ensure_subjects();

    auto& nav = NavigationManager::instance();

    // The tree this object last pushed was deleted out from under it (its
    // screen went away): the owner never heard, so its child pointers are stale.
    if (shown_root_ && !shown_root_ref_ && !overlay_root_) {
        spdlog::debug("[{}] shown root was deleted externally - re-creating", get_name());
        shown_root_ = nullptr;
        helix::ui::OverlayRetention::instance().forget(this);
        on_ui_destroyed();
    }
    // A kept tree is in use again: it leaves the kept set and is pushed as it is.
    helix::ui::OverlayRetention::instance().forget(this);

    const bool builds_tree = !overlay_root_;
    if (builds_tree) {
        register_callbacks(); // every create: XML callback slots are last-write-wins
        lv_obj_t* root = parent_screen_ ? create(parent_screen_) : nullptr;
        if (!root) {
            spdlog::error("[{}] Failed to create overlay", get_name());
            ToastManager::instance().show(
                ToastSeverity::ERROR, (std::string("Failed to open ") + get_name()).c_str(), 2000);
            return false;
        }
        overlay_root_ = root;
        stamp_built_palette();
        open_overlays().add(this);
        if (destroy_on_close() && nav.has_overlay_close_callback(overlay_root_)) {
            report_foreign_close_callback();
        }
    } else if (!destroy_on_close() && nav.has_overlay_close_callback(overlay_root_)) {
        report_foreign_close_callback();
    }
    // Close callbacks fire once, so a kept tree shown again arms its own. One
    // still pending is this overlay's, from an open whose slide-out is running.
    if (destroy_on_close() && !nav.has_overlay_close_callback(overlay_root_)) {
        helix::nav::on_close(overlay_root_, [this, tok = object_lifetime_.token()] {
            if (tok.expired()) {
                return;
            }
            on_dismissed();
            if (auto notify = std::exchange(next_dismissal_, nullptr)) {
                notify();
            }
            if (!helix::ui::OverlayRetention::instance().retain_closed(*this)) {
                destroy_overlay_ui();
            }
        });
    }

    shown_root_ = overlay_root_;
    shown_root_ref_ = overlay_root_.get();
    before_show();
    helix::nav::register_overlay(overlay_root_, this);
    const uint32_t sync_refreshes =
        helix::ui::ui_work_between(work_at_request, helix::ui::sample_ui_work_counters())
            .sync_refreshes;
    helix::nav::overlay_open_requested(overlay_root_, get_name(), builds_tree, requested_at,
                                       work_at_request, sync_refreshes);
    helix::nav::push_overlay(overlay_root_);
    return true;
}

bool OverlayBase::prebuild(lv_obj_t* parent_screen) {
    if (overlay_root_ || !destroy_on_close() || !keep_tree_when_closed() || !parent_screen) {
        return false;
    }
    auto& retention = helix::ui::OverlayRetention::instance();
    if (!retention.current_budget().allows_any()) {
        return false;
    }
    parent_screen_ = parent_screen;
    ensure_subjects();
    register_callbacks(); // XML callback slots are last-write-wins
    lv_obj_t* root = create(parent_screen_);
    if (!root) {
        spdlog::warn("[{}] prebuild: create() failed", get_name());
        return false;
    }
    overlay_root_ = root;
    stamp_built_palette();
    open_overlays().add(this);
    // Registered as a closed tree is, so a layout rebuild frees it.
    helix::nav::register_overlay(overlay_root_, this);
    if (!retention.retain_closed(*this)) {
        destroy_overlay_ui();
        return false;
    }
    spdlog::debug("[{}] prebuilt for its first open", get_name());
    return true;
}

bool OverlayBase::embed(lv_obj_t* container) {
    if (!container) {
        return false;
    }
    // A closed tree kept for a fast reopen gives way to the page.
    drop_kept_tree();
    if (overlay_root_) {
        spdlog::debug("[{}] embed refused: its tree is built ({})", get_name(),
                      embedded_ ? "embedded" : "on the stack");
        return false;
    }
    if (!subjects_initialized_) {
        init_subjects();
        subjects_initialized_ = true;
    }
    screen_before_embed_ = parent_screen_;
    register_callbacks(); // XML callback slots are last-write-wins
    lv_obj_t* root = create(container);
    // create() points parent_screen_ at its parent. Anything the overlay opens from
    // here (keypads, modals) belongs on the screen, not clipped inside the page.
    parent_screen_ = screen_before_embed_ ? screen_before_embed_.get() : lv_screen_active();
    if (!root) {
        spdlog::error("[{}] embed: create() failed", get_name());
        return false;
    }
    overlay_root_ = root;
    embedded_ = true;
    open_overlays().add(this);

    // The root is authored as a screen-anchored overlay; in a page it fills its host.
    lv_obj_set_align(root, LV_ALIGN_TOP_LEFT); // DECLARATIVE_OK: overlay root reused in a page host
    lv_obj_set_pos(root, 0, 0);                // DECLARATIVE_OK: overlay root reused in a page host
    lv_obj_set_size(root, LV_PCT(100),
                    LV_PCT(100));   // DECLARATIVE_OK: overlay root reused in a page host
    lv_obj_set_hidden(root, false); // DECLARATIVE_OK: create() builds every overlay hidden
    if (!embed_keeps_header()) {
        if (lv_obj_t* header = lv_obj_find_by_name(root, "overlay_header")) {
            lv_obj_set_hidden(header, true); // DECLARATIVE_OK: a page drops a title-only header
        }
    }
    if (lv_obj_t* back = lv_obj_find_by_name(root, "back_button")) {
        lv_obj_set_clickable(back, false); // DECLARATIVE_OK: a page has no back
        if (lv_obj_t* icon = lv_obj_find_by_name(back, "back_icon")) {
            lv_obj_set_hidden(icon, true); // DECLARATIVE_OK: a page has no back
        }
    }
    spdlog::debug("[{}] embedded in a page host", get_name());
    on_activate();
    return true;
}

void OverlayBase::release_embed() {
    if (!embedded_) {
        return;
    }
    embedded_ = false;
    on_deactivate(DeactivateReason::NavigateAway);
    if (overlay_root_) {
        destroy_overlay_ui();
    } else {
        // The host deleted the tree with its page: drop what pointed into it.
        open_overlays().remove(this);
        on_ui_destroyed();
    }
    spdlog::debug("[{}] released its page host", get_name());
}

void OverlayBase::host_deleting() {
    // A tree embedded again before the tick is someone else's to release.
    helix::ui::run_next_tick(object_lifetime_.token(), [this]() {
        if (!is_embedded()) {
            release_embed();
        }
    });
}

void OverlayBase::report_foreign_close_callback() const {
    std::string msg = std::string("[") + get_name() +
                      "] show() on a root that carries another owner's close callback; an "
                      "owner-held overlay is pushed by its owner, not show()";
    helix::ui::report_ui_contract_breach(msg.c_str());
}

void OverlayBase::close() {
    if (overlay_root_) {
        helix::nav::close_overlay(overlay_root_);
    }
}

bool OverlayBase::raise_to_top(int attempts_left) {
    lv_obj_t* root = get_root();
    if (root && helix::nav::is_on_top(root)) {
        raise_in_progress_ = false;
        return false;
    }
    if (root && helix::nav::is_in_stack(root)) {
        if (attempts_left <= 0) {
            // The chain gives up: whatever deactivates this overlay from now on
            // is not the raise.
            raise_in_progress_ = false;
            return false;
        }
        raise_in_progress_ = true;
        close();
        object_lifetime_.defer("OverlayBase::raise_to_top",
                               [this, attempts_left]() { raise_to_top(attempts_left - 1); });
        return true;
    }
    raise_in_progress_ = false;
    show(lv_screen_active());
    return true;
}

bool OverlayBase::drop_kept_tree() {
    if (!overlay_root_ || !helix::ui::OverlayRetention::instance().is_retained(this)) {
        return false;
    }
    destroy_overlay_ui();
    return true;
}

void OverlayBase::destroy_overlay_ui(lv_obj_t*& cached_panel) {
    teardown_tree(cached_panel, false);
}

void OverlayBase::release_kept_tree() {
    lv_obj_t* no_cache = nullptr;
    teardown_tree(no_cache, true);
}

void OverlayBase::teardown_tree(lv_obj_t*& cached_panel, bool unless_reshown) {
    helix::ui::OverlayRetention::instance().forget(this);
    auto hooks = helix::ui::TeardownHooks::after([this]() {
        shown_root_ = nullptr;
        shown_root_ref_ = nullptr;
        open_overlays().remove(this);
        on_ui_destroyed();
    });
    hooks.owner = teardown_owner_.token();
    if (unless_reshown) {
        // An open drained here has only queued its push: is_open() counts that.
        hooks.keep_after_drain = [this]() {
            return overlay_root_ && helix::nav::is_open(overlay_root_);
        };
    }
    helix::ui::teardown_overlay_ui(overlay_root_, get_name(), helix::ui::TeardownDelete::Deferred,
                                   &cached_panel, std::move(hooks));
}

bool helix::ui::teardown_overlay_ui(WidgetRef& root, const char* owner_name, TeardownDelete how,
                                    lv_obj_t** cached_panel, TeardownHooks hooks) {
    if (!root) {
        return false;
    }

    spdlog::info("[{}] Destroying overlay UI to free memory", owner_name);

    // Drain deferred observer callbacks while all pointers are still valid.
    // observe<int> queues lambdas via queue_update() that capture raw
    // panel pointers. Processing them here prevents use-after-free.
    lv_obj_t* const doomed = root;
    auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze();
    helix::ui::UpdateQueue::instance().drain();
    if (hooks.owner && hooks.owner->expired()) {
        // root and the hooks point into the freed owner.
        const std::string msg = std::string("[") + owner_name +
                                "] overlay owner freed by work its own teardown drained; the "
                                "teardown stops";
        helix::ui::report_ui_contract_breach(msg.c_str());
        return false;
    }
    // The drained work can include a close callback that tore this overlay
    // down already, and an open that built a fresh tree into `root` after it.
    // That teardown ran the hooks; this one must neither run them again nor
    // delete the fresh tree.
    if (root != doomed) {
        return false;
    }
    if (hooks.keep_after_drain && hooks.keep_after_drain()) {
        return false;
    }

    // Unregister from NavigationManager before deleting the widget. Doing it
    // first also prevents double-invocation when destroy is called manually
    // while the panel is still in the overlay stack.
    helix::nav::clear_on_close(root);
    helix::nav::unregister_overlay(root);

    // Breadcrumb the destroy so crashes in the close path can be pinned to
    // which overlay was being torn down. Pairs with the "overlay+" crumb on
    // push.
    crash_handler::breadcrumb::note("ovrl_dst", owner_name);

    // Owner hook while every pointer is still valid and the tree is still
    // attached — owners whose sub-objects own widgets in this subtree (AMS
    // sidebars, context menus, modals) drop them here.
    if (hooks.before_delete) {
        hooks.before_delete();
    }

    if (how == TeardownDelete::DetachSubtree) {
        // Takes a raw pointer and does not null its argument — the null-out
        // below covers both strategies.
        helix::ui::safe_delete_subtree(root);
    } else if (StaticPanelRegistry::is_destroying_all()) {
        // Reached from a registry destroy callback: deletion is forbidden in
        // the window and safe_delete_deferred() would null silently without
        // deleting, leaving the widget allocated as a hidden screen child for
        // the rest of the session. Hand it to destroy_all()'s caller instead;
        // the null-out below covers the pointers.
        StaticPanelRegistry::instance().record_orphaned_widget(root);
    } else {
        // Sync `safe_delete` is banned in overlay close callbacks
        // (ui_utils.h) — multiple sync deletions in the same UpdateQueue
        // batch corrupt LVGL's global event list (#776, #190, #80, #840).
        // This runs as a close callback on memory-constrained devices via
        // register_overlay_close_callback(), so deferral is mandatory.
        helix::ui::safe_delete_deferred(root);
    }
    root = nullptr;
    if (cached_panel) {
        *cached_panel = nullptr;
    }

    // The widget tree is still alive (hidden, off-tree) until the async tick
    // frees it, so the owner can null child-widget pointers that must stay
    // dereferenceable during teardown.
    if (hooks.after_delete) {
        hooks.after_delete();
    }
    return true;
}

lv_obj_t* OverlayBase::create_overlay_from_xml(lv_obj_t* parent, const char* component_name) {
    if (!parent) {
        spdlog::error("[{}] Cannot create: null parent", get_name());
        return nullptr;
    }

    spdlog::debug("[{}] Creating overlay from XML", get_name());

    parent_screen_ = parent;
    cleanup_called_ = false;

    overlay_root_ = helix::ui::create_xml_hidden(parent, component_name);
    if (!overlay_root_) {
        spdlog::error("[{}] Failed to create from XML", get_name());
        return nullptr;
    }

    ui_overlay_panel_setup_standard(overlay_root_, parent_screen_, "overlay_header",
                                    "overlay_content");

    return overlay_root_;
}

void OverlayBase::stamp_built_palette() {
    built_palette_ = helix::ui::active_palette_key();
}

void OverlayBase::drop_closed_tree_for_rebuild() {
    spdlog::debug("[OverlayBase::rebuild] {} — closed tree kept for a reopen is freed", get_name());
    helix::ui::OverlayRetention::instance().forget(this);
    lv_obj_t* old_root = overlay_root_;
    overlay_root_ = nullptr;
    helix::nav::clear_on_close(old_root);
    helix::nav::unregister_overlay(old_root);
    crash_handler::breadcrumb::note("ovrl_dst", get_name());
    // Deleted now and detached first, as rebuild() deletes an open tree: the
    // component's styles may already be freed, and the views rebuilt after this
    // one lay out the same screen.
    helix::ui::reset_input_within(old_root);
    helix::ui::safe_delete_subtree(old_root);
    shown_root_ = nullptr;
    shown_root_ref_ = nullptr;
    open_overlays().remove(this);
    on_ui_destroyed();
}

bool OverlayBase::rebuild() {
    if (!overlay_root_ || !parent_screen_) {
        spdlog::debug("[OverlayBase::rebuild] {} — no widget, skipping", get_name());
        return false;
    }

    if (helix::ui::OverlayRetention::instance().is_retained(this)) {
        drop_closed_tree_for_rebuild();
        return false;
    }

    spdlog::info("[OverlayBase::rebuild] {} — tearing down and re-creating", get_name());

    bool was_visible = visible_;

    on_deactivate(DeactivateReason::Rebuild); // invalidates lifetime_, clears visible_

    lv_obj_t* old_root = overlay_root_;
    overlay_root_ = nullptr;

    // Condemn the old subtree BEFORE create(). The component was just
    // re-registered, and lv_xml_component_unregister() freed every lv_style_t
    // in the old scope — styles the old widgets still reference. Building the
    // replacement on the same screen triggers a layout pass that would walk the
    // old subtree and dereference them. safe_delete_subtree() detaches it
    // synchronously into an off-tree, layout-less container first.
    //
    // Restoring the old widget on failure is therefore not an option: its
    // styles are already gone.
    //
    // A finger held on the old tree would otherwise release onto a widget that
    // is gone, or drag a scroll owned by it.
    helix::ui::reset_input_within(old_root);
    helix::ui::safe_delete_subtree(old_root);
    // Every widget pointer the subclass cached lived in that tree.
    rebuilding_tree_ = true;
    on_ui_destroyed();
    rebuilding_tree_ = false;

    lv_obj_t* new_root = create(parent_screen_);
    if (!new_root) {
        spdlog::error("[OverlayBase::rebuild] {} — create() returned null; overlay is now gone, "
                      "restart to recover",
                      get_name());
        return false;
    }

    // create() sets overlay_root_ internally; some implementations also call
    // register_callbacks() — let them manage their own wiring.
    overlay_root_ = new_root;
    stamp_built_palette();

    if (was_visible) {
        lv_obj_set_hidden(new_root, false);
    } else {
        lv_obj_set_hidden(new_root, true);
    }

    NavigationManager::instance().rekey_overlay_widget(old_root, new_root);

    // create() reproduces the XML; anything this overlay populated into the old
    // tree from a separate entry point has to be re-applied by hand.
    repopulate();

    if (was_visible) {
        on_activate();
    }
    return true;
}
