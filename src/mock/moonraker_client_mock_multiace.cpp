// SPDX-License-Identifier: GPL-3.0-or-later

// multiACE mock hardware (HELIX_MOCK_AMS=multiace): the per-unit status frame, the
// head routes and the gcode that changes them.

#include "moonraker_client_mock_multiace.h"

#include "core/text_io.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cstdlib>
#include <mutex>
#include <string>
#include <vector>

using namespace helix;
using mock_internal::effective_mock_ams_env;

bool MoonrakerClientMock::Impl::is_mock_multiace() const {
    return effective_mock_ams_env() == "multiace";
}

namespace {

/// The mock's per-bay identity table, shared by every unit: bay 1 a tagged red
/// PLA, bay 2 a blue PETG, bay 3 empty, bay 4 a black PLA.
struct MultiaceBaySeed {
    const char* status;
    const char* material;
    const char* brand;
    std::array<int, 3> color;
};

constexpr std::array<MultiaceBaySeed, 4> kMultiaceBays{{
    {"ready", "PLA", "Anycubic", {255, 0, 0}},
    {"ready", "PETG", "Generic", {0, 0, 255}},
    {"empty", "", "", {0, 0, 0}},
    {"ready", "PLA", "Generic", {0, 0, 0}},
}};

/// The model string the engine reports for a unit of @p kind, as real rigs
/// report it.
const char* multiace_model(const std::string& kind) {
    if (kind == "ace2k") {
        return "ACE 2 Pro (ace2k)"; // i18n: do not translate
    }
    if (kind == "v2") {
        return "ACE 2 Pro"; // i18n: do not translate
    }
    if (kind == "cfs") {
        return "Creality CFS Nano"; // i18n: do not translate
    }
    return "ACE Pro"; // i18n: do not translate
}

/// One integer VAL= token of a gcode line, or @p fallback when absent.
int multiace_token(const std::string& gcode, const char* key, int fallback) {
    const std::string needle = std::string(key) + "=";
    const size_t at = gcode.find(needle);
    if (at == std::string::npos) {
        return fallback;
    }
    try {
        return std::stoi(gcode.substr(at + needle.size()));
    } catch (...) {
        return fallback;
    }
}

} // namespace

nlohmann::json MoonrakerClientMock::Impl::MultiAceRig::multiace_status_json() const {
    std::lock_guard<std::mutex> lock(multiace_mutex_);
    const bool head_mode = multiace_mode_ != "multi";
    nlohmann::json ace = {
        {"api_version", 1},
        {"mode", head_mode ? "head" : "multi"},
        {"swap_phase", multiace_swap_phase_},
        {"swap_in_progress", multiace_swap_phase_ != "idle" && multiace_swap_phase_ != "done"},
        {"unload_all_active", false},
        {"event_seq", 0},
        {"quad_replenish", false},
        {"quad_first", false},
    };

    nlohmann::json head_ace = nlohmann::json::object();
    nlohmann::json head_feeder = nlohmann::json::object();
    nlohmann::json head_manual = nlohmann::json::object();
    nlohmann::json head_source = nlohmann::json::object();
    nlohmann::json head_loading = nlohmann::json::object();
    nlohmann::json ace_heads = nlohmann::json::array();
    for (int h = 0; h < 4; ++h) {
        const std::string key = std::to_string(h);
        // The engine wires one unit per head; a head with no unit to spare is
        // fed from the side feeder, the state head_mode_2ace_2feeder models.
        const bool ace_fed = !multiace_head_is_feeder(h);
        head_ace[key] = head_mode ? (ace_fed ? h : -1) : 0;
        head_feeder[key] = head_mode && !ace_fed;
        head_manual[key] = !head_mode && !ace_fed;
        if (ace_fed) {
            ace_heads.push_back(h);
        }
        head_loading[key] = multiace_head_loading_[static_cast<size_t>(h)];
        const auto& route = multiace_route_[static_cast<size_t>(h)];
        if (route.first < 0) {
            head_source[key] = nullptr;
            continue;
        }
        const MultiaceBaySeed& bay = kMultiaceBays[static_cast<size_t>(route.second)];
        char color_hex[8];
        snprintf(color_hex, sizeof(color_hex), "%02X%02X%02X", bay.color[0], bay.color[1],
                 bay.color[2]);
        head_source[key] = {
            {"ace_index", route.first}, {"slot", route.second}, {"type", bay.material},
            {"color", color_hex},       {"brand", bay.brand},   {"subtype", ""},
            {"load_failed", false},
        };
    }
    ace["head_ace"] = head_ace;
    ace["head_source"] = head_source;
    if (multiace_reports_head_loading_) {
        ace["head_loading"] = head_loading;
    }
    ace["head_manual"] = head_manual;
    ace["head_feeder"] = head_feeder;
    ace["ace_heads"] = ace_heads;

    nlohmann::json aces = nlohmann::json::array();
    for (int u = 0; u < multiace_units_; ++u) {
        nlohmann::json slots = nlohmann::json::array();
        for (int s = 0; s < 4; ++s) {
            const MultiaceBaySeed& bay = kMultiaceBays[static_cast<size_t>(s)];
            slots.push_back({
                {"index", s},
                {"status", bay.status},
                {"material", bay.material},
                {"brand", bay.brand},
                {"color", json::array({bay.color[0], bay.color[1], bay.color[2]})},
                {"rfid", s == 0 ? 2 : 0},
            });
        }
        const std::string kind = u < static_cast<int>(multiace_kinds_.size())
                                     ? multiace_kinds_[static_cast<size_t>(u)]
                                     : "v1";
        aces.push_back({
            {"idx", u},
            {"unit_place", u},
            {"connected", true},
            {"protocol", kind},
            {"kind", kind},
            {"model", multiace_model(kind)},
            {"firmware", "V1.3.84"},
            {"status", "ready"},
            {"temp", 25},
            {"humidity", u == 0 ? json(31.5) : json(nullptr)},
            {"gate_status", json::array({1, 1, 0, 1})},
            {"slots", slots},
        });
    }
    ace["aces"] = aces;
    return ace;
}

nlohmann::json MoonrakerClientMock::Impl::MultiAceRig::multiace_print_task_config_json() const {
    // The U1 record: a side-feeder head keeps its own spool, a head an ACE feeds
    // records the routed bay's filament, and an ACE head with no route holds none.
    nlohmann::json ptc = owner_.u1_snapswap_status_json()["print_task_config"];
    std::lock_guard<std::mutex> lock(multiace_mutex_);
    for (size_t h = 0; h < multiace_route_.size(); ++h) {
        const auto& route = multiace_route_[h];
        if (multiace_head_is_feeder(static_cast<int>(h))) {
            continue;
        }
        if (route.first < 0 || !owner_.u1_filament_detected_[h]) {
            ptc["filament_exist"][h] = false;
            ptc["filament_type"][h] = "NONE";
            ptc["filament_vendor"][h] = "NONE";
            continue;
        }
        const MultiaceBaySeed& bay = kMultiaceBays[static_cast<size_t>(route.second)];
        char rgba[10];
        snprintf(rgba, sizeof(rgba), "%02X%02X%02XFF", bay.color[0], bay.color[1], bay.color[2]);
        ptc["filament_type"][h] = bay.material;
        ptc["filament_vendor"][h] = bay.brand;
        ptc["filament_color_rgba"][h] = rgba;
    }
    return ptc;
}

bool MoonrakerClientMock::Impl::MultiAceRig::apply_multiace_gcode(const std::string& gcode) {
    const size_t token_end = gcode.find_first_of(" \t");
    const std::string cmd = gcode.substr(0, token_end);
    const bool load = cmd == "ACE_LOAD_HEAD";
    const bool unload = cmd == "ACE_UNLOAD_HEAD" || cmd == "ACE_UNLOAD_ALL_HEADS";
    if (!load && !unload && cmd != "ACE_DRY" && cmd != "ACE_STOP_DRYING") {
        return false;
    }
    if (!owner_.is_mock_multiace()) {
        return false; // an ACE_* line on a printer the mock does not simulate
    }

    if (cmd == "ACE_DRY" || cmd == "ACE_STOP_DRYING") {
        spdlog::info("[MoonrakerClientMock] multiACE mock: {} acknowledged (dryer state is "
                     "static in the mock)",
                     cmd);
        return true;
    }

    std::vector<int> heads;
    if (cmd == "ACE_UNLOAD_ALL_HEADS") {
        // The engine's own loop unloads every head whose motion sensor sees
        // filament, ACE-fed, feeder and manual alike.
        for (int h = 0; h < 4; ++h) {
            if (owner_.u1_filament_detected_[static_cast<size_t>(h)]) {
                heads.push_back(h);
            }
        }
    } else {
        heads.push_back(std::clamp(multiace_token(gcode, "HEAD", 0), 0, 3));
    }

    for (int h : heads) {
        const auto i = static_cast<size_t>(h);
        if (load) {
            int ace = multiace_token(gcode, "ACE", -1);
            int slot = multiace_token(gcode, "SLOT", -1);
            {
                std::lock_guard<std::mutex> lock(multiace_mutex_);
                if (multiace_head_is_feeder(h)) {
                    // A feeder head loads from the side port: no bay is routed
                    // and head_source stays null, the engine's own shape.
                    ace = -1;
                } else {
                    if (ace < 0 || slot < 0) {
                        // A bare load takes the unit wired to the head (head
                        // mode) or unit 1, bay 1.
                        ace = (multiace_mode_ != "multi") ? h : 0;
                        slot = 0;
                    }
                    // HEAD is clamped where it is read; an out-of-range ACE or
                    // SLOT must not reach the route table or the bay seeds.
                    ace = std::clamp(ace, 0, multiace_units_ - 1);
                    slot = std::clamp(slot, 0, 3);
                    if (multiace_route_[i].first >= 0) {
                        // The engine feeds nothing into an occupied head.
                        spdlog::warn("[MoonrakerClientMock] multiACE mock: head {} already "
                                     "loaded - load feeds nothing",
                                     h);
                        continue;
                    }
                    multiace_route_[i] = {ace, slot};
                    multiace_swap_phase_ = "done";
                }
            }
            {
                std::lock_guard<std::mutex> lock(multiace_mutex_);
                multiace_head_loading_[i] = true;
            }
            owner_.u1_channel_state_[i] = "preload_finish";
            owner_.u1_filament_detected_[i] = true;
            owner_.publish_u1_channel_frame(h);
            {
                std::lock_guard<std::mutex> lock(multiace_mutex_);
                multiace_head_loading_[i] = false;
            }
            owner_.u1_channel_state_[i] = "load_finish";
            owner_.publish_u1_channel_frame(h);
        } else {
            bool had_route = false;
            {
                std::lock_guard<std::mutex> lock(multiace_mutex_);
                had_route = multiace_route_[i].first >= 0;
                multiace_route_[i] = {-1, -1};
                multiace_swap_phase_ = "idle";
            }
            if (had_route || owner_.u1_filament_detected_[i]) {
                owner_.u1_channel_state_[i] = "unload_heat_finish";
                owner_.publish_u1_channel_frame(h);
                // multiACE's feed unload parks the channel at preload_finish.
                owner_.u1_channel_state_[i] = "preload_finish";
                owner_.u1_filament_detected_[i] = false;
                owner_.publish_u1_channel_frame(h);
            }
        }
        spdlog::info("[MoonrakerClientMock] multiACE mock: {} head {}", load ? "load" : "unload",
                     h);
    }
    return true;
}

void MoonrakerClientMock::Impl::MultiAceRig::read_multiace_knobs() {
    std::lock_guard<std::mutex> lock(multiace_mutex_);
    if (const char* mode_env = std::getenv("HELIX_MOCK_MULTIACE_MODE")) {
        const std::string mode = helix::text_io::to_lower(mode_env);
        if (mode == "multi" || mode == "head") {
            multiace_mode_ = mode;
        } else {
            spdlog::warn("[MoonrakerClientMock] HELIX_MOCK_MULTIACE_MODE='{}' is not 'head' or "
                         "'multi' - using the default 'head'",
                         mode_env);
        }
    }
    if (const char* units_env = std::getenv("HELIX_MOCK_MULTIACE_UNITS")) {
        try {
            multiace_units_ = std::clamp(std::stoi(units_env), 1, 4);
        } catch (...) {
            spdlog::warn("[MoonrakerClientMock] HELIX_MOCK_MULTIACE_UNITS='{}' is not a number - "
                         "using 1",
                         units_env);
            multiace_units_ = 1;
        }
    }
    multiace_reports_head_loading_ = true;
    if (const char* engine_env = std::getenv("HELIX_MOCK_MULTIACE_ENGINE")) {
        const std::string engine = helix::text_io::to_lower(engine_env);
        if (engine == "legacy") {
            multiace_reports_head_loading_ = false;
        } else if (engine != "current") {
            spdlog::warn("[MoonrakerClientMock] HELIX_MOCK_MULTIACE_ENGINE='{}' is not 'current' "
                         "or 'legacy' - using 'current'",
                         engine_env);
        }
    }
    multiace_kinds_.clear();
    if (const char* kinds_env = std::getenv("HELIX_MOCK_MULTIACE_KINDS")) {
        for (std::string_view kind : helix::text_io::Lines(kinds_env, ',')) {
            multiace_kinds_.push_back(helix::text_io::to_lower(std::string(kind)));
        }
    }
    multiace_side_feeder_ = {};
    if (const char* heads_env = std::getenv("HELIX_MOCK_MULTIACE_FEEDER_HEADS")) {
        for (std::string_view head : helix::text_io::Lines(heads_env, ',')) {
            const auto n = helix::text_io::parse_int<int>(head);
            if (n && *n >= 1 && *n <= 4) {
                multiace_side_feeder_[static_cast<size_t>(*n - 1)] = true;
            } else {
                spdlog::warn("[MoonrakerClientMock] HELIX_MOCK_MULTIACE_FEEDER_HEADS: '{}' is "
                             "not a head 1-4",
                             head);
            }
        }
    }
    // One routed head at rest, so the path view has a chain to draw.
    const bool unrouted = std::all_of(multiace_route_.begin(), multiace_route_.end(),
                                      [](const auto& r) { return r.first < 0; });
    if (unrouted) {
        for (int h = 0; h < 4; ++h) {
            if (!multiace_head_is_feeder(h)) {
                multiace_route_[static_cast<size_t>(h)] =
                    multiace_mode_ != "multi" ? std::make_pair(h, 0) : std::make_pair(0, h);
                break;
            }
        }
    }
    spdlog::info("[MoonrakerClientMock] multiACE mock: mode={}, units={}, kinds listed={}",
                 multiace_mode_, multiace_units_, multiace_kinds_.size());
}

bool MoonrakerClientMock::Impl::apply_multiace_gcode(const std::string& gcode) {
    return multiace_->apply_multiace_gcode(gcode);
}

void MoonrakerClientMock::Impl::read_multiace_knobs() {
    multiace_->read_multiace_knobs();
}

nlohmann::json MoonrakerClientMock::Impl::multiace_status_json() const {
    return multiace_->multiace_status_json();
}

nlohmann::json MoonrakerClientMock::Impl::multiace_print_task_config_json() const {
    return multiace_->multiace_print_task_config_json();
}
