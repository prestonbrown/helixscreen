// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "hardware_validator.h"

#include "config.h"
#include "hardware_inventory.h"
#include "hardware_role_registry.h"
#include "i18n_plural.h"
#include "lvgl.h"
#include "notice.h"
#include "printer_discovery.h"
#include "sensor_manager.h"
#include "spdlog/fmt/fmt.h"
#include "spdlog/spdlog.h"
#include "translation_loader.h"

#include <algorithm>

using namespace helix;

namespace inv = helix::inventory;

namespace {

/// The HardwareType a validation issue shows for an inventory kind.
HardwareType hardware_type_for(inv::Kind kind) {
    switch (kind) {
    case inv::Kind::Extruder:
    case inv::Kind::Heater:
        return HardwareType::HEATER;
    case inv::Kind::TemperatureSensor:
        return HardwareType::SENSOR;
    case inv::Kind::Fan:
        return HardwareType::FAN;
    case inv::Kind::Led:
        return HardwareType::LED;
    case inv::Kind::FilamentSensor:
        return HardwareType::FILAMENT_SENSOR;
    case inv::Kind::FilamentSystem:
    default:
        return HardwareType::OTHER;
    }
}

/// What a row not found says, as a translation key.
const char* missing_message(inv::Kind kind) {
    switch (kind) {
    case inv::Kind::Led:
        return TR_NOOP("Configured LED strip not found");
    case inv::Kind::FilamentSensor:
        return TR_NOOP("Configured filament sensor not found");
    case inv::Kind::FilamentSystem:
        return TR_NOOP("AMS/MMU system not detected");
    default:
        return TR_NOOP("Configured hardware no longer present");
    }
}

/// What a new row offers, as a translation key.
const char* new_message(inv::Kind kind) {
    switch (kind) {
    case inv::Kind::Fan:
        return TR_NOOP("Fan available but not assigned to any role");
    case inv::Kind::Led:
        return TR_NOOP("LED strip available for lighting control");
    case inv::Kind::FilamentSensor:
        return TR_NOOP("Filament sensor available for runout detection");
    case inv::Kind::Extruder:
        return TR_NOOP("Another extruder found. Is it a tool?");
    case inv::Kind::FilamentSystem:
        return TR_NOOP("Filament system found");
    case inv::Kind::Heater:
    case inv::Kind::TemperatureSensor:
    default:
        return TR_NOOP("Shown with the other sensors");
    }
}

} // namespace

HardwareValidationResult HardwareValidator::validate(Config* config,
                                                     const helix::PrinterDiscovery& hardware) {
    HardwareValidationResult result;
    spdlog::debug("[HardwareValidator] Starting hardware validation...");
    if (config != nullptr) {
        result.printer_key = config->df();
    }

    validate_critical_hardware(config, hardware, result);
    if (config == nullptr) {
        return result;
    }

    // A role naming hardware this printer never reported has nothing to come back:
    // it is settled to unconfigured rather than reported missing forever.
    helix::settle_unreported_roles(config, hardware, load_seen_hardware(config));

    inv::Inventory inventory = inv::Inventory::load(*config);
    log_ignored_hardware(inventory);

    const auto present = inv::discovered_items(hardware);
    const auto in_use = inv::in_use_names(config, hardware);
    const auto before = inventory.entries();
    const auto recorded_new = inventory.record_discovery(present, in_use);
    if (inventory.entries() != before) {
        inventory.store(*config);
        if (!config->save()) {
            spdlog::warn("[HardwareValidator] Failed to save the hardware inventory");
        }
    }
    result.fresh_new_count = recorded_new.size();

    for (const auto* manager : helix::sensors::sensor_managers()) {
        for (const auto& holder : manager->missing_role_holders()) {
            // A filament system's own sensor is its backend's, never reported missing.
            const auto kind = inv::kind_of(holder.klipper_name);
            if (kind && inv::is_ams_owned(holder.klipper_name, *kind, hardware)) {
                continue;
            }
            // Firmware can drop the stock sensor when a filament system takes over runout
            // (COSMOS with CANVAS on), so a preset's name this printer never reported is
            // not missing. The role stays saved for when the sensor is there.
            if (!hardware.detected_ams_systems().empty() &&
                !inventory.stored(holder.klipper_name)) {
                continue;
            }
            const char* label = manager->role_label_key(holder.role);
            result.missing_sensor_roles.push_back(
                {holder.klipper_name, holder.display_name, label ? label : ""});
        }
    }

    result.items = inventory.classify(present, in_use, hardware);
    result.not_a_tool_applies = inv::not_a_tool_applies(hardware);
    for (const auto& item : result.items) {
        const HardwareType type = hardware_type_for(item.kind);
        if (item.missing()) {
            HardwareIssue issue =
                HardwareIssue::warning(item.name, type, missing_message(item.kind));
            issue.kind = item.kind;
            result.expected_missing.push_back(std::move(issue));
        } else if (item.present && item.state == inv::State::New) {
            HardwareIssue issue = HardwareIssue::info(item.name, type, new_message(item.kind));
            issue.kind = item.kind;
            result.newly_discovered.push_back(std::move(issue));
        }
    }
    if (result.has_issues()) {
        spdlog::info("[HardwareValidator] Validation complete: {} critical, {} not found, {} new "
                     "({} first seen now)",
                     result.critical_missing.size(), result.expected_missing.size(),
                     result.newly_discovered.size(), result.fresh_new_count);
    } else {
        spdlog::debug("[HardwareValidator] Validation complete: no issues found");
    }
    return result;
}

static void on_hardware_toast_view_clicked(void* /*user_data*/) {
    spdlog::debug("[HardwareValidator] Toast 'View' clicked - opening Hardware Health overlay");
    helix::publish_ui_request({helix::UiRequestKind::OpenHardwareHealth});
}

static void on_sensor_role_toast_view_clicked(void* /*user_data*/) {
    spdlog::debug("[HardwareValidator] Toast 'View' clicked - opening Sensors");
    helix::publish_ui_request({helix::UiRequestKind::OpenSensorSettings});
}

void HardwareValidator::notify_user(const HardwareValidationResult& result) {
    auto publish = [](NoticeSeverity severity, const std::string& message) {
        publish_notice({severity, message, 8000, lv_tr("View"), on_hardware_toast_view_clicked});
        spdlog::debug("[HardwareValidator] Notified user ({}): {}",
                      severity == NoticeSeverity::ERROR     ? "error"
                      : severity == NoticeSeverity::WARNING ? "warning"
                                                            : "info",
                      message);
    };

    // Each name is told once per boot. The gate is taken here, where the notice is
    // shown, so a suppressed pass (setup running) spends nothing. Critical names have
    // their own key: an absent extruder is both critical and an inventory row.
    auto& gate = inv::MissingNoticeGate::instance();
    std::vector<std::string> critical_keys;
    for (const auto& issue : result.critical_missing) {
        critical_keys.push_back("critical\n" + issue.hardware_name);
    }
    // A role holder has its own notice, so the count of other missing items leaves it out.
    static const std::string kRolePrefix = "role\n";
    std::vector<std::string> role_keys;
    for (const auto& role : result.missing_sensor_roles) {
        role_keys.push_back(kRolePrefix + role.klipper_name);
    }
    std::vector<std::string> missing_names;
    for (const auto& issue : result.expected_missing) {
        const bool role_holder = std::any_of(
            result.missing_sensor_roles.begin(), result.missing_sensor_roles.end(),
            [&](const MissingSensorRole& r) { return r.klipper_name == issue.hardware_name; });
        if (!role_holder) {
            missing_names.push_back(issue.hardware_name);
        }
    }
    const size_t fresh_critical = gate.take(result.printer_key, critical_keys).size();
    // A holder that came back is told again if it goes missing again.
    gate.keep_only(result.printer_key, kRolePrefix, role_keys);
    const size_t fresh_roles = gate.take(result.printer_key, role_keys).size();
    const size_t fresh_missing = gate.take(result.printer_key, missing_names).size();

    // Every kind of news earns its own notice: what is missing does not hide what is new.
    if (fresh_critical > 0) {
        if (result.critical_missing.size() == 1) {
            publish(NoticeSeverity::ERROR, fmt::format(lv_tr("Critical hardware missing: {}"),
                                                       result.critical_missing[0].hardware_name));
        } else {
            const size_t critical = result.critical_missing.size();
            publish(NoticeSeverity::ERROR,
                    fmt::format(fmt::runtime(helix::ui::tr_plural(
                                    nullptr, "{} critical hardware issues", critical)),
                                critical));
        }
    }
    if (fresh_roles > 0) {
        const auto& roles = result.missing_sensor_roles;
        const std::string message =
            roles.size() == 1
                ? fmt::format(fmt::runtime(lv_tr("{} sensor not found: {}")),
                              lv_tr(roles[0].role_label.c_str()), roles[0].sensor_name)
                : std::string(lv_tr("Several sensor roles name sensors that are not found"));
        // Runout protection may be off until the role moves: the notice outlasts its toast.
        Notice notice{NoticeSeverity::WARNING, message, 8000, lv_tr("View"),
                      on_sensor_role_toast_view_clicked};
        notice.keep_in_history = true;
        publish_notice(notice);
        spdlog::info("[HardwareValidator] Notified user (sensor role): {}", message);
    }
    if (fresh_missing > 0) {
        const size_t count = missing_names.size();
        publish(
            NoticeSeverity::WARNING,
            fmt::format(fmt::runtime(helix::ui::tr_plural("{} configured item not found",
                                                          "{} configured items not found", count)),
                        count));
    }
    if (result.fresh_new_count > 0) {
        const size_t count = result.fresh_new_count;
        publish(NoticeSeverity::INFO,
                fmt::format(fmt::runtime(helix::ui::tr_plural("{} new item found",
                                                              "{} new items found", count)),
                            count));
    }
    if (fresh_critical == 0 && fresh_roles == 0 && fresh_missing == 0 &&
        result.fresh_new_count == 0) {
        spdlog::debug("[HardwareValidator] Nothing new to report; no notice");
    }
}

void HardwareValidator::set_inventory_state(Config* config, const std::string& hardware_name,
                                            inv::Stored state) {
    if (config == nullptr || hardware_name.empty()) {
        return;
    }
    inv::Inventory inventory = inv::Inventory::load(*config);
    inventory.set(hardware_name, state);
    inventory.store(*config);
    spdlog::info("[HardwareValidator] '{}' is now {}", hardware_name, inv::stored_to_string(state));
    if (!config->save()) {
        spdlog::warn("[HardwareValidator] Failed to save the hardware inventory");
    }
}

bool HardwareValidator::is_hardware_ignored(Config* config, const std::string& hardware_name) {
    return config != nullptr &&
           inv::Inventory::load(*config).stored(hardware_name) == inv::Stored::Ignored;
}

helix::SeenHardware HardwareValidator::load_seen_hardware(Config* config) {
    helix::SeenHardware seen;
    if (config == nullptr) {
        return seen;
    }
    const inv::Inventory inventory = inv::Inventory::load(*config);
    for (const auto& [name, state] : inventory.entries()) {
        const auto kind = inv::kind_of(name);
        if (kind == inv::Kind::Fan) {
            seen.fans.push_back(name);
        } else if (kind == inv::Kind::Heater || kind == inv::Kind::Extruder) {
            seen.heaters.push_back(name);
        }
    }
    return seen;
}

size_t HardwareValidator::acknowledge_discovered_hardware(Config* config,
                                                          const helix::PrinterDiscovery& hardware) {
    if (config == nullptr) {
        return 0;
    }
    inv::Inventory inventory = inv::Inventory::load(*config);
    const auto before = inventory.entries();
    // Recorded as a discovery would, then every present New answered Acknowledged:
    // one a discovery during setup recorded is as known as one recorded now.
    const auto present = inv::discovered_items(hardware);
    inventory.record_discovery(present, inv::in_use_names(config, hardware));
    for (const auto& item : present) {
        if (inventory.stored(item.name) == inv::Stored::New) {
            inventory.set(item.name, inv::Stored::Acknowledged);
        }
    }
    size_t accepted = 0;
    for (const auto& [name, state] : inventory.entries()) {
        const auto it = before.find(name);
        if (it == before.end() || it->second != state) {
            ++accepted;
        }
    }
    if (accepted == 0) {
        return 0;
    }
    inventory.store(*config);
    spdlog::info("[HardwareValidator] Accepted {} discovered object(s)", accepted);
    if (!config->save()) {
        spdlog::warn("[HardwareValidator] Failed to save accepted hardware");
    }
    return accepted;
}

void HardwareValidator::validate_critical_hardware(Config* config,
                                                   const helix::PrinterDiscovery& hardware,
                                                   HardwareValidationResult& result) {
    // A Klipper machine with no motion system is not a printer: it needs no extruder.
    if (hardware.kinematics() == "none") {
        spdlog::debug("[HardwareValidator] kinematics: none, skipping printer hardware checks");
        return;
    }

    const auto& heaters = hardware.heaters();
    const bool has_extruder = std::any_of(heaters.begin(), heaters.end(), [](const std::string& h) {
        return h.find("extruder") != std::string::npos;
    });
    if (!has_extruder && !is_hardware_ignored(config, "extruder")) {
        result.critical_missing.push_back(HardwareIssue::critical(
            "extruder", HardwareType::HEATER,
            TR_NOOP("No extruder heater found. Check [extruder] in printer.cfg")));
    }
}

void HardwareValidator::log_ignored_hardware(const inv::Inventory& inventory) {
    std::string joined;
    size_t count = 0;
    for (const auto& [name, state] : inventory.entries()) {
        if (state != inv::Stored::Ignored) {
            continue;
        }
        if (count++ > 0) {
            joined += ", ";
        }
        joined += name;
    }
    if (count > 0) {
        spdlog::info("[HardwareValidator] {} hardware item(s) silenced (ignored): {}", count,
                     joined);
    }
}
