// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_tuning.h"

#include "json_utils.h"
#include "max_flow.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cmath>

#include "hv/json.hpp"

namespace helix::pa {

namespace {

/// Base layers above the first layer, before band 0.
int base_layers(const TowerGeometry& g) {
    return std::max(0, static_cast<int>(std::lround(g.base_mm / g.layer_mm)));
}

int layers_per_band(const TowerGeometry& g) {
    return std::max(1, static_cast<int>(std::lround(g.band_mm / g.layer_mm)));
}

using tuning::e_per_mm;

/// Line width every loop prints at.
double line_width(const TestPrintParams& p) {
    return tuning::line_width_mm(p.nozzle_diameter_mm);
}

/// Path length of one square loop with half-width `half`.
double loop_length(double half) {
    return 8.0 * half;
}

double layer_height_of(const TowerGeometry& g, int layer) {
    return layer <= 1 ? g.first_layer_mm : g.layer_mm;
}

/// Brim loops outside the tower on the first layer, for adhesion.
constexpr int kBrimLoops = 4;

/// Total extrusion path for one layer, and the loops that make it.
struct LayerPlan {
    std::vector<double> halves; ///< loop half-widths, printed in this order
};

LayerPlan plan_layer(const TestPrintParams& p, int layer) {
    const double w = line_width(p);
    const double outer = p.geometry.size_mm / 2.0 - w / 2.0;
    LayerPlan plan;
    // Inner loops first, so the outer wall is laid against the inner one and
    // its corners are the ones the user judges.
    for (int i = p.geometry.perimeters - 1; i >= 0; --i) {
        plan.halves.push_back(outer - i * w);
    }
    if (layer == 1) {
        for (int i = 1; i <= kBrimLoops; ++i) {
            plan.halves.push_back(outer + i * w);
        }
    }
    return plan;
}

} // namespace

float clamp_k(float k) {
    if (!std::isfinite(k)) {
        return kMinK;
    }
    return std::clamp(k, kMinK, kMaxK);
}

std::string format_k(float k) {
    return fmt::format("{:.4f}", k);
}

std::string set_pa_gcode(const std::string& extruder, float k) {
    return fmt::format("SET_PRESSURE_ADVANCE EXTRUDER={} ADVANCE={}", extruder,
                       format_k(clamp_k(k)));
}

Ramp default_ramp(ExtruderKind kind) {
    // The sweeps Klipper's own tuning guide implies for its tower: about 0.1 of
    // K across a direct-drive tower, ten times that on a bowden one.
    if (kind == ExtruderKind::Bowden) {
        return Ramp{0.0f, 1.0f, 10};
    }
    return Ramp{0.0f, 0.1f, 10};
}

int layer_count(const TowerGeometry& g, int bands) {
    return 1 + base_layers(g) + std::max(1, bands) * layers_per_band(g);
}

float layer_z(const TowerGeometry& g, int layer) {
    if (layer <= 1) {
        return g.first_layer_mm;
    }
    return g.first_layer_mm + static_cast<float>(layer - 1) * g.layer_mm;
}

int band_for_layer(const TowerGeometry& g, int bands, int layer) {
    const int first_band_layer = 2 + base_layers(g);
    if (layer < first_band_layer) {
        return -1;
    }
    const int band = (layer - first_band_layer) / layers_per_band(g);
    return std::min(band, std::max(1, bands) - 1);
}

float ramp_k_for_layer(const TowerGeometry& g, const Ramp& r, int layer) {
    const int band = band_for_layer(g, r.bands, layer);
    if (band <= 0 || r.bands <= 1) {
        return clamp_k(r.start_k);
    }
    const float step = (r.end_k - r.start_k) / static_cast<float>(r.bands - 1);
    return clamp_k(r.start_k + step * static_cast<float>(band));
}

int estimate_print_seconds(const TestPrintParams& p) {
    const int layers = layer_count(p.geometry, p.bands);
    double seconds = 0.0;
    for (int layer = 1; layer <= layers; ++layer) {
        const double speed = layer == 1 ? p.first_layer_speed_mm_s : p.wall_speed_mm_s;
        double length = 0.0;
        for (double half : plan_layer(p, layer).halves) {
            length += loop_length(half);
        }
        // A layer change, a travel and the corner decelerations are about a
        // second on top of the extrusion itself.
        seconds += tuning::move_seconds(length, speed) + 1.0;
    }
    return static_cast<int>(std::lround(seconds));
}

float wall_line_width_mm(const TestPrintParams& p) {
    return static_cast<float>(line_width(p));
}

float wall_flow_mm3_s(const TestPrintParams& p) {
    return max_flow::volumetric_flow(p.wall_speed_mm_s, p.geometry.layer_mm, wall_line_width_mm(p));
}

bool hold_to_flow_limit(TestPrintParams& p) {
    if (p.max_flow_mm3_s <= 0.0f) {
        return false;
    }
    const bool over = wall_flow_mm3_s(p) > p.max_flow_mm3_s;
    const float w = wall_line_width_mm(p);
    // Every loop, the first layer's included, prints at the one line width.
    tuning::hold_speed_to_flow(p.first_layer_speed_mm_s, p.max_flow_mm3_s,
                               p.geometry.first_layer_mm, w);
    tuning::hold_speed_to_flow(p.wall_speed_mm_s, p.max_flow_mm3_s, p.geometry.layer_mm, w);
    return over;
}

std::string generate_test_gcode(const TestPrintParams& p) {
    const TowerGeometry& g = p.geometry;
    const int layers = layer_count(g, p.bands);
    const double w = line_width(p);
    const double cx = (p.bed_x_min + p.bed_x_max) / 2.0;
    const double cy = (p.bed_y_min + p.bed_y_max) / 2.0;
    // Filament total, for the header: the metadata parsers read it.
    double filament_mm = 0.0;
    for (int layer = 1; layer <= layers; ++layer) {
        const double epm = e_per_mm(w, layer_height_of(g, layer), p.filament_diameter_mm);
        for (double half : plan_layer(p, layer).halves) {
            filament_mm += loop_length(half) * epm;
        }
    }

    const int est = estimate_print_seconds(p);
    std::string out;
    out.reserve(static_cast<size_t>(layers) * 400 + 2048);
    auto line = [&out](const std::string& s) {
        out += s;
        out += '\n';
    };

    line("; generated by HelixScreen pressure advance tuner");
    line("; Pressure advance is set live by HelixScreen on each layer change.");
    line(fmt::format("; estimated printing time (normal mode) = {}m {}s", est / 60, est % 60));
    line(fmt::format("; total layer number: {}", layers));
    line(fmt::format("; layer_height = {:.2f}", g.layer_mm));
    line(fmt::format("; first_layer_height = {:.2f}", g.first_layer_mm));
    line(fmt::format("; max_z_height = {:.2f}", layer_z(g, layers)));
    line(fmt::format("; first_layer_temperature = {}", p.nozzle_temp));
    line(fmt::format("; first_layer_bed_temperature = {}", p.bed_temp));
    line(fmt::format("; filament used [mm] = {:.1f}", filament_mm));
    if (!p.material.empty()) {
        line(fmt::format("; filament_type = {}", p.material));
    }
    for (const auto& l : machine_ready_lines(p)) {
        line(l);
    }
    line("M107");
    line(fmt::format("SET_PRINT_STATS_INFO TOTAL_LAYER={}", layers));

    const double travel_f = 150.0 * 60.0;
    // Prime line along the front edge, clear of the tower and its brim. A start
    // macro that purged already left one on the plate.
    if (!p.skip_prime) {
        const tuning::PrintArea bed{p.bed_x_min, p.bed_x_max, p.bed_y_min, p.bed_y_max};
        for (const auto& l : tuning::prime_line_lines(bed, g.first_layer_mm, w,
                                                      p.filament_diameter_mm, p.max_flow_mm3_s)) {
            line(l);
        }
    } else {
        // The macro leaves the nozzle wherever its purge ended.
        line("G1 Z5 F600");
    }

    for (int layer = 1; layer <= layers; ++layer) {
        const double h = layer_height_of(g, layer);
        const double z = layer_z(g, layer);
        const double speed = layer == 1 ? p.first_layer_speed_mm_s : p.wall_speed_mm_s;
        const double epm = e_per_mm(w, h, p.filament_diameter_mm);
        const LayerPlan plan = plan_layer(p, layer);

        line(fmt::format("SET_PRINT_STATS_INFO CURRENT_LAYER={}", layer));
        line(fmt::format(";LAYER:{} Z:{:.3f}", layer, z));
        if (layer == 3 && p.fan_percent > 0) {
            line(fmt::format("M106 S{}", std::clamp(p.fan_percent, 0, 100) * 255 / 100));
        }
        const double first_half = plan.halves.front();
        line(fmt::format("G1 X{:.3f} Y{:.3f} F{:.0f}", cx - first_half, cy - first_half, travel_f));
        line(fmt::format("G1 Z{:.3f} F600", z));
        if (layer == 1 && !p.skip_prime) {
            // Undoes the prime line's retract.
            line(fmt::format("G1 E{} F2100", tuning::kPrimeRetractMm));
        }
        bool first_loop = true;
        for (double half : plan.halves) {
            const double x0 = cx - half;
            const double y0 = cy - half;
            const double x1 = cx + half;
            const double y1 = cy + half;
            const double side = 2.0 * half;
            const double e = side * epm;
            if (!first_loop) {
                // Step to the next loop's corner; adjacent loops, so no retract.
                line(fmt::format("G1 X{:.3f} Y{:.3f} F{:.0f}", x0, y0, travel_f));
            }
            first_loop = false;
            const double f = speed * 60.0;
            line(fmt::format("G1 X{:.3f} Y{:.3f} E{:.5f} F{:.0f}", x1, y0, e, f));
            line(fmt::format("G1 X{:.3f} Y{:.3f} E{:.5f} F{:.0f}", x1, y1, e, f));
            line(fmt::format("G1 X{:.3f} Y{:.3f} E{:.5f} F{:.0f}", x0, y1, e, f));
            line(fmt::format("G1 X{:.3f} Y{:.3f} E{:.5f} F{:.0f}", x0, y0, e, f));
        }
    }

    line("G1 E-1 F2100");
    // A layer past the last tells the tuner the tower is done, so the restore
    // below is not logged against the top band.
    line(fmt::format("SET_PRINT_STATS_INFO CURRENT_LAYER={}", layers + 1));
    if (p.restore_k) {
        line(set_pa_gcode(p.heater, *p.restore_k));
    }
    for (const auto& l : machine_finish_lines(p)) {
        line(l);
    }
    return out;
}

std::vector<shape::Box> tower_shape(const TestPrintParams& p) {
    const TowerGeometry& g = p.geometry;
    const float w = static_cast<float>(line_width(p));
    const float cx = (p.bed_x_min + p.bed_x_max) / 2.0f;
    const float cy = (p.bed_y_min + p.bed_y_max) / 2.0f;
    const float outer = g.size_mm / 2.0f;
    std::vector<shape::Box> boxes;
    shape::add_square_ring(boxes, cx, cy, outer, outer - static_cast<float>(g.perimeters) * w, 0.0f,
                           layer_z(g, layer_count(g, p.bands)));
    shape::add_square_ring(boxes, cx, cy, outer + static_cast<float>(kBrimLoops) * w, outer, 0.0f,
                           g.first_layer_mm);
    return boxes;
}

TuningSession::TuningSession(SendK send)
    : tuning::BandedSession(std::move(send), tuning::ValueRules{clamp_k, true}) {}

void TuningSession::start(const TowerGeometry& g, const Ramp& r, std::optional<float> original_k) {
    geometry_ = g;
    ramp_ = r;
    tuning::BandPlan plan;
    plan.positions = layer_count(g, r.bands);
    plan.planned = [g, r](int layer) { return ramp_k_for_layer(g, r, layer); };
    plan.extent = [g](int layer) {
        return std::pair<float, float>{layer <= 1 ? 0.0f : layer_z(g, layer - 1),
                                       layer_z(g, layer)};
    };
    tuning::BandedSession::start(std::move(plan), original_k);
}

std::string measured_source(const std::string& provider_id) {
    return "measured:" + provider_id;
}

nlohmann::json merge_moonraker_record(const nlohmann::json& existing, const SavedK& saved) {
    nlohmann::json out = existing.is_object() ? existing : nlohmann::json::object();
    nlohmann::json entry = {{"k", std::round(saved.k * 10000.0f) / 10000.0},
                            {"extruder", saved.extruder},
                            {"material", saved.material},
                            {"nozzle_temp", saved.nozzle_temp},
                            {"spool_id", saved.spool_id},
                            {"filament_id", saved.filament_id},
                            {"filament_name", saved.filament_name},
                            {"updated", saved.updated},
                            {"source", saved.source}};
    out["version"] = 1;
    out["last"] = entry;
    if (!helix::json_util::find_object(out, "extruders")) {
        out["extruders"] = nlohmann::json::object();
    }
    if (!saved.extruder.empty()) {
        out["extruders"][saved.extruder] = entry;
    }
    if (!helix::json_util::find_object(out, "filaments")) {
        out["filaments"] = nlohmann::json::object();
    }
    if (saved.filament_id > 0) {
        out["filaments"][std::to_string(saved.filament_id)] = entry;
    }
    return out;
}

std::string extruder_for_spool(int spool_id, const std::vector<SpoolOnExtruder>& mounted,
                               const std::string& active_extruder) {
    for (const auto& m : mounted) {
        if (spool_id > 0 && m.spool_id == spool_id && !m.extruder.empty()) {
            return m.extruder;
        }
    }
    return active_extruder;
}

bool should_auto_apply_on_activation(bool printing, bool nonlinear_model,
                                     std::optional<float> saved_k, bool owned_elsewhere) {
    return !printing && !nonlinear_model && !owned_elsewhere && saved_k.has_value();
}

} // namespace helix::pa
