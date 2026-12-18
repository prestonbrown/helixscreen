// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "ui_belt_settle_modal.h"

#include "ui_callback_helpers.h"

#include "settings_manager.h"

#include <spdlog/spdlog.h>

#include <cstdlib>

namespace helix::ui {

void BeltSettleModal::register_callbacks() {
    register_xml_callbacks({
        {"belt_settle_laps_cb",
         [](lv_event_t* e) {
             const bool on = event_checked(e);
             spdlog::info("[BeltSettle] Settling laps {}", on ? "on" : "off");
             SettingsManager::instance().set_belt_settle_laps(on);
         }},
        {"belt_settle_clearance_cb",
         [](lv_event_t* e) {
             const char* value = static_cast<const char*>(lv_event_get_user_data(e));
             if (!value) {
                 return;
             }
             const int mm = std::atoi(value);
             spdlog::info("[BeltSettle] Front clearance set to {} mm (0 = Auto)", mm);
             SettingsManager::instance().set_belt_front_clearance(mm);
         }},
    });
}

void BeltSettleModal::on_show() {
    wire_ok_button("btn_settle_done");
}

} // namespace helix::ui
