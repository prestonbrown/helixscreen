// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_temperature_utils.h"

#include "app_globals.h"
#include "config.h"
#include "core/subject.h"
#include "core/temperature_units.h"
#include "display_numbering.h"
#include "klipper_extruder_naming.h"
#include "lvgl.h"
#include "lvgl/src/core/lv_observer_private.h" // observer cb, target, user_cb, auto-free flag
#include "lvgl/src/misc/lv_event_private.h"    // lv_event_dsc_t: a widget's bound observers
#include "moonraker_types.h"
#include "printer_state.h"
#include "remote_screen_settings_manager.h"
#include "safety_settings_manager.h"
#include "sort_small.h"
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

using helix::temperature_rules::build_heater_off_gcode;
using helix::temperature_rules::deci_to_degrees;
using helix::temperature_rules::format_temp_number;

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
    auto& temps = get_printer_state().temperature_state();
    auto* subj = temps.get_active_extruder_temp_subject();
    const int current = subj ? deci_to_degrees(lv_subject_get_int(subj)) : 0;
    return is_extrusion_safe(current, extrusion_floor_c(limits, temps.active_extruder_name()));
}

int extrusion_floor_c(const SafetyLimits& limits, const std::string& extruder) {
    // Klipper checks the heater's own minimum; a nozzle that shares a motor may state it in
    // either section, and the higher one is safe for both.
    const std::string motor = ToolState::instance().motor_for_nozzle(extruder);
    const int configured = static_cast<int>(std::ceil(
        std::max(limits.min_extrude_temp_for(extruder), limits.min_extrude_temp_for(motor))));
    return std::max(configured, ToolState::instance().min_extrude_floor_c());
}

int nozzle_max_temp_c(const SafetyLimits& limits, const std::string& extruder) {
    return static_cast<int>(std::floor(limits.max_temp_for(extruder)));
}

const char* get_extrusion_safety_status(int current_temp, int min_extrusion_temp) {
    if (current_temp >= min_extrusion_temp) {
        return lv_tr("Ready");
    }

    static char status_buf[64];
    const std::string deficit = units::format_display_temp_delta(min_extrusion_temp - current_temp);
    snprintf(status_buf, sizeof(status_buf), lv_tr("Heating (%s below minimum)"), deficit.c_str());
    return status_buf;
}

// Formatting Functions

namespace {
int in_display_unit(int celsius) {
    return units::to_display_temp_whole(celsius);
}
} // namespace

char* format_temperature(int temp, char* buffer, size_t buffer_size) {
    snprintf(buffer, buffer_size, "%d%s", in_display_unit(temp), units::display_temp_symbol());
    return buffer;
}

char* format_temperature_pair(int current, int target, char* buffer, size_t buffer_size,
                              bool with_unit) {
    const char* unit = with_unit ? units::display_temp_symbol() : "";
    if (target <= 0) {
        snprintf(buffer, buffer_size, "%d / —%s", in_display_unit(current), unit);
    } else {
        snprintf(buffer, buffer_size, "%d / %d%s", in_display_unit(current),
                 in_display_unit(target), unit);
    }
    return buffer;
}

char* format_temperature_pair_f(float current, float target, char* buffer, size_t buffer_size) {
    char current_buf[16];
    format_temp_number(current, current_buf, sizeof(current_buf));
    const char* unit = units::display_temp_symbol();
    if (target <= 0.0f) {
        snprintf(buffer, buffer_size, "%s / —%s", current_buf, unit);
    } else {
        char target_buf[16];
        format_temp_number(target, target_buf, sizeof(target_buf));
        snprintf(buffer, buffer_size, "%s / %s%s", current_buf, target_buf, unit);
    }
    return buffer;
}

char* format_target_or_off(int target, char* buffer, size_t buffer_size) {
    if (target <= 0) {
        snprintf(buffer, buffer_size, "—%s", units::display_temp_symbol());
    } else {
        snprintf(buffer, buffer_size, "%d%s", in_display_unit(target),
                 units::display_temp_symbol());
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
    const char* unit = with_unit ? units::display_temp_symbol() : "";
    if (min_temp == max_temp || min_temp <= 0) {
        snprintf(buffer, buffer_size, "%d%s", in_display_unit(max_temp), unit);
    } else {
        // Translated for the separator: Japanese writes a range with "〜".
        snprintf(buffer, buffer_size, lv_tr("%d-%d"), in_display_unit(min_temp),
                 in_display_unit(max_temp));
        size_t len = strlen(buffer);
        snprintf(buffer + len, buffer_size - len, "%s", unit);
    }
    return buffer;
}

// Display Color Functions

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

// Heater Display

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
        std::snprintf(buf, sizeof(buf), "%d / %d%s", in_display_unit(current_deg),
                      in_display_unit(target_deg), units::display_temp_symbol());
    } else {
        format_temperature(current_deg, buf, sizeof(buf));
    }
    result.temp = buf;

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

    result.color = get_heating_state_color(state);

    return result;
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
                   active_head_badge_label(HeadIdentity{{}, *number, {}});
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
    helix::sort_small(extra_extruders.begin(), extra_extruders.end(),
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
    if (!helix::subject_is_live(subject)) {
        return reading; // a reset subject refuses observers until it is set up again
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

/// Binds @p edge_cb to the viewer-watching subject on @p obj, carrying @p fn in the
/// observer's spare function slot and @p user_data in its data. LVGL removes it with
/// @p obj.
void add_viewer_edge_observer(lv_obj_t* obj, lv_observer_cb_t edge_cb, void (*fn)(void),
                              void* user_data) {
    lv_subject_t* watching =
        helix::RemoteScreenSettingsManager::instance().subject_viewer_watching();
    if (!obj || !helix::subject_is_live(watching)) {
        return; // no screen server set up: nobody can watch
    }
    s_adding_edge_observer = true;
    lv_observer_t* edge = lv_subject_add_observer_obj(watching, edge_cb, obj, user_data);
    s_adding_edge_observer = false;
    if (edge) {
        edge->user_cb = fn;
    }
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
        rerun_bound_readouts(edge, reinterpret_cast<lv_observer_cb_t>(edge->user_cb));
    }
}

void pull_edge_cb(lv_observer_t* edge, lv_subject_t* watching) {
    if (viewer_just_left(watching)) {
        reinterpret_cast<void (*)(void*)>(edge->user_cb)(edge->user_data);
    }
}

} // namespace

void rerender_when_viewer_leaves(lv_obj_t* obj, lv_observer_cb_t readout_cb) {
    add_viewer_edge_observer(obj, rerun_edge_cb, reinterpret_cast<void (*)(void)>(readout_cb),
                             nullptr);
}

void on_viewer_leaves(lv_obj_t* obj, void (*refresh)(void* self), void* self) {
    add_viewer_edge_observer(obj, pull_edge_cb, reinterpret_cast<void (*)(void)>(refresh), self);
}

void stop_viewer_leaves(lv_obj_t* obj) {
    lv_subject_t* watching =
        helix::RemoteScreenSettingsManager::instance().subject_viewer_watching();
    if (obj && helix::subject_is_live(watching)) {
        lv_obj_remove_from_subject(obj, watching);
    }
}

} // namespace temperature
} // namespace ui
} // namespace helix
