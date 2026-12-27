// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "first_layer_coach.h"

#include "core/text_io.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <cmath>

namespace helix::coach {

namespace {

constexpr double kSquareFraction = 2.0 / 3.0;
constexpr double kStripGapMm = 4.0;
/// Wide enough to run a fingernail across, narrow enough that six fit.
constexpr double kMaxStripWidthMm = 20.0;
constexpr double kMinStripWidthMm = 8.0;
constexpr double kMinStripLengthMm = 30.0;
constexpr double kTravelSpeedMmS = 150.0;
/// The slow-down and speed-up at each end of a line.
constexpr double kTurnSeconds = 0.05;
/// Per strip: retract, lift, travel, the settle dwell and the drain after it.
constexpr double kStripOverheadSeconds = 3.0;
/// The prime line and its travels.
constexpr double kPrimeSeconds = 6.0;
constexpr double kRetractMm = tuning::kPrimeRetractMm;

int to_microns(float mm) {
    return static_cast<int>(std::lround(static_cast<double>(mm) * 1000.0));
}

float to_mm(int microns) {
    return static_cast<float>(microns) / 1000.0f;
}

Pass make_pass(int step, int highest, int count) {
    Pass p;
    p.step_microns = step;
    for (int i = 0; i < count; ++i) {
        p.relative_microns.push_back(highest - i * step);
    }
    return p;
}

double line_width(const PrintParams& p) {
    return tuning::line_width_mm(p.nozzle_diameter_mm);
}

/// Lines per strip layer: each strip is filled with lines along X.
int lines_per_strip(const PrintParams& p, const StripRect& r) {
    return std::max(1, static_cast<int>(std::floor((r.y_max - r.y_min) / line_width(p))));
}

/// The Y of line @p k in strip @p r.
double line_y(const PrintParams& p, const StripRect& r, int k) {
    return r.y_min + line_width(p) * (k + 0.5);
}

StripLayout strips_layout(const PrintParams& p, double length, double strip_w) {
    const int n = std::max(1, p.strips);
    const double cx = (p.area.x_min + p.area.x_max) / 2.0;
    const double cy = (p.area.y_min + p.area.y_max) / 2.0;
    const double block_h = n * strip_w + (n - 1) * kStripGapMm;
    StripLayout l;
    for (int i = 0; i < n; ++i) {
        const double top = cy + block_h / 2.0 - i * (strip_w + kStripGapMm);
        l.strips.push_back(StripRect{static_cast<float>(cx - length / 2.0),
                                     static_cast<float>(cx + length / 2.0),
                                     static_cast<float>(top - strip_w), static_cast<float>(top)});
    }
    return l;
}

} // namespace

int drop_limit_microns(Answer answer, float layer_height_mm) {
    const double layer_microns = static_cast<double>(layer_height_mm) * 1000.0;
    switch (answer) {
    case Answer::TooHigh:
        return std::min(kMaxDropMicrons, static_cast<int>(std::lround(1.25 * layer_microns)));
    case Answer::TooLow:
        return 0;
    case Answer::AboutRight:
    case Answer::NotSure:
    default:
        return static_cast<int>(std::lround(0.75 * layer_microns));
    }
}

namespace {

/// @p pass scaled down whole until its lowest strip is no more than
/// @p limit_microns under the start.
Pass fit_drop(Pass pass, int limit_microns) {
    int lowest = 0;
    for (int rel : pass.relative_microns) {
        lowest = std::min(lowest, rel);
    }
    if (-lowest <= limit_microns || lowest == 0) {
        return pass;
    }
    const double factor = static_cast<double>(std::max(0, limit_microns)) / -lowest;
    for (int& rel : pass.relative_microns) {
        rel = static_cast<int>(std::lround(rel * factor));
    }
    pass.step_microns = static_cast<int>(std::lround(pass.step_microns * factor));
    return pass;
}

} // namespace

Pass pass_for(Answer answer, float layer_height_mm) {
    Pass table;
    switch (answer) {
    case Answer::TooHigh:
        table = make_pass(50, 0, kStripCount);
        break;
    case Answer::TooLow:
        table = make_pass(50, 250, kStripCount);
        break;
    case Answer::NotSure:
        table = make_pass(80, 200, kStripCount);
        break;
    case Answer::AboutRight:
    default:
        table = make_pass(kFineStepMicrons, 50, kStripCount);
        break;
    }
    return fit_drop(table, drop_limit_microns(answer, layer_height_mm));
}

OffsetBounds offset_bounds(int start_microns, const OffsetLimits& limits) {
    OffsetBounds b;
    b.floor_microns = start_microns - kMaxDropMicrons;
    if (limits.min_microns) {
        b.floor_microns = std::max(b.floor_microns, *limits.min_microns);
    }
    if (limits.max_microns) {
        b.ceiling_microns = *limits.max_microns;
    }
    return b;
}

Pass clamp_pass(const Pass& pass, int start_microns, const OffsetLimits& limits) {
    const OffsetBounds b = offset_bounds(start_microns, limits);
    Pass out;
    out.step_microns = pass.step_microns;
    if (b.ceiling_microns < b.floor_microns) {
        return out;
    }
    for (int rel : pass.relative_microns) {
        const int abs = std::clamp(start_microns + rel, b.floor_microns, b.ceiling_microns);
        const int clamped = abs - start_microns;
        if (out.relative_microns.empty() || out.relative_microns.back() != clamped) {
            out.relative_microns.push_back(clamped);
        }
    }
    return out;
}

namespace {

Refinement next_pass(const Pass& previous, int chosen_strip, float layer_height_mm, bool stopped) {
    const int n = static_cast<int>(previous.relative_microns.size());
    const int step = std::max(kFineStepMicrons, previous.step_microns);
    Refinement r;
    if (n < 2 || chosen_strip < 0 || chosen_strip >= n) {
        return r;
    }
    if (chosen_strip == 0) {
        r.kind = NextPass::ShiftUp;
        r.pass = make_pass(step, (n - 2) * step, n);
        return r;
    }
    // A stopped descent did not run to the planned end: the user turned away
    // from the heights below, so they are no shift down.
    if (chosen_strip == n - 1 && !stopped) {
        r.kind = NextPass::ShiftDown;
        r.pass = fit_drop(make_pass(step, step, n),
                          drop_limit_microns(Answer::TooHigh, layer_height_mm));
        return r;
    }
    if (previous.step_microns > kFineStepMicrons) {
        r.kind = NextPass::Fine;
        r.pass = pass_for(Answer::AboutRight, layer_height_mm);
    }
    return r;
}

} // namespace

Refinement refine(const Pass& previous, int chosen_strip, float layer_height_mm,
                  std::optional<int> floor_relative_microns, bool descent_stopped) {
    Refinement r = next_pass(previous, chosen_strip, layer_height_mm,
                             descent_stopped || floor_relative_microns.has_value());
    if (floor_relative_microns && r.kind != NextPass::None) {
        // Every strip stays above the one the user backed off on.
        auto& rel = r.pass.relative_microns;
        rel.erase(std::remove_if(rel.begin(), rel.end(),
                                 [&](int v) { return v <= *floor_relative_microns; }),
                  rel.end());
        if (rel.empty()) {
            r = Refinement{};
        }
    }
    return r;
}

// The test print

float layer_height_mm(const PrintParams& p) {
    return p.nozzle_diameter_mm * 0.5f;
}

bool hold_to_flow_limit(PrintParams& p) {
    const float h = layer_height_mm(p);
    const auto w = static_cast<float>(line_width(p));
    const bool first =
        tuning::hold_speed_to_flow(p.first_layer_speed_mm_s, p.max_flow_mm3_s, h, w, p.flow_ratio);
    const bool second =
        tuning::hold_speed_to_flow(p.second_layer_speed_mm_s, p.max_flow_mm3_s, h, w, p.flow_ratio);
    return first || second;
}

int estimate_print_seconds(const PrintParams& p, const StripLayout& layout) {
    double seconds = p.skip_prime ? 0.0 : kPrimeSeconds;
    const double w = line_width(p);
    for (const StripRect& r : layout.strips) {
        const int lines = lines_per_strip(p, r);
        const double length = r.x_max - r.x_min;
        seconds += kStripOverheadSeconds;
        for (double speed : {static_cast<double>(p.first_layer_speed_mm_s),
                             static_cast<double>(p.second_layer_speed_mm_s)}) {
            seconds += lines * (tuning::move_seconds(length, speed) + kTurnSeconds) +
                       (lines - 1) * tuning::move_seconds(w, speed);
        }
    }
    return static_cast<int>(std::lround(seconds));
}

std::optional<StripLayout> fit_strips(const PrintParams& p) {
    const int n = std::max(1, p.strips);
    const double width = p.area.x_max - p.area.x_min;
    const double depth = p.area.y_max - p.area.y_min;
    const double side = std::min(width, depth) * kSquareFraction;
    const double strip_w = std::min(kMaxStripWidthMm, (side - (n - 1) * kStripGapMm) / n);
    if (strip_w < kMinStripWidthMm || side < kMinStripLengthMm) {
        return std::nullopt;
    }
    const StripLayout full = strips_layout(p, side, strip_w);
    const double t_full = estimate_print_seconds(p, full);
    if (t_full <= p.budget_seconds) {
        return full;
    }
    // Time grows linearly with strip length: two estimates give the line.
    const double half = side / 2.0;
    const double t_half = estimate_print_seconds(p, strips_layout(p, half, strip_w));
    const double per_mm = (t_full - t_half) / (side - half);
    double length = side;
    if (per_mm > 0.0) {
        length = std::floor((p.budget_seconds - (t_full - per_mm * side)) / per_mm);
    }
    length = std::clamp(length, kMinStripLengthMm, side);
    return strips_layout(p, length, strip_w);
}

OffsetLimits offset_limits(const PrintParams& p, std::optional<float> axis_z_min_mm,
                           std::optional<float> axis_z_max_mm) {
    OffsetLimits l;
    if (axis_z_min_mm) {
        l.min_microns = to_microns(*axis_z_min_mm - layer_height_mm(p));
    }
    if (axis_z_max_mm) {
        l.max_microns = to_microns(*axis_z_max_mm - kTravelZMm);
    }
    return l;
}

std::string upload_filename() {
    return std::string(tuning::kFirstLayerCoachFilePrefix) + ".gcode";
}

std::string generate_gcode(const PrintParams& p, const StripLayout& layout) {
    const double w = line_width(p);
    const double h = layer_height_mm(p);
    const double z1 = h;
    const double z2 = 2.0 * h;
    const double epm = tuning::e_per_mm(w, h, p.filament_diameter_mm, p.flow_ratio);
    const double travel_f = kTravelSpeedMmS * 60.0;
    const int count = static_cast<int>(layout.strips.size());

    double filament_mm = 0.0;
    for (const StripRect& r : layout.strips) {
        const int lines = lines_per_strip(p, r);
        filament_mm += 2.0 * (lines * (r.x_max - r.x_min) + (lines - 1) * w) * epm;
    }

    const int est = estimate_print_seconds(p, layout);
    std::string out;
    out.reserve(static_cast<size_t>(count) * 12000 + 2048);
    auto line = [&out](const std::string& s) {
        out += s;
        out += '\n';
    };

    line("; generated by HelixScreen First-Layer Coach");
    line("; HelixScreen sets the Z offset live at each strip's marker; this file sets none.");
    line(fmt::format("; estimated printing time (normal mode) = {}m {}s", est / 60, est % 60));
    line("; total layer number: 2");
    line(fmt::format("; layer_height = {:.2f}", h));
    line(fmt::format("; first_layer_height = {:.2f}", h));
    line(fmt::format("; max_z_height = {:.2f}", z2));
    line(fmt::format("; first_layer_temperature = {}", p.nozzle_temp));
    line(fmt::format("; first_layer_bed_temperature = {}", p.bed_temp));
    line(fmt::format("; filament used [mm] = {:.1f}", filament_mm));
    if (!p.material.empty()) {
        line(fmt::format("; filament_type = {}", p.material));
    }
    for (const auto& l : tuning::machine_ready_lines(p)) {
        line(l);
    }
    line("M107");

    bool retracted = false;
    if (!p.skip_prime) {
        for (const auto& l :
             tuning::prime_line_lines(p.area, static_cast<float>(h), w, p.filament_diameter_mm,
                                      p.max_flow_mm3_s, p.flow_ratio)) {
            line(l);
        }
        retracted = true;
    } else {
        // The macro leaves the nozzle wherever its purge ended.
        line("G1 Z5 F600");
    }

    for (int i = 0; i < count; ++i) {
        const StripRect& r = layout.strips[static_cast<size_t>(i)];
        const int lines = lines_per_strip(p, r);
        // Klipper reads the file ahead of the nozzle: without this wait the
        // marker would be echoed while the strip before it still prints, and a
        // back-off then would count against the wrong strip.
        line("M400");
        line(strip_marker_gcode(i + 1, count));
        line(fmt::format("G1 Z{:.3f} F600", kTravelZMm));
        line(fmt::format("G1 X{:.3f} Y{:.3f} F{:.0f}", r.x_min, line_y(p, r, 0), travel_f));
        // HelixScreen answers the marker inside this window, so the strip's
        // offset is in effect before it extrudes.
        line(fmt::format("G4 P{}", kSettleMs));
        line("M400");
        // Read only once the toolhead is idle here, so it echoes as this
        // strip begins: until then a back-off belongs to the strip before.
        line(print_marker_gcode(i + 1, count));
        line(fmt::format("G1 Z{:.3f} F600", z1));
        if (retracted) {
            line(fmt::format("G1 E{} F2100", kRetractMm));
        }
        // Layer 1 serpentines front to back along the lines; layer 2 comes
        // back over it from where layer 1 ended.
        bool at_min = true;
        auto serpentine = [&](double speed, bool reverse) {
            const double f = speed * 60.0;
            for (int n = 0; n < lines; ++n) {
                const int k = reverse ? lines - 1 - n : n;
                if (n > 0) {
                    line(fmt::format("G1 Y{:.3f} E{:.5f} F{:.0f}", line_y(p, r, k), w * epm, f));
                }
                const double x_to = at_min ? r.x_max : r.x_min;
                line(fmt::format("G1 X{:.3f} E{:.5f} F{:.0f}", x_to, (r.x_max - r.x_min) * epm, f));
                at_min = !at_min;
            }
        };
        serpentine(p.first_layer_speed_mm_s, false);
        line(fmt::format("G1 Z{:.3f} F600", z2));
        serpentine(p.second_layer_speed_mm_s, true);
        line(fmt::format("G1 E-{} F2100", kRetractMm));
        retracted = true;
    }

    line("M400");
    line(done_marker_gcode());
    if (p.restore_offset_microns) {
        line(fmt::format("SET_GCODE_OFFSET Z={:.3f}", *p.restore_offset_microns / 1000.0));
    }
    line(fmt::format("G1 Z{:.3f} F600", kTravelZMm));
    for (const auto& l : tuning::machine_finish_lines(p)) {
        line(l);
    }
    return out;
}

std::vector<shape::Box> strips_shape(const PrintParams& p, const StripLayout& layout) {
    const float top = 2.0f * layer_height_mm(p);
    std::vector<shape::Box> boxes;
    boxes.reserve(layout.strips.size());
    for (const StripRect& r : layout.strips) {
        boxes.push_back({r.x_min, r.y_min, 0.0f, r.x_max, r.y_max, top});
    }
    return boxes;
}

// Strip markers

std::string strip_marker_gcode(int strip, int count) {
    return fmt::format("RESPOND MSG={}:strip={}/{}", kMarkerTag, strip, count);
}

std::string print_marker_gcode(int strip, int count) {
    return fmt::format("RESPOND MSG={}:print={}/{}", kMarkerTag, strip, count);
}

std::string done_marker_gcode() {
    return fmt::format("RESPOND MSG={}:done", kMarkerTag);
}

std::optional<Marker> parse_marker(std::string_view response_line) {
    std::string_view s = text_io::trim(response_line);
    // Whatever prefix [respond] puts first ("echo:" by default, "//" for
    // TYPE=command, or the printer's own default_prefix), the tag starts a word.
    const std::string tag = std::string(kMarkerTag) + ":";
    const size_t at = s.find(tag);
    if (at == std::string_view::npos ||
        (at > 0 && !std::isspace(static_cast<unsigned char>(s[at - 1])))) {
        return std::nullopt;
    }
    s.remove_prefix(at + tag.size());
    if (text_io::trim(s) == "done") {
        return Marker{Marker::Kind::Done, 0, 0};
    }
    Marker::Kind kind = Marker::Kind::Strip;
    if (text_io::consume_literal(s, "print=")) {
        kind = Marker::Kind::Print;
    } else if (!text_io::consume_literal(s, "strip=")) {
        return std::nullopt;
    }
    const auto strip = text_io::scan_number<int>(s);
    if (!strip || !text_io::consume_literal(s, "/")) {
        return std::nullopt;
    }
    const auto count = text_io::scan_number<int>(s);
    if (!count || *strip < 1 || *count < *strip || !text_io::trim(s).empty()) {
        return std::nullopt;
    }
    return Marker{kind, *strip, *count};
}

// The run

Refusal start_refusal(std::optional<int> current_offset_microns, bool has_respond,
                      bool strips_fit) {
    if (!current_offset_microns) {
        return Refusal::OffsetUnknown;
    }
    if (!has_respond) {
        return Refusal::NoRespond;
    }
    if (!strips_fit) {
        return Refusal::NoRoom;
    }
    return Refusal::None;
}

Session::Session(SendAdjust send)
    : send_(std::move(send)), core_([this](float mm) { on_send(mm); },
                                    tuning::ValueRules{[this](float mm) { return clamp_mm(mm); },
                                                       /*send_on_print_start=*/false}) {}

float Session::clamp_mm(float mm) const {
    const OffsetBounds b = offset_bounds(start_, limits_);
    return to_mm(std::clamp(to_microns(mm), b.floor_microns, b.ceiling_microns));
}

int Session::planned_microns(int strip) const {
    if (strip < 0 || strip >= static_cast<int>(pass_.relative_microns.size())) {
        return start_;
    }
    return to_microns(clamp_mm(to_mm(start_ + pass_.relative_microns[static_cast<size_t>(strip)])));
}

bool Session::start(const Pass& pass, std::optional<int> current_offset_microns,
                    const OffsetLimits& limits, float layer_height_mm) {
    if (!current_offset_microns || pass.relative_microns.empty()) {
        return false;
    }
    pass_ = pass;
    limits_ = limits;
    layer_height_mm_ = layer_height_mm;
    start_ = *current_offset_microns;
    file_restore_ = start_;
    asked_ = start_;
    unreported_.clear();
    last_reported_ = start_;
    lowest_asked_ = INT_MAX;
    takeover_strip_.reset();
    rejected_.clear();
    fresh_height_ = true;
    picked_strip_.reset();
    printing_strip_ = 0;
    tuning::BandPlan plan;
    plan.positions = static_cast<int>(pass_.relative_microns.size());
    plan.planned = [this](int strip) { return to_mm(planned_microns(strip - 1)); };
    core_.start(std::move(plan), to_mm(start_));
    return true;
}

void Session::on_send(float mm) {
    const int target = to_microns(mm);
    const int delta = target - asked_;
    asked_ = target;
    lowest_asked_ = std::min(lowest_asked_, target);
    // After the print the caller compares the target with the offset shown,
    // which a nudge racing the file's restore can leave apart from asked_.
    if (delta == 0 && core_.state() == State::Printing) {
        return;
    }
    unreported_.push_back(target);
    if (send_) {
        send_(Adjustment{delta, target});
    }
}

void Session::on_print_started() {
    core_.on_print_started();
}

bool Session::on_gcode_response(std::string_view line) {
    const auto marker = parse_marker(line);
    if (!marker) {
        return false;
    }
    switch (marker->kind) {
    case Marker::Kind::Done:
        on_done();
        break;
    case Marker::Kind::Print:
        on_print_marker(marker->strip);
        break;
    case Marker::Kind::Strip:
        on_strip(marker->strip);
        break;
    }
    return true;
}

void Session::on_strip(int strip) {
    if (strip < 1 || strip > static_cast<int>(pass_.relative_microns.size())) {
        return;
    }
    core_.on_position(strip);
}

void Session::on_print_marker(int strip) {
    if (core_.state() != State::Printing || strip < 1 ||
        strip > static_cast<int>(pass_.relative_microns.size())) {
        return;
    }
    fresh_height_ = fresh_height_ || strip != printing_strip_;
    printing_strip_ = strip;
}

void Session::on_done() {
    core_.on_position(static_cast<int>(pass_.relative_microns.size()) + 1);
}

void Session::on_offset_reported(int microns) {
    if (core_.state() == State::Idle) {
        return;
    }
    const int strips = static_cast<int>(pass_.relative_microns.size());
    // Reports come in the order of the sends, though the printer may merge
    // some: each settles its own send and those before it.
    const auto sent = std::find(unreported_.begin(), unreported_.end(), microns);
    const bool ours = sent != unreported_.end();
    if (ours) {
        unreported_.erase(unreported_.begin(), sent + 1);
    }
    // Klipper reports only changes: a printer last heard at asked_ can owe a
    // report for sends it merged away, and never give it.
    const bool heard_asked = last_reported_ == asked_;
    last_reported_ = microns;
    if (ours && !core_.plan_done() && microns != asked_ &&
        (microns == start_ || microns == file_restore_)) {
        // A late report of an earlier tap that passed through the start offset:
        // not the file putting it back.
        return;
    }
    if (!core_.plan_done() && printing_strip_ >= strips && microns == file_restore_ &&
        microns != asked_) {
        // The file's restore after the last strip, reported ahead of the done
        // marker's echo: the test is over, and the last strip did not print at it.
        core_.on_position(strips + 1);
    }
    if (core_.plan_done()) {
        // The file's own restore after its last strip, or anything later: it
        // is what the printer holds, and no strip printed at it.
        asked_ = microns;
        unreported_.clear();
    } else if (!core_.last_sent()) {
        // Nothing asked yet: the start macro, a material offset or the firmware
        // set what the printer holds, and the run starts from that.
        if (microns != start_) {
            start_ = microns;
            asked_ = microns;
            core_.rebase_original(to_mm(microns));
        }
    } else if (!ours && (unreported_.empty() || heard_asked) && microns != asked_) {
        // Changed outside the run: later deltas start from it.
        asked_ = microns;
        unreported_.clear();
    }
    core_.on_value_reported(to_mm(microns));
}

void Session::on_print_ended() {
    core_.on_print_ended();
}

int Session::printing_at() const {
    // Once the next strip's marker is in, what was asked is that strip's.
    if (printing_strip_ < 1 ||
        (core_.mode() == Mode::Manual && core_.position() == printing_strip_)) {
        return asked_;
    }
    // What the printer reported while that strip printed, else its plan.
    if (const auto v = core_.value_at(printing_strip_)) {
        return to_microns(*v);
    }
    return planned_microns(printing_strip_ - 1);
}

bool Session::back_off_to(int target_microns, int watching_microns, bool leaving) {
    if (core_.state() != State::Printing || core_.plan_done()) {
        return false;
    }
    // A repeat that moves nothing, such as leaving the screen at the held
    // height, rejects nothing.
    if (printing_strip_ > 0 && fresh_height_ &&
        (rejected_.empty() || (!leaving && target_microns > asked_))) {
        const auto [it, added] = rejected_.try_emplace(printing_strip_ - 1, watching_microns);
        it->second = std::max(it->second, watching_microns);
        fresh_height_ = false;
    }
    take_over();
    return core_.hold(to_mm(target_microns));
}

bool Session::back_up_one_step() {
    const int printing = printing_strip_;
    const int watching = printing_at();
    // A back-off never lowers what is already set.
    int target =
        std::max(watching, core_.mode() == Mode::Manual ? asked_ : watching) + pass_.step_microns;
    if (core_.mode() == Mode::Ramp && printing > 1) {
        target = std::max(planned_microns(printing - 2), watching);
        if (target == watching) {
            target = watching + pass_.step_microns;
        }
    }
    return back_off_to(target, watching);
}

bool Session::back_to_start(bool leaving) {
    const int watching = printing_at();
    const int held = core_.mode() == Mode::Manual ? asked_ : watching;
    return back_off_to(std::max({start_, watching, held}), watching, leaving);
}

void Session::take_over() {
    if (!takeover_strip_ && printing_strip_ > 0) {
        takeover_strip_ = printing_strip_ - 1;
    }
}

std::optional<int> Session::nudge_target(int delta_microns) const {
    if (core_.state() != State::Printing || core_.plan_done() || printing_strip_ < 1) {
        return std::nullopt;
    }
    const OffsetBounds b = offset_bounds(start_, limits_);
    const int floor =
        std::max(b.floor_microns, start_ - drop_limit_microns(Answer::TooHigh, layer_height_mm_));
    if (delta_microns > 0 && asked_ < b.ceiling_microns) {
        return std::min(asked_ + delta_microns, b.ceiling_microns);
    }
    if (delta_microns < 0 && asked_ > floor) {
        return std::max(asked_ + delta_microns, floor);
    }
    return std::nullopt;
}

bool Session::nudge(int delta_microns) {
    const auto target = nudge_target(delta_microns);
    if (!target) {
        return false;
    }
    take_over();
    fresh_height_ = true;
    return core_.hold(to_mm(*target));
}

std::vector<Session::StripResult> Session::strips() const {
    std::vector<StripResult> out;
    for (int i = 0; i < static_cast<int>(pass_.relative_microns.size()); ++i) {
        StripResult r;
        r.planned_microns = planned_microns(i);
        const auto rejected = rejected_.find(i);
        r.backed_off = rejected != rejected_.end();
        if (r.backed_off) {
            r.printed_microns = rejected->second;
        } else if (const auto v = core_.value_at(i + 1); v && i < printing_strip_) {
            // Only a strip that started extruding printed: its offset may have
            // gone out and the print ended before it began.
            r.printed_microns = to_microns(*v);
            r.candidate = true;
            r.held = takeover_strip_ && i > *takeover_strip_;
        }
        out.push_back(r);
    }
    return out;
}

std::optional<int> Session::lowest_candidate() const {
    std::optional<int> best;
    std::optional<int> best_microns;
    const auto all = strips();
    for (int i = 0; i < static_cast<int>(all.size()); ++i) {
        const auto& r = all[static_cast<size_t>(i)];
        if (r.candidate && (!best_microns || *r.printed_microns < *best_microns)) {
            best = i;
            best_microns = r.printed_microns;
        }
    }
    return best;
}

std::optional<int> Session::next_change_microns() const {
    const int printing = printing_strip_;
    if (core_.mode() != Mode::Ramp || core_.plan_done() ||
        printing >= static_cast<int>(pass_.relative_microns.size())) {
        return std::nullopt;
    }
    // From the strip extruding to the one after it.
    return planned_microns(printing) - printing_at();
}

void Session::restore_start() {
    if (core_.state() != State::Picking) {
        return;
    }
    const int delta = start_ - asked_;
    asked_ = start_;
    if (send_) {
        send_(Adjustment{delta, start_});
    }
}

bool Session::pick_strip(int strip) {
    const auto all = strips();
    if (strip < 0 || strip >= static_cast<int>(all.size()) ||
        !all[static_cast<size_t>(strip)].candidate) {
        return false;
    }
    picked_strip_ = strip;
    return core_.pick_value(to_mm(*all[static_cast<size_t>(strip)].printed_microns));
}

std::optional<int> Session::result_microns() const {
    const auto r = core_.result();
    if (!r) {
        return std::nullopt;
    }
    return to_microns(*r);
}

std::optional<int> Session::refine_floor_microns() const {
    const auto result = result_microns();
    if (rejected_.empty() || !result) {
        return std::nullopt;
    }
    int highest = rejected_.begin()->second;
    for (const auto& [strip, microns] : rejected_) {
        highest = std::max(highest, microns);
    }
    return highest - *result;
}

Refinement Session::refinement() const {
    if (!picked_strip_) {
        return {};
    }
    return refine(pass_, *picked_strip_, layer_height_mm_, refine_floor_microns(),
                  core_.mode() == Mode::Manual && result_microns() > lowest_asked_);
}

void Session::abandon() {
    core_.abandon();
}

} // namespace helix::coach
