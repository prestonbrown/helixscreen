// SPDX-License-Identifier: GPL-3.0-or-later

// Creality CFS mock hardware (HELIX_MOCK_AMS=cfs): the stock K1 `box` frame and
// the box gcode that drives it, so the production AmsBackendCfs runs under --test.

#include "mock/moonraker_client_mock_impl.h"
#include "mock_persona.h"
#include "moonraker_client_mock.h"
#include "moonraker_client_mock_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

using namespace helix;
using mock_internal::effective_mock_ams_env;

bool MoonrakerClientMock::Impl::is_mock_cfs() const {
    // "cfs"/"cfs-k1": the K1 stock dialect. try_create_mock() declines these
    // values so the production AmsBackendCfs runs (pair with
    // HELIX_MOCK_PRINTER=k1 to latch the dialect).
    const std::string ams_type = effective_mock_ams_env();
    return ams_type == "cfs" || ams_type == "cfs-k1";
}

namespace {

// One box.operation built from (name, state) steps, as box_change.py publishes it.
nlohmann::json cfs_fork_operation(const char* kind, const char* state,
                                  std::initializer_list<std::pair<const char*, const char*>> plan,
                                  const char* message = nullptr) {
    nlohmann::json steps = nlohmann::json::array();
    for (const auto& [name, step_state] : plan) {
        steps.push_back({{"name", name},
                         {"state", step_state},
                         {"done_mm", nullptr},
                         {"total_mm", nullptr},
                         {"estimated", false},
                         {"temperature", nullptr}});
    }
    return {
        {"kind", kind},  {"state", state},
        {"source", 0},   {"target", 1},
        {"elapsed", 0},  {"message", message ? nlohmann::json(message) : nlohmann::json(nullptr)},
        {"steps", steps}};
}

// printer.box.operation for HELIX_MOCK_CFS_OPERATION. A step name: a swap's plan
// (heat, cut, unload, load, heat, purge) with the first step of that name running
// and the earlier ones done. "homing": the same swap started with no step begun.
// "pull": an External unload waiting at its pull step. "waiting": a print's
// External -> bay change stopped at its pull step with the module's instruction.
// Unset or an unknown name: null, the module between commands.
nlohmann::json cfs_fork_operation_json(const char* active) {
    if (active == nullptr) {
        return nullptr;
    }
    const std::string_view which(active);
    if (which == "homing") {
        return cfs_fork_operation("change", "running",
                                  {{"heat", "pending"},
                                   {"cut", "pending"},
                                   {"unload", "pending"},
                                   {"load", "pending"},
                                   {"heat", "pending"},
                                   {"purge", "pending"}});
    }
    if (which == "pull") {
        return cfs_fork_operation("unload", "running",
                                  {{"heat", "done"}, {"cut", "done"}, {"pull", "active"}});
    }
    if (which == "waiting") {
        return cfs_fork_operation(
            "change", "waiting",
            {{"heat", "done"},
             {"cut", "done"},
             {"pull", "active"},
             {"load", "pending"},
             {"purge", "pending"},
             {"temperature", "pending"},
             {"return", "pending"}},
            "Box 1, slot 2 is next. Pull the External filament out, then resume.");
    }
    static const char* const kPlan[] = {"heat", "cut", "unload", "load", "heat", "purge"};
    int running = -1;
    for (int i = 0; i < 6; ++i) {
        if (which == kPlan[i]) {
            running = i;
            break;
        }
    }
    if (running < 0) {
        return nullptr;
    }
    const auto at = [running](int i) {
        return i < running ? "done" : i == running ? "active" : "pending";
    };
    return cfs_fork_operation("change", "running",
                              {{kPlan[0], at(0)},
                               {kPlan[1], at(1)},
                               {kPlan[2], at(2)},
                               {kPlan[3], at(3)},
                               {kPlan[4], at(4)},
                               {kPlan[5], at(5)}});
}

// load_path.clog_detection for HELIX_MOCK_CFS_CLOG: "off" is the idle frame a
// K2 Plus published (enabled, not counting), "counting" has the extruder 20 mm
// into its 80 mm threshold, "tripped" past it. Unset or any other value: none.
std::optional<nlohmann::json> cfs_fork_clog_detection_json(const char* mode) {
    if (mode == nullptr) {
        return std::nullopt;
    }
    const std::string_view m(mode);
    nlohmann::json clog = {
        {"enabled", true},     {"baseline_ready", false},       {"encoder_reset_mm", 18.0},
        {"event_count", 0},    {"extruder_threshold_mm", 80.0}, {"triggered", false},
        {"state", "inactive"}, {"extruder_delta_mm", nullptr},  {"encoder_delta_mm", nullptr}};
    if (m == "counting" || m == "tripped") {
        clog["state"] = "active";
        clog["baseline_ready"] = true;
        clog["extruder_delta_mm"] = m == "tripped" ? 80.9 : 20.0;
        clog["encoder_delta_mm"] = 0.0;
        clog["triggered"] = m == "tripped";
    } else if (m != "off") {
        return std::nullopt;
    }
    return clog;
}

// What box 1 holds in HELIX_MOCK_CFS_FORK=k2plus: a K2 Plus with named third-party
// spools, lane 2 loaded and the swap plan empty (lanes 3 and 4 match, 2 has no twin).
struct CfsMockLane {
    const char* color;
    const char* material;
    const char* brand;
    const char* name;
};
constexpr CfsMockLane kCfsK2PlusLanes[] = {{"#F2F2F2", "PLA", "Elegoo", "Rapid PLA+"},
                                           {"#C12E1F", "PLA", "Creality", "PLA"},
                                           {"#1A1A1A", "ASA", "Polymaker", "PolyLite ASA"},
                                           {"#1A1A1A", "ASA", "Elegoo", "ASA"}};

// HELIX_MOCK_CFS_RUNOUT lists the bays (0-based, comma-separated) the fork's swap
// plan names for the loaded lane, in its order; the first is where a runout goes.
nlohmann::json cfs_fork_runout_chain_json(const char* bays) {
    nlohmann::json chain = nlohmann::json::array();
    int bay = -1;
    for (const char* c = bays; c != nullptr; ++c) {
        if (*c >= '0' && *c <= '9') {
            bay = (bay < 0 ? 0 : bay * 10) + (*c - '0');
            continue;
        }
        if (bay >= 0) {
            chain.push_back(bay);
            bay = -1;
        }
        if (*c == '\0') {
            break;
        }
    }
    return chain;
}

// The community box.py's flat `box` frame (HELIX_MOCK_CFS_FORK=1): API revision 4
// with BOX_PRINT_MAP, one slots[] entry per bay of each listed box, and the
// external spool holder the firmware numbers past the last bay. Box 1 is always
// on the bus: "none" in HELIX_MOCK_CFS_BOXES is the stock frame's alone.
nlohmann::json cfs_fork_box_status_json(const char* boxes, bool k2plus) {
    static constexpr const char* kColors[] = {"#0E8E4F", "#F2F2F2", "#C12E1F", "#0A2989"};
    static constexpr const char* kMaterials[] = {"PLA", "PLA", "PETG", "ABS"};
    nlohmann::json slots = nlohmann::json::array();
    int highest = -1;
    std::string addresses = "1";
    for (const char* c = boxes; c && *c; ++c) {
        if (*c >= '2' && *c <= '4') {
            addresses += *c;
        }
    }
    for (const char a : addresses) {
        const int address = a - '0';
        for (int local = 0; local < 4; ++local) {
            const int index = (address - 1) * 4 + local;
            highest = std::max(highest, index);
            const bool lane_k2 = k2plus && address == 1;
            slots.push_back({{"index", index},
                             {"external", false},
                             {"present", address == 1},
                             {"loaded", lane_k2 && local == 1},
                             {"material", lane_k2        ? kCfsK2PlusLanes[local].material
                                          : address == 1 ? kMaterials[local]
                                                         : ""},
                             {"color", lane_k2        ? kCfsK2PlusLanes[local].color
                                       : address == 1 ? kColors[local]
                                                      : ""},
                             {"brand", lane_k2 ? kCfsK2PlusLanes[local].brand : "Creality"},
                             {"name", lane_k2 ? kCfsK2PlusLanes[local].name : ""}});
        }
    }
    slots.push_back({{"index", highest + 1},
                     {"external", true},
                     {"present", false},
                     {"loaded", false},
                     {"material", ""},
                     {"color", ""}});
    // Revision 2 and later list each enumerated box with its link state.
    // HELIX_MOCK_CFS_OFFLINE names the addresses that have stopped answering.
    const char* offline = std::getenv("HELIX_MOCK_CFS_OFFLINE");
    nlohmann::json box_reports = nlohmann::json::array();
    for (const char a : addresses) {
        const bool online = offline == nullptr || std::strchr(offline, a) == nullptr;
        box_reports.push_back({{"address", a - '0'},
                               {"online", online},
                               {"temp_c", online ? nlohmann::json(26) : nlohmann::json()},
                               {"humidity_pct", online ? nlohmann::json(31) : nlohmann::json()},
                               {"status", online ? "OK" : "NO_RESPONSE"},
                               {"state", online ? nlohmann::json("IDLE") : nlohmann::json()},
                               {"fault", nullptr}});
    }
    nlohmann::json box = {
        {"api_version", 1},
        {"api_revision", 4},
        {"data_ready", true},
        {"driver_ready", true},
        {"loaded_slot", k2plus ? 1 : -1},
        {"state", "IDLE"},
        {"status", "OK"},
        {"slots", slots},
        {"boxes", box_reports},
        {"operation", cfs_fork_operation_json(std::getenv("HELIX_MOCK_CFS_OPERATION"))}};
    if (k2plus) {
        box["runout_swap_enabled"] = true;
        box["runout"] = {
            {"chain", cfs_fork_runout_chain_json(std::getenv("HELIX_MOCK_CFS_RUNOUT"))},
            {"loaded_slot", 1}};
    }
    if (auto clog = cfs_fork_clog_detection_json(std::getenv("HELIX_MOCK_CFS_CLOG"))) {
        box["load_path"] = {{"clog_detection", *clog}};
    }
    return box;
}

} // namespace

nlohmann::json MoonrakerClientMock::Impl::cfs_box_status_json() const {
    if (const char* fork = std::getenv("HELIX_MOCK_CFS_FORK");
        fork && (std::string_view(fork) == "1" || std::string_view(fork) == "k2plus")) {
        return cfs_fork_box_status_json(std::getenv("HELIX_MOCK_CFS_BOXES"),
                                        std::string_view(fork) == "k2plus");
    }
    // Stock K1 `box` frame: T1 = unit 1, one array entry per bay. Bay A
    // carries a spool; the others report the "none"/-1 sentinels. Same shape
    // the unit-test fixtures feed parse_stock_box_status().
    auto box = nlohmann::json::parse(R"({
        "state": "connect", "filament": 0, "auto_refill": 0, "enable": 1,
        "same_material": 0,
        "map": {"T1A": "T1A", "T1B": "T1B", "T1C": "T1C", "T1D": "T1D"},
        "T1": {"state": "connect", "filament": "None",
               "vender": ["Creality", "none", "none", "none"],
               "remain_len": ["212", "-1", "-1", "-1"],
               "color_value": ["0E8E4F", "-1", "-1", "-1"],
               "material_type": ["000003", "-1", "-1", "-1"]}
    })");
    // HELIX_MOCK_CFS_BOXES lists the box addresses on the bus ("1,2,4"); box 1
    // is always present, every other listed box is empty. "none" is a K2 with
    // no CFS: the firmware still publishes `box`, every address reading "None"
    // and the box itself "disconnect".
    const char* boxes = std::getenv("HELIX_MOCK_CFS_BOXES");
    if (boxes && std::string_view(boxes) == "none") {
        box["state"] = "disconnect";
        box["map"] = nlohmann::json::object();
        for (const char* unit : {"T1", "T2", "T3", "T4"}) {
            box[unit] = {{"state", "None"},
                         {"filament", "None"},
                         {"version", "-1"},
                         {"vender", {"-1", "-1", "-1", "-1"}},
                         {"remain_len", {"-1", "-1", "-1", "-1"}},
                         {"color_value", {"-1", "-1", "-1", "-1"}},
                         {"material_type", {"-1", "-1", "-1", "-1"}}};
        }
        return box;
    }
    for (const char* c = boxes; c && *c; ++c) {
        if (*c < '2' || *c > '4') {
            continue;
        }
        const std::string unit = std::string("T") + *c;
        box[unit] = {{"state", "connect"},
                     {"filament", "None"},
                     {"vender", {"none", "none", "none", "none"}},
                     {"remain_len", {"-1", "-1", "-1", "-1"}},
                     {"color_value", {"-1", "-1", "-1", "-1"}},
                     {"material_type", {"-1", "-1", "-1", "-1"}}};
        for (char bay : {'A', 'B', 'C', 'D'}) {
            box["map"][unit + bay] = unit + bay;
        }
    }
    // The loaded bay: its unit's `filament` carries the bay letter, "None" elsewhere.
    if (const int loaded = cfs_loaded_slot_.load(); loaded >= 0) {
        // The box frame's wire key for a unit, not a display label.
        const std::string unit =
            "T" + std::to_string(loaded / 4 + 1); // DISPLAY_NUMBERING_OK: box frame wire key
        if (box.contains(unit)) {
            box[unit]["filament"] = std::string(1, static_cast<char>('A' + loaded % 4));
        }
    }
    return box;
}

void MoonrakerClientMock::Impl::simulate_cfs_find_cut_pos() {
    // The real sweep streams a position line every ~0.4s for ~60s and the
    // gcode/script RPC returns when the macro finishes, so the terminal lines
    // always precede the RPC ack. The mock reproduces that order by
    // dispatching the lines synchronously inside gcode_script (the same shape
    // the G0 out-of-range handler uses for its `!!` broadcast): a listener
    // registered before the send sees them, and the RPC's completion fires
    // after. The cut position scales off the persona envelope (a K1 Max
    // envelope reproduces the verified 304.0 reading).
    const double cut_y = helix::mock::descriptor(printer_type_).axis_max.y - 3.5;
    char buf[96];
    snprintf(buf, sizeof(buf), "Found cut position y: %.1f", cut_y);
    dispatch_gcode_response(buf);
    snprintf(buf, sizeof(buf), "MODIFY_BOX_CFG: success, cut_pos_y=%.1f,", cut_y);
    dispatch_gcode_response(buf);
    snprintf(buf, sizeof(buf), "SAVE_BOX_CFG ok: cut_pos_y=%.1f", cut_y);
    dispatch_gcode_response(buf);
}

// Gated only by is_mock_cfs() at the call site: CR_BOX_* is the K2 dialect's
// vocabulary, and a K1-dialect script never contains it, so no persona check is needed.
bool MoonrakerClientMock::Impl::apply_cfs_cr_box_script(const std::string& gcode) {
    bool touched = false;
    std::istringstream lines(gcode);
    for (std::string line; std::getline(lines, line);) {
        if (line.rfind("CR_BOX_EXTRUDE", 0) == 0) {
            // CR_BOX_EXTRUDE TNN=T<unit><bay>
            const size_t t = line.find("TNN=T");
            if (t == std::string::npos || t + 6 >= line.size()) {
                continue;
            }
            const int unit = line[t + 5] - '0';
            const int bay = line[t + 6] - 'A';
            if (unit < 1 || unit > 4 || bay < 0 || bay > 3) {
                continue;
            }
            cfs_loaded_slot_.store((unit - 1) * 4 + bay);
            touched = true;
        } else if (line.rfind("CR_BOX_RETRUDE", 0) == 0) {
            cfs_loaded_slot_.store(-1);
            touched = true;
        }
    }
    if (touched) {
        // The toolhead switch sees filament exactly while a bay is loaded.
        dispatch_status_update(
            {{"box", cfs_box_status_json()},
             {"filament_switch_sensor filament_sensor",
              {{"filament_detected", cfs_toolhead_filament_detected()}, {"enabled", true}}}});
    }
    return touched;
}

bool MoonrakerClientMock::Impl::apply_cfs_box_custom_command(const std::string& gcode) {
    const size_t c = gcode.find("CMD=");
    if (c == std::string::npos) {
        return false;
    }
    size_t start = c + 4;
    size_t end = gcode.find_first_of(" \t", start);
    const std::string cmd =
        gcode.substr(start, end == std::string::npos ? std::string::npos : end - start);

    // Geometry scales off the persona envelope the way the verified K1 Max
    // values scale off its 307.5: safe_pos_y = y_max - 16 (291.5 on a Max).
    // The Max parks at the captured box.cfg extrude_pos_x (184.5); smaller
    // K1s were never captured, so they scale the X envelope.
    const auto max = helix::mock::descriptor(printer_type_).axis_max;
    const double safe_y = max.y - 16.0;
    const double extrude_x = printer_type_ == PrinterType::CREALITY_K1_MAX ? 184.5 : max.x * 0.8;

    // Move to a parked position: homed, motors on, snapshot-dispatched as one
    // frame (same shape the G0 handler emits).
    auto park = [&](double x, double y) {
        {
            std::lock_guard<std::mutex> pos_lock(pos_mutex_);
            pos_x_.store(x);
            pos_y_.store(y);
        }
        motors_enabled_.store(true);
        {
            std::lock_guard<std::mutex> lock(homed_axes_mutex_);
            homed_axes_ = "xyz";
        }
        reset_idle_timeout();
        dispatch_status_update(
            {{"toolhead", {{"homed_axes", "xyz"}, {"position", {x, y, pos_z_.load(), 0.0}}}},
             {"motion_report",
              {{"live_position", {x, y, pos_z_.load() + gcode_offset_z_.load(), 0.0}}}}});
    };

    if (cmd == "XYZ_ZERO") {
        // Full home (incl. PRTouch Z) then park; the real firmware echoes the
        // park coordinates on the response stream.
        park(extrude_x, safe_y);
        char buf[64];
        snprintf(buf, sizeof(buf), "x_park = %.2f", extrude_x);
        dispatch_gcode_response(buf);
        snprintf(buf, sizeof(buf), "y_park = %.2f", safe_y);
        dispatch_gcode_response(buf);
        return true;
    }
    if (cmd == "COORDINATES_ADJUST_PREPARE") {
        park(extrude_x, safe_y);
        return true;
    }
    if (cmd == "COORDINATES_ADJUST_SAVE_POS") {
        // The firmware reads the LIVE toolhead position; mock reports the
        // same pair the save lines carry.
        double x, y, z;
        read_position_snapshot(x, y, z);
        char buf[112];
        snprintf(buf, sizeof(buf), "cmd_save_extrude_pos x=%.2f y=%.2f", x, y);
        dispatch_gcode_response(buf);
        snprintf(buf, sizeof(buf), "MODIFY_BOX_CFG: success, extrude_pos_x=%.1f,", x);
        dispatch_gcode_response(buf);
        snprintf(buf, sizeof(buf), "SAVE_BOX_CFG ok: extrude_pos_x=%.1f,extrude_pos_y=%.1f", x, y);
        dispatch_gcode_response(buf);
        return true;
    }
    if (cmd == "Y_SAFE") {
        park(pos_x_.load(), safe_y);
        return true;
    }
    spdlog::debug("[MoonrakerClientMock] BOX_CUSTOM_COMMAND {} not simulated", cmd);
    return false;
}
