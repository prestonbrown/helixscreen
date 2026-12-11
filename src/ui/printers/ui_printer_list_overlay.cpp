// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_printer_list_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_change_host_modal.h"
#include "ui_event_safety.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_nav_printer_badge.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "config.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <functional>

namespace helix::ui {

namespace {

/// A row's display name, as a subject the row owns: a user-chosen name may
/// begin with '#', which a component prop would resolve as a constant.
struct PrinterRowName {
    char buf[128];
    helix::Subject subject{};

    explicit PrinterRowName(const std::string& name) {
        std::snprintf(buf, sizeof(buf), "%s", name.c_str());
        subject.init_string(buf, nullptr, sizeof(buf), buf);
    }
    ~PrinterRowName() {
        subject.reset();
    }
    PrinterRowName(const PrinterRowName&) = delete;
    PrinterRowName& operator=(const PrinterRowName&) = delete;
};

void free_row_name_cb(lv_event_t* e) {
    delete static_cast<PrinterRowName*>(lv_event_get_user_data(e));
}

/// Walk up the parent chain to find the printer_list_item row.
/// The row is the child of "printer_list_container" and has the printer ID as its name.
std::string find_printer_id_from_event(lv_event_t* e) {
    auto* target = static_cast<lv_obj_t*>(lv_event_get_current_target(e));
    lv_obj_t* obj = target;
    while (obj) {
        lv_obj_t* parent = lv_obj_get_parent(obj);
        if (parent) {
            const char* parent_name = lv_obj_get_name(parent);
            if (parent_name && std::string_view(parent_name) == "printer_list_container") {
                const char* row_name = lv_obj_get_name(obj);
                if (row_name && row_name[0] != '\0') {
                    return std::string(row_name);
                }
            }
        }
        obj = parent;
    }
    return {};
}

/// Closes the Printers list, then runs `next`. go_back() queues the pop, and the pop hides
/// every stray child of the screen; queued behind it, whatever `next` opens (a switch
/// confirmation, the add-printer modal) arrives after that sweep instead of being hidden by it.
void close_list_then(const char* tag, std::function<void()> next) {
    queue_update(tag, [tag, next = std::move(next)]() mutable { // QUEUE_TAG_OK: caller's literal
        helix::nav::go_back();
        queue_update(tag, std::move(next)); // QUEUE_TAG_OK: caller's literal
    });
}

} // namespace

// =============================================================================
// Callback Registration
// =============================================================================

void PrinterListOverlay::register_callbacks() {
    register_xml_callbacks({
        {"printer_list_add_cb",
         [](lv_event_t*) { get_printer_list_overlay().handle_add_printer(); }},
        {"printer_list_row_cb",
         [](lv_event_t* e) {
             std::string id = find_printer_id_from_event(e);
             if (id.empty()) {
                 spdlog::warn("[PrinterListOverlay] Row click with no printer ID");
                 return;
             }
             get_printer_list_overlay().handle_switch_printer(id);
         }},
        {"printer_list_delete_cb",
         [](lv_event_t* e) {
             std::string id = find_printer_id_from_event(e);
             if (id.empty()) {
                 spdlog::warn("[PrinterListOverlay] Delete click with no printer ID");
                 return;
             }
             get_printer_list_overlay().handle_delete_printer(id);
         }},
        {"on_start_on_dashboard_changed",
         [](lv_event_t* e) {
             SettingsManager::instance().set_start_on_dashboard(event_checked(e));
         }},
        {"on_printer_switcher_changed",
         [](lv_event_t* e) {
             bool enabled = event_checked(e);
             spdlog::info("[PrinterListOverlay] Printer switcher toggled: {}",
                          enabled ? "ON" : "OFF");
             SettingsManager::instance().set_show_printer_switcher(enabled);
         }},
    });
}

// =============================================================================
// Lifecycle
// =============================================================================

void PrinterListOverlay::on_activate() {
    OverlayBase::on_activate();

    populate_printer_list();
}

// =============================================================================
// Printer List Population
// =============================================================================

void PrinterListOverlay::populate_printer_list() {
    auto* cfg = Config::get_instance();

    auto printer_ids = cfg->get_printer_ids();
    auto active_id = cfg->get_active_printer_id();

    lv_obj_t* container = find_required(overlay_root_, "printer_list_container", get_name());
    if (!container) {
        return;
    }

    // Resetting the observer drops its queued callbacks, the only queued work
    // that reaches the rows, so the clean below needs no drain.
    active_dot_observer_.reset();
    active_dot_.reset();
    helix::ui::safe_clean_children(container);

    for (const auto& id : printer_ids) {
        bool is_active = (id == active_id);
        std::string name = cfg->get_printer_display_name(id, id);

        // Create row from XML component: the active row shows its check and
        // connection dot, and every row offers Delete while there is more than one.
        const char* attrs[] = {"active", is_active ? "1" : "0", "deletable",
                               printer_ids.size() > 1 ? "1" : "0", nullptr};
        auto* row = static_cast<lv_obj_t*>(lv_xml_create(container, "printer_list_item", attrs));
        if (!row) {
            spdlog::warn("[{}] Failed to create printer_list_item for '{}'", get_name(), id);
            continue;
        }

        lv_obj_set_name(row, id.c_str());

        if (lv_obj_t* name_label = find_required(row, "printer_name", get_name())) {
            auto* row_name = new PrinterRowName(name);
            lv_obj_add_event_cb(row, free_row_name_cb, LV_EVENT_DELETE, row_name);
            lv_label_bind_text(name_label, &row_name->subject, nullptr);
        }

        // Mark active printer with checked state (triggers left border accent style)
        if (is_active) {
            lv_obj_add_state(row, LV_STATE_CHECKED);
            lv_obj_t* dot = find_required(row, "connection_dot", get_name());
            if (dot) {
                active_dot_ = dot;
                active_dot_observer_ = observe<int>(
                    get_printer_state().network_state().get_printer_connection_state_subject(),
                    this,
                    [](PrinterListOverlay* self, int state) {
                        if (self->active_dot_) {
                            lv_obj_set_style_bg_color(self->active_dot_,
                                                      connection_dot_color(state), 0);
                        }
                    },
                    get_printer_state().get_subjects_lifetime());
            }
        }
    }

    spdlog::debug("[{}] Populated {} printers (active: {})", get_name(), printer_ids.size(),
                  active_id);
}

// =============================================================================
// Action Handlers
// =============================================================================

void PrinterListOverlay::handle_switch_printer(const std::string& printer_id) {
    auto* cfg = Config::get_instance();
    // The active printer, while disconnected, goes through so the pick connects it.
    if (printer_id == cfg->get_active_printer_id() &&
        get_printer_state().network_state().connection_live()) {
        return;
    }
    spdlog::info("[{}] Switching to printer '{}'", get_name(), printer_id);
    helix::ui::drop_held_connection_failed();

    // Deferred: we're inside a click event on a child widget
    close_list_then("PrinterListOverlay::handle_switch_printer", [printer_id]() {
        NavigationManager::instance().trigger_printer_switch(printer_id);
    });
}

void PrinterListOverlay::handle_delete_printer(const std::string& printer_id) {
    auto* cfg = Config::get_instance();

    std::string name = cfg->get_printer_display_name(printer_id, printer_id);

    std::string msg = "Remove " + name + "? All settings for this printer will be deleted.";

    modal_confirm("Remove Printer", msg.c_str(), ModalSeverity::Error, "Remove", [printer_id] {
        if (printer_id.empty()) {
            return;
        }

        auto* cfg = Config::get_instance();
        bool was_active = (printer_id == cfg->get_active_printer_id());
        spdlog::info("[PrinterListOverlay] Removing printer '{}'", printer_id);
        cfg->remove_printer(printer_id);
        cfg->save();

        if (was_active) {
            // Defer switch out of modal callback - soft restart tears down UI
            auto remaining = cfg->get_printer_ids();
            if (!remaining.empty()) {
                std::string next_id = remaining.front();
                close_list_then("PrinterListOverlay::handle_delete_printer", [next_id]() {
                    NavigationManager::instance().trigger_printer_switch(next_id);
                });
            }
        } else {
            // Defer repopulation out of modal callback to avoid widget
            // mutation mid-event
            helix::ui::queue_update("PrinterListOverlay::handle_delete_printer",
                                    []() { get_printer_list_overlay().populate_printer_list(); });
        }
    });
}

void PrinterListOverlay::handle_add_printer() {
    spdlog::info("[{}] Add printer requested", get_name());
    helix::ui::drop_held_connection_failed();

    // Deferred: we're inside a click event on a child widget
    close_list_then("PrinterListOverlay::handle_add_printer",
                    []() { NavigationManager::instance().trigger_add_printer(); });
}

} // namespace helix::ui
