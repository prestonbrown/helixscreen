// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The device settings: AFC's config files, sliders, switches and buttons.

#include "afc_defaults.h"
#include "ams_backend_afc_internal.h"
#include "ams_device_action_value.h"
#include "core/error_reporting.h"
#include "core/text_io.h"
#include "i_moonraker_api.h"
#include "settings_manager.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <initializer_list>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

using namespace ams_backend_afc_detail;

namespace {
// Why the bowden length cannot be set yet. Translated where it is shown.
constexpr const char* kBowdenUnknownReason = TR_NOOP("Waiting for the hub's bowden length");

} // namespace

std::string AmsBackendAfc::bowden_hub_unlocked(int tool_index) const {
    if (tool_index >= 0 && tool_index < static_cast<int>(extruders_.size())) {
        const std::string& ext_name = extruders_[static_cast<size_t>(tool_index)].name;
        for (const auto& unit : unit_infos_) {
            if (!unit.hubs.empty() && std::find(unit.extruders.begin(), unit.extruders.end(),
                                                ext_name) != unit.extruders.end()) {
                return unit.hubs[0];
            }
        }
    }
    return hub_names_.empty() ? std::string() : hub_names_[0];
}

std::optional<float> AmsBackendAfc::hub_bowden_length_unlocked(const std::string& hub) const {
    const auto it = hub_bowden_lengths_.find(hub);
    return it == hub_bowden_lengths_.end() ? std::nullopt : std::optional<float>(it->second);
}

// AFC Config File Management

void AmsBackendAfc::load_afc_configs() {
    if (configs_loading_.load() || configs_loaded_.load()) {
        return;
    }

    if (!api_) {
        spdlog::warn("[AMS AFC] Cannot load configs: IMoonrakerAPI is null");
        return;
    }

    configs_loading_ = true;

    // Create managers if not yet created (share lifetime token for callback safety)
    if (!afc_config_) {
        afc_config_ = std::make_unique<AfcConfigManager>(api_, lifetime_.token(), "AFC/AFC.cfg");
    }

    // Track completion of AFC.cfg and the unit files
    auto loads_remaining = std::make_shared<std::atomic<int>>(2);

    // download_file answers on a libhv thread. The release store after both loads pairs with the
    // acquire in get_device_actions().
    auto token = lifetime_.token();
    auto check_done = [this, token, loads_remaining]() {
        // On the libhv thread: only the count is touched here, the members on the main thread.
        if (loads_remaining->fetch_sub(1) != 1) {
            return;
        }
        token.defer("AmsBackendAfc::load_afc_configs_done", [this]() {
            // Every load complete — release barrier ensures parser state is visible
            configs_loading_.store(false, std::memory_order_relaxed);
            configs_loaded_.store(true, std::memory_order_release);
            spdlog::debug("[AMS AFC] Config files loaded");

            // MARKER(AFCProject/AFC-Klipper-Add-On#863): from the config until AFC's status carries
            // tool_cut and form_tip.
            update_tip_method_from_config();

            emit_event(EVENT_STATE_CHANGED);
        });
    };

    afc_config_->load("AFC/AFC.cfg", [check_done](bool ok, const std::string& err) {
        if (!ok) {
            spdlog::warn("[AMS AFC] Failed to load AFC.cfg: {}", err);
        }
        check_done();
    });

    load_afc_unit_configs(check_done);
}

void AmsBackendAfc::update_tip_method_from_config() {
    std::lock_guard<std::mutex> lock(mutex_);
    tip_config_ = std::nullopt;
    service_step_config_ = std::nullopt;
    if (afc_config_ && afc_config_->is_loaded()) {
        const auto& parser = afc_config_->parser();
        ServiceStepConfig service;
        service.poop = parser.get_bool("AFC", "poop", false);
        service.wipe = parser.get_bool("AFC", "wipe", false);
        service.kick = parser.get_bool("AFC", "kick", false);
        service_step_config_ = service;
        TipConfig cfg;
        // Toolhead cutting (pin-based cutter at the nozzle) from the [AFC] section.
        cfg.tool_cut = parser.get_bool("AFC", "tool_cut", false);
        // Hub cutting from [AFC_hub *] sections in AFC.cfg or a unit file; the hub's own
        // status names it too once it arrives (apply_hub()).
        cfg.hub_cut = any_config_hub_cuts();
        cfg.form_tip = parser.get_bool("AFC", "form_tip", false);
        tip_config_ = cfg;
    }
    refresh_tip_method_locked();
}

AmsBackendAfc::TipConfig AmsBackendAfc::unload_tip_steps_locked() const {
    // What Klipper runs wins over the AFC.cfg copy, and a runtime switch over both.
    TipConfig tip = tip_config_.value_or(TipConfig{});
    if (afc_tool_cut_setting_)
        tip.tool_cut = *afc_tool_cut_setting_;
    if (form_tip_runtime_)
        tip.form_tip = *form_tip_runtime_;
    else if (afc_form_tip_setting_)
        tip.form_tip = *afc_form_tip_setting_;
    return tip;
}

void AmsBackendAfc::refresh_tip_method_locked() {
    const bool status_hub_cut =
        std::any_of(hub_cut_.begin(), hub_cut_.end(), [](const auto& kv) { return kv.second; });
    TipMethod method = TipMethod::NONE;
    if (status_hub_cut || (tip_config_ && (tip_config_->tool_cut || tip_config_->hub_cut))) {
        method = TipMethod::CUT;
    } else if (tip_config_ && tip_config_->form_tip) {
        method = TipMethod::TIP_FORM;
    }
    // Neither AFC.cfg nor a hub says: nothing is known, so no tip step is shown.
    if (system_info_.tip_method != method) {
        spdlog::info("[AMS AFC] Tip method: {} (AFC.cfg {}, a hub cutting: {})",
                     tip_method_to_string(method), tip_config_ ? "read" : "not loaded",
                     status_hub_cut);
    }
    system_info_.tip_method = method;
}

// Device Actions (AFC-specific calibration and speed settings)

std::vector<helix::printer::DeviceSection> AmsBackendAfc::get_device_sections() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return helix::printer::afc_default_sections();
}

namespace {

/// A bowden length outside 100mm to the larger of 2000mm and 1.5x the current length.
AmsError check_bowden_length(float length, std::optional<float> known) {
    if (!known) {
        return AmsError(AmsResult::WRONG_STATE, "Bowden length not reported yet",
                        lv_tr("Not available now"), lv_tr(kBowdenUnknownReason));
    }
    const float current = *known;
    const float max_len = std::max(2000.0f, current * 1.5f);
    if (length >= 100.0f && length <= max_len) {
        return AmsErrorHelper::success();
    }
    return AmsError(AmsResult::WRONG_STATE,
                    fmt::format("Bowden length must be 100-{:.0f}mm", max_len),
                    lv_tr("Invalid value"),
                    fmt::format(lv_tr("Enter a length between 100 and {:.0f}mm"), max_len));
}

void erase_action_ids(std::vector<helix::printer::DeviceAction>& actions,
                      std::initializer_list<std::string_view> ids) {
    actions.erase(std::remove_if(actions.begin(), actions.end(),
                                 [ids](const helix::printer::DeviceAction& a) {
                                     return std::find(ids.begin(), ids.end(), a.id) != ids.end();
                                 }),
                  actions.end());
}

/// Where a config-backed action reads its value: the [AFC_hub] section of the hub the bowden
/// slider sets, in whichever AFC file holds it, or a named section of AFC.cfg.
enum class ConfigSource : uint8_t { Hub, Afc };

struct ConfigBackedAction {
    const char* id;
    ConfigSource source;
    const char* section; ///< Afc only
    const char* key;
    bool is_bool;
    float fallback;
    const char* what; ///< Names the value in a wrong-type error
};

// clang-format off
constexpr ConfigBackedAction kConfigBackedActions[] = {
    {"hub_cut_enabled",         ConfigSource::Hub,   nullptr,    "cut",                              true,  0.0f,   "hub cut"},
    {"hub_cut_dist",            ConfigSource::Hub,   nullptr,    "cut_dist",                         false, 0.0f,   "cut distance"},
    {"hub_bowden_length",       ConfigSource::Hub,   nullptr,    "afc_bowden_length",                false, 450.0f, "bowden length"},
    {"assisted_retract",        ConfigSource::Hub,   nullptr,    "assisted_retract",                 true,  0.0f,   "assisted retract"},
    {"purge_enabled",           ConfigSource::Afc,   "AFC",      "poop",                             true,  0.0f,   "purge state"},
    {"purge_length",            ConfigSource::Afc,   "AFC_poop", "purge_length",                     false, 70.0f,  "purge length"},
    {"brush_enabled",           ConfigSource::Afc,   "AFC",      "wipe",                             true,  0.0f,   "brush state"},
};
// clang-format on

const ConfigBackedAction* find_config_backed_action(std::string_view id) {
    for (const auto& row : kConfigBackedActions) {
        if (id == row.id) {
            return &row;
        }
    }
    return nullptr;
}

} // namespace

std::vector<afc::LongMoveSpeed> AmsBackendAfc::lane_long_move_speeds_locked() const {
    std::vector<afc::LongMoveSpeed> speeds;
    for (int i = 0; i < slots_.slot_count(); ++i) {
        if (system_info_.slot_absent(i))
            continue;
        const std::string lane = helix::text_io::to_lower(slots_.name_of(i));
        const auto it = std::find_if(long_move_speeds_.begin(), long_move_speeds_.end(),
                                     [&lane](const auto& s) { return s.lane == lane; });
        if (it == long_move_speeds_.end()) {
            return {};
        }
        speeds.push_back(*it);
    }
    return speeds;
}

std::vector<helix::printer::DeviceAction> AmsBackendAfc::get_device_actions() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using helix::printer::ActionType;
    using helix::printer::DeviceAction;

    auto actions = helix::printer::afc_default_actions();

    if (has_toolhead_calibration_) {
        helix::printer::afc_add_toolhead_calibration_action(actions);
    }

    // SET_BOWDEN_LENGTH goes by hub, and a direct-load machine has none.
    if (hub_names_.empty()) {
        erase_action_ids(actions, {"bowden_length"});
    }

    // AFC takes the forward speed in mm/s, so a multiplier means something only against the
    // speeds the config gives the lanes, and only where each lane's result stays in AFC's range.
    const auto speeds = lane_long_move_speeds_locked();
    if (speeds.empty() && configfile_answered_) {
        erase_action_ids(actions, {"speed_fwd", "speed_rev"});
    }

    // Overlay dynamic values onto default actions
    for (auto& a : actions) {
        if (a.id == "speed_fwd" || a.id == "speed_rev") {
            if (speeds.empty()) {
                a.enabled = false;
                a.disable_reason = TR_NOOP("Loading configuration...");
            } else if (a.id == "speed_fwd") {
                const auto [slowest, fastest] =
                    std::minmax_element(speeds.begin(), speeds.end(), [](auto& l, auto& r) {
                        return l.forward_mm_s < r.forward_mm_s;
                    });
                a.min_value = std::max(a.min_value, afc::kLongMoveMinMmS / slowest->forward_mm_s);
                a.max_value = std::min(a.max_value, afc::kLongMoveMaxMmS / fastest->forward_mm_s);
            } else {
                a.current_value = std::any(speeds.front().reverse_factor);
            }
        }
        if (a.id == "bowden_length") {
            if (const auto bowden = hub_bowden_length_unlocked(bowden_hub_unlocked(-1))) {
                a.current_value = *bowden;
                a.max_value = std::max(2000.0f, *bowden * 1.5f);
            }
        }
        if (a.id == "unload_at_end") {
            a.current_value = SettingsManager::instance().get_unload_after_print();
        }
        if (a.id == "led_toggle") {
            a.label = afc_led_state_ ? TR_NOOP("Turn Off LEDs") : TR_NOOP("Turn On LEDs");
            a.icon = afc_led_state_ ? "light_off" : "lightbulb_on";
        }
    }

    // A distance AFC has not reported stays disabled: the number shown in its place would be
    // saved to AFC's config on the first touch.
    const auto show_distance = [](DeviceAction& a, const std::optional<float>& mm) {
        if (mm) {
            a.current_value = std::any(*mm);
        } else {
            a.enabled = false;
            a.disable_reason = TR_NOOP("Loading configuration...");
        }
    };
    const auto distances_of = [this](const std::string& extruder) {
        const auto it = extruder_sensors_.find(extruder);
        return it == extruder_sensors_.end() ? AfcExtruderSensors{} : it->second;
    };

    // Toolhead distances from the first extruder (single-extruder default)
    const AfcExtruderSensors first_head =
        extruders_.empty() ? AfcExtruderSensors{} : distances_of(extruders_[0].name);
    for (auto& a : actions) {
        if (a.id == "tool_stn") {
            show_distance(a, first_head.tool_stn);
        } else if (a.id == "tool_stn_unload") {
            show_distance(a, first_head.tool_stn_unload);
        } else if (a.id == "tool_sensor_after_extruder") {
            show_distance(a, first_head.tool_sensor_after_extruder);
        }
    }

    // Multi-extruder: replace single bowden with per-extruder sliders
    if (num_extruders_ > 1 && !extruders_.empty()) {
        erase_action_ids(actions, {"bowden_length"});
        for (int i = 0; i < static_cast<int>(extruders_.size()); ++i) {
            const auto bowden = hub_bowden_length_unlocked(bowden_hub_unlocked(i));
            DeviceAction a = DeviceAction::slider("bowden_T" + std::to_string(i), "Bowden Length",
                                                  "setup", bowden.value_or(100.0f), 100.0f,
                                                  std::max(2000.0f, bowden.value_or(0.0f) * 1.5f),
                                                  "mm", "ruler", "Bowden tube length to this tool");
            a.tool_index = i;
            a.extruder = klipper_extruder_name_unlocked(extruders_[static_cast<size_t>(i)].name);
            actions.push_back(std::move(a));
        }
    }

    // Multi-extruder: replace single toolhead actions with per-extruder
    if (num_extruders_ > 1 && !extruders_.empty()) {
        erase_action_ids(actions, {"tool_stn", "tool_stn_unload", "tool_sensor_after_extruder"});

        for (int i = 0; i < static_cast<int>(extruders_.size()); ++i) {
            const auto& ext = extruders_[i];
            const AfcExtruderSensors head = distances_of(ext.name);
            const std::string suffix = "_T" + std::to_string(i);
            for (const auto& [action, mm] :
                 std::initializer_list<std::pair<DeviceAction, std::optional<float>>>{
                     {DeviceAction::slider("tool_stn" + suffix, "Sensor to Nozzle", "toolhead",
                                           0.0f, 0.0f, 200.0f, "mm", "ruler",
                                           "Distance from toolhead sensor to nozzle tip"),
                      head.tool_stn},
                     {DeviceAction::slider("tool_stn_unload" + suffix, "Unload Distance",
                                           "toolhead", 0.0f, 0.0f, 200.0f, "mm", "ruler",
                                           "Retraction distance to clear extruder gears"),
                      head.tool_stn_unload},
                     {DeviceAction::slider("tool_sensor_after_extruder" + suffix,
                                           "Post-Sensor Clear", "toolhead", 0.0f, 0.0f, 100.0f,
                                           "mm", "ruler",
                                           "Extra distance to move once sensors clear"),
                      head.tool_sensor_after_extruder}}) {
                DeviceAction a = action;
                show_distance(a, mm);
                a.tool_index = i;
                a.extruder = klipper_extruder_name_unlocked(ext.name);
                actions.push_back(std::move(a));
            }
        }
    }

    // Multi-extruder: replace single led_extruder with per-extruder LED toggles
    if (num_extruders_ > 1 && !extruders_.empty()) {
        erase_action_ids(actions, {"led_extruder"});
        for (int i = 0; i < static_cast<int>(extruders_.size()); ++i) {
            auto it = toolhead_led_state_.find(i);
            bool led_on = (it != toolhead_led_state_.end()) && it->second;
            const char* label =
                led_on ? TR_NOOP("Turn Off Toolhead LED") : TR_NOOP("Turn On Toolhead LED");
            DeviceAction a = DeviceAction::button(fmt::format("led_extruder_T{}", i), label,
                                                  "setup", led_on ? "light_off" : "lightbulb_on",
                                                  "Toggle this tool's toolhead LED");
            a.tool_index = i;
            a.extruder = klipper_extruder_name_unlocked(extruders_[static_cast<size_t>(i)].name);
            actions.push_back(std::move(a));
        }
    }

    // Per-lane dist_hub actions in the hub section
    for (int i = 0; i < slots_.slot_count(); ++i) {
        const auto* entry = slots_.get(i);
        if (!entry || system_info_.slot_absent(i))
            continue;
        std::string lane_name = slots_.name_of(i);
        std::string id = "dist_hub_" + lane_name;
        std::string label = "Hub Distance (" + lane_name + ")";
        float current = lane_sensors_for(lane_name).dist_hub;

        DeviceAction a = DeviceAction::slider(id, label, "hub", std::any(current), 0.0f,
                                              std::max(500.0f, current * 1.5f), "mm", "ruler",
                                              "Distance from lane extruder to hub");
        a.slot_index = i;
        actions.push_back(std::move(a));
    }

    // Overlay dynamic values from config onto default actions

    // Acquire barrier pairs with release in load_afc_configs() to ensure
    // parser state written on bg thread is visible here on the main thread.
    bool loaded = configs_loaded_.load(std::memory_order_acquire);
    bool cfg_ready = loaded && afc_config_ && afc_config_->is_loaded();
    using LoadState = AfcConfigManager::LoadState;
    const auto state_of = [loaded](const std::unique_ptr<AfcConfigManager>& m) {
        return loaded && m ? m->load_state() : LoadState::Pending;
    };
    const LoadState cfg_state = state_of(afc_config_);

    // The hub the bowden slider sets, in whichever file holds its section (AFC.cfg, or the
    // unit's own AFC_<unit>.cfg as AFC's installer writes it).
    const std::string hub_name = bowden_hub_unlocked(-1);
    const bool hub_found = loaded && hub_config_unlocked(hub_name).config != nullptr;
    const bool hub_failed = loaded && hub_config_fetch_failed(hub_found);
    const bool hub_ready = hub_found && !hub_failed;

    for (auto& a : actions) {
        const auto* row = find_config_backed_action(a.id);
        if (row == nullptr) {
            continue;
        }
        // A section AFC.cfg lacks has nothing to edit: upstream's AFC.cfg has no [AFC_poop].
        const bool ready = row->source == ConfigSource::Hub
                               ? hub_ready
                               : cfg_ready && afc_config_->parser().has_section(row->section);
        a.enabled = ready;
        if (!ready) {
            const bool failed =
                row->source == ConfigSource::Hub ? hub_failed : cfg_state == LoadState::Failed;
            a.disable_reason = failed ? TR_NOOP("Could not read the AFC config")
                                      : TR_NOOP("Loading configuration...");
            continue;
        }
        // A hub's key reads from the file whose value Klipper uses.
        const bool on_hub = row->source == ConfigSource::Hub;
        const HubConfig hub = on_hub ? hub_config_unlocked(hub_name, row->key) : HubConfig{};
        const auto& parser = on_hub ? hub.config->parser() : afc_config_->parser();
        const std::string section = on_hub ? hub.section : row->section;
        if (row->is_bool) {
            a.current_value = std::any(parser.get_bool(section, row->key, row->fallback != 0.0f));
        } else {
            a.current_value = std::any(parser.get_float(section, row->key, row->fallback));
        }
    }

    // A file or section the printer does not have holds nothing to edit (COSMOS has no AFC/
    // directory), so its row goes. A fetch that failed keeps it, disabled.
    actions.erase(std::remove_if(actions.begin(), actions.end(),
                                 [&](const DeviceAction& a) {
                                     const auto* row = find_config_backed_action(a.id);
                                     if (!row || a.enabled) {
                                         return false;
                                     }
                                     if (row->source == ConfigSource::Hub) {
                                         return loaded && !hub_failed;
                                     }
                                     return cfg_state == LoadState::Missing || cfg_ready;
                                 }),
                  actions.end());

    // Until its hub states its bowden length a slider has none to edit, and a default shown
    // in its place would be sent on the first touch.
    for (auto& a : actions) {
        const bool single = a.id == "bowden_length";
        if (!single && a.id.rfind("bowden_T", 0) != 0) {
            continue;
        }
        const int tool =
            single ? -1 : helix::text_io::parse_leading<int>(a.id.substr(8)).value_or(-1);
        if (!hub_bowden_length_unlocked(bowden_hub_unlocked(tool))) {
            a.enabled = false;
            a.disable_reason = kBowdenUnknownReason;
        }
    }

    show_sent_values_locked(actions);

    // A slider cannot show a value outside its range, and the first touch would change it: a
    // CANVAS's hub is 8 mm from the gears, under a slider that starts at 100. The row stays,
    // disabled, saying why.
    for (auto& a : actions) {
        const auto* v = std::any_cast<float>(&a.current_value);
        if (a.type == ActionType::SLIDER && a.enabled && v &&
            (*v < a.min_value || *v > a.max_value)) {
            a.enabled = false;
            a.disable_reason = fmt::format(
                fmt::runtime(lv_tr("Set to {} in the config, outside this control's range")),
                fmt::format("{:g} {}", *v, a.unit));
        }
    }

    if (every_unit_type(unit_infos_, &AfcUnitTypeRow::no_lane_motor_timer)) {
        erase_action_ids(actions, {"reset_motor"});
    }

    // AFC answers a calibration request on these units with a prompt saying they have none.
    if (every_unit_type(unit_infos_, &AfcUnitTypeRow::refuses_calibration)) {
        for (auto& a : actions) {
            if (a.id == "calibration_wizard") {
                a.enabled = false;
                a.disable_reason = TR_NOOP("This unit has no calibration");
            }
        }
    }

    return actions;
}

AmsError AmsBackendAfc::write_config_setting(const std::string& action_id, const std::any& value) {
    const auto* found_row = find_config_backed_action(action_id);
    if (found_row == nullptr) {
        return AmsErrorHelper::not_supported("Unknown action: " + action_id);
    }
    const ConfigBackedAction& row = *found_row;
    // AFC reads these at startup. Only the hub's bowden length has a command that applies
    // it now (SET_BOWDEN_LENGTH, muxed on the hub's name); the others wait for a restart.
    const bool live =
        row.source == ConfigSource::Hub && std::string_view(row.key) == "afc_bowden_length";
    AfcConfigManager* config = nullptr;
    std::string section;
    std::string hub_name;
    std::optional<float> live_length;
    switch (row.source) {
    case ConfigSource::Hub: {
        std::lock_guard<std::mutex> lock(mutex_);
        // The hub the bowden slider sets, in the file whose value Klipper uses.
        if (configs_loaded_.load(std::memory_order_acquire)) {
            HubConfig found = hub_config_unlocked(bowden_hub_unlocked(-1), row.key);
            config = found.config;
            section = std::move(found.section);
        }
        if (!config) {
            return AmsError(AmsResult::WRONG_STATE, "No hub section found in AFC config",
                            lv_tr("No hub configured"), lv_tr("Check AFC configuration"));
        }
        if (hub_config_fetch_failed(true)) {
            return AmsError(AmsResult::WRONG_STATE, "An AFC unit file did not load",
                            lv_tr("Could not read the AFC config"), "");
        }
        hub_name = hub_name_of_section(section);
        live_length = hub_bowden_length_unlocked(hub_name);
        break;
    }
    case ConfigSource::Afc:
        config = afc_config_.get();
        section = row.section;
        break;
    }
    if (!config || !config->is_loaded()) {
        return AmsError(AmsResult::WRONG_STATE, "AFC config not loaded",
                        lv_tr("Configuration not available"), lv_tr("Wait for config to load"));
    }

    const auto& parser = config->parser();
    const auto keys = parser.get_keys(section);
    const bool has_key = std::find(keys.begin(), keys.end(), row.key) != keys.end();
    std::string text;
    bool unchanged = false;
    if (row.is_bool) {
        const auto [val, value_err] = printer::device_action_value<bool>(value, row.what);
        if (!value_err) {
            return value_err;
        }
        text = val ? "True" : "False";
        unchanged = has_key && parser.get_bool(section, row.key, !val) == val;
    } else {
        const auto [val, value_err] = printer::device_action_value<float>(value, row.what);
        if (!value_err) {
            return value_err;
        }
        text = fmt::format("{:g}", val);
        unchanged = has_key && parser.get_float(section, row.key, val + 1.0f) == val;
        if (live) {
            // Unknown until the hub reports it: then the slider's own 100-2000 mm.
            if (AmsError range_err = check_bowden_length(val, live_length.value_or(0.0f));
                !range_err) {
                return range_err;
            }
        }
        // The running length is the hub's own, which a SET_BOWDEN_LENGTH since startup moves
        // away from the file's.
        if (live && live_length) {
            if (*live_length != val) {
                if (AmsError err = execute_gcode(
                        fmt::format("SET_BOWDEN_LENGTH HUB={} LENGTH={}", hub_name, text));
                    !err) {
                    return err;
                }
            }
        }
    }
    if (unchanged) {
        return AmsErrorHelper::success();
    }

    const std::string file = config->loaded_filename();
    config->write_key(section, row.key, text,
                      [file, key = std::string(row.key)](bool ok, const std::string& err) {
                          if (!ok) {
                              NOTIFY_ERROR("{}: {}", lv_tr("Failed to save configuration"), err);
                              spdlog::error("[AMS AFC] Writing {} to {} failed: {}", key, file,
                                            err);
                          }
                      });
    // The control's own confirmation carries the note, so one toast says both. A bowden length
    // with no running length to set applies after a restart too.
    return live && live_length ? AmsErrorHelper::success()
                               : AmsError(AmsResult::SUCCESS, "", "",
                                          lv_tr("Applies after the next Klipper restart"));
}

namespace {
/// The device actions that are one fixed command.
struct PlainAction {
    std::string_view id;
    const char* gcode;
};
constexpr PlainAction kPlainActions[] = {
    {"calibration_wizard", "AFC_CALIBRATION"},
    {"toolhead_calibration", "AFC_TOOLHEAD_CALIBRATION"},
    {"test_lanes", "AFC_TEST_LANES"},
    {"change_blade", "AFC_CHANGE_BLADE"},
    {"park", "AFC_PARK"},
    {"brush", "AFC_BRUSH"},
};

/// A toolhead distance: its action id, and what UPDATE_TOOLHEAD_SENSORS calls it.
struct ToolheadDistance {
    std::string_view id;
    const char* param;
};
constexpr ToolheadDistance kToolheadDistances[] = {
    {"tool_stn", "TOOL_STN"},
    {"tool_stn_unload", "TOOL_STN_UNLOAD"},
    {"tool_sensor_after_extruder", "TOOL_AFTER_EXTRUDER"},
};

/// The head @p action_id is for where it is @p id or "<id>_T<n>", nullopt where it is neither.
/// @p id alone is the machine's one head.
std::optional<int> head_of_action(std::string_view action_id, std::string_view id) {
    if (action_id == id) {
        return 0;
    }
    if (action_id.size() <= id.size() + 2 || action_id.substr(0, id.size()) != id ||
        action_id.substr(id.size(), 2) != "_T") {
        return std::nullopt;
    }
    return helix::text_io::parse_leading<int>(std::string(action_id.substr(id.size() + 2)))
        .value_or(-1);
}
} // namespace

AmsError AmsBackendAfc::set_bowden_length(int tool, const std::any& value) {
    const auto [length, bad] = printer::device_action_value<float>(value, "bowden length");
    if (!bad) {
        return bad;
    }
    std::string hub;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tool >= static_cast<int>(extruders_.size())) {
            return AmsErrorHelper::not_supported("Invalid extruder index: " + std::to_string(tool));
        }
        hub = bowden_hub_unlocked(tool); // the one whose length the slider shows
        if (AmsError range = check_bowden_length(length, hub_bowden_length_unlocked(hub)); !range) {
            return range;
        }
    }
    if (hub.empty()) {
        return AmsErrorHelper::not_supported("No AFC hub found");
    }
    return execute_gcode(fmt::format("SET_BOWDEN_LENGTH HUB={} LENGTH={:g}", hub, length));
}

AmsError AmsBackendAfc::set_long_move_speed(bool forward, const std::any& value) {
    const auto [multiplier, bad] = printer::device_action_value<float>(value, "speed multiplier");
    if (!bad) {
        return bad;
    }
    if (forward && (multiplier < 0.5f || multiplier > 2.0f)) {
        return AmsError(AmsResult::WRONG_STATE, "Speed multiplier must be 0.5-2.0x",
                        lv_tr("Invalid value"), lv_tr("Enter a multiplier between 0.5 and 2.0"));
    }
    if (!forward && (multiplier < afc::kReverseFactorMin || multiplier > afc::kReverseFactorMax)) {
        return AmsError(AmsResult::WRONG_STATE, "Reverse multiplier must be 0.5-1.2x",
                        lv_tr("Invalid value"), "");
    }
    // Per lane: FWD_SPEED in mm/s, RWD_FACTOR a multiplier.
    std::string script;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto speeds = lane_long_move_speeds_locked();
        for (size_t i = 0; i < speeds.size(); ++i) {
            script += fmt::format("{}SET_LONG_MOVE_SPEED LANE={} ", script.empty() ? "" : "\n",
                                  slots_.name_of(static_cast<int>(i)));
            script += forward ? fmt::format("FWD_SPEED={:.1f}",
                                            std::clamp(speeds[i].forward_mm_s * multiplier,
                                                       afc::kLongMoveMinMmS, afc::kLongMoveMaxMmS))
                              : fmt::format("RWD_FACTOR={:.2f}", multiplier);
        }
    }
    if (script.empty()) {
        return AmsErrorHelper::not_supported("No AFC lane speeds known");
    }
    return send_unreported(forward ? "speed_fwd" : "speed_rev", multiplier, script);
}

AmsError AmsBackendAfc::toggle_toolhead_led(int tool) {
    std::string extruder;
    bool on = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tool < 0 || (tool > 0 && tool >= static_cast<int>(extruders_.size()))) {
            return AmsErrorHelper::not_supported("Invalid extruder index: " + std::to_string(tool));
        }
        extruder = extruders_.empty() ? "extruder" : extruders_[static_cast<size_t>(tool)].name;
        on = !toolhead_led_state_[tool];
    }
    AmsError sent = execute_gcode(
        fmt::format("AFC_SET_EXTRUDER_LED EXTRUDER={} TURN_ON={}", extruder, on ? 1 : 0));
    if (sent) {
        std::lock_guard<std::mutex> lock(mutex_);
        toolhead_led_state_[tool] = on;
    }
    return sent;
}

AmsError AmsBackendAfc::set_toolhead_distance(int tool, const char* param, const std::any& value) {
    const auto [distance, bad] = printer::device_action_value<float>(value, "distance");
    if (!bad) {
        return bad;
    }
    // Both commands go by the AFC_extruder section's name, which is not Klipper's extruder name.
    std::string extruder;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (tool < 0 || tool >= static_cast<int>(extruders_.size())) {
            return AmsErrorHelper::not_supported("Invalid extruder index: " + std::to_string(tool));
        }
        extruder = extruders_[static_cast<size_t>(tool)].name;
    }
    AmsError sent = execute_gcode(
        fmt::format("UPDATE_TOOLHEAD_SENSORS EXTRUDER={} {}={:g}", extruder, param, distance));
    if (sent) {
        execute_gcode("SAVE_EXTRUDER_VALUES EXTRUDER=" + extruder);
    }
    return sent;
}

AmsError AmsBackendAfc::set_hub_distance(const std::string& lane, const std::any& value) {
    const auto [distance, bad] = printer::device_action_value<float>(value, "distance");
    if (!bad) {
        return bad;
    }
    AmsError sent = execute_gcode(fmt::format("SET_HUB_DIST LANE={} LENGTH={:g}", lane, distance));
    if (sent) {
        execute_gcode("SAVE_HUB_DIST LANE=" + lane);
    }
    return sent;
}

AmsError AmsBackendAfc::toggle_macro(const std::string& action_id, const char* param,
                                     const std::any& value) {
    const auto [on, bad] = printer::device_action_value<bool>(value, param);
    if (!bad) {
        return bad;
    }
    return send_unreported(action_id, on, fmt::format("AFC_TOGGLE_MACRO {}={}", param, on ? 1 : 0));
}

AmsError AmsBackendAfc::do_execute_device_action(const std::string& action_id,
                                                 const std::any& value) {
    spdlog::info("[AMS AFC] Executing device action: {}", action_id);

    for (const PlainAction& plain : kPlainActions) {
        if (action_id == plain.id) {
            return execute_gcode(plain.gcode);
        }
    }
    if (action_id == "unload_at_end") {
        // AFC unloads from the user's own end macros. The setting says whether they do, so the
        // pre-print check expects an empty toolhead.
        const auto [unload, bad] =
            printer::device_action_value<bool>(value, "unload at end setting");
        if (!bad) {
            return bad;
        }
        SettingsManager::instance().set_unload_after_print(unload);
        return AmsErrorHelper::success();
    }
    if (action_id == "led_toggle" || action_id == "quiet_mode") {
        std::lock_guard<std::mutex> lock(mutex_);
        if (action_id == "led_toggle") {
            return execute_gcode(afc_led_state_ ? "TURN_OFF_AFC_LED" : "TURN_ON_AFC_LED");
        }
        // A bare AFC_QUIET_MODE sets the value it already has.
        return execute_gcode(afc_quiet_mode_ ? "AFC_QUIET_MODE ENABLE=0"
                                             : "AFC_QUIET_MODE ENABLE=1");
    }
    if (action_id == "reset_motor") {
        std::string script;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (int i = 0; i < slots_.slot_count(); ++i) {
                if (!system_info_.slot_absent(i)) {
                    script += (script.empty() ? "" : "\n") +
                              ("AFC_RESET_MOTOR_TIME LANE=" + slots_.name_of(i));
                }
            }
        }
        return script.empty() ? AmsErrorHelper::not_supported("No AFC lanes configured")
                              : execute_gcode(script);
    }
    if (action_id == "bowden_length") {
        return set_bowden_length(-1, value);
    }
    if (const auto tool = head_of_action(action_id, "bowden")) {
        return *tool < 0 ? AmsErrorHelper::not_supported("Unknown action: " + action_id)
                         : set_bowden_length(*tool, value);
    }
    if (action_id == "speed_fwd" || action_id == "speed_rev") {
        return set_long_move_speed(action_id == "speed_fwd", value);
    }
    if (const auto tool = head_of_action(action_id, "led_extruder")) {
        return toggle_toolhead_led(*tool);
    }
    for (const ToolheadDistance& distance : kToolheadDistances) {
        if (const auto tool = head_of_action(action_id, distance.id)) {
            return set_toolhead_distance(*tool, distance.param, value);
        }
    }
    constexpr std::string_view kHubDistance = "dist_hub_";
    if (action_id.rfind(kHubDistance, 0) == 0) {
        return set_hub_distance(action_id.substr(kHubDistance.size()), value);
    }
    if (action_id == "purge_enabled") {
        return toggle_macro(action_id, "POOP", value);
    }
    if (action_id == "brush_enabled") {
        return toggle_macro(action_id, "WIPE", value);
    }
    // The other config-backed settings are written at once to the file that holds them.
    return find_config_backed_action(action_id) != nullptr
               ? write_config_setting(action_id, value)
               : AmsErrorHelper::not_supported("Unknown action: " + action_id);
}

} // namespace helix
