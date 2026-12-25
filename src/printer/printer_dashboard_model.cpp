// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "printer_dashboard_model.h"

#include "core/gcode_filename.h"
#include "core/temperature_units.h"
#include "display_format.h"
#include "format_utils.h"
#include "json_utils.h"
#include "klippy_state.h"
#include "tile_grid_fit.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "hv/json.hpp"

namespace helix::dashboard {

namespace {

using json_util::read_field;

/// Stores @p value in @p field when present and different; records the change.
template <typename T> void take(T& field, const std::optional<T>& value, bool& changed) {
    if (value && field != *value) {
        field = *value;
        changed = true;
    }
}

/// A temperature rounded to the whole degree the tile shows.
void take_temp(double& field, const std::optional<double>& value, bool& changed) {
    if (!value) {
        return;
    }
    if (std::lround(field) != std::lround(*value)) {
        changed = true;
    }
    field = *value;
}

/// A progress fraction counts as changed at the percent the tile shows.
void take_progress(double& field, const std::optional<double>& value, bool& changed) {
    if (!value) {
        return;
    }
    if (field < 0.0 || std::lround(field * 100.0) != std::lround(*value * 100.0)) {
        changed = true;
    }
    field = *value;
}

} // namespace

bool apply_status(PeerStatus& status, const nlohmann::json& objects, const std::string& extruder,
                  const std::string& bed) {
    if (!objects.is_object()) {
        return false;
    }
    bool changed = false;

    if (const auto* webhooks = json_util::find_object(objects, "webhooks")) {
        take(status.klippy_state, read_field<std::string>(*webhooks, "state"), changed);
        take(status.klippy_message, read_field<std::string>(*webhooks, "state_message"), changed);
    }

    if (const auto* stats = json_util::find_object(objects, "print_stats")) {
        if (const auto state = read_field<std::string>(*stats, "state")) {
            const PrintJobState job = parse_print_job_state(state->c_str());
            if (!status.job_known || status.job != job) {
                status.job = job;
                status.job_known = true;
                changed = true;
            }
        }
        take(status.filename, read_field<std::string>(*stats, "filename"), changed);
        // Whole seconds; the tile's time left moves with them.
        if (const auto duration = read_field<double>(*stats, "print_duration")) {
            const int secs = static_cast<int>(*duration);
            if (secs != status.print_duration_s) {
                status.print_duration_s = secs;
                changed = true;
            }
        }
        if (const auto* info = json_util::find_object(*stats, "info")) {
            // Klipper sends null for a layer count the slicer never declared.
            if (const auto* layer = json_util::find_member(*info, "current_layer")) {
                take(status.current_layer,
                     std::optional<int>(layer->is_number() ? layer->get<int>() : -1), changed);
            }
            if (const auto* total = json_util::find_member(*info, "total_layer")) {
                take(status.total_layer,
                     std::optional<int>(total->is_number() ? total->get<int>() : -1), changed);
            }
        }
    }

    if (const auto* display = json_util::find_object(objects, "display_status")) {
        take_progress(status.display_progress, read_field<double>(*display, "progress"), changed);
    }
    if (const auto* sdcard = json_util::find_object(objects, "virtual_sdcard")) {
        take_progress(status.file_progress, read_field<double>(*sdcard, "progress"), changed);
    }
    if (const auto* heater = json_util::find_object(objects, extruder)) {
        take_temp(status.extruder_temp, read_field<double>(*heater, "temperature"), changed);
        take_temp(status.extruder_target, read_field<double>(*heater, "target"), changed);
    }
    if (const auto* heater = json_util::find_object(objects, bed)) {
        take_temp(status.bed_temp, read_field<double>(*heater, "temperature"), changed);
        take_temp(status.bed_target, read_field<double>(*heater, "target"), changed);
    }
    return changed;
}

TileState classify(const PeerStatus& status) {
    switch (status.reach) {
    case Reach::Connecting:
        return TileState::Connecting;
    case Reach::Offline:
        return TileState::Offline;
    case Reach::Online:
        break;
    }
    if (!status.klippy_state.empty()) {
        const auto klippy = parse_klippy_state(status.klippy_state);
        if (!klippy || *klippy != KlippyState::READY) {
            return TileState::Unavailable;
        }
    }
    if (!status.job_known) {
        return TileState::Connecting;
    }
    // RAW_PRINT_STATE_OK: a watched printer has no PrinterState or lifecycle; the tile
    // shows the print_stats.state that printer reports, and a start macro reads as printing.
    switch (status.job) {
    case PrintJobState::PRINTING:
        return TileState::Printing;
    case PrintJobState::PAUSED:
        return TileState::Paused;
    case PrintJobState::COMPLETE:
        return TileState::Complete;
    case PrintJobState::CANCELLED:
        return TileState::Canceled;
    case PrintJobState::ERROR:
        return TileState::Error;
    // RAW_PRINT_STATE_OK: the same print_stats.state switch as above.
    case PrintJobState::STANDBY:
        break;
    }
    return TileState::Idle;
}

bool idle_proven(const PeerStatus& status) {
    const TileState state = classify(status);
    return state == TileState::Idle || state == TileState::Complete || state == TileState::Canceled;
}

double job_progress(const PeerStatus& status) {
    if (status.display_progress > 0.0) {
        return std::min(status.display_progress, 1.0);
    }
    if (status.file_progress >= 0.0) {
        return std::min(status.file_progress, 1.0);
    }
    return status.display_progress;
}

std::vector<size_t> tile_order(const std::vector<TileState>& states) {
    std::vector<size_t> order(states.size());
    for (size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
    }
    std::stable_partition(order.begin(), order.end(),
                          [&states](size_t i) { return needs_attention(states[i]); });
    return order;
}

DashboardGrid fit_dashboard_grid(int count, int box_w, int box_h, int gap, int min_tile_w,
                                 int min_tile_h, int max_cols) {
    DashboardGrid grid;
    if (count <= 0 || box_w <= 0 || box_h <= 0) {
        return grid;
    }
    // The most tiles that all fit on one screen, up to every tile.
    for (int shown = count; shown >= 1; --shown) {
        const ui::TileGridFit fit = ui::fit_tile_grid(shown, box_w, box_h, gap, gap, min_tile_w,
                                                      min_tile_h, max_cols, max_cols);
        if (!fit.fits) {
            continue;
        }
        grid.cols = fit.cols;
        grid.tile_w = fit.tile_w;
        grid.tile_h = fit.tile_h;
        grid.rows = (count + fit.cols - 1) / fit.cols;
        return grid;
    }
    grid.use_rows = true;
    grid.rows = count;
    return grid;
}

TileDetail detail_for_tile(int tile_w, int tile_h, int line_h) {
    if (line_h <= 0) {
        return TileDetail::Small;
    }
    const double lines_tall = static_cast<double>(tile_h) / line_h;
    const double lines_wide = static_cast<double>(tile_w) / line_h;
    if (lines_tall >= 9.0 && lines_wide >= 15.0) {
        return TileDetail::Large;
    }
    if (lines_tall >= 6.0 && lines_wide >= 8.0) {
        return TileDetail::Medium;
    }
    return TileDetail::Small;
}

namespace {

std::string heaters_line(const PeerStatus& s) {
    auto deg = [](double v) {
        return std::to_string(helix::units::to_display_temp_whole(v)) + "°";
    };
    auto heater = [&](const char* label, double temp, double target) {
        std::string out = std::string(lv_tr(label)) + " " + deg(temp);
        if (target > 0.0) {
            out += " / " + deg(target);
        }
        return out;
    };
    return heater("Nozzle", s.extruder_temp, s.extruder_target) + "  " +
           heater("Bed", s.bed_temp, s.bed_target);
}

std::string layer_line(const PeerStatus& s) {
    if (s.current_layer < 0 || s.total_layer <= 0) {
        return {};
    }
    return std::string(lv_tr("Layer")) + " " + std::to_string(s.current_layer) + " / " +
           std::to_string(s.total_layer);
}

std::string dot_join(const std::string& a, const std::string& b) {
    if (a.empty()) {
        return b;
    }
    if (b.empty()) {
        return a;
    }
    return a + " · " + b;
}

std::string unavailable_headline(const std::string& klippy_state) {
    if (klippy_state == "shutdown") {
        return lv_tr("Shutdown");
    }
    if (klippy_state == "startup") {
        return lv_tr("Starting");
    }
    return lv_tr("Klipper Error");
}

} // namespace

TileText tile_text(const PeerStatus& status, TileState state, int time_left_s, double now_epoch_s,
                   double last_seen_epoch_s) {
    TileText text;
    const double progress = job_progress(status);
    const int percent = progress >= 0.0
                            ? static_cast<int>(std::lround(std::clamp(progress, 0.0, 1.0) * 100.0))
                            : -1;
    const std::string job =
        status.filename.empty() ? std::string{} : gcode::get_job_display_name(status.filename);
    const std::string percent_text = percent >= 0 ? std::to_string(percent) + "%" : std::string{};

    switch (state) {
    case TileState::Connecting:
        text.headline = lv_tr("Connecting...");
        break;
    case TileState::Offline:
        text.headline = lv_tr("Offline");
        if (last_seen_epoch_s > 0.0 && now_epoch_s >= last_seen_epoch_s) {
            text.detail = fmt::format(fmt::runtime(lv_tr("Last seen {}")),
                                      display_format::format_relative_time(static_cast<uint64_t>(
                                          (now_epoch_s - last_seen_epoch_s) * 1000.0)));
        }
        break;
    case TileState::Unavailable:
        text.headline = unavailable_headline(status.klippy_state);
        text.detail = status.klippy_message;
        break;
    case TileState::Idle:
        text.headline = lv_tr("Ready");
        text.detail = heaters_line(status);
        break;
    case TileState::Printing:
    case TileState::Paused:
        if (time_left_s >= 0) {
            text.headline = format::duration(time_left_s);
        } else {
            text.headline = percent_text.empty() ? std::string("--") : percent_text;
        }
        text.detail = dot_join(job, percent_text);
        text.extra = dot_join(layer_line(status), heaters_line(status));
        text.progress = std::max(percent, 0);
        break;
    case TileState::Complete:
    case TileState::Canceled:
    case TileState::Error: {
        text.headline = state == TileState::Complete   ? lv_tr("Done")
                        : state == TileState::Canceled ? lv_tr("Canceled")
                                                       : lv_tr("Failed");
        std::string when;
        if (status.job_end_time > 0.0 && now_epoch_s >= status.job_end_time) {
            when = display_format::format_relative_time(
                static_cast<uint64_t>((now_epoch_s - status.job_end_time) * 1000.0));
        }
        text.detail = dot_join(job, when);
        text.extra = heaters_line(status);
        break;
    }
    }
    return text;
}

} // namespace helix::dashboard
