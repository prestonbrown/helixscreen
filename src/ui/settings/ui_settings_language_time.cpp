// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file ui_settings_language_time.cpp
 * @brief Implementation of LanguageTimeSettingsOverlay
 */

#include "ui_settings_language_time.h"

#include "ui_callback_helpers.h"

#include "display_settings_manager.h"
#include "system_settings_manager.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

#include <string>

namespace helix::settings {

using helix::ui::event_selected;

void LanguageTimeSettingsOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_language_changed",
         [](lv_event_t* e) {
             SystemSettingsManager::instance().set_language_by_index(event_selected(e));
         }},
        {"on_timezone_changed",
         [](lv_event_t* e) {
             DisplaySettingsManager::instance().set_timezone_by_index(event_selected(e));
         }},
        {"on_time_format_changed",
         [](lv_event_t* e) {
             DisplaySettingsManager::instance().set_time_format(
                 static_cast<TimeFormat>(event_selected(e)));
         }},
        {"on_date_format_changed",
         [](lv_event_t* e) {
             DisplaySettingsManager::instance().set_date_format(
                 static_cast<DateFormat>(event_selected(e)));
         }},
    });
}

} // namespace helix::settings
