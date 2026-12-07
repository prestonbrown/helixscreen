// SPDX-License-Identifier: GPL-3.0-or-later

#include "theme_palette_publisher.h"

#include "app_globals.h"
#include "color_utils.h"
#include "connection_state.h"
#include "core/observer_factory.h"
#include "display_settings_manager.h"
#include "i_moonraker_api.h"
#include "moonraker_db_item.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "timezone_env.h"

#include <spdlog/spdlog.h>

#include <utility>

#include "hv/json.hpp"

namespace helix {

namespace {

std::string record_color(lv_color_t color) {
    return color_to_hex_string(lv_color_to_u32(color) & 0xFFFFFF);
}

} // namespace

nlohmann::json theme_palette_record(const ThemePalette& palette, bool dark, const std::string& tz) {
    nlohmann::json record{
        {"version", kThemeRecordVersion},
        {"mode", dark ? "dark" : "light"},
        {"primary", record_color(palette.primary)},
        {"secondary", record_color(palette.secondary)},
        {"success", record_color(palette.success)},
        {"warning", record_color(palette.warning)},
        {"danger", record_color(palette.danger)},
        {"info", record_color(palette.info)},
        {"screen_bg", record_color(palette.screen_bg)},
        {"text", record_color(palette.text)},
    };
    if (!tz.empty()) {
        record["tz"] = tz;
    }
    return record;
}

nlohmann::json applied_theme_palette_record() {
    if (theme_preview_active()) {
        return nullptr;
    }
    const auto& tm = ThemeManager::instance();
    return theme_palette_record(tm.current_palette(), tm.is_dark_mode(),
                                DisplaySettingsManager::instance().active_posix_tz());
}

ThemePalettePublisher::ThemePalettePublisher(IMoonrakerAPI* api, RecordSource source)
    : api_(api), source_(source ? std::move(source) : RecordSource(applied_theme_palette_record)) {}

ThemePalettePublisher::~ThemePalettePublisher() = default;

void ThemePalettePublisher::start() {
    // theme_changed is a file-static theme global, deinited only after LVGL is gone.
    theme_observer_ = ui::observe<int>(
        theme_manager_get_changed_subject(), this,
        [](ThemePalettePublisher* self, int) { self->on_theme_changed(); }, subject_never_freed());
    // The zone the record carries follows the screen's zone setting.
    auto& display = DisplaySettingsManager::instance();
    if (display.are_subjects_initialized()) {
        timezone_observer_ = ui::observe<int>(
            display.subject_timezone(), this,
            [](ThemePalettePublisher* self, int) { self->on_theme_changed(); },
            display.get_subjects_lifetime());
    }
    auto& ps = get_printer_state();
    connection_observer_ = ui::observe<int>(
        ps.network_state().get_printer_connection_state_subject(), this,
        [](ThemePalettePublisher* self, int state) {
            self->on_connection_state(static_cast<ConnectionState>(state));
        },
        ps.get_subjects_lifetime());
}

void ThemePalettePublisher::on_connection_state(ConnectionState state) {
    const bool connected = state == ConnectionState::CONNECTED;
    if (connected == connected_) {
        return;
    }
    connected_ = connected;
    written_.clear();
    if (connected_) {
        publish(source_());
    }
}

void ThemePalettePublisher::on_theme_changed() {
    publish(source_());
}

void ThemePalettePublisher::publish(const nlohmann::json& record) {
    if (api_ == nullptr || !connected_ || record.is_null()) {
        return;
    }
    std::string serialized = record.dump();
    if (serialized == written_) {
        return;
    }
    written_ = std::move(serialized);
    spdlog::debug("[ThemePalettePublisher] Publishing {}/{}: {}", kThemeRecordNamespace,
                  kThemeRecordKey, written_);
    // Several screens on one printer showing one theme leave a matching record alone.
    post_item_if_changed(
        *api_, kThemeRecordNamespace, kThemeRecordKey, record,
        [] { spdlog::debug("[ThemePalettePublisher] Theme record written"); },
        [this, token = lifetime_.token()](const MoonrakerError& err) {
            spdlog::warn("[ThemePalettePublisher] Writing the theme record failed: {}",
                         err.message);
            // The next theme change or connection writes it again.
            token.defer("ThemePalettePublisher::write_failed", [this] { written_.clear(); });
        });
}

} // namespace helix
