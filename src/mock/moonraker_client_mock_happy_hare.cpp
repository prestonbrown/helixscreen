// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Happy Hare 4 on one ERCF-style unit (the default --test persona): printer.mmu,
// mmu_machine and the configfile sections Happy Hare's Klipper plugin publishes, and
// the MMU_* / T<n> commands that change them, so real discovery builds the production
// AmsBackendHappyHare. Field shapes follow tests/fixtures/happy_hare_v4_*.json and
// Happy Hare's mmu.py get_status().

#include "moonraker_client_mock_happy_hare.h"

#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "hv/json.hpp"

using json = nlohmann::json;

namespace helix::mock {

namespace {

/// The mock Spoolman's spools 1-8, gate N carrying spool N+1 in turn.
struct SampleSpool {
    uint32_t rgb;
    const char* name;
    const char* material;
    const char* vendor;
    int temperature;
};
constexpr SampleSpool kSampleSpools[] = {
    {0x1A1A2E, "Jet Black", "PLA", "Polymaker", 210},
    {0x26DCD9, "Silk Blue", "Silk PLA", "eSUN", 215},
    {0x00AEFF, "Pop Blue", "ASA", "Elegoo", 250},
    {0xD20000, "Fire Engine Red", "ABS", "Flashforge", 245},
    {0xF4E111, "Signal Yellow", "PETG", "Kingroon", 235},
    {0xE8E8E8, "Clear", "TPU", "Overture", 225},
    {0x8A949E, "Gray ASA", "ASA", "Bambu Lab", 250},
    {0xA2AAAD, "PolyMax PC Grey", "PC", "Polymaker", 270},
};
constexpr int kNumSampleSpools = sizeof(kSampleSpools) / sizeof(kSampleSpools[0]);
constexpr int kMaxGates = 16;
constexpr const char* kVersion = "4.2.0";
constexpr const char* kUnitName = "unit0";
constexpr double kBowdenLengthMm = 550.0; ///< every gate's calibrated bowden length
constexpr const char* kBufferName = "buffer0";
/// How long a NEXT_SPOOLID stays pending on 4.3 before Happy Hare drops it.
constexpr double kPendingSpoolSeconds = 300.0;

/// "1,0,2" as ints; an entry that is not a number is dropped, so a malformed
/// list comes back short and the caller's length check refuses it.
std::vector<int> parse_int_csv(const std::string& csv) {
    std::vector<int> values;
    size_t start = 0;
    while (start <= csv.size()) {
        const size_t comma = std::min(csv.find(',', start), csv.size());
        if (const auto v = text_io::parse_leading<int>(csv.substr(start, comma - start))) {
            values.push_back(*v);
        }
        start = comma + 1;
    }
    return values;
}

/// [mmu_parameters] disable_heater and timeout_pause: Happy Hare's defaults.
constexpr double kDisableHeaterS = 600.0;
constexpr double kTimeoutPauseS = 72000.0;

std::optional<int> int_param(const std::string& gcode, const char* key) {
    const auto v = mock_internal::gcode_param(gcode, key);
    return v ? text_io::parse_leading<int>(*v) : std::nullopt;
}

std::string hex_color(uint32_t rgb) {
    static constexpr char kDigits[] = "0123456789ABCDEF";
    std::string out(6, '0');
    for (int i = 5; i >= 0; --i, rgb >>= 4) {
        out[static_cast<size_t>(i)] = kDigits[rgb & 0xF];
    }
    return out;
}

HappyHareReply refuse(std::string message) {
    HappyHareReply r;
    r.handled = true;
    r.error = std::move(message);
    return r;
}

HappyHareReply done() {
    HappyHareReply r;
    r.handled = true;
    return r;
}

HappyHareReply printed(std::string message) {
    HappyHareReply r = done();
    r.console.push_back(std::move(message));
    return r;
}

/// Happy Hare's _format_minutes(): "4 hours 59 minutes", "1 hour", "<1 minute".
std::string format_minutes(int minutes) {
    const int hours = minutes / 60;
    const int mins = minutes % 60;
    std::string out;
    if (hours) {
        out += fmt::format("{} hour{}", hours, hours == 1 ? "" : "s");
    }
    if (mins) {
        out += fmt::format("{}{} minute{}", out.empty() ? "" : " ", mins, mins == 1 ? "" : "s");
    }
    return out.empty() ? "<1 minute" : out;
}

/// The mock's heater, named in the unit's config and in mmu_machine.
constexpr const char* kHeaterName = "mmu_heater";
/// heater_default_dry_humidity and the TEMP / TIMER a bare DRY=1 uses.
constexpr float kDefaultDryHumidity = 25.0f;
constexpr float kDefaultDryTempC = 45.0f;
constexpr int kDefaultDryMinutes = 240;

double steady_seconds() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

} // namespace

HappyHareSim::HappyHareSim(int gates, std::string environment_sensor, bool development,
                           const HappyHareMockUnit& unit)
    : environment_sensor_(std::move(environment_sensor)), development_(development), unit_(unit),
      clock_(steady_seconds) {
    // Happy Hare's own counters (config/macros/mmu_state.cfg); the blade is past its limit.
    counters_ = {{"cutter_blade", 4001, 4000, "Inspect/replace filament cutting blade"},
                 {"servo_down", 1520, 5000, "Inspect servo arm for wear/damage"},
                 {"mmu_restarts", 9, -1, ""}};
    const int n = std::clamp(gates, 1, kMaxGates);
    for (int i = 0; i < n; ++i) {
        const SampleSpool& s = kSampleSpools[i % kNumSampleSpools];
        // 1 kg spools at a spread of fill levels.
        gates_.push_back({1, s.rgb, s.material, s.vendor, s.name, i + 1, s.temperature,
                          1000 - 130 * (i % kNumSampleSpools), 1000});
        ttg_map_.push_back(i);
        endless_spool_groups_.push_back(i);
    }
    if (n > 3) {
        gates_[3].status = 0;
    }
    // A TD-1 scan on gate 1, a shade off its spool's color.
    if (n > 1) {
        gates_[1].td = 1.8;
        gates_[1].td1_color = "3fc9b8";
    }
}

void HappyHareSim::prep_runout(int gate) {
    if (gate < 0 || gate >= static_cast<int>(gates_.size()))
        return;
    gates_[static_cast<size_t>(gate)].status = 0;
    gate_ = gate;
    tool_ = tool_for_gate(gate);
    filament_pos_ = 3;
    print_state_ = "pause_locked";
    paused_at_ = clock_();
    reason_for_pause_ = fmt::format("Runout detected on T{} (gate {}) by mmu_entry_{}\nNo "
                                    "alternative gates available",
                                    tool_, gate, gate);
}

void HappyHareSim::place_filament(int gate, int filament_pos) {
    if (gate < 0 || gate >= static_cast<int>(gates_.size()) || filament_pos < kPosUnloaded ||
        filament_pos > kPosLoaded)
        return;
    gate_ = gate;
    tool_ = tool_for_gate(gate);
    filament_pos_ = filament_pos;
}

int HappyHareSim::gate_for_tool(int tool) const {
    return tool >= 0 && tool < static_cast<int>(ttg_map_.size()) ? ttg_map_[tool] : -1;
}

int HappyHareSim::tool_for_gate(int gate) const {
    if (gate == kGateBypass) {
        return kGateBypass;
    }
    const auto it = std::find(ttg_map_.begin(), ttg_map_.end(), gate);
    return it == ttg_map_.end() ? -1 : static_cast<int>(it - ttg_map_.begin());
}

namespace {
// The sync feedback bias the mock reports (-1..1): HELIX_MOCK_SYNC_BIAS, else @p fallback.
double mock_sync_bias(double fallback) {
    const char* env = std::getenv("HELIX_MOCK_SYNC_BIAS");
    return env ? std::atof(env) : fallback;
}
} // namespace

void HappyHareSim::add_path_sensors(json& sensors) const {
    // Where filament_pos puts the filament, as Happy Hare's sensor table reads it: the gate's
    // shared exit from HOMED_GATE (1), the extruder entry from HOMED_ENTRY (5), the toolhead
    // sensor from HOMED_TS (8). Happy Hare 4 also publishes v3's mmu_gate under its old name.
    json path = {{"mmu_shared_exit", filament_pos_ >= 1},
                 {"extruder", filament_pos_ >= 5},
                 {"toolhead", filament_pos_ >= 8}};
    if (gate_ >= 0) {
        path["mmu_entry"] = gate_ < static_cast<int>(gates_.size()) && gates_[gate_].status > 0;
    }
    // HELIX_MOCK_HH_SENSOR_CONFLICT=<name>: that sensor reads the opposite of the position,
    // as a stuck switch or a jam would. HELIX_MOCK_HH_SENSOR_DISABLED=<name>: it is disabled.
    if (const char* conflict = std::getenv("HELIX_MOCK_HH_SENSOR_CONFLICT");
        conflict && path.contains(conflict) && path[conflict].is_boolean()) {
        path[conflict] = !path[conflict].get<bool>();
    }
    if (const char* disabled = std::getenv("HELIX_MOCK_HH_SENSOR_DISABLED");
        disabled && path.contains(disabled)) {
        path[disabled] = nullptr;
    }
    for (auto& [name, value] : path.items()) {
        sensors[name] = value;
    }
    sensors["mmu_gate"] = sensors["mmu_shared_exit"];
}

json HappyHareSim::homing_status() const {
    // HELIX_MOCK_HH_HOMING=<sensor>: a homing move seeking it stands still, for a screenshot.
    if (const char* forced = std::getenv("HELIX_MOCK_HH_HOMING"); forced && *forced) {
        return {{"endstops", json::array({forced})}, {"triggered", true}};
    }
    // A load homes to the extruder entry from the bowden and to the toolhead sensor past it.
    if (action_ == "Loading" && filament_pos_ == 3) {
        return {{"endstops", json::array({"extruder"})}, {"triggered", true}};
    }
    if (action_ == "Loading" && filament_pos_ == 7) {
        return {{"endstops", json::array({"toolhead"})}, {"triggered", true}};
    }
    return nullptr;
}

json HappyHareSim::status() const {
    const size_t n = gates_.size();
    json status = json::array(), rgb = json::array(), color = json::array(),
         material = json::array(), vendor = json::array(), name = json::array(),
         spool_id = json::array(), temperature = json::array(), espooler = json::array(),
         drying = json::array(), remaining = json::array(), initial = json::array(),
         td = json::array(), td1_color = json::array();
    json sensors = json::object();
    for (size_t i = 0; i < n; ++i) {
        const HappyHareGate& g = gates_[i];
        status.push_back(g.status);
        rgb.push_back(g.rgb);
        color.push_back(hex_color(g.rgb));
        material.push_back(g.material);
        vendor.push_back(g.vendor);
        name.push_back(g.name);
        spool_id.push_back(g.spool_id);
        temperature.push_back(g.temperature);
        remaining.push_back(g.remaining_weight);
        initial.push_back(g.initial_weight);
        td.push_back(g.td >= 0 ? json(g.td) : json(nullptr));
        td1_color.push_back(g.td1_color);
        const bool feeding = filament_pos_ == kPosLoaded && static_cast<int>(i) == gate_;
        espooler.push_back(feeding ? "assist" : "");
        drying.push_back(drying_ ? "active" : "");
        sensors["mmu_entry_" + std::to_string(i)] = g.status > 0;
    }
    add_path_sensors(sensors);

    const char* filament = filament_pos_ == kPosLoaded     ? "Loaded"
                           : filament_pos_ == kPosUnloaded ? "Unloaded"
                                                           : "Unknown";
    const bool feeding = filament_pos_ == kPosLoaded;
    json out = {
        {"enabled", enabled_},
        {"num_units", 1},
        {"num_gates", static_cast<int>(n)},
        {"unit", 0},
        {"is_homed", homed_},
        {"next_tool", next_tool_},
        {"print_state", print_state_},
        {"reason_for_pause", reason_for_pause_},
        {"gate", gate_},
        {"tool", tool_},
        {"filament", filament},
        {"filament_pos", filament_pos_},
        {"action", action_},
        {"bowden_progress", bowden_progress_},
        {"has_bypass", true},
        {"num_toolchanges", num_toolchanges_},
        {"slicer_tool_map",
         {{"total_toolchanges",
           total_toolchanges_ >= 0 ? nlohmann::json(total_toolchanges_) : nlohmann::json()}}},
        {"ttg_map", ttg_map_},
        {"endless_spool_groups", endless_spool_groups_},
        {"endless_spool_enabled", endless_spool_enabled_},
        {"gate_status", status},
        {"gate_color_rgb", rgb},
        {"gate_color", color},
        {"gate_material", material},
        {"gate_vendor", vendor},
        {"gate_name", name},
        {"gate_spool_id", spool_id},
        {"gate_temperature", temperature},
        {"spoolman_support", "off"},
        {"pending_spool_id", pending_spool_id_},
        {"gate_td", td},
        {"gate_td1_color", td1_color},
        {"sensors", sensors},
        {"clog_detection_enabled", 2},
        {"encoder",
         {{"enabled", true},
          {"flow_rate", 85},
          {"detection_mode", 2},
          {"desired_headroom", 5.0},
          {"detection_length", 12.4},
          {"headroom", 8.0},
          {"min_headroom", 4.2}}},
        {"sync_drive", feeding},
        {"sync_feedback_state", feeding ? "compressed" : "neutral"},
        {"sync_feedback_bias_modelled", mock_sync_bias(feeding ? 0.15 : 0.0)},
        {"sync_feedback_bias_raw", feeding ? 0.18 : 0.0},
        {"sync_feedback_flow_rate", 98.5},
        {"sync_feedback_enabled", sync_feedback_enabled_},
        {"fans", json::array({{{"unit", kUnitName},
                               {"first_gate", 0},
                               {"per_gate", false},
                               {"enabled", fan_enabled_},
                               {"modes", {fan_mode_}}}})},
        {"espooler_active", feeding ? "assist" : ""},
        {"espooler", espooler},
        {"drying_state", drying},
        // The unit has a proportional buffer and an encoder, so FlowGuard reports
        // the buffer's readings beside the encoder's mode. The high-water marks
        // stand at a past near-clog and a smaller tangle.
        {"flowguard",
         {{"trigger", ""},
          {"reason", ""},
          {"level", feeding ? 0.15 : 0.0},
          {"max_clog", 0.42},
          {"max_tangle", -0.27},
          {"active", feeding},
          {"enabled", flowguard_enabled_},
          {"encoder_mode", 2}}},
        {"tangle_prevention",
         {{"enabled", true},
          {"active", false},
          {"boosted", false},
          {"threshold", 0.6},
          {"release", 0.3}}},
        {"gate_remaining_weight", remaining},
        {"gate_initial_weight", initial},
    };
    if (development_) {
        out["pending_spool_id_timeout"] =
            pending_spool_timeout_ ? json(*pending_spool_timeout_) : json(nullptr);
        out["homing"] = homing_status();
        // One entry per unit: the running drying cycle, null while not drying.
        json cycle = nullptr;
        if (drying_) {
            cycle = {{"temp", drying_->temp_c},
                     {"time", drying_->minutes},
                     {"humidity_target", drying_->humidity_target},
                     {"start_time", drying_->start_s},
                     {"end_time", drying_->start_s + drying_->minutes * 60.0},
                     {"rotate", false}};
        }
        out["drying"] = json::array({cycle});
        // A pause's deadlines on the reactor clock: the heater goes off while the MMU
        // is locked, and the idle timeout runs for the whole pause.
        const bool locked = print_state_ == "pause_locked";
        const bool paused = locked || print_state_ == "paused";
        out["hotend_off_time"] =
            locked && paused_at_ ? json(*paused_at_ + kDisableHeaterS) : json(nullptr);
        out["idle_timeout_time"] =
            paused && paused_at_ ? json(*paused_at_ + kTimeoutPauseS) : json(nullptr);
    }
    return out;
}

json HappyHareSim::save_variables() const {
    // Lifetime totals from a few hundred swaps, and each gate's health, the way
    // Happy Hare persists them (SaveVariableManager namespaces per unit).
    json vars = {
        {"mmu__revision", 1},
        {"mmu_statistics_swaps",
         {{"total_swaps", 412},
          {"swaps_since_pause", 37},
          {"swaps_since_pause_record", 154},
          {"total_pauses", 6},
          {"pause", 2710.0},
          {"pre_unload", 41.2},
          {"form_tip", 4120.0},
          {"unload", 9064.0},
          {"post_unload", 82.4},
          {"pre_load", 41.2},
          {"load", 7828.0},
          {"purge", 5356.0},
          {"post_load", 412.0},
          {"total", 27192.0}}},
    };
    json counters = json::object();
    for (const Counter& c : counters_) {
        counters[c.id] = {
            {"count", c.count}, {"limit", c.limit}, {"warning", c.warning}, {"pause", false}};
    }
    vars["mmu_statistics_counters"] = counters;
    // Gate 2 slips and has failed twice; the empty gate 3 has never been measured.
    static constexpr double kQuality[] = {0.991, 0.972, 0.912, -1.0};
    for (size_t g = 0; g < gates_.size(); ++g) {
        const double q = kQuality[g % 4];
        const bool measured = q >= 0.0;
        const int loads = measured ? 120 - static_cast<int>(g) * 10 : 0;
        vars[fmt::format("mmu_{}_statistics_gate_{}", kUnitName, g)] = {
            {"pauses", g == 2 ? 2 : 0},
            {"loads", loads},
            {"load_distance", loads * 650.0},
            {"load_delta", measured ? loads * 650.0 * (1.0 - q) : 0.0},
            {"unloads", loads},
            {"unload_distance", loads * 640.0},
            {"unload_delta", measured ? loads * 640.0 * (1.0 - q) * 0.8 : 0.0},
            {"load_failures", g == 2 ? 2 : 0},
            {"unload_failures", 0},
            {"quality", q}};
    }
    vars[std::string("mmu_") + kUnitName + "_bowden_lengths"] =
        std::vector<double>(gates_.size(), kBowdenLengthMm);
    return vars;
}

json HappyHareSim::machine_status() const {
    json unit = {{"name", kUnitName},
                 {"display_name", std::string(unit_.display_name)},
                 {"vendor", std::string(unit_.vendor)},
                 {"version", "3.0"},
                 {"num_gates", static_cast<int>(gates_.size())},
                 {"first_gate", 0},
                 {"selector_type", std::string(unit_.selector_type)},
                 {"is_homed", true},
                 {"has_bypass", true},
                 {"filament_always_gripped", false},
                 {"filament_buffer", true}};
    if (!environment_sensor_.empty()) {
        unit["environment_sensor"] = environment_sensor_;
    }
    if (has_heater()) {
        unit["filament_heater"] = std::string("heater_generic ") + kHeaterName;
    }
    return {{"happy_hare_version", kVersion},
            {"num_units", 1},
            {"num_gates", static_cast<int>(gates_.size())},
            {"unit_0", unit}};
}

json HappyHareSim::config_sections() const {
    // A Type B unit drives each gate on its own and carries no encoder.
    const bool type_b = unit_.selector_type == "VirtualSelector";
    json unit = {{"num_gates", static_cast<int>(gates_.size())},
                 {"vendor", std::string(unit_.vendor)},
                 {"display_name", std::string(unit_.display_name)},
                 {"selector_type", std::string(unit_.selector_type)},
                 {"encoder", !type_b},
                 {"buffer", kBufferName},
                 {"toolhead", "default"}};
    if (const size_t sp = environment_sensor_.find(' '); sp != std::string::npos) {
        unit["environment_sensor"] = environment_sensor_.substr(sp + 1);
    }
    if (has_heater()) {
        unit["filament_heater"] = kHeaterName;
    }
    json sections = {{"mmu_machine", {{"happy_hare_version", kVersion}, {"units", {kUnitName}}}},
                     {"mmu_parameters",
                      {{"form_tip_macro", "_MMU_FORM_TIP"},
                       {"extruder_load_speed", 15.0},
                       {"extruder_unload_speed", 20.0}}},
                     {std::string("mmu_unit ") + kUnitName, unit},
                     {std::string("mmu_buffer ") + kBufferName,
                      {{"analog_pin", "PA3"}, {"buffer_spring_state", "tension"}}},
                     {std::string("mmu_unit_parameters ") + kUnitName,
                      {{"gear_load_speed", 150.0},
                       {"gear_from_filament_buffer_speed", 150.0},
                       {"gear_unload_speed", 150.0},
                       {"sync_to_extruder", 1},
                       {"heater_max_temp", 70.0},
                       {"heater_default_dry_humidity", kDefaultDryHumidity},
                       {"flowguard_encoder_mode", 2}}},
                     {"mmu_toolhead default",
                      {{"toolhead_extruder_to_nozzle", 72.0},
                       {"toolhead_sensor_to_nozzle", 62.0},
                       {"toolhead_entry_to_extruder", 8.0},
                       {"toolhead_residual_filament", 0.0},
                       {"toolhead_ooze_reduction", 0.0}}}};
    if (development_) {
        sections["mmu_parameters"]["endless_spool_auto_groups"] = 1;
    }
    return sections;
}

void HappyHareSim::append_unload(std::vector<HappyHareStep>& steps) const {
    // filament_pos and bowden_progress per step: Happy Hare counts the bowden's share
    // down as an unload empties it.
    struct Step {
        const char* action;
        int pos;
        int bowden;
    };
    for (const Step& st : {Step{"Forming Tip", kPosLoaded, -1},
                           {"Unloading", 7, -1},
                           {"Unloading", 3, 50},
                           {"Unloading", 1, -1},
                           {"Unloading", kPosUnloaded, -1}}) {
        steps.push_back({st.action, st.pos, gate_, tool_, -1, st.bowden});
    }
}

void HappyHareSim::append_load(std::vector<HappyHareStep>& steps, int gate, int tool) const {
    steps.push_back({"Selecting", kPosUnloaded, gate, tool});
    for (const auto& [pos, bowden] :
         {std::pair<int, int>{1, -1}, {3, 40}, {3, 80}, {5, -1}, {7, -1}, {kPosLoaded, -1}}) {
        steps.push_back({"Loading", pos, gate, tool, -1, bowden});
    }
}

HappyHareReply HappyHareSim::move(std::vector<HappyHareStep> steps) {
    HappyHareReply r = done();
    if (steps.empty()) {
        return r;
    }
    steps.back().action = "Idle";
    busy_ = true;
    r.steps = std::move(steps);
    return r;
}

void HappyHareSim::apply(const HappyHareStep& step, bool last) {
    action_ = step.action;
    filament_pos_ = step.filament_pos;
    bowden_progress_ = step.bowden_progress;
    // Happy Hare counts a change once it completes.
    if (last && next_tool_ >= 0) {
        ++num_toolchanges_;
    }
    next_tool_ = step.next_tool;
    gate_ = step.gate;
    tool_ = step.tool;
    if (step.emptied_gate >= 0 && step.emptied_gate < static_cast<int>(gates_.size())) {
        gates_[static_cast<size_t>(step.emptied_gate)].status = 0;
    }
    if (last) {
        busy_ = false;
        // A load hands the pending spool to the gate it loaded.
        if (filament_pos_ == kPosLoaded && pending_spool_id_ > 0 && gate_ >= 0 &&
            gate_ < static_cast<int>(gates_.size())) {
            gates_[static_cast<size_t>(gate_)].spool_id = pending_spool_id_;
            pending_spool_id_ = -1;
            pending_spool_timeout_.reset();
        }
    }
}

void HappyHareSim::load_tool_now(int tool) {
    const int gate = gate_for_tool(tool);
    if (busy_ || gate < 0 || gates_[static_cast<size_t>(gate)].status == 0) {
        return;
    }
    gate_ = gate;
    tool_ = tool;
    filament_pos_ = kPosLoaded;
    action_ = "Idle";
}

void HappyHareSim::begin_print(int total_toolchanges) {
    total_toolchanges_ = total_toolchanges;
    num_toolchanges_ = tool_ >= 0 && filament_pos_ == kPosLoaded ? 1 : 0;
}

int HappyHareSim::next_print_tool() const {
    const int tools = static_cast<int>(ttg_map_.size());
    for (int i = 1; i < tools; ++i) {
        const int tool = (std::max(tool_, 0) + i) % tools;
        const int gate = gate_for_tool(tool);
        if (gate >= 0 && gate < static_cast<int>(gates_.size()) &&
            gates_[static_cast<size_t>(gate)].status != 0) {
            return tool;
        }
    }
    return -1;
}

HappyHareReply HappyHareSim::gate_map(const std::string& gcode) {
    // NEXT_SPOOLID stages a spool for whichever gate loads next; 0 cancels. 4.3
    // drops it after a while (pending_spool_id_timeout).
    if (const auto next = int_param(gcode, "NEXT_SPOOLID")) {
        if (*next > 0) {
            pending_spool_id_ = *next;
            if (development_) {
                pending_spool_timeout_ = clock_() + kPendingSpoolSeconds;
            }
        } else {
            pending_spool_id_ = -1;
            pending_spool_timeout_.reset();
        }
        return done();
    }
    const auto gate = int_param(gcode, "GATE");
    if (!gate || *gate < 0 || *gate >= static_cast<int>(gates_.size())) {
        return refuse("MMU_GATE_MAP: GATE must name a gate");
    }
    HappyHareGate& g = gates_[static_cast<size_t>(*gate)];
    if (const auto v = mock_internal::gcode_param(gcode, "MATERIAL")) {
        g.material = *v;
    }
    if (const auto v = mock_internal::gcode_param(gcode, "COLOR")) {
        std::string hex = *v;
        if (!hex.empty() && hex[0] == '#') {
            hex.erase(0, 1);
        }
        g.rgb = hex.empty() ? 0 : static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16));
    }
    if (const auto v = mock_internal::gcode_param(gcode, "NAME")) {
        g.name = *v;
    }
    if (const auto v = mock_internal::gcode_param(gcode, "VENDOR")) {
        g.vendor = *v;
    }
    if (const auto v = int_param(gcode, "SPOOLID")) {
        g.spool_id = *v;
    }
    // TEMP=0 keeps the gate's temperature, as Happy Hare reads it.
    if (const auto v = int_param(gcode, "TEMP"); v && *v != 0) {
        g.temperature = *v;
    }
    if (const auto v = int_param(gcode, "WEIGHT")) {
        g.remaining_weight = *v;
    }
    if (const auto v = int_param(gcode, "INITIAL_WEIGHT")) {
        g.initial_weight = *v;
    }
    if (const auto v = int_param(gcode, "AVAILABLE")) {
        g.status = *v;
    }
    return done();
}

HappyHareReply HappyHareSim::endless_spool(const std::string& gcode) {
    if (const auto v = int_param(gcode, "ENABLE")) {
        endless_spool_enabled_ = *v != 0;
    }
    if (int_param(gcode, "RESET").value_or(0) != 0) {
        for (size_t i = 0; i < endless_spool_groups_.size(); ++i) {
            endless_spool_groups_[i] = static_cast<int>(i);
        }
    }
    if (const auto csv = mock_internal::gcode_param(gcode, "GROUPS")) {
        std::vector<int> groups = parse_int_csv(*csv);
        if (groups.size() != endless_spool_groups_.size()) {
            return refuse("MMU_ENDLESS_SPOOL: GROUPS needs one group per gate");
        }
        endless_spool_groups_ = std::move(groups);
    }
    return done();
}

void HappyHareSim::start_external_drying(float temp_c, int minutes, float humidity_target) {
    drying_ = HappyHareDryCycle{temp_c, minutes, humidity_target, clock_()};
}

std::string HappyHareSim::drying_report(const char* header) const {
    std::string gates;
    for (size_t i = 0; i < gates_.size(); ++i) {
        gates += (i ? "," : "") + std::to_string(i);
    }
    const double left_s = drying_->start_s + drying_->minutes * 60.0 - clock_();
    const int left_min = std::max(static_cast<int>(left_s / 60.0), 0);
    // The wording of Happy Hare 4's MMU_HEATER (extras/mmu/commands/mmu_heater.py).
    return fmt::format("{}\nDrying filaments in gates: {}\nCycle time: {} (remaining: {})\n"
                       "Target humidity: {:.1f}%\nDrying temp: {:.1f}°C (current: {:.1f}°C)\n"
                       "Venting not operational (heater_vent_interval is 0)",
                       header, gates, format_minutes(drying_->minutes), format_minutes(left_min),
                       drying_->humidity_target, drying_->temp_c, drying_->temp_c);
}

HappyHareReply HappyHareSim::heater(const std::string& gcode) {
    if (!has_heater()) {
        return refuse(std::string("No MMU heater configured on ") + kUnitName);
    }
    const auto temp = int_param(gcode, "TEMP");
    if (int_param(gcode, "STOP").value_or(0) != 0 || (temp && *temp == 0)) {
        if (!drying_) {
            return printed("Heater turned off");
        }
        drying_.reset();
        return printed("Cancelled drying cycle");
    }
    if (int_param(gcode, "DRY").value_or(0) != 0) {
        if (drying_) {
            return printed("MMU already in filament drying cycle. Stop current cycle first");
        }
        const auto humidity = mock_internal::gcode_param(gcode, "HUMIDITY");
        start_external_drying(
            temp ? static_cast<float>(*temp) : kDefaultDryTempC,
            int_param(gcode, "TIMER").value_or(kDefaultDryMinutes),
            humidity ? text_io::parse_leading<float>(*humidity).value_or(kDefaultDryHumidity)
                     : kDefaultDryHumidity);
        return printed(drying_report("MMU filament drying cycle started:"));
    }
    if (temp) {
        // Raw heater control: the setpoint alone, the cycle (if any) carries on.
        if (drying_) {
            drying_->temp_c = static_cast<float>(*temp);
        }
        return done();
    }
    if (drying_) {
        return printed(drying_report("MMU is in filament drying cycle:"));
    }
    return printed("Not in drying cycle and heater is off");
}

bool HappyHareSim::is_move_command(const std::string& gcode) {
    const std::string cmd = gcode.substr(0, gcode.find_first_of(" \t\r\n"));
    return cmd == "MMU_LOAD" || cmd == "MMU_UNLOAD" || cmd == "MMU_EJECT" || cmd == "MMU_SELECT" ||
           cmd == "MMU_SELECT_BYPASS" || cmd == "MMU_HOME" || cmd == "MMU_CHANGE_TOOL" ||
           (cmd.size() >= 2 && cmd[0] == 'T' &&
            cmd.find_first_not_of("0123456789", 1) == std::string::npos);
}

HappyHareReply HappyHareSim::command(const std::string& gcode) {
    const std::string cmd = gcode.substr(0, gcode.find_first_of(" \t\r\n"));
    const int num_gates = static_cast<int>(gates_.size());
    const auto valid_gate = [&](std::optional<int> g) { return g && *g >= 0 && *g < num_gates; };
    const bool moves = is_move_command(gcode);
    if (moves && busy_) {
        return refuse("MMU is busy");
    }
    const bool tool_change = cmd.size() >= 2 && cmd[0] == 'T' &&
                             cmd.find_first_not_of("0123456789", 1) == std::string::npos;
    if (cmd == "MMU") {
        // ENABLE is required: Happy Hare reads it with get_int('ENABLE') and no default.
        const auto enable = int_param(gcode, "ENABLE");
        if (!enable) {
            return refuse("Error on 'MMU': missing ENABLE");
        }
        enabled_ = *enable != 0;
        // Disabling turns the motors off, and the selector loses its position.
        if (!enabled_) {
            homed_ = false;
        }
        return done();
    }
    if (!enabled_ && (tool_change || cmd.rfind("MMU_", 0) == 0)) {
        return refuse("Operation not possible. MMU is disabled. Please use MMU ENABLE=1 to use");
    }
    if (cmd == "MMU_MOTORS_OFF") {
        homed_ = false;
        return done();
    }

    if (cmd.size() >= 2 && cmd[0] == 'T' &&
        cmd.find_first_not_of("0123456789", 1) == std::string::npos) {
        const auto tool = text_io::parse_leading<int>(cmd.substr(1));
        const int gate = tool ? gate_for_tool(*tool) : -1;
        if (gate < 0) {
            return refuse("Invalid tool " + cmd);
        }
        if (gates_[static_cast<size_t>(gate)].status == 0) {
            return refuse("Gate " + std::to_string(gate) + " is empty");
        }
        if (loaded() && gate == gate_) {
            return done();
        }
        std::vector<HappyHareStep> steps;
        if (loaded()) {
            append_unload(steps);
        }
        append_load(steps, gate, *tool);
        // Happy Hare names the tool it is changing to until the change completes.
        for (size_t i = 0; i + 1 < steps.size(); ++i) {
            steps[i].next_tool = *tool;
        }
        return move(std::move(steps));
    }
    if (cmd == "MMU_LOAD") {
        if (int_param(gcode, "EXTRUDER_ONLY").value_or(0) != 0) {
            return move({{"Loading Ext", 7, gate_, tool_}, {"Idle", kPosLoaded, gate_, tool_}});
        }
        // Happy Hare's MMU_LOAD reads no GATE: it loads the selected gate.
        const int gate = gate_;
        if (gate < 0 || gate >= num_gates) {
            return refuse("MMU_LOAD: no gate selected");
        }
        if (loaded()) {
            return refuse("Filament already loaded");
        }
        if (gates_[static_cast<size_t>(gate)].status == 0) {
            return refuse("Gate " + std::to_string(gate) + " is empty");
        }
        std::vector<HappyHareStep> steps;
        append_load(steps, gate, tool_for_gate(gate));
        return move(std::move(steps));
    }
    if (cmd == "MMU_UNLOAD") {
        if (!loaded()) {
            return done();
        }
        std::vector<HappyHareStep> steps;
        append_unload(steps);
        return move(std::move(steps));
    }
    if (cmd == "MMU_EJECT") {
        const auto g = int_param(gcode, "GATE");
        const int gate = g.value_or(gate_);
        if (gate < 0 || gate >= num_gates) {
            return refuse("MMU_EJECT: GATE must name a gate");
        }
        std::vector<HappyHareStep> steps;
        if (loaded() && gate == gate_) {
            append_unload(steps);
            // Happy Hare reads "unloaded" before its unload: the loaded gate is
            // ejected only with FORCE=1, else MMU_EJECT stops at the unload.
            if (int_param(gcode, "FORCE").value_or(0) == 0) {
                return move(std::move(steps));
            }
        } else {
            steps.push_back({"Selecting", kPosUnloaded, gate, tool_for_gate(gate)});
        }
        steps.push_back({"Unloading", kPosUnloaded, gate, tool_for_gate(gate), gate});
        return move(std::move(steps));
    }
    if (cmd == "MMU_SELECT" || cmd == "MMU_SELECT_BYPASS") {
        if (loaded()) {
            return refuse("Unload before selecting another gate");
        }
        int gate = kGateBypass;
        if (cmd == "MMU_SELECT" && int_param(gcode, "BYPASS").value_or(0) == 0) {
            const auto t = int_param(gcode, "TOOL");
            const auto g = t ? std::optional<int>(gate_for_tool(*t)) : int_param(gcode, "GATE");
            if (!valid_gate(g)) {
                return refuse("MMU_SELECT: GATE or TOOL must name a gate");
            }
            gate = *g;
        }
        return move({{"Selecting", kPosUnloaded, gate, tool_for_gate(gate)},
                     {"Idle", kPosUnloaded, gate, tool_for_gate(gate)}});
    }
    if (cmd == "MMU_HOME") {
        if (loaded()) {
            return refuse("Unload before homing the selector");
        }
        homed_ = true;
        return move(
            {{"Homing", kPosUnloaded, gate_, tool_}, {"Idle", kPosUnloaded, 0, tool_for_gate(0)}});
    }
    if (cmd == "MMU_PRELOAD") {
        const auto g = int_param(gcode, "GATE");
        if (!valid_gate(g)) {
            return refuse("MMU_PRELOAD: GATE must name a gate");
        }
        gates_[static_cast<size_t>(*g)].status = 1;
        return done();
    }
    if (cmd == "MMU_CHECK_GATE") {
        for (HappyHareGate& g : gates_) {
            if (g.status < 0) {
                g.status = 1;
            }
        }
        return done();
    }
    if (cmd == "MMU_RECOVER") {
        reason_for_pause_.clear();
        if (print_state_ == "pause_locked") {
            print_state_ = "paused";
        }
        return done();
    }
    if (cmd == "MMU_STATS") {
        // COUNTER=<name> RESET=1 zeroes a counter that exists, as Happy Hare does.
        const auto counter = mock_internal::gcode_param(gcode, "COUNTER");
        for (Counter& c : counters_) {
            if (counter && c.id == *counter && int_param(gcode, "RESET").value_or(0) != 0) {
                c.count = 0;
            }
        }
        return done();
    }
    if (cmd == "MMU_GATE_MAP") {
        return gate_map(gcode);
    }
    if (cmd == "MMU_TTG_MAP") {
        if (int_param(gcode, "RESET").value_or(0) != 0) {
            for (size_t i = 0; i < ttg_map_.size(); ++i) {
                ttg_map_[i] = static_cast<int>(i);
            }
            return done();
        }
        if (const auto csv = mock_internal::gcode_param(gcode, "MAP")) {
            std::vector<int> map = parse_int_csv(*csv);
            if (map.size() != gates_.size() ||
                std::any_of(map.begin(), map.end(), [&](int gate) { return !valid_gate(gate); })) {
                return refuse("MMU_TTG_MAP: MAP needs one gate per tool");
            }
            ttg_map_ = std::move(map);
            // Happy Hare 4.3's ensure_ttg_match(): the selected tool follows the
            // loaded gate.
            if (gate_ >= 0 && (tool_ < 0 || ttg_map_[static_cast<size_t>(tool_)] != gate_)) {
                const auto it = std::find(ttg_map_.begin(), ttg_map_.end(), gate_);
                tool_ = it == ttg_map_.end() ? -1 : static_cast<int>(it - ttg_map_.begin());
            }
            return done();
        }
        const auto t = int_param(gcode, "TOOL");
        const auto g = int_param(gcode, "GATE");
        if (!t || *t < 0 || *t >= static_cast<int>(ttg_map_.size()) || !valid_gate(g)) {
            return refuse("MMU_TTG_MAP: TOOL and GATE must name a tool and a gate");
        }
        ttg_map_[static_cast<size_t>(*t)] = *g;
        if (gate_ == *g) {
            tool_ = *t;
        }
        return done();
    }
    if (cmd == "MMU_ENDLESS_SPOOL") {
        return endless_spool(gcode);
    }
    if (cmd == "MMU_HEATER") {
        return heater(gcode);
    }
    // Parameters as Happy Hare's own commands take them (extras/mmu/commands/
    // mmu_sync_feedback.py, mmu_fan.py); RESET, ADJUST_TENSION and AUTOTUNE change
    // nothing the status reports, so they are only acknowledged.
    if (cmd == "MMU_SYNC_FEEDBACK") {
        if (const auto enable = int_param(gcode, "ENABLE")) {
            sync_feedback_enabled_ = *enable != 0;
        }
        return done();
    }
    if (cmd == "MMU_FLOWGUARD") {
        if (const auto enable = int_param(gcode, "ENABLE")) {
            flowguard_enabled_ = *enable != 0;
        }
        return done();
    }
    if (cmd == "MMU_FAN") {
        if (const auto enable = int_param(gcode, "ENABLE")) {
            fan_enabled_ = *enable != 0;
        }
        if (const auto forced = int_param(gcode, "FAN_FORCED");
            forced && *forced >= 0 && *forced <= 2) {
            fan_mode_ = *forced;
        }
        return done();
    }
    return {};
}

} // namespace helix::mock

// ============================================================================
// MoonrakerClientMock glue
// ============================================================================

bool MoonrakerClientMock::Impl::is_mock_happy_hare() const {
    return mmu_enabled_ && !is_mock_medusahc() && !is_mock_ifs_module() && !is_mock_zmod_ifs() &&
           !is_mock_openams() && !is_mock_indx() && !is_mock_lane_status() && !is_mock_ace() &&
           !mock_toolchanger_selected() && !is_mock_afc_rig() && !is_mock_u1_snapswap() &&
           helix::mock::inherits_default(printer_type_, helix::mock::default_object::kHappyHareMmu);
}

void MoonrakerClientMock::Impl::init_happy_hare(int gates) {
    const bool dryer_sensor =
        helix::mock::inherits_default(printer_type_, helix::mock::default_object::kHtu21dDryer);
    const char* development = std::getenv("HELIX_MOCK_HH_DEVELOPMENT");
    const std::string mode = mock_internal::effective_mock_ams_env();
    const helix::mock::HappyHareMockUnit* unit = helix::mock::happy_hare_mock_unit(mode);
    const int real = helix::mock::mock_real_lane_count(mode, gates);
    if (real != gates) {
        spdlog::info("[MoonrakerClientMock] Happy Hare mock {} is built with {} gates; ignoring {}",
                     mode, real, gates);
    }
    hh_sim_ = std::make_unique<helix::mock::HappyHareSim>(
        real, dryer_sensor ? "temperature_sensor dryer" : "",
        development != nullptr && std::string(development) == "1",
        unit ? *unit : helix::mock::kHappyHareErcf);
    // Happy Hare's deadlines are on Klipper's reactor clock: the clock the mock's
    // status frames stamp as their eventtime.
    hh_sim_->set_clock([this] {
        return static_cast<double>(tick_count_.load()) * kSimulationIntervalMs / 1000.0;
    });
    // HELIX_MOCK_HH_DRYING="TEMP,MINUTES,HUMIDITY": a cycle already running when HelixScreen
    // connects, started from another console, so no report of it has been printed.
    if (const char* drying = std::getenv("HELIX_MOCK_HH_DRYING"); drying && hh_sim_->has_heater()) {
        std::vector<float> v;
        std::string_view rest(drying);
        while (!rest.empty()) {
            const size_t comma = rest.find(',');
            v.push_back(helix::text_io::parse_leading<float>(rest.substr(0, comma)).value_or(0.0f));
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        }
        v.resize(3, 0.0f);
        hh_sim_->start_external_drying(v[0] > 0 ? v[0] : 45.0f,
                                       v[1] > 0 ? static_cast<int>(v[1]) : 240,
                                       v[2] > 0 ? v[2] : 25.0f);
    }
    if (const char* v = std::getenv("HELIX_MOCK_HH_DISABLED"); v && std::string(v) == "1") {
        hh_sim_->set_enabled(false);
        hh_sim_->set_homed(false);
    }
    if (const char* v = std::getenv("HELIX_MOCK_HH_UNHOMED"); v && std::string(v) == "1") {
        hh_sim_->set_homed(false);
    }
    if (const char* v = std::getenv("HELIX_MOCK_HH_FILAMENT_POS")) {
        if (const auto pos = helix::text_io::parse_leading<int>(v)) {
            hh_sim_->place_filament(0, *pos);
        }
    }
    // HELIX_MOCK_AMS_FILL's "prepfault" gate: the print paused on its entry sensor's runout.
    if (const char* fill = std::getenv("HELIX_MOCK_AMS_FILL")) {
        std::string_view rest(fill);
        for (int gate = 0; !rest.empty(); ++gate) {
            const size_t comma = rest.find(',');
            if (rest.substr(0, comma) == "prepfault")
                hh_sim_->prep_runout(gate);
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
        }
    }
}

json MoonrakerClientMock::Impl::happy_hare_mmu_status() const {
    std::lock_guard<std::mutex> lock(hh_mutex_);
    return hh_sim_->status();
}

json MoonrakerClientMock::Impl::happy_hare_mmu_frame(const json* fields) const {
    std::lock_guard<std::mutex> lock(hh_mutex_);
    json full = hh_sim_->status();
    const json& wanted = fields ? *fields : hh_subscribed_fields_;
    if (!wanted.is_array()) {
        return full;
    }
    json frame = json::object();
    for (const auto& field : wanted) {
        if (!field.is_string()) {
            continue;
        }
        if (auto it = full.find(field.get<std::string>()); it != full.end()) {
            frame[it.key()] = std::move(*it);
        }
    }
    return frame;
}

void MoonrakerClientMock::Impl::set_happy_hare_subscribed_fields(const json& fields) {
    std::lock_guard<std::mutex> lock(hh_mutex_);
    hh_subscribed_fields_ = fields.is_array() ? fields : json();
}

json MoonrakerClientMock::Impl::happy_hare_status_json() const {
    if (!is_mock_happy_hare()) {
        return json::object();
    }
    std::lock_guard<std::mutex> lock(hh_mutex_);
    return {{"mmu", hh_sim_->status()},
            {"mmu_machine", hh_sim_->machine_status()},
            {"save_variables", {{"variables", hh_sim_->save_variables()}}}};
}

json MoonrakerClientMock::Impl::happy_hare_save_variables() const {
    if (!is_mock_happy_hare()) {
        return json::object();
    }
    std::lock_guard<std::mutex> lock(hh_mutex_);
    return hh_sim_->save_variables();
}

json MoonrakerClientMock::Impl::happy_hare_config_sections() const {
    if (!is_mock_happy_hare()) {
        return json::object();
    }
    std::lock_guard<std::mutex> lock(hh_mutex_);
    return hh_sim_->config_sections();
}

bool MoonrakerClientMock::Impl::happy_hare_drives() const {
    // The mmu object is published either way; its commands are the sim's only while
    // the production backend is the one sending them.
    return is_mock_happy_hare() &&
           helix::mock::mock_hardware_backend(mock_internal::effective_mock_ams_env(),
                                              std::getenv("HELIX_MOCK_PRINTER")) != nullptr;
}

void MoonrakerClientMock::Impl::happy_hare_load_tool_now(int tool) {
    if (!happy_hare_drives()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(hh_mutex_);
        hh_sim_->load_tool_now(tool);
    }
    dispatch_status_update({{"mmu", happy_hare_mmu_frame()}});
}

namespace {
/// Tool changes the auto print plays after its first tool, evenly through the print.
constexpr int kHappyHarePrintChanges = 4;
} // namespace

void MoonrakerClientMock::Impl::happy_hare_begin_print(bool play_toolchanges) {
    hh_print_changes_issued_.store(-1);
    hh_print_change_queued_.store(false);
    if (!happy_hare_drives() || !play_toolchanges) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(hh_mutex_);
        hh_sim_->begin_print(kHappyHarePrintChanges + 1);
    }
    hh_print_changes_issued_.store(0);
    dispatch_status_update({{"mmu", happy_hare_mmu_frame()}});
}

void MoonrakerClientMock::Impl::service_happy_hare_toolchanges() {
    const int issued = hh_print_changes_issued_.load();
    if (issued < 0 || issued >= kHappyHarePrintChanges || hh_print_change_queued_.load() ||
        print_progress_.load() < static_cast<double>(issued + 1) / (kHappyHarePrintChanges + 1)) {
        return;
    }
    int tool = -1;
    {
        std::lock_guard<std::mutex> lock(hh_mutex_);
        if (hh_sim_->busy()) {
            return;
        }
        tool = hh_sim_->next_print_tool();
    }
    if (tool < 0) {
        // No gate holds filament: the change is skipped, not retried.
        hh_print_changes_issued_.store(issued + 1);
        return;
    }
    // Counted once T<n> runs, so a change the main thread never reaches is not one issued.
    hh_print_change_queued_.store(true);
    const std::string command = "T" + std::to_string(tool); // DISPLAY_NUMBERING_OK: G-code
    hh_print_lifetime_.token().defer(
        "MoonrakerClientMock::happy_hare_print_toolchange", [this, command, issued]() {
            gcode_happy_hare(command);
            // A print begun meanwhile keeps its own count.
            int expected = issued;
            hh_print_changes_issued_.compare_exchange_strong(expected, issued + 1);
            hh_print_change_queued_.store(false);
        });
}

MoonrakerClientMock::Impl::GcodeResult
MoonrakerClientMock::Impl::gcode_happy_hare(const std::string& gcode) {
    if (!happy_hare_drives()) {
        return std::nullopt;
    }
    helix::mock::HappyHareReply reply;
    {
        std::lock_guard<std::mutex> lock(hh_mutex_);
        reply = hh_sim_->command(gcode);
    }
    if (!reply.handled) {
        return std::nullopt;
    }
    if (!reply.error.empty()) {
        spdlog::info("[MoonrakerClientMock] Happy Hare refused '{}': {}", gcode, reply.error);
        dispatch_gcode_response("!! " + reply.error);
        std::lock_guard<std::mutex> lock(gcode_error_mutex_);
        last_gcode_error_ = reply.error;
        return 1;
    }
    spdlog::debug("[MoonrakerClientMock] Happy Hare: {}", gcode);
    for (const std::string& message : reply.console) {
        dispatch_gcode_response(mock_internal::respond_info_text(message));
    }
    if (reply.steps.empty()) {
        json frame = {{"mmu", happy_hare_mmu_frame()}};
        if (gcode.rfind("MMU_STATS", 0) == 0) {
            std::lock_guard<std::mutex> lock(hh_mutex_);
            frame["save_variables"] = {{"variables", hh_sim_->save_variables()}};
        }
        dispatch_status_update(frame);
        return 0;
    }

    // One frame per step, the way Happy Hare's action and filament_pos move
    // through an operation.
    constexpr uint32_t kStepMs = 400;
    const auto apply = [this](helix::mock::HappyHareStep step, bool last) {
        {
            std::lock_guard<std::mutex> lock(hh_mutex_);
            hh_sim_->apply(step, last);
        }
        dispatch_status_update({{"mmu", happy_hare_mmu_frame()}});
    };
    const helix::mock::HappyHareStep final_step = reply.steps.back();
    reply.steps.pop_back();
    std::vector<helix::SharedCallback<void()>> steps;
    for (const auto& step : reply.steps) {
        steps.emplace_back([apply, step] { apply(step, false); });
    }
    auto wait = std::make_shared<HappyHareMoveWait>();
    {
        std::lock_guard<std::mutex> lock(hh_mutex_);
        hh_started_move_ = wait;
    }
    play_console_steps(std::move(steps), kStepMs, [apply, final_step, wait] {
        apply(final_step, true);
        spdlog::info("[MoonrakerClientMock] Happy Hare: gate {} tool {} filament_pos {}",
                     final_step.gate, final_step.tool, final_step.filament_pos);
        wait->ended = true;
        if (auto on_end = std::exchange(wait->on_end, nullptr)) {
            on_end();
        }
    });
    return 0;
}

void MoonrakerClientMock::Impl::forget_happy_hare_move() {
    std::lock_guard<std::mutex> lock(hh_mutex_);
    hh_started_move_.reset();
}

std::shared_ptr<MoonrakerClientMock::Impl::HappyHareMoveWait>
MoonrakerClientMock::Impl::playing_happy_hare_move() {
    std::lock_guard<std::mutex> lock(hh_mutex_);
    auto move = std::exchange(hh_started_move_, nullptr);
    return move && !move->ended ? move : nullptr;
}
