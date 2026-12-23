// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file printer_plugin_status_state.cpp
 * @brief HelixPrint plugin status management (a PrinterState sub-state)
 *
 * Manages plugin installation subjects for UI feature gating.
 * Uses tri-state semantics (-1=unknown, 0=no, 1=yes) to distinguish between
 * "still checking" and "definitely not available" states.
 */

#include "printer_plugin_status_state.h"

#include "core/gcode_filename.h"
#include "core/subject.h"
#include "macro_manager.h"
#include "platform_info.h"
#include "plr_backend.h"
#include "state/subject_macros.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix {

PrinterPluginStatusState::PrinterPluginStatusState()
    : stored_opt_ins_(std::make_unique<nlohmann::json>(nlohmann::json::object())) {}

PrinterPluginStatusState::~PrinterPluginStatusState() = default;

void PrinterPluginStatusState::clear_data() {
    set_link_dir("");
    version_.clear();
    disabled_ = false;
    features_.clear();
    restart_offered_ = false;
    *stored_opt_ins_ = nlohmann::json::object();
}

void PrinterPluginStatusState::set_stored_opt_ins(nlohmann::json record) {
    *stored_opt_ins_ = std::move(record);
    publish_features();
}

const nlohmann::json& PrinterPluginStatusState::stored_opt_ins() const {
    return *stored_opt_ins_;
}

void PrinterPluginStatusState::init_subjects(bool register_xml) {
    if (subjects_initialized_) {
        spdlog::debug("[PrinterPluginStatusState] Subjects already initialized, skipping");
        return;
    }

    spdlog::trace("[PrinterPluginStatusState] Initializing subjects (register_xml={})",
                  register_xml);

    // Plugin status subjects use tri-state: -1=unknown, 0=no, 1=yes
    // Unknown state allows UI to show "checking..." vs "not available"
    INIT_SUBJECT_INT(helix_plugin_installed, -1, subjects_, register_xml);
    INIT_SUBJECT_INT(helix_macros_status, static_cast<int>(HelixMacrosStatus::Unknown), subjects_,
                     register_xml);
    INIT_SUBJECT_INT(helix_macros_signal_names,
                     static_cast<int>(signal_macros::SignalNamesLine::None), subjects_,
                     register_xml);
    INIT_SUBJECT_INT(plr_feature_state, static_cast<int>(PluginFeatureState::Absent), subjects_,
                     register_xml);
    INIT_SUBJECT_INT(plr_saving_enabled, 0, subjects_, register_xml);
    INIT_SUBJECT_INT(plr_mesh_include, -1, subjects_, register_xml);
    INIT_SUBJECT_INT(helix_plugin_probe_seq, 0, subjects_, register_xml);
    // 1 where the printer's firmware supervises HelixScreen (#2154): the screen then
    // offers nothing that installs components or edits the printer's configuration.
    INIT_SUBJECT_INT(firmware_supervised, helix::firmware_supervised() ? 1 : 0, subjects_,
                     register_xml);
    for (size_t i = 0; i < kPluginSwitchFeatures.size(); ++i) {
        const PluginSwitchFeature& f = kPluginSwitchFeatures[i];
        switch_mode_[i].init_int(static_cast<int>(PluginSwitchMode::Hidden));
        subjects_.register_subject(&switch_mode_[i], register_xml ? f.mode_subject : nullptr);
        if (register_xml) {
            helix::xml::register_subject_in_current_scope(f.mode_subject, &switch_mode_[i]);
        }
        switch_on_[i].init_int(0);
        const char* on_name = register_xml ? f.on_subject : nullptr;
        subjects_.register_subject(&switch_on_[i], on_name);
        if (on_name != nullptr) {
            helix::xml::register_subject_in_current_scope(on_name, &switch_on_[i]);
        }
    }

    // Fresh subjects mean a fresh session: re-initialization (test fixtures
    // re-init the shared PrinterState between cases) must not read a base
    // status or pending flag from the previous one.
    macros_base_status_ = static_cast<int>(HelixMacrosStatus::Unknown);
    macros_restart_pending_ = false;
    signal_macro_scan_.reset();
    signal_migration_report_ = signal_macros::SignalMigrationReport::Unknown;

    subjects_initialized_ = true;
    spdlog::trace("[PrinterPluginStatusState] Subjects initialized successfully");
}

void PrinterPluginStatusState::deinit_subjects() {
    if (!subjects_initialized_) {
        return;
    }

    spdlog::debug("[PrinterPluginStatusState] Deinitializing subjects");

    subjects_.deinit_all();
    subjects_initialized_ = false;
}

void PrinterPluginStatusState::set_installed(bool installed) {
    lv_subject_set_int(&helix_plugin_installed_,
                       installed ? kHelixPluginInstalled : kHelixPluginAbsent);
    spdlog::info("[PrinterPluginStatusState] HelixPrint plugin installed: {}", installed);
    publish_features();
}

void PrinterPluginStatusState::publish_features() {
    if (!subjects_initialized_) {
        return;
    }
    for (size_t i = 0; i < kPluginSwitchFeatures.size(); ++i) {
        const PluginSwitchFeature& f = kPluginSwitchFeatures[i];
        // Until the probe answers, nothing is known to offer or switch.
        const PluginSwitchMode mode =
            helix_plugin_state() < 0 || (helix::platform_defaults_to_external_updates() &&
                                         plugin_feature_edits_printer_cfg(f.name))
                ? PluginSwitchMode::Hidden
                : plugin_switch_mode(service_has_helix_plugin(), features_, f.name, f.min_version,
                                     f.has_fallback, screen_local());
        lv_subject_set_int(&switch_mode_[i], static_cast<int>(mode));
        const auto it = features_.find(f.name);
        if (mode == PluginSwitchMode::Hidden && it != features_.end()) {
            spdlog::debug("[PrinterPluginStatusState] {} unavailable here: {}", f.name,
                          it->second.reason);
        }
        // The plugin's own `enabled` while it reports the feature, else the
        // stored opt-in the app's fallback acts on.
        const bool on = it != features_.end() && (it->second.available || !f.has_fallback)
                            ? it->second.enabled
                            : plugin_feature_opted_in(*stored_opt_ins_, f.name, f.acts);
        lv_subject_set_int(&switch_on_[i], on ? 1 : 0);
    }

    const PluginFeatureState state = plugin_feature(kPlrFeatureName, kPlrFeatureMinVersion);
    lv_subject_set_int(&plr_feature_state_, static_cast<int>(state));
    if (state == PluginFeatureState::Absent) {
        set_plr_mesh_include(std::nullopt);
    }
    bool saving = state == PluginFeatureState::Ready;
    if (state != PluginFeatureState::Absent) {
        const auto it = features_.find(kPlrFeatureName);
        if (it != features_.end() && it->second.saving) {
            saving = *it->second.saving;
        }
    }
    lv_subject_set_int(&plr_saving_enabled_, saving ? 1 : 0);
    publish_signal_names_line();
}

void PrinterPluginStatusState::set_signal_macro_scan(
    std::optional<signal_macros::SignalMacroScan> scan) {
    signal_macro_scan_ = std::move(scan);
    publish_signal_names_line();
}

void PrinterPluginStatusState::set_signal_migration_report(
    signal_macros::SignalMigrationReport report) {
    signal_migration_report_ = report;
    publish_signal_names_line();
}

void PrinterPluginStatusState::publish_signal_names_line() {
    if (!subjects_initialized_) {
        return;
    }
    signal_macros::SignalMigrationPlugin plugin;
    plugin.installed = service_has_helix_plugin();
    plugin.reported = plugin_feature_reported("signal_macro_migration", 1);
    plugin.feature = plugin_feature("signal_macro_migration", 1);
    plugin.report = signal_migration_report_;
    const auto line = signal_macro_scan_
                          ? signal_macros::signal_names_line(*signal_macro_scan_, plugin)
                          : signal_macros::SignalNamesLine::None;
    lv_subject_set_int(&helix_macros_signal_names_, static_cast<int>(line));
}

void PrinterPluginStatusState::set_plr_mesh_include(std::optional<bool> present) {
    lv_subject_set_int(&plr_mesh_include_, present.has_value() ? (*present ? 1 : 0) : -1);
}

void PrinterPluginStatusState::set_link_dir(const std::string& dir) {
    link_dir_ = dir;
    gcode::set_plugin_link_dir(dir);
}

void PrinterPluginStatusState::set_helix_macros_base_status(HelixMacrosStatus base) {
    macros_base_status_ = static_cast<int>(base);
    if (base == HelixMacrosStatus::Installed) {
        // Discovery sees the CURRENT pack active: a Klipper restart landed and
        // any staged install/update offer is resolved. An Outdated base does
        // NOT clear the flag — until the restart, discovery still reports the
        // old rung, which is exactly the state the flag describes.
        macros_restart_pending_ = false;
    }
    if (base == HelixMacrosStatus::NotInstalled) {
        // Discovery sees the macros gone: the restart a removal was waiting for landed.
        macros_removal_pending_ = false;
    }
    publish_helix_macros_status();
    spdlog::info("[PrinterPluginStatusState] Helper macros base status: {}", macros_base_status_);
}

void PrinterPluginStatusState::set_helix_macros_base_status(MacroInstallStatus install) {
    switch (install) {
    case MacroInstallStatus::NOT_INSTALLED:
        set_helix_macros_base_status(HelixMacrosStatus::NotInstalled);
        break;
    case MacroInstallStatus::INSTALLED:
        set_helix_macros_base_status(HelixMacrosStatus::Installed);
        break;
    case MacroInstallStatus::OUTDATED:
        set_helix_macros_base_status(HelixMacrosStatus::Outdated);
        break;
    case MacroInstallStatus::UNKNOWN:
        set_helix_macros_base_status(HelixMacrosStatus::Unknown);
        break;
    }
}

void PrinterPluginStatusState::set_helix_macros_restart_pending(bool pending) {
    macros_restart_pending_ = pending;
    publish_helix_macros_status();
    spdlog::info("[PrinterPluginStatusState] Helper macro restart pending: {}", pending);
}

void PrinterPluginStatusState::set_helix_macros_removal_pending(bool pending) {
    macros_removal_pending_ = pending;
    publish_helix_macros_status();
    spdlog::info("[PrinterPluginStatusState] Helper macro removal pending: {}", pending);
}

void PrinterPluginStatusState::publish_helix_macros_status() {
    int composed = macros_base_status_;
    if (macros_removal_pending_ &&
        (macros_base_status_ == static_cast<int>(HelixMacrosStatus::Installed) ||
         macros_base_status_ == static_cast<int>(HelixMacrosStatus::Outdated))) {
        lv_subject_set_int(&helix_macros_status_,
                           static_cast<int>(HelixMacrosStatus::RemovalPending));
        return;
    }
    // RestartPending masks both staging bases: NotInstalled (fresh install)
    // and Outdated (update whose new pack is not loaded yet). Installed is
    // never masked — macros active at the current version is the one state
    // where nothing can be pending.
    if (macros_restart_pending_ &&
        (macros_base_status_ == static_cast<int>(HelixMacrosStatus::NotInstalled) ||
         macros_base_status_ == static_cast<int>(HelixMacrosStatus::Outdated))) {
        composed = static_cast<int>(HelixMacrosStatus::RestartPending);
    }
    lv_subject_set_int(&helix_macros_status_, composed);
}

} // namespace helix
