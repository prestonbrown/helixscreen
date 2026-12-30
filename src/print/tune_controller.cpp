// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "tune_controller.h"

#include "app_globals.h"
#include "config.h"
#include "filament_database.h"
#include "format_utils.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "pa_tuning.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "spdlog/spdlog.h"
#include "system/notify_tr.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>

namespace helix::tune {

int step_percent(int current, int delta, int lo, int hi) {
    const int target = current + delta;
    if (delta > 0 && target > hi) {
        return std::max(current, hi);
    }
    if (delta < 0 && target < lo) {
        return std::min(current, lo);
    }
    return target;
}

int step_speed_percent(int current, int delta) {
    return step_percent(current, delta, kSpeedMinPct, kSpeedMaxPct);
}

int step_flow_percent(int current, int delta) {
    return step_percent(current, delta, kFlowMinPct, kFlowMaxPct);
}

namespace {

std::string step_pick_key(StepValue value) {
    return Config::get_instance()->df() +
           (value == StepValue::Speed ? "tune/speed_step" : "tune/flow_step");
}

} // namespace

int step_pick(StepValue value) {
    const int fallback = value == StepValue::Speed ? 1 : 0;
    const int pick = Config::get_instance()->get<int>(step_pick_key(value), fallback);
    return pick >= 0 && pick < kStepPickCount ? pick : fallback;
}

void set_step_pick(StepValue value, int pick) {
    if (pick < 0 || pick >= kStepPickCount) {
        return;
    }
    Config* config = Config::get_instance();
    config->set<int>(step_pick_key(value), pick);
    config->save();
}

int physical_step_percent(double step, double rate_at_100, int max_pct) {
    if (rate_at_100 <= 0) {
        return 1;
    }
    const double pct = step / rate_at_100 * 100.0;
    return static_cast<int>(std::lround(std::clamp(pct, 1.0, static_cast<double>(max_pct))));
}

SendResult send_result(const MoonrakerError& err) {
    return err.type == MoonrakerErrorType::TIMEOUT ? SendResult::Unanswered : SendResult::Failed;
}

namespace {

/// Send @p gcode and tell @p on_reply how it ended. @p what names the value in the log,
/// @p failed is the message an error shows.
void send(IMoonrakerAPI* api, const std::string& gcode, const char* what, const char* failed,
          SendReply on_reply) {
    if (!on_reply) {
        on_reply = [](SendResult) {};
    }
    if (!api) {
        on_reply(SendResult::Failed);
        return;
    }
    api->execute_gcode(
        gcode,
        [gcode, on_reply]() {
            spdlog::debug("[TuneController] {} done", gcode);
            on_reply(SendResult::Done);
        },
        [what, failed, on_reply](const MoonrakerError& err) {
            spdlog::error("[TuneController] Failed to set {}: {}", what, err.message);
            helix::notify_error_tr(failed, err);
            on_reply(send_result(err));
        },
        // It waits its turn behind a heat-up, which is no failure.
        IMoonrakerAPI::kMacroTimeoutMs, /*silent=*/false,
        [on_reply]() { on_reply(SendResult::Unanswered); });
}

} // namespace

void set_speed_percent(IMoonrakerAPI* api, int pct, SendReply on_reply) {
    send(api, "M220 S" + std::to_string(std::max(pct, 1)), "speed",
         TR_NOOP("Failed to set print speed: {}"), std::move(on_reply));
}

void set_flow_percent(IMoonrakerAPI* api, int pct, SendReply on_reply) {
    send(api, "M221 S" + std::to_string(std::max(pct, 1)), "flow",
         TR_NOOP("Failed to set flow rate: {}"), std::move(on_reply));
}

bool pressure_advance_is_nonlinear(const std::string& extruder) {
    return get_printer_state().temperature_state().extruder_pa_model(extruder).nonlinear();
}

void set_pressure_advance(IMoonrakerAPI* api, const std::string& extruder, float k,
                          SendReply on_reply) {
    const bool nonlinear = !extruder.empty() && pressure_advance_is_nonlinear(extruder);
    if (nonlinear) {
        spdlog::warn("[TuneController] Not sending ADVANCE= to {}: it runs a nonlinear model",
                     extruder);
    }
    if (!api || extruder.empty() || nonlinear) {
        if (on_reply) {
            on_reply(SendResult::Failed);
        }
        return;
    }
    send(api, helix::pa::set_pa_gcode(extruder, helix::pa::clamp_k(k)), "pressure advance",
         TR_NOOP("Failed to set pressure advance: {}"), std::move(on_reply));
}

std::optional<float> pressure_advance_from_subject(int value) {
    if (value < 0) {
        return std::nullopt;
    }
    return static_cast<float>(value) / 10000.0f;
}

std::string pressure_advance_text(int subject_value) {
    const auto k = pressure_advance_from_subject(subject_value);
    return k ? helix::pa::format_k(*k) : std::string("--");
}

double volumetric_flow_mm3_s(int extruder_velocity_centimm_s, float filament_diameter_mm) {
    // A retract moves the extruder backwards; no filament is flowing then.
    return std::max(0.0, (extruder_velocity_centimm_s / 100.0) *
                             filament::cross_section_mm2(filament_diameter_mm));
}

SpeedFlowText status_speed_flow_text(bool physical_units, int speed_pct, int flow_pct,
                                     int live_velocity_mm_s, int extruder_velocity_centimm_s,
                                     float filament_diameter_mm) {
    char speed[32];
    char flow[32];
    if (physical_units) {
        std::snprintf(speed, sizeof(speed), "%s", live_speed_text(live_velocity_mm_s).c_str());
        std::snprintf(
            flow, sizeof(flow), "%s",
            live_flow_text(volumetric_flow_mm3_s(extruder_velocity_centimm_s, filament_diameter_mm))
                .c_str());
    } else {
        helix::format::format_percent(speed_pct, speed, sizeof(speed));
        helix::format::format_percent(flow_pct, flow, sizeof(flow));
    }
    return {speed, flow};
}

std::string live_speed_text(int live_velocity_mm_s) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%d mm/s", live_velocity_mm_s);
    return buf;
}

std::string accel_limit_text(int max_accel_mm_s2) {
    char buf[24];
    const int hundreds = (max_accel_mm_s2 + 50) / 100;
    if (max_accel_mm_s2 < 1000) {
        std::snprintf(buf, sizeof(buf), "%d", max_accel_mm_s2);
    } else if (hundreds % 10 == 0) {
        std::snprintf(buf, sizeof(buf), "%dk", hundreds / 10);
    } else {
        std::snprintf(buf, sizeof(buf), "%d.%dk", hundreds / 10, hundreds % 10);
    }
    return buf;
}

std::string live_flow_text(double flow_mm3_s) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "%.1f mm\xC2\xB3/s", flow_mm3_s);
    return buf;
}

std::string live_rates_text(int live_velocity_mm_s, double flow_mm3_s, int max_accel_mm_s2) {
    std::string speed = live_speed_text(live_velocity_mm_s);
    if (max_accel_mm_s2 > 0) {
        speed += " \xC2\xB7 " + accel_limit_text(max_accel_mm_s2);
    }
    return speed + "\n" + live_flow_text(flow_mm3_s);
}

} // namespace helix::tune
