// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_overlay_timelapse_settings.h"

#include "ui_callback_helpers.h"
#include "ui_error_reporting.h"
#include "ui_modal.h"
#include "ui_timelapse_macro_card.h"

#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_panel_registry.h"
#include "lvgl.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_state.h"
#include "printer_timelapse_state.h"
#include "runtime_config.h"
#include "theme_manager.h"
#include "timelapse_recorder.h"
#include "timelapse_small_host.h"
#include "timelapse_state.h"
#include "ui/ui_widget_helpers.h"

#include <spdlog/spdlog.h>

TimelapseSettingsOverlay& get_global_timelapse_settings() {
    auto* instance = helix::lazy_global_if_exists<TimelapseSettingsOverlay>();
    if (!instance) {
        spdlog::error(
            "[Timelapse Settings] get_global_timelapse_settings() called before initialization!");
        throw std::runtime_error("TimelapseSettingsOverlay not initialized");
    }
    return *instance;
}

void init_global_timelapse_settings(helix::IMoonrakerAPI* api) {
    helix::lazy_global<TimelapseSettingsOverlay>("TimelapseSettingsOverlay", api);
    spdlog::trace("[Timelapse Settings] TimelapseSettingsOverlay initialized");
}

// Framerate mapping
constexpr int TimelapseSettingsOverlay::kFramerateValues[];

int TimelapseSettingsOverlay::framerate_to_index(int framerate) {
    for (int i = 0; i < kFramerateCount; i++) {
        if (kFramerateValues[i] == framerate) {
            return i;
        }
    }
    return 2; // Default to 30fps (index 2)
}

int TimelapseSettingsOverlay::index_to_framerate(int index) {
    if (index >= 0 && index < kFramerateCount) {
        return kFramerateValues[index];
    }
    return 30; // Default to 30fps
}

TimelapseSettingsOverlay::TimelapseSettingsOverlay(helix::IMoonrakerAPI* api) : api_(api) {}

lv_obj_t* TimelapseSettingsOverlay::create(lv_obj_t* parent) {
    if (!OverlayBase::create(parent)) {
        return nullptr;
    }

    // setting_toggle_row contains "toggle", setting_dropdown_row contains "dropdown"
    auto* enable_row = helix::ui::find_required(overlay_root_, "row_timelapse_enable", get_name());
    auto* mode_row = helix::ui::find_required(overlay_root_, "row_timelapse_mode", get_name());
    auto* framerate_row =
        helix::ui::find_required(overlay_root_, "row_timelapse_framerate", get_name());
    auto* autorender_row =
        helix::ui::find_required(overlay_root_, "row_timelapse_autorender", get_name());

    enable_switch_ = helix::ui::find_required(enable_row, "toggle", get_name());
    mode_dropdown_ = helix::ui::find_required(mode_row, "dropdown", get_name());
    framerate_dropdown_ = helix::ui::find_required(framerate_row, "dropdown", get_name());
    autorender_switch_ = helix::ui::find_required(autorender_row, "toggle", get_name());
    update_mode_info(0);

    auto& state = get_printer_state();
    recording_observer_ = helix::ui::observe<int>(
        state.timelapse_state().enabled_subject(), this,
        [](TimelapseSettingsOverlay* self, int on) { self->show_recording(on != 0); },
        state.get_subjects_lifetime());

    return overlay_root_;
}

void TimelapseSettingsOverlay::init_subjects() {
    // The macro card's subjects exist before create() binds the component to them.
    helix::ui::timelapse_macro_card().init_subjects();
    init_subjects_guarded([this]() {
        UI_MANAGED_SUBJECT_INT(mode_index_, 0, "timelapse_settings_mode", subjects_);
        UI_MANAGED_SUBJECT_INT(small_host_, 0, "timelapse_settings_small_host", subjects_);
    });
}

void TimelapseSettingsOverlay::register_callbacks() {
    helix::ui::timelapse_macro_card().register_callbacks();
    register_xml_callbacks({
        {"on_timelapse_enabled_changed",
         [](lv_event_t* e) {
             bool enabled = helix::ui::event_checked(e);
             auto& self = get_global_timelapse_settings();
             spdlog::debug("[{}] Enable changed: {}", self.get_name(), enabled);
             self.request_recording(enabled);
         }},
        {"on_timelapse_mode_changed",
         [](lv_event_t* e) {
             int index = helix::ui::event_selected(e);
             auto& self = get_global_timelapse_settings();
             const char* mode = (index == 1) ? "hyperlapse" : "layermacro";
             spdlog::debug("[{}] Mode changed: {} (index {})", self.get_name(), mode, index);
             self.current_settings_.mode = mode;
             // The user's pick wins over a Hyperlapse-for-this-print switch-back.
             helix::TimelapseState::instance().forget_mode_restore();
             self.update_mode_info(index);
             self.save_settings();
         }},
        {"on_timelapse_mode_info",
         [](lv_event_t*) {
             helix::ui::modal_alert(
                 lv_tr("Recording Mode"),
                 // The macro name and the G-code line each get a line of their own so
                 // wrapping never splits them.
                 lv_tr("Layer takes one frame at each layer change, but only when the print "
                       "runs the macro below; without it the video stays nearly empty.\nAdd "
                       "it to your slicer's layer change G-code:\nTIMELAPSE_TAKE_FRAME\n\n"
                       "Hyperlapse takes a frame on a timer and needs no slicer setup, but each "
                       "frame catches the head wherever it is."),
                 ModalSeverity::Info);
         }},
        {"on_timelapse_framerate_changed",
         [](lv_event_t* e) {
             int index = helix::ui::event_selected(e);
             auto& self = get_global_timelapse_settings();
             int framerate = index_to_framerate(index);
             spdlog::debug("[{}] Framerate changed: {} fps (index {})", self.get_name(), framerate,
                           index);
             self.current_settings_.output_framerate = framerate;
             self.save_settings();
         }},
        {"on_timelapse_autorender_changed",
         [](lv_event_t* e) {
             bool autorender = helix::ui::event_checked(e);
             auto& self = get_global_timelapse_settings();
             spdlog::debug("[{}] Autorender changed: {}", self.get_name(), autorender);
             self.current_settings_.autorender = autorender;
             helix::timelapse::note_autorender_choice();
             self.save_settings();
         }},
    });
}

void TimelapseSettingsOverlay::on_activate() {
    OverlayBase::on_activate();
    spdlog::debug("[{}] on_activate() - fetching current settings", get_name());
    auto& state = get_printer_state();
    const size_t host_kb =
        api_ ? helix::timelapse::moonraker_host_kb(api_->hardware(), state.moonraker_locality())
             : 0;
    lv_subject_set_int(&small_host_,
                       host_kb > 0 && host_kb < helix::timelapse::kSmallHostKb ? 1 : 0);
    fetch_settings();
    refresh_macro_card();
}

void TimelapseSettingsOverlay::refresh_macro_card() {
    if (!get_printer_state().timelapse_state().recorder().has_capture_settings()) {
        return;
    }
    // An install made before the wizard checked the macros is fixed here.
    helix::ui::timelapse_macro_card().refresh(api_, get_printer_state().get_discovery(),
                                              get_printer_state().moonraker_locality() ==
                                                  helix::MoonrakerLocality::Local);
}

void TimelapseSettingsOverlay::fetch_settings() {
    if (!get_printer_state().timelapse_state().recorder().has_capture_settings()) {
        return;
    }
    if (!api_) {
        spdlog::debug("[{}] No API available, using defaults", get_name());
        current_settings_ = TimelapseSettings{};
        settings_loaded_ = true;
        if (mode_dropdown_) {
            lv_dropdown_set_selected(mode_dropdown_, 0); // Layer Macro
        }
        if (framerate_dropdown_) {
            lv_dropdown_set_selected(framerate_dropdown_, 2); // 30fps
        }
        if (autorender_switch_) {
            lv_obj_add_state(autorender_switch_, LV_STATE_CHECKED);
        }
        update_mode_info(0);
        return;
    }

    spdlog::debug("[{}] Fetching timelapse settings from API", get_name());

    auto tok = lifetime_.token();
    api_->timelapse().get_timelapse_settings(
        [this, tok](const TimelapseSettings& settings) {
            tok.defer([this, settings]() {
                spdlog::info("[{}] Got timelapse settings: enabled={} mode={} fps={} autorender={}",
                             get_name(), settings.enabled, settings.mode, settings.output_framerate,
                             settings.autorender);

                current_settings_ = settings;
                settings_loaded_ = true;
                helix::TimelapseState::instance().set_mode(settings.mode);

                get_printer_state().set_timelapse_plugin_enabled(settings.enabled);

                if (mode_dropdown_) {
                    int mode_index = (settings.mode == "hyperlapse") ? 1 : 0;
                    lv_dropdown_set_selected(mode_dropdown_, mode_index);
                    update_mode_info(mode_index);
                }

                if (framerate_dropdown_) {
                    int fps_index = framerate_to_index(settings.output_framerate);
                    lv_dropdown_set_selected(framerate_dropdown_, fps_index);
                }

                if (autorender_switch_) {
                    if (settings.autorender) {
                        lv_obj_add_state(autorender_switch_, LV_STATE_CHECKED);
                    } else {
                        lv_obj_remove_state(autorender_switch_, LV_STATE_CHECKED);
                    }
                }
            });
        },
        [this, tok](const MoonrakerError& error) {
            tok.defer([this, error]() {
                spdlog::error("[{}] Failed to fetch timelapse settings: {}", get_name(),
                              error.message);
                settings_loaded_ = false;
            });
        });
}

void TimelapseSettingsOverlay::save_settings() {
    if (!api_) {
        spdlog::debug("[{}] No API available, not saving", get_name());
        return;
    }

    spdlog::debug("[{}] Saving timelapse settings: enabled={} mode={} fps={} autorender={}",
                  get_name(), current_settings_.enabled, current_settings_.mode,
                  current_settings_.output_framerate, current_settings_.autorender);

    api_->timelapse().set_timelapse_settings(
        current_settings_,
        lifetime_.bg_cb(
            "TimelapseSettingsOverlay::save_settings",
            [this, enabled = current_settings_.enabled, mode = current_settings_.mode]() {
                spdlog::info("[{}] Timelapse settings saved successfully", get_name());
                helix::TimelapseState::instance().set_mode(mode);
                // The pre-print toggle writes this setting back at print start.
                get_printer_state().set_timelapse_plugin_enabled(enabled);
            }),
        lifetime_.bg_cb("TimelapseSettingsOverlay::save_settings_error",
                        [this](const MoonrakerError& error) {
                            spdlog::error("[{}] Failed to save timelapse settings: {}", get_name(),
                                          error.message);
                        }));
}

void TimelapseSettingsOverlay::request_recording(bool on) {
    auto& state = get_printer_state();
    lv_subject_t* reported = state.timelapse_state().enabled_subject();
    if (!api_) {
        spdlog::debug("[{}] No API available, not changing recording", get_name());
        show_recording(lv_subject_get_int(reported) != 0);
        return;
    }
    // The plugin's other settings go out whole, so they carry the new value.
    current_settings_.enabled = on;
    helix::timelapse::set_recording(
        *api_, state, on, nullptr,
        lifetime_.bg_cb("TimelapseSettingsOverlay::request_recording_error",
                        [this, reported](const MoonrakerError& error) {
                            spdlog::error("[{}] Failed to change timelapse recording: {}",
                                          get_name(), error.message);
                            helix::notify_error_tr(TR_NOOP("Failed to toggle timelapse: {}"),
                                                   error);
                            show_recording(lv_subject_get_int(reported) != 0);
                        }));
}

void TimelapseSettingsOverlay::show_recording(bool on) {
    current_settings_.enabled = on;
    if (!enable_switch_) {
        return;
    }
    if (on) {
        lv_obj_add_state(enable_switch_, LV_STATE_CHECKED);
    } else {
        lv_obj_remove_state(enable_switch_, LV_STATE_CHECKED);
    }
}

void TimelapseSettingsOverlay::update_mode_info(int mode_index) {
    lv_subject_set_int(&mode_index_, mode_index == 1 ? 1 : 0);
}

void open_timelapse_settings() {
    spdlog::debug("[Timelapse Settings] Timelapse row clicked");
    get_global_timelapse_settings().show(lv_screen_active());
}
