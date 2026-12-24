// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_maker_settings_section.h"

#include "ui_ams_device_section_detail_overlay.h"
#include "ui_callback_helpers.h"
#include "ui_device_action_row.h"
#include "ui_event_safety.h"
#include "ui_modal.h"
#include "ui_toast_manager.h"

#include "core/http_executor.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "src/ui/panel_widgets/shutdown_widget.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cstring>
#include <utility>

namespace helix::settings {

namespace {

using printer::ActionType;

constexpr const char* kGroupName = "group_maker_settings";
constexpr const char* kBusySubject = "maker_setting_busy";
constexpr uint32_t kRefusalToastMs = 4000;
constexpr uint32_t kProgressToastMs = 1500;
constexpr uint32_t kFailureToastMs = 6000;

} // namespace

void MakerSettingsSection::init(Source source) {
    source_ = std::move(source);
    section_ = source_();
    if (!section_) {
        return;
    }
    UI_MANAGED_SUBJECT_INT(busy_, 0, kBusySubject, subjects_);
    for (const auto& setting : section_->settings) {
        on_names_.push_back("maker_setting_on_" + setting.action.id);
        on_.push_back(std::make_unique<helix::Subject>());
        UI_MANAGED_SUBJECT_INT(*on_.back(), 0, on_names_.back().c_str(), subjects_);
    }
}

void MakerSettingsSection::register_callbacks() {
    register_xml_callbacks({{"on_maker_setting_changed", on_row_event}});
}

void MakerSettingsSection::build(lv_obj_t* container) {
    if (!section_ || !container) {
        return;
    }
    refresh();
    auto* group = static_cast<lv_obj_t*>(lv_xml_create(container, "setting_group", nullptr));
    if (!group) {
        spdlog::error("[MakerSettings] setting_group is not registered");
        return;
    }
    lv_obj_set_name(group, kGroupName);
    // The rows' events find their section here: the group is this file's own widget.
    lv_obj_set_user_data(group, this);
    const char* header[] = {"title", section_->title.c_str(), nullptr};
    lv_xml_create(group, "setting_group_header", header);
    for (std::size_t i = 0; i < section_->settings.size(); ++i) {
        const auto& action = section_->settings[i].action;
        if (action.type == ActionType::TOGGLE) {
            lv_obj_t* row = helix::ui::create_device_action_row(
                group, "setting_toggle_row", action, kBusySubject,
                {{"subject", on_names_[i]}, {"callback", "on_maker_setting_changed"}});
            if (row) {
                // The row's `disabled` attribute also sets its root's state outright;
                // bound, the root follows the subject like the switch and the label do.
                lv_obj_bind_state_if_eq(row, &busy_, LV_STATE_DISABLED, 1);
            }
        } else {
            helix::ui::create_device_action_row(group, "setting_action_row", action, "",
                                                {{"callback", "on_maker_setting_changed"}});
        }
    }
}

void MakerSettingsSection::refresh() {
    if (!section_ || lv_subject_get_int(&busy_) != 0) {
        return;
    }
    for (std::size_t i = 0; i < section_->settings.size(); ++i) {
        if (const auto& read = section_->settings[i].read) {
            lv_subject_set_int(&*on_[i], read() ? 1 : 0);
        }
    }
}

void MakerSettingsSection::on_row_event(lv_event_t* e) {
    LVGL_SAFE_EVENT_CB_BEGIN("[MakerSettings] on_row_event");
    // The row is the group's child the event came from; it carries the action's id.
    auto* row = static_cast<lv_obj_t*>(lv_event_get_target(e));
    lv_obj_t* group = lv_obj_get_parent(row);
    while (group && !(lv_obj_get_name(group) && !std::strcmp(lv_obj_get_name(group), kGroupName))) {
        row = group;
        group = lv_obj_get_parent(row);
    }
    auto* self = group ? static_cast<MakerSettingsSection*>(lv_obj_get_user_data(group)) : nullptr;
    const char* id = lv_obj_get_name(row);
    if (self && self->section_ && id) {
        const auto& settings = self->section_->settings;
        for (std::size_t i = 0; i < settings.size(); ++i) {
            if (settings[i].action.id == id) {
                self->tapped(i, settings[i].action.type != ActionType::TOGGLE ||
                                    helix::ui::event_checked(e));
                break;
            }
        }
    }
    LVGL_SAFE_EVENT_CB_END();
}

bool MakerSettingsSection::may_change(std::size_t index) {
    if (lv_subject_get_int(&busy_) != 0) {
        return false; // a change is running; its own message is up
    }
    const std::string why = section_->settings[index].refusal(helix::power_job_state_known(),
                                                              helix::power_job_active());
    if (why.empty()) {
        return true;
    }
    ToastManager::instance().show(ToastSeverity::WARNING, why.c_str(), kRefusalToastMs);
    return false;
}

void MakerSettingsSection::restore_switch(std::size_t index) {
    // The tap moved the switch, not the subject it is bound to.
    lv_subject_notify(&*on_[index]);
}

void MakerSettingsSection::tapped(std::size_t index, bool on) {
    // The messages this tap can show are in the language of now, not of when the page
    // was first opened.
    if (auto fresh = source_(); fresh && index < fresh->settings.size()) {
        section_ = std::move(fresh);
    }
    if (!may_change(index)) {
        restore_switch(index);
        return;
    }
    const auto& confirm = section_->settings[index].confirm;
    if (!confirm) {
        start(index, on);
        return;
    }
    helix::ui::ConfirmOptions options;
    options.destructive = true;
    options.owner_token = lifetime_.token();
    options.on_dismiss = [this, index]() { restore_switch(index); };
    helix::ui::modal_confirm(
        confirm->title.c_str(), confirm->message.c_str(), ModalSeverity::Warning,
        confirm->button.c_str(), [this, index, on]() { start(index, on); }, options);
}

void MakerSettingsSection::start(std::size_t index, bool on) {
    // Asked again: a print can start while the question is up.
    if (!may_change(index)) {
        restore_switch(index);
        return;
    }
    lv_subject_set_int(&busy_, 1);
    const auto& setting = section_->settings[index];
    spdlog::info("[MakerSettings] {} -> {}", setting.action.id, on);
    // fast(), which has four workers: one change runs at a time, so it holds one of them for
    // a few seconds. slow() has a single worker, and behind an upload the switch would
    // stay gray for minutes.
    helix::http::HttpExecutor::fast().submit([this, tok = lifetime_.token(), index, on,
                                              apply = setting.apply, read = setting.read]() {
        const std::string failure = apply(on, [](const std::string& line) {
            helix::ui::queue_update("MakerSettings::progress", [line]() {
                ToastManager::instance().show(ToastSeverity::INFO, line.c_str(), kProgressToastMs);
            });
        });
        const bool now = read && read();
        tok.defer("MakerSettings::applied", [this, index, on, failure, now]() {
            const auto& action = section_->settings[index].action;
            spdlog::info("[MakerSettings] {} applied: reads {}{}{}", action.id, now,
                         failure.empty() ? "" : ", failed: ", failure);
            lv_subject_set_int(&*on_[index], now ? 1 : 0);
            restore_switch(index);
            lv_subject_set_int(&busy_, 0);
            if (!failure.empty()) {
                ToastManager::instance().show(ToastSeverity::ERROR, failure.c_str(),
                                              kFailureToastMs);
            } else if (action.type == ActionType::TOGGLE) {
                const std::string done =
                    fmt::format(fmt::runtime(on ? lv_tr("{} enabled") : lv_tr("{} disabled")),
                                helix::ui::device_action_label(action));
                ToastManager::instance().show(ToastSeverity::SUCCESS, done.c_str());
            }
        });
    });
}

} // namespace helix::settings
