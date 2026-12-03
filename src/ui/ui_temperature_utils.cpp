// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_temperature_utils.h"

#include "app_globals.h"
#include "config.h"
#include "klipper_extruder_naming.h"
#include "lvgl/src/core/lv_observer_private.h" // observer cb, target, user_cb, auto-free flag
#include "lvgl/src/misc/lv_event_private.h"    // lv_event_dsc_t: a widget's bound observers
#include "lvgl/src/others/translation/lv_translation.h"
#include "moonraker_types.h"
#include "printer_state.h"
#include "remote_screen_settings_manager.h"
#include "safety_settings_manager.h"
#include "spdlog/spdlog.h"
#include "theme_manager.h"
#include "tool_state.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

namespace helix {
namespace ui {
namespace temperature {

bool validate_and_clamp(int& temp, int min_temp, int max_temp, const char* context,
                        const char* temp_type) {
    if (temp < min_temp || temp > max_temp) {
        spdlog::warn("[{}] Invalid {} temperature {}°C (valid: {}-{}°C), clamping", context,
                     temp_type, temp, min_temp, max_temp);
        temp = (temp < min_temp) ? min_temp : max_temp;
        return false;
    }
    return true;
}

bool validate_and_clamp_pair(int& current, int& target, int min_temp, int max_temp,
                             const char* context) {
    bool current_valid = validate_and_clamp(current, min_temp, max_temp, context, "current");
    bool target_valid = validate_and_clamp(target, min_temp, max_temp, context, "target");
    return current_valid && target_valid;
}

bool is_extrusion_safe(int current_temp, int min_extrusion_temp) {
    return current_temp >= min_extrusion_temp;
}

bool active_nozzle_ready_for_extrusion(const SafetyLimits& limits) {
    // Users whose macros heat the nozzle themselves, or who are deliberately
    // cold-pulling, opt out of this gate everywhere at once.
    if (helix::SafetySettingsManager::instance().get_allow_cold_extrude()) {
        return true;
    }
    auto* subj = get_printer_state().temperature_state().get_active_extruder_temp_subject();
    const int current = subj ? deci_to_degrees(lv_subject_get_int(subj)) : 0;
    return is_extrusion_safe(current, extrusion_floor_c(limits));
}

int extrusion_floor_c(const SafetyLimits& limits, const std::string& extruder) {
    return static_cast<int>(std::ceil(limits.min_extrude_temp_for(extruder)));
}

int nozzle_max_temp_c(const SafetyLimits& limits, const std::string& extruder) {
    return static_cast<int>(std::floor(limits.max_temp_for(extruder)));
}

const char* get_extrusion_safety_status(int current_temp, int min_extrusion_temp) {
    if (current_temp >= min_extrusion_temp) {
        return lv_tr("Ready");
    }

    // Calculate how far below minimum we are
    static char status_buf[64];
    int deficit = min_extrusion_temp - current_temp;
    snprintf(status_buf, sizeof(status_buf), lv_tr("Heating (%d°C below minimum)"), deficit);
    return status_buf;
}

// ============================================================================
// Formatting Functions
// ============================================================================

char* format_temperature(int temp, char* buffer, size_t buffer_size) {
    snprintf(buffer, buffer_size, "%d°C", temp);
    return buffer;
}

char* format_temperature_pair(int current, int target, char* buffer, size_t buffer_size,
                              bool with_unit) {
    if (target <= 0) {
        snprintf(buffer, buffer_size, with_unit ? "%d / —°C" : "%d / —", current);
    } else {
        snprintf(buffer, buffer_size, with_unit ? "%d / %d°C" : "%d / %d", current, target);
    }
    return buffer;
}

// Format a temperature number with one decimal place, dropping the decimal when
// the integer portion is 3 digits or more (>= 100) to keep wide values compact.
char* format_temp_number(float temp, char* buffer, size_t buffer_size) {
    snprintf(buffer, buffer_size, temp >= 100.0f ? "%.0f" : "%.1f", temp);
    return buffer;
}

char* format_temperature_f(float temp, char* buffer, size_t buffer_size) {
    format_temp_number(temp, buffer, buffer_size);
    size_t len = strlen(buffer);
    snprintf(buffer + len, buffer_size - len, "°C");
    return buffer;
}

char* format_temperature_pair_f(float current, float target, char* buffer, size_t buffer_size) {
    char current_buf[16];
    format_temp_number(current, current_buf, sizeof(current_buf));
    if (target <= 0.0f) {
        snprintf(buffer, buffer_size, "%s / —°C", current_buf);
    } else {
        char target_buf[16];
        format_temp_number(target, target_buf, sizeof(target_buf));
        snprintf(buffer, buffer_size, "%s / %s°C", current_buf, target_buf);
    }
    return buffer;
}

char* format_target_or_off(int target, char* buffer, size_t buffer_size) {
    if (target <= 0) {
        snprintf(buffer, buffer_size, "—°C");
    } else {
        snprintf(buffer, buffer_size, "%d°C", target);
    }
    return buffer;
}

char* format_temperature_range(int min_temp, int max_temp, char* buffer, size_t buffer_size,
                               bool with_unit) {
    if (min_temp > max_temp && max_temp > 0) {
        std::swap(min_temp, max_temp);
    }
    if (max_temp <= 0) {
        max_temp = min_temp; // only the minimum is set
    }
    if (min_temp == max_temp || min_temp <= 0) {
        snprintf(buffer, buffer_size, with_unit ? "%d°C" : "%d", max_temp);
    } else {
        // Translated for the separator: Japanese writes a range with "〜".
        snprintf(buffer, buffer_size, with_unit ? lv_tr("%d-%d°C") : lv_tr("%d-%d"), min_temp,
                 max_temp);
    }
    return buffer;
}

// ============================================================================
// Display Color Functions
// ============================================================================

HeatState classify_heat_state(int current, int target, int tolerance) {
    if (target <= 0) {
        return HeatState::Off;
    } else if (current < target - tolerance) {
        return HeatState::Heating;
    } else if (current > target + tolerance) {
        return HeatState::Cooling;
    }
    return HeatState::AtTemp;
}

HeatState classify_heat_state_with_mode(int current, int target, helix::ChamberMode mode,
                                        int tolerance) {
    if (mode == helix::ChamberMode::Maintaining || mode == helix::ChamberMode::Resting) {
        // Target is a cooling ceiling, not a heat goal — Heating never applies.
        // Resting (the standing setpoint) is the same ceiling with a different
        // owner: the machine, not the user.
        if (current > target + tolerance) {
            return HeatState::Cooling;
        }
        return HeatState::Neutral;
    }
    // Off / Heating: target is a genuine heat goal, so the plain classifier applies.
    return classify_heat_state(current, target, tolerance);
}

bool is_residual_hot(int current_deci) {
    return current_deci > kResidualHeatThresholdDeci;
}

namespace {

/// The one heat state to color rule: a theme token for colors, its icon variant beside it.
struct HeatStateLook {
    const char* token;
    const char* variant;
};

HeatStateLook heat_state_look(HeatState state) {
    switch (state) {
    case HeatState::Off:
        return {"text_muted", "muted"};
    case HeatState::Heating:
        return {"danger", "danger"};
    case HeatState::Cooling:
        return {"info", "info"};
    case HeatState::Neutral:
        return {"text", "text"};
    case HeatState::AtTemp:
        break;
    }
    return {"success", "success"};
}

} // namespace

lv_color_t get_heating_state_color(HeatState state) {
    return theme_manager_get_color(heat_state_look(state).token);
}

lv_color_t get_heating_state_color(int current_deg, int target_deg, int tolerance) {
    return get_heating_state_color(classify_heat_state(current_deg, target_deg, tolerance));
}

const char* get_heating_state_variant(int current_deg, int target_deg, int tolerance) {
    return heat_state_look(classify_heat_state(current_deg, target_deg, tolerance)).variant;
}

// ============================================================================
// Heater Display
// ============================================================================

HeaterDisplayResult heater_display(int current_deci, int target_deci) {
    HeaterDisplayResult result;

    // The reading as the UI renders it. Everything below - the string, the
    // status word, the color - derives from this one value, so a card cannot
    // print "223 / 220" and call itself Ready at the same time.
    const int shown_deci = displayed_deci(current_deci);
    int current_deg = deci_to_degrees(shown_deci);
    int target_deg = deci_to_degrees(target_deci);

    // Format temperature string
    // Not format_temperature_pair(): a 0.1°C target is still commanded and reads
    // "25 / 0°C", where the pair formatter takes a whole-degree 0 as off.
    char buf[32];
    if (target_deci > 0) {
        std::snprintf(buf, sizeof(buf), "%d / %d°C", current_deg, target_deg);
    } else {
        std::snprintf(buf, sizeof(buf), "%d°C", current_deg);
    }
    result.temp = buf;

    // Calculate percentage (clamped to 0-100)
    if (target_deci <= 0) {
        result.pct = 0;
    } else {
        int pct = (current_deci * 100) / target_deci;
        result.pct = std::clamp(pct, 0, 100);
    }

    // Determine status using shared tolerance constant. Classified in
    // decidegrees against the displayed reading so the glyph matches both the
    // string above and the temp_display card showing the same heater.
    const HeatState state =
        classify_heat_state(shown_deci, target_deci, kDefaultAtTempToleranceDeci);
    result.state = state;

    // Get color from the same heating state logic
    result.color = get_heating_state_color(state);

    return result;
}

// Used by cooldown's multi-line gcode batch and IMoonrakerAPI::set_temperature().
const char* build_heater_gcode(const std::string& heater_full_name, int target_deci, char* buffer,
                               size_t buffer_size, bool use_m141) {
    if (heater_full_name.empty()) {
        return nullptr;
    }

    if (use_m141) {
        std::snprintf(buffer, buffer_size, "M141 S%d", deci_to_degrees(target_deci));
        return buffer;
    }

    if (heater_full_name.rfind("temperature_fan ", 0) == 0) {
        std::string fan_name = heater_full_name.substr(16);
        std::snprintf(buffer, buffer_size,
                      "SET_TEMPERATURE_FAN_TARGET TEMPERATURE_FAN=%s TARGET=%d", fan_name.c_str(),
                      deci_to_degrees(target_deci));
    } else if (heater_full_name.rfind("heater_generic ", 0) == 0) {
        std::string object_name = heater_full_name.substr(15);
        std::snprintf(buffer, buffer_size, "SET_HEATER_TEMPERATURE HEATER=%s TARGET=%d",
                      object_name.c_str(), deci_to_degrees(target_deci));
    } else {
        // Bare heater names (extruder, heater_bed, etc.)
        std::snprintf(buffer, buffer_size, "SET_HEATER_TEMPERATURE HEATER=%s TARGET=%d",
                      heater_full_name.c_str(), deci_to_degrees(target_deci));
    }

    return buffer;
}

bool chamber_uses_m141(const std::string& heater_full_name, const std::string& chamber_heater_name,
                       bool m141_available, std::optional<bool> m141_sets_heater) {
    return m141_available && !heater_full_name.empty() && !chamber_heater_name.empty() &&
           heater_full_name == chamber_heater_name &&
           m141_sets_heater != std::optional<bool>(false);
}

ChamberSetpoint chamber_effective_setpoint(int heater_target_deci, int fan_target_deci,
                                           int fan_resting_deci) {
    // The one rule for the effective setpoint, applied by
    // PrinterTemperatureState on every status frame:
    // heater wins; the fan target is always the effective setpoint when
    // it holds one, and is labeled Resting when it equals the configured resting
    // target — the state M141 S0 parks the fan at on the K2 and that a deliberate
    // set equal to resting is byte-identical to. The number is displayed either
    // way; Resting only changes which glyph sits beside it.
    if (heater_target_deci > 0)
        return {heater_target_deci, helix::ChamberMode::Heating};
    if (fan_target_deci > 0) {
        return {fan_target_deci, fan_target_deci == fan_resting_deci
                                     ? helix::ChamberMode::Resting
                                     : helix::ChamberMode::Maintaining};
    }
    return {0, helix::ChamberMode::Off};
}

const char* chamber_mode_word(helix::ChamberMode mode) {
    switch (mode) {
    case helix::ChamberMode::Heating:
        return "Heating";
    case helix::ChamberMode::Maintaining:
        return "Maintaining";
    case helix::ChamberMode::Resting:
        return "Auto";
    default:
        return "Off";
    }
}

// Map a thermal classification onto the status-area states. Chamber Neutral
// (maintaining at or below the cooling ceiling) is the "holding, satisfied"
// answer, so it reads as Ready rather than None.
static HeaterStatusState status_state_of(HeatState heat) {
    switch (heat) {
    case HeatState::Heating:
        return HeaterStatusState::Heating;
    case HeatState::AtTemp:
    case HeatState::Neutral:
        return HeaterStatusState::Ready;
    case HeatState::Cooling:
        return HeaterStatusState::Cooling;
    case HeatState::Off:
        break;
    }
    return HeaterStatusState::None;
}

HeaterStatus classify_heater_status(int current_deci, int target_deci, int power_pct,
                                    helix::ChamberMode mode) {
    HeaterStatus status;
    status.heat = classify_heat_state_with_mode(displayed_deci(current_deci), target_deci, mode,
                                                kDefaultAtTempToleranceDeci);
    status.state = status_state_of(status.heat);
    // Resting holds at its ceiling as Neutral, which reads Ready — but the
    // check glyph means "your deliberate setpoint is satisfied". The standing
    // setpoint is the machine's own behavior, so it takes the auto glyph.
    if (mode == helix::ChamberMode::Resting && status.state == HeaterStatusState::Ready) {
        status.state = HeaterStatusState::Auto;
    }
    if (power_pct > 0) {
        status.duty = std::to_string(power_pct) + "%";
    }
    return status;
}

std::string heater_keypad_title(HeaterType type) {
    switch (type) {
    case HeaterType::Nozzle:
        return ToolState::instance().nozzle_label();
    case HeaterType::Bed:
        return lv_tr("Bed");
    case HeaterType::Chamber:
        return lv_tr("Chamber");
    }
    return {};
}

std::string nozzle_display_name(const std::string& extruder_name, const std::string& discovered) {
    const auto& tools = ToolState::instance();
    if (tools.tools_are_lanes() && tools.names_mounted_nozzle()) {
        for (const PhysicalHead& head : tools.physical_heads()) {
            if (head.extruder_name == extruder_name) {
                return tools.nozzle_label(head.tool_indices.front());
            }
        }
        // An extruder no lane feeds is still a head, named by its extruder.
        if (const auto number = tool_number_for_extruder(extruder_name)) {
            return std::string(lv_tr("Nozzle")) + " " +
                   head_number_or_name(HeadIdentity{{}, *number, {}});
        }
    }
    return discovered;
}

std::string nozzle_display_name(const helix::PrinterTemperatureState& temps,
                                const std::string& extruder_name) {
    const auto& extruders = temps.extruders();
    const auto it = extruders.find(extruder_name);
    return nozzle_display_name(extruder_name,
                               it != extruders.end() ? it->second.display_name : std::string());
}

std::string build_cooldown_gcode(const std::string& macro_gcode,
                                 const std::vector<std::string>& extruder_names,
                                 const std::string& chamber_heater_name) {
    if (!helix::is_default_cooldown_gcode(macro_gcode)) {
        return macro_gcode;
    }

    // The default macro already names the primary extruder.
    std::vector<std::string> extra_extruders;
    for (const auto& name : extruder_names) {
        if (name != "extruder") {
            extra_extruders.push_back(name);
        }
    }
    // Shorter first, so extruder2 precedes extruder10.
    std::sort(extra_extruders.begin(), extra_extruders.end(),
              [](const std::string& a, const std::string& b) {
                  return a.size() != b.size() ? a.size() < b.size() : a < b;
              });
    extra_extruders.erase(std::unique(extra_extruders.begin(), extra_extruders.end()),
                          extra_extruders.end());

    std::string gcode = macro_gcode;
    char line[128];
    auto append_off = [&](const std::string& heater) {
        if (build_heater_off_gcode(heater, line, sizeof(line))) {
            gcode += "\n";
            gcode += line;
        }
    };
    for (const auto& name : extra_extruders) {
        append_off(name);
    }
    append_off(chamber_heater_name);
    return gcode;
}

std::string resolve_cooldown_gcode(const helix::PrinterTemperatureState& temps) {
    auto* cfg = helix::Config::get_instance();
    helix::MacroConfig default_cooldown{"Cool Down", helix::kDefaultCooldownGcode};
    const auto cooldown = cfg->get_macro("cooldown", default_cooldown);

    std::vector<std::string> extruder_names;
    extruder_names.reserve(temps.extruders().size());
    for (const auto& [name, info] : temps.extruders()) {
        extruder_names.push_back(name);
    }
    return build_cooldown_gcode(cooldown.gcode, extruder_names, temps.chamber_heater_name());
}

namespace {

/// Marks the observer that carries a subject's shown reading. Never acts: notifies only
/// keep it attached, and LVGL frees its user data when the subject is reset or freed.
void shown_reading_marker_cb(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {}

/// The value @p subject's readouts show, kept on the subject itself, so it dies with
/// the subject and a subject made later at the same address starts from its own
/// reading. Created only when @p create (a viewer watches), so a screen nobody has
/// watched carries none; nullptr when there is none.
int* shown_reading_slot(lv_subject_t* subject, bool create, bool& fresh) {
    for (auto* o = static_cast<lv_observer_t*>(lv_ll_get_head(&subject->subs_ll)); o;
         o = static_cast<lv_observer_t*>(lv_ll_get_next(&subject->subs_ll, o))) {
        if (o->cb == shown_reading_marker_cb) {
            fresh = false;
            return static_cast<int*>(o->user_data);
        }
    }
    fresh = true;
    if (!create) {
        return nullptr;
    }
    auto* shown = static_cast<int*>(lv_malloc(sizeof(int)));
    if (!shown) {
        return nullptr;
    }
    *shown = lv_subject_get_int(subject);
    lv_observer_t* marker = lv_subject_add_observer(subject, shown_reading_marker_cb, shown);
    if (!marker) {
        lv_free(shown);
        return nullptr;
    }
    marker->auto_free_user_data = 1;
    return shown;
}

} // namespace

int displayed_reading_deci(lv_subject_t* subject) {
    if (!subject) {
        return 0;
    }
    const int reading = lv_subject_get_int(subject);
    if (subject->type != LV_SUBJECT_TYPE_INT) {
        return reading; // a deinitialized subject takes no observers until it is set up again
    }
    const bool watching = helix::RemoteScreenSettingsManager::instance().viewer_watching();
    bool fresh = false;
    int* shown = shown_reading_slot(subject, watching, fresh);
    if (!shown) {
        return reading;
    }
    // A hold starts from the first reading a viewer sees; after the viewer, readings
    // pass straight through and keep the slot current for the next one.
    *shown = (fresh || !watching) ? reading : held_reading_deci(*shown, reading);
    return *shown;
}

namespace {

/// Set while an edge observer is being added: LVGL calls it once on the spot, which is
/// no edge.
bool s_adding_edge_observer = false;

/// True on the notify that says the last viewer left.
bool viewer_just_left(lv_subject_t* watching) {
    return !s_adding_edge_observer && lv_subject_get_int(watching) == 0;
}

/// What an edge observer does on the edge: re-run the widget's readouts whose callback
/// is `readout`, or call `pull(self)`. Allocated with the observer, freed with it.
struct EdgeAction {
    lv_observer_cb_t readout = nullptr;
    void (*pull)(void* self) = nullptr;
    void* self = nullptr;
};

/// Binds @p edge_cb to the viewer-watching subject on @p obj with @p action. LVGL removes
/// it, and frees the action, with @p obj.
void add_viewer_edge_observer(lv_obj_t* obj, lv_observer_cb_t edge_cb, const EdgeAction& action) {
    lv_subject_t* watching =
        helix::RemoteScreenSettingsManager::instance().subject_viewer_watching();
    if (!obj || !watching || watching->type != LV_SUBJECT_TYPE_INT) {
        return; // no screen server set up: nobody can watch
    }
    auto* held = static_cast<EdgeAction*>(lv_malloc(sizeof(EdgeAction)));
    if (!held) {
        return;
    }
    *held = action;
    s_adding_edge_observer = true;
    lv_observer_t* edge = lv_subject_add_observer_obj(watching, edge_cb, obj, held);
    s_adding_edge_observer = false;
    if (!edge) {
        lv_free(held);
        return;
    }
    edge->auto_free_user_data = 1;
}

/// Runs again every observer bound to @p edge's widget whose callback is @p readout_cb,
/// on its own subject. LVGL lists a widget's bound observers as events whose callback
/// is its private unsubscribe-on-delete hook, and the edge observer's own event names
/// that hook. Only observers alive on the widget are reached, so no subject pointer is
/// kept anywhere.
void rerun_bound_readouts(lv_observer_t* edge, lv_observer_cb_t readout_cb) {
    auto* obj = static_cast<lv_obj_t*>(lv_observer_get_target(edge));
    const uint32_t count = lv_obj_get_event_count(obj);
    lv_event_cb_t bound_hook = nullptr;
    for (uint32_t i = 0; i < count && !bound_hook; ++i) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc && dsc->user_data == edge) {
            bound_hook = dsc->cb;
        }
    }
    if (!bound_hook) {
        return;
    }
    for (uint32_t i = 0; i < count; ++i) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (!dsc || dsc->cb != bound_hook || dsc->user_data == edge) {
            continue;
        }
        auto* o = static_cast<lv_observer_t*>(dsc->user_data);
        if (o->cb == readout_cb) {
            readout_cb(o, o->subject);
        }
    }
}

void rerun_edge_cb(lv_observer_t* edge, lv_subject_t* watching) {
    if (viewer_just_left(watching)) {
        rerun_bound_readouts(edge, static_cast<EdgeAction*>(edge->user_data)->readout);
    }
}

void pull_edge_cb(lv_observer_t* edge, lv_subject_t* watching) {
    if (viewer_just_left(watching)) {
        const auto* action = static_cast<EdgeAction*>(edge->user_data);
        action->pull(action->self);
    }
}

} // namespace

void rerender_when_viewer_leaves(lv_obj_t* obj, lv_observer_cb_t readout_cb) {
    add_viewer_edge_observer(obj, rerun_edge_cb, EdgeAction{readout_cb, nullptr, nullptr});
}

void on_viewer_leaves(lv_obj_t* obj, void (*refresh)(void* self), void* self) {
    add_viewer_edge_observer(obj, pull_edge_cb, EdgeAction{nullptr, refresh, self});
}

void stop_viewer_leaves(lv_obj_t* obj) {
    lv_subject_t* watching =
        helix::RemoteScreenSettingsManager::instance().subject_viewer_watching();
    if (obj && watching && watching->type == LV_SUBJECT_TYPE_INT) {
        lv_obj_remove_from_subject(obj, watching);
    }
}

} // namespace temperature
} // namespace ui
} // namespace helix
