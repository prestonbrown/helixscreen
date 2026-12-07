// SPDX-License-Identifier: GPL-3.0-or-later
#include "standalone_dryer_providers.h"

#include "ams_error.h"
#include "json_utils.h"
#include "printer_discovery.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>

#include "hv/json.hpp"

namespace helix::standalone_dryer {
namespace {

/// One row per dryer HelixScreen reads natively. The only place that names a dryer's
/// Klipper object or its commands.
struct Provider {
    const char* id;                             ///< dryer id, e.g. "ff_vds"
    const char* object;                         ///< Klipper status object it reads
    std::vector<std::string> fields;            ///< fields subscribed on that object
    bool (*detect)(const PrinterDiscovery& hw); ///< object in hw.printer_objects()
    DryerSpec (*spec)();                        ///< name, zones, base limits, keep-dry
    DryerReading (*read)(const nlohmann::json& object_delta);
    std::string (*start_gcode)(const std::string& zone_id, int temp_c, int minutes);
    std::string (*stop_gcode)(const std::string& zone_id);
    std::string (*keep_dry_gcode)(const std::string& zone_id, bool on); ///< nullptr: none
    std::vector<std::string> command_tokens; ///< first tokens of the commands above
};

bool has_object(const PrinterDiscovery& hw, const char* name) {
    const auto& objects = hw.printer_objects();
    return std::find(objects.begin(), objects.end(), name) != objects.end();
}

// ---------------------------------------------------------------------------
// ff_vds: the Flashforge VDS through the community ff-vds Klipper module
// ---------------------------------------------------------------------------

constexpr const char* kFfVdsSetupUrl = "github.com/DIEHARDave/ff-vds";

/// Delta frames carry only the fields that changed, but a zone's fault list is the
/// union of its own faults and the dryer-wide comm fault, so the last of each is kept.
/// Reset whenever the rows are re-read for a printer.
struct FfVdsState {
    bool comm_fault = false;
    std::vector<HeaterFault> zone_faults[2];
};
FfVdsState s_ff_vds;

bool ff_vds_detect(const PrinterDiscovery& hw) {
    return has_object(hw, "ff_vds");
}

DryerSpec ff_vds_spec() {
    DryerSpec spec;
    spec.id = "ff_vds";
    spec.name = lv_tr("Flashforge VDS");
    spec.limits.min_temp_c = 45.0f;
    spec.limits.max_temp_c = 85.0f;
    spec.limits.min_minutes = 60;
    spec.limits.max_minutes = 2880;
    spec.supports_keep_dry = true;
    spec.keep_dry_off_stops_cycle = true;
    spec.zones = {{"a", lv_tr("Chamber A")}, {"b", lv_tr("Chamber B")}};
    return spec;
}

void add_fault(std::vector<HeaterFault>& out, HeaterFault f) {
    if (std::find(out.begin(), out.end(), f) == out.end()) {
        out.push_back(f);
    }
}

HeaterFault ff_vds_fault_kind(const std::string& name) {
    if (name == "thermistor" || name == "humidity_sensor") {
        return HeaterFault::SensorFault;
    }
    if (name == "over_temperature") {
        return HeaterFault::Overtemp;
    }
    return HeaterFault::Other; // "fan" and anything the module adds later
}

std::vector<HeaterFault> ff_vds_zone_faults(const nlohmann::json& list) {
    std::vector<HeaterFault> out;
    if (!list.is_array()) {
        return out;
    }
    for (const auto& item : list) {
        if (item.is_string()) {
            add_fault(out, ff_vds_fault_kind(item.get<std::string>()));
        }
    }
    return out;
}

std::vector<HeaterFault> with_comm_fault(std::vector<HeaterFault> faults, bool comm_fault) {
    if (comm_fault) {
        add_fault(faults, HeaterFault::CommsLoss);
    }
    return faults;
}

/// A JSON number inside [lo, hi], else nullopt.
std::optional<float> number_in(const nlohmann::json* v, float lo, float hi) {
    if (v == nullptr || !v->is_number()) {
        return std::nullopt;
    }
    const float f = v->get<float>();
    if (!std::isfinite(f) || f < lo || f > hi) {
        return std::nullopt;
    }
    return f;
}

ZoneReading ff_vds_read_zone(const nlohmann::json& chamber, int index) {
    ZoneReading z;
    z.temperature_c = number_in(json_util::find_member(chamber, "temperature"), -50.0f, 300.0f);
    z.humidity_pct = number_in(json_util::find_member(chamber, "humidity"), 0.0f, 100.0f);
    const auto remaining = number_in(json_util::find_member(chamber, "remaining_minutes"), 0.0f,
                                     static_cast<float>(kHostMaxMinutes));
    if (const auto* state = json_util::find_member(chamber, "state"); state && state->is_string()) {
        const std::string& s = state->get_ref<const std::string&>();
        if (s == "drying") {
            z.active = true;
            z.phase = DryingPhase::Unknown;
            if (remaining) {
                z.remaining_min = static_cast<int>(*remaining);
            }
        } else if (s == "dehumidifying") {
            z.active = true;
            z.phase = DryingPhase::Unknown;
            z.remaining_min = -1; // keep-dry started it; the VDS gives no end
        } else if (s == "paused" || s == "idle") {
            z.active = false;
            z.remaining_min = -1; // a paused timer keeps counting and means nothing
        }
    }
    if (const auto* mode = json_util::find_member(chamber, "humidity_mode");
        mode && mode->is_boolean()) {
        z.keep_dry = mode->get<bool>();
    }
    if (const auto* faults = json_util::find_member(chamber, "faults"); faults) {
        s_ff_vds.zone_faults[index] = ff_vds_zone_faults(*faults);
    }
    return z;
}

std::optional<DryingPreset> ff_vds_preset(const nlohmann::json& config, const char* name,
                                          const char* temp_key, const char* minutes_key) {
    const auto temp = number_in(json_util::find_member(config, temp_key), 1.0f, kHostMaxTempC);
    const auto minutes = number_in(json_util::find_member(config, minutes_key), 1.0f,
                                   static_cast<float>(kHostMaxMinutes));
    if (!temp || !minutes) {
        return std::nullopt;
    }
    return DryingPreset(name, *temp, static_cast<int>(*minutes), 0);
}

DryerReading ff_vds_read(const nlohmann::json& obj) {
    DryerReading r;

    const auto* connected = json_util::find_member(obj, "connected");
    const auto* bootloader = json_util::find_member(obj, "bootloader");
    const bool connected_known = connected && connected->is_boolean();
    const bool bootloader_known = bootloader && bootloader->is_boolean();
    if (connected_known || bootloader_known) {
        const bool offline = (connected_known && !connected->get<bool>()) ||
                             (bootloader_known && bootloader->get<bool>());
        r.offline = offline;
        if (offline) {
            r.setup_hint =
                fmt::format(lv_tr("The dryer is not answering. Set up ff-vds: {}"), kFfVdsSetupUrl);
            if (const auto* err = json_util::find_member(obj, "error"); err && err->is_string()) {
                spdlog::info("[StandaloneDryer] ff_vds offline: {}", err->get<std::string>());
            }
        } else {
            r.setup_hint = std::string();
        }
    }

    const bool comm_fault_in_frame = [&] {
        const auto* cf = json_util::find_member(obj, "comm_fault");
        if (cf && cf->is_boolean()) {
            s_ff_vds.comm_fault = cf->get<bool>();
            return true;
        }
        return false;
    }();

    r.max_temp_c = number_in(json_util::find_member(obj, "max_temp"), 0.0f, kHostMaxTempC);
    if (const auto m = number_in(json_util::find_member(obj, "max_minutes"), 1.0f,
                                 static_cast<float>(kHostMaxMinutes))) {
        r.max_minutes = static_cast<int>(*m);
    }

    if (const auto* config = json_util::find_member(obj, "config"); config && config->is_object()) {
        std::vector<DryingPreset> presets;
        const struct {
            const char* name;
            const char* temp;
            const char* minutes;
        } rows[] = {{"PLA", "E", "F"}, {"PETG", "G", "H"}, {"ABS", "I", "J"}};
        for (const auto& row : rows) {
            if (auto p = ff_vds_preset(*config, row.name, row.temp, row.minutes)) {
                presets.push_back(std::move(*p));
            }
        }
        if (!presets.empty()) {
            r.presets = std::move(presets);
        }
    }

    static const char* const kChambers[] = {"chamber_a", "chamber_b"};
    static const char* const kZoneIds[] = {"a", "b"};
    for (int i = 0; i < 2; ++i) {
        const auto* chamber = json_util::find_member(obj, kChambers[i]);
        const bool is_object = chamber && chamber->is_object();
        if (!is_object && !comm_fault_in_frame) {
            continue; // null, absent or malformed: no zone reading
        }
        ZoneReading z = is_object ? ff_vds_read_zone(*chamber, i) : ZoneReading{};
        if (comm_fault_in_frame || (is_object && json_util::has_member(*chamber, "faults"))) {
            z.faults = with_comm_fault(s_ff_vds.zone_faults[i], s_ff_vds.comm_fault);
        }
        r.zones.emplace_back(kZoneIds[i], std::move(z));
    }
    return r;
}

/// The chamber letter the VDS commands take, or empty for an id this row does not own.
std::string ff_vds_chamber(const std::string& zone_id) {
    if (zone_id == "a") {
        return "A";
    }
    if (zone_id == "b") {
        return "B";
    }
    return {};
}

std::string ff_vds_start(const std::string& zone_id, int temp_c, int minutes) {
    const std::string c = ff_vds_chamber(zone_id);
    if (c.empty()) {
        return {};
    }
    return "VDS_DRY CHAMBER=" + c + " TEMP=" + std::to_string(temp_c) +
           " MINUTES=" + std::to_string(minutes);
}

std::string ff_vds_stop(const std::string& zone_id) {
    const std::string c = ff_vds_chamber(zone_id);
    return c.empty() ? std::string() : "VDS_STOP CHAMBER=" + c;
}

std::string ff_vds_keep_dry(const std::string& zone_id, bool on) {
    const std::string c = ff_vds_chamber(zone_id);
    return c.empty() ? std::string()
                     : "VDS_AUTO_DEHUMIDIFY CHAMBER=" + c + " ENABLE=" + (on ? "1" : "0");
}

const std::vector<Provider>& providers() {
    // Not the subscribed fields raw_status, last_update or probe: they change every poll.
    static const std::vector<Provider> kRows = {
        {"ff_vds",
         "ff_vds",
         {"connected", "error", "bootloader", "comm_fault", "max_temp", "max_minutes", "config",
          "chamber_a", "chamber_b"},
         ff_vds_detect,
         ff_vds_spec,
         ff_vds_read,
         ff_vds_start,
         ff_vds_stop,
         ff_vds_keep_dry,
         {"VDS_DRY", "VDS_STOP", "VDS_AUTO_DEHUMIDIFY"}},
    };
    return kRows;
}

const Provider* provider_by_id(const std::string& id) {
    for (const auto& p : providers()) {
        if (id == p.id) {
            return &p;
        }
    }
    return nullptr;
}

} // namespace

nlohmann::json required_status_objects(const PrinterDiscovery& hw) {
    nlohmann::json out = nlohmann::json::object();
    for (const auto& p : providers()) {
        if (p.detect(hw)) {
            out[p.object] = p.fields;
        }
    }
    return out;
}

bool handles_object(std::string_view klipper_object) {
    return std::any_of(providers().begin(), providers().end(),
                       [&](const Provider& p) { return klipper_object == p.object; });
}

std::vector<std::string> command_tokens() {
    std::vector<std::string> out;
    for (const auto& p : providers()) {
        out.insert(out.end(), p.command_tokens.begin(), p.command_tokens.end());
    }
    return out;
}

std::vector<DryerSpec> native_dryers(const PrinterDiscovery& hw) {
    s_ff_vds = FfVdsState{};
    std::vector<DryerSpec> out;
    for (const auto& p : providers()) {
        if (p.detect(hw)) {
            out.push_back(p.spec());
        }
    }
    return out;
}

DryerControl native_control(const std::string& dryer_id,
                            StandaloneDryerRegistry::GcodeSender send) {
    DryerControl control;
    const Provider* p = provider_by_id(dryer_id);
    if (p == nullptr) {
        return control;
    }
    // A zone this row does not own, or a send with nowhere to go, is an error and sends nothing.
    const auto emit = [send](const std::string& script) -> AmsError {
        if (script.empty() || !send) {
            return AmsErrorHelper::invalid_parameter("no command for this dryer zone");
        }
        send(script);
        return AmsErrorHelper::success();
    };
    control.start = [p, emit](const std::string& zone, float temp_c, int minutes) {
        return emit(p->start_gcode(zone, static_cast<int>(std::lround(temp_c)), minutes));
    };
    control.stop = [p, emit](const std::string& zone) { return emit(p->stop_gcode(zone)); };
    if (p->keep_dry_gcode != nullptr) {
        control.set_keep_dry = [p, emit](const std::string& zone, bool on) {
            return emit(p->keep_dry_gcode(zone, on));
        };
    }
    return control;
}

std::optional<DryerReading> read_status(const std::string& dryer_id, const nlohmann::json& status) {
    const Provider* p = provider_by_id(dryer_id);
    if (p == nullptr || !status.is_object()) {
        return std::nullopt;
    }
    const auto* obj = json_util::find_object(status, p->object);
    if (obj == nullptr) {
        return std::nullopt;
    }
    return p->read(*obj);
}

} // namespace helix::standalone_dryer
