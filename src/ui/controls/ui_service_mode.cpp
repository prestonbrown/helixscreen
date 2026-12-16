// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_service_mode.h"

#include "ui_error_reporting.h"
#include "ui_modal.h"

#include "light_hold_service.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

namespace {

void notify_refused(ServiceMode::Refusal why) {
    if (why == ServiceMode::Refusal::NotReady) {
        NOTIFY_WARNING(lv_tr("Service mode needs the printer connected and ready"));
    } else {
        NOTIFY_WARNING(lv_tr("Service mode is not available while a print is running or paused"));
    }
}

void enter() {
    LightHoldService* service = get_light_hold_service();
    if (service == nullptr) {
        return;
    }
    switch (service->enter_service_mode()) {
    case ServiceMode::EnterResult::Entered:
        NOTIFY_INFO(lv_tr("Service mode on: tap Service Mode again to leave"));
        break;
    case ServiceMode::EnterResult::RefusedNotReady:
        notify_refused(ServiceMode::Refusal::NotReady);
        break;
    case ServiceMode::EnterResult::RefusedJobActive:
        notify_refused(ServiceMode::Refusal::JobActive);
        break;
    case ServiceMode::EnterResult::AlreadyActive:
        break;
    }
}

} // namespace

void toggle_service_mode(WidgetRef& stored, std::optional<LifetimeToken> owner_token) {
    LightHoldService* service = get_light_hold_service();
    if (service == nullptr) {
        return;
    }
    if (service->service_mode_active()) {
        service->exit_service_mode();
        NOTIFY_INFO(lv_tr("Service mode off"));
        return;
    }
    if (const auto why = service->service_mode_refusal(); why != ServiceMode::Refusal::None) {
        notify_refused(why);
        return;
    }

    auto drop = [&stored] { stored = nullptr; };
    ConfirmOptions opts;
    opts.on_cancel = drop;
    opts.on_dismiss = drop;
    opts.owner_token = std::move(owner_token);

    stored = modal_confirm(
        lv_tr("Enter Service Mode?"),
        lv_tr("Sets the printer up for work by hand.\n\n"
              "- The chamber light turns on and stays on.\n"
              "- Heaters turn off and the motors are released.\n"
              "- The toolhead stays powered: switch the printer off before "
              "unplugging anything.\n"
              "- Tap Service Mode again to leave."),
        ModalSeverity::Warning, lv_tr("Start"),
        [drop] {
            drop();
            enter();
        },
        opts);
    if (!stored) {
        LOG_ERROR_INTERNAL("Failed to create service mode dialog");
        NOTIFY_ERROR(lv_tr("Failed to show confirmation dialog"));
    }
}

} // namespace helix::ui
