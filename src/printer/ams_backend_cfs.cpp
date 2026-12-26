// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

#include "ams_backend_cfs.h"

#include "ams_bypass_policy.h"
#include "ams_device_sections.h"
#include "ams_fault_event.h"
#include "ams_state.h"
#include "ams_tool_map_sync.h"
#include "calibration_history_store.h"
#include "cfs_status_parse.h"
#include "core/error_reporting.h"
#include "core/observer_factory.h"
#include "core/subject.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "filament_catalog.h"
#include "filament_op_dispatch.h" // kExternalSpoolSlot — the shared bypass sentinel
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "firmware_error_envelope.h"
#include "gcode_response_lines.h"
#include "i_moonraker_api.h"
#include "json_utils.h"
#include "klipper_error_table.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "macro_param_cache.h"
#include "material_settings_manager.h"
#include "moonraker_error.h"
#include "notice.h"
#include "post_op_cooldown_manager.h"
#include "print_lifecycle_state.h" // PrintState, job_holds_machine
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h" // get_print_lifecycle_subject: the insert-probe gate
#include "system/telemetry_manager.h"
#include "temperature_rules.h"
#include "toolhead_homing.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "hv/json.hpp"

namespace helix::printer {

using json = nlohmann::json;

namespace {

using cfs::is_material_code_sentinel;
using cfs::is_vender_sentinel;
using cfs::kBaysPerBox;
using cfs::reserve_address_gaps;
using cfs::unmap_absent_bays;

/// The exclusive bound of every slot check: the attached unit count, or the 16 names T1A..T4D while
/// total_slots is still 0. That 0 means unknown, not "no bays": the print-start mapping restore can
/// run before the first box frame, and a refusal there loses the mapping for good (#1623).
int slot_index_ceiling(int total_slots) {
    return total_slots > 0 ? total_slots : 16;
}

/// The full material_type codes a frame reports, by catalog id, "brand|type" and type. Only these
/// are ever written back: a made-up code can poison the wrapper's material lookups. The first seen
/// for a key stands.
struct ObservedMaterialCodes {
    std::unordered_map<std::string, std::string> by_id;         // "00003" -> "000003"
    std::unordered_map<std::string, std::string> by_brand_type; // "Generic|PETG" -> "000003"
    std::unordered_map<std::string, std::string> by_type;       // "PETG" -> "000003"
};

ObservedMaterialCodes collect_observed_material_codes(const nlohmann::json& box_json,
                                                      const FilamentCatalog& catalog) {
    ObservedMaterialCodes out;
    for (int n = 1; n <= 4; ++n) {
        const std::string key = "T" + std::to_string(n);
        const json* unit_json = helix::json_util::find_object(box_json, key.c_str());
        if (!unit_json)
            continue;
        const json* material_types = helix::json_util::find_array(*unit_json, "material_type");
        if (!material_types)
            continue;
        helix::json_util::for_each_element(*material_types, [&](const json& code_val) {
            if (!code_val.is_string())
                return;
            const std::string code = helix::json_util::as_string(code_val);
            if (is_material_code_sentinel(code))
                return;
            const std::string id = CfsMaterialDb::strip_code(code);
            if (id.empty())
                return;
            out.by_id.emplace(id, code);
            if (const auto* f = catalog.resolve_code("cfs", id)) {
                out.by_brand_type.emplace(f->brand + "|" + f->type, code);
                out.by_type.emplace(f->type, code);
            }
        });
    }
    // A same_material group (["101001", "0FF0000", ["T1A"], "PLA"]) names the family of a code our
    // catalog does not know.
    if (const json* same_material = helix::json_util::find_array(box_json, "same_material")) {
        helix::json_util::for_each_element(*same_material, [&](const json& group) {
            if (!group.is_array() || group.size() < 4 || !group[0].is_string() ||
                !group[3].is_string())
                return;
            const std::string code = helix::json_util::as_string(group[0]);
            if (is_material_code_sentinel(code) || CfsMaterialDb::strip_code(code).empty())
                return;
            out.by_type.emplace(helix::json_util::as_string(group[3]), code);
        });
    }
    return out;
}

} // namespace

std::optional<std::pair<std::string, std::string>> CfsErrorDecoder::lookup_message_with_values(
    const std::string& key_code, const nlohmann::json& values, const std::string& fw_msg) {
    const KlipperErrorEntry* found = klipper_error_lookup(key_code);
    if (!found)
        return std::nullopt;
    const KlipperErrorEntry& entry = *found;
    // A preferring entry's table text asserts one cause for a code with
    // several; the firmware's msg says which one actually fired (#1387).
    std::string message = (entry.prefer_fw_msg && !fw_msg.empty()) ? fw_msg : entry.message;
    if (entry.format_values) {
        std::string locator = entry.format_values(values);
        if (!locator.empty()) {
            message += locator;
        }
    }
    return std::make_pair(std::move(message), std::string(entry.hint));
}

std::optional<AmsAlert> CfsErrorDecoder::decode(const std::string& key_code, int unit_index,
                                                int slot_index) {
    const KlipperErrorEntry* found = klipper_error_lookup(key_code);
    if (!found)
        return std::nullopt;

    const KlipperErrorEntry& entry = *found;
    AmsAlert alert;
    alert.message = entry.message;
    alert.hint = entry.hint;
    alert.level = entry.level;
    alert.severity = SlotError::Severity::ERROR;

    // Extract numeric code: "key845" -> "CFS-845"
    if (key_code.size() > 3) {
        alert.error_code = "CFS-" + key_code.substr(3);
    }

    if (entry.level == AmsAlertLevel::UNIT || entry.level == AmsAlertLevel::SLOT) {
        alert.unit_index = unit_index;
    }
    if (entry.level == AmsAlertLevel::SLOT) {
        alert.slot_index = slot_index;
    }

    return alert;
}

nlohmann::json AmsBackendCfs::required_status_objects(const helix::PrinterDiscovery& hw) {
    if (hw.mmu_type() == AmsType::CFS) {
        return helix::json_util::null_object({"box", "motor_control"});
    }
    return nlohmann::json::object();
}

AmsBackendCfs::AmsBackendCfs(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsEngineBackend(api, client) {
    system_info_.type = AmsType::CFS;
    system_info_.type_name = "CFS";
    // Converges on the first full box frame (converge_box_bypass_locked()).
    system_info_.supports_bypass = false;
    system_info_.tip_method = TipMethod::CUT;
    system_info_.supports_purge = true;

    // Read from Config, which alone is filled this early: the backend is built before
    // auto-detection runs, so a capability snapshot would route a saved K1 or Hi to the K2 dialect
    // (#968). The Creality Hi speaks the K1's plain BOX_* set. So does the "K2 SE", a K1-family
    // board whose name is_creality_k1() does not match: a printer entry for it must be routed here
    // too (#1278).
    macro_variant_ = (PrinterDetector::is_creality_k1() || PrinterDetector::is_creality_hi())
                         ? CfsMacroVariant::K1
                         : CfsMacroVariant::K2;
    model_macro_variant_ = macro_variant_;

    spdlog::info("[AMS CFS] Backend created — macro variant: {}",
                 macro_variant_ == CfsMacroVariant::K1 ? "K1 (BOX_*)" : "K2 (CR_BOX_*)");
}

bool AmsBackendCfs::owns_filament_sensor(const std::string& bare_name,
                                         const helix::PrinterDiscovery& discovery) {
    (void)discovery; // CFS owns a single fixed name; no discovery needed.
    return bare_name == "filament_sensor";
}

helix::ams::SkewSupport AmsBackendCfs::skew_support() const {
    // extended_zone_transform is the module that aims a service move where skew correction
    // will land it. api_revision 6 or higher says the box module is a build that goes with it.
    constexpr int kSkewAwareRevision = 6;
    if (!has_extended_zone_transform_ || box_api_revision_.load() < kSkewAwareRevision)
        return {};
    return {helix::ams::SkewSupport::Kind::CorrectsOwnMoves, "", ""};
}

void AmsBackendCfs::on_started() {
    spdlog::info("[AMS CFS] Backend started — querying initial box state");

    // A start is a new session: the merged stock and flat frames and whether
    // the auto-refill bit has been seen describe the last one.
    stock_box_state_ = nlohmann::json::object();
    flat_box_state_ = nlohmann::json::object();
    box_api_revision_ = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        endless_spool_enable_reported_ = false;
        drop_box_operation_locked();
        bus_reported_empty_ = false;
        tag_readings_.clear();
        // A Klipper restart keeps the last answer until the new one lands; a
        // start has none.
        unit_registration_ = client_ ? UnitRegistration::Unknown : UnitRegistration::None;
    }
    begin_unit_settle();

    open_lane_record_store("cfs");
    watch_print_lifecycle();

    // Query initial state explicitly since the subscription response may have
    // arrived before this backend registered its callback
    query_box_state();
}

void AmsBackendCfs::on_lane_records_read_locked() {
    // Stored fingerprints in the older four-field shape would all read as swaps.
    for (auto& entry : overrides_) {
        entry.second.fingerprint = normalize_legacy_flat_fingerprint(entry.second.fingerprint);
    }
    helix::ams::bind_fingerprint_persistence(rfid_tracker_, override_store_, overrides_);
}

void AmsBackendCfs::query_box_state() {
    nlohmann::json objects_to_query = helix::json_util::null_object(
        {"box", "motor_control", "filament_switch_sensor filament_sensor"});
    // Phase synthesis needs target rises to detect purge phase
    objects_to_query["extruder"] = helix::json_util::string_array({"target", "temperature"});

    const nlohmann::json params = helix::json_util::objects_params(std::move(objects_to_query));

    // client_ null in test constructions (CfsRemapHelper passes nullptr).
    if (client_) {
        client_->send_jsonrpc(
            "printer.objects.query", params,
            [this, token = lifetime_.token()](const nlohmann::json& response) {
                const json* status_obj = helix::json_util::find_path(response, "result", "status");
                if (status_obj && status_obj->is_object()) {
                    // Runs on the WebSocket thread; handle_status reads LVGL subjects, so it goes
                    // to main.
                    token.defer("AmsBackendCfs::initial_state", [this, status = *status_obj]() {
                        handle_status(status);
                        spdlog::info("[AMS CFS] Initial state loaded");
                    });
                } else {
                    spdlog::warn("[AMS CFS] Initial state query returned unexpected format");
                }
            },
            [](const MoonrakerError& err) {
                spdlog::warn("[AMS CFS] Failed to query initial state: {}", err.message);
            });
    }
}

// A flat box that states its API version. Such a box may also carry T{n}
// objects and `same_material`, mirroring its trays for slicers.
static bool is_versioned_flat(const nlohmann::json& box_json) {
    const auto* version = helix::json_util::find_member(box_json, "api_version");
    return version != nullptr && version->is_number_integer() &&
           helix::json_util::find_array(box_json, "slots") != nullptr;
}

CfsSchema AmsBackendCfs::detect_schema(const nlohmann::json& box_json) {
    if (!box_json.is_object()) {
        return CfsSchema::Stock;
    }
    if (is_versioned_flat(box_json)) {
        return CfsSchema::Flat;
    }
    // Otherwise a `T{n}` key is decisive for Stock.
    for (int n = 1; n <= 4; ++n) {
        if (helix::json_util::has_member(box_json, "T" + std::to_string(n))) {
            return CfsSchema::Stock;
        }
    }
    // An array, not merely present: a disconnected unit can put a scalar "-1" here.
    auto* it = helix::json_util::find_array(box_json, "slots");
    if (it != nullptr) {
        return CfsSchema::Flat;
    }
    return CfsSchema::Stock;
}

AmsSystemInfo
AmsBackendCfs::parse_box_status(const nlohmann::json& box_json,
                                const std::unordered_map<int, std::string>* own_labels) {
    return detect_schema(box_json) == CfsSchema::Flat ? parse_flat_box_status(box_json)
                                                      : cfs::parse_stock_box(box_json, own_labels);
}

// slots[] index of the `external: true` entry, -1 for none. It follows the configured box count, so
// it is read and never worked out.
static int find_external_slot_index(const nlohmann::json& box_json) {
    auto* it = helix::json_util::find_array(box_json, "slots");
    if (it == nullptr) {
        return -1;
    }
    for (const auto& slot_json : *it) {
        if (slot_json.is_object() && helix::json_util::safe_bool(slot_json, "external", false)) {
            int reported = helix::json_util::safe_int(slot_json, "index", -1);
            if (reported >= 0) {
                return reported;
            }
        }
    }
    return -1;
}

// temp_c and humidity_pct of the top level or, from revision 2, of a boxes[] entry. Null (an
// offline box) or absent is no reading.
static std::optional<EnvironmentData> flat_environment(const nlohmann::json& obj) {
    const float temp_c = helix::json_util::safe_float(obj, "temp_c", -1.0f);
    const float humidity = helix::json_util::safe_float(obj, "humidity_pct", -1.0f);
    if (temp_c < 0.0f && humidity < 0.0f) {
        return std::nullopt;
    }
    EnvironmentData env;
    env.temperature_c = temp_c >= 0.0f ? temp_c : 0.0f;
    env.humidity_pct = humidity >= 0.0f ? humidity : 0.0f;
    env.has_humidity = humidity >= 0.0f;
    return env;
}

// What one revision 2 boxes[] entry says about its box. An offline box has no
// reading, whatever its temp_c still holds.
struct FlatBoxReport {
    bool online = true;
    std::optional<EnvironmentData> environment;
};

// Revision 2's reports by box address - 1, our unit index; nullopt without boxes[].
static std::optional<std::map<int, FlatBoxReport>>
flat_box_reports(const nlohmann::json& box_json) {
    if (AmsBackendCfs::fork_api_revision(box_json) < 2) {
        return std::nullopt;
    }
    auto* it = helix::json_util::find_array(box_json, "boxes");
    if (it == nullptr) {
        return std::nullopt;
    }
    std::map<int, FlatBoxReport> reports;
    for (const auto& entry : *it) {
        if (!entry.is_object()) {
            continue;
        }
        const int address = helix::json_util::safe_int(entry, "address", 0);
        if (address < 1) {
            continue;
        }
        FlatBoxReport& report = reports[address - 1];
        report.online = helix::json_util::safe_bool(entry, "online", true);
        report.environment = report.online ? flat_environment(entry) : std::nullopt;
    }
    return reports;
}

// The firmware slot number of each listed bay, in payload order. It is (box address - 1) * 4 +
// local, which is also our global index, so a box missing from the chain leaves a gap. An entry
// without an index takes the count of bays before it.
static std::vector<int> flat_bay_indices(const nlohmann::json& box_json) {
    std::vector<int> indices;
    auto* it = helix::json_util::find_array(box_json, "slots");
    if (it == nullptr) {
        return indices;
    }
    for (const auto& slot_json : *it) {
        if (!slot_json.is_object() || helix::json_util::safe_bool(slot_json, "external", false)) {
            continue;
        }
        const int index =
            helix::json_util::safe_int(slot_json, "index", static_cast<int>(indices.size()));
        if (index >= 0) {
            indices.push_back(index);
        }
    }
    return indices;
}

static bool is_flat_bay(const std::vector<int>& bays, int index) {
    return index >= 0 && std::find(bays.begin(), bays.end(), index) != bays.end();
}

// A Fork bay no box reported. Sending it would name a slot box.py has not
// registered.
static AmsError firmware_slot_unknown(int bay) {
    return AmsError(AmsResult::INVALID_SLOT,
                    "Slot " + std::to_string(bay) + " not known to the box firmware",
                    lv_tr("Invalid tool/slot"),
                    lv_tr("It has not reported its slots yet. Try again in a moment."), bay);
}

int AmsBackendCfs::firmware_slot_locked(int bay) const {
    if (system_info_.slot_absent(bay)) {
        return -1;
    }
    return macro_variant_ != CfsMacroVariant::Fork || system_info_.slot_exists(bay) ? bay : -1;
}

// A lane color as every producer spells it (read_lane_color()), not CfsMaterialDb's "0RRGGBB" form,
// which is Creality's alone. Empty and malformed both give the default color.
static uint32_t parse_flat_slot_color(const std::string& raw) {
    const auto reading = helix::ams::read_lane_color(raw);
    return reading.kind == helix::ams::ColorReadingKind::Observed ? reading.rgb
                                                                  : kAmsDefaultSlotColor;
}

// Filament at the box gate, nullopt when the frame says nothing: the key is missing from a delta,
// or null before the sensor's first reading. False is a runout.
static std::optional<bool> flat_gate_filament_present(const nlohmann::json& box_json) {
    const auto it = helix::json_util::read_field<bool>(box_json, "filament_detected");
    if (!it) {
        return std::nullopt;
    }
    return *it;
}

// The module writes str(value), so a null text field arrives as Python's "None".
static std::string flat_text_field(const nlohmann::json& slot_json, const char* key) {
    std::string v = helix::json_util::safe_string(slot_json, key);
    return v == "None" ? std::string{} : v;
}

// One Flat slots[] entry's spool and presence, bay or external holder alike.
static void read_flat_slot(const nlohmann::json& slot_json, SlotInfo& slot) {
    // text fields: flat_text_field above owns the "None"-means-absent
    // rule this module's null-to-"None" stringification creates.
    slot.material = flat_text_field(slot_json, "material");
    slot.brand = flat_text_field(slot_json, "brand");
    slot.spool_name = flat_text_field(slot_json, "name");
    // Colors need no such guard: "None" is not six hex digits, so
    // parse_flat_slot_color already falls back to the default.
    slot.color_rgb = parse_flat_slot_color(helix::json_util::safe_string(slot_json, "color"));
    // Spoolman handles ship as null until the user links a spool.
    slot.spoolman_id = helix::json_util::safe_int(slot_json, "spoolman_id", 0);
    const bool present = helix::json_util::safe_bool(slot_json, "present", false);
    const bool loaded = helix::json_util::safe_bool(slot_json, "loaded", false);
    slot.status =
        loaded ? SlotStatus::LOADED : (present ? SlotStatus::AVAILABLE : SlotStatus::EMPTY);
}

// What a Flat payload's `external: true` entry reports about the external spool
// holder, or nullopt when it lists none.
static std::optional<SlotInfo> find_external_slot_reading(const nlohmann::json& box_json) {
    auto* it = helix::json_util::find_array(box_json, "slots");
    if (it == nullptr) {
        return std::nullopt;
    }
    for (const auto& slot_json : *it) {
        if (slot_json.is_object() && helix::json_util::safe_bool(slot_json, "external", false)) {
            SlotInfo reading;
            reading.slot_index = helix::ui::kExternalSpoolSlot;
            reading.global_index = helix::ui::kExternalSpoolSlot;
            read_flat_slot(slot_json, reading);
            return reading;
        }
    }
    return std::nullopt;
}

/// The fork's clog detector pauses once the extruder has fed extruder_threshold_mm with no refill
/// seen by the CFS encoder; headroom is what is left of that. It counts only from a baseline:
/// "inactive", "disabled" or no delta means it is not watching (an external spool, the tail after a
/// runout).
static EncoderClogInfo flat_clog_detection(const nlohmann::json& path) {
    EncoderClogInfo clog;
    const auto* det = helix::json_util::find_object(path, "clog_detection");
    if (det == nullptr) {
        return clog;
    }
    // Earlier module builds publish the detector without an `enabled` flag.
    clog.enabled = helix::json_util::safe_bool(*det, "enabled", true);
    clog.triggered = helix::json_util::safe_bool(*det, "triggered", false);
    const auto threshold = helix::json_util::read_field<double>(*det, "extruder_threshold_mm");
    const auto fed = helix::json_util::read_field<double>(*det, "extruder_delta_mm");
    clog.detection_length = threshold && *threshold > 0 ? static_cast<float>(*threshold) : 0.0f;
    // "disabled" is a detector switched off or standing down through a runout.
    const std::string state = helix::json_util::safe_string(*det, "state");
    clog.tracking = fed.has_value() && state != "inactive" && state != "disabled";
    if (clog.triggered) {
        // A trip spends the headroom, whether or not the detector still counts.
        clog.headroom = 0.0f;
    } else if (clog.tracking && clog.detection_length > 0) {
        clog.headroom = std::clamp(clog.detection_length - static_cast<float>(*fed), 0.0f,
                                   clog.detection_length);
    } else {
        clog.headroom = clog.detection_length;
    }
    clog.min_headroom = clog.headroom;
    return clog;
}

AmsSystemInfo AmsBackendCfs::parse_flat_box_status(const nlohmann::json& box_json) {
    AmsSystemInfo info;
    info.type = AmsType::CFS;
    info.type_name = "CFS";
    info.tip_method = TipMethod::CUT;
    info.supports_purge = true;

    // Decided in converge_box_bypass_locked(), which knows the dialect.
    info.supports_bypass = false;

    // The fork's endless-spool flag.
    info.endless_spool_enabled =
        helix::json_util::safe_bool(box_json, "runout_swap_enabled", false);

    // Not from `runout`: that is the swap plan, published whenever a lane is loaded
    // (parse_flat_runout_edges()). filament_loaded stays false, since only the toolhead switch sets
    // it.
    const std::optional<bool> gate_present = flat_gate_filament_present(box_json);
    info.filament_runout = gate_present.has_value() && !*gate_present;
    info.filament_loaded = false;

    // The fork states one target temperature per material name, so min and max are equal.
    std::unordered_map<std::string, int> material_temps;
    auto* materials_it = helix::json_util::find_object(box_json, "materials");
    if (materials_it != nullptr) {
        helix::json_util::for_each_member(
            *materials_it, [&](const std::string& name, const json& spec) {
                if (!spec.is_object()) {
                    return;
                }
                int t = helix::json_util::safe_int(spec, "target_temp", 0);
                if (t > 0) {
                    material_temps[name] = t;
                }
            });
    }

    // What every box shares: the payload states one driver, one environment
    // reading and one feed path for the whole chain.
    AmsUnit unit;
    unit.connected = helix::json_util::safe_bool(box_json, "driver_ready", true);
    unit.topology = PathTopology::HUB;
    unit.hub_tool_label = 0; // every box feeds the one extruder
    unit.slot_count = kBaysPerBox;

    unit.environment = flat_environment(box_json);

    // The shared feed path: an encoder, a buffer and a printhead sensor, none of which stock
    // reports.
    auto* path_it = helix::json_util::find_object(box_json, "load_path");
    if (path_it != nullptr) {
        const auto& path = *path_it;

        unit.has_encoder = helix::json_util::find_object(path, "encoder") != nullptr;
        info.encoder_info = flat_clog_detection(path);
        unit.has_toolhead_sensor =
            helix::json_util::find_object(path, "printhead_sensor") != nullptr;

        auto* buffer_it = helix::json_util::find_object(path, "buffer");
        if (buffer_it != nullptr) {
            BufferHealth buffer;
            // Only the enable flag is read: state_code and status_code have no documented meaning.
            buffer.fault_detection_enabled =
                helix::json_util::safe_bool(*buffer_it, "active", false);
            unit.buffer_health = buffer;
        }
    }

    // Each bay goes under the payload's own index, in the unit of its box address. One a present
    // box did not list reads EMPTY.
    std::map<int, AmsUnit> boxes;
    const auto bay_indices = flat_bay_indices(box_json);
    auto* slots_it = helix::json_util::find_array(box_json, "slots");
    if (slots_it != nullptr) {
        size_t bay_ordinal = 0;
        for (const auto& slot_json : *slots_it) {
            // A "-1" sentinel, say.
            if (!slot_json.is_object()) {
                continue;
            }
            // The external-spool holder is not a CFS bay. Counting it renders a
            // phantom extra slot on a 4-bay unit.
            if (helix::json_util::safe_bool(slot_json, "external", false)) {
                continue;
            }
            // flat_bay_indices() walked these same entries with the same skips.
            if (bay_ordinal >= bay_indices.size()) {
                break;
            }
            const int index = bay_indices[bay_ordinal++];
            const int address = index / kBaysPerBox;

            auto [box_it, created] = boxes.try_emplace(address, unit);
            AmsUnit& box = box_it->second;
            if (created) {
                box.unit_index = address;
                box.name = "T" + std::to_string(address + 1);
                box.display_name = "CFS Unit " + std::to_string(address + 1);
                box.first_slot_global_index = address * kBaysPerBox;
                for (int local = 0; local < kBaysPerBox; ++local) {
                    SlotInfo empty;
                    empty.slot_index = local;
                    empty.global_index = box.first_slot_global_index + local;
                    empty.status = SlotStatus::EMPTY;
                    box.slots.push_back(std::move(empty));
                }
            }

            SlotInfo& slot = box.slots[static_cast<size_t>(index % kBaysPerBox)];

            read_flat_slot(slot_json, slot);
            if (auto temp_it = material_temps.find(slot.material);
                temp_it != material_temps.end()) {
                slot.nozzle_temp_min = temp_it->second;
                slot.nozzle_temp_max = temp_it->second;
            }
        }
    }

    // From revision 2 each box states its own climate and whether it answers. Before that there is
    // one reading, from the box load_path.box_addr names (1-based, null when nothing is loaded), or
    // the first box without one. Only that box shows it.
    if (const auto per_box = flat_box_reports(box_json)) {
        for (auto& [address, box] : boxes) {
            auto report = per_box->find(address);
            if (report == per_box->end()) {
                box.environment.reset();
                continue;
            }
            box.environment = report->second.environment;
            box.connected = box.connected && report->second.online;
        }
    } else {
        int environment_address = boxes.empty() ? -1 : boxes.begin()->first;
        if (const auto* path_it = helix::json_util::find_object(box_json, "load_path")) {
            const int box_addr = helix::json_util::safe_int(*path_it, "box_addr", 0);
            if (boxes.count(box_addr - 1) != 0) {
                environment_address = box_addr - 1;
            }
        }
        for (auto& [address, box] : boxes) {
            if (address != environment_address) {
                box.environment.reset();
            }
        }
    }
    for (auto& [address, box] : boxes) {
        info.units.push_back(std::move(box));
    }
    reserve_address_gaps(info);

    // A firmware slot number, -1 for none. The external entry is the -2 bypass sentinel.
    int loaded_slot = helix::json_util::safe_int(box_json, "loaded_slot", -1);
    if (is_flat_bay(bay_indices, loaded_slot)) {
        info.current_slot = loaded_slot;
        info.current_tool = loaded_slot;
    } else if (loaded_slot >= 0 && loaded_slot == find_external_slot_index(box_json)) {
        info.current_slot = -2;
        info.current_tool = -2;
    }

    // The payload states no map, so every lane gets box.py's own default, T<n> = slot n.
    sync_tool_map_from_forward(info, /*identity_fallback=*/true);
    unmap_absent_bays(info);

    return info;
}

std::optional<std::vector<int>>
AmsBackendCfs::parse_flat_runout_edges(const nlohmann::json& box_json) {
    // box.py lists every other slot with the same material and color in `chain` and swaps to
    // chain[0]; the tail is no succession. null: nothing is loaded.
    auto* runout_it = helix::json_util::find_object(box_json, "runout");
    if (runout_it == nullptr) {
        return std::nullopt;
    }
    auto* chain_it = helix::json_util::find_array(*runout_it, "chain");
    if (chain_it == nullptr) {
        return std::nullopt;
    }
    const auto bays = flat_bay_indices(box_json);
    const int span = bays.empty() ? 0 : (*std::max_element(bays.begin(), bays.end()) + 1);
    std::vector<int> edges(static_cast<size_t>(span), -1);
    if (chain_it->empty()) {
        return edges;
    }
    const int source = helix::json_util::safe_int(*runout_it, "loaded_slot", -1);
    const int target = chain_it->front().is_number_integer() ? chain_it->front().get<int>() : -1;
    if (!is_flat_bay(bays, source) || !is_flat_bay(bays, target) || target == source) {
        return std::nullopt;
    }
    edges[static_cast<size_t>(source)] = target;
    return edges;
}

// The bay's spool fingerprint: the raw material_type and color_value, which the box fills from the
// tag and publishes no tag id beside. "" when neither was read. Our own edits write both fields too
// (check_hardware_event_clear()).
static std::string build_cfs_slot_uid(const nlohmann::json& unit_json, int local_index) {
    auto pick = [&](const char* field) -> std::string {
        const json* values = helix::json_util::find_array(unit_json, field);
        if (!values)
            return "";
        const auto& arr = *values;
        if (local_index < 0 || local_index >= static_cast<int>(arr.size()))
            return "";
        if (!arr[local_index].is_string())
            return "";
        auto s = arr[local_index].get<std::string>();
        // Unread, or a bay empty for two frames would make a baseline the next real tag differs
        // from.
        if (s == "-1" || s == "None" || s.empty())
            return "";
        return s;
    };

    std::string mat = pick("material_type");
    std::string color = pick("color_value");
    if (mat.empty() && color.empty())
        return "";
    return mat + "|" + color;
}

// Material and color only, the fields an insert is judged on: brand and product line do not make
// another spool.
static std::string compose_cfs_flat_uid(const std::string& material, bool has_color,
                                        uint32_t color_rgb) {
    if (material.empty() && !has_color)
        return "";
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%06X", color_rgb & 0xFFFFFFu);
    return material + "|" + (has_color ? hex : "");
}

std::string AmsBackendCfs::normalize_legacy_flat_fingerprint(const std::string& stored) {
    std::string head;
    size_t start = 0;
    for (int pipes = 0; pipes < 3; ++pipes) {
        const auto pipe = stored.find('|', start);
        if (pipe == std::string::npos) {
            return stored;
        }
        if (pipes == 0) {
            head = stored.substr(0, pipe);
        }
        start = pipe + 1;
    }
    if (stored.find('|', start) != std::string::npos) {
        return stored;
    }
    return head + "|" + stored.substr(start);
}

// The color half as RRGGBB, uppercase and without stock's leading 0, so both schemas compare. ""
// for none.
static std::string fingerprint_rgb(const std::string& fingerprint) {
    const auto pipe = fingerprint.find('|');
    if (pipe == std::string::npos) {
        return "";
    }
    std::string color = fingerprint.substr(pipe + 1);
    if (color.size() == 7 && color[0] == '0') {
        color.erase(0, 1);
    }
    for (auto& c : color) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return color;
}

bool AmsBackendCfs::tags_name_spoolman_spools() const {
    return schema_ != CfsSchema::Flat;
}

namespace {

/// The spool a stock box's tag record for one bay names. A flat-schema state
/// has no `T<n>` units and names none.
std::optional<int> stock_tag_spoolman_id(const nlohmann::json& box_state, int global_index) {
    const auto* unit =
        helix::json_util::find_object(box_state, "T" + std::to_string(global_index / 4 + 1));
    if (unit == nullptr) {
        return std::nullopt;
    }
    const auto* vender = helix::json_util::find_array(*unit, "vender");
    const auto bay = static_cast<std::size_t>(global_index % 4);
    if (vender == nullptr || bay >= vender->size() || !(*vender)[bay].is_string()) {
        return std::nullopt;
    }
    return cfs::tag_record_spoolman_id((*vender)[bay].get<std::string>());
}

} // namespace

std::optional<CfsSchema> AmsBackendCfs::fingerprint_schema(const std::string& fingerprint) {
    const auto pipe = fingerprint.find('|');
    if (pipe == std::string::npos || fingerprint.find('|', pipe + 1) != std::string::npos) {
        return std::nullopt;
    }
    const std::string material = fingerprint.substr(0, pipe);
    const std::string color = fingerprint.substr(pipe + 1);
    const auto is_digit = [](char c) { return c >= '0' && c <= '9'; };
    const auto is_upper_hex = [&is_digit](char c) { return is_digit(c) || (c >= 'A' && c <= 'F'); };
    // With no color, a stock material_type is a number where a flat material is a name.
    if (color.size() == 7) {
        return CfsSchema::Stock;
    }
    if (color.size() == 6 && std::all_of(color.begin(), color.end(), is_upper_hex)) {
        return CfsSchema::Flat;
    }
    if (color.empty() && !material.empty() &&
        std::all_of(material.begin(), material.end(), is_digit)) {
        return CfsSchema::Stock;
    }
    return std::nullopt;
}

// The flat counterpart. The Spoolman id is left out: it is a link, not a property of the spool.
static std::string build_cfs_flat_slot_uid(const nlohmann::json& slot_json) {
    const auto color =
        helix::ams::read_lane_color(helix::json_util::safe_string(slot_json, "color"));
    return compose_cfs_flat_uid(flat_text_field(slot_json, "material"),
                                color.kind == helix::ams::ColorReadingKind::Observed, color.rgb);
}

/// What one full `box` frame carries from the parse to the locked steps that
/// apply it.
struct AmsBackendCfs::BoxFrame {
    bool is_flat = false;
    /// This frame states the endless-spool enable bit: stock `auto_refill`, flat
    /// `runout_swap_enabled`. A field it omits is one it said nothing about.
    bool states_refill_enable = false;
    /// This frame states the runout latch: stock `filament_useup`, or a flat
    /// `filament_detected` holding a real reading.
    bool states_runout = false;
    /// This flat frame states `runout`; the plan names bays, so it is read
    /// against the merged state and the frame need not carry `slots`.
    bool states_runout_plan = false;
    std::optional<std::vector<int>> flat_runout_edges;
    /// The merged `state`: a delta omits it while unchanged.
    std::string bus_state;
    /// The fatal fault a flat box's merged boxes[] holds.
    std::optional<cfs::FatalBoxFault> box_fault;
    /// This frame's own `vender` entries, the insert edges' input.
    std::vector<cfs::BayVender> bay_venders;
    bool has_unit_data = false;
    bool print_holds_machine = false;
    /// unit number -> bay bitmask of the inserts to probe once mutex_ is
    /// released.
    std::map<int, int>* insert_probes = nullptr;
    /// parse_box_status of this frame.
    AmsSystemInfo new_info;
    /// The external-holder slot index of a flat payload, -1 otherwise.
    int external_index = -1;
    /// What a flat payload's external-holder entry reports, nullopt otherwise.
    std::optional<SlotInfo> external_reading;
    ObservedMaterialCodes observed_codes;
    /// Fingerprints of the bays this frame described; an empty one is no signal.
    std::unordered_map<int, std::string> observed_uids;
    /// Bays whose lane had an edit of ours in flight before this frame's
    /// readings were filed: a fingerprint change there is the edit's echo.
    std::unordered_set<int> edits_in_flight;
};

void AmsBackendCfs::handle_status(const nlohmann::json& params) {
    bool changed = false;
    // unit number -> bay bitmask, filled under mutex_ and dispatched after it.
    std::map<int, int> insert_probes;

    // Main thread, so the subject can be read here. With no API the lifecycle is unknown and holds
    // nothing.
    bool print_holds_machine = false;
    if (api_) {
        print_holds_machine =
            job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
    }

    // Everything below reads what the firmware said, not the derived LOADED stamp.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clear_seated_slot_stamp_locked();
    }

    if (const json* box = helix::json_util::find_object(params, "box")) {
        handle_box_frame(*box, print_holds_machine, insert_probes);
        // Partial updates (measuring_wheel, etc.) change no state but still
        // re-pump the downstream sync.
        changed = true;
    }

    // The firmware does not read a tag on insert, so an inserted spool stays "unknown" (#1077).
    // BOX_INFO_REFRESH does the whole sequence: a read alone, without its pre-load, reads nothing
    // (CREALITY_CFS_K2_INTERNALS.md). The new fingerprint then clears a stale record by itself.
    for (const auto& [unit, mask] : insert_probes) {
        spdlog::info("{} Bay insert on unit {} (NUM={}) — refreshing RFID", backend_log_tag(), unit,
                     mask);
        execute_gcode("BOX_INFO_REFRESH ADDR=" + std::to_string(unit) +
                      " NUM=" + std::to_string(mask));
    }

    if (const auto sensor = cfs::parse_filament_sensor(params)) {
        apply_filament_sensor(*sensor);
        changed = true;
    }

    if (const auto extruder = cfs::parse_extruder(params)) {
        // Extruder telemetry is high-frequency; only emit when action actually
        // moved, otherwise we'd thrash the UI on every temp tick.
        if (apply_extruder_telemetry(*extruder)) {
            changed = true;
        }
    }

    if (const auto motor = cfs::parse_motor_control(params)) {
        apply_motor_control(*motor);
        changed = true;
    }

    // The bay letter and the toolhead switch often come in separate frames, so what needs both is
    // settled after either.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        apply_seated_slot_stamp_locked();
        derive_stock_bypass_locked();
    }

    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendCfs::handle_box_frame(const nlohmann::json& reported, bool print_holds_machine,
                                     std::map<int, int>& insert_probes) {
    spdlog::trace("[AMS CFS] Received box data with {} keys", reported.size());

    // A versioned flat box mirrors its trays as T{n} objects. Only a stock box sends `map`,
    // `filament` or `auto_refill`, so a frame with one is a change of firmware.
    const bool mirrors_trays =
        (is_versioned_flat(reported) || is_versioned_flat(flat_box_state_)) &&
        !helix::json_util::has_member(reported, "map") &&
        !helix::json_util::has_member(reported, "filament") &&
        !helix::json_util::has_member(reported, "auto_refill");
    nlohmann::json own_fields;
    if (mirrors_trays) {
        own_fields = reported;
        for (int n = 1; n <= 4; ++n) {
            own_fields.erase("T" + std::to_string(n));
        }
    }
    const nlohmann::json& box = mirrors_trays ? own_fields : reported;

    // The module sends `operation` whole whenever it changes, null between
    // commands; a frame without the key leaves it as it was.
    if (const auto* operation = helix::json_util::find_member(box, "operation")) {
        apply_box_operation(*operation);
    }

    // 1 with no filament at the box gate (before a load, after a runout), 0 while it feeds.
    if (const auto filament_useup = helix::json_util::read_field<int>(box, "filament_useup")) {
        int useup = *filament_useup;
        if (useup != last_filament_useup_) {
            // The top-level fields, which are ints, not a unit's `filament` letter.
            spdlog::debug("[AMS CFS] filament_useup {} -> {} (box.filament={}, "
                          "auto_refill={}, enable={})",
                          last_filament_useup_, useup,
                          helix::json_util::safe_int(box, "filament", -1),
                          helix::json_util::safe_int(box, "auto_refill", -1),
                          helix::json_util::safe_int(box, "enable", -1));
            const int prev_useup = last_filament_useup_;
            last_filament_useup_ = useup;
            if (prev_useup == 0 && useup == 1) {
                box_fault_reported_ = true;
            }

            bool toolhead_has_filament = false;
            std::string slot_name;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                toolhead_has_filament = filament_sensor_seen_ && last_filament_detected_;
                slot_name = CfsMaterialDb::slot_to_tnn(system_info_.current_slot);
            }
            if (box_runout_needs_notice(prev_useup, useup, print_holds_machine,
                                        toolhead_has_filament)) {
                spdlog::info("[AMS CFS] box ran out of filament on {} mid-job; toolhead still fed",
                             slot_name.empty() ? "?" : slot_name);
                const std::string msg =
                    slot_name.empty()
                        ? std::string(lv_tr("The CFS ran out of filament. Printing continues on "
                                            "what is left in the tube."))
                        : fmt::format(fmt::runtime(lv_tr("The CFS ran out of filament in {}. "
                                                         "Printing continues on what is left "
                                                         "in the tube.")),
                                      slot_name);
                // handle_status runs on the main thread, where the UI subscriber shows the notice.
                publish_notice({NoticeSeverity::WARNING, msg, 10000});
            }
        }
    }

    const auto shape = cfs::classify_box_frame(box);
    const bool has_unit_data = shape.has_unit_data;
    // `slots` or a T{n} unit names the frame's schema; a frame with neither is a delta of the last
    // one. A box speaking stock again takes back the model's own dialect.
    if (has_unit_data && schema_ != CfsSchema::Stock) {
        schema_ = CfsSchema::Stock;
        if (macro_variant_ == CfsMacroVariant::Fork) {
            macro_variant_ = model_macro_variant_;
        }
        fork_select_slot_ = false;
        fork_print_map_ = false;
        fork_box_links_ = false;
        box_api_revision_ = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            drop_box_operation_locked();
        }
        spdlog::info("[AMS CFS] Stock box schema reported, flat state dropped");
    }
    const bool is_flat =
        detect_schema(box) == CfsSchema::Flat || (schema_ == CfsSchema::Flat && !has_unit_data);
    const bool is_full_update = shape.has_top_level || has_unit_data || is_flat;

    // The parse reads every frame merged. A stock frame may name only the unit fields that changed,
    // so it merges recursively. Klipper sends each changed flat field whole, so it replaces the old
    // one: merging would keep a deleted `materials` entry and drop an explicit null.
    if (is_flat) {
        if (!stock_box_state_.empty()) {
            stock_box_state_ = nlohmann::json::object();
        }
        if (!flat_box_state_.is_object()) {
            flat_box_state_ = nlohmann::json::object();
        }
        helix::json_util::for_each_member(box,
                                          [&](const std::string& key, const nlohmann::json& value) {
                                              flat_box_state_[key] = value;
                                          });
    } else {
        if (!flat_box_state_.empty()) {
            flat_box_state_ = nlohmann::json::object();
        }
        if (!stock_box_state_.is_object()) {
            stock_box_state_ = nlohmann::json::object();
        }
        stock_box_state_.merge_patch(box);
    }
    const nlohmann::json& state = is_flat ? flat_box_state_ : stock_box_state_;
    if (is_flat) {
        box_api_revision_ = fork_api_revision(state);
    }

    if (is_flat && schema_ != CfsSchema::Flat) {
        schema_ = CfsSchema::Flat;
        // Select the command dialect from the explicit API version, not by
        // assuming every `slots[]` payload implements the same commands.
        if (detect_fork_dialect(state)) {
            macro_variant_ = CfsMacroVariant::Fork;
            spdlog::info("[AMS CFS] Flat box schema + fork dialect detected "
                         "(community box.py, API v{}) — Fork control enabled",
                         helix::json_util::safe_int(state, "api_version", 0));
        } else {
            spdlog::warn("[AMS CFS] Flat box schema without a supported API version — "
                         "slot display active, control paths disabled (no verified "
                         "command dialect)");
        }
    }

    if (is_flat && macro_variant_ == CfsMacroVariant::Fork) {
        const bool select_slot = fork_has_print_mapping(state);
        if (fork_select_slot_.exchange(select_slot) != select_slot) {
            spdlog::info("[AMS CFS] Fork print mapping {} (API revision {}): manual loads "
                         "send {}",
                         select_slot ? "present" : "absent", fork_api_revision(state),
                         select_slot ? "BOX_SELECT_SLOT" : "T<n>");
        }
        fork_box_links_ = fork_api_revision(state) >= 2 &&
                          helix::json_util::find_array(state, "boxes") != nullptr;
        const bool print_map = fork_has_print_map(state);
        if (fork_print_map_.exchange(print_map) != print_map) {
            spdlog::info("[AMS CFS] Fork BOX_PRINT_MAP {} (API revision {}): tool remap {}",
                         print_map ? "present" : "absent", fork_api_revision(state),
                         print_map ? "sent before each print" : "unavailable");
        }
    }

    if (const auto* flag = helix::json_util::find_member(state, "unload_after_print_enabled")) {
        const int unload = helix::json_util::as_bool(*flag, true) ? 1 : 0;
        if (unload_after_print_.exchange(unload) != unload) {
            spdlog::info("[AMS CFS] Firmware unload after print: {}", unload ? "on" : "off");
        }
    }

    // Partial updates (measuring_wheel, etc.): skip — don't touch state.
    // A flat session has nothing to parse until the box has stated its slots.
    if (!is_full_update || (is_flat && detect_schema(state) != CfsSchema::Flat)) {
        return;
    }

    if (is_flat) {
        watch_flat_runout_episode(state);
    } else {
        flat_runout_open_ = false;
    }

    // A copy, since an edit writes it on the UI thread and the parse runs without the lock.
    std::unordered_map<int, std::string> own_labels;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        own_labels = pushed_material_codes_;
    }
    auto new_info = parse_box_status(state, &own_labels);

    BoxFrame frame;
    for (const auto& unit : new_info.units) {
        for (const auto& slot : unit.slots) {
            if (helix::ams::lane_sources(lane_id(slot.global_index)).pending.has_value()) {
                frame.edits_in_flight.insert(slot.global_index);
            }
        }
    }

    file_box_readings(new_info, state);

    frame.is_flat = is_flat;
    using helix::json_util::has_member;
    frame.states_refill_enable =
        has_member(box, "auto_refill") || (is_flat && has_member(box, "runout_swap_enabled"));
    frame.states_runout = has_member(box, "filament_useup") ||
                          (is_flat && flat_gate_filament_present(box).has_value());
    frame.states_runout_plan = is_flat && has_member(box, "runout");
    if (frame.states_runout_plan) {
        frame.flat_runout_edges = parse_flat_runout_edges(state);
    }
    frame.bus_state = helix::json_util::safe_string(state, "state", "");
    frame.box_fault = is_flat ? cfs::parse_fatal_box_fault(state) : std::nullopt;
    frame.bay_venders = cfs::parse_bay_venders(box);
    frame.has_unit_data = has_unit_data;
    frame.print_holds_machine = print_holds_machine;
    frame.insert_probes = &insert_probes;
    frame.new_info = std::move(new_info);

    // Payload reads happen before the lock; the values converge under it with
    // everything else below.
    frame.external_index = is_flat ? find_external_slot_index(state) : -1;
    frame.external_reading = is_flat ? find_external_slot_reading(state) : std::nullopt;

    // The box's own word on the mapping: a remap comes back as a one-key delta in about 0.7 s. It
    // confirms a restore, which the optimistic write cannot (#1270).
    if (helix::json_util::find_object(box, "map")) {
        ++firmware_map_generation_;
    }

    // Merged under mutex_ later.
    frame.observed_codes =
        collect_observed_material_codes(box, *FilamentCatalog::load_codes_cached("cfs"));

    // A bay this frame did not describe has none, which changes nothing.
    auto& observed_uids = frame.observed_uids;
    if (is_flat) {
        // The parse's own numbering, so a fingerprint cannot land on another bay than its spool.
        const auto bay_indices = flat_bay_indices(box);
        auto* slots_it = helix::json_util::find_array(box, "slots");
        if (slots_it != nullptr) {
            size_t bay_ordinal = 0;
            for (const auto& slot_json : *slots_it) {
                if (!slot_json.is_object() ||
                    helix::json_util::safe_bool(slot_json, "external", false)) {
                    continue;
                }
                if (bay_ordinal >= bay_indices.size()) {
                    break;
                }
                observed_uids[bay_indices[bay_ordinal++]] = build_cfs_flat_slot_uid(slot_json);
            }
        }
    } else {
        for (int n = 1; n <= 4; ++n) {
            std::string key = "T" + std::to_string(n);
            const json* unit_obj = helix::json_util::find_object(box, key.c_str());
            if (!unit_obj)
                continue;
            const auto& unit_json = *unit_obj;
            std::string state = helix::json_util::safe_string(unit_json, "state", "None");
            if (state == "None" || state == "-1")
                continue;
            for (int i = 0; i < 4; ++i) {
                int global_idx = (n - 1) * 4 + i;
                observed_uids[global_idx] = build_cfs_slot_uid(unit_json, i);
            }
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    apply_box_frame_locked(frame);
}

void AmsBackendCfs::file_box_readings(const AmsSystemInfo& new_info,
                                      const nlohmann::json& box_state) {
    // Filed from the parse, never from system_info_, whose slots already carry the lane's own
    // values: read back, a user's edit would pass for something the box remembers. A bay this frame
    // did not describe keeps its last reading.
    std::unordered_map<int, int> tag_spools;
    for (const auto& unit : new_info.units) {
        if (unit.absent) {
            continue;
        }
        for (const auto& slot : unit.slots) {
            if (const auto id = stock_tag_spoolman_id(box_state, slot.global_index)) {
                tag_spools[slot.global_index] = *id;
            }
        }
    }
    {
        // The tag readings below are under mutex_; ingest() takes only the
        // lane store's own lock.
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& unit : new_info.units) {
            // A box off the bus said nothing about its bays.
            if (unit.absent) {
                continue;
            }
            for (const auto& slot : unit.slots) {
                const helix::ams::LaneId lane = lane_id(slot.global_index);
                if (slot.material.empty()) {
                    bays_without_material_.insert(slot.global_index);
                } else {
                    bays_without_material_.erase(slot.global_index);
                }

                helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
                sensed.present = slot_status_reports_filament(slot.status);
                helix::ams::ingest(lane, sensed);

                // A stored declaration, never evidence of what is loaded. `name` is the product the
                // bay holds.
                helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
                const FirmwareYield yield = firmware_yields_to_record_locked(
                    !slot.material.empty(), slot.brand, helix::ams::lane_sources(lane).record);
                if (yield.keep_material)
                    cache.material = slot.material;
                if (yield.keep_brand)
                    cache.brand = slot.brand;
                if (!slot.spool_name.empty())
                    cache.product_name = slot.spool_name;
                if (helix::ams::is_declarable_color(slot.color_rgb))
                    cache.color_rgb = slot.color_rgb;
                if (slot.spoolman_id > 0)
                    cache.spoolman_id = slot.spoolman_id;
                helix::ams::ingest(lane, cache);
                // What the box holds may be an edit or a tag; it does not say which, so it is no
                // tag reading.
                if (schema_ == CfsSchema::Flat) {
                    continue;
                }
                // The temperatures are the catalog's for the material code.
                helix::ams::keep_tag_reading(
                    tag_readings_, slot.global_index, cache,
                    slot.nozzle_temp_min > 0 ? std::optional<int>(slot.nozzle_temp_min)
                                             : std::nullopt,
                    slot.nozzle_temp_max > 0 ? std::optional<int>(slot.nozzle_temp_max)
                                             : std::nullopt);
                if (const auto spool = tag_spools.find(slot.global_index);
                    spool != tag_spools.end()) {
                    tag_readings_[slot.global_index].spoolman_id = spool->second;
                }
            }
        }
    }
}

AmsBackendCfs::FirmwareYield AmsBackendCfs::firmware_yields_to_record_locked(
    bool box_has_material_code, std::string_view box_brand,
    const std::optional<helix::ams::Observation>& record) const {
    // A code the box carries for a label the record has replaced describes
    // nothing, brand included.
    const bool record_stands = record_material_stands_locked(record);
    const bool record_has_brand =
        record.has_value() && record->brand.has_value() && !record->brand->empty();
    // A generic code states no brand: an edit writes one for a brand the box has no code for. With
    // no code at all, the brand is a guess from `vender` and gives way to one the user set.
    const bool brand_is_vender_guess = !box_has_material_code && record_has_brand;
    FirmwareYield out;
    out.keep_material = box_has_material_code && !record_stands;
    out.keep_brand =
        !box_brand.empty() && box_brand != "Generic" && !record_stands && !brand_is_vender_guess;
    return out;
}

bool AmsBackendCfs::record_material_stands_locked(
    const std::optional<helix::ams::Observation>& record) const {
    if (schema_ == CfsSchema::Flat) {
        return false;
    }
    if (!record || !record->material || record->material->empty()) {
        return false;
    }
    return material_code_locked(*record->material, record->brand.value_or(std::string{}),
                                record->catalog_id.value_or(std::string{}),
                                MaterialCodeReach::ExactOnly)
        .empty();
}

void AmsBackendCfs::reconcile_firmware_for_record(int slot_index,
                                                  const helix::ams::Observation& record) {
    const helix::ams::LaneId lane = lane_id(slot_index);
    const auto existing = helix::ams::lane_sources(lane).firmware;
    if (!existing.has_value() ||
        (!existing->brand.has_value() && !existing->material.has_value())) {
        return;
    }
    const std::optional<std::string> seen_material = existing->material;
    const std::optional<std::string> seen_brand = existing->brand;

    bool drop_material = false;
    bool drop_brand = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (schema_ == CfsSchema::Flat) {
            return;
        }
        const bool box_has_material = bays_without_material_.count(slot_index) == 0;
        std::string_view effective_brand =
            seen_brand.has_value() ? std::string_view(*seen_brand) : std::string_view{};
        // An edit that wrote a generic code comes back with no brand.
        if (record.brand && !record.brand->empty() && record.material &&
            !record.material->empty()) {
            const std::string code = material_code_locked(*record.material, *record.brand,
                                                          record.catalog_id.value_or(std::string{}),
                                                          MaterialCodeReach::ExactOnly);
            if (!code.empty()) {
                const auto catalog = FilamentCatalog::load_codes_cached("cfs");
                const auto* f = catalog->resolve_code("cfs", CfsMaterialDb::strip_code(code));
                if (f != nullptr && f->brand == "Generic") {
                    effective_brand = "Generic";
                }
            }
        }
        const FirmwareYield yield =
            firmware_yields_to_record_locked(box_has_material, effective_brand, record);
        drop_material = !yield.keep_material;
        drop_brand = !yield.keep_brand;
    }

    if (!drop_material && !drop_brand) {
        return;
    }
    // Only while the field still holds the value judged: a frame may have filed a new tag since.
    helix::ams::retract_firmware_fields(
        lane, [drop_material, drop_brand, seen_material, seen_brand](helix::ams::Observation& fw) {
            if (drop_material && fw.material == seen_material) {
                fw.material.reset();
            }
            if (drop_brand && fw.brand == seen_brand) {
                fw.brand.reset();
            }
        });
}

void AmsBackendCfs::apply_box_frame_locked(BoxFrame& f) {
    // Insert-if-absent so a key's first-observed code stays stable.
    for (const auto& [k, v] : f.observed_codes.by_id)
        observed_material_id_codes_.emplace(k, v);
    for (const auto& [k, v] : f.observed_codes.by_brand_type)
        observed_material_codes_.emplace(k, v);
    for (const auto& [k, v] : f.observed_codes.by_type)
        observed_material_type_codes_.emplace(k, v);

    apply_box_units_locked(f);

    // Sent by the caller, without the lock.
    *f.insert_probes = collect_insert_probes_locked(f.bay_venders);

    converge_box_bypass_locked(f);
    // Every frame parses the merged box, so its clog detector is whole. A stock
    // box has none, which clears what a flat session left.
    system_info_.encoder_info = f.new_info.encoder_info;
    const bool runout_field_present = apply_box_runout_locked(f);
    gate_insert_probes_locked(f);
    apply_box_active_slot_locked(f);

    // After the active slot, which names the lane that ran out, and before the lanes, which drop
    // its link (#1390).
    if (runout_field_present) {
        update_runout_episode_locked();
    }

    converge_box_lanes_locked(f);
    apply_box_fault_locked(f);
}

void AmsBackendCfs::note_operation_pending() {
    std::lock_guard<std::mutex> lock(mutex_);
    acknowledged_box_fault_ = box_fault_;
    if (!phase_fault_stands_locked()) {
        clear_failure_locked();
    }
    report_box_locked();
}

void AmsBackendCfs::note_operation_abandoned() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!acknowledged_box_fault_) {
            return;
        }
        acknowledged_box_fault_.reset();
        report_box_locked();
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendCfs::apply_box_fault_locked(const BoxFrame& f) {
    if (!f.is_flat) {
        return;
    }
    const bool changed = box_fault_ != f.box_fault;
    box_fault_ = f.box_fault;
    if (box_fault_ != acknowledged_box_fault_) {
        acknowledged_box_fault_.reset();
    }
    if (changed) {
        spdlog::info("{} Box fault: {}", backend_log_tag(), box_fault_ ? box_fault_->text : "none");
        // A refused command took its words from the fault that stood then.
        if (!phase_fault_stands_locked() && !(box_fault_ && job_holds_machine(last_lifecycle_))) {
            job_.clear_failure();
        }
    }
    report_box_locked();
}

namespace {

AmsAction box_direction(cfs::BoxOperationKind kind) {
    return kind == cfs::BoxOperationKind::Unload ? AmsAction::UNLOADING : AmsAction::LOADING;
}

} // namespace

std::string AmsBackendCfs::box_line_locked() const {
    if (!user_stop_text_.empty() || !box_operation_) {
        return user_stop_text_;
    }
    if (!box_operation_->running) {
        return box_operation_->message;
    }
    const int active = box_operation_->active_index;
    const bool pulls =
        active >= 0 && box_operation_->steps[static_cast<size_t>(active)] == cfs::BoxStepName::Pull;
    return pulls ? TR_NOOP("Pull the filament out by hand") : "";
}

void AmsBackendCfs::report_box_locked() {
    system_info_.operation_detail = box_line_locked();
    if (box_operation_running_locked()) {
        report_action_locked(box_direction(box_operation_->kind));
        return;
    }
    if (job_.running()) {
        report_phase_locked();
        return;
    }
    // In a print the module pauses the job and states what it needs. A fault the user is
    // retrying past waits for that operation to end.
    if (box_fault_ && !acknowledged_box_fault_ && !job_holds_machine(last_lifecycle_)) {
        system_info_.operation_detail = box_fault_->text;
        report_action_locked(AmsAction::ERROR);
        return;
    }
    report_action_locked(AmsAction::IDLE);
}

void AmsBackendCfs::apply_box_units_locked(BoxFrame& f) {
    const bool is_flat = f.is_flat;
    AmsSystemInfo& new_info = f.new_info;

    // Whether or not a unit is up: the box sends the bit once, often before any unit has answered,
    // and again only when it changes. A frame without it says nothing.
    if (f.states_refill_enable) {
        system_info_.endless_spool_enabled = new_info.endless_spool_enabled;
        endless_spool_enable_reported_ = true;
    }

    // "None" is the box before discovery, which says nothing of the bus: the last reading stands.
    if (is_flat || f.bus_state == "connect") {
        bus_reported_empty_ = false;
    } else if (f.bus_state == "disconnect") {
        bus_reported_empty_ = true;
    }

    if (!new_info.units.empty()) {
        system_info_.units = std::move(new_info.units);
        system_info_.total_slots = new_info.total_slots;
        system_info_.tool_to_slot_map = std::move(new_info.tool_to_slot_map);
        // Only a frame that states the grouping replaces it, or a delta would turn OnWithoutBackup
        // back into On. A flat box never states one, so changing to it clears it. The flat swap
        // plan follows the same rule: absent keeps it, null clears it.
        if (is_flat) {
            system_info_.endless_spool_group_ids.clear();
            system_info_.endless_spool_groups_reported = false;
            if (f.states_runout_plan) {
                flat_backup_edges_ = std::move(f.flat_runout_edges);
            }
        } else {
            flat_backup_edges_.reset();
            if (new_info.endless_spool_groups_reported) {
                system_info_.endless_spool_group_ids = std::move(new_info.endless_spool_group_ids);
                system_info_.endless_spool_groups_reported = true;
            }
        }
    }

    converge_external_spool_only_locked();
}

bool AmsBackendCfs::converge_external_spool_only_locked() {
    // Stock firmware publishes `box` with no CFS attached too, as "disconnect" (#1904). One with a
    // CFS says the same until discovery reaches its unit, so while printer.cfg registers a unit the
    // frames decide nothing before kRegisteredUnitSettle (#1933). A unit once seen keeps its place
    // in the list.
    const bool bus_settled = unit_registration_ == UnitRegistration::None || unit_settle_expired_;
    const bool bus_empty = bus_reported_empty_ && system_info_.units.empty();
    const bool external_spool_only = bus_empty && bus_settled;
    if (bus_empty && !bus_settled && !empty_bus_wait_logged_) {
        empty_bus_wait_logged_ = true;
        spdlog::debug("[AMS CFS] Empty bus reported; waiting for {} unit",
                      unit_registration_ == UnitRegistration::Registered ? "the registered"
                                                                         : "printer.cfg on any");
    }
    if (system_info_.external_spool_only == external_spool_only) {
        return false;
    }
    spdlog::info("[AMS CFS] external_spool_only {} -> {} ({})", system_info_.external_spool_only,
                 external_spool_only,
                 external_spool_only ? "no CFS unit on the bus" : "a CFS unit is connected");
    system_info_.external_spool_only = external_spool_only;
    // The sentinel stood for "the only path is loaded"; with a unit up it
    // is the declaration's to claim, and nothing has declared it.
    if (!external_spool_only && !bypass_declared_ &&
        system_info_.current_slot == helix::ui::kExternalSpoolSlot) {
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
    }
    return true;
}

void AmsBackendCfs::converge_stock_supports_bypass_locked() {
    if (system_info_.supports_bypass != system_info_.external_spool_only) {
        return;
    }
    // With no unit there is nothing to bypass: the external spool is the
    // only path, so the toggle would have no other side.
    const bool stock_bypass = !system_info_.external_spool_only;
    spdlog::info("[AMS CFS] supports_bypass -> {} (stock: {})", stock_bypass,
                 stock_bypass ? "external holder + toolhead sensor rule"
                              : "external spool only, no unit");
    system_info_.supports_bypass = stock_bypass;
}

void AmsBackendCfs::refresh_external_spool_only() {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = converge_external_spool_only_locked();
        if (changed && schema_ != CfsSchema::Flat) {
            converge_stock_supports_bypass_locked();
            derive_stock_bypass_locked();
        }
    }
    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendCfs::begin_unit_settle() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        unit_settle_expired_ = false;
        empty_bus_wait_logged_ = false;
    }
    // The guard cancels the timer when the backend is destroyed.
    if (lv_is_initialized()) {
        unit_settle_timer_.reset(lv_timer_create(
            [](lv_timer_t* timer) {
                static_cast<AmsBackendCfs*>(lv_timer_get_user_data(timer))->finish_unit_settle();
            },
            static_cast<uint32_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(kRegisteredUnitSettle)
                    .count()),
            this));
        lv_timer_set_repeat_count(unit_settle_timer_.get(), 1);
    }
    if (!client_) {
        return;
    }
    // configfile has no sub-field selector in Moonraker: this is the whole
    // resolved config, once per settle window.
    const nlohmann::json params = helix::json_util::configfile_params({"settings"});
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [this, token = lifetime_.token()](const nlohmann::json& response) {
            // WS thread: parse only.
            const nlohmann::json* settings = nullptr;
            if (const auto* result = helix::json_util::find_member(response, "result")) {
                if (const auto* status = helix::json_util::find_member(*result, "status")) {
                    if (const auto* cfg = helix::json_util::find_member(*status, "configfile")) {
                        settings = helix::json_util::find_member(*cfg, "settings");
                    }
                }
            }
            const UnitRegistration registration = settings && cfs::has_registered_unit(*settings)
                                                      ? UnitRegistration::Registered
                                                      : UnitRegistration::None;
            const std::optional<ChuteWiperLine> wiper =
                settings ? cfs::parse_chute_wiper(*settings) : std::nullopt;
            const bool chute = settings && cfs::has_chute_extrude_pos(*settings);
            const std::optional<bool> cut =
                settings ? cfs::has_cut_position(*settings) : std::nullopt;
            token.defer("AmsBackendCfs::unit_registration",
                        [this, registration, wiper, chute, cut]() {
                            apply_chute_config(wiper, chute);
                            {
                                std::lock_guard<std::mutex> lock(mutex_);
                                configured_cut_position_ = cut;
                            }
                            apply_unit_registration(registration);
                        });
        },
        [this, token = lifetime_.token()](const MoonrakerError& err) {
            spdlog::warn("[AMS CFS] configfile query failed, no registered unit assumed: {}",
                         err.message);
            token.defer("AmsBackendCfs::unit_registration_failed",
                        [this]() { apply_unit_registration(UnitRegistration::None); });
        });
}

void AmsBackendCfs::apply_unit_registration(UnitRegistration registration) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        unit_registration_ = registration;
    }
    spdlog::info("[AMS CFS] printer.cfg {} a CFS unit",
                 registration == UnitRegistration::Registered ? "registers" : "registers no");
    refresh_external_spool_only();
}

void AmsBackendCfs::finish_unit_settle() {
    // Cancelling is safe from inside the timer's own callback.
    unit_settle_timer_.reset();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        unit_settle_expired_ = true;
    }
    refresh_external_spool_only();
}

void AmsBackendCfs::converge_box_bypass_locked(BoxFrame& f) {
    const bool is_flat = f.is_flat;
    const int external_index = f.external_index;
    const AmsSystemInfo& new_info = f.new_info;

    // A flat box has bypass only in the Fork dialect with an external entry to select. A stock box
    // has it once a unit is attached: every such machine pairs a holder with the toolhead switch.
    external_spool_reading_ = f.external_reading;
    if (is_flat) {
        external_slot_index_ = external_index;
        // Only stock keeps a declaration.
        bypass_declared_ = false;
        const bool fork_bypass =
            macro_variant_ == CfsMacroVariant::Fork && external_slot_index_ >= 0;
        if (system_info_.supports_bypass != fork_bypass) {
            spdlog::info("[AMS CFS] supports_bypass {} -> {} (flat, fork dialect={}, "
                         "external slot index={})",
                         system_info_.supports_bypass, fork_bypass,
                         macro_variant_ == CfsMacroVariant::Fork, external_slot_index_);
            system_info_.supports_bypass = fork_bypass;
        }
    } else {
        converge_stock_supports_bypass_locked();
    }

    // A bay named active means the CFS took the feed back. `enable` does not: on a K2 Plus it
    // returned to 1 by itself across a restart, with the external spool still feeding.
    if (bypass_declared_ && new_info.current_slot >= 0) {
        bypass_declared_ = false;
        persist_bypass_declared_locked(false);
        spdlog::info("[AMS CFS] Bypass declaration dropped — bay {} is loaded, the "
                     "CFS has the feed back",
                     new_info.current_slot);
    }
}

bool AmsBackendCfs::apply_box_runout_locked(BoxFrame& f) {
    const AmsSystemInfo& new_info = f.new_info;

    // filament_loaded is not set here: box.filament is a selection, and only the toolhead switch
    // says whether filament arrived.

    // A frame without a reading leaves the latch alone.
    if (f.states_runout) {
        system_info_.filament_runout = new_info.filament_runout;
    }
    return f.states_runout;
}

void AmsBackendCfs::gate_insert_probes_locked(BoxFrame& f) {
    auto& insert_probes = *f.insert_probes;
    const bool print_holds_machine = f.print_holds_machine;

    // A busy box answers a tag read with key843 and pins the bay's remain_len at 255 (#1387), so a
    // probe waits for the first idle frame and is then sent once. Busy is the runout latch or a
    // print holding the machine; the action says nothing of a pause.
    if (!insert_probes.empty() || !deferred_probes_.empty()) {
        if (system_info_.filament_runout || print_holds_machine) {
            if (!insert_probes.empty()) {
                for (const auto& [unit, mask] : insert_probes)
                    deferred_probes_[unit] |= mask;
                spdlog::debug("{} Box busy (runout={} print_holds={}) - deferring "
                              "RFID insert probe",
                              backend_log_tag(), system_info_.filament_runout, print_holds_machine);
                insert_probes.clear();
            }
        } else {
            // A bay emptied meanwhile has nothing left to probe.
            for (const auto& [unit, mask] : deferred_probes_) {
                int live_mask = 0;
                for (int bay = 0; bay < 4; ++bay) {
                    if ((mask & (1 << bay)) == 0) {
                        continue;
                    }
                    auto occupied = bay_occupied_.find((unit - 1) * 4 + bay);
                    if (occupied != bay_occupied_.end() && occupied->second) {
                        live_mask |= (1 << bay);
                    }
                }
                if (live_mask != 0) {
                    insert_probes[unit] |= live_mask;
                }
            }
            deferred_probes_.clear();
        }
    }
}

void AmsBackendCfs::apply_box_active_slot_locked(BoxFrame& f) {
    const bool is_flat = f.is_flat;
    const bool has_unit_data = f.has_unit_data;
    const AmsSystemInfo& new_info = f.new_info;

    // From a unit's own `filament` letter, so only a frame with units may clear it; box.filament is
    // a selection that goes stale. -2 is a flat box feeding its external slot.
    if (new_info.current_slot >= 0 || new_info.current_slot == -2) {
        system_info_.current_slot = new_info.current_slot;
        system_info_.current_tool = new_info.current_tool;
    } else if ((has_unit_data || is_flat) && !keeps_optimistic_slot_locked()) {
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
    }
}

void AmsBackendCfs::converge_box_lanes_locked(BoxFrame& f) {
    const auto& observed_uids = f.observed_uids;

    // The swap checks and the mirror read what the firmware said, so the lane goes over it last.
    for (auto& unit : system_info_.units) {
        // An absent box's bays keep every record they had until it
        // reports again; its placeholder EMPTY is not a removal.
        if (unit.absent) {
            continue;
        }
        for (size_t j = 0; j < unit.slots.size(); ++j) {
            auto& slot = unit.slots[j];
            int global_idx = unit.first_slot_global_index + static_cast<int>(j);

            auto uid_it = observed_uids.find(global_idx);
            const std::string& observed_uid =
                (uid_it != observed_uids.end()) ? uid_it->second : std::string{};

            // Both clear paths run BEFORE apply_resolved_lane so a
            // clear's field reset isn't masked by a stale declaration.
            bool cleared = check_hardware_event_clear(slot, global_idx, observed_uid,
                                                      f.edits_in_flight.count(global_idx) != 0);
            cleared |= clear_stale_override_on_removal_locked(slot, global_idx);
            // After them: an untagged insert is seen only here.
            cleared |= note_insert_edge_locked(slot, global_idx);

            // The box's color and material go to lane_data for OrcaSlicer, filling only what the
            // record leaves unset: an edit writes both, and a material without a code lives only in
            // the record. Not after a clear, whose DELETE this POST would race, and not before the
            // records are first read, when it would post a bare one over the stored one. A runout's
            // link goes first, so the mirror sees the stripped record.
            if (!cleared && lane_records_ready()) {
                strip_spoolman_link_on_runout_locked(slot, global_idx);
                helix::ams::mirror_firmware_to_lane_data(
                    override_store_.get(), overrides_, global_idx, slot.color_rgb, slot.material,
                    slot.status == SlotStatus::AVAILABLE, helix::ams::MirrorPolicy::FillUnsetOnly,
                    backend_log_tag());
            }
            overlay_lane_locked(global_idx, slot);
        }
    }
}

void AmsBackendCfs::apply_filament_sensor(const cfs::FilamentSensorDelta& sensor) {
    // null until the sensor's first reading, which is no reading, not "no filament".
    if (!sensor.filament_detected) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const bool detected = *sensor.filament_detected;
    system_info_.filament_loaded = detected;

    // The switch trips when the feed arrives, about 3 minutes before the purge ends, so it does not
    // end a load.

    if (detected != last_filament_detected_) {
        on_filament_transition_locked(detected);
    }
    last_filament_detected_ = detected;
    filament_sensor_seen_ = true;
}

bool AmsBackendCfs::apply_extruder_telemetry(const cfs::ExtruderTempDelta& extruder) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (extruder.target_c) {
        last_extruder_target_deci_ = helix::units::to_decidegrees(*extruder.target_c);
    }
    if (extruder.temperature_c) {
        last_extruder_temp_deci_ = helix::units::to_decidegrees(*extruder.temperature_c);
    }
    const AmsAction before = system_info_.action;
    on_extruder_temp_change_locked(last_extruder_temp_deci_, last_extruder_target_deci_);
    return system_info_.action != before;
}

void AmsBackendCfs::apply_motor_control(const cfs::MotorControlDelta& motor) {
    if (motor.motor_ready) {
        std::lock_guard<std::mutex> lock(mutex_);
        motor_ready_ = *motor.motor_ready;
    }
}

void AmsBackendCfs::clear_seated_slot_stamp_locked() {
    // Caller holds mutex_.
    if (seated_stamp_slot_ < 0) {
        return;
    }

    SlotInfo* slot = system_info_.get_slot_global(seated_stamp_slot_);
    // A rebuilt slot vector has already written firmware truth here, so the
    // saved status is stale — only restore over a stamp we can still see.
    if (slot != nullptr && slot->status == SlotStatus::LOADED) {
        slot->status = seated_stamp_prev_;
    }

    seated_stamp_slot_ = -1;
    seated_stamp_prev_ = SlotStatus::UNKNOWN;
}

void AmsBackendCfs::apply_seated_slot_stamp_locked() {
    // Caller holds mutex_.
    clear_seated_slot_stamp_locked();

    // The box names a bay it has only selected or, on a K1, staged in the cassette (#968), so the
    // seat needs the toolhead switch too.
    if (!system_info_.filament_loaded || system_info_.current_slot < 0) {
        return;
    }

    SlotInfo* slot = system_info_.get_slot_global(system_info_.current_slot);
    if (slot == nullptr) {
        return;
    }

    seated_stamp_slot_ = system_info_.current_slot;
    seated_stamp_prev_ = slot->status;
    slot->status = SlotStatus::LOADED;
}

double AmsBackendCfs::printable_y_shrink_mm() const {
    return cfs_k1_upgrade_y_shrink_mm(PrinterDetector::is_creality_k1());
}

AmsSystemInfo AmsBackendCfs::system_info_locked() const {
    AmsSystemInfo info = system_info_;
    info.operation_steps_revision = box_operation_revision_;
    return info;
}

int AmsBackendCfs::slot_index_bound_locked() const {
    return slot_index_ceiling(system_info_.total_slots);
}

int AmsBackendCfs::bypass_lane_index_locked() const {
    constexpr int kStockExternalLane = 16;
    return macro_variant_ == CfsMacroVariant::Fork ? external_slot_index_ : kStockExternalLane;
}

SlotInfo* AmsBackendCfs::cached_slot_locked(int slot_index) {
    return system_info_.get_slot_global(slot_index);
}

PathSegment AmsBackendCfs::get_filament_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.filament_loaded ? PathSegment::NOZZLE : PathSegment::NONE;
}

PathSegment AmsBackendCfs::get_slot_filament_segment(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto* slot = system_info_.get_slot_global(slot_index);
    if (!slot) {
        return PathSegment::NONE;
    }

    bool is_active = (system_info_.current_slot == slot_index);

    switch (slot->status) {
    case SlotStatus::AVAILABLE:
    case SlotStatus::FROM_BUFFER:
        if (is_active && system_info_.filament_loaded) {
            return PathSegment::NOZZLE;
        }
        if (is_active && system_info_.action == AmsAction::LOADING) {
            return PathSegment::HUB;
        }
        return PathSegment::HUB;
    case SlotStatus::LOADED:
        // A switch that reads empty says the strand is not there yet; one that never reported
        // leaves the box's word.
        return filament_sensor_seen_ && !last_filament_detected_ ? PathSegment::OUTPUT
                                                                 : PathSegment::NOZZLE;
    default:
        return PathSegment::NONE;
    }
}

PathSegment AmsBackendCfs::infer_error_segment() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& alert : system_info_.alerts) {
        if (alert.level == AmsAlertLevel::SLOT) {
            return PathSegment::LANE;
        }
        if (alert.level == AmsAlertLevel::SYSTEM || alert.level == AmsAlertLevel::UNIT) {
            return PathSegment::HUB;
        }
    }
    return PathSegment::NONE;
}

bool AmsBackendCfs::flat_schema_verified() const {
    // A flat box of unknown make may define none of our commands.
    return schema_ != CfsSchema::Flat || macro_variant_ == CfsMacroVariant::Fork;
}

AmsError AmsBackendCfs::reject_if_flat_schema(const char* operation) const {
    if (flat_schema_verified()) {
        return AmsErrorHelper::success();
    }
    spdlog::warn("[AMS CFS] {} refused — unrecognized flat box module, no verified dialect",
                 operation);
    return AmsErrorHelper::not_supported(std::string(operation) + " on this firmware's CFS module");
}

AmsError AmsBackendCfs::plan_job_locked(const JobRequest& want, JobPlan& plan) const {
    // A refusal comes as a `!!` line, which on stock firmware is coded: GcodeErrorRouter decodes
    // it with its unit and slot.
    plan.refusal_report = RefusalReport::Console;
    switch (want.kind) {
    case JobKind::Load:
        return plan_load_locked(want.target, plan);
    case JobKind::Unload: {
        if (AmsError refused = reject_if_flat_schema("Unload"); !refused.success()) {
            return refused;
        }
        if (AmsError refused = refuse_uncalibrated_cut_locked(); !refused.success()) {
            return refused;
        }
        // A bay's retract is keyed on its TNN and does nothing with the box stood down, so the
        // external spool has a script of its own. box.py picks that branch itself.
        const auto& macros = helix::MacroParamCache::instance();
        const bool bypass =
            want.target == helix::ui::kExternalSpoolSlot && macro_variant_ != CfsMacroVariant::Fork;
        plan.gcode = bypass ? bypass_unload_gcode(macro_variant_, macros.has_macro("quit_material"))
                            : unload_gcode(macro_variant_);
        plan_filament_move(AmsAction::UNLOADING, plan);
        return AmsErrorHelper::success();
    }
    case JobKind::ChangeTool:
        return plan_tool_change_locked(want.target, plan);
    case JobKind::Recover:
        plan.gcode = recover_gcode(macro_variant_);
        // RESUME, queued behind a running script, would restart the print unattended.
        plan.needs_idle = macro_variant_ != CfsMacroVariant::K2;
        return AmsErrorHelper::success();
    case JobKind::Reset:
        plan.gcode = reset_gcode(macro_variant_);
        plan.needs_idle = true;
        return plan.gcode.empty() ? not_offered(want) : AmsErrorHelper::success();
    case JobKind::Cancel:
        plan.gcode = "CANCEL_PRINT";
        plan.needs_idle = true;
        return AmsErrorHelper::success();
    case JobKind::BypassOn:
        return plan_bypass_on_locked(plan);
    case JobKind::BypassOff:
        return plan_bypass_off_locked(plan);
    case JobKind::Select: // the CFS loads directly
    case JobKind::LoadMeasured:
    case JobKind::LoadBatch:
    case JobKind::UnloadBatch:
    case JobKind::Park:
        break;
    }
    return not_offered(want);
}

void AmsBackendCfs::plan_filament_move(AmsAction action, JobPlan& plan) const {
    plan.action = action;
    plan.firmware_phases = true;
    plan.nozzle_done = true;
    plan.heats_nozzle = true;
    if (macro_variant_ == CfsMacroVariant::Fork) {
        // box.py homes by itself, and its commands have no envelope. The fault its module latches
        // says more than its console line.
        plan.refusal_report = RefusalReport::Job;
        return;
    }
    plan.home_first = true;
    // Restoring a state no SAVE made is an error, so each goes out by itself.
    plan.unwind = {"BOX_RESTORE_FAN", "RESTORE_GCODE_STATE NAME=helix_cfs_load"};
}

AmsError AmsBackendCfs::plan_load_locked(int slot_index, JobPlan& plan) const {
    if (AmsError refused = reject_if_flat_schema("Load"); !refused.success()) {
        return refused;
    }
    // With filament in the toolhead a load is a swap, which cuts first.
    if (AmsError refused = refuse_uncalibrated_cut_locked(); !refused.success()) {
        return refused;
    }
    plan_filament_move(AmsAction::LOADING, plan);
    if (slot_index == helix::ui::kExternalSpoolSlot) {
        plan.gcode = bypass_load_gcode(
            macro_variant_, helix::MacroParamCache::instance().has_macro("load_material"));
        return AmsErrorHelper::success();
    }
    const int firmware_slot = firmware_slot_locked(slot_index);
    plan.gcode = load_gcode(firmware_slot, macro_variant_, fork_select_slot_);
    if (plan.gcode.empty()) {
        return firmware_slot < 0 ? firmware_slot_unknown(slot_index)
                                 : AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                                slot_index_bound_locked() - 1);
    }
    // A declared bypass stood the box down, and no bay feeds until it is armed again. In the
    // same script, so it cannot land after the feed it enables.
    if (bypass_declared_ && schema_ != CfsSchema::Flat) {
        plan.gcode = "BOX_ENABLE_CFS_PRINT ENABLE=1\n" + plan.gcode;
    }
    return AmsErrorHelper::success();
}

std::string AmsBackendCfs::uncalibrated_cutter_reason_locked() const {
    // box_change.py's _cutter_ready(): without cut_pos_x the unload and the swap skip the cut
    // and pull on filament still held at the nozzle. An empty toolhead has nothing to cut.
    if (macro_variant_ != CfsMacroVariant::Fork || configured_cut_position_ != false ||
        !system_info_.filament_loaded || cut_position_saved_.load(std::memory_order_relaxed)) {
        return {};
    }
    // The module takes the new position at once; configfile shows it only
    // after Klipper's next restart.
    if (helix::calibration::CalibrationHistory::instance().recorded_this_session("cutter")) {
        return {};
    }
    // CALIBRATE_CUT_POS refuses while filament is loaded, so it comes out by hand. A calibration
    // from before this app started shows only after a Klipper restart.
    return lv_tr("The cutter is not calibrated. Pull the filament out of the toolhead by hand, "
                 "then run Calibration > Cutter position. Just calibrated it? Restart Klipper "
                 "to load the position.");
}

AmsError AmsBackendCfs::refuse_uncalibrated_cut_locked() const {
    std::string reason = uncalibrated_cutter_reason_locked();
    if (reason.empty()) {
        return AmsErrorHelper::success();
    }
    return AmsError(AmsResult::WRONG_STATE, "Cutter position not calibrated", std::move(reason),
                    "");
}

HeadFilamentOps AmsBackendCfs::head_filament_ops(int head) const {
    HeadFilamentOps ops = AmsBackend::head_filament_ops(head);
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::string reason = uncalibrated_cutter_reason_locked(); !reason.empty()) {
        ops.load = FilamentOpSupport::Unavailable;
        ops.unload = FilamentOpSupport::Unavailable;
        ops.load_reason = reason;
        ops.unload_reason = std::move(reason);
    }
    return ops;
}

AmsError AmsBackendCfs::plan_tool_change_locked(int tool, JobPlan& plan) const {
    if (AmsError refused = reject_if_flat_schema("Tool change"); !refused.success()) {
        return refused;
    }
    const int firmware_slot = firmware_slot_locked(tool);
    const bool swaps = needs_unload_before_load(system_info_, tool);
    if (AmsError refused = swaps ? refuse_uncalibrated_cut_locked() : AmsErrorHelper::success();
        !refused.success()) {
        return refused;
    }
    // `tool` is a key of the firmware's T0-T15 table, which can sit high while fewer units are
    // attached, so what the builders can encode is its only bound.
    plan.gcode = swaps ? swap_gcode(firmware_slot, macro_variant_, fork_select_slot_)
                       : load_gcode(firmware_slot, macro_variant_, fork_select_slot_);
    if (plan.gcode.empty()) {
        constexpr int kLastEncodableSlot = 15;
        return firmware_slot < 0
                   ? firmware_slot_unknown(tool)
                   : AmsErrorHelper::invalid_slot(lane_noun(), tool, kLastEncodableSlot);
    }
    plan_filament_move(AmsAction::LOADING, plan);
    return AmsErrorHelper::success();
}

void AmsBackendCfs::on_job_started_locked(const JobRequest& want, const JobPlan& plan) {
    phase_tracker_ = PhaseTracker{};
    phase_tracker_.intent = plan.action;
    phase_tracker_.started_with_filament = system_info_.filament_loaded;
    phase_tracker_.bypass_unload = want.kind == JobKind::Unload &&
                                   want.target == helix::ui::kExternalSpoolSlot &&
                                   macro_variant_ != CfsMacroVariant::Fork;
    phase_fault_ = PhaseVerdict::Ok;
    box_user_step_.reset();
    user_stop_text_.clear();
    acknowledged_box_fault_.reset();
    box_stop_predates_dispatch_ = box_operation_ && !box_operation_->running;
    if (want.kind == JobKind::Load || want.kind == JobKind::ChangeTool) {
        system_info_.current_slot = want.target;
        apply_seated_slot_stamp_locked();
    }
    // The load's script arms the box again.
    if (want.kind == JobKind::Load && want.target >= 0 && schema_ != CfsSchema::Flat) {
        declare_bypass_locked(false);
    }
    system_info_.operation_detail = box_line_locked();
    report_phase_locked();
}

JobVerdict AmsBackendCfs::judge_job_locked(const JobPlan& plan, JobOutcome outcome) {
    if (plan.action == AmsAction::IDLE) {
        return {};
    }
    const PhaseTracker phase = std::exchange(phase_tracker_, PhaseTracker{});
    switch (outcome) {
    case JobOutcome::NotSent:
        // Where this app homes first, the homing's own error is on screen.
        return plan.home_first ? JobVerdict{JobVerdict::Kind::Stopped, {}} : JobVerdict{};
    case JobOutcome::Lost:
        return {};
    case JobOutcome::Refused:
        // The module words a fault it latched better than Klipper words the refusal.
        return box_fault_ ? JobVerdict{JobVerdict::Kind::Failed, box_fault_->text} : JobVerdict{};
    case JobOutcome::Ran:
    case JobOutcome::Unanswered:
        break;
    }
    if (box_operation_ && !box_operation_->running && !box_stop_predates_dispatch_) {
        // The module stopped the command and said why, which outranks the toolhead switch.
        return {JobVerdict::Kind::Stopped, {}};
    }
    if (box_user_step_) {
        note_user_stop_locked();
        return {JobVerdict::Kind::Stopped, {}};
    }
    // The BOX_* commands queue a failure instead of raising it, so the script runs through while
    // nothing moved. The toolhead switch is the one witness the box cannot fake.
    const PhaseVerdict verdict = verify_phase_outcome(phase.intent, filament_sensor_seen_,
                                                      last_filament_detected_, phase.bypass_unload);
    // filament_useup can be stale (set by a runout, cleared only by a successful extrude), so it
    // only words the fault.
    phase_fault_spool_used_up_ = system_info_.filament_runout;
    phase_fault_text_ = phase_verdict_message(verdict, phase_fault_spool_used_up_);
    if (phase_fault_text_.empty()) {
        return {};
    }
    phase_fault_ = verdict;
    return {JobVerdict::Kind::Failed, phase_fault_text_};
}

void AmsBackendCfs::on_job_ended_locked(JobKind kind, const JobPlan& plan, JobOutcome outcome) {
    if (plan.action != AmsAction::IDLE) {
        // A command still on show here has ended too: only its last frame is on its way.
        const bool ended = box_operation_running_locked() && user_stop_text_.empty();
        system_info_.operation_detail = ended ? "" : box_line_locked();
        return;
    }
    const bool ran = outcome == JobOutcome::Ran || outcome == JobOutcome::Unanswered;
    if (kind == JobKind::BypassOn) {
        declare_bypass_locked(ran || outcome == JobOutcome::Lost);
    } else if (kind == JobKind::BypassOff && ran) {
        declare_bypass_locked(false);
    }
}

void AmsBackendCfs::on_klipper_restarted() {
    AmsEngineBackend::on_klipper_restarted();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        phase_tracker_ = PhaseTracker{};
        drop_box_operation_locked();
    }
    // The cleared step list and phase reach the UI on this event.
    emit_event(EVENT_STATE_CHANGED);
    // Discovery runs again on every Klipper start, and the address table may
    // have changed with the SAVE_CONFIG that restarted it.
    begin_unit_settle();
}

AmsError AmsBackendCfs::do_cancel() {
    AmsError sent = AmsEngineBackend::do_cancel();
    if (sent.success()) {
        TelemetryManager::instance().notify_print_cancel_requested();
    }
    return sent;
}

namespace {

/// Whether @p edited is the bay as it stands, less the link to its spool.
bool only_unlinks(const SlotInfo& bay, const SlotInfo& edited) {
    if (!spool_link_of(bay).any() || spool_link_of(edited).any()) {
        return false;
    }
    SlotInfo unlinked = bay;
    unlinked.clear_spoolman_link();
    return !helix::ams::any_observed(
        helix::ams::user_edit_observation(unlinked, edited, /*spool_owns_linked_fields=*/false));
}

} // namespace

helix::ams::EditPlan AmsBackendCfs::plan_edit_locked(int slot_index, const SlotInfo& before,
                                                     const SlotInfo& edited) const {
    helix::ams::EditPlan plan;
    if (system_info_.slot_absent(slot_index)) {
        plan.refusal =
            AmsErrorHelper::invalid_slot(lane_noun(), slot_index, system_info_.total_slots - 1);
        return plan;
    }
    // A box write changes the same-material refill groups, and a cleared bay
    // its remaining length, under a print that may be drawing on them.
    if (print_holds_printer()) {
        plan.refusal =
            AmsError(AmsResult::WRONG_STATE, "CFS slot write refused during a print",
                     lv_tr("the CFS can't change a slot while a print is running"), "", slot_index);
        return plan;
    }
    SlotInfo kept = edited;
    if (macro_variant_ == CfsMacroVariant::Fork) {
        // The module uppercases a material, and keeps the old NAME when sent an empty one, so a
        // pick without one is named from its brand and material.
        kept.material = helix::text_io::to_upper(edited.material);
        if (!kept.material.empty() && kept.firmware_filament_name().empty()) {
            kept.product_name =
                kept.brand.empty() ? kept.material : kept.brand + " " + kept.material;
        }
        if (kept.material != edited.material || kept.product_name != edited.product_name) {
            plan.stored = kept;
        }
    }
    const BoxWrite write = box_write_locked(slot_index, before, kept);
    plan.refusal = write.refusal;
    plan.command = write.command;
    return plan;
}

std::function<void()> AmsBackendCfs::on_edit_started_locked(int slot_index, const SlotInfo& before,
                                                            const SlotInfo& edited) {
    const BoxWrite write = box_write_locked(slot_index, before, edited);
    if (write.command.empty()) {
        return {};
    }
    const auto held = [slot_index](const auto& by_slot) {
        const auto it = by_slot.find(slot_index);
        return it == by_slot.end() ? std::nullopt : std::make_optional(it->second);
    };
    auto put_back = [this, slot_index, uid = write.uid, code = held(pushed_material_codes_),
                     unconfirmed = held(unconfirmed_writes_)] {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto put = [slot_index](auto& by_slot, const auto& value) {
            by_slot.erase(slot_index);
            if (value) {
                by_slot.emplace(slot_index, *value);
            }
        };
        put(pushed_material_codes_, code);
        put(unconfirmed_writes_, unconfirmed);
    };
    if (macro_variant_ != CfsMacroVariant::Fork) {
        // Only a bay whose last code was not a tag's own (pushed_material_codes_).
        if (write.material_code.empty() || write.material_code == "-1") {
            pushed_material_codes_.erase(slot_index);
        } else if (is_material_code_sentinel(reported_material_code_locked(slot_index)) ||
                   pushed_material_codes_.count(slot_index) != 0) {
            pushed_material_codes_[slot_index] = write.material_code;
        }
    }
    unconfirmed_writes_[slot_index] = UnconfirmedWrite{
        write.uid, std::chrono::steady_clock::now() + helix::ams::kPendingWriteTimeout,
        write.notice};
    return put_back;
}

AmsError AmsBackendCfs::send_edit(int slot_index, const std::string& command,
                                  helix::SharedCallback<void(const MoonrakerError&)> refused) {
    std::optional<helix::cfs::DaemonMaterial> notice;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = unconfirmed_writes_.find(slot_index); it != unconfirmed_writes_.end()) {
            notice = it->second.notice;
        }
    }
    // The daemon hears of a write only once Klipper has run it.
    const auto written = [this, notice] {
        if (notice) {
            notify_slot_daemon(*notice);
        }
    };
    AmsError sent = execute_gcode(command, written, std::move(refused), /*silent=*/false);
    if (sent.success() && macro_variant_ != CfsMacroVariant::Fork) {
        // The refill groups pair bays by exact color, so the write changed them. Creality's own
        // server sends this right after its writes too.
        execute_gcode("BOX_UPDATE_SAME_MATERIAL_LIST");
    }
    return sent;
}

std::string AmsBackendCfs::material_code_locked(const std::string& material,
                                                const std::string& brand,
                                                const std::string& catalog_id,
                                                MaterialCodeReach reach) const {
    if (material.empty()) {
        return {};
    }
    const auto catalog = FilamentCatalog::load_codes_cached("cfs");
    // In the form this box reported it, else, for a generic one, with the prefix 0. Another brand's
    // prefix is the box's own, so its code is never made up.
    const auto full_code = [this](const EffectiveFilament& f) -> std::string {
        const auto cit = f.codes.find("cfs");
        if (cit == f.codes.end()) {
            return {};
        }
        if (const auto hit = observed_material_id_codes_.find(cit->second);
            hit != observed_material_id_codes_.end()) {
            return hit->second;
        }
        return f.brand == "Generic" ? "0" + cit->second : std::string{};
    };

    if (!catalog_id.empty()) {
        if (const auto* f = catalog->resolve_id(catalog_id)) {
            if (std::string code = full_code(*f); !code.empty()) {
                return code;
            }
        }
    }
    if (const auto hit =
            observed_material_codes_.find((brand.empty() ? "Generic" : brand) + "|" + material);
        hit != observed_material_codes_.end()) {
        return hit->second;
    }
    // The generic product named for the material itself ("PLA"), not a
    // variant of it ("Support for PLA").
    const auto generic = catalog->products_for("Generic", material);
    const auto plain = std::find_if(generic.begin(), generic.end(), [&material](const auto* f) {
        return helix::text_io::equals_ignore_case(f->name, material);
    });
    if (plain != generic.end()) {
        if (std::string code = full_code(**plain); !code.empty()) {
            return code;
        }
    }
    if (const auto hit = observed_material_type_codes_.find(material);
        hit != observed_material_type_codes_.end()) {
        return hit->second;
    }
    if (reach == MaterialCodeReach::OrRecycledBase) {
        if (const std::string base = filament::recycled_polymer(material); !base.empty()) {
            return material_code_locked(base, {}, {}, MaterialCodeReach::ExactOnly);
        }
    }
    return {};
}

std::string AmsBackendCfs::reported_material_code_locked(int slot_index) const {
    const auto uid = rfid_tracker_.baseline(slot_index);
    return uid ? uid->substr(0, uid->find('|')) : std::string{};
}

AmsBackendCfs::BoxWrite AmsBackendCfs::box_write_locked(int slot_index, const SlotInfo& before,
                                                        const SlotInfo& edited) const {
    const bool fork = macro_variant_ == CfsMacroVariant::Fork;
    // A bay with no material has no spool to write: a Fork takes one only beside a material, and
    // stock holds none.
    if ((edited.material.empty() || !fork) && only_unlinks(before, edited)) {
        return {};
    }
    if (fork) {
        return fork_write_locked(slot_index, edited);
    }
    BoxWrite write;
    // A flat box we could not identify has no verified write command.
    if (AmsError refused = reject_if_flat_schema("Slot edit"); !refused.success()) {
        write.refusal = std::move(refused);
        return write;
    }
    const std::string target = "BOX_MODIFY_TN_DATA ADDR=" + std::to_string(slot_index / 4 + 1) +
                               " NUM=" + static_cast<char>('A' + slot_index % 4) + " PART=";
    // An emptied material is the box's own "-1". One it has no code for is not written: the lane
    // record holds it, and stands over the code the box still carries.
    write.material_code =
        edited.material.empty()
            ? std::string("-1")
            : material_code_locked(edited.material, edited.brand, edited.catalog_id);
    // color_value is a constant 0 nibble, then RGB.
    const bool colored = helix::ams::is_declarable_color(edited.color_rgb);
    const std::string color =
        colored ? fmt::format("0{:06X}", edited.color_rgb & 0xFFFFFFu) : std::string("-1");

    if (!write.material_code.empty()) {
        write.command = target + "material_type DATA=" + write.material_code + "\n";
    }
    write.command += target + "color_value DATA=" + color;
    // Once the code reads unset, a seated tag's latched remain_len would keep the pulled spool
    // reading present, so an emptied material forgets the length too.
    const auto occupied = bay_occupied_.find(slot_index);
    if (write.material_code == "-1" && occupied != bay_occupied_.end() && occupied->second) {
        write.command += "\n" + target + "remain_len DATA=-1";
    }

    const std::string held_code = reported_material_code_locked(slot_index);
    // As build_cfs_slot_uid() spells it: "-1" reads as no half, and an unwritten material keeps
    // the half the box reported last.
    const std::string material_half = write.material_code.empty()   ? held_code
                                      : write.material_code == "-1" ? std::string{}
                                                                    : write.material_code;
    if (!material_half.empty() || colored) {
        write.uid = material_half + "|" + (colored ? color : std::string{});
    }
    // Creality's daemon has no notice for an edit that empties a material or a color.
    if (write.material_code != "-1" && colored) {
        helix::cfs::SlotWrite notice;
        notice.global_index = slot_index;
        notice.slot = &before;
        notice.material = edited.material;
        notice.brand = edited.brand;
        notice.catalog_id = edited.catalog_id;
        notice.written_code = write.material_code;
        notice.held_code = held_code;
        notice.color_rgb = edited.color_rgb;
        notice.pressure_advance = edited.pressure_advance;
        write.notice = helix::cfs::daemon_material_for(notice);
    }
    return write;
}

AmsBackendCfs::BoxWrite AmsBackendCfs::fork_write_locked(int slot_index,
                                                         const SlotInfo& edited) const {
    BoxWrite write;
    const int firmware_slot = firmware_slot_locked(slot_index);
    if (firmware_slot < 0) {
        write.refusal = firmware_slot_unknown(slot_index);
        return write;
    }
    // `_BOX_SLOT_SET` requires a material, so an edit that empties it empties the slot's profile.
    if (edited.material.empty()) {
        write.command = "_BOX_SLOT_CLEAR SLOT=" + std::to_string(firmware_slot);
        return write;
    }
    if (!IMoonrakerAPI::is_safe_material_param(edited.material)) {
        write.refusal = AmsErrorHelper::material_not_sendable(edited.material,
                                                              /*rest_saved=*/false);
        return write;
    }
    // It also requires a color and stores whatever it is given, so an edit naming none keeps the
    // color the box holds, or the module's own unset gray.
    uint32_t color_rgb = edited.color_rgb;
    if (!helix::ams::is_declarable_color(color_rgb)) {
        const auto firmware = helix::ams::lane_sources(lane_id(slot_index)).firmware;
        if (firmware && firmware->color_rgb) {
            color_rgb = *firmware->color_rgb;
        }
    }
    // NAME is the product the bay holds, which the box reports back as the product.
    write.command = slot_set_gcode(firmware_slot, edited.material, color_rgb, edited.brand,
                                   edited.firmware_filament_name(), edited.spoolman_id);
    if (write.command.empty()) {
        write.refusal =
            AmsErrorHelper::invalid_slot(lane_noun(), slot_index, system_info_.total_slots - 1);
        return write;
    }
    write.uid = compose_cfs_flat_uid(helix::text_io::to_upper(edited.material), /*has_color=*/true,
                                     color_rgb);
    return write;
}

void AmsBackendCfs::notify_slot_daemon(const helix::cfs::DaemonMaterial& material) {
    helix::cfs::post_daemon_frame(daemon_endpoint_, {material.box_id, material.slot_id},
                                  helix::cfs::encode_modify_material(material));
}

AmsError AmsBackendCfs::can_set_tool_mapping(int tool_number, int slot_index) const {
    // The bay must exist; the tool is a key of the routing table and may be any of the 16, whatever
    // is attached. Only the native route has a table to write.
    if (get_remap_strategy() != RemapStrategy::Native) {
        return AmsErrorHelper::not_supported("Tool remapping on this firmware's CFS module");
    }
    constexpr int kCfsMaxSlots = 16; // 4 units × 4 slots
    if (tool_number < 0 || tool_number >= kCfsMaxSlots) {
        return AmsErrorHelper::tool_out_of_range(tool_number);
    }
    if (auto err = validate_slot_index(slot_index); !err.success()) {
        return err;
    }
    if (CfsMaterialDb::slot_to_tnn(tool_number).empty() ||
        CfsMaterialDb::slot_to_tnn(slot_index).empty()) {
        return AmsError(AmsResult::INVALID_TOOL,
                        "Failed to encode TNN for tool=" + std::to_string(tool_number) +
                            " slot=" + std::to_string(slot_index),
                        lv_tr("Invalid tool/slot"), "");
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackendCfs::set_tool_mapping_impl(int tool_number, int slot_index) {
    // `BOX_MODIFY_TN T1A=T2B` feeds tool 0 from slot 5. Both sides are in box.map's own names.
    if (auto err = can_set_tool_mapping(tool_number, slot_index); !err.success()) {
        return err;
    }
    const std::string tool_tnn = CfsMaterialDb::slot_to_tnn(tool_number);
    const std::string slot_tnn = CfsMaterialDb::slot_to_tnn(slot_index);

    // Shown at once; a frame confirms or corrects it, except on a K1, which publishes no map. Both
    // directions move together: the lane badge reads one and the filament panel's buttons the
    // other. A slot no frame has described yet is sent and not recorded.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const int known_slots = system_info_.total_slots;
        if (slot_index < known_slots) {
            assign_tool_slot(system_info_, tool_number, slot_index);
        } else if (known_slots > 0) {
            spdlog::warn("[AMS CFS] Remap targets slot {} but only {} lanes are connected; "
                         "sending the command, not recording it locally — the next box frame "
                         "decides",
                         slot_index, known_slots);
        } else {
            spdlog::debug("[AMS CFS] Remap issued before the first box frame; local map "
                          "stays empty until one arrives");
        }
    }

    std::string cmd = "BOX_MODIFY_TN " + tool_tnn + "=" + slot_tnn;
    spdlog::info("[AMS CFS] Remapping tool {} -> slot {} ({})", tool_tnn, slot_tnn, cmd);
    if (macro_variant_ == CfsMacroVariant::K1) {
        // The command saves the table and prints nothing, and no frame states it. It applies to the
        // slicer's T0 to T15 (CREALITY_CFS_K1_INTERNALS.md, "Tool remap").
        spdlog::debug("[AMS CFS] K1 firmware: BOX_MODIFY_TN persists silently and applies to "
                      "the slicer's T0-T15 changes; no confirming box frame will follow.");
    }
    return execute_gcode(cmd);
}

void AmsBackendCfs::derive_stock_bypass_locked() {
    // Filament at the toolhead with no active bay is also what a box shows when it drops its lane
    // report with filament still threaded (#1199), so only the user's declaration, or a bus with no
    // unit, makes it the external spool. A flat box reports that slot itself. Mid-action the rise
    // is the bay's own feed.
    const bool armed =
        system_info_.external_spool_only || (bypass_declared_ && system_info_.supports_bypass);
    if (!armed || schema_ == CfsSchema::Flat || system_info_.action != AmsAction::IDLE) {
        return;
    }
    if (system_info_.filament_loaded && system_info_.current_slot == -1) {
        system_info_.current_slot = -2;
        system_info_.current_tool = -2;
        spdlog::info("[AMS CFS] Bypass engaged: toolhead filament with no active CFS lane");
    } else if (!system_info_.filament_loaded && system_info_.current_slot == -2) {
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
        spdlog::info("[AMS CFS] Bypass filament no longer detected");
    }
}

void AmsBackendCfs::persist_bypass_declared_locked(bool declared) {
    if (!override_store_) {
        return;
    }
    // Until a read returns it, the write fails, or a read issued after the ack says otherwise: an
    // older read cannot flip the toggle, and a later write from another screen still wins.
    bypass_declared_unconfirmed_ = declared;
    bypass_write_acked_at_read_.reset();
    const auto settled = [this, token = lifetime_.token(), tag = backend_log_tag(),
                          declared](bool ok, const std::string& err) {
        if (ok) {
            token.defer("AmsBackendCfs::bypass_declaration_acked", [this, declared]() {
                std::lock_guard<std::mutex> lock(mutex_);
                if (bypass_declared_unconfirmed_ == declared) {
                    bypass_write_acked_at_read_ = bypass_reads_issued_;
                }
            });
            return;
        }
        spdlog::warn("{} bypass declaration {} not saved: {}", tag, declared ? "made" : "withdrawn",
                     err);
        token.defer("AmsBackendCfs::bypass_declaration_failed", [this, declared]() {
            std::lock_guard<std::mutex> lock(mutex_);
            if (bypass_declared_unconfirmed_ == declared) {
                bypass_declared_unconfirmed_.reset();
            }
        });
    };
    // Withdrawn is written as false, never deleted: the key is read on every
    // poll, and Moonraker logs each get of a missing key as a request error.
    override_store_->save_key_async(kBypassDeclaredKey, declared, settled);
}

void AmsBackendCfs::refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) {
    uint64_t read = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        read = ++bypass_reads_issued_;
    }
    store.load_key_async(kBypassDeclaredKey, [this, token = lifetime_.token(),
                                              read](nlohmann::json value) {
        token.defer("AmsBackendCfs::adopt_bypass_declaration", [this, value, read]() {
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                changed =
                    adopt_bypass_declaration_locked(value.is_boolean() && value.get<bool>(), read);
                // A missing key is written once, as false: Moonraker logs every read of a missing
                // key as an error. That is no declaration of ours, so another client's true is
                // still adopted.
                if (!value.is_null()) {
                    bypass_key_seeded_ = false;
                } else if (!bypass_key_seeded_ && !bypass_declared_ && override_store_) {
                    bypass_key_seeded_ = true;
                    // A failed seed is tried again by the next poll.
                    override_store_->save_key_async(
                        kBypassDeclaredKey, false,
                        [this, token = lifetime_.token()](bool ok, const std::string&) {
                            if (ok) {
                                return;
                            }
                            token.defer("AmsBackendCfs::bypass_seed_failed", [this]() {
                                std::lock_guard<std::mutex> lock(mutex_);
                                bypass_key_seeded_ = false;
                            });
                        });
                }
            }
            if (changed) {
                emit_event(EVENT_STATE_CHANGED);
            }
        });
    });
}

bool AmsBackendCfs::adopt_bypass_declaration_locked(bool declared, uint64_t read) {
    if (bypass_declared_unconfirmed_) {
        // A read issued after this client's write was acked saw that write or a
        // later one, so its answer stands even when it differs.
        const bool after_ack = bypass_write_acked_at_read_ && read > *bypass_write_acked_at_read_;
        if (*bypass_declared_unconfirmed_ != declared && !after_ack) {
            return false;
        }
        bypass_declared_unconfirmed_.reset();
        bypass_write_acked_at_read_.reset();
    }
    if (declared == bypass_declared_ || schema_ == CfsSchema::Flat) {
        return false;
    }
    spdlog::info("[AMS CFS] Bypass declaration {} in Moonraker", declared ? "made" : "withdrawn");
    bypass_declared_ = declared;
    derive_stock_bypass_locked();
    return true;
}

void AmsBackendCfs::declare_bypass_locked(bool declared) {
    if (bypass_declared_ == declared) {
        return;
    }
    spdlog::info("[AMS CFS] Bypass declaration {}", declared ? "made" : "withdrawn");
    bypass_declared_ = declared;
    persist_bypass_declared_locked(declared);
    // Withdrawn with the external filament still at the switch, bypass stays engaged until the
    // user pulls it free.
    derive_stock_bypass_locked();
}

AmsError AmsBackendCfs::plan_bypass_on_locked(JobPlan& plan) const {
    plan.needs_idle = true;
    // With no unit on the bus the external spool is the only path: there is
    // nothing to stand down. Reachable only through the force override.
    if (system_info_.external_spool_only) {
        return AmsErrorHelper::not_supported("Bypass with no CFS unit");
    }
    if (!helix::bypass_available_for(system_info_)) {
        return AmsError(AmsResult::NOT_SUPPORTED, "Bypass not supported",
                        lv_tr("No verified bypass command for this CFS firmware"), "");
    }
    // The sidebar unloads first; any other caller would strand bay filament behind the
    // external feed.
    if (system_info_.filament_loaded && system_info_.current_slot >= 0) {
        return AmsError(AmsResult::WRONG_STATE, "Filament is loaded",
                        lv_tr("Unload the CFS filament before enabling bypass"), "");
    }
    if (schema_ == CfsSchema::Flat) {
        // Selecting the external slot heats, moves to the wastebin, then waits (EXTERNAL_WAIT,
        // 30 s in box.py) for the user to insert filament before it feeds.
        if (macro_variant_ != CfsMacroVariant::Fork || external_slot_index_ < 0) {
            return AmsError(AmsResult::NOT_SUPPORTED, "Bypass not supported",
                            lv_tr("This CFS firmware exposes no external spool slot"), "");
        }
        plan.gcode = fork_slot_gcode(external_slot_index_, fork_select_slot_);
        plan_filament_move(AmsAction::LOADING, plan);
        return AmsErrorHelper::success();
    }
    // Stock has no command that loads from the holder: the user feeds by hand. The box stands down
    // all the same, or a tool change or a runout would drive bay filament into the same tube.
    plan.gcode = "BOX_ENABLE_CFS_PRINT ENABLE=0";
    return AmsErrorHelper::success();
}

AmsError AmsBackendCfs::enable_bypass() {
    AmsError sent = AmsEngineBackend::enable_bypass();
    if (sent.success() && schema_ != CfsSchema::Flat) {
        // Declared from the send: the caller loads the external spool next, and that asks
        // whether bypass is on.
        {
            std::lock_guard<std::mutex> lock(mutex_);
            declare_bypass_locked(true);
        }
        emit_event(EVENT_STATE_CHANGED);
    }
    return sent;
}

AmsError AmsBackendCfs::plan_bypass_off_locked(JobPlan& plan) const {
    plan.needs_idle = true;
    if (system_info_.external_spool_only) {
        return AmsErrorHelper::not_supported("Bypass with no CFS unit");
    }
    if (!bypass_active_locked()) {
        return AmsErrorHelper::success();
    }
    if (schema_ == CfsSchema::Flat) {
        // From loaded_slot the module picks its external branch: heat, retract, cut, pull clear,
        // and wait for the user to remove the filament. Without a cut position it skips the cut.
        if (AmsError refused = refuse_uncalibrated_cut_locked(); !refused.success()) {
            return refused;
        }
        plan.gcode = unload_gcode(macro_variant_);
        plan_filament_move(AmsAction::UNLOADING, plan);
        return AmsErrorHelper::success();
    }
    // The declaration stands until Klipper has run this: a box left stood down with nothing
    // declared would feed no print, and a second disable would find nothing to undo.
    plan.gcode = "BOX_ENABLE_CFS_PRINT ENABLE=1";
    return AmsErrorHelper::success();
}

std::optional<SlotInfo> AmsBackendCfs::external_spool_reading() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return external_spool_reading_;
}

bool AmsBackendCfs::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return bypass_active_locked();
}

bool AmsBackendCfs::bypass_active_locked() const {
    // Fork: firmware-reported (loaded_slot named the external entry). Stock: the declaration or
    // the sensor-derived sentinel. With no unit the external spool is the only path.
    return system_info_.current_slot == -2 || bypass_declared_ || system_info_.external_spool_only;
}

namespace {

/// The K2 envelope: part fan off, over the purge chute, wait for the box, @p body, park
/// (FILAMENT_BACKEND_CFS.md, "Why the scripts are what they are"). A raise in the body skips the
/// restores, so JobPlan::unwind sends them. @p wipe_after when the nozzle ends full: a load that
/// does not wipe drips across the bed.
std::string wrap_with_park_k2(const std::string& body, bool wipe_after) {
    std::string post_body = "\n";
    if (wipe_after) {
        post_body += "BOX_NOZZLE_CLEAN\n";
    }
    post_body += "BOX_RESTORE_FAN\n"
                 "BOX_MOVE_TO_SAFE_POS\n"
                 "RESTORE_GCODE_STATE NAME=helix_cfs_load";
    return "SAVE_GCODE_STATE NAME=helix_cfs_load\n"
           "BOX_SAVE_FAN\n"
           "BOX_GO_TO_EXTRUDE_POS\n"
           "BOX_MODE_WAIT\n" +
           body + post_body;
}

/// The K1 envelope. Its fan commands are real, though no config dump lists them; BOX_MODE_WAIT does
/// not exist there (FILAMENT_BACKEND_CFS.md, "Firmware requirements"). The fan is restored before
/// the park, so a raise in the park leaves it right. Positioning and wiping are in the body: a load
/// wipes after its feed, a swap before it, an unload never.
std::string wrap_with_envelope_k1(const std::string& body) {
    return "SAVE_GCODE_STATE NAME=helix_cfs_load\n"
           "BOX_SAVE_FAN\n"
           "BOX_ERROR_CLEAR\n"
           "BOX_CHECK_MATERIAL\n" +
           body +
           "\nBOX_RESTORE_FAN\n"
           "BOX_MOVE_TO_SAFE_POS\n"
           "RESTORE_GCODE_STATE NAME=helix_cfs_load";
}

std::string wrap_with_park(CfsMacroVariant variant, const std::string& body, bool wipe_after) {
    return variant == CfsMacroVariant::K1 ? wrap_with_envelope_k1(body)
                                          : wrap_with_park_k2(body, wipe_after);
}

} // namespace

bool AmsBackendCfs::detect_fork_dialect(const nlohmann::json& box_json) {
    return box_json.is_object() && helix::json_util::safe_int(box_json, "api_version", 0) == 1;
}

std::string AmsBackendCfs::slot_set_gcode(int global_slot_index, const std::string& material,
                                          uint32_t color_rgb, const std::string& brand,
                                          const std::string& name, int spoolman_id) {
    constexpr int kCfsMaxSlots = 16; // 4 units × 4 slots
    if (global_slot_index < 0 || global_slot_index >= kCfsMaxSlots) {
        spdlog::error("[AMS CFS] Invalid slot index for slot-set: {}", global_slot_index);
        return "";
    }
    // MATERIAL is required by cmd_slot_set — an empty one is a hard command
    // error, so emit nothing rather than a rejected write.
    if (material.empty()) {
        spdlog::debug("[AMS CFS] slot_set: no material for slot {} — skipping write",
                      global_slot_index);
        return "";
    }
    if (!IMoonrakerAPI::is_safe_material_param(material)) {
        spdlog::warn("[AMS CFS] slot_set: unsafe characters in material '{}' - skipping write",
                     material);
        return "";
    }
    // A brand or name the line cannot carry goes out empty; the lane record
    // keeps the user's text.
    const auto text = [](const std::string& value, const char* field) {
        if (value.empty() || IMoonrakerAPI::is_safe_text_param(value)) {
            return value;
        }
        spdlog::warn("[AMS CFS] slot_set: sending {} empty - unsafe characters in: {}", field,
                     value);
        return std::string{};
    };
    std::string upper = helix::text_io::to_upper(material);
    char color[10];
    std::snprintf(color, sizeof(color), "#%06X", color_rgb & 0xFFFFFFu);
    return "_BOX_SLOT_SET SLOT=" + std::to_string(global_slot_index) +
           " MATERIAL=" + IMoonrakerAPI::quoted_gcode_param_value(upper) +
           " COLOR=" + IMoonrakerAPI::quoted_gcode_param_value(color) +
           " BRAND=" + IMoonrakerAPI::quoted_gcode_param_value(text(brand, "BRAND")) +
           " NAME=" + IMoonrakerAPI::quoted_gcode_param_value(text(name, "NAME")) +
           " SPOOLMAN_ID=" + std::to_string(spoolman_id > 0 ? spoolman_id : -1);
}

std::string AmsBackendCfs::fork_slot_gcode(int slot, bool select_slot) {
    return select_slot ? "BOX_SELECT_SLOT SLOT=" + std::to_string(slot)
                       : "T" + std::to_string(slot);
}

bool AmsBackendCfs::fork_has_print_mapping(const nlohmann::json& box_json) {
    return fork_api_revision(box_json) >= 2 ||
           helix::json_util::safe_int(box_json, "print_mapping_version", 0) == 1;
}

int AmsBackendCfs::fork_api_revision(const nlohmann::json& box_json) {
    return std::max(1, helix::json_util::safe_int(box_json, "api_revision", 1));
}

bool AmsBackendCfs::fork_has_print_map(const nlohmann::json& box_json) {
    return fork_api_revision(box_json) >= kForkPrintMapRevision;
}

std::string AmsBackendCfs::build_preprint_gcode(const std::set<int>& tools_used,
                                                const std::map<int, int>& remap) const {
    if (!fork_print_map_) {
        return "";
    }
    // One read of the external slot answers both the check and the map.
    int external_slot = -1;
    AmsError err = AmsErrorHelper::success();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        external_slot = external_slot_index_;
        err = check_preprint_remap_locked(tools_used, remap, external_slot);
    }
    if (!err.success()) {
        spdlog::warn("[AMS CFS] BOX_PRINT_MAP not sent, clearing any pending map: {}",
                     err.technical_msg);
        return kClearPrintMapGcode;
    }
    std::string gcode = print_map_gcode(tools_used, remap, external_slot);
    return gcode.empty() ? kClearPrintMapGcode : gcode;
}

bool AmsBackendCfs::print_map_reaches_external_spool() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return fork_print_map_ && external_slot_index_ >= 0;
}

AmsError AmsBackendCfs::check_preprint_remap(const std::set<int>& tools_used,
                                             const std::map<int, int>& remap) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return check_preprint_remap_locked(tools_used, remap, external_slot_index_);
}

AmsError AmsBackendCfs::check_preprint_remap_locked(const std::set<int>& tools_used,
                                                    const std::map<int, int>& remap,
                                                    int external_slot) const {
    for (const auto& [tool, slot] : remap) {
        if (tool >= 0 && slot == helix::ui::kExternalSpoolSlot &&
            print_map_names_tool(tools_used, tool) && external_slot < 0) {
            return firmware_slot_unknown(slot);
        }
        if (tool < 0 || slot < 0 || slot == tool || !print_map_names_tool(tools_used, tool)) {
            continue;
        }
        if (firmware_slot_locked(slot) < 0) {
            return firmware_slot_unknown(slot);
        }
        const AmsUnit* unit = system_info_.unit_for_slot(slot);
        if (unit && !unit->connected) {
            return AmsErrorHelper::slot_ineligible(lane_noun(), slot, "Disconnected");
        }
    }
    return AmsErrorHelper::success();
}

bool AmsBackendCfs::print_map_names_tool(const std::set<int>& tools_used, int tool) {
    return tools_used.empty() || tools_used.count(tool) > 0;
}

std::string AmsBackendCfs::print_map_gcode(const std::set<int>& tools_used,
                                           const std::map<int, int>& remap, int external_slot) {
    std::map<int, int> resolved;
    for (const int tool : tools_used) {
        if (tool >= 0) {
            resolved[tool] = tool;
        }
    }
    bool remapped = false;
    for (const auto& [tool, mapped] : remap) {
        const int slot = mapped == helix::ui::kExternalSpoolSlot ? external_slot : mapped;
        if (tool < 0 || slot < 0 || !print_map_names_tool(tools_used, tool)) {
            continue;
        }
        resolved[tool] = slot;
        remapped = remapped || slot != tool;
    }
    if (resolved.empty() || (tools_used.empty() && !remapped)) {
        return "";
    }
    std::string map;
    for (const auto& [tool, slot] : resolved) {
        map += (map.empty() ? "" : ",") + std::to_string(tool) + ":" + std::to_string(slot);
    }
    return "BOX_PRINT_MAP MAP=" + map;
}

std::string AmsBackendCfs::load_gcode(int idx, CfsMacroVariant variant, bool fork_select_slot) {
    if (variant == CfsMacroVariant::Fork) {
        // The Box command owns the complete load or change operation.
        constexpr int kCfsMaxSlots = 16;
        if (idx < 0 || idx >= kCfsMaxSlots) {
            spdlog::error("[AMS CFS] Invalid slot index for load: {}", idx);
            return "";
        }
        return fork_slot_gcode(idx, fork_select_slot);
    }
    std::string tnn = CfsMaterialDb::slot_to_tnn(idx);
    if (tnn.empty()) {
        spdlog::error("[AMS CFS] Invalid slot index for load: {}", idx);
        return "";
    }
    if (variant == CfsMacroVariant::K1) {
        // The firmware's own BOX_LOAD_MATERIAL_WITHOUT_MATERIAL chain, with the slot named and the
        // toolhead put over the chute first, since the flush purges wherever it stands.
        // BOX_MATERIAL_FLUSH takes no TNN and ends in its own clean, so no wipe follows.
        // BOX_EXTRUDER_EXTRUDE makes the toolhead grab what the box fed.
        return wrap_with_envelope_k1("BOX_GO_TO_EXTRUDE_POS\n"
                                     "BOX_EXTRUDE_MATERIAL TNN=" +
                                     tnn + "\nBOX_EXTRUDER_EXTRUDE TNN=" + tnn +
                                     "\nBOX_MATERIAL_FLUSH");
    }
    // Not M8200: its `params.I|int` always reads 0 on Creality's Klipper and loads T1A. PRE_OPT
    // puts the box in material-change mode, and WASTE must follow EXTRUDE.
    return wrap_with_park(variant,
                          "CR_BOX_PRE_OPT\nCR_BOX_EXTRUDE TNN=" + tnn +
                              "\nCR_BOX_WASTE\nCR_BOX_FLUSH TNN=" + tnn + "\nCR_BOX_END_OPT",
                          /*wipe_after=*/true);
}

std::string AmsBackendCfs::unload_gcode(CfsMacroVariant variant) {
    if (variant == CfsMacroVariant::Fork) {
        // box.py rejects a SLOT, and MANUAL=1 would skip the automated path.
        return "BOX_UNLOAD";
    }
    if (variant == CfsMacroVariant::K1) {
        // The firmware's BOX_QUIT_MATERIAL chain, parked at the safe position instead of the
        // working position it stops at (#1278).
        return wrap_with_envelope_k1("BOX_CUT_MATERIAL\n"
                                     "BOX_RETRUDE_MATERIAL");
    }
    // BOX_CUT_MATERIAL moves to the cutter first. The bare CR_BOX_CUT strikes from where the
    // toolhead stands, which here is the purge chute, and hits the frame on a K2 Pro. The nozzle
    // ends empty, so no wipe.
    return wrap_with_park(variant,
                          "CR_BOX_PRE_OPT\nBOX_CUT_MATERIAL\nBOX_MODE_WAIT\n"
                          "CR_BOX_RETRUDE\nCR_BOX_END_OPT",
                          /*wipe_after=*/false);
}

namespace {

/// Moves the filament with the extruder alone, the only motor left with the box stood down. 80 mm
/// frees it: on a K2 Plus the grip ended near 64 mm. 600 mm/min is the box's own retract speed.
std::string feed_gcode(bool retract) {
    constexpr int kFeedMm = 80;
    constexpr int kFeedRate = 600; // [box] tn_retrude_velocity
    return "G91\nG0 E" + std::string(retract ? "-" : "") + std::to_string(kFeedMm) + " F" +
           std::to_string(kFeedRate) + "\nG90\nM400";
}

/// The unload direction, named for its call sites.
std::string long_retract_gcode() {
    return feed_gcode(/*retract=*/true);
}

} // namespace

std::string AmsBackendCfs::bypass_load_gcode(CfsMacroVariant variant, bool has_load_material) {
    if (has_load_material) {
        // Creality's own external-spool load: heat, feed and park are all in it.
        return "LOAD_MATERIAL";
    }

    // For a printer without LOAD_MATERIAL: the unload fallback run the other way. The panel has
    // preheated. No purge, since the material's temperature is not known here.
    return std::string("SAVE_GCODE_STATE NAME=helix_cfs_bypass\n"
                       "BOX_GO_TO_EXTRUDE_POS\n") +
           feed_gcode(/*retract=*/false) +
           "\nBOX_MOVE_TO_SAFE_POS\n"
           "RESTORE_GCODE_STATE NAME=helix_cfs_bypass";
}

std::string AmsBackendCfs::bypass_unload_gcode(CfsMacroVariant variant, bool has_quit_material) {
    if (has_quit_material) {
        // Creality's own external-spool unload: heat, cut and park are all in it, but it retracts
        // only 10 mm, because in a bay unload the box reels in the rest. The tail runs with the
        // heater already off, while the nozzle is still hot.
        return "QUIT_MATERIAL\n" + long_retract_gcode();
    }

    // For a printer without QUIT_MATERIAL, from commands our own unload already uses. No envelope:
    // a box that is stood down answers no bay operation.
    return std::string("SAVE_GCODE_STATE NAME=helix_cfs_bypass\n"
                       "BOX_GO_TO_EXTRUDE_POS\n"
                       "BOX_CUT_MATERIAL\nM400\n") +
           long_retract_gcode() +
           "\nBOX_MOVE_TO_SAFE_POS\n"
           "RESTORE_GCODE_STATE NAME=helix_cfs_bypass";
}

std::string AmsBackendCfs::swap_gcode(int idx, CfsMacroVariant variant, bool fork_select_slot) {
    if (variant == CfsMacroVariant::Fork) {
        // box.py cuts, retracts, loads and flushes on either. It has no BOX_CHANGE.
        constexpr int kCfsMaxSlots = 16;
        if (idx < 0 || idx >= kCfsMaxSlots) {
            spdlog::error("[AMS CFS] Invalid slot index for swap: {}", idx);
            return "";
        }
        return fork_slot_gcode(idx, fork_select_slot);
    }
    std::string tnn = CfsMaterialDb::slot_to_tnn(idx);
    if (tnn.empty()) {
        spdlog::error("[AMS CFS] Invalid slot index for swap: {}", idx);
        return "";
    }
    if (variant == CfsMacroVariant::K1) {
        // The firmware's own BOX_LOAD_MATERIAL_WITH_MATERIAL chain, with the slot named. The wipe
        // clears the old material, so it comes before the feed.
        return wrap_with_envelope_k1("BOX_CUT_MATERIAL\n"
                                     "BOX_RETRUDE_MATERIAL\n"
                                     "BOX_GO_TO_EXTRUDE_POS\n"
                                     "BOX_NOZZLE_CLEAN\n"
                                     "BOX_EXTRUDE_MATERIAL TNN=" +
                                     tnn + "\nBOX_EXTRUDER_EXTRUDE TNN=" + tnn +
                                     "\nBOX_MATERIAL_FLUSH");
    }
    // Cut and retract, then load. BOX_MODE_WAIT after the cut and before the feed lets the box
    // settle.
    return wrap_with_park(variant,
                          "CR_BOX_PRE_OPT\nBOX_CUT_MATERIAL\nBOX_MODE_WAIT\n"
                          "CR_BOX_RETRUDE\nBOX_MODE_WAIT\n"
                          "CR_BOX_EXTRUDE TNN=" +
                              tnn + "\nCR_BOX_WASTE\nCR_BOX_FLUSH TNN=" + tnn + "\nCR_BOX_END_OPT",
                          /*wipe_after=*/true);
}

// Sub-phases of our own scripts
//
// A stock box does not name its step, so it is read off the toolhead switch and the nozzle target:
// the switch clears when the cut is done and trips when the new filament arrives, and a target well
// above where heating ended is the purge. A box that publishes `operation` names its own
// (apply_box_operation()).

namespace {

/// Label, projected action and live-temperature flag of a step the module names.
struct BoxStepLook {
    const char* label;
    std::optional<AmsAction> action; ///< nullopt: the operation's direction
    bool live_temp;
};

/// @p cooling: a temperature step that brings the nozzle down to the print temperature.
BoxStepLook box_step_look(cfs::BoxStepName name, bool cooling) {
    using cfs::BoxStepName;
    switch (name) {
    case BoxStepName::Heat:
        return {lv_tr("Heat nozzle"), AmsAction::HEATING, true};
    case BoxStepName::Cut:
        return {lv_tr("Cut filament"), AmsAction::CUTTING, false};
    // Retracts through the box, or after a runout purges the tail out through
    // the nozzle (_eject_tail): the frame does not say which.
    case BoxStepName::Unload:
        return {lv_tr("Unload filament"), AmsAction::UNLOADING, false};
    // The extruder lets go and the module waits for the user to pull the
    // filament out: nothing moves on its own.
    case BoxStepName::Pull:
        return {lv_tr("Pull out by hand"), AmsAction::UNLOADING, false};
    case BoxStepName::Insert:
        return {lv_tr("Insert filament"), AmsAction::LOADING, false};
    case BoxStepName::Load:
        return {lv_tr("Feed filament"), AmsAction::LOADING, false};
    case BoxStepName::Purge:
        return {lv_tr("Purge"), AmsAction::PURGING, false};
    // The wait for the print's own temperature after a purge at the hotter of the two.
    case BoxStepName::Temperature:
        if (cooling) {
            return {lv_tr("Cool nozzle"), std::nullopt, true};
        }
        return {lv_tr("Heat nozzle"), AmsAction::HEATING, true};
    // The toolhead going back to the print: it only positions the machine.
    case BoxStepName::Return:
        return {lv_tr("Resume"), std::nullopt, false};
    }
    return {"", std::nullopt, false};
}

} // namespace

int AmsBackendCfs::box_shown_step_locked() const {
    if (!box_operation_running_locked()) {
        return -1;
    }
    const auto& op = *box_operation_;
    if (op.active_index >= 0) {
        return op.active_index;
    }
    // _start_heat_home_and_wait: M104, then HOME_IF_NEEDED, then the heat step.
    return op.nothing_started && op.steps.front() == cfs::BoxStepName::Heat ? 0 : -1;
}

std::optional<AmsAction> AmsBackendCfs::step_action_locked() const {
    const int shown = box_shown_step_locked();
    if (shown < 0) {
        return std::nullopt;
    }
    const auto& op = *box_operation_;
    return box_step_look(op.steps[static_cast<size_t>(shown)], box_temperature_cooling_)
        .action.value_or(box_direction(op.kind));
}

helix::OperationStepModel AmsBackendCfs::get_operation_step_model(StepOperationType /*op*/) const {
    std::lock_guard<std::mutex> lock(mutex_);
    helix::OperationStepModel model;
    if (!box_operation_running_locked()) {
        return model;
    }
    int index = 0;
    for (const cfs::BoxStepName step : box_operation_->steps) {
        const BoxStepLook look = box_step_look(step, box_temperature_cooling_);
        model.steps.push_back({look.label, index++, false, look.live_temp,
                               look.action.value_or(box_direction(box_operation_->kind))});
    }
    return model;
}

lv_subject_t* AmsBackendCfs::get_operation_step_index_subject(StepOperationType /*op*/) {
    return AmsState::instance().get_ams_operation_phase_subject();
}

std::optional<StepOperationType> AmsBackendCfs::running_step_operation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!box_operation_running_locked()) {
        return std::nullopt;
    }
    switch (box_operation_->kind) {
    case cfs::BoxOperationKind::Load:
    case cfs::BoxOperationKind::Resume:
        return StepOperationType::LOAD_FRESH;
    case cfs::BoxOperationKind::Change:
    case cfs::BoxOperationKind::Runout:
        return StepOperationType::LOAD_SWAP;
    case cfs::BoxOperationKind::Unload:
        return StepOperationType::UNLOAD;
    case cfs::BoxOperationKind::Unknown:
        break;
    }
    return std::nullopt;
}

void AmsBackendCfs::apply_box_operation(const nlohmann::json& operation) {
    box_operation_reported_.store(true, std::memory_order_relaxed);
    const std::optional<cfs::BoxOperation> parsed = cfs::parse_box_operation(operation);

    std::lock_guard<std::mutex> lock(mutex_);
    if (parsed) {
        for (const std::string& name : parsed->unknown_steps) {
            if (box_unknown_steps_logged_.insert(name).second) {
                spdlog::warn("{} box.operation names a step this build does not know: '{}'; the "
                             "step bar leaves it out",
                             backend_log_tag(), name);
            }
        }
    }

    // His module waits within 2 degrees of the print temperature (TEMP_TOLERANCE).
    constexpr double kBoxTempToleranceC = 2.0;
    const auto temperature_active = [](const std::optional<cfs::BoxOperation>& op) {
        return op && op->running && op->active_index >= 0 &&
               op->steps[static_cast<size_t>(op->active_index)] == cfs::BoxStepName::Temperature;
    };
    const bool was_cooling = box_temperature_cooling_;
    if (!parsed || !parsed->running) {
        box_temperature_cooling_ = false;
    } else {
        const auto first_temperature =
            std::find(parsed->steps.begin(), parsed->steps.end(), cfs::BoxStepName::Temperature);
        const int temperature_at =
            first_temperature == parsed->steps.end()
                ? -1
                : static_cast<int>(first_temperature - parsed->steps.begin());
        if (temperature_at < 0 || parsed->active_index < temperature_at) {
            // Not reached yet: a new command, even one whose null fell between polls.
            box_temperature_cooling_ = false;
        } else if (temperature_active(parsed) && !temperature_active(box_operation_)) {
            // _wait_for_temperature_target decides once, as the step starts; a
            // heat-up that overshoots later is still a heat-up.
            box_temperature_cooling_ =
                parsed->active_temperature &&
                last_extruder_temp_deci_ >
                    helix::units::to_decidegrees(*parsed->active_temperature + kBoxTempToleranceC);
        }
    }

    // The list on offer is the running command's; a stopped one offers none.
    const auto shown = [](const std::optional<cfs::BoxOperation>& op) {
        return op && op->running ? std::make_optional(std::make_pair(op->kind, op->steps))
                                 : std::nullopt;
    };
    if (shown(box_operation_) != shown(parsed) || was_cooling != box_temperature_cooling_) {
        ++box_operation_revision_;
    }
    const bool was_stopped = box_operation_ && !box_operation_->running;
    const bool new_message = parsed && (!was_stopped || parsed->message != box_operation_->message);
    // A command this app did not send: a print's tool change, a macro, the box's own screen.
    const bool ran_alone = !job_.running() && ams_action_is_busy(job_.reported());
    if (parsed && (parsed->running || (was_stopped && parsed->elapsed < box_operation_->elapsed))) {
        box_stop_predates_dispatch_ = false;
    }
    box_operation_ = parsed;
    const bool running = box_operation_running_locked();
    system_info_.operation_phase = box_shown_step_locked();
    spdlog::debug("{} box.operation {} steps={} active={} revision={}", backend_log_tag(),
                  parsed ? (running ? "running" : "stopped") : "none",
                  parsed ? parsed->steps.size() : size_t{0}, parsed ? parsed->active_index : -1,
                  box_operation_revision_);

    const bool error_since_frame =
        box_error_lines_.load(std::memory_order_relaxed) != box_error_lines_at_frame_;
    if (running) {
        job_.mark_stopped(false);
        user_stop_text_.clear();
        box_error_lines_at_frame_ = box_error_lines_.load(std::memory_order_relaxed);
        // The step is still ahead in the last running frame (BoxUserStep). In a print, the stopped
        // frame can come after the script's answer.
        box_user_step_.reset();
        if (box_operation_->kind != cfs::BoxOperationKind::Unload) {
            for (size_t i = 0; i < box_operation_->steps.size(); ++i) {
                const cfs::BoxStepName name = box_operation_->steps[i];
                if ((name == cfs::BoxStepName::Pull || name == cfs::BoxStepName::Insert) &&
                    !box_operation_->done[i]) {
                    box_user_step_ = BoxUserStep{name, box_operation_->target};
                    break;
                }
            }
        }
    } else if (parsed) {
        // Stopped in a print: the module pauses the job and keeps the command on show with what
        // it needs until RESUME or the job's end.
        box_user_step_.reset();
        if (phase_fault_stands_locked()) {
            // The toolhead switch only guessed at why.
            clear_failure_locked();
        }
        if (new_message) {
            spdlog::info("{} box.operation stopped: {}", backend_log_tag(),
                         parsed->message.empty() ? "(no message)" : parsed->message);
        }
        if (!box_stop_predates_dispatch_ || !job_.running()) {
            job_.mark_stopped(true);
        }
    } else if (ran_alone) {
        // Outside a print a failure ends on null like a success, and only its `!!` line, sent
        // after the command ended, tells them apart. Warnings come before the last frame.
        if (box_user_step_ && !error_since_frame) {
            note_user_stop_locked();
            job_.mark_stopped(true);
        } else if (error_since_frame) {
            job_.mark_stopped(true);
        }
    }
    report_box_locked();
}

void AmsBackendCfs::note_user_stop_locked() {
    const BoxUserStep stop = *box_user_step_;
    box_user_step_.reset();
    // In a print the module pauses and states its own instruction (the stopped
    // frame); outside one an insert never stops, it times out with a `!!` error.
    if (stop.step != cfs::BoxStepName::Pull || job_holds_machine(last_lifecycle_)) {
        spdlog::info("{} box command stopped at its {} step", backend_log_tag(),
                     stop.step == cfs::BoxStepName::Pull ? "pull" : "insert");
        return;
    }
    // _stop_for_user outside a print: the External filament is released, and
    // selecting the slot again carries on once the user has pulled it out.
    const std::string label =
        stop.target >= 0 ? helix::ui::lane_label(lane_noun(), stop.target) : std::string{};
    std::string text =
        label.empty()
            ? std::string(
                  lv_tr("Pull the External filament out by hand, then load the slot again."))
            : fmt::format(fmt::runtime(
                              lv_tr("Pull the External filament out by hand, then load {} again.")),
                          label);
    spdlog::info("{} box change stopped for the user: {}", backend_log_tag(), text);
    user_stop_text_ = text;
    helix::Notice notice{helix::NoticeSeverity::WARNING, std::move(text), 10000};
    notice.keep_in_history = true;
    lifetime_.token().defer("AmsBackendCfs::user_stop_notice",
                            [notice]() { helix::publish_notice(notice); });
}

bool AmsBackendCfs::keeps_optimistic_slot_locked() const {
    // A box that reports its command also says when nothing is loaded. Only a load this app sent
    // keeps its slot, which the box does not name yet.
    if (box_operation_running_locked()) {
        return job_.running() && (box_operation_->kind == cfs::BoxOperationKind::Load ||
                                  box_operation_->kind == cfs::BoxOperationKind::Resume);
    }
    return system_info_.action == AmsAction::LOADING;
}

void AmsBackendCfs::drop_box_operation_locked() {
    box_operation_reported_.store(false, std::memory_order_relaxed);
    if (box_operation_) {
        ++box_operation_revision_;
    }
    box_operation_.reset();
    system_info_.operation_phase = -1;
    box_fault_.reset();
    acknowledged_box_fault_.reset();
    box_user_step_.reset();
    user_stop_text_.clear();
    if (!phase_fault_stands_locked()) {
        job_.clear_failure();
    }
    report_box_locked();
}

void AmsBackendCfs::on_filament_transition_locked(bool new_detected) {
    if (!job_.running()) {
        retire_resolved_phase_fault_locked(new_detected);
        spdlog::debug("[AMS CFS] Phase: filament {} -> {} (no active op)", last_filament_detected_,
                      new_detected);
        return;
    }
    if (last_filament_detected_ && !new_detected) {
        phase_tracker_.seen_filament_drop = true;
        spdlog::info("[AMS CFS] Phase: filament drop (cut completed)");
    } else if (!last_filament_detected_ && new_detected && phase_tracker_.seen_filament_drop) {
        phase_tracker_.seen_filament_rise = true;
        spdlog::info("[AMS CFS] Phase: filament rise after drop (swap feed complete)");
    } else if (!last_filament_detected_ && new_detected && !phase_tracker_.started_with_filament) {
        // Fresh-load case: filament arrives without a prior drop. Treat the
        // rise as the start of the post-feed phase.
        phase_tracker_.seen_filament_rise = true;
        spdlog::info("[AMS CFS] Phase: filament rise (fresh feed complete)");
    }
    // Promote a pending purge target (latched earlier when the target rose
    // before feed completed) once the rise actually happens.
    if (phase_tracker_.seen_filament_rise && phase_tracker_.pending_purge_target &&
        !phase_tracker_.seen_purge_signal) {
        phase_tracker_.seen_purge_signal = true;
        spdlog::info("[AMS CFS] Phase: purge promoted (pending target jump + feed complete)");
    }
    report_phase_locked();
}

void AmsBackendCfs::on_extruder_temp_change_locked(int new_temp_deci, int new_target_deci) {
    if (!job_.running())
        return;

    if (new_target_deci > 0 && new_temp_deci >= (new_target_deci - 50 /* 5°C deci */)) {
        if (!phase_tracker_.reached_target_once) {
            phase_tracker_.reached_target_once = true;
            phase_tracker_.baseline_target_deci = new_target_deci;
            spdlog::debug("[AMS CFS] Phase: reached target {}°C, baseline latched",
                          helix::temperature_rules::deci_to_degrees(new_target_deci));
        }
    }

    // More than 10 degrees above where heating ended. The K2 macro also raises the target early,
    // before the cut, so the jump counts only once new filament has arrived.
    if (phase_tracker_.reached_target_once && phase_tracker_.baseline_target_deci > 0 &&
        new_target_deci > phase_tracker_.baseline_target_deci + 100 /* 10°C deci */ &&
        !phase_tracker_.pending_purge_target) {
        phase_tracker_.pending_purge_target = true;
        spdlog::debug(
            "[AMS CFS] Phase: purge target jump latched (target {}°C > baseline {}°C + 10)",
            helix::temperature_rules::deci_to_degrees(new_target_deci),
            helix::temperature_rules::deci_to_degrees(phase_tracker_.baseline_target_deci));
    }
    if (phase_tracker_.pending_purge_target && phase_tracker_.seen_filament_rise &&
        !phase_tracker_.seen_purge_signal) {
        phase_tracker_.seen_purge_signal = true;
        spdlog::info("[AMS CFS] Phase: purge promoted (target jump + feed complete)");
    }

    report_phase_locked();
}

void AmsBackendCfs::report_phase_locked() {
    // A box that reports its own steps is the one source of the phase.
    if (!job_.running() || box_operation_running_locked()) {
        return;
    }
    AmsAction phase;
    if (phase_tracker_.seen_purge_signal) {
        phase = AmsAction::PURGING;
    } else if (phase_tracker_.started_with_filament && !phase_tracker_.seen_filament_drop) {
        // A swap or an unload, before the cutter trips.
        phase = AmsAction::CUTTING;
    } else if ((phase_tracker_.seen_filament_drop && !phase_tracker_.seen_filament_rise) ||
               phase_tracker_.intent == AmsAction::UNLOADING) {
        // An unload feeds nothing, so it stays one even when the filament started short of the
        // toolhead switch and never crosses it.
        phase = AmsAction::UNLOADING;
    } else {
        phase = AmsAction::LOADING;
    }
    if (job_.reported() != phase) {
        spdlog::info("[AMS CFS] Phase: {} -> {}", ams_action_to_string(job_.reported()),
                     ams_action_to_string(phase));
    }
    report_action_locked(phase);
}

AmsBackendCfs::PhaseVerdict AmsBackendCfs::verify_phase_outcome(AmsAction op, bool sensor_ever_read,
                                                                bool filament_at_end,
                                                                bool bypass_unload) {
    // Only a load and an unload promise anything about the nozzle.
    if (op != AmsAction::LOADING && op != AmsAction::UNLOADING) {
        return PhaseVerdict::Ok;
    }

    if (!sensor_ever_read) {
        return PhaseVerdict::Unverifiable;
    }

    if (op == AmsAction::LOADING && !filament_at_end) {
        return PhaseVerdict::LoadDidNotReachNozzle;
    }
    if (op == AmsAction::UNLOADING && filament_at_end) {
        // Filament is still at the switch by design; the manual-pull prompt ends the operation.
        if (bypass_unload) {
            return PhaseVerdict::Ok;
        }
        return PhaseVerdict::UnloadLeftFilament;
    }
    return PhaseVerdict::Ok;
}

std::string AmsBackendCfs::phase_verdict_message(PhaseVerdict verdict, bool spool_used_up) {
    switch (verdict) {
    case PhaseVerdict::LoadDidNotReachNozzle:
        // Name the observation (nothing at the nozzle) and the likely causes,
        // because the box reports nothing useful when it gives up this way.
        return TR_NOOP("The filament did not reach the nozzle. The CFS reported no error, but "
                       "the toolhead sensor still sees no filament. Check that the spool is "
                       "seated and the path is clear, then try again.");
    case PhaseVerdict::UnloadLeftFilament:
        // The box cannot pull back a tail that has left it. Two catalog keys, so
        // refresh_translated_texts() can word it again.
        if (spool_used_up) {
            return std::string(lv_tr("This spool ran out, so the CFS cannot pull the leftover "
                                     "filament back.")) +
                   " " +
                   lv_tr("Remove the leftover filament from the toolhead by hand before "
                         "loading another spool.");
        }
        return TR_NOOP("Filament is still at the nozzle after unloading. The cut or retract may "
                       "not have completed. Clear the toolhead before loading another spool.");
    case PhaseVerdict::Ok:
    case PhaseVerdict::Unverifiable:
        break;
    }
    return {};
}

bool AmsBackendCfs::phase_fault_resolved(PhaseVerdict verdict, bool filament_detected) {
    switch (verdict) {
    case PhaseVerdict::UnloadLeftFilament:
        return !filament_detected;
    case PhaseVerdict::LoadDidNotReachNozzle:
        return filament_detected;
    case PhaseVerdict::Ok:
    case PhaseVerdict::Unverifiable:
        break;
    }
    return false;
}

bool AmsBackendCfs::box_runout_needs_notice(int prev_useup, int useup, bool job_running,
                                            bool toolhead_has_filament) {
    // filament_useup is a sticky latch that reads 1 on an idle machine, so only
    // a fresh 0 -> 1 edge is a runout; the first reading (-1) is not.
    return prev_useup == 0 && useup == 1 && job_running && toolhead_has_filament;
}

void AmsBackendCfs::refresh_translated_texts() {
    AmsEngineBackend::refresh_translated_texts();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!phase_fault_stands_locked()) {
        return;
    }
    phase_fault_text_ = phase_verdict_message(phase_fault_, phase_fault_spool_used_up_);
    job_.reword_failure(phase_fault_text_);
    system_info_.operation_detail = phase_fault_text_;
}

bool AmsBackendCfs::phase_fault_stands_locked() const {
    return phase_fault_ != PhaseVerdict::Ok && job_.failure() == phase_fault_text_;
}

void AmsBackendCfs::retire_resolved_phase_fault_locked(bool filament_detected) {
    if (!phase_fault_stands_locked() || !phase_fault_resolved(phase_fault_, filament_detected)) {
        return;
    }
    spdlog::info("{} Toolhead sensor now reads {} - phase fault resolved, ERROR -> IDLE",
                 backend_log_tag(), filament_detected ? "filament" : "empty");
    clear_failure_locked();
}

bool AmsBackendCfs::can_clear_unaccounted_toolhead() const {
    return AmsBackend::can_clear_unaccounted_toolhead() &&
           macro_variant_ != CfsMacroVariant::Fork && flat_schema_verified();
}

int AmsBackendCfs::unaccounted_toolhead_clear_slot() const {
    return helix::ui::kExternalSpoolSlot;
}

std::optional<bool> AmsBackendCfs::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // null until the first reading, and forever on a printer without the switch.
    if (!filament_sensor_seen_) {
        return std::nullopt;
    }
    return last_filament_detected_ && system_info_.current_slot < 0;
}

std::optional<helix::ErrorEvent> AmsBackendCfs::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.action != AmsAction::ERROR || system_info_.operation_detail.empty()) {
        return std::nullopt;
    }
    // Only Reset CFS: it moves nothing and works cold, and there is usually no print to resume. The
    // firmware's BOX_TNN_RETRY_PROCESS may resume a paused print, so it is not offered.
    std::vector<helix::RecoveryAction> actions;
    if (const std::string clear = reset_gcode(macro_variant_); !clear.empty()) {
        actions.push_back({lv_tr("Reset CFS"), clear, "cfs::error_clear", "danger"});
    }
    std::string detail = lv_tr(system_info_.operation_detail.c_str());
    if (actions.empty()) {
        // No command clears the box's error: say what does.
        detail += "\n\n";
        detail += lv_tr("Fix the cause, then run the command again. A Klipper restart also clears "
                        "the error.");
    }
    return helix::make_ams_fault_event(helix::ErrorSource::CFS, lv_tr("Filament operation failed"),
                                       std::move(detail), std::move(actions));
}

bool AmsBackendCfs::job_end_clears_box_error(PrintState prev, PrintState now,
                                             bool box_fault_reported) {
    return box_fault_reported && job_holds_machine(prev) && !job_holds_machine(now);
}

bool AmsBackendCfs::is_box_fault_line(const std::string& raw_line) {
    if (!helix::is_bang_line(raw_line))
        return false;
    const auto env = helix::find_firmware_error_envelope(raw_line);
    return env && env->scheme == helix::FirmwareCodeScheme::ErrorTable &&
           helix::printer::is_box_fault_code(env->code);
}

void AmsBackendCfs::watch_print_lifecycle() {
    if (!api_ || !lv_is_initialized())
        return;
    auto& print = api_->printer_state().print_state();
    lv_subject_t* lifecycle = print.get_print_lifecycle_subject();
    // A backend started ahead of PrinterState's subjects has no lifecycle to watch.
    if (!helix::subject_is_live(lifecycle))
        return;
    last_lifecycle_ = print.get_print_lifecycle();
    print_lifecycle_observer_ = helix::ui::observe_print_lifecycle(
        lifecycle, this,
        [](AmsBackendCfs* self, PrintState now) { self->on_print_lifecycle_changed(now); },
        print.get_static_subjects_lifetime());
}

void AmsBackendCfs::on_print_lifecycle_changed(PrintState now) {
    const PrintState prev = last_lifecycle_;
    last_lifecycle_ = now;
    if (!job_holds_machine(now)) {
        tube_runout_warned_.clear();
    }
    if (!job_end_clears_box_error(prev, now, box_fault_reported_))
        return;
    const std::string clear = reset_gcode(macro_variant_);
    if (clear.empty())
        return;
    box_fault_reported_ = false;
    spdlog::info("{} Job ended after a box fault; clearing the latched box error",
                 backend_log_tag());
    execute_gcode(clear);
}

std::string AmsBackendCfs::reset_gcode(CfsMacroVariant variant) {
    return variant == CfsMacroVariant::Fork ? std::string{} : std::string{"BOX_ERROR_CLEAR"};
}

std::string AmsBackendCfs::recover_gcode(CfsMacroVariant variant) {
    // The other modules have no BOX_ERROR_RESUME_PROCESS; on a K1 it is an unknown command. RESUME
    // reaches the box's half of the recovery by itself (CREALITY_CFS_K1_INTERNALS.md).
    return variant == CfsMacroVariant::K2 ? "BOX_ERROR_RESUME_PROCESS" : "RESUME";
}

std::vector<helix::RecoveryAction> AmsBackendCfs::build_recovery_actions() const {
    // Caller holds mutex_.
    std::vector<helix::RecoveryAction> actions;

    // RESUME, not BOX_ERROR_RESUME_PROCESS: that one leaves the job paused, and RESUME runs it. The
    // next move extrudes, so the nozzle must be hot, and by now it has usually cooled.
    actions.push_back({lv_tr("Resume"), "RESUME", "cfs::resume", "primary",
                       /*needs_hot_nozzle=*/true});

    // For a box that latched an error or was disabled, where RESUME does nothing. Moves no
    // filament, so it works cold.
    if (const std::string clear = reset_gcode(macro_variant_); !clear.empty()) {
        actions.push_back({lv_tr("Reset CFS"), clear, "cfs::error_clear", "danger"});
    }
    return actions;
}

/// The global bay a box.py line names as "Box <n>, slot <m>" (both 1-based,
/// any case, like the matches that call it), or nullopt when the line names none.
static std::optional<int> flat_box_slot_named(std::string_view line) {
    const std::string lowered = helix::text_io::to_lower(line);
    const size_t at = lowered.find("box ");
    if (at == std::string::npos) {
        return std::nullopt;
    }
    std::string_view rest = std::string_view(lowered).substr(at + 4);
    const auto box = helix::text_io::scan_number<int>(rest);
    if (!box || rest.substr(0, 7) != ", slot ") {
        return std::nullopt;
    }
    rest.remove_prefix(7);
    const auto slot = helix::text_io::scan_number<int>(rest);
    if (!slot || *box < 1 || *slot < 1 || *slot > kBaysPerBox) {
        return std::nullopt;
    }
    return (*box - 1) * kBaysPerBox + (*slot - 1);
}

/// box.py's own runout as its status shows it: the clog detector stands down
/// (state "disabled" while enabled) and the tube's leftover may be counted.
static bool flat_runout_open(const nlohmann::json& state) {
    if (const auto* path = helix::json_util::find_object(state, "load_path")) {
        if (const auto* det = helix::json_util::find_object(*path, "clog_detection")) {
            if (helix::json_util::safe_bool(*det, "enabled", false) &&
                helix::json_util::safe_string(*det, "state") == "disabled") {
                return true;
            }
        }
    }
    const auto* runout = helix::json_util::find_object(state, "runout");
    return runout != nullptr &&
           helix::json_util::read_field<double>(*runout, "leftover_mm").has_value();
}

/// The bay box.py is feeding the print from, or nullopt while it tracks none.
static std::optional<int> flat_tracked_slot(const nlohmann::json& state) {
    const auto* path = helix::json_util::find_object(state, "load_path");
    if (path == nullptr || !helix::json_util::safe_bool(*path, "tracking_active", false)) {
        return std::nullopt;
    }
    const auto slot = helix::json_util::read_field<int>(*path, "source_slot");
    if (!slot || *slot < 0) {
        return std::nullopt;
    }
    return slot;
}

void AmsBackendCfs::watch_flat_runout_episode(const nlohmann::json& state) {
    const bool open = flat_runout_open(state);
    const bool was_open = std::exchange(flat_runout_open_, open);
    if (open || !was_open) {
        return;
    }
    // A runout box.py closes without tracking the bay any more is a tail that
    // ran out or became the external spool: the warning still holds.
    const auto slot = flat_tracked_slot(state);
    if (!slot) {
        return;
    }
    if (tube_runout_warned_.erase(*slot) == 0) {
        return;
    }
    const std::string label = helix::ui::lane_label(lane_noun(), *slot);
    spdlog::info("{} runout on {} cleared with the bay still feeding; clog detection resumes",
                 backend_log_tag(), label);
    helix::Notice notice{
        helix::NoticeSeverity::INFO,
        fmt::format(
            fmt::runtime(lv_tr("The CFS runout on {} cleared. Printing continues normally.")),
            label)};
    notice.keep_in_history = true;
    helix::publish_notice(notice);
}

std::optional<helix::ErrorEvent>
AmsBackendCfs::classify_error(const std::string& raw_line,
                              const helix::ClassifyContext& ctx) const {
    // The generic classifier decodes every key8xx code. The messages below come on the plain
    // response channel.
    if (helix::is_bang_line(raw_line)) {
        // A mark too many costs one BOX_ERROR_CLEAR at the end of the job.
        if (is_box_fault_line(raw_line)) {
            box_fault_reported_ = true;
        }
        if (raw_line.find("[BOX]") != std::string::npos) {
            box_error_lines_.fetch_add(1, std::memory_order_relaxed);
        }
        return std::nullopt;
    }

    // box.py prints on from the tube when a slot runs dry and says so only on the console: "[BOX]:
    // Box 1, slot 2 ran out. The print carries on with the filament left in the tube." A notice,
    // since the router shows every event as an error, and the line still reaches every other
    // reader.
    const std::string_view text = helix::strip_respond_info_prefix(raw_line);
    // motor_control.py's CALIBRATE_CUT_POS, from our routine or a console:
    // "Cut calibration saved cut_pos_x=-8.7000".
    if (text.rfind("Cut calibration saved cut_pos_x=", 0) == 0) {
        cut_position_saved_.store(true, std::memory_order_relaxed);
    }
    if (helix::text_io::contains_ignore_case(text, "Loading Box ")) {
        if (const auto loaded = flat_box_slot_named(text)) {
            tube_runout_warned_.erase(*loaded);
        }
    }
    if (ctx.is_printing && !ctx.is_paused) {
        if (helix::text_io::contains_ignore_case(text, "ran out") &&
            helix::text_io::contains_ignore_case(text, "carries on")) {
            const auto bay = flat_box_slot_named(text);
            // box.py repeats the line while the tube runs down: one warning a runout.
            if (!tube_runout_warned_.insert(bay.value_or(-1)).second) {
                return std::nullopt;
            }
            const std::string label = bay ? helix::ui::lane_label(lane_noun(), *bay) : "";
            spdlog::info("{} box ran out on {} mid-job; printing from the tube", backend_log_tag(),
                         label.empty() ? "?" : label);
            helix::Notice notice{
                helix::NoticeSeverity::WARNING,
                label.empty() ? std::string(lv_tr("The CFS ran out of filament. Printing "
                                                  "continues on what is left in the tube."))
                              : fmt::format(fmt::runtime(lv_tr("The CFS ran out of filament in {}. "
                                                               "Printing continues on what is left "
                                                               "in the tube.")),
                                            label),
                10000};
            notice.keep_in_history = true;
            helix::publish_notice(notice);
            return std::nullopt;
        }
    }

    // The box says this only from its runout handler, which Klipper runs after PAUSE. So the same
    // words typed into the console of an idle printer raise nothing.
    if (!ctx.is_paused) {
        return std::nullopt;
    }

    // Klipper's respond_info() emits "// <text>". Strip it for display; match on
    // the remainder so a firmware that drops the prefix still hits.
    std::string detail(helix::strip_respond_info_prefix(raw_line));

    // Fragments rather than whole sentences, so a reworded message still matches. All four literals
    // are from box_wrapper in the K1's V2.3.5.34 image.
    const bool no_matching_spool = helix::text_io::contains_ignore_case(detail, "identical suppl");
    // "no auto refill" shares no fragment with "disable material automatic refill".
    const bool refill_disabled =
        (helix::text_io::contains_ignore_case(detail, "automatic refill") &&
         helix::text_io::contains_ignore_case(detail, "disab")) ||
        helix::text_io::contains_ignore_case(detail, "no auto refill");
    // The slot has a matching group, but no member of it reports material: another cause than
    // no_matching_spool, with another fix.
    const bool no_tray_available =
        helix::text_io::contains_ignore_case(detail, "tray with ingredient");

    std::lock_guard<std::mutex> lock(mutex_);

    // For a wording none of these match: a line about refilling, on a paused job, with no filament
    // at the gate. Weaker evidence, so it shows the firmware's own words.
    const bool weak_refill_hint = !no_matching_spool && !refill_disabled && !no_tray_available &&
                                  helix::text_io::contains_ignore_case(detail, "refill") &&
                                  system_info_.filament_runout;

    if (!no_matching_spool && !refill_disabled && !no_tray_available && !weak_refill_hint) {
        return std::nullopt;
    }

    std::string message;
    if (no_matching_spool) {
        message = lv_tr("Filament ran out and the CFS found no matching spool to switch to. "
                        "Load a spool of the same material and color, then resume.");
    } else if (refill_disabled) {
        message = lv_tr("Filament ran out. Auto-Refill is off, so the CFS will not switch "
                        "spools on its own. Load filament, then resume.");
    } else if (no_tray_available) {
        message = lv_tr("Filament ran out. The CFS knows which spools match, but those slots "
                        "are empty. Load one of them, then resume.");
    } else {
        message = detail;
    }

    const char* reason = no_matching_spool   ? "no matching spool"
                         : refill_disabled   ? "auto-refill off"
                         : no_tray_available ? "matching slots empty"
                                             : "unrecognized wording";
    spdlog::warn("{} Runout: CFS declined to auto-refill ({}): {}", backend_log_tag(), reason,
                 detail);

    helix::ErrorEvent e = helix::make_ams_fault_event(
        helix::ErrorSource::CFS, lv_tr("Filament Runout"), message, build_recovery_actions());
    // The untranslated line, by which the router recognizes the same fault on another channel.
    e.raw_detail = detail;
    return e;
}

helix::printer::EndlessSpoolCapabilities AmsBackendCfs::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    // Until a frame states the bit, Off would be a guess. A unit being up does not mean it came.
    if (!endless_spool_enable_reported_) {
        return {.availability = EndlessSpoolAvailability::Available,
                .enabled = EndlessSpoolEnabled::Unknown,
                .editability = EndlessSpoolEditability::ReadOnly,
                .restriction = EndlessSpoolRestriction::NotReady};
    }

    // The box swaps only between identical spools, so with every group a single lane a runout stops
    // the print (#1391). A frame that never stated the groups proves nothing.
    EndlessSpoolEnabled enabled =
        system_info_.endless_spool_enabled ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off;
    // A flat module's swap plan covers the loaded spool alone.
    const bool loaded_only = flat_backup_edges_.has_value();
    // The fork's swap plan answers the same question for the loaded spool: an
    // empty chain means a runout now has nothing to swap to.
    const auto& edges = flat_backup_edges_;
    if (enabled == EndlessSpoolEnabled::On &&
        ((system_info_.endless_spool_groups_reported &&
          endless_spool_config_from_groups(system_info_.endless_spool_group_ids).empty()) ||
         (edges && endless_spool_config_from_edges(*edges).empty()))) {
        enabled = EndlessSpoolEnabled::OnWithoutBackup;
    }

    // The box takes an explicit on/off, except a flat module with no verified
    // dialect, where reject_if_flat_schema() refuses the setter.
    const bool switchable = flat_schema_verified();
    return {.availability = EndlessSpoolAvailability::Available,
            .enabled = enabled,
            .editability = EndlessSpoolEditability::ReadOnly,
            .restriction = EndlessSpoolRestriction::FirmwareManaged,
            .switchable = switchable,
            .backup_loaded_only = loaded_only};
}

AmsError AmsBackendCfs::apply_endless_spool_enabled(bool enabled) {
    if (auto err = reject_if_flat_schema("Endless Spool"); !err.success()) {
        return err;
    }
    // A setter: the handler reads ENABLE, and Creality's own master-server always sends it.
    const std::string setter = macro_variant_ == CfsMacroVariant::Fork
                                   ? "_BOX_SET_RUNOUT_SWAP ENABLE="
                                   : "BOX_ENABLE_AUTO_REFILL ENABLE=";
    // A send that ran, not one that went out: some dialects lack the command.
    return send_endless_spool_switch(setter + (enabled ? "1" : "0"),
                                     [this, enabled]() { record_auto_refill_sent(enabled); });
}

helix::printer::EndlessSpoolConfig AmsBackendCfs::get_endless_spool_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // A plan published while swapping is off backs nothing up.
    if (!system_info_.endless_spool_enabled || !flat_backup_edges_) {
        return {};
    }
    return endless_spool_config_from_edges(*flat_backup_edges_);
}

std::optional<int> AmsBackendCfs::runout_backup_for(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!system_info_.endless_spool_enabled || slot < 0) {
        return -1;
    }
    if (flat_backup_edges_) {
        return endless_spool_backup_for(endless_spool_config_from_edges(*flat_backup_edges_), slot);
    }
    if (!system_info_.endless_spool_groups_reported) {
        return std::nullopt;
    }
    // The box refills from a same_material-identical spool that is in its
    // slot: the first other loaded member of this slot's group.
    const auto& ids = system_info_.endless_spool_group_ids;
    if (static_cast<size_t>(slot) >= ids.size() || ids[static_cast<size_t>(slot)] < 0) {
        return -1;
    }
    const int group = ids[static_cast<size_t>(slot)];
    for (int other = 0; other < static_cast<int>(ids.size()); ++other) {
        if (other == slot || ids[static_cast<size_t>(other)] != group) {
            continue;
        }
        const SlotInfo* info = system_info_.get_slot_global(other);
        if (info && slot_status_reports_filament(info->status).value_or(false)) {
            return other;
        }
    }
    return -1;
}

bool AmsBackendCfs::firmware_lacks_slot_material(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (schema_ == CfsSchema::Flat || bays_without_material_.count(slot) == 0) {
        return false;
    }
    const auto record = helix::ams::lane_sources(lane_id(slot)).record;
    if (!record || !record->material || record->material->empty()) {
        return false;
    }
    // No code at all, a recycled base included, so no write will label the bay.
    return material_code_locked(*record->material, record->brand.value_or(std::string{}),
                                record->catalog_id.value_or(std::string{}))
        .empty();
}

void AmsBackendCfs::record_auto_refill_sent(bool enable) {
    // The box resends the bit only when it changes, so it never confirms a value it already held.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.endless_spool_enabled = enable;
        endless_spool_enable_reported_ = true;
    }
    emit_event(EVENT_STATE_CHANGED);
}

bool AmsBackendCfs::reports_firmware_tool_mapping() const {
    // A K1's status has no `map`, so waiting for one would strand a restore (#1270). The command
    // itself works there.
    return macro_variant_ != CfsMacroVariant::K1;
}

uint64_t AmsBackendCfs::firmware_tool_mapping_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return firmware_map_generation_;
}

namespace {

// What BOX_FIND_CUT_POS printed. Shared, so the WebSocket thread's handler outlives the backend.
struct CutterWatch {
    std::string found_line; // "Found cut position <axis>: <value>"
    std::string saved_line; // "SAVE_BOX_CFG ok: cut_pos_y=<value>"
};

std::atomic<int> s_gcode_watch_seq{0};

} // namespace

std::vector<helix::printer::DeviceSection> AmsBackendCfs::get_device_sections() const {
    using helix::printer::device_section;
    // Described by what the section holds on this firmware: Refresh RFID and
    // the link test are each offered only where the firmware supports them.
    std::vector<helix::printer::DeviceSection> sections = {
        device_section("maintenance", 0,
                       offers_rfid_refresh()    ? TR_NOOP("RFID and nozzle care")
                       : fork_box_links_.load() ? TR_NOOP("Nozzle and link care")
                                                : TR_NOOP("Nozzle care")),
    };
    if (macro_variant_ == CfsMacroVariant::K1) {
        sections.push_back(
            device_section("calibration", 1, TR_NOOP("Cutter and purge chute calibration")));
    } else {
        // Titled for the buttons that follow, which gate on the same two answers.
        const bool belts = can_tension_belts();
        const bool cutter = !cutter_calibration_gcode().empty();
        if (belts || cutter) {
            sections.push_back(device_section("calibration", 1,
                                              belts && cutter
                                                  ? TR_NOOP("Belt tension and cutter calibration")
                                              : belts ? TR_NOOP("Belt tension")
                                                      : TR_NOOP("Cutter position")));
        }
    }
    return sections;
}

std::vector<helix::printer::DeviceAction> AmsBackendCfs::get_device_actions() const {
    using DA = helix::printer::DeviceAction;
    std::vector<DA> actions;
    if (offers_rfid_refresh()) {
        actions.push_back(DA::button("refresh_rfid", "Refresh RFID", "maintenance", "",
                                     "Re-read spool RFID tags and remaining length"));
    }
    actions.push_back(DA::button("nozzle_clean", "Clean Nozzle", "maintenance", "",
                                 "Wipe nozzle on silicone cleaning strip")
                          .with_machine_motion());
    // Only the Fork's boxes[] says whether each box answered.
    if (fork_box_links_.load()) {
        actions.push_back(DA::button("comm_test", "Communication Test", "maintenance", "",
                                     "Test RS-485 link to CFS units"));
    }
    // Every calibration action moves the toolhead (the cutter and chute home it,
    // the K2 belt macro may), and only one calibration may run at a time.
    std::vector<DA> calibration;
    if (can_tension_belts()) {
        DA belts = DA::button("tension_belts", "Tension Belts", "calibration", "",
                              "Set the X and Y belts with the motorized tensioners")
                       .with_machine_motion();
        belts.guided_flow = "cfs_belt_tension";
        calibration.push_back(std::move(belts));
    }
    if (!cutter_calibration_gcode().empty()) {
        DA cutter = DA::button("calibrate_cutter", "Calibrate Cutter", "calibration", "",
                               "Home and sweep the cutter to re-find its position")
                        .with_machine_motion();
        cutter.guided_flow = "cfs_cutter";
        calibration.push_back(std::move(cutter));
    }
    if (macro_variant_ == CfsMacroVariant::K1) {
        DA chute = DA::button("calibrate_purge_chute", "Calibrate Purge Chute", "calibration", "",
                              "Guide the toolhead to the chute's extrude position")
                       .with_machine_motion();
        chute.guided_flow = "cfs_purge_chute";
        calibration.push_back(std::move(chute));
    }
    for (DA& a : calibration) {
        if (calibration_in_flight_) {
            a.enabled = false;
            a.disable_reason = TR_NOOP("Calibration in progress");
        }
        actions.push_back(std::move(a));
    }
    return actions;
}

AmsError AmsBackendCfs::do_execute_device_action(const std::string& action_id,
                                                 const std::any& value) {
    if (action_id == "refresh_rfid") {
        // Reads every connected unit's tags, which an insert does not (#1077). ADDR is the 1-based
        // unit, NUM a bit per bay.
        std::vector<int> unit_addrs;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (const auto& unit : system_info_.units) {
                if (unit.connected) {
                    unit_addrs.push_back(unit.unit_index + 1);
                }
            }
        }
        for (int addr : unit_addrs) {
            execute_gcode("BOX_INFO_REFRESH ADDR=" + std::to_string(addr) + " NUM=15");
        }
        // Re-query box state so the freshly-probed RFID/length values land in the
        // UI. The box module publishes the updated `box` object after the scan.
        query_box_state();
        return AmsErrorHelper::success();
    }

    if (action_id == "nozzle_clean") {
        return execute_gcode(macro_variant_ == CfsMacroVariant::Fork ? "NOZZLE_CLEAN"
                                                                     : "BOX_NOZZLE_CLEAN");
    }

    if (action_id == "comm_test") {
        return do_run_device_action(action_id, value, nullptr);
    }

    if (action_id == "calibrate_cutter") {
        return calibrate_cutter();
    }

    if (action_id == "tension_belts") {
        return tension_belts();
    }

    if (action_id == "calibrate_purge_chute") {
        // The overlay opens the guided flow instead of running this.
        return AmsErrorHelper::not_supported(
            "Purge chute calibration runs through the guided overlay");
    }

    return AmsErrorHelper::not_supported("Unknown action: " + action_id);
}

AmsError AmsBackendCfs::comm_test_verdict(const nlohmann::json& box_json) {
    namespace ju = helix::json_util;
    const auto not_ready = [] {
        return AmsError(AmsResult::WRONG_STATE, "CFS status not ready",
                        lv_tr("Communication test inconclusive"),
                        lv_tr("The printer has not read the CFS yet. Try again in a few seconds."));
    };
    const nlohmann::json* boxes = ju::find_array(box_json, "boxes");
    // Before the first poll boxes[] is empty and data_ready false; neither
    // says anything about the link yet.
    if (boxes == nullptr || !ju::safe_bool(box_json, "data_ready", false) ||
        !ju::safe_bool(box_json, "driver_ready", false)) {
        return not_ready();
    }
    std::vector<std::string> silent;
    int listed = 0;
    for (const auto& entry : *boxes) {
        const int address = entry.is_object() ? ju::safe_int(entry, "address", 0) : 0;
        if (address < 1) {
            continue;
        }
        ++listed;
        if (!ju::safe_bool(entry, "online", false)) {
            silent.push_back("CFS Unit " + std::to_string(address));
        }
    }
    if (listed == 0) {
        return AmsError(AmsResult::NOT_CONNECTED, "No CFS enumerated on the RS-485 bus",
                        lv_tr("Communication test failed"),
                        lv_tr("No CFS unit answered on the bus. Check the cable and power."));
    }
    if (!silent.empty()) {
        std::string names;
        for (const auto& name : silent) {
            names += names.empty() ? name : ", " + name;
        }
        return AmsError(
            AmsResult::NOT_CONNECTED, "Not answering: " + names, lv_tr("Communication test failed"),
            fmt::format(fmt::runtime(lv_tr("Not answering: {}. Check the cable and power.")),
                        names));
    }
    return AmsError(AmsResult::SUCCESS, "", lv_tr("Communication test passed"),
                    lv_tr("Every CFS unit on the bus answered."));
}

AmsError AmsBackendCfs::do_run_device_action(const std::string& action_id, const std::any& value,
                                             DeviceActionDone on_done) {
    if (action_id != "comm_test") {
        return AmsSubscriptionBackend::do_run_device_action(action_id, value, std::move(on_done));
    }
    if (!fork_box_links_.load()) {
        return AmsErrorHelper::not_supported("Communication test");
    }
    if (!client_) {
        return AmsErrorHelper::not_connected();
    }
    // A fresh read rather than the merged state: the answer must come from the
    // printer now, and no answer at all is a result of its own.
    const nlohmann::json params =
        helix::json_util::objects_params(helix::json_util::null_object({"box"}));
    auto done = std::make_shared<DeviceActionDone>(std::move(on_done));
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [token, done](const nlohmann::json& response) {
            const nlohmann::json* box =
                helix::json_util::find_path(response, "result", "status", "box");
            // The verdict translates its text, which only the main thread may do.
            token.defer("AmsBackendCfs::comm_test",
                        [done, box = box != nullptr ? *box : nlohmann::json()]() {
                            const AmsError verdict =
                                !box.is_null() ? comm_test_verdict(box)
                                               : AmsError(AmsResult::TIMEOUT, "Reply without box",
                                                          lv_tr("No answer from the CFS"),
                                                          lv_tr("The printer replied without CFS "
                                                                "status. Check that Klipper is "
                                                                "running."));
                            spdlog::info("[AMS CFS] Communication test: {} {}", verdict.user_msg,
                                         verdict.technical_msg);
                            if (*done) {
                                (*done)(verdict);
                            }
                        });
        },
        [token, done](const MoonrakerError& err) {
            token.defer("AmsBackendCfs::comm_test_failed", [done, message = err.message]() {
                const AmsError verdict(
                    AmsResult::TIMEOUT, "Communication test query failed: " + message,
                    lv_tr("No answer from the CFS"),
                    lv_tr("The printer did not reply. Check that Klipper is running."));
                spdlog::warn("[AMS CFS] {}", verdict.technical_msg);
                if (*done) {
                    (*done)(verdict);
                }
            });
        },
        kCommTestTimeoutMs, /*silent=*/true);
    return AmsErrorHelper::success();
}

// Calibration. The K1 flows are the stock screen's own, checked on a K1 Max with fw 2.3.5.33
// (#1282).

AmsError
AmsBackendCfs::calibrate_cutter(std::function<void(bool ok, const std::string& line)> on_result) {
    const std::string gcode = cutter_calibration_gcode();
    if (gcode.empty()) {
        return AmsErrorHelper::not_supported("Cutter calibration");
    }

    // The result comes on the response stream, not in the script's answer. The handler touches only
    // the shared watch, so it is safe on the WebSocket thread and after the backend is gone.
    auto watch = std::make_shared<CutterWatch>();
    std::string handler;
    if (client_) {
        handler = "helix_cfs_cutcal_" + std::to_string(++s_gcode_watch_seq);
        client_->register_method_callback(
            "notify_gcode_response", handler, [watch](const nlohmann::json& msg) {
                const auto params = msg.find("params");
                if (params == msg.end() || !params->is_array() || params->empty()) {
                    return;
                }
                const auto& first = (*params)[0];
                if (!first.is_string()) {
                    return;
                }
                const std::string line = first.get<std::string>();
                if (line.rfind("Found cut position", 0) == 0) {
                    watch->found_line = line;
                } else if (line.rfind("SAVE_BOX_CFG ok:", 0) == 0) {
                    watch->saved_line = line;
                }
            });
    }
    auto unregister = [client = client_, handler]() {
        if (client && !handler.empty()) {
            client->unregister_method_callback("notify_gcode_response", handler);
        }
    };

    const AmsError err = run_calibration_command(
        gcode, [on_result, watch, unregister](bool ok, const std::string& detail) {
            unregister();
            const std::string& line =
                !ok ? detail : (!watch->found_line.empty() ? watch->found_line : watch->saved_line);
            if (on_result) {
                on_result(ok, line);
            }
        });
    if (!err.success()) {
        // The send was refused outright; on_done will not fire to drop the
        // watch, so remove it here rather than leaking the handler.
        unregister();
    }
    return err;
}

AmsError
AmsBackendCfs::start_chute_calibration(std::function<void()> on_ready, ChuteStepFailed on_failed,
                                       std::shared_ptr<std::atomic<bool>> cancel_requested) {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute calibration is K1-stock only");
    }
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    if (calibration_in_flight_) {
        return AmsErrorHelper::busy("calibration");
    }
    auto token = lifetime_.token();
    // PREPARE having run is what makes leaving the flow require a re-park:
    // every failure leg re-sends Y_SAFE exactly when this is set.
    auto prepare_ran = std::make_shared<bool>(false);
    auto fail = [this, token, on_failed, prepare_ran, cancel_requested](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::chute_failed",
                    [this, token, on_failed, prepare_ran, cancel_requested, err]() {
                        calibration_in_flight_ = false;
                        if (*prepare_ran) {
                            repark_chute();
                        }
                        // A caller that has left has nothing to report into, and a later
                        // session on the same overlay must not read this as its own.
                        if (on_failed && !(cancel_requested && cancel_requested->load())) {
                            on_failed(err);
                        }
                    });
    };
    // A print can start during either step, from another client. It owns the
    // machine from then on, so the chain ends without another move.
    auto print_took_over = [this, fail]() {
        const AmsError refusal = refuse_motion_if_printing();
        if (refusal.success()) {
            return false;
        }
        MoonrakerError err;
        err.message = refusal.user_msg;
        fail(err);
        return true;
    };
    // A full home of about 55 s, then PREPARE, which parks Y and extrudes. Each step checks whether
    // the user has left.
    const AmsError err = execute_gcode(
        "BOX_CUSTOM_COMMAND CMD=XYZ_ZERO",
        [this, on_ready = std::move(on_ready), cancel_requested, prepare_ran, fail,
         print_took_over]() {
            if (cancel_requested && cancel_requested->load()) {
                // Cancelled during the home: the head sits at the homed origin
                // and PREPARE never ran, so there is nothing to unwind.
                calibration_in_flight_ = false;
                return;
            }
            if (print_took_over()) {
                return;
            }
            *prepare_ran = true;
            execute_gcode(
                "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_PREPARE",
                [this, on_ready, cancel_requested, print_took_over]() {
                    if (cancel_requested && cancel_requested->load()) {
                        // Cancelled while PREPARE ran: the caller is gone, so
                        // the backend re-parks itself.
                        calibration_in_flight_ = false;
                        repark_chute();
                        return;
                    }
                    if (print_took_over()) {
                        return;
                    }
                    calibration_in_flight_ = false;
                    if (on_ready) {
                        on_ready();
                    }
                },
                fail);
        },
        fail);
    if (err.success()) {
        calibration_in_flight_ = true;
    }
    return err;
}

AmsError AmsBackendCfs::jog_chute_axis(char axis, float delta_mm) {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute jog is K1-stock only");
    }
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    // The stock screen's own form. M400 makes the answer wait for the move.
    const std::string script =
        fmt::format("SAVE_GCODE_STATE NAME=myMoveState\n G91\n G0 {}{:.3f} F3000\n M400\n"
                    " RESTORE_GCODE_STATE NAME=myMoveState",
                    axis, delta_mm);
    return execute_gcode(script);
}

AmsError AmsBackendCfs::jog_chute_x(float delta_mm) {
    return jog_chute_axis('X', delta_mm);
}

AmsError AmsBackendCfs::jog_chute_y(float delta_mm) {
    return jog_chute_axis('Y', delta_mm);
}

AmsError AmsBackendCfs::save_chute_position(std::function<void()> on_saved,
                                            ChuteSaveFailed on_failed) {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute save is K1-stock only");
    }
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    // SAVE_POS writes the live position whatever it is, and one read without
    // homing (idle timeout, M84) means nothing as a chute position.
    const PrinterState& printer = api_->printer_state();
    if (!helix::axis_is_homed(printer, helix::Axis::X) ||
        !helix::axis_is_homed(printer, helix::Axis::Y)) {
        return AmsError(AmsResult::WRONG_STATE, "Chute save refused: toolhead not homed",
                        lv_tr("Toolhead lost homing"), lv_tr("Start the calibration again"));
    }
    // The firmware reports the pair it wrote on the response stream; watched as in
    // calibrate_cutter().
    auto watch = std::make_shared<std::string>();
    std::string handler;
    if (client_) {
        handler = "helix_cfs_chutesave_" + std::to_string(++s_gcode_watch_seq);
        client_->register_method_callback(
            "notify_gcode_response", handler, [watch](const nlohmann::json& msg) {
                const auto params = msg.find("params");
                if (params == msg.end() || !params->is_array() || params->empty()) {
                    return;
                }
                const auto& first = (*params)[0];
                if (!first.is_string()) {
                    return;
                }
                const std::string line = first.get<std::string>();
                if (line.rfind("cmd_save_extrude_pos", 0) == 0 ||
                    line.rfind("SAVE_BOX_CFG ok: extrude_pos", 0) == 0) {
                    *watch = line;
                }
            });
    }
    auto unregister = [client = client_, handler]() {
        if (client && !handler.empty()) {
            client->unregister_method_callback("notify_gcode_response", handler);
        }
    };

    auto token = lifetime_.token();
    // The park after a save: its failure is reported without another attempt.
    // The save itself went through, so the pair it wrote is still the answer.
    auto park_failed = [this, token, on_failed, watch, unregister](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::chute_park_failed",
                    [this, on_failed, watch, unregister, err]() {
                        unregister();
                        last_chute_save_line_ = *watch;
                        if (on_failed) {
                            on_failed(err, /*position_saved=*/true);
                        }
                    });
    };
    // The firmware saves the live position; no coordinate is sent. Only ever after PREPARE, so a
    // failure re-parks too.
    auto fail = [this, token, on_failed = std::move(on_failed),
                 unregister](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::chute_save_failed",
                    [this, token, on_failed, unregister, err]() {
                        unregister();
                        repark_chute();
                        if (on_failed) {
                            on_failed(err, /*position_saved=*/false);
                        }
                    });
    };
    const AmsError err = execute_gcode(
        "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS",
        [this, on_saved = std::move(on_saved), watch, unregister, park_failed]() {
            auto finish = [this, on_saved, watch, unregister]() {
                unregister();
                last_chute_save_line_ = *watch;
                if (on_saved)
                    on_saved();
            };
            if (!refuse_motion_if_printing().success()) {
                finish();
                return;
            }
            execute_gcode("BOX_CUSTOM_COMMAND CMD=Y_SAFE", finish, park_failed);
        },
        fail);
    if (!err.success()) {
        // The send was refused outright; nothing will fire the callbacks that
        // own the watch, so drop it here rather than leaking the handler.
        unregister();
    }
    return err;
}

bool AmsBackendCfs::last_chute_saved_position(double& x_mm, double& y_mm) const {
    return parse_chute_save_line(last_chute_save_line_, x_mm, y_mm);
}

bool AmsBackendCfs::parse_chute_save_line(const std::string& line, double& x_mm, double& y_mm) {
    namespace tio = helix::text_io;
    // Two firmware spellings; each yields both coordinates or neither.
    const auto read_pair =
        [&line](std::string_view head,
                std::string_view mid) -> std::optional<std::pair<double, double>> {
        std::string_view rest = line;
        if (!tio::consume_literal(rest, head)) {
            return std::nullopt;
        }
        const auto x = tio::scan_number<double>(rest);
        if (!x || !tio::consume_literal(rest, mid)) {
            return std::nullopt;
        }
        const auto y = tio::scan_number<double>(rest);
        if (!y) {
            return std::nullopt;
        }
        return std::make_pair(*x, *y);
    };
    auto pair = read_pair("cmd_save_extrude_pos x=", " y=");
    if (!pair) {
        pair = read_pair("SAVE_BOX_CFG ok: extrude_pos_x=", ",extrude_pos_y=");
    }
    if (!pair) {
        return false;
    }
    x_mm = pair->first;
    y_mm = pair->second;
    return true;
}

bool AmsBackendCfs::parse_cut_found_line(const std::string& line, char& axis, double& value_mm) {
    namespace tio = helix::text_io;
    std::string_view rest = line;
    if (!tio::consume_literal(rest, "Found cut position ") || rest.empty()) {
        return false;
    }
    const char found_axis = rest.front();
    rest.remove_prefix(1);
    if (!tio::consume_literal(rest, ": ")) {
        return false;
    }
    const auto value = tio::scan_number<double>(rest);
    if (!value) {
        return false;
    }
    axis = found_axis;
    value_mm = *value;
    return true;
}

AmsError AmsBackendCfs::exit_chute_calibration() {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute exit is K1-stock only");
    }
    // The cancel/back path from PREPARE onward. Before PREPARE the toolhead
    // is either unhomed or still parked, so the caller sends nothing.
    return repark_chute();
}

AmsError AmsBackendCfs::repark_chute() {
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    return execute_gcode("BOX_CUSTOM_COMMAND CMD=Y_SAFE");
}

std::map<int, int>
AmsBackendCfs::collect_insert_probes_locked(const std::vector<cfs::BayVender>& bays) {
    std::map<int, int> probes;
    // Stock dialect only. The flat/Fork modules define their own command set
    // and were never observed to expose BOX_GET_RFID.
    if (schema_ == CfsSchema::Flat)
        return probes;

    for (const auto& [unit, bay, vender] : bays) {
        const int global_idx = (unit - 1) * cfs::kBaysPerBox + bay;
        const bool occupied = !is_vender_sentinel(vender);
        bay_tag_resolved_[global_idx] = occupied && vender != "unknown";

        // The first look at a bay is no insert, or every start would probe every spool.
        auto prev = bay_occupied_.find(global_idx);
        const bool first_sighting = prev == bay_occupied_.end();
        const bool was_occupied = !first_sighting && prev->second;
        bay_occupied_[global_idx] = occupied;

        if (first_sighting || !occupied || was_occupied)
            continue;

        // A bay with a material code is probed too: the code latches, so it may be the last
        // spool's.
        probes[unit] |= (1 << bay);
    }
    return probes;
}

namespace {

/// The color a frame states about a bay, as evidence or absent.
std::optional<uint32_t> stated_color(uint32_t color_rgb) {
    return helix::ams::is_declarable_color(color_rgb) ? std::optional<uint32_t>{color_rgb}
                                                      : std::nullopt;
}

} // namespace

bool AmsBackendCfs::check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                               const std::string& observed_uid,
                                               bool edit_in_flight) {
    // A baseline from the other schema can only be compared by color. The same color, or none,
    // makes this a first reading; another color is a swap.
    if (const auto base = rfid_tracker_.baseline(slot_index)) {
        const auto base_schema = fingerprint_schema(*base);
        const std::string base_rgb = fingerprint_rgb(*base);
        const std::string observed_rgb = fingerprint_rgb(observed_uid);
        const bool color_moved =
            !base_rgb.empty() && !observed_rgb.empty() && base_rgb != observed_rgb;
        if (base_schema && *base_schema != schema_ && fingerprint_schema(observed_uid) == schema_ &&
            !color_moved) {
            spdlog::info("{} Slot {} fingerprint {} is from the other box schema, "
                         "re-baselining on {}",
                         backend_log_tag(), slot_index, *base, observed_uid);
            rfid_tracker_.forget_baseline(slot_index);
        }
    }

    std::string old_uid;
    const auto event = rfid_tracker_.observe(slot_index, observed_uid, &old_uid);

    // Confirmed by the box reporting exactly what was written. A later edit replaces the
    // expectation.
    bool write_unconfirmed = false;
    if (const auto it = unconfirmed_writes_.find(slot_index); it != unconfirmed_writes_.end()) {
        const bool confirmed = observed_uid == it->second.uid;
        write_unconfirmed = confirmed || std::chrono::steady_clock::now() < it->second.deadline;
        if (confirmed || !write_unconfirmed) {
            unconfirmed_writes_.erase(it);
        }
    }

    switch (event) {
    case helix::ams::FingerprintEvent::NoSignal:
        // No RFID tag / sentinel material_type / sentinel color_value, or the
        // slot wasn't in this incremental update. Baseline untouched, no clear.
        return false;

    case helix::ams::FingerprintEvent::Baseline:
        spdlog::debug("{} Slot {} baseline RFID fingerprint: {}", backend_log_tag(), slot_index,
                      observed_uid);
        return false;

    case helix::ams::FingerprintEvent::Unchanged:
        return false;

    case helix::ams::FingerprintEvent::Changed:
        break;
    }

    if (edit_in_flight || write_unconfirmed) {
        // Our own edit coming back. The baseline has moved on, so the next real swap still shows.
        spdlog::debug("{} Slot {} RFID fingerprint {} -> {} with an edit unconfirmed - "
                      "override retained",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    if (overrides_.count(slot_index) == 0) {
        spdlog::debug("{} Slot {} RFID fingerprint changed {} -> {} (no override to clear)",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    spdlog::info("{} Slot {} RFID fingerprint changed {} -> {}, clearing override "
                 "(physical spool swap detected)",
                 backend_log_tag(), slot_index, old_uid, observed_uid);

    clear_override_locked(slot_index, &slot);
    return true;
}

bool AmsBackendCfs::clear_stale_override_on_removal_locked(SlotInfo& slot, int slot_index) {
    if (slot.status != SlotStatus::EMPTY)
        return false;

    auto it = overrides_.find(slot_index);
    if (it == overrides_.end())
        return false;

    const auto& o = it->second;

    // The mirror writes only color and material, so anything else is the user's and stays through
    // an empty bay. catalog_id counts by itself: a Generic product has no brand.
    if (!o.brand.empty() || !o.spool_name.empty() || has_tracked_spool(o) ||
        o.spoolman_vendor_id != 0 || !o.catalog_id.empty() || !o.product_name.empty()) {
        return false;
    }

    // What is left describes a spool that is gone, and OrcaSlicer would go on reading it.
    spdlog::info("{} Slot {} reads EMPTY — clearing auto-mirrored override for the removed spool",
                 backend_log_tag(), slot_index);
    clear_override_locked(slot_index, &slot);
    return true;
}

bool AmsBackendCfs::judge_insert_locked(SlotInfo& slot, int slot_index,
                                        const std::optional<helix::ams::SpoolEvidence>& before,
                                        const helix::ams::SpoolEvidence& after) {
    switch (helix::ams::classify_insert(before, after)) {
    case helix::ams::InsertVerdict::DifferentSpool:
        spdlog::info("{} Slot {} insert carries a different spool's reading - dropping what "
                     "described the previous one",
                     backend_log_tag(), slot_index);
        clear_override_locked(slot_index, &slot);
        return true;
    case helix::ams::InsertVerdict::NoEvidence:
        offer_same_spool(slot_index);
        return false;
    case helix::ams::InsertVerdict::SameSpool:
        break;
    }
    return false;
}

bool AmsBackendCfs::insert_probe_deferred_locked(int slot_index) const {
    const auto it = deferred_probes_.find(slot_index / 4 + 1);
    return it != deferred_probes_.end() && (it->second & (1 << (slot_index % 4))) != 0;
}

bool AmsBackendCfs::note_insert_edge_locked(SlotInfo& slot, int slot_index) {
    const auto present = slot_status_reports_filament(slot.status);
    if (!present.has_value()) {
        return false;
    }

    // What this frame states about the seated spool.
    helix::ams::SpoolEvidence after;
    after.material = slot.material;
    after.color_rgb = stated_color(slot.color_rgb);
    after.tag_read_complete = !after.material.empty() || after.color_rgb.has_value();

    const bool put_in = spool_put_in_locked(slot_index, present);
    // Filed at the first look only; the readings after it are filed where they are judged. A
    // removal leaves it, so the next spool is compared with the one just pulled.
    std::optional<helix::ams::SpoolEvidence>& filed =
        bay_evidence_.try_emplace(slot_index, *present ? std::optional(after) : std::nullopt)
            .first->second;
    if (!*present) {
        pending_inserts_.erase(slot_index); // nothing in the bay to ask about
        return false;
    }
    if (!put_in) {
        return judge_pending_insert_locked(slot, slot_index, after);
    }
    if (schema_ == CfsSchema::Flat) {
        // The fork states each bay's identity fresh every frame, so this frame is the reading.
        return judge_insert_locked(slot, slot_index, std::exchange(filed, after), after);
    }
    // The stock arrays latch: this frame still states the pulled spool's color and material, so
    // the verdict waits for the RFID probe's answer.
    pending_inserts_[slot_index] = PendingInsert{filed, slot.material, after.color_rgb, 0};
    return false;
}

bool AmsBackendCfs::judge_pending_insert_locked(SlotInfo& slot, int slot_index,
                                                const helix::ams::SpoolEvidence& stated) {
    const auto it = pending_inserts_.find(slot_index);
    if (it == pending_inserts_.end()) {
        return false;
    }
    const PendingInsert pending = it->second;
    if (slot.material != pending.edge_material || stated.color_rgb != pending.edge_color) {
        // A statement different from the latched one is the probe's answer.
        pending_inserts_.erase(it);
        bay_evidence_[slot_index] = stated;
        return judge_insert_locked(slot, slot_index, pending.before, stated);
    }
    if (insert_probe_deferred_locked(slot_index)) {
        it->second.quiet_frames = 0; // the probe has not gone out, so its wait has not begun
        return false;
    }
    if (++it->second.quiet_frames < kInsertProbeWaitFrames) {
        return false;
    }
    pending_inserts_.erase(it);
    // A vender past "unknown" is the reader having finished with this spool, so the unchanged
    // values are its own. Otherwise they still describe the pulled one and say nothing.
    helix::ams::SpoolEvidence reread;
    if (bay_tag_resolved_[slot_index]) {
        reread = stated;
        reread.tag_read_complete = true;
    }
    return judge_insert_locked(slot, slot_index, pending.before, reread);
}

void AmsBackendCfs::update_runout_episode_locked() {
    const bool tripped = system_info_.filament_runout;
    const int previous = runout_latch_seen_;
    runout_latch_seen_ = tripped ? 1 : 0;

    if (!tripped) {
        // Filament is back at the gate, so what empties the bay next is an unload.
        if (runout_lane_ >= 0) {
            spdlog::debug("{} runout latch cleared - episode for slot {} ended without a strip",
                          backend_log_tag(), runout_lane_);
            runout_lane_ = -1;
        }
        return;
    }

    // Only a rise seen here: a session that starts tripped does not know which lane it was.
    if (previous != 0) {
        return;
    }

    // Now, because the active lane is gone by the time the spool is pulled. -2 is not a bay.
    runout_lane_ = system_info_.current_slot;
    if (runout_lane_ >= 0) {
        spdlog::info("{} runout observed on slot {} - its Spoolman link will be dropped once "
                     "the bay reads empty",
                     backend_log_tag(), runout_lane_);
    } else {
        spdlog::debug("{} runout observed with no active lane reported - no episode captured",
                      backend_log_tag());
        runout_lane_ = -1;
    }
}

void AmsBackendCfs::strip_spoolman_link_on_runout_locked(SlotInfo& slot, int slot_index) {
    if (runout_lane_ != slot_index || slot.status != SlotStatus::EMPTY) {
        return;
    }
    auto it = overrides_.find(slot_index);
    if (it == overrides_.end()) {
        return;
    }
    auto& o = it->second;
    if (!has_tracked_spool(o) && o.spoolman_vendor_id == 0) {
        // No remembered link on this lane; the episode stays armed in case a
        // link appears before the latch clears.
        return;
    }

    const LinkedSpool old_link = spool_link_of(o);
    note_local_link_dropped_locked(slot_index);
    // Only the link: the rest describes the lane, and the next spool may well be the same.
    set_spool_link(o, LinkedSpool{});
    o.spoolman_filament_id = 0;
    o.spoolman_vendor_id = 0;
    o.spoolman_orca_filament_id.clear();

    // On the live slot too; the retraction below keeps the next overlay from putting it back.
    set_spool_link(slot, LinkedSpool{});
    slot.spoolman_filament_id = 0;
    slot.spoolman_vendor_id = 0;
    slot.spoolman_orca_filament_id.clear();

    // Either of the lane's declaring sources can hold the id.
    helix::ams::retract_lane_declarations(lane_id(slot_index), [](helix::ams::Observation& kept) {
        kept.spoolman_id.reset();
        kept.local_spool_id.reset();
        kept.spoolman_filament_id.reset();
        kept.spoolman_vendor_id.reset();
        kept.spoolman_orca_filament_id.reset();
    });

    spdlog::info("{} slot {} reads empty after a confirmed runout - dropping the remembered "
                 "spool link (Spoolman {}, registry {}), keeping identity",
                 backend_log_tag(), slot_index, old_link.spoolman_id, old_link.local_spool_id);

    if (override_store_) {
        // A save, since a clear would delete what must stay. The callback must not touch the
        // backend, which the store may outlive.
        const std::string tag = backend_log_tag();
        override_store_->save_async(slot_index, o, [tag, slot_index](bool ok, std::string err) {
            if (!ok) {
                spdlog::warn("{} save_async failed for slot {}: {}", tag, slot_index, err);
            }
        });
    }

    // One link per runout: the latch may stay set after the bay has a new spool.
    runout_lane_ = -1;
}

void AmsBackendCfs::clear_slot_override(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* slot = system_info_.get_slot_global(slot_index);
        if (!slot || system_info_.slot_absent(slot_index)) {
            spdlog::warn("{} clear_slot_override: no bay at global index {}", backend_log_tag(),
                         slot_index);
            return;
        }
        spdlog::info("{} Slot {} override cleared by user request", backend_log_tag(), slot_index);
        clear_override_locked(slot_index, slot);
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

} // namespace helix::printer

#endif // HELIX_HAS_CFS
