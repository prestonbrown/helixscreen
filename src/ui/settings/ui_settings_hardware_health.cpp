// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_hardware_health.cpp
 * @brief Implementation of HardwareHealthOverlay
 */

#include "ui_settings_hardware_health.h"

#include "ui_callback_helpers.h"
#include "ui_event_safety.h"
#include "ui_modal.h"
#include "ui_row_text.h"
#include "ui_settings_fans.h"
#include "ui_settings_led.h"
#include "ui_settings_sensors.h"
#include "ui_severity_card.h"
#include "ui_toast_manager.h"
#include "ui_utils.h"

#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "hardware_validator.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "printer_state.h"
#include "spdlog/fmt/fmt.h"
#include "translation_loader.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

namespace helix::settings {

namespace inv = helix::inventory;

namespace {

/// A button's label, as a translation key. Empty hides the button.
const char* action_label(inv::RowAction action) {
    switch (action) {
    case inv::RowAction::SetUp:
    case inv::RowAction::AskTool:
        return TR_NOOP("Set up");
    case inv::RowAction::Ignore:
        return TR_NOOP("Ignore");
    case inv::RowAction::Watch:
        return TR_NOOP("Watch");
    case inv::RowAction::NotATool:
        return TR_NOOP("Not a tool");
    case inv::RowAction::IsATool:
        return TR_NOOP("It's a tool");
    case inv::RowAction::None:
    default:
        return "";
    }
}

/// What an All hardware row says about its state, as a translation key.
const char* state_message(inv::State state) {
    switch (state) {
    case inv::State::InUse:
        return TR_NOOP("In use");
    case inv::State::Ignored:
        return TR_NOOP("Ignored: never warns");
    case inv::State::NotATool:
        return TR_NOOP("Not a tool: tool changes and per-tool filament won't include this "
                       "extruder");
    case inv::State::New:
        return TR_NOOP("New");
    case inv::State::Acknowledged:
    default:
        return TR_NOOP("Accepted");
    }
}

const char* severity_for(HardwareIssueSeverity sev) {
    switch (sev) {
    case HardwareIssueSeverity::CRITICAL:
        return "error";
    case HardwareIssueSeverity::WARNING:
        return "warning";
    case HardwareIssueSeverity::INFO:
    default:
        return "info";
    }
}

} // namespace

// LIFECYCLE HOOKS

void HardwareHealthOverlay::on_activate() {
    OverlayBase::on_activate();
    populate_hardware_issues();
}

void HardwareHealthOverlay::on_deactivating(DeactivateReason) {
    close_dialog();
}

void HardwareHealthOverlay::close_dialog() {
    if (lv_obj_t* dialog = dialog_.get()) {
        dialog_ = nullptr;
        helix::ui::modal_hide(dialog);
    }
}

// INTERNAL METHODS

void HardwareHealthOverlay::populate_hardware_issues() {
    if (!overlay_root_) {
        return;
    }
    if (!printer_state_) {
        spdlog::error("[{}] Cannot populate - printer_state_ not set", get_name());
        return;
    }

    const auto& result =
        printer_state_->hardware_validation_state().get_hardware_validation_result();

    // Rows in every list index this, so it restarts with them.
    rows_.clear();
    not_a_tool_applies_ = result.not_a_tool_applies;

    auto add_row = [&](lv_obj_t* list, const inv::Item& item, const char* severity,
                       const char* message) {
        const inv::RowActions actions = inv::row_actions(item, not_a_tool_applies_);
        const std::string index = std::to_string(rows_.size());
        const char* attrs[] = {"severity",  severity,
                               "message",   message,
                               "index",     index.c_str(),
                               "primary",   action_label(actions.primary),
                               "secondary", action_label(actions.secondary),
                               nullptr};
        lv_obj_t* row = static_cast<lv_obj_t*>(lv_xml_create(list, "hardware_issue_row", attrs));
        if (!row) {
            return;
        }
        // Printer object names are printer data.
        helix::ui::set_row_label_text(row, "hardware_name", item.name.c_str());
        rows_.push_back(item);
        ui_severity_card_finalize(row);
    };

    auto list_named = [&](const char* name) -> lv_obj_t* {
        lv_obj_t* list = lv_obj_find_by_name(overlay_root_, name);
        if (!list) {
            spdlog::warn("[{}] Could not find list: {}", get_name(), name);
            return nullptr;
        }
        helix::ui::safe_clean_children(list);
        return list;
    };

    auto item_for = [&](const HardwareIssue& issue) {
        for (const auto& item : result.items) {
            if (item.name == issue.hardware_name) {
                return item;
            }
        }
        // Core hardware missing has no inventory row: it can only be ignored.
        return inv::Item{issue.hardware_name, issue.kind, inv::State::Acknowledged, false};
    };

    auto populate_issues = [&](const char* list_name, const std::vector<HardwareIssue>& issues) {
        lv_obj_t* list = list_named(list_name);
        if (!list) {
            return;
        }
        for (const auto& issue : issues) {
            add_row(list, item_for(issue), severity_for(issue.severity), issue.message.c_str());
        }
    };

    populate_issues("critical_issues_list", result.critical_missing);
    populate_issues("warning_issues_list", result.expected_missing);
    populate_issues("info_issues_list", result.newly_discovered);

    if (lv_obj_t* list = list_named("inventory_list")) {
        for (const auto& item : result.items) {
            if (item.missing() || (item.present && item.state == inv::State::New)) {
                continue; // listed above
            }
            add_row(list, item, item.state == inv::State::InUse ? "success" : "info",
                    state_message(item.state));
        }
    }

    spdlog::debug("[{}] Populated hardware: {} critical, {} not found, {} new, {} rows", get_name(),
                  result.critical_missing.size(), result.expected_missing.size(),
                  result.newly_discovered.size(), rows_.size());
}

// EVENT HANDLERS

void HardwareHealthOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_hardware_row_primary", [](lv_event_t* e) { on_row_button(e, true); }},
        {"on_hardware_row_secondary", [](lv_event_t* e) { on_row_button(e, false); }},
    });
}

void HardwareHealthOverlay::on_row_button(lv_event_t* e, bool primary) {
    auto& self = get_hardware_health_overlay();
    const auto index = helix::ui::event_user_int(e);
    if (!index || *index < 0 || static_cast<size_t>(*index) >= self.rows_.size()) {
        return;
    }
    self.handle_row_action(static_cast<size_t>(*index), primary);
}

void HardwareHealthOverlay::handle_row_action(size_t index, bool primary) {
    if (index >= rows_.size()) {
        return;
    }
    // Copied: acting on it rebuilds the rows.
    const inv::Item item = rows_[index];
    const inv::RowActions actions = inv::row_actions(item, not_a_tool_applies_);
    switch (primary ? actions.primary : actions.secondary) {
    case inv::RowAction::SetUp:
        // Opening the setup step answers a New row; a missing row stays as it is
        // until the role is re-pointed.
        if (item.present && item.state == inv::State::New) {
            set_state(item.name, inv::Stored::Acknowledged);
        }
        open_setup_step(item.kind);
        break;
    case inv::RowAction::Ignore:
        set_state(item.name, inv::Stored::Ignored);
        ToastManager::instance().show(ToastSeverity::SUCCESS, lv_tr("Hardware ignored"), 2000);
        break;
    case inv::RowAction::Watch:
        set_state(item.name, inv::Stored::Acknowledged);
        break;
    case inv::RowAction::AskTool:
        confirm_not_a_tool(item.name, /*ask=*/true);
        break;
    case inv::RowAction::NotATool:
        confirm_not_a_tool(item.name, /*ask=*/false);
        break;
    case inv::RowAction::IsATool:
        set_state(item.name, inv::Stored::Acknowledged);
        offer_restart();
        break;
    case inv::RowAction::None:
    default:
        break;
    }
}

void HardwareHealthOverlay::set_state(const std::string& name, inv::Stored state) {
    Config* config = Config::get_instance();
    HardwareValidator::set_inventory_state(config, name, state);
    IMoonrakerAPI* api = get_moonraker_api();
    if (printer_state_ && api) {
        // validate() is idempotent here: nothing new is recorded and this boot's
        // missing notices are spent, so it only re-classifies.
        printer_state_->hardware_validation_state().set_hardware_validation_result(
            HardwareValidator().validate(config, api->hardware()));
    }
    // The button that fired is a child of a list populate_hardware_issues() cleans.
    // Defer the rebuild off the click stack; safe_clean_children() inside it routes
    // per-child deletes through lv_obj_delete_async [L081].
    lifetime_.defer("HardwareHealthOverlay::rebuild", [this]() {
        if (is_created() && is_visible()) {
            populate_hardware_issues();
        }
    });
}

void HardwareHealthOverlay::open_setup_step(inv::Kind kind) {
    switch (kind) {
    case inv::Kind::Fan:
        get_fan_settings_overlay().show(parent_screen_);
        break;
    case inv::Kind::Led:
        get_led_settings_overlay().show(parent_screen_);
        break;
    case inv::Kind::FilamentSensor:
    case inv::Kind::Heater:
    case inv::Kind::TemperatureSensor:
        get_sensor_settings_overlay().show(parent_screen_);
        break;
    case inv::Kind::Extruder:
    case inv::Kind::FilamentSystem:
    default:
        break;
    }
}

void HardwareHealthOverlay::confirm_not_a_tool(const std::string& name, bool ask) {
    close_dialog();
    const std::string message =
        fmt::format(fmt::runtime(lv_tr("Is {} a tool? Marked Not a tool, tool changes and "
                                       "per-tool filament won't include it. Its heater still "
                                       "shows.")),
                    name);
    helix::ui::ConfirmOptions opts;
    opts.owner_token = lifetime_.token();
    opts.on_dismiss = [this] { dialog_ = nullptr; };
    if (ask) {
        opts.cancel_text = lv_tr("It's a tool");
        opts.on_cancel = [this, name] {
            dialog_ = nullptr;
            set_state(name, inv::Stored::Acknowledged);
        };
    } else {
        opts.on_cancel = [this] { dialog_ = nullptr; };
    }
    dialog_ = helix::ui::modal_confirm(
        lv_tr("Not a tool"), message.c_str(), ModalSeverity::Warning, lv_tr("Not a tool"),
        [this, name] {
            dialog_ = nullptr;
            set_state(name, inv::Stored::NotATool);
            offer_restart();
        },
        opts);
}

void HardwareHealthOverlay::offer_restart() {
    // The confirm callback that got here runs before its dialog closes; the next
    // dialog opens once that one is gone.
    lifetime_.defer("HardwareHealthOverlay::offer_restart", [this]() {
        close_dialog();
        helix::ui::ConfirmOptions opts;
        opts.owner_token = lifetime_.token();
        opts.cancel_text = lv_tr("Later");
        opts.on_cancel = [this] { dialog_ = nullptr; };
        opts.on_dismiss = [this] { dialog_ = nullptr; };
        dialog_ = helix::ui::modal_confirm(
            lv_tr("Restart to apply"),
            lv_tr("The tool list is read when HelixScreen connects. Restart now to apply the "
                  "change."),
            ModalSeverity::Info, lv_tr("Restart now"),
            [this] {
                dialog_ = nullptr;
                app_request_restart_service();
            },
            opts);
    });
}

} // namespace helix::settings
