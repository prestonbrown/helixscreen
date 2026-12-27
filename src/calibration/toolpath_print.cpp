// SPDX-License-Identifier: GPL-3.0-or-later

#include "toolpath_print.h"

#include "core/text_io.h"
#include "gcode_wait_line.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <zlib.h>

namespace helix::toolpath {

namespace {

constexpr float kNozzleToleranceMm = 0.05f;

constexpr double kFilamentDiameterMm = 1.75;
/// Stands in the toolpath where the markings start.
constexpr std::string_view kMarksLine = "; marks";
/// Lift off the part for a filament change, and the speeds of the way back.
constexpr double kChangeLiftMm = 10.0;
/// Room between the prime line and the part's front.
constexpr double kPrimeClearMm = 3.0;
/// prime_line_lines() draws this far in front of the bed's front edge.
constexpr double kPrimeInsetMm = 5.0;
/// A move is never slowed below 1 mm/s.
constexpr double kMinFeedMmMin = 60.0;

/// The words of a G0/G1 line; an absent one is nullopt.
struct Move {
    std::optional<double> x, y, z, e, f;
};

std::optional<Move> parse_move(std::string_view line) {
    if (line.substr(0, 3) != "G1 " && line.substr(0, 3) != "G0 ") {
        return std::nullopt;
    }
    Move m;
    line.remove_prefix(3);
    while (!line.empty()) {
        const char axis = line.front();
        line.remove_prefix(1);
        const auto value = text_io::scan_number<double>(line);
        if (!value) {
            return std::nullopt;
        }
        switch (axis) {
        case 'X':
            m.x = value;
            break;
        case 'Y':
            m.y = value;
            break;
        case 'Z':
            m.z = value;
            break;
        case 'E':
            m.e = value;
            break;
        case 'F':
            m.f = value;
            break;
        default:
            return std::nullopt;
        }
        line = text_io::trim(line);
    }
    return m;
}

constexpr double kFirstLayerAccel = 500.0;
constexpr double kAccel = 3000.0;

/// Accelerate at @p wanted, or at the printer's own limit when that is lower.
void set_accel(double wanted, const PrintJob& job, const LineSink& out) {
    const double accel = job.max_accel_mm_s2 > 0.0 ? std::min(wanted, job.max_accel_mm_s2) : wanted;
    out(fmt::format("SET_VELOCITY_LIMIT ACCEL={:.0f}", accel));
}

void change_filament(const tuning::MachineSetup& m, int tool, const LineSink& out) {
    for (const auto& line : tuning::filament_change_lines(m, tool)) {
        out(line);
    }
}

/// Moves a toolpath onto the bed and holds its extrusion to the flow limit.
class Placer {
  public:
    Placer(const PrintJob& job, double first_layer_mm, bool primed)
        : job_(job), first_layer_mm_(first_layer_mm), cx_((job.bed.x_min + job.bed.x_max) / 2.0),
          cy_((job.bed.y_min + job.bed.y_max) / 2.0), max_flow_(job.max_flow_mm3_s),
          flow_scale_(job.machine.flow_ratio / kSlicedFlowRatio), drop_retract_(primed),
          machine_(job.machine), marks_tool_(job.marks_tool) {}

    void line(std::string_view in, const LineSink& out) {
        if (in == kMarksLine) {
            in_marks_ = true;
            if (marks_tool_) {
                flow_scale_ = job_.marks_flow_ratio / kSlicedFlowRatio;
                change_for_marks(*marks_tool_, out);
            }
            return;
        }
        const auto parsed = parse_move(in);
        if (!parsed) {
            if (in.substr(0, 3) == "M10") {
                fan_ = fan_line(in);
                out(fan_);
            } else {
                out(in);
            }
            return;
        }
        Move m = *parsed;
        // Lines only: a retraction and its return move the filament, whatever the flow.
        if (m.e && *m.e > 0.0 && (m.x || m.y)) {
            *m.e *= flow_scale_;
        }
        if (m.f) {
            file_feed_ = *m.f;
        }
        const double x = m.x.value_or(x_);
        const double y = m.y.value_or(y_);
        const double z = m.z.value_or(z_);
        const double length = std::hypot(x - x_, y - y_, z - z_);
        x_ = x;
        y_ = y;
        z_ = z;

        // The prime line leaves the nozzle retracted, which stands in for the
        // toolpath's opening retraction.
        if (drop_retract_ && m.e) {
            drop_retract_ = false;
            if (*m.e < 0.0 && !m.x && !m.y && !m.z) {
                return;
            }
        }

        if (m.e && *m.e > 0.0 && (m.x || m.y)) {
            (in_marks_ ? marks_mm_ : body_mm_) += *m.e;
            if (z_ > layer_z_ + kLayerToleranceMm) {
                // RESUME may load a skew profile, so a pause costs one layer at most.
                if (job_.clear_skew && layer_z_ > 0.0) {
                    out("SET_SKEW CLEAR=1");
                }
                layer_z_ = z_;
                // Power-loss resume falls back to the start of a layer.
                out(";LAYER_CHANGE");
                out(fmt::format(";Z:{:.3f}", z_));
                // A layer is the moves after its marker, so its height is named again.
                out(fmt::format("G1 Z{:.3f}", z_));
            }
            // By an extrusion, since travel lifts over the first layer too.
            if (on_first_layer_ && z_ > first_layer_mm_ + kLayerToleranceMm) {
                on_first_layer_ = false;
                set_accel(kAccel, job_, out);
            }
        }

        double feed = file_feed_;
        if (max_flow_ > 0.0 && m.e && *m.e > 0.0 && (m.x || m.y) && length > 0.0) {
            const double volume = *m.e * M_PI * kFilamentDiameterMm * kFilamentDiameterMm / 4.0;
            const double most = std::floor(max_flow_ * length / volume * 60.0);
            if (most >= kMinFeedMmMin) {
                feed = std::min(feed, most);
            }
        }
        // F is modal: a move names it when it needs another speed than the
        // printer holds, which also restores the file's after a slowed move.
        const bool write_feed = feed > 0.0 && (m.f || feed != sent_feed_);
        if (write_feed) {
            sent_feed_ = feed;
        }

        text_.assign(in.substr(0, 2));
        if (m.x) {
            fmt::format_to(std::back_inserter(text_), " X{:.3f}", *m.x + cx_);
        }
        if (m.y) {
            fmt::format_to(std::back_inserter(text_), " Y{:.3f}", *m.y + cy_);
        }
        if (m.z) {
            fmt::format_to(std::back_inserter(text_), " Z{:.3f}", *m.z);
        }
        if (m.e) {
            fmt::format_to(std::back_inserter(text_), " E{:.5f}", *m.e);
        }
        if (write_feed) {
            fmt::format_to(std::back_inserter(text_), " F{:.0f}", feed);
        }
        out(text_);
    }

    /// Filament of the body and of the markings so far.
    [[nodiscard]] double body_mm() const {
        return body_mm_;
    }
    [[nodiscard]] double marks_mm() const {
        return marks_mm_;
    }

  private:
    /// The toolpath's fan speed, held to the material's share of it.
    [[nodiscard]] std::string fan_line(std::string_view in) const {
        std::string_view rest = in;
        if (text_io::consume_literal(rest, "M106 S")) {
            if (const auto speed = text_io::scan_number<int>(rest)) {
                return fmt::format("M106 S{}", *speed * job_.fan_percent / 100);
            }
        }
        return std::string(in);
    }

    /// Lift, change, and come back to the same point: the macro may leave the nozzle, the
    /// fan and the speed anywhere.
    void change_for_marks(int tool, const LineSink& out) {
        out(fmt::format("G1 Z{:.3f} F600", z_ + kChangeLiftMm));
        change_filament(machine_, tool, out);
        // A filament system may load a skew profile again when its change ends.
        if (job_.clear_skew) {
            out("SET_SKEW CLEAR=1");
        }
        set_accel(kAccel, job_, out);
        if (!fan_.empty()) {
            out(fan_);
        }
        out(fmt::format("G1 Z{:.3f} F600", z_ + kChangeLiftMm));
        out(fmt::format("G1 X{:.3f} Y{:.3f} F9000", x_ + cx_, y_ + cy_));
        out(fmt::format("G1 Z{:.3f} F600", z_));
        sent_feed_ = 0.0;
    }

    static constexpr double kLayerToleranceMm = 0.01;

    const PrintJob& job_;
    double first_layer_mm_;
    bool on_first_layer_ = true;
    double cx_;
    double cy_;
    double max_flow_;
    double flow_scale_;
    bool drop_retract_;
    const tuning::MachineSetup& machine_;
    std::optional<int> marks_tool_;
    std::string fan_;
    // The toolpath's own position, centered on 0,0. Its first move is a travel,
    // so where it starts from is never measured.
    double x_ = 0.0;
    double y_ = 0.0;
    double z_ = 0.0;
    double layer_z_ = 0.0; ///< of the last layer that extruded
    double file_feed_ = 0.0;
    double sent_feed_ = 0.0;
    bool in_marks_ = false;
    double body_mm_ = 0.0;
    double marks_mm_ = 0.0;
    std::string text_;
};

/// What each tool uses, as a slicer's footer lists it: one value per tool from T0. A filament
/// box reads it from the end of the file and refuses to map tools the file does not list.
void tool_usage(const PrintJob& job, double body_mm, double marks_mm, const LineSink& out) {
    if (!job.filament_tool) {
        return;
    }
    const int marks_tool = job.marks_tool.value_or(*job.filament_tool);
    std::string lengths;
    std::string materials;
    std::string temps;
    for (int tool = 0; tool <= std::max(*job.filament_tool, marks_tool); ++tool) {
        const double mm =
            (tool == *job.filament_tool ? body_mm : 0.0) + (tool == marks_tool ? marks_mm : 0.0);
        lengths += fmt::format("{}{:.2f}", tool > 0 ? ", " : "", mm);
        materials += fmt::format("{}{}", tool > 0 ? ";" : "", job.machine.material);
        temps += fmt::format("{}{}", tool > 0 ? "," : "", job.machine.nozzle_temp);
    }
    out(fmt::format("; filament used [mm] = {}", lengths));
    out(fmt::format("; filament_type = {}", materials));
    out(fmt::format("; nozzle_temperature = {}", temps));
    out(fmt::format("; nozzle_temperature_initial_layer = {}", temps));
}

bool prime_fits(const tuning::PrintArea& bed, double span_mm) {
    const double front = (bed.y_min + bed.y_max) / 2.0 - span_mm / 2.0;
    return front - (bed.y_min + kPrimeInsetMm) >= kPrimeClearMm;
}

void open_file(const Model& model, const ToolpathInfo& info, const PrintJob& job, bool primed,
               const LineSink& out) {
    const double x = (job.bed.x_min + job.bed.x_max) / 2.0;
    const double y = (job.bed.y_min + job.bed.y_max) / 2.0;
    const tuning::MachineSetup& m = job.machine;
    const tuning::PrintArea& part = m.covers;
    out(fmt::format("; generated by HelixScreen {}", model.title));
    out(fmt::format("; estimated printing time (normal mode) = {}m {}s", info.seconds / 60,
                    info.seconds % 60));
    out(fmt::format("; total layer number: {}", info.layers));
    out(fmt::format("; layer_height = {:.3g}", info.layer_mm));
    out(fmt::format("; first_layer_height = {:.3g}", info.first_layer_mm));
    out(fmt::format("; max_z_height = {:.2f}", info.height_mm));
    out(fmt::format("; first_layer_temperature = {}", m.nozzle_temp));
    out(fmt::format("; first_layer_bed_temperature = {}", m.bed_temp));
    if (!job.filament_tool) { // else tool_usage() ends the file with it
        out(fmt::format("; filament used [mm] = {:.1f}",
                        info.filament_mm * m.flow_ratio / kSlicedFlowRatio));
    }
    if (!m.material.empty()) {
        out(fmt::format("; filament_type = {}", m.material));
    }
    if (job.define_object) {
        out(fmt::format("EXCLUDE_OBJECT_DEFINE NAME={6} CENTER={0:.1f},{1:.1f} "
                        "POLYGON=[[{2:.1f},{3:.1f}],[{4:.1f},{3:.1f}],[{4:.1f},{5:.1f}],"
                        "[{2:.1f},{5:.1f}]]",
                        x, y, part.x_min, part.y_min, part.x_max, part.y_max, model.object));
    }
    for (const auto& l : tuning::machine_ready_lines(m)) {
        out(l);
    }
    if (job.filament_tool) {
        change_filament(m, *job.filament_tool, out);
    }
    out("G90");
    out("M83");
    // After the start macro, which may load a skew profile.
    if (job.clear_skew) {
        out("SET_SKEW CLEAR=1");
    }
    set_accel(kFirstLayerAccel, job, out);
    out("M107");
    if (primed) {
        for (const auto& l : tuning::prime_line_lines(
                 job.bed, static_cast<float>(info.first_layer_mm), info.line_width_mm,
                 static_cast<float>(kFilamentDiameterMm), job.max_flow_mm3_s, m.flow_ratio)) {
            out(l);
        }
    } else {
        // The start macro leaves the nozzle wherever its purge ended.
        out("G1 Z5 F600");
    }
}

} // namespace

const Nozzle* nozzle_for(const Model& model, float nozzle_mm) {
    for (const Nozzle& n : model.nozzles) {
        if (n.tag && std::abs(nozzle_mm - n.mm) <= kNozzleToleranceMm) {
            return &n;
        }
    }
    return nullptr;
}

bool is_print_accel(double accel) {
    return std::fabs(accel - kFirstLayerAccel) < 1.0 || std::fabs(accel - kAccel) < 1.0;
}

bool fits(const Model& model, int size_mm, const tuning::PrintArea& bed) {
    return size_mm + model.margin_mm <= std::min(bed.x_max - bed.x_min, bed.y_max - bed.y_min);
}

std::optional<ToolpathInfo> parse_toolpath_info(const Model& model, std::string_view line) {
    if (!text_io::consume_literal(line, "; helix-") ||
        !text_io::consume_literal(line, model.kind) || !text_io::consume_literal(line, " ")) {
        return std::nullopt;
    }
    ToolpathInfo info;
    // The fields in the order the generator writes them.
    auto field = [&line](std::string_view key, auto& value) {
        line = text_io::trim(line);
        if (!text_io::consume_literal(line, key)) {
            return false;
        }
        const auto read = text_io::scan_number<std::decay_t<decltype(value)>>(line);
        if (read) {
            value = *read;
        }
        return read.has_value();
    };
    if (field("size=", info.size_mm) && field("nozzle=", info.nozzle_mm) &&
        field("first_layer=", info.first_layer_mm) && field("layer=", info.layer_mm) &&
        field("line_width=", info.line_width_mm) && field("height=", info.height_mm) &&
        field("layers=", info.layers) && field("seconds=", info.seconds) &&
        field("filament_mm=", info.filament_mm)) {
        return info;
    }
    return std::nullopt;
}

ToolpathLines lines_of_file(std::string path) {
    return [path = std::move(path)](const LineSink& sink) {
        gzFile file = gzopen(path.c_str(), "rb");
        if (!file) {
            spdlog::error("[Toolpath] cannot open {}", path);
            return false;
        }
        char buffer[256];
        bool whole = true;
        while (whole && gzgets(file, buffer, sizeof(buffer))) {
            std::string_view line(buffer);
            // Every line ends in a newline; one without is cut off or too long.
            whole = !line.empty() && line.back() == '\n';
            if (whole) {
                line.remove_suffix(1);
                sink(line);
            }
        }
        int error = Z_OK;
        gzerror(file, &error);
        const bool closed = gzclose(file) == Z_OK;
        if (!whole || error != Z_OK || !closed) {
            spdlog::error("[Toolpath] {} is damaged", path);
            return false;
        }
        return true;
    };
}

ToolpathLines lines_of_text(std::string_view text) {
    return [text](const LineSink& sink) {
        std::string_view rest = text;
        while (!rest.empty()) {
            const size_t end = rest.find('\n');
            sink(rest.substr(0, end));
            rest.remove_prefix(end == std::string_view::npos ? rest.size() : end + 1);
        }
        return true;
    };
}

std::optional<ToolpathInfo> toolpath_info(const Model& model, const std::string& path) {
    gzFile file = gzopen(path.c_str(), "rb");
    if (!file) {
        spdlog::error("[Toolpath] cannot open {}", path);
        return std::nullopt;
    }
    char buffer[256];
    const bool read = gzgets(file, buffer, sizeof(buffer)) != nullptr;
    gzclose(file);
    return read ? parse_toolpath_info(model, text_io::trim(buffer)) : std::nullopt;
}

bool assemble(const Model& model, const ToolpathLines& toolpath, const PrintJob& wanted,
              const LineSink& out) {
    PrintJob job = wanted;
    if (!toolpath) {
        return false;
    }
    std::optional<Placer> placer;
    bool first = true;
    const bool read = toolpath([&](std::string_view line) {
        if (first) {
            first = false;
            const auto info = parse_toolpath_info(model, line);
            if (!info || !fits(model, info->size_mm, job.bed)) {
                spdlog::error("[Toolpath] toolpath has no header or does not fit the bed");
                return;
            }
            // The start, filament changes and end are all told where the part is.
            const float x = (job.bed.x_min + job.bed.x_max) / 2.0f;
            const float y = (job.bed.y_min + job.bed.y_max) / 2.0f;
            const float r = static_cast<float>((info->size_mm + model.margin_mm) / 2.0);
            job.machine.covers = {x - r, x + r, y - r, y + r};
            const bool primed = prime_fits(job.bed, info->size_mm + model.margin_mm);
            placer.emplace(job, info->first_layer_mm, primed);
            open_file(model, *info, job, primed, out);
        } else if (placer) {
            placer->line(line, out);
        }
    });
    if (!read || !placer) {
        return false;
    }
    if (job.max_accel_mm_s2 > 0.0) {
        set_accel(job.max_accel_mm_s2, job, out);
    }
    for (const auto& l : tuning::machine_finish_lines(job.machine)) {
        out(l);
    }
    tool_usage(job, placer->body_mm(), placer->marks_mm(), out);
    return true;
}

} // namespace helix::toolpath
