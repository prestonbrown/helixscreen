// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "panel_widget.h"

#include "ui_utils.h"

#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "system/telemetry_manager.h"

#include <spdlog/spdlog.h>

#include <utility>

namespace helix {

PanelWidget::PanelWidget(std::string instance_id)
    : instance_id_(std::move(instance_id)), type_id_(widget_type_id(instance_id_)),
      instance_subjects_(expr_safe_prefix(instance_id_), InstanceSubjects::ExactPrefix{}) {}

std::string PanelWidget::get_component_name() const {
    return widget_component_name(instance_id_);
}

std::vector<const char*> PanelWidget::component_attrs() const {
    std::vector<const char*> attrs;
    if (const char** own = xml_attrs()) {
        for (; *own; ++own)
            attrs.push_back(*own);
    }
    if (!instance_subjects_.empty()) {
        attrs.push_back("inst");
        attrs.push_back(instance_subjects_.prefix().c_str());
    }
    attrs.push_back(nullptr);
    return attrs;
}

PanelWidget::~PanelWidget() {
    unbind_root();
    // The tile tree can outlive this widget: the manager drops non-reused
    // instances after a rebuild, and app shutdown destroys panels before
    // lv_deinit(). Uninstall the delete hook while the object is still valid,
    // or the tree's eventual teardown would call on_root_deleted_event() on
    // freed memory. A null delete_hook_root_ means the tree already died (the
    // hook fired) or detach() removed it — nothing left to uninstall.
    uninstall_delete_hook();
}

void PanelWidget::attach_tile(lv_obj_t* root, lv_obj_t* parent_screen) {
    bind_root(root);
    attach(root, parent_screen);
}

void PanelWidget::detach_tile() {
    detach();
    unbind_root();
}

void PanelWidget::bind_root(lv_obj_t* obj) {
    unbind_root();
    if (!obj) {
        return;
    }
    root_ = obj;
    lv_obj_set_user_data(obj, this);
    // DECLARATIVE_OK: LV_EVENT_DELETE cleanup has no declarative equivalent.
    lv_obj_add_event_cb(obj, on_bound_root_deleted, LV_EVENT_DELETE, this);
}

void PanelWidget::unbind_root() {
    if (!root_ || !lv_is_initialized()) {
        root_ = nullptr;
        return;
    }
    lv_obj_remove_event_cb_with_user_data(root_, on_bound_root_deleted, this);
    if (lv_obj_get_user_data(root_) == this) {
        lv_obj_set_user_data(root_, nullptr);
    }
    root_ = nullptr;
}

// A raw lv_obj_delete() of the tree gives the widget no detach(); the root
// pointer must not outlive it.
void PanelWidget::on_bound_root_deleted(lv_event_t* e) {
    auto* self = static_cast<PanelWidget*>(lv_event_get_user_data(e));
    if (self && lv_event_get_current_target(e) == self->root_) {
        self->root_ = nullptr;
    }
}

void PanelWidget::record_interaction() {
    TelemetryManager::instance().notify_widget_interaction(id());
}

void PanelWidget::install_delete_hook(lv_obj_t* root) {
    if (!root || delete_hook_root_ == root) {
        return;
    }
    // A recycled instance may still hold the hook on the tree it was detached
    // (or re-attached away) from. Take it off there before hooking the new
    // root, or that tree's late deletion would fire into this widget while its
    // pointers name the successor.
    uninstall_delete_hook();

    // The home panel owns this tree; a raw lv_obj_delete() gives the widget no
    // other notice, and the queued observer handlers would run against the
    // freed child pointers on the next drain.
    // DECLARATIVE_OK: LV_EVENT_DELETE cleanup has no declarative equivalent.
    lv_obj_add_event_cb(root, on_root_deleted_event, LV_EVENT_DELETE, this);
    delete_hook_root_ = root;
}

void PanelWidget::uninstall_delete_hook() {
    if (delete_hook_root_ && lv_is_initialized()) {
        lv_obj_remove_event_cb_with_user_data(delete_hook_root_, on_root_deleted_event, this);
    }
    delete_hook_root_ = nullptr;
}

void PanelWidget::on_root_deleted_event(lv_event_t* e) {
    auto* self = static_cast<PanelWidget*>(lv_event_get_user_data(e));
    if (!self) {
        return;
    }
    auto* dying = static_cast<lv_obj_t*>(lv_event_get_current_target(e));

    // Only the tree the hook was installed for matters. install_delete_hook()
    // moves the hook at attach() time, but a tree condemned without a detach
    // (or any future path that swaps roots without going through attach) can
    // still land its late delete event here while the successor's pointers are
    // live — clearing those would blank a live tree. Same staleness skip as
    // PowerPanel's and PrintStatusPanel's hooks.
    if (dying != self->delete_hook_root_) {
        return;
    }

    self->delete_hook_root_ = nullptr;
    self->on_hooked_root_deleted();
}

void PanelWidget::save_widget_config(const nlohmann::json& config) {
    if (panel_id_.empty()) {
        spdlog::warn("[PanelWidget] save_widget_config called with no panel_id set for '{}'", id());
        return;
    }
    auto& mgr = PanelWidgetManager::instance();
    mgr.get_widget_config(panel_id_).set_widget_config(id(), config);
    mgr.note_widget_config_saved();
}

} // namespace helix
