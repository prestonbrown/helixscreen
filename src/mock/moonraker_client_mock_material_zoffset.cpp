// SPDX-License-Identifier: GPL-3.0-or-later

// Z offset by material in the mock (HELIX_MOCK_MATERIAL_ZOFFSET,
// prestonbrown/helixscreen#2142). Two printers:
//
// start_print_vars: [gcode_macro _START_PRINT_VARS] carries variable_offset_<MAT>
//   lines, as Jacobean's K2 Kalico does; its START_PRINT applies
//   offset_<material> (else offset_default) with SET_GCODE_OFFSET Z= at print
//   start. MoonrakerAPIMock serves the file that defines the section
//   (overrides.cfg, included from printer.cfg).
// helix_macro: HelixScreen's HELIX_MATERIAL_OFFSET with [save_variables]; a
//   print start applies helix_zoffset_<material> (else _default), preferring
//   the material the screen passed in _HELIX_MATERIAL.next, and records it. The
//   helix_lane_pa companion is there too: HELIX_PA_TABLE rows load, and a print
//   start whose file has rows applies the lane's K (`applied` LANE) instead of
//   the material's entry.

#include "core/gcode_filename.h"
#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <string>

namespace {

constexpr const char* kVarsObject = "gcode_macro _START_PRINT_VARS";
constexpr const char* kHelixObject = "gcode_macro _HELIX_MATERIAL";

/// The helper macro's key rule: lower case, with '-', ' ', '+' and '.' as '_'.
std::string helix_key(std::string_view material) {
    std::string key = helix::text_io::to_lower(helix::text_io::trim(material));
    for (char& c : key) {
        if (c == '-' || c == ' ' || c == '+' || c == '.') {
            c = '_';
        }
    }
    return key.empty() ? "default" : key;
}

/// NAME=value from a command line, value up to the next blank, quotes stripped.
std::string param(const std::string& gcode, const char* name) {
    const std::string key = std::string(" ") + name + "=";
    const size_t at = gcode.find(key);
    if (at == std::string::npos) {
        return {};
    }
    const size_t start = at + key.size();
    // A single-quoted value runs to its closing quote, spaces included.
    if (start < gcode.size() && gcode[start] == '\'') {
        const size_t close = gcode.find('\'', start + 1);
        std::string inner = gcode.substr(start + 1, close == std::string::npos ? std::string::npos
                                                                               : close - start - 1);
        std::string out;
        for (char c : inner) {
            if (c != '"') {
                out += c;
            }
        }
        return out;
    }
    const size_t end = gcode.find_first_of(" \t\n", start);
    std::string value =
        gcode.substr(start, end == std::string::npos ? std::string::npos : end - start);
    std::string out;
    for (char c : value) {
        if (c != '\'' && c != '"') {
            out += c;
        }
    }
    return out;
}

} // namespace

MoonrakerClientMock::Impl::MaterialZOffsetMock MoonrakerClientMock::Impl::material_zoffset_mock() {
    const char* env = std::getenv("HELIX_MOCK_MATERIAL_ZOFFSET");
    const std::string mode = env ? env : "";
    if (mode == "start_print_vars") {
        return MaterialZOffsetMock::StartPrintVars;
    }
    if (mode == "helix_macro") {
        return MaterialZOffsetMock::HelixMacro;
    }
    return MaterialZOffsetMock::None;
}

void MoonrakerClientMock::Impl::append_material_zoffset_objects(json& objects) const {
    auto add = [&objects](const std::string& name) {
        for (const auto& o : objects) {
            if (o.is_string() && o.get<std::string>() == name) {
                return;
            }
        }
        objects.push_back(name);
    };
    switch (material_zoffset_mock()) {
    case MaterialZOffsetMock::StartPrintVars:
        add("gcode_macro START_PRINT");
        add(kVarsObject);
        break;
    case MaterialZOffsetMock::HelixMacro:
        add("gcode_macro HELIX_MATERIAL_OFFSET");
        add(kHelixObject);
        add("gcode_macro _HELIX_MATERIAL_PA");
        add("gcode_macro _HELIX_MATERIAL_PA_LANE");
        add("gcode_macro HELIX_BOX_DRY");
        add("helix_lane_pa");
        add("save_variables");
        break;
    case MaterialZOffsetMock::None:
        break;
    }
}

std::map<std::string, double> MoonrakerClientMock::Impl::initial_material_zoffset_values() {
    // A tuned-looking table, so the Settings rows have something to show.
    switch (material_zoffset_mock()) {
    case MaterialZOffsetMock::StartPrintVars:
        return {{"offset_pla", 0.0}, {"offset_petg", 0.04},   {"offset_abs", -0.02},
                {"offset_asa", 0.0}, {"offset_default", 0.0}, {"offset_probe", 0.0}};
    case MaterialZOffsetMock::HelixMacro:
        return {{"helix_zoffset_pla", 0.02},
                {"helix_zoffset_petg", 0.06},
                {"helix_zoffset_default", 0.0}};
    case MaterialZOffsetMock::None:
        break;
    }
    return {};
}

std::map<std::string, std::string> MoonrakerClientMock::Impl::material_zoffset_config_files() {
    if (material_zoffset_mock() != MaterialZOffsetMock::StartPrintVars) {
        return {};
    }
    // Where Jacobean's K2 Kalico keeps the table, so a Save can edit it.
    return {{"printer.cfg", "[include overrides.cfg]\n\n[printer]\nkinematics: corexy\n"},
            {"overrides.cfg", "[gcode_macro _START_PRINT_VARS]\n"
                              "# per-material first-layer offsets\n"
                              "variable_offset_PLA: 0\n"
                              "variable_offset_PETG: 0.04\n"
                              "variable_offset_ABS: -0.02\n"
                              "variable_offset_ASA: 0\n"
                              "variable_offset_DEFAULT: 0\n"
                              "variable_offset_PROBE: 0\n"
                              "variable_heat_soak: 0 # minutes\n"
                              "gcode:\n"}};
}

bool MoonrakerClientMock::Impl::lane_pa_names_job(const std::string& printed) const {
    // As the companion reads print_stats: the table's file, or a staged copy of it.
    if (lane_pa_file_.empty() || printed.empty()) {
        return false;
    }
    if (printed == lane_pa_file_) {
        return true;
    }
    if (!helix::gcode::is_rewritten_gcode_path(printed)) {
        return false;
    }
    if (const auto original = helix::gcode::trusted_original_path(printed)) {
        return *original == lane_pa_file_;
    }
    return helix::gcode::resolve_gcode_filename(printed) ==
           helix::gcode::get_filename_basename(lane_pa_file_);
}

json MoonrakerClientMock::Impl::material_zoffset_status_json() const {
    std::lock_guard<std::mutex> lock(material_zoffset_mutex_);
    json status = json::object();
    switch (material_zoffset_mock()) {
    case MaterialZOffsetMock::StartPrintVars: {
        json vars = {{"heat_soak", 0}};
        for (const auto& [k, v] : material_zoffset_values_) {
            vars[k] = v;
        }
        status[kVarsObject] = vars;
        break;
    }
    case MaterialZOffsetMock::HelixMacro: {
        json vars = json::object();
        for (const auto& [k, v] : material_zoffset_values_) {
            vars[k] = v;
        }
        status["save_variables"] = {{"variables", vars}};
        status[kHelixObject] = {{"next", material_zoffset_next_},
                                {"next_file", material_zoffset_next_file_},
                                {"applied", material_zoffset_applied_},
                                {"apply_count", material_zoffset_apply_count_}};
        status["gcode_macro _HELIX_MATERIAL_PA"] = {{"applied", material_pa_applied_}};
        json job_rows = json::object();
        json loaded_row = json::object();
        if (lane_pa_names_job(material_zoffset_job_file_)) {
            for (const auto& [lane, k] : lane_pa_rows_) {
                job_rows[lane] = {{"extruder", "extruder"}, {"k", k}};
            }
            // The mock takes the job's first row as the loaded lane's.
            if (!lane_pa_rows_.empty()) {
                loaded_row = job_rows[lane_pa_rows_.begin()->first];
                loaded_row["lane"] = lane_pa_rows_.begin()->first;
            }
        }
        status["helix_lane_pa"] = {{"version", 1},         {"available", true},
                                   {"reason", nullptr},    {"file", lane_pa_file_},
                                   {"job_rows", job_rows}, {"loaded_row", loaded_row}};
        break;
    }
    case MaterialZOffsetMock::None:
        break;
    }
    return status;
}

bool MoonrakerClientMock::Impl::apply_lane_pa_table_line(const std::string& cmd,
                                                         const std::string& line) {
    if (cmd != "HELIX_PA_TABLE") {
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(material_zoffset_mutex_);
        if (param(line, "CLEAR") == "1") {
            lane_pa_file_.clear();
            lane_pa_rows_.clear();
        } else {
            const std::string file = param(line, "FILE");
            if (file != lane_pa_file_) {
                lane_pa_rows_.clear();
                lane_pa_file_ = file;
            }
            lane_pa_rows_[param(line, "LANE")] =
                helix::text_io::parse_leading<double>(param(line, "PA")).value_or(0.0);
        }
    }
    spdlog::info("[MoonrakerClientMock] HELIX_PA_TABLE: {}", line);
    return true;
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_material_zoffset(const std::string& gcode) {
    const MaterialZOffsetMock mode = material_zoffset_mock();
    const std::string cmd = gcode.substr(0, gcode.find_first_of(" \t\n"));
    if (cmd == "SET_GCODE_VARIABLE") {
        const std::string macro = helix::text_io::to_upper(param(gcode, "MACRO"));
        const std::string variable = helix::text_io::to_lower(param(gcode, "VARIABLE"));
        const std::string value = param(gcode, "VALUE");
        if (mode == MaterialZOffsetMock::StartPrintVars && macro == "_START_PRINT_VARS") {
            {
                std::lock_guard<std::mutex> lock(material_zoffset_mutex_);
                if (material_zoffset_values_.count(variable) == 0) {
                    std::lock_guard<std::mutex> err_lock(gcode_error_mutex_);
                    last_gcode_error_ = "Unknown gcode_macro variable '" + variable + "'";
                    return 1;
                }
                material_zoffset_values_[variable] =
                    helix::text_io::parse_leading<double>(value).value_or(0.0);
            }
            spdlog::info("[MoonrakerClientMock] _START_PRINT_VARS {} = {}", variable, value);
            dispatch_status_update(material_zoffset_status_json());
            return 0;
        }
        if (mode == MaterialZOffsetMock::HelixMacro && macro == "_HELIX_MATERIAL" &&
            (variable == "next" || variable == "next_file")) {
            {
                std::lock_guard<std::mutex> lock(material_zoffset_mutex_);
                (variable == "next" ? material_zoffset_next_ : material_zoffset_next_file_) = value;
            }
            spdlog::info("[MoonrakerClientMock] _HELIX_MATERIAL {} = '{}'", variable, value);
            dispatch_status_update(material_zoffset_status_json());
            return 0;
        }
        return std::nullopt;
    }
    if (cmd == "HELIX_PA_TABLE" && mode == MaterialZOffsetMock::HelixMacro) {
        // The app sends a table's CLEAR and rows as one script, a command per line.
        gcode_each_command(gcode, &MoonrakerClientMock::Impl::apply_lane_pa_table_line);
        dispatch_status_update(material_zoffset_status_json());
        return 0;
    }
    if (cmd == "SAVE_VARIABLE" && mode == MaterialZOffsetMock::HelixMacro) {
        const std::string variable = helix::text_io::to_lower(param(gcode, "VARIABLE"));
        if (variable.rfind("helix_pa_", 0) == 0) {
            // Pressure advance entries mean nothing to the mock's prints.
            spdlog::info("[MoonrakerClientMock] SAVE_VARIABLE {} = {}", variable,
                         param(gcode, "VALUE"));
            return 0;
        }
        if (variable.rfind("helix_zoffset_", 0) != 0 &&
            variable != "helix_material_offset_enabled" &&
            variable != "helix_material_pa_enabled") {
            return std::nullopt;
        }
        {
            std::lock_guard<std::mutex> lock(material_zoffset_mutex_);
            material_zoffset_values_[variable] =
                helix::text_io::parse_leading<double>(param(gcode, "VALUE")).value_or(0.0);
        }
        spdlog::info("[MoonrakerClientMock] SAVE_VARIABLE {} = {}", variable,
                     param(gcode, "VALUE"));
        dispatch_status_update(material_zoffset_status_json());
        return 0;
    }
    return std::nullopt;
}

void MoonrakerClientMock::Impl::apply_material_zoffset_at_start(const std::string& filament_type,
                                                                const std::string& filename) {
    const MaterialZOffsetMock mode = material_zoffset_mock();
    if (mode == MaterialZOffsetMock::None) {
        return;
    }
    // The slicer passes the first filament: MATERIAL={filament_type[initial_extruder]}.
    const std::string first = std::string(
        helix::text_io::trim(std::string_view(filament_type).substr(0, filament_type.find(';'))));
    double offset = 0.0;
    std::string material;
    {
        std::lock_guard<std::mutex> lock(material_zoffset_mutex_);
        const auto lookup = [this](const std::string& key, const std::string& fallback) {
            auto it = material_zoffset_values_.find(key);
            if (it == material_zoffset_values_.end()) {
                it = material_zoffset_values_.find(fallback);
            }
            return it == material_zoffset_values_.end() ? 0.0 : it->second;
        };
        if (mode == MaterialZOffsetMock::StartPrintVars) {
            material = first;
            offset = lookup("offset_" + helix::text_io::to_lower(material), "offset_default");
        } else {
            // The hint counts only for the file it names, as the macro checks
            // it against print_stats.filename.
            const bool hinted =
                !material_zoffset_next_.empty() && material_zoffset_next_file_ == filename;
            material = helix::text_io::to_upper(hinted ? material_zoffset_next_ : first);
            material_zoffset_next_.clear();
            material_zoffset_next_file_.clear();
            material_zoffset_job_file_ = filename;
            // _HELIX_MATERIAL_PA applies the loaded lane's row whatever the material switch
            // says; the mock takes any row of the job as the loaded lane's.
            const auto pa_flag = material_zoffset_values_.find("helix_material_pa_enabled");
            if (!lane_pa_rows_.empty() && lane_pa_names_job(filename)) {
                material_pa_applied_ = "LANE";
            } else if (pa_flag != material_zoffset_values_.end() && pa_flag->second != 0.0) {
                material_pa_applied_ = "CONFIG";
            }
            const auto flag = material_zoffset_values_.find("helix_material_offset_enabled");
            if (flag == material_zoffset_values_.end() || flag->second == 0.0) {
                spdlog::info("[MoonrakerClientMock] HELIX_MATERIAL_OFFSET is switched off");
                return;
            }
            offset = lookup("helix_zoffset_" + helix_key(material), "helix_zoffset_default");
            material_zoffset_applied_ = material;
            ++material_zoffset_apply_count_;
        }
    }
    spdlog::info("[MoonrakerClientMock] Print start applies {:.3f} mm for '{}'", offset, material);
    gcode_offset_z_.store(offset);
    dispatch_gcode_move_update();
    dispatch_status_update(material_zoffset_status_json());
}
