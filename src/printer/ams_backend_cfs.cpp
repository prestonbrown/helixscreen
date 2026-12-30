// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

#include "ams_backend_cfs.h"

#include "ui_error_reporting.h"
#include "ui_insert_notice.h"
#include "ui_temperature_utils.h"
#include "ui_toast_manager.h"
#include "ui_update_queue.h"

#include "ams_bypass_policy.h"
#include "ams_device_sections.h"
#include "ams_fault_event.h"
#include "ams_tool_map_sync.h"
#include "cfs_status_parse.h"
#include "filament_catalog.h"
#include "filament_op_dispatch.h" // kExternalSpoolSlot — the shared bypass sentinel
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "firmware_error_envelope.h"
#include "gcode_response_lines.h"
#include "json_utils.h"
#include "klipper_error_table.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "macro_param_cache.h"
#include "moonraker_error.h"
#include "observer_factory.h"
#include "post_op_cooldown_manager.h"
#include "print_lifecycle_state.h" // PrintState, job_holds_machine
#include "printer_detector.h"
#include "printer_discovery.h"
#include "printer_state.h" // get_print_lifecycle_subject: the insert-probe gate
#include "text_io.h"
#include "toolhead_homing.h"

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

std::string CfsMaterialDb::strip_code(const std::string& code) {
    if (code == "-1" || code == "None" || code.empty())
        return "";
    // Firmware reports material_type as a 6-char code: one prefix digit
    // (brand class — '1' Creality on K2, '0' Generic on K1) + the 5-char
    // catalog id. The K1 half of the rule comes from the #968 reporter dumps
    // (tn_data.json "000003" resolves to catalog id "00003" = Generic PETG,
    // "000001" = Generic PLA); the original K2-only '1' strip silently failed
    // to resolve every K1 code. Catalog ids are always 5 chars, so any 6-char
    // report is prefixed by construction.
    if (code.size() == 6)
        return code.substr(1);
    return code;
}

uint32_t CfsMaterialDb::parse_color(const std::string& color_str) {
    if (color_str == "-1" || color_str == "None")
        return kDefaultColor;
    // Creality's leading-zero "0RRGGBB" is this firmware's own spelling and is
    // owned here; what is left is ordinary hex, which helix::ams::read_lane_color
    // reads by the same grammar as every other lane-shaped producer. A value
    // carrying anything but a colour is refused whole rather than read up to its
    // first bad character, so a trailing-garbage field renders as "no colour"
    // instead of a plausible wrong one.
    std::string hex = color_str;
    if (hex.size() == 7 && hex[0] == '0')
        hex = hex.substr(1);
    const auto reading = helix::ams::read_lane_color(hex);
    return reading.kind == helix::ams::ColorReadingKind::Observed ? reading.rgb : kDefaultColor;
}

std::string CfsMaterialDb::slot_to_tnn(int global_index) {
    if (global_index < 0 || global_index > 15)
        return "";
    int unit = global_index / 4 + 1;
    int slot = global_index % 4;
    char letter = 'A' + static_cast<char>(slot);
    return "T" + std::to_string(unit) + letter;
}

int CfsMaterialDb::tnn_to_slot(const std::string& tnn) {
    if (tnn.size() != 3 || tnn[0] != 'T')
        return -1;
    int unit = tnn[1] - '0';
    int slot = tnn[2] - 'A';
    if (unit < 1 || unit > 4 || slot < 0 || slot > 3)
        return -1;
    return (unit - 1) * 4 + slot;
}

// --- CFS Error Decoder ---

namespace {

/// True when a per-slot `vender` string carries no occupancy signal. The box
/// reports one of these for an empty bay; `"none"` (lowercase) is also the
/// synthetic default when the array is short. A REAL vendor name or the
/// present-but-unresolved `"unknown"` marker are NOT sentinels — both mean a
/// spool is seated. Kept in one place so every comparison site stays in sync.
bool is_vender_sentinel(const std::string& v) {
    return v.empty() || v == "none" || v == "None" || v == "-1";
}

/// True when a raw per-slot `material_type` string carries no RFID payload,
/// i.e. the reader has no tag data for this bay. Adds `"unknown"` to the
/// vender sentinel set: for `material_type` "unknown" means the reader has
/// nothing for this bay, whereas for `vender` it means a tag IS seated but its
/// vendor didn't resolve. That asymmetry is real hardware behavior, not an
/// inconsistency — see prestonbrown/helixscreen#1077 and the presence rule in
/// parse_box_status.
///
/// Deliberately NOT applied to `color_value`: that field is user-writable
/// (push_slot_identity_to_firmware / the stock LCD both issue
/// BOX_MODIFY_TN_DATA PART=color_value) and reads a real color on untagged
/// bays, so it cannot distinguish a tagged bay from an untagged one.
/// `material_type` IS user-writable now too (same command, PART=material_type,
/// #968) — but only ever with a code the firmware itself previously reported,
/// so a non-sentinel value still means "either a tag was read or the user
/// labeled this bay". That second case is carried by `vender`, which reports
/// occupancy for any seated spool independently of what the RFID fields say.
/// A tagged bay's `vender` entry: the tag's whole record, 40 alphanumeric
/// characters (printer-research/CREALITY_CFS_K2_INTERNALS.md § "RFID tags").
constexpr std::size_t kTagRecordLength = 40;
/// The supplier field, chars 6-9 of the record.
constexpr std::size_t kTagSupplierOffset = 5;
constexpr std::size_t kTagSupplierLength = 4;
constexpr std::string_view kCrealitySupplierCode = "0276";
/// The serial field, chars 29-34 of the record.
constexpr std::size_t kTagSerialOffset = 28;
constexpr std::size_t kTagSerialLength = 6;
/// Creality's factory serial, which every stock spool carries.
constexpr int kFactoryTagSerial = 1;

bool is_tag_record(std::string_view v) {
    return v.size() == kTagRecordLength &&
           std::all_of(v.begin(), v.end(), [](unsigned char c) { return std::isalnum(c) != 0; });
}

bool is_material_code_sentinel(const std::string& v) {
    return v.empty() || v == "none" || v == "None" || v == "-1" || v == "unknown";
}

/// The exclusive upper bound every slot-index check uses: the attached unit
/// count once a unit-bearing frame has been parsed, the TNN alphabet (4
/// units × 4 bays) until then. total_slots is 0 until the first such frame
/// commits it, and that 0 means the box size is UNKNOWN, not "no bays" — the
/// print-start mapping restore fires on klippy READY, unordered against the
/// first box frame, and its recovery record is deleted when a send is
/// refused, so the pre-frame window stays permissive.
int slot_index_ceiling(int total_slots) {
    return total_slots > 0 ? total_slots : 16;
}

/// Bays per CFS box. Both firmwares number a bay (box address - 1) * 4 + local.
constexpr int kBaysPerBox = 4;

/// Order @p info's units by address and stand an absent unit in for every
/// address below the highest one that reported nothing, so a bay's global
/// index stays its firmware slot number whichever boxes are on the bus, and
/// state keyed by it stays on that bay. total_slots becomes the index span.
void reserve_address_gaps(AmsSystemInfo& info) {
    std::sort(info.units.begin(), info.units.end(), [](const AmsUnit& a, const AmsUnit& b) {
        return a.first_slot_global_index < b.first_slot_global_index;
    });
    std::vector<AmsUnit> units;
    for (auto& unit : info.units) {
        for (int address = static_cast<int>(units.size()); address < unit.unit_index; ++address) {
            AmsUnit gap;
            gap.unit_index = address;
            gap.name = "T" + std::to_string(address + 1);
            gap.display_name = "CFS Unit " + std::to_string(address + 1);
            gap.slot_count = kBaysPerBox;
            gap.first_slot_global_index = address * kBaysPerBox;
            gap.topology = PathTopology::HUB;
            gap.absent = true;
            for (int local = 0; local < kBaysPerBox; ++local) {
                SlotInfo bay;
                bay.slot_index = local;
                bay.global_index = gap.first_slot_global_index + local;
                bay.status = SlotStatus::EMPTY;
                gap.slots.push_back(std::move(bay));
            }
            units.push_back(std::move(gap));
        }
        units.push_back(std::move(unit));
    }
    info.units = std::move(units);
    info.total_slots = info.units.empty() ? 0
                                          : info.units.back().first_slot_global_index +
                                                info.units.back().slot_count;
}

/// No tool routes through an absent unit's bay: the box is not there to feed it.
void unmap_absent_bays(AmsSystemInfo& info) {
    for (auto& unit : info.units) {
        if (!unit.absent) {
            continue;
        }
        for (auto& bay : unit.slots) {
            if (bay.mapped_tool >= 0 &&
                bay.mapped_tool < static_cast<int>(info.tool_to_slot_map.size())) {
                info.tool_to_slot_map[static_cast<size_t>(bay.mapped_tool)] = -1;
            }
            bay.mapped_tool = -1;
        }
    }
}

/// Harvest the material_type codes a box status actually reported, keyed three
/// ways for push_slot_identity_to_firmware's lookup chain (catalog id, then
/// "brand|type", then type). Values are the FULL 6-char codes exactly as the
/// firmware sent them — the writeback only ever replays those, never a
/// synthesized value, because a malformed code can poison the wrapper's
/// material-DB lookups and the stock LCD's slot display.
///
/// emplace = insert-if-absent, so the first code seen for a key stays stable
/// across frames even when several products share a material family.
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
        if (!box_json.contains(key) || !box_json[key].is_object())
            continue;
        const auto& unit_json = box_json[key];
        if (!unit_json.contains("material_type") || !unit_json["material_type"].is_array())
            continue;
        for (const auto& code_val : unit_json["material_type"]) {
            if (!code_val.is_string())
                continue;
            const std::string code = code_val.get<std::string>();
            if (is_material_code_sentinel(code))
                continue;
            const std::string id = CfsMaterialDb::strip_code(code);
            if (id.empty())
                continue;
            out.by_id.emplace(id, code);
            if (const auto* f = catalog.resolve_code("cfs", id)) {
                out.by_brand_type.emplace(f->brand + "|" + f->type, code);
                out.by_type.emplace(f->type, code);
            }
        }
    }
    // same_material groups (["101001", "0FF0000", ["T1A"], "PLA"]) give a
    // material-family name for codes our catalog cannot resolve — the K1C
    // dumps in #968 show the box reporting these alongside the slot arrays.
    // Covers the type-only lookup for codes that have no catalog entry.
    if (box_json.contains("same_material") && box_json["same_material"].is_array()) {
        for (const auto& group : box_json["same_material"]) {
            if (!group.is_array() || group.size() < 4 || !group[0].is_string() ||
                !group[3].is_string())
                continue;
            const std::string code = group[0].get<std::string>();
            if (is_material_code_sentinel(code) || CfsMaterialDb::strip_code(code).empty())
                continue;
            out.by_type.emplace(group[3].get<std::string>(), code);
        }
    }
    return out;
}

} // namespace

std::optional<std::pair<const char*, const char*>>
CfsErrorDecoder::lookup_message(const std::string& key_code) {
    const KlipperErrorEntry* entry = klipper_error_lookup(key_code);
    if (!entry)
        return std::nullopt;
    return std::make_pair(entry->message, entry->hint);
}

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

// =============================================================================
// AmsBackendCfs — Main CFS backend class
// =============================================================================

nlohmann::json AmsBackendCfs::required_status_objects(const helix::PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (hw.mmu_type() == AmsType::CFS) {
        objects["box"] = nullptr;
        objects["motor_control"] = nullptr;
    }
    return objects;
}

AmsBackendCfs::AmsBackendCfs(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : AmsSubscriptionBackend(api, client) {
    system_info_.type = AmsType::CFS;
    system_info_.type_name = "CFS";
    // Starts false and converges on the first full box frame in
    // handle_status — see the convergence comment there for the two
    // dialect rules (Fork: verified T<external> command + payload entry;
    // stock: sensor-derived rule, no load command exists).
    system_info_.supports_bypass = false;
    system_info_.tip_method = TipMethod::CUT;
    system_info_.supports_purge = true;

    // Latch K1 vs K2 macro dialect once. PrinterDetector reads the resolved
    // printer type straight from Config, which is the only source guaranteed
    // populated this early: the CFS backend is constructed in the discovery
    // callback (init_subsystems_from_hardware) BEFORE auto_detect_and_save runs.
    // Reading from Config here is therefore deliberate — do not move this to a
    // capability snapshot that is populated later in the discovery sequence, or
    // a saved-type K1/Hi relaunch would mis-route to the K2 dialect. #968.
    //
    // The Creality Hi ships the non-prefixed BOX_* dialect in its box.cfg
    // (BOX_CUT_MATERIAL / BOX_EXTRUDE_MATERIAL / BOX_RETRUDE_MATERIAL /
    // BOX_GO_TO_EXTRUDE_POS / BOX_SAVE_FAN / BOX_RESTORE_FAN), i.e. the K1
    // family — NOT the K2 CR_BOX_* primitives. Route it to the K1 variant so
    // load/unload/swap dispatch resolves to macros the firmware actually
    // defines.
    // TRAP for whoever adds a "Creality K2 SE" to printer_database.json: it is a
    // K1-family board despite the name, and belongs on the K1 dialect. Its rootfs
    // is the K1 MIPS OTA image (CR4CU220812S11 v2.3.5.34 serves CR-K1, K1 SE, K1C,
    // CR-K1 Max, K1 Max SE, K2 SE, GS-01, GS-02 from one S55klipper_service
    // copy_config switch), CR_BOX_* appears nowhere in it, and K2_SE's macro
    // section is byte-identical to K1's. is_creality_k1() matches on the literal
    // "k1", so a "k2 se" type would silently land on CR_BOX_* and every command
    // would come back "Unknown command" — exactly the Creality Hi bug above.
    // Latent today only because no creality_k2_se entry exists yet. #1278.
    macro_variant_ = (PrinterDetector::is_creality_k1() || PrinterDetector::is_creality_hi())
                         ? CfsMacroVariant::K1
                         : CfsMacroVariant::K2;
    model_macro_variant_ = macro_variant_;

    spdlog::debug("[AMS CFS] Backend created — macro variant: {}",
                  macro_variant_ == CfsMacroVariant::K1 ? "K1 (BOX_*)" : "K2 (CR_BOX_*)");
}

// --- Sensor Ownership (#1054) ---

bool AmsBackendCfs::owns_filament_sensor(const std::string& bare_name,
                                         const helix::PrinterDiscovery& discovery) {
    (void)discovery; // CFS owns a single fixed name; no discovery needed.
    // K2 CFS exposes one filament_switch_sensor at the toolhead with the bare
    // name "filament_sensor". Conventional elsewhere, so only claimed when CFS
    // is the detected backend.
    return bare_name == "filament_sensor";
}

void AmsBackendCfs::on_started() {
    spdlog::debug("[AMS CFS] Backend started — querying initial box state");

    // A start is a new session: the merged stock and flat frames and whether
    // the auto-refill bit has been seen describe the last one.
    stock_box_state_ = nlohmann::json::object();
    flat_box_state_ = nlohmann::json::object();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        endless_spool_enable_reported_ = false;
        bus_reported_empty_ = false;
        tag_readings_.clear();
        // A Klipper restart keeps the last answer until the new one lands; a
        // start has none.
        unit_registration_ = client_ ? UnitRegistration::Unknown : UnitRegistration::None;
        // The sink names the store being replaced; the new one's first read rebinds it.
        rfid_tracker_.set_baseline_sink(nullptr);
    }
    begin_unit_settle();

    open_lane_record_store("cfs");
    watch_print_lifecycle();

    // Query initial state explicitly since the subscription response may have
    // arrived before this backend registered its callback
    query_box_state();
}

void AmsBackendCfs::on_lane_records_read_locked() {
    // A persisted four-field composite seeds a baseline the current two-field
    // fingerprint never matches, which would read as a swap at the first poll
    // and clear every record: fold each onto the current shape first.
    for (auto& entry : overrides_) {
        entry.second.fingerprint = normalize_legacy_flat_fingerprint(entry.second.fingerprint);
    }
    helix::ams::bind_fingerprint_persistence(rfid_tracker_, override_store_.get(), overrides_);
}

void AmsBackendCfs::query_box_state() {
    nlohmann::json objects_to_query = nlohmann::json::object();
    objects_to_query["box"] = nullptr;
    objects_to_query["motor_control"] = nullptr;
    objects_to_query["filament_switch_sensor filament_sensor"] = nullptr;
    // Phase synthesis (Task #2) needs target rises to detect purge phase
    objects_to_query["extruder"] = nlohmann::json::array({"target", "temperature"});

    nlohmann::json params = {{"objects", objects_to_query}};

    // client_ null in test constructions (CfsRemapHelper passes nullptr).
    if (client_) {
        client_->send_jsonrpc(
            "printer.objects.query", params,
            [this, token = lifetime_.token()](const nlohmann::json& response) {
                if (response.contains("result") && response["result"].contains("status") &&
                    response["result"]["status"].is_object()) {
                    // The response callback runs on the libhv WS thread; the
                    // notify subscription defers handle_status to main, and
                    // this entry point must match it (handle_status reads
                    // LVGL subjects for the insert-probe gate).
                    token.defer("AmsBackendCfs::initial_state",
                                [this, status = response["result"]["status"]]() {
                                    handle_status(status);
                                    spdlog::debug("[AMS CFS] Initial state loaded");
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

// --- Static parser ---

CfsSchema AmsBackendCfs::detect_schema(const nlohmann::json& box_json) {
    if (!box_json.is_object()) {
        return CfsSchema::Stock;
    }
    // A `T{n}` key is decisive for Stock: no flat payload carries one, and if a
    // future firmware ever carried both, the stock parser has the richer decode
    // (material codes, RFID UIDs, tool map) so it should win.
    for (int n = 1; n <= 4; ++n) {
        if (box_json.contains("T" + std::to_string(n))) {
            return CfsSchema::Stock;
        }
    }
    // is_array(), not contains(): a disconnected-unit sentinel could put a
    // scalar "-1" here, and a string json has size() == 1, which would let a
    // bounds-checked loop index into it and throw type_error.305.
    auto it = box_json.find("slots");
    if (it != box_json.end() && it->is_array()) {
        return CfsSchema::Flat;
    }
    return CfsSchema::Stock;
}

AmsSystemInfo
AmsBackendCfs::parse_box_status(const nlohmann::json& box_json,
                                const std::unordered_map<int, std::string>* own_labels) {
    return detect_schema(box_json) == CfsSchema::Flat
               ? parse_flat_box_status(box_json)
               : parse_stock_box_status(box_json, own_labels);
}

// Index of the `external: true` entry in a Flat payload's slots[], -1 when
// absent. The Fork firmware registers T<that index> for the external spool
// holder (external_slot = max_physical_slot + 1 — it moves with the configured
// box_count, so it must be read from the payload, never recomputed).
static int find_external_slot_index(const nlohmann::json& box_json) {
    auto it = box_json.find("slots");
    if (it == box_json.end() || !it->is_array()) {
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

// The temp_c / humidity_pct pair of a Flat payload object: the top level on
// every revision, and each boxes[] entry from revision 2. Unlike the stock
// schema these are JSON numbers, not strings, but safe_float accepts either, so
// a firmware that switches spelling will not silently drop the readings. Null
// (an offline box) or absent is no reading.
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

// Revision 2's per-box reports, keyed by box address - 1 (our unit index), or
// nullopt when the payload has no boxes[] to read them from. Joined on
// `address`, never array position.
static std::optional<std::map<int, FlatBoxReport>>
flat_box_reports(const nlohmann::json& box_json) {
    if (AmsBackendCfs::fork_api_revision(box_json) < 2) {
        return std::nullopt;
    }
    auto it = box_json.find("boxes");
    if (it == box_json.end() || !it->is_array()) {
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

// The firmware slot number of every bay a Flat payload lists, in payload
// order. The fork numbers slots globally, (box address - 1) * 4 + local, and
// that number IS our bay's global index, so a box missing from the chain
// leaves its indices unused rather than shifting the boxes behind it. An entry
// without an index takes the count of bays before it.
static std::vector<int> flat_bay_indices(const nlohmann::json& box_json) {
    std::vector<int> indices;
    auto it = box_json.find("slots");
    if (it == box_json.end() || !it->is_array()) {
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

AmsSystemInfo
AmsBackendCfs::parse_stock_box_status(const nlohmann::json& box_json,
                                      const std::unordered_map<int, std::string>* own_labels) {
    AmsSystemInfo info;
    info.type = AmsType::CFS;
    info.type_name = "CFS";
    info.tip_method = TipMethod::CUT;
    info.supports_purge = true;
    info.supports_bypass = false;

    // Parse auto_refill → endless spool support.
    //
    // Top-level box fields (auto_refill, filament, enable, filament_useup) are
    // documented as JSON ints, unlike the per-unit scalars further down, which are
    // documented as strings (CREALITY_CFS_K2_INTERNALS.md § "Moonraker Object: box").
    // safe_int is therefore belt-and-braces here rather than a known-shape fix:
    // .value("auto_refill", 0) still throws type_error.302 on a null or a string,
    // and that throw escapes parse_box_status and drops the entire box frame.
    //
    // Test for an explicit 1 rather than != 0 because safe_int parses numeric
    // strings: were the box to ever report the "-1" sentinel here (the documented
    // absence marker everywhere else in this object), != 0 would read it as TRUE.
    info.endless_spool_enabled = helix::json_util::safe_int(box_json, "auto_refill", 0) == 1;

    // box.filament is a stale active-lane SELECTION index, NOT a "filament
    // loaded" truth — it retains a lane number even when nothing is loaded,
    // producing phantom "loaded from lane N". The authoritative loaded signal
    // is the toolhead sensor (filament_switch_sensor filament_sensor), handled
    // in handle_status. Leave filament_loaded false here.
    info.filament_loaded = false;

    // Runout signal: box.filament_useup == 1 means no filament at the box gate.
    // Raw firmware value here; ams_state gates display on print-paused state to
    // avoid false positives at pre-load print start (see filament_useup decode).
    // safe_int + "== 1" for the same reasons as auto_refill above: a null or
    // wrong-typed value must not throw, and a "-1" must not read as a runout.
    // "== 1" also matches this field's decode exactly, per the line above.
    info.filament_runout = helix::json_util::safe_int(box_json, "filament_useup", 0) == 1;

    // Parse tool mapping from "map" object
    if (box_json.contains("map") && box_json["map"].is_object()) {
        // Find maximum tool index to size the mapping vector
        int max_tool = -1;
        for (auto& [tnn_key, tnn_val] : box_json["map"].items()) {
            int slot = CfsMaterialDb::tnn_to_slot(tnn_key);
            if (slot >= 0 && slot > max_tool) {
                max_tool = slot;
            }
        }
        if (max_tool >= 0) {
            info.tool_to_slot_map.resize(max_tool + 1, -1);
            for (auto& [tnn_key, tnn_val] : box_json["map"].items()) {
                // The map value is a "TnnA" string; anything else (null for an
                // unmapped tool, or a number) would make get<std::string>()
                // throw type_error.302 out of parse_box_status and drop the
                // whole box frame. Skip the entry instead — same is_string()
                // discipline as the same_material group parse below.
                if (!tnn_val.is_string()) {
                    continue;
                }
                int src = CfsMaterialDb::tnn_to_slot(tnn_key);
                int dst = CfsMaterialDb::tnn_to_slot(tnn_val.get<std::string>());
                if (src >= 0 && dst >= 0 && src < static_cast<int>(info.tool_to_slot_map.size())) {
                    info.tool_to_slot_map[src] = dst;
                }
            }
        }
    }

    // Build same_material lookup: material_type code -> material name string
    // "same_material" contains groups like ["101001", "0000000", ["T1A"], "PLA"]
    // where the last element is a human-readable material name. group[2] (the
    // lane list) feeds the auto-refill capability: get_endless_spool_
    // capabilities() answers from these ordinals whether any two lanes
    // actually group (#1391). Presence of the array is recorded separately
    // because "no data" (the flat dialect never sends the field) must stay
    // distinguishable from "parsed and nothing groups".
    std::unordered_map<std::string, std::string> same_material_names;
    if (box_json.contains("same_material") && box_json["same_material"].is_array()) {
        info.endless_spool_groups_reported = true;
        // One entry per addressable bay (T1A..T4D, tnn_to_slot's domain), not
        // one per CONNECTED unit: a box whose T1 dropped must not lose T2's
        // groups to a shorter vector.
        info.endless_spool_group_ids.assign(16, -1);
        int group_ordinal = 0;
        for (const auto& group : box_json["same_material"]) {
            if (group.is_array() && group.size() >= 4 && group[0].is_string() &&
                group[3].is_string()) {
                same_material_names[group[0].get<std::string>()] = group[3].get<std::string>();
            }
            // Lane list, with the same per-entry is_string discipline as every
            // other index into this array: one malformed group must skip its
            // entry, not throw the whole box frame away.
            if (group.is_array() && group.size() >= 3 && group[2].is_array()) {
                for (const auto& lane : group[2]) {
                    if (!lane.is_string()) {
                        continue;
                    }
                    int slot = CfsMaterialDb::tnn_to_slot(lane.get<std::string>());
                    if (slot >= 0 && slot < static_cast<int>(info.endless_spool_group_ids.size())) {
                        info.endless_spool_group_ids[static_cast<size_t>(slot)] = group_ordinal;
                    }
                }
            }
            ++group_ordinal;
        }
    }

    // Shared snapshot of ONLY the cfs-coded slice. This runs on every full box
    // update — any `filament`/`map`/`T1..T4` key, so once per spool move, not
    // once per session — and load_codes() re-parses the whole 100 KB catalog
    // (~872 kB of transient heap) to keep 73 products. Cached and invalidated by
    // user-overlay writes; the snapshot stays alive for this scope even if
    // another thread retires it mid-parse.
    const auto cfs_catalog_snapshot = FilamentCatalog::load_codes_cached("cfs");
    const FilamentCatalog& cfs_catalog = *cfs_catalog_snapshot;

    // Loop over T1-T4 units
    for (int n = 1; n <= 4; ++n) {
        std::string key = "T" + std::to_string(n);
        if (!box_json.contains(key) || !box_json[key].is_object()) {
            spdlog::debug("[AMS CFS] {} not present or not an object", key);
            continue;
        }

        const auto& unit_json = box_json[key];
        // safe_string, not .value(): the per-unit scalars below are documented as
        // strings (CREALITY_CFS_K2_INTERNALS.md § "Per-Unit Fields"), but .value() with a
        // string default THROWS type_error.302 on a JSON null or a numeric value,
        // and that throw escapes parse_box_status and drops the whole box frame.
        // safe_string returns the supplied default for null/wrong-type WITHOUT
        // stringifying, so a numeric -1 yields the literal default rather than the
        // string "-1" — the sentinel comparisons below stay exact either way.
        std::string state = helix::json_util::safe_string(unit_json, "state", "None");
        if (state == "None" || state == "-1") {
            spdlog::debug("[AMS CFS] {} disconnected (state={})", key, state);
            continue; // Disconnected unit
        }

        spdlog::debug("[AMS CFS] {} connected (state={})", key, state);

        AmsUnit unit;
        unit.unit_index = n - 1;
        unit.name = key;
        unit.display_name = "CFS Unit " + std::to_string(n);
        unit.slot_count = 4;
        unit.first_slot_global_index = (n - 1) * 4;
        unit.connected = true;
        unit.topology = PathTopology::HUB;
        // Every box feeds the printer's one extruder through the CFS hub, so all
        // of them share toolhead 0; the T<n> numbers are routes into it.
        unit.hub_tool_label = 0;

        // Firmware version and serial
        std::string ver = helix::json_util::safe_string(unit_json, "version", "-1");
        if (ver != "-1" && ver != "None") {
            unit.firmware_version = ver;
        }
        std::string sn = helix::json_util::safe_string(unit_json, "sn", "-1");
        if (sn != "-1" && sn != "None") {
            unit.serial_number = sn;
        }

        // Environment: temperature and humidity. Both are documented as STRINGS
        // ("27", "48"), so safe_string is the faithful read. Note the residual: if
        // a firmware variant ever sent these as numbers, safe_string yields "None"
        // and the unit silently reports no environment data — better than today's
        // throw, which discards every other field on the box too, but it is a
        // silent loss. Switch to safe_float here if a numeric variant is ever seen.
        std::string temp_str = helix::json_util::safe_string(unit_json, "temperature", "None");
        std::string humid_str =
            helix::json_util::safe_string(unit_json, "dry_and_humidity", "None");
        if (temp_str != "None" && temp_str != "-1" && humid_str != "None" && humid_str != "-1") {
            EnvironmentData env;
            env.temperature_c = helix::text_io::parse_leading<float>(temp_str).value_or(0.0f);
            env.humidity_pct = helix::text_io::parse_leading<float>(humid_str).value_or(0.0f);
            env.has_humidity = true;
            unit.environment = env;
        }

        // Parse the 4 slots within this unit.
        //
        // These four keys are array[4] on a connected unit, but a unit that drops
        // out reports the SCALAR sentinel "-1"/"None" for the very same keys
        // (CREALITY_CFS_K2_INTERNALS.md § "Disconnected Units"; the sibling
        // `filament_rack` object is documented with exactly that scalar form).
        // .value(key, json::array()) does not throw on a scalar — it round-trips
        // through get<json> and hands back the string — but a string json has
        // size() == 1, so the `i < size()` bounds check in the loop below passes
        // for i == 0 and then operator[](size_type) throws type_error.305, BEFORE
        // the .is_string() guard on that same line can run. Normalizing a
        // non-array to an empty array makes every slot fall back to its sentinel
        // default instead. Same is_array() discipline as build_cfs_slot_uid's
        // `pick` lambda below.
        auto array_field = [&unit_json](const char* field) -> nlohmann::json {
            auto it = unit_json.find(field);
            if (it == unit_json.end() || !it->is_array())
                return nlohmann::json::array();
            return *it;
        };
        auto color_arr = array_field("color_value");
        auto material_arr = array_field("material_type");
        auto remain_arr = array_field("remain_len");
        auto vender_arr = array_field("vender");

        for (int i = 0; i < 4; ++i) {
            SlotInfo slot;
            slot.slot_index = i;
            slot.global_index = (n - 1) * 4 + i;

            // Color
            std::string color_str = "-1";
            if (i < static_cast<int>(color_arr.size()) && color_arr[i].is_string()) {
                color_str = color_arr[i].get<std::string>();
            }
            slot.color_rgb = CfsMaterialDb::parse_color(color_str);

            // Material type
            std::string mat_code_raw = "-1";
            if (i < static_cast<int>(material_arr.size()) && material_arr[i].is_string()) {
                mat_code_raw = material_arr[i].get<std::string>();
            }
            std::string mat_id = CfsMaterialDb::strip_code(mat_code_raw);
            if (!mat_id.empty()) {
                const auto* mat_info = cfs_catalog.resolve_code("cfs", mat_id);
                if (mat_info) {
                    slot.material = mat_info->type;
                    slot.brand = mat_info->brand;
                    slot.nozzle_temp_min = mat_info->nozzle_min;
                    slot.nozzle_temp_max = mat_info->nozzle_max;
                } else {
                    // Fallback: check same_material for a human-readable name
                    auto it = same_material_names.find(mat_code_raw);
                    if (it != same_material_names.end()) {
                        slot.material = it->second;
                    }
                }
            }

            // Per-slot vendor string. Unlike color_value/material_type — which
            // are LATCHED RFID data that stay pinned to the last spool after
            // removal and thus fake "ghost" slots — `vender` reads a real vendor
            // name or the present-but-unresolved "unknown" when a spool is
            // seated, and a sentinel ("none"/"None"/"-1") when the bay is empty
            // (verified against K2 Plus hardware; prestonbrown/helixscreen#1077).
            std::string vender_str = "none";
            if (i < static_cast<int>(vender_arr.size()) && vender_arr[i].is_string()) {
                vender_str = vender_arr[i].get<std::string>();
            }
            const bool vender_occupied = !is_vender_sentinel(vender_str);

            // Brand fallback for RFID spools whose material code isn't in our
            // DB (the DB lookup above already sets slot.brand for known codes).
            // Priority for a vendor-occupied bay:
            //   1. a real vendor name reported by the box, else
            //   2. "Creality" when the tag is present but the vendor is
            //      "unknown" — CFS RFID tags are Creality's proprietary
            //      ecosystem, so a present-but-unresolved tag is a Creality
            //      spool. A user override still wins over this.
            if (slot.brand.empty() && vender_occupied) {
                slot.brand = brand_from_vender(vender_str);
            }

            // Remaining length
            std::string remain_str = "-1";
            if (i < static_cast<int>(remain_arr.size()) && remain_arr[i].is_string()) {
                remain_str = remain_arr[i].get<std::string>();
            }
            if (remain_str != "-1" && remain_str != "None") {
                slot.remaining_length_m =
                    helix::text_io::parse_leading<float>(remain_str).value_or(0.0f);
            }

            // Presence, in priority order. Each firmware field is used only
            // where it is actually trustworthy:
            //
            //  1. `vender` is the LIVE occupancy signal for a TAGGED bay — it
            //     reads a real vendor name (or the present-but-unresolved
            //     "unknown") while a tag is seated and drops to a sentinel the
            //     moment the spool is pulled. Non-sentinel => PRESENT.
            //
            //  2. `remain_len` is a FALLBACK that exists solely to cover
            //     UNTAGGED 3rd-party spools: they have no RFID vendor, so
            //     `vender` reads sentinel even though a spool is physically
            //     seated, and the measuring wheel is the only evidence we get
            //     (prestonbrown/helixscreen#1077, commit 65b3a1b8d).
            //
            //     But `remain_len` LATCHES: after a tagged spool is removed the
            //     box keeps reporting its last length forever (observed on K2:
            //     vender "none" alongside remain_len "50"). Applying the
            //     untagged fallback there pins the bay AVAILABLE permanently.
            //
            //     A bay carrying a real latched RFID material code
            //     (`material_type` past its sentinels) is by definition a
            //     TAGGED bay, and the untagged fallback does not apply to it —
            //     for those, `vender` alone decides. So the fallback is
            //     consulted only when no tag was ever read, which is exactly
            //     the untagged case it was written for.
            //
            //     `color_value` is deliberately NOT part of this test even
            //     though it also latches. It is user-writable (the stock LCD
            //     and our own push_slot_identity_to_firmware both write it)
            //     and on real K2 hardware it reads a real color on EVERY bay,
            //     tagged or not — including bays whose material_type is
            //     "unknown". Folding it in would make has_tag_payload
            //     permanently true, silently disabling the untagged fallback
            //     and re-breaking #1077.
            //
            //     `material_type` IS written by the identity push too (#968),
            //     so a non-sentinel code is not PROOF of a tag on its own — it
            //     may be the user's own label echoed back. `own_labels` names
            //     the codes we wrote, and only those; a matching code is
            //     discounted here, because otherwise labeling a bay SUPPRESSES
            //     the very fallback that was keeping it visible. On firmware
            //     whose `vender` stays sentinel for untagged spools — the #1077
            //     population this fallback exists for — that flipped a seated
            //     spool to EMPTY the moment the user named it.
            //
            //     The discount is safe precisely because push_slot_identity_to_
            //     firmware records a code ONLY when the bay's pre-push code was
            //     a sentinel. A genuinely tagged bay is never in the map, so
            //     relabeling one still suppresses the fallback and its latched
            //     remain_len cannot ghost the pulled spool as AVAILABLE. What
            //     is left is the invariant that was broken: labeling a bay does
            //     not change how its presence is read.
            //
            // An override never promotes presence. It supplies IDENTITY only —
            // a bay that reads EMPTY here stays EMPTY, and the retained
            // identity is what ui_ams_slot.cpp ghosts (see apply_resolved_lane,
            // which takes presence from a sensed reading and nothing else).
            const bool remain_present = slot.remaining_length_m > 0.0f;
            bool code_is_own_label = false;
            if (own_labels != nullptr) {
                auto own_it = own_labels->find(slot.global_index);
                code_is_own_label = own_it != own_labels->end() && own_it->second == mat_code_raw;
            }
            const bool has_tag_payload =
                !is_material_code_sentinel(mat_code_raw) && !code_is_own_label;
            const bool untagged_present = !has_tag_payload && remain_present;
            if (vender_occupied || untagged_present) {
                slot.status = SlotStatus::AVAILABLE;
            } else {
                slot.status = SlotStatus::EMPTY;
                // Scrub the latched display fields parse populated so a removed
                // spool's stale color/material doesn't render on the empty bay.
                // This resets only PARSED firmware fields — not the persistent
                // user declaration, which the lane sources and
                // clear_override_locked own.
                slot.brand.clear();
                slot.material.clear();
                slot.color_name.clear();
                slot.color_rgb = CfsMaterialDb::parse_color("-1");
                slot.remaining_length_m = 0.0f;
            }

            // mapped_tool is deliberately NOT written here. box.map, parsed
            // above into info.tool_to_slot_map, is the box's own statement of
            // the mapping, and the single sync_tool_map_from_forward() pass at
            // the end of this function derives every slot's mapped_tool from
            // it. Stamping the identity here as well is what made a
            // BOX_MODIFY_TN remap show the right op-button lane and the wrong
            // lane badge — two writers, one of them ignoring firmware.

            unit.slots.push_back(std::move(slot));
        }

        // Parse active filament slot within this unit.
        // T1.filament = "A"/"B"/"C"/"D" when a slot is loaded, "None" otherwise.
        std::string fil_letter = helix::json_util::safe_string(unit_json, "filament", "None");
        if (fil_letter.size() == 1 && fil_letter[0] >= 'A' && fil_letter[0] <= 'D') {
            int active_local = fil_letter[0] - 'A';
            info.current_slot = (n - 1) * 4 + active_local;
            spdlog::debug("[AMS CFS] Active filament: {} (slot {})", fil_letter, info.current_slot);
        }

        info.units.push_back(std::move(unit));
    }
    reserve_address_gaps(info);

    // Publish both directions from the one source the box actually states —
    // box.map. identity_fallback=true keeps the historical 1:1 default for
    // every tool the payload leaves unmapped (and for the common case of no
    // `map` key at all), so a box that has never been remapped parses exactly
    // as it always did.
    sync_tool_map_from_forward(info, /*identity_fallback=*/true);
    unmap_absent_bays(info);

    // current_tool must name the tool that ROUTES THROUGH the seated lane, not
    // the lane index: with T0 remapped onto lane 2 the print-status color dot
    // has to read T0. Derived from the same pass above, so it cannot disagree
    // with the badge.
    //
    // A seated lane that no tool maps to (possible from a PARTIAL box.map,
    // where identity_fallback deliberately refuses to hand a claimed lane back)
    // falls back to the lane index — the pre-remap answer — rather than
    // publishing -1. -1 is a legitimate value of this field, but only in
    // combination with "nothing loaded", and no consumer renders the
    // seated-yet-toolless pair usefully: ams_current_tool.xml hides the whole
    // indicator on `< 0`, taking the still-valid filament colour swatch with
    // it, and ToolState::set_ams_topology() clamps a negative active_tool to 0,
    // which lights T0 in the tool switcher and the nozzle label while a
    // different lane is physically seated. A stale-but-plausible tool number
    // beats both of those.
    if (info.current_slot >= 0) {
        const auto* seated = info.get_slot_global(info.current_slot);
        const int seated_tool = seated ? seated->mapped_tool : -1;
        info.current_tool = seated_tool >= 0 ? seated_tool : info.current_slot;
    }

    return info;
}

// --- Flat schema (community Kalico box.py reimplementations) ---------------

// The flat schema's colour, as a SlotInfo value.
//
// The grammar is helix::ams::read_lane_color's, which is every lane-shaped
// producer's, so "#RRGGBB", a bare "RRGGBB", "#RGB", an "0x" prefix and the
// 8-digit alpha form all mean here what they mean everywhere else. NOT
// CfsMaterialDb::parse_color: that one owns Creality's leading-zero "0RRGGBB"
// form and its "-1"/"None" sentinels, which are this firmware's alone.
//
// Both of the helper's non-colour answers land on kAmsDefaultSlotColor,
// because SlotInfo has no other way to say "no colour": the external-spool
// entry writes the key empty (Cleared) and a malformed value is refused rather
// than half-read (NoReading), and a bay renders as "unknown colour" for either.
static uint32_t parse_flat_slot_color(const std::string& raw) {
    const auto reading = helix::ams::read_lane_color(raw);
    return reading.kind == helix::ams::ColorReadingKind::Observed ? reading.rgb
                                                                  : kAmsDefaultSlotColor;
}

// The flat schema's box-gate presence reading, or nullopt when this frame
// published none.
//
// filament_detected is the flat analogue of stock's filament_useup, inverted:
// true means filament is at the box gate. Like every scalar in that object it
// is nullable (the sibling filament_sensor_error ships as JSON null until the
// sensor reads), and Moonraker subscribes `box: null`, so a delta may omit the
// key entirely. Both cases mean "no reading", which is a different answer from
// false — false is a runout. Returning an optional keeps that distinction at
// the one place it is decided, so the parse and the merge gate in
// handle_status cannot drift apart on it.
static std::optional<bool> flat_gate_filament_present(const nlohmann::json& box_json) {
    auto it = box_json.find("filament_detected");
    if (it == box_json.end() || !it->is_boolean()) {
        return std::nullopt;
    }
    return it->get<bool>();
}

// The literal string "None" means ABSENT on this module's text fields, and it
// is not a chosen value: the module builds each profile entry with
// `str(value.get(key, ""))`, so a key that is present but JSON null
// stringifies to Python's "None" rather than falling back to the "" default.
// Every text field can therefore arrive as "None"; surfacing it would put a
// spool named "None" made of "None" on screen.
static std::string flat_text_field(const nlohmann::json& slot_json, const char* key) {
    std::string v = helix::json_util::safe_string(slot_json, key);
    return v == "None" ? std::string{} : v;
}

AmsSystemInfo AmsBackendCfs::parse_flat_box_status(const nlohmann::json& box_json) {
    AmsSystemInfo info;
    info.type = AmsType::CFS;
    info.type_name = "CFS";
    info.tip_method = TipMethod::CUT;
    info.supports_purge = true;

    // Bypass on a Flat payload is decided at convergence in
    // handle_status, not here: the holder entry is observable, but only
    // the identified Fork dialect has a verified command for it (`T<external>`
    // is registered by the port's own box.py; BOX_UNLOAD's external branch
    // ejects it). This static parser cannot see the latched dialect, so it
    // reports the entry's presence (find_external_slot_index) and leaves the
    // capability false; an unidentified Flat module keeps bypass off — same
    // rule as reject_if_flat_schema.
    info.supports_bypass = false;

    // runout_swap_enabled is the fork's endless-spool flag. safe_bool rather
    // than .value(): every scalar in this object is nullable (`runout` itself
    // ships as JSON null when idle).
    info.endless_spool_enabled =
        helix::json_util::safe_bool(box_json, "runout_swap_enabled", false);

    // Runout is the box gate's own presence boolean, negated. No reading (key
    // absent, or null before the sensor's first read) is not a runout, and the
    // merge gate in handle_status tests the same optional so such a
    // frame leaves the latch as it was.
    //
    // `runout` is NOT a runout signal. It is the runout-SWAP plan — the
    // `chain` of fallback slots and the `loaded_slot` they back — which the
    // module publishes whenever a lane is loaded, including on the
    // load-completion frame of a wholly successful load. Treating its presence
    // as an event arms a runout episode against the lane that just loaded, and
    // that episode drops the lane's remembered Spoolman link the moment the bay
    // next reads empty. parse_flat_runout_edges() reads it as the backup
    // relation instead.
    //
    // filament_loaded is left false for the same reason as the stock parse —
    // the toolhead sensor branch in handle_status is its sole writer.
    const std::optional<bool> gate_present = flat_gate_filament_present(box_json);
    info.filament_runout = gate_present.has_value() && !*gate_present;
    info.filament_loaded = false;

    // Per-material recommended temps. The fork publishes a materials table the
    // stock firmware has no equivalent for; it is keyed by the same material
    // string each slot reports, so it resolves without a code table.
    // A single target_temp is all the firmware gives, so min == max: a
    // degenerate range is truthful, whereas leaving min at 0 would render as
    // "0-300°C".
    std::unordered_map<std::string, int> material_temps;
    auto materials_it = box_json.find("materials");
    if (materials_it != box_json.end() && materials_it->is_object()) {
        for (const auto& [name, spec] : materials_it->items()) {
            if (!spec.is_object()) {
                continue;
            }
            int t = helix::json_util::safe_int(spec, "target_temp", 0);
            if (t > 0) {
                material_temps[name] = t;
            }
        }
    }

    // What every box shares: the payload states one driver, one environment
    // reading and one feed path for the whole chain.
    AmsUnit unit;
    unit.connected = helix::json_util::safe_bool(box_json, "driver_ready", true);
    unit.topology = PathTopology::HUB;
    unit.hub_tool_label = 0; // every box feeds the one extruder
    unit.slot_count = kBaysPerBox;

    unit.environment = flat_environment(box_json);

    // load_path describes the shared feed path: an encoder, a buffer, and a
    // printhead sensor. Stock CFS reports none of these, so these flags light
    // up path visualization that the stock backend cannot drive.
    auto path_it = box_json.find("load_path");
    if (path_it != box_json.end() && path_it->is_object()) {
        const auto& path = *path_it;

        auto encoder_it = path.find("encoder");
        unit.has_encoder = encoder_it != path.end() && encoder_it->is_object();

        auto sensor_it = path.find("printhead_sensor");
        unit.has_toolhead_sensor = sensor_it != path.end() && sensor_it->is_object();

        auto buffer_it = path.find("buffer");
        if (buffer_it != path.end() && buffer_it->is_object()) {
            BufferHealth buffer;
            // `active` is the fork's enable flag. state_code/status_code are
            // small enums whose meanings are NOT documented anywhere we can
            // read (box.py is unpublished), so they are deliberately NOT
            // decoded into a state string — an invented mapping would surface
            // confident nonsense in the UI. Only the enable flag is trusted.
            buffer.fault_detection_enabled =
                helix::json_util::safe_bool(*buffer_it, "active", false);
            unit.buffer_health = buffer;
        }
    }

    // Slots. Each entry is self-describing — no parallel arrays, no material
    // code table, no TNN letter math. Each bay is filed under the payload's own
    // index, the firmware slot number, in the unit for its box address; a bay
    // a present box did not list reads EMPTY.
    std::map<int, AmsUnit> boxes;
    const auto bay_indices = flat_bay_indices(box_json);
    auto slots_it = box_json.find("slots");
    if (slots_it != box_json.end() && slots_it->is_array()) {
        size_t bay_ordinal = 0;
        for (const auto& slot_json : *slots_it) {
            // A non-object entry (a "-1" sentinel, say) is skipped rather than
            // aborting the frame — same discipline as the stock array_field
            // guard. Skipping keeps later slots parseable.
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
            // mapped_tool comes from the sync pass at the end of this function,
            // as in the stock parse — one writer for both directions. The flat
            // schema states no map of its own, so that pass hands every lane
            // the 1:1 default, which is box.py's own T<n> = slot n.

            // text fields: flat_text_field above owns the "None"-means-absent
            // rule this module's null-to-"None" stringification creates.
            slot.material = flat_text_field(slot_json, "material");
            slot.brand = flat_text_field(slot_json, "brand");
            slot.spool_name = flat_text_field(slot_json, "name");
            // Colors need no such guard: "None" is not six hex digits, so
            // parse_flat_slot_color already falls back to the default.
            slot.color_rgb =
                parse_flat_slot_color(helix::json_util::safe_string(slot_json, "color"));

            if (auto temp_it = material_temps.find(slot.material);
                temp_it != material_temps.end()) {
                slot.nozzle_temp_min = temp_it->second;
                slot.nozzle_temp_max = temp_it->second;
            }

            // Spoolman handles ship as null until the user links a spool.
            slot.spoolman_id = helix::json_util::safe_int(slot_json, "spoolman_id", 0);

            const bool present = helix::json_util::safe_bool(slot_json, "present", false);
            const bool loaded = helix::json_util::safe_bool(slot_json, "loaded", false);
            slot.status =
                loaded ? SlotStatus::LOADED : (present ? SlotStatus::AVAILABLE : SlotStatus::EMPTY);
        }
    }

    // From revision 2 each box states its own reading and whether it answers in
    // boxes[]; one it does not list keeps the chain-wide driver_ready. Before that
    // the payload carries one, taken from the box named by load_path.box_addr
    // (1-based; null when nothing is loaded). Only that box shows it; giving it
    // to every box would show one sensor as several zones. With no usable
    // address it stays on the first box.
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
        if (auto path_it = box_json.find("load_path");
            path_it != box_json.end() && path_it->is_object()) {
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

    // loaded_slot is -1 when nothing is loaded. It is a firmware slot number,
    // so a listed bay is its own index; the external entry, which is not a
    // bay, maps to the -2 bypass sentinel (the same convention AFC and Happy
    // Hare use, and what AmsState's bypass subjects key off).
    int loaded_slot = helix::json_util::safe_int(box_json, "loaded_slot", -1);
    if (is_flat_bay(bay_indices, loaded_slot)) {
        info.current_slot = loaded_slot;
        info.current_tool = loaded_slot;
    } else if (loaded_slot >= 0 && loaded_slot == find_external_slot_index(box_json)) {
        info.current_slot = -2;
        info.current_tool = -2;
    }

    // Same single-writer pass as the stock parse. The flat payload carries no
    // `map`, so tool_to_slot_map is empty here and identity_fallback supplies
    // the 1:1 default in BOTH directions rather than in one of them.
    sync_tool_map_from_forward(info, /*identity_fallback=*/true);
    unmap_absent_bays(info);

    return info;
}

std::optional<std::vector<int>>
AmsBackendCfs::parse_flat_runout_edges(const nlohmann::json& box_json) {
    // box.py's _runout_status builds `chain` from every other present slot with
    // identical material and colour, in slot order, and runout_recovery swaps to
    // chain[0]; the tail is not a succession, so the head is the one edge
    // stated. null means nothing is loaded: no plan.
    auto runout_it = box_json.find("runout");
    if (runout_it == box_json.end() || !runout_it->is_object()) {
        return std::nullopt;
    }
    auto chain_it = runout_it->find("chain");
    if (chain_it == runout_it->end() || !chain_it->is_array()) {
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

// Canonicalize per-slot RFID data into a fingerprint string used by
// check_hardware_event_clear. CFS exposes material_type and color_value as
// per-slot arrays; combining the raw strings (before strip_code / parse_color
// normalize sentinels away) gives a reliable "spool fingerprint". Sentinel
// values "-1" / "None" / empty produce an empty fingerprint string, which the
// helper treats as "no tag / unread".
//
// The fingerprint is intentionally stable across the same spool: CFS rewrites
// both fields from a server-side RFID lookup, so the same physical tag yields
// the same material_type code and the same color_value. A user swapping to a
// different spool changes at least one of those fields. CFS does NOT expose a
// dedicated CARD_UID field — this composite is the documented surrogate.
//
// Both fields are also written by a person's edit
// (push_slot_identity_to_firmware), and that write comes back as a
// fingerprint change; check_hardware_event_clear reads a change on a lane
// with an edit in flight as the echo, not a swap.
static std::string build_cfs_slot_uid(const nlohmann::json& unit_json, int local_index) {
    auto pick = [&](const char* field) -> std::string {
        if (!unit_json.contains(field) || !unit_json[field].is_array())
            return "";
        const auto& arr = unit_json[field];
        if (local_index < 0 || local_index >= static_cast<int>(arr.size()))
            return "";
        if (!arr[local_index].is_string())
            return "";
        auto s = arr[local_index].get<std::string>();
        // Treat sentinels as absent — otherwise a slot empty for two consecutive
        // parses would look like a "stable" UID baseline and the very next real
        // tag read would be flagged as a swap.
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

// Join the flat schema's evidence fields into that fingerprint's spelling.
// The slot spec pins a fingerprint to exactly the fields an insert is judged
// on, material and colour; brand and the product line are presentation, not
// identity, so two readings that differ only in them are the same spool.
static std::string compose_cfs_flat_uid(const std::string& material, bool has_color,
                                        uint32_t color_rgb) {
    if (material.empty() && !has_color)
        return "";
    char hex[8];
    std::snprintf(hex, sizeof(hex), "%06X", color_rgb & 0xFFFFFFu);
    return material + "|" + (has_color ? hex : "");
}

std::string AmsBackendCfs::normalize_legacy_flat_fingerprint(const std::string& stored) {
    // "material|brand|product|HEX" from a build whose composite counted brand
    // and the product line folds to the two-field shape. Anything else is
    // already current or a value no build of ours wrote: left as found.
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

// The colour half of a fingerprint as RRGGBB, uppercase: stock's "0RRGGBB"
// loses its leading pad, so a stock and a flat reading of one colour compare
// equal. Empty when the fingerprint carries no colour.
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

std::string AmsBackendCfs::brand_from_vender(const std::string& vender) {
    if (is_vender_sentinel(vender)) {
        return {};
    }
    const bool record = is_tag_record(vender);
    const bool creality =
        vender == "unknown" ||
        (record && std::string_view(vender).substr(kTagSupplierOffset, kTagSupplierLength) ==
                       kCrealitySupplierCode);
    if (creality) {
        return "Creality"; // i18n: do not translate - brand name
    }
    return record ? std::string{} : vender;
}

std::optional<int> AmsBackendCfs::tag_record_spoolman_id(std::string_view vender) {
    // Only Creality's layout puts the serial at these offsets; CFTag writes
    // that layout, supplier code included.
    if (!is_tag_record(vender) ||
        vender.substr(kTagSupplierOffset, kTagSupplierLength) != kCrealitySupplierCode) {
        return std::nullopt;
    }
    const std::string_view serial = vender.substr(kTagSerialOffset, kTagSerialLength);
    if (!std::all_of(serial.begin(), serial.end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
        return std::nullopt;
    }
    int id = 0;
    for (const char c : serial) {
        id = id * 10 + (c - '0');
    }
    if (id <= kFactoryTagSerial) {
        return std::nullopt;
    }
    return id;
}

bool AmsBackendCfs::tags_name_spoolman_spools() const {
    return schema_ != CfsSchema::Flat;
}

namespace {

/// The spool a stock box's tag record for one bay names. A flat-schema state
/// has no `T<n>` units and names none.
std::optional<int> stock_tag_spoolman_id(const nlohmann::json& box_state, int global_index) {
    const auto unit = box_state.find("T" + std::to_string(global_index / 4 + 1));
    if (unit == box_state.end() || !unit->is_object()) {
        return std::nullopt;
    }
    const auto vender = unit->find("vender");
    const auto bay = static_cast<std::size_t>(global_index % 4);
    if (vender == unit->end() || !vender->is_array() || bay >= vender->size() ||
        !(*vender)[bay].is_string()) {
        return std::nullopt;
    }
    return AmsBackendCfs::tag_record_spoolman_id((*vender)[bay].get<std::string>());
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
    // Stock colour_value is "0RRGGBB"; compose_cfs_flat_uid writes six
    // uppercase hex digits. With no colour, a stock material_type is a
    // numeric code where a flat material is a name.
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

// The flat schema's per-slot fingerprint, fed to the same
// check_hardware_event_clear path as the stock composite above. It carries
// exactly the insert rule's evidence fields, material and colour (see
// compose_cfs_flat_uid); spoolman_id is excluded because it is a binding,
// not a tag property. Both empty
// reads as no signal: an occupied bay whose tag did not read is not a
// fingerprint, for the same reason a stock sentinel read is not (see
// build_cfs_slot_uid): it must not overwrite the baseline and mask the swap
// the next good read reports.
static std::string build_cfs_flat_slot_uid(const nlohmann::json& slot_json) {
    const auto color =
        helix::ams::read_lane_color(helix::json_util::safe_string(slot_json, "color"));
    return compose_cfs_flat_uid(flat_text_field(slot_json, "material"),
                                color.kind == helix::ams::ColorReadingKind::Observed, color.rgb);
}

// --- handle_status ---

/// What one full `box` frame carries from the parse to the locked steps that
/// apply it.
struct AmsBackendCfs::BoxFrame {
    /// The frame as it arrived. Presence gates read it: a field it omits is
    /// one this frame said nothing about.
    const nlohmann::json* box = nullptr;
    /// The box as the merge of every frame the parse has seen, which is what
    /// it read. A value that needs the whole payload reads this.
    const nlohmann::json* state = nullptr;
    bool is_flat = false;
    bool has_unit_data = false;
    bool print_holds_machine = false;
    /// unit number -> bay bitmask of the inserts to probe once mutex_ is
    /// released.
    std::map<int, int>* insert_probes = nullptr;
    /// parse_box_status of this frame.
    AmsSystemInfo new_info;
    /// The external-holder slot index of a flat payload, -1 otherwise.
    int external_index = -1;
    ObservedMaterialCodes observed_codes;
    /// Per-bay RFID fingerprints of every unit this frame described. A bay it
    /// did not describe is absent, and an empty fingerprint is a no-op in
    /// check_hardware_event_clear.
    std::unordered_map<int, std::string> observed_uids;
    /// Bays whose lane had an edit of ours in flight before this frame's
    /// readings were filed: a fingerprint change there is the edit's echo.
    std::unordered_set<int> edits_in_flight;
};

void AmsBackendCfs::handle_status(const nlohmann::json& params) {
    bool changed = false;
    // unit number -> bay bitmask, filled under mutex_ and dispatched after it.
    std::map<int, int> insert_probes;

    // Print-lifecycle input for the insert-probe gate. handle_status runs on the
    // main thread (the subscription defers every notify there, and on_started's
    // initial-state query response defers through the same token), so a
    // synchronous subject read is safe. A null api_ (unit-test rigs, cold boot)
    // means the lifecycle is unknown, treated as not holding the machine,
    // mirroring the filament-op guard's null path in ams_subscription_backend.
    bool print_holds_machine = false;
    if (api_) {
        print_holds_machine =
            job_holds_machine(api_->printer_state().print_state().get_print_lifecycle());
    }

    // Drop the previous frame's derived LOADED stamp before anything below
    // reads or rebuilds the slot vector, so the override/clear/mirror pass sees
    // firmware truth. apply_seated_slot_stamp_locked() at the bottom re-derives
    // it once both the box branch and the toolhead-sensor branch have run.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        clear_seated_slot_stamp_locked();
    }

    if (params.contains("box") && params["box"].is_object()) {
        handle_box_frame(params["box"], print_holds_machine, insert_probes);
        // Partial updates (measuring_wheel, etc.) change no state but still
        // re-pump the downstream sync.
        changed = true;
    }

    // Probe-on-insert. Firmware reports occupancy the moment a spool goes in but
    // does NOT read its RFID, so a tagged spool sits at vender "unknown" /
    // material_type "unknown" indefinitely and a stale override keeps painting
    // the lane. Diagnosed by cubewhy on prestonbrown/helixscreen#1077 and
    // reproduced on a K2 Plus with a genuine Creality tag.
    //
    // BOX_INFO_REFRESH is the whole sequence and all three steps are load
    // bearing — measured on a K2 Plus, bay C, red Creality PLA:
    //
    //   BOX_GET_RFID alone ................. no effect, tag stays unread
    //   BOX_SET_PRE_LOADING, then GET_RFID .. vender resolves to the tag payload
    //   BOX_GET_REMAIN_LEN before pre-load .. 100 (the "never measured" default)
    //   BOX_GET_REMAIN_LEN after pre-load ... 50  (the real measurement)
    //
    // So the pre-load is not an optional convenience to be skipped: it is what
    // makes the tag readable AND what produces the remaining-length figure.
    // Sending only the two read commands yields a probe that probes nothing.
    //
    // Once the tag lands, the changed RFID fingerprint makes
    // check_hardware_event_clear drop the stale override by itself.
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

    // The lane letter and the toolhead switch arrive on independent branches
    // above (and often on independent notifications), so the seated bay can
    // only be resolved once both have been applied. Same independence is why
    // the stock bypass derivation lives here too: it needs the sensor's
    // filament_loaded AND the box branch's lane state.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        apply_seated_slot_stamp_locked();
        derive_stock_bypass_locked();
    }

    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendCfs::handle_box_frame(const nlohmann::json& box, bool print_holds_machine,
                                     std::map<int, int>& insert_probes) {
    spdlog::trace("[AMS CFS] Received box data with {} keys", box.size());

    // Log box.filament_useup transitions with box-local context. Decoded
    // (2026-06-18, live K2 runout->reload): runout / path-empty signal —
    // 1 when no filament at the box gate (pre-load, runout), 0 when loaded
    // and feeding. Reads only the notification's own fields — no
    // system_info_ access, so no lock needed for the transition itself.
    if (box.contains("filament_useup") && box["filament_useup"].is_number()) {
        int useup = box["filament_useup"].get<int>();
        if (useup != last_filament_useup_) {
            // safe_int, not .value(): spdlog evaluates its arguments before it
            // consults the log level, so a null or wrong-typed "filament"/
            // "auto_refill"/"enable" would throw type_error.302 out of
            // handle_status in a release build too, not just under -vv.
            // NB these are the TOP-LEVEL box fields, documented as ints — not
            // the same-named per-unit "filament" letter, which is a string.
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
                // handle_status runs on the main thread, so the toast is raised directly.
                ToastManager::instance().show(ToastSeverity::WARNING, msg.c_str(), 10000);
            }
        }
    }

    const auto shape = cfs::classify_box_frame(box);
    const bool has_unit_data = shape.has_unit_data;
    // A `slots` array or a T{n} unit names the frame's schema. A frame with
    // neither is a delta of whichever schema the box spoke last: after a flat
    // frame, a frame carrying only temp_c is a flat frame, and after a T{n}
    // one, a frame carrying only filament_useup or map is a stock one.
    //
    // The Fork dialect belongs to the flat module, so a box speaking stock
    // again takes back the model's own dialect along with the schema.
    if (has_unit_data && schema_ != CfsSchema::Stock) {
        schema_ = CfsSchema::Stock;
        if (macro_variant_ == CfsMacroVariant::Fork) {
            macro_variant_ = model_macro_variant_;
        }
        fork_select_slot_ = false;
        fork_print_map_ = false;
        fork_box_links_ = false;
        spdlog::info("[AMS CFS] Stock box schema reported, flat state dropped");
    }
    const bool is_flat =
        detect_schema(box) == CfsSchema::Flat || (schema_ == CfsSchema::Flat && !has_unit_data);
    const bool is_full_update = shape.has_top_level || has_unit_data || is_flat;

    // Frames are deltas in both schemas, so the parse reads the box as the
    // merge of every frame since the session began or the schema changed. A
    // stock unit leaves only when a frame reports it disconnected.
    //
    // The two merges differ on purpose. A stock frame is merged recursively,
    // since a T{n} frame may name only the unit fields that changed. Klipper
    // diffs box.py's flat object per top-level field and sends each changed
    // field whole, so a flat field replaces its predecessor outright: a
    // recursive merge would keep a key that left a nested object (a deleted
    // `materials` entry) and erase an explicit null instead of storing it.
    if (is_flat) {
        if (!stock_box_state_.empty()) {
            stock_box_state_ = nlohmann::json::object();
        }
        if (!flat_box_state_.is_object()) {
            flat_box_state_ = nlohmann::json::object();
        }
        for (const auto& [key, value] : box.items()) {
            flat_box_state_[key] = value;
        }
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
        const nlohmann::json* boxes = helix::json_util::find_member(state, "boxes");
        fork_box_links_ = fork_api_revision(state) >= 2 && boxes && boxes->is_array();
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

    // Snapshot under the lock: pushed_material_codes_ is written by
    // push_slot_identity_to_firmware on the UI thread, and the parse
    // itself deliberately runs before the lock taken below. At most one
    // entry per bay (16), so the copy is not worth a second lock scope
    // further down.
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

    frame.box = &box;
    frame.state = &state;
    frame.is_flat = is_flat;
    frame.has_unit_data = has_unit_data;
    frame.print_holds_machine = print_holds_machine;
    frame.insert_probes = &insert_probes;
    frame.new_info = std::move(new_info);

    // Payload reads happen before the lock; the values converge under it with
    // everything else below.
    frame.external_index = is_flat ? find_external_slot_index(state) : -1;

    // Firmware-sourced mapping tick. box.map is what the CFS itself
    // reports — verified on a live K2: BOX_MODIFY_TN T1A=T1B echoed back
    // as a single-key delta in ~0.7s. This is what lets a remap restore
    // be confirmed against the box rather than against the optimistic
    // write set_tool_mapping() makes before sending (#1270). Bumped here
    // rather than inside parse_box_status because that parser is static.
    if (box.contains("map") && box["map"].is_object()) {
        ++firmware_map_generation_;
    }

    // Harvest the material_type codes this frame reported, for the
    // identity writeback's lookup chain (push_slot_identity_to_
    // firmware). Runs on the same pre-lock walk as the fingerprint
    // pass below; the merge itself happens under mutex_.
    frame.observed_codes =
        collect_observed_material_codes(box, *FilamentCatalog::load_codes_cached("cfs"));

    // Build observed per-slot RFID fingerprints for every unit present
    // in this notification. Slots that weren't included stay empty
    // (observed_uids stays at default ""), and empty-UID observations
    // are a no-op inside check_hardware_event_clear (no baseline
    // update, no clear) — exactly the behavior we want for incremental
    // updates that only touch a subset of units.
    auto& observed_uids = frame.observed_uids;
    if (is_flat) {
        // Each bay's fingerprint is filed under its firmware slot
        // number from flat_bay_indices(), the numbering
        // parse_flat_box_status gives the bay. The skips are the
        // parse's own, so a fingerprint can never address a different
        // bay than the parse put a spool on.
        const auto bay_indices = flat_bay_indices(box);
        auto slots_it = box.find("slots");
        if (slots_it != box.end() && slots_it->is_array()) {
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
            if (!box.contains(key) || !box[key].is_object())
                continue;
            const auto& unit_json = box[key];
            // safe_string for the same reason as the parse_box_status
            // unit loop: a null/wrong-typed `state` must degrade to
            // "disconnected", not throw out of handle_status.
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
    // Firmware's own account of every bay this frame described. What
    // makes this correct is the values, not the position: new_info is
    // what the parse just built out of the payload, where the
    // system_info_.units the resolve pass further down walks is the
    // struct apply_resolved_lane() has rewritten in place on every
    // previous frame. A translation reading that back would file a user's own
    // edit as something the box remembers.
    //
    // A bay this frame did not describe is not in new_info and is filed
    // nothing. One ingest replaces a source's record whole, so a lane
    // the box said nothing about keeps the reading it last stated.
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

                // What the box remembers reading off a tag, which is a
                // cache of a past declaration and never evidence of what is
                // loaded. `name` says which PRODUCT the bay holds, a
                // different question from what a spool is called.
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
                // The flat schema states what the box holds, set by
                // _BOX_SLOT_SET or read off a tag, without saying which, so
                // none of it is a tag reading.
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
                // The spool the tag record names. The fold above rebuilds the
                // reading from this frame alone, and nothing of ours writes the
                // record's serial back, so the id is this frame's too.
                if (const auto tag_spool = stock_tag_spoolman_id(box_state, slot.global_index)) {
                    tag_readings_[slot.global_index].spoolman_id = tag_spool;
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
    // A generic code names no brand: it is what an edit writes for a brand the
    // box has no code of, which the record holds. With no code at all the brand
    // is the parse's guess from the bay's vender entry ("unknown", a raw tag
    // id), which reads nothing off the spool and gives way to a brand the user
    // set.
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
        // When the record's edit writes a Generic box code, the box's upcoming
        // echo carries "Generic" (no brand); feed that into the shared rule so
        // the Generic-code clause lives in one place.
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
    // Conditional on the field still holding the value we decided on: a fresh
    // box frame filed between reading lane_sources() and acquiring the store's
    // lock (e.g. a newly read RFID tag) is left standing.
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

std::optional<helix::ams::TagReading> AmsBackendCfs::tag_reading(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = tag_readings_.find(slot_index);
    if (it == tag_readings_.end()) {
        return std::nullopt;
    }
    return it->second;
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

    // Bays that just went from empty to occupied and still carry no
    // resolved tag. Dispatched after the lock — execute_gcode must not
    // run under mutex_.
    *f.insert_probes = collect_insert_probes_locked(*f.box);

    converge_box_bypass_locked(f);
    const bool runout_field_present = apply_box_runout_locked(f);
    gate_insert_probes_locked(f);
    apply_box_active_slot_locked(f);

    // Runout-episode bookkeeping (#1390). Runs after the current_slot
    // update above so the edge capture reads this frame's settled
    // active lane, and before the convergence loop below so the strip
    // sees the captured lane.
    if (runout_field_present) {
        update_runout_episode_locked();
    }

    converge_box_lanes_locked(f);
}

void AmsBackendCfs::apply_box_units_locked(BoxFrame& f) {
    const auto& box = *f.box;
    const bool is_flat = f.is_flat;
    AmsSystemInfo& new_info = f.new_info;

    // Presence-gated, and independent of whether any unit is up. The box sends
    // the enable bit with its first full frame, often before a unit has
    // answered, and never again while it is unchanged, so a frame that drops
    // it here leaves the firmware's answer unread for good. A frame without
    // the bit says nothing about it: Moonraker subscribes `box: null`, and a
    // frame that changed only a slot omits the bit while both parsers default
    // it to off. Stock spells it auto_refill, the flat schema
    // runout_swap_enabled.
    if (box.contains("auto_refill") || (is_flat && box.contains("runout_swap_enabled"))) {
        system_info_.endless_spool_enabled = new_info.endless_spool_enabled;
        endless_spool_enable_reported_ = true;
    }

    // Read from the merged frames: a delta omits the box state while unchanged.
    // "None" is the box before discovery has run, as every Klipper start
    // publishes it, so it says nothing about the bus and the last reading
    // stands.
    const std::string bus_state = helix::json_util::safe_string(*f.state, "state", "");
    if (is_flat || bus_state == "connect") {
        bus_reported_empty_ = false;
    } else if (bus_state == "disconnect") {
        bus_reported_empty_ = true;
    }

    if (!new_info.units.empty()) {
        system_info_.units = std::move(new_info.units);
        system_info_.total_slots = new_info.total_slots;
        system_info_.tool_to_slot_map = std::move(new_info.tool_to_slot_map);
        // Presence-gated like filament_runout below: a stock delta
        // frame carries a changed T1 subtree but no same_material key
        // (the field rides full frames), and copying the parse's empty
        // defaults would silently revert OnWithoutBackup to plain On
        // until the firmware re-sends the list. Copy the grouping only
        // when this frame actually carried the field. A flat frame is
        // the one deliberate exception: it is a schema transition, not
        // a delta omission, and the flat dialect never sends
        // same_material - retaining stock-era grouping would answer
        // from a dead schema forever, so it is cleared.
        //
        // The flat swap plan follows the same presence rule: a delta
        // omitting `runout` keeps the last plan, an explicit null
        // (nothing loaded) clears it. Stock never publishes one. The
        // plan names bays, so it is read against the merged state: the
        // frame that changes it need not carry `slots`.
        if (is_flat) {
            system_info_.endless_spool_group_ids.clear();
            system_info_.endless_spool_groups_reported = false;
            if (box.contains("runout")) {
                flat_backup_edges_ = parse_flat_runout_edges(*f.state);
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
    // Stock K2 firmware publishes `box` whether or not a CFS is attached; with
    // none, the box reads "disconnect", every address "None", and the toolhead
    // takes only the external spool (#1904). A K2 with a CFS reports exactly
    // that from shortly after Klipper is ready until bus discovery reaches its
    // unit, so while printer.cfg registers a unit the frames alone decide
    // nothing until kRegisteredUnitSettle has passed (#1933). A unit seen this
    // session keeps its place in the list even when a later frame drops it, so
    // the verdict cannot flip back on a unit that went briefly quiet.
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
    const nlohmann::json params = {
        {"objects", nlohmann::json::object({{"configfile", nlohmann::json::array({"settings"})}})}};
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
            const bool chute = settings && cfs::has_chute_extrude_pos(*settings);
            token.defer("AmsBackendCfs::unit_registration", [this, registration, chute]() {
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    has_chute_extrude_pos_ = chute;
                }
                spdlog::info("[AMS CFS] Purge chute position {}",
                             chute ? "configured" : "not configured");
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

    // Bypass capability convergence. Two rules, one per dialect axis:
    //  - Flat: only the identified Fork dialect has a verified command
    //    for the holder (T<external>, registered by the port's own
    //    box.py). An unidentified Flat module keeps bypass off.
    //  - Stock: the first full box frame proves a CFS is attached, and
    //    every stock CFS machine pairs an external holder with the
    //    toolhead filament_sensor we already subscribe to — the
    //    sensor-derived bypass rule is available. There is no load
    //    command (Creality's own UI drives the box over RS-485), so
    //    enable_bypass() is a declaration backed by that sensor, not a
    //    gcode.
    if (is_flat) {
        external_slot_index_ = external_index;
        // The declaration is a stock-dialect concept; drop it if the
        // payload ever flips dialects mid-session so is_bypass_active()
        // cannot report a stale engage.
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

    // Cross-UI drift guard: has the CFS taken the feed back? The box
    // naming an ACTIVE BAY is that signal, and it is the only one that
    // means it.
    //
    // `enable` is not, because the box re-arms itself. Verified on a K2
    // Plus: bypass was declared (ENABLE=0) and restored cleanly across
    // one restart with the box still reporting enable=0, but by the next
    // restart enable had returned to 1 with no host command in between —
    // no BOX_ENABLE_CFS_PRINT anywhere in klippy.log, no disable_bypass()
    // in ours, and the prints in that window were plain Moonraker
    // start_print calls from a third-party client, which runs nothing
    // vendor-specific. Keying the drop on enable therefore discarded the
    // declaration on the first full frame after every restart (partial
    // frames omit the field, so it only ever bit at startup) and took
    // bypass down with it while the external spool was still feeding the
    // nozzle.
    //
    // current_slot >= 0 keys on the feed instead: an armed box with every
    // bay empty has taken nothing back, and a stood-down box with a lane
    // threaded and named active has.
    if (bypass_declared_ && new_info.current_slot >= 0) {
        bypass_declared_ = false;
        persist_bypass_declared_locked(false);
        spdlog::info("[AMS CFS] Bypass declaration dropped — bay {} is loaded, the "
                     "CFS has the feed back",
                     new_info.current_slot);
    }
}

bool AmsBackendCfs::apply_box_runout_locked(BoxFrame& f) {
    const auto& box = *f.box;
    const bool is_flat = f.is_flat;
    const AmsSystemInfo& new_info = f.new_info;

    // Deliberately do NOT touch filament_loaded here. box.filament is a
    // selection index, not a loaded flag (see parse_box_status). The
    // toolhead-sensor branch below is the sole writer of
    // filament_loaded — a box update lacking the sensor param must not
    // clobber the sensor-derived value.

    // Update runout flag only when the field was actually present.
    // Stock spells it filament_useup; the flat schema spells it
    // filament_detected, and reads it inverted (see the flat parse).
    // A delta carrying that key as null published no reading, so it is
    // gated out by the same optional the parse consults — the latch
    // keeps whatever the last frame with a real reading set.
    const bool runout_field_present =
        box.contains("filament_useup") || (is_flat && flat_gate_filament_present(box).has_value());
    if (runout_field_present) {
        system_info_.filament_runout = new_info.filament_runout;
    }
    return runout_field_present;
}

void AmsBackendCfs::gate_insert_probes_locked(BoxFrame& f) {
    auto& insert_probes = *f.insert_probes;
    const bool print_holds_machine = f.print_holds_machine;

    // Insert-probe gate (#1387): a box mid-operation answers an RFID
    // refresh with busy, firmware raises key843, and the failed probe
    // pins the bay's remain_len at 255, so a probe caught on an insert
    // edge must wait for an idle box. Two busy signals cover the
    // observed case:
    //  - filament_runout, the box-wide filament_useup latch above
    //  - print_holds_machine, read from the print lifecycle at the top
    //    of this function (NOT system_info_.action: CFS only sets that
    //    around our own dispatched scripts, so a runout pause leaves it
    //    IDLE)
    // Deferred, not dropped. Blocked probes park in deferred_probes_
    // and re-dispatch on the first later poll that reads idle, which
    // is also the settle the issue asked for: the deferral spans at
    // least one full status-poll cycle between the busy observation and
    // the probe, so no timer is needed. Entries leave the set on that
    // dispatch, giving each probe exactly one deferred retry and never
    // a loop; a bay probed again needs a fresh insert edge.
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
            // Idle again: release the deferred probes into this frame's
            // dispatch set. insert_probes from this frame's own edges
            // (if any) merge in by OR. A bay the user emptied while the
            // deferral was pending is dropped: its occupied edge is
            // long consumed and the spool is gone, so there is nothing
            // to probe.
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

    // Active slot from T{n}.filament field ("A"/"B"/"C"/"D"). When the
    // notification carried per-unit lane data but no unit reports an
    // active lane (current_slot < 0) and we're not mid-load, clear the
    // active selection. Driven solely by the per-unit T{n}.filament
    // letter — not box.filament, which is a stale selection index, not
    // a loaded flag. Gate on has_unit_data so a partial top-level-only
    // update (e.g. box:{filament:N} during a tool change) can't clobber
    // a still-valid active slot.
    // The -2 bypass sentinel (flat payload with loaded_slot naming the
    // external entry) takes the same copy path as a bay index — the
    // else branch would otherwise clobber it to -1.
    if (new_info.current_slot >= 0 || new_info.current_slot == -2) {
        system_info_.current_slot = new_info.current_slot;
        system_info_.current_tool = new_info.current_tool;
    } else if ((has_unit_data || is_flat) && system_info_.action != AmsAction::LOADING) {
        system_info_.current_slot = -1;
        system_info_.current_tool = -1;
    }
}

void AmsBackendCfs::converge_box_lanes_locked(BoxFrame& f) {
    const auto& observed_uids = f.observed_uids;

    // Lane resolve convergence point. Firmware-sourced fields are now
    // written to system_info_.units; run the hardware-event check FIRST
    // (so it sees firmware truth, not the resolved view) and
    // apply_resolved_lane AFTER (so the final SlotInfo visible via
    // get_slot_info reflects the lane's declared values).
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
            // The insert rule after them: a swap the fingerprint path
            // may already have cleared is re-cleared harmlessly here,
            // while an untagged insert is this path's alone to notice.
            cleared |= note_insert_edge_locked(slot, global_idx);

            // Mirror the box's colour/material into lane_data so
            // OrcaSlicer's MoonrakerPrinterAgent sees the spool. Runs
            // BEFORE apply_resolved_lane so the values reflect firmware,
            // not the resolved view. FillUnsetOnly: an edit writes both
            // to the box and to the record itself, and a material the box
            // has no code for lives only in the record.
            //
            // The runout strip (#1390) runs inside the same !cleared
            // gate and before the mirror: it POSTs the stripped record,
            // which must not race a clear's DELETE, and the mirror must
            // read the already-stripped override.
            //
            // Skipped on a parse that cleared: a clear fires clear_async
            // (DELETE) and the mirror fires save_async (POST) against
            // the SAME lane_data key. Both are async and independently
            // ordered, so issuing them together is a write race whose
            // outcome depends on which reply Moonraker processes last -
            // a DELETE landing second silently drops the record we just
            // published. The next poll republishes from firmware truth
            // with the delete already settled.
            // Not before the first read of the records lands: the read
            // replaces overrides_, and a mirror save from an empty map would
            // post a bare record over the stored one.
            if (!cleared && lane_records_ready()) {
                strip_spoolman_link_on_runout_locked(slot, global_idx);
                helix::ams::mirror_firmware_to_lane_data(
                    override_store_.get(), overrides_, global_idx, slot.color_rgb, slot.material,
                    slot.status == SlotStatus::AVAILABLE, helix::ams::MirrorPolicy::FillUnsetOnly,
                    backend_log_tag());
            }
            apply_resolved_lane(slot, global_idx);
        }
    }
}

void AmsBackendCfs::apply_filament_sensor(const cfs::FilamentSensorDelta& sensor) {
    // filament_detected: Klipper publishes this as null until the sensor takes
    // its first reading, which reads as absent: a null means "no reading", not
    // "no filament", so there is no safe default here and the previous value
    // stands.
    if (!sensor.filament_detected) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    const bool detected = *sensor.filament_detected;
    system_info_.filament_loaded = detected;

    // The filament_switch_sensor sits at the toolhead extruder. It trips at the
    // END of CR_BOX_EXTRUDE — long before the load sequence's CR_BOX_WASTE +
    // CR_BOX_FLUSH (~109 mm @ 240 °C, ~3 min) actually finishes. Don't flip
    // `action` here: completion semantics live in `dispatch_action_script`'s
    // gcode-script success callback, which fires when Klipper drains the *entire*
    // script. We just mirror the live filament-present flag.

    // Drive phase synthesis off the transition.
    if (detected != last_filament_detected_) {
        on_filament_transition_locked(detected);
    }
    last_filament_detected_ = detected;
    // A real boolean landed, so last_filament_detected_ is now an observation
    // rather than its default. Phase verification refuses to judge anything
    // until this flips.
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

    // Both halves are required. The T{n}.filament letter alone is a lane
    // SELECTION — CFS reports it through a load that has not yet reached the
    // extruder, and on K1 for a merely cassette-staged slot (#968) — so only
    // the toolhead filament_switch_sensor makes it a seat.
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

// --- State queries ---

double AmsBackendCfs::printable_y_shrink_mm() const {
    return cfs_k1_upgrade_y_shrink_mm(PrinterDetector::is_creality_k1());
}

AmsSystemInfo AmsBackendCfs::get_system_info() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_;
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

// --- Path segments ---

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
        // Active slot with filament loaded at nozzle = full path
        if (is_active && system_info_.filament_loaded) {
            return PathSegment::NOZZLE;
        }
        // Active slot during loading = show at hub (in transit)
        if (is_active && system_info_.action == AmsAction::LOADING) {
            return PathSegment::HUB;
        }
        return PathSegment::HUB;
    case SlotStatus::LOADED:
        // The box says this bay feeds the toolhead; a toolhead switch that has
        // read empty says the strand has not reached it (after the cut, before
        // the retract ends, or while the box feeds it). A switch that has not
        // reported leaves the box's word.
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

// --- Operations ---

bool AmsBackendCfs::flat_schema_verified() const {
    // A flat box paired with the Fork dialect is fully driveable — the command
    // set is verified against the module's own registration table. Only a flat
    // box we cannot identify stays gated: emitting the stock CR_BOX_*/BOX_*
    // sequences at an unknown module sends commands it may not define.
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

AmsError AmsBackendCfs::do_load_filament(int slot_index) {
    auto err = reject_if_flat_schema("Load");
    if (err.result != AmsResult::SUCCESS)
        return err;

    // The bypass sentinel is a target, not a bad slot. load_gcode() resolves
    // through CfsMaterialDb::slot_to_tnn(), which has no TNN for it, so this
    // used to fall straight into invalid_slot — there was no way to load an
    // external spool through the app, which also meant no way to reach a state
    // where the bypass UNLOAD could be exercised. Fork excluded: its own
    // T<external> command owns the attended load (see enable_bypass()).
    const bool bypass =
        slot_index == helix::ui::kExternalSpoolSlot && macro_variant_ != CfsMacroVariant::Fork;

    // The bound is the attached unit count (the TNN alphabet while the box
    // size is unknown), so a 4-slot CFS refuses index 7 here instead of
    // dispatching a load script for a bay that is not there.
    int max_slot;
    int firmware_slot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        max_slot = slot_index_bound_locked() - 1;
        if (!bypass) {
            if (auto err = validate_slot_index_locked(slot_index); !err.success()) {
                return err;
            }
        }
        firmware_slot = firmware_slot_locked(slot_index);
    }

    std::string gcode;
    if (bypass) {
        const bool has_load_material =
            helix::MacroParamCache::instance().has_macro("load_material");
        gcode = bypass_load_gcode(macro_variant_, has_load_material);
        spdlog::info("[AMS CFS] Bypass load — external spool, via {}",
                     has_load_material ? "LOAD_MATERIAL" : "fallback feed");
    } else {
        gcode = load_gcode(firmware_slot, macro_variant_, fork_select_slot_);
    }

    if (gcode.empty()) {
        if (!bypass && firmware_slot < 0) {
            return firmware_slot_unknown(slot_index);
        }
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, max_slot);
    }

    // Declaring bypass stood the box down with BOX_ENABLE_CFS_PRINT ENABLE=0,
    // and a bay cannot feed until it is re-armed. plan_load() now routes a
    // NAMED lane here even while bypass is declared — it refuses only when the
    // bypass spool still crosses the toolhead — so the stand-up has to happen
    // on the way in. Prepended to the same script rather than sent as its own
    // RPC, so it cannot land after the feed it is supposed to enable.
    //
    // Flat schema is excluded for the same reason disable_bypass() excludes it:
    // that dialect has no BOX_ENABLE_CFS_PRINT and drives bypass through
    // BOX_UNLOAD instead.
    if (!bypass) {
        bool rearm = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            rearm = bypass_declared_ && schema_ != CfsSchema::Flat;
            if (rearm) {
                bypass_declared_ = false;
                persist_bypass_declared_locked(false);
            }
        }
        if (rearm) {
            gcode = "BOX_ENABLE_CFS_PRINT ENABLE=1\n" + gcode;
            spdlog::info("[AMS CFS] Lane {} load under a declared bypass — "
                         "re-arming CFS print feed and clearing the declaration",
                         slot_index);
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::LOADING;
        system_info_.current_slot = slot_index;
        begin_phase_tracking();
        apply_synthesized_action_locked();
        // Optimistic current_slot move with no status frame behind it — keep
        // the stamp on the same bay the aggregate now names.
        apply_seated_slot_stamp_locked();
    }
    return dispatch_action_script(std::move(gcode));
}

AmsError AmsBackendCfs::do_unload_filament(int slot_index) {
    auto err = reject_if_flat_schema("Unload");
    if (err.result != AmsResult::SUCCESS)
        return err;

    // The slot used to be discarded here, on the premise that CFS ignores it and
    // runs one unload script. True for a bay, wrong for the bypass sentinel: the
    // bay script's retract is keyed on a TNN and no-ops with the box stood down.
    // Fork is excluded because its BOX_UNLOAD selects the external branch itself
    // from loaded_slot — the same split disable_bypass() already makes.
    const bool bypass =
        slot_index == helix::ui::kExternalSpoolSlot && macro_variant_ != CfsMacroVariant::Fork;

    std::string gcode;
    if (bypass) {
        const bool has_quit_material =
            helix::MacroParamCache::instance().has_macro("quit_material");
        gcode = bypass_unload_gcode(macro_variant_, has_quit_material);
        spdlog::info("[AMS CFS] Bypass unload — external spool, via {}",
                     has_quit_material ? "QUIT_MATERIAL" : "fallback cut+retract");
    } else {
        gcode = unload_gcode(macro_variant_);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::UNLOADING;
        begin_phase_tracking();
        // After begin_phase_tracking(), which resets the tracker wholesale.
        phase_tracker_.bypass_unload = bypass;
        apply_synthesized_action_locked();
    }
    return dispatch_action_script(std::move(gcode));
}

AmsError AmsBackendCfs::do_select_slot(int) {
    return AmsErrorHelper::not_supported("CFS loads directly");
}

AmsError AmsBackendCfs::do_change_tool(int tool) {
    auto err = reject_if_flat_schema("Tool change");
    if (err.result != AmsResult::SUCCESS)
        return err;

    bool needs_unload = false;
    int firmware_slot;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        firmware_slot = firmware_slot_locked(tool);
        // Cut-first decision centralized in needs_unload_before_load(): on K1 CFS
        // current_slot reports a *preloaded* (cassette-staged) slot with the
        // nozzle still empty, so the K1 override keys on filament_loaded only
        // (avoids the "hallucinated cut on an empty nozzle" the reporter saw,
        // #968). K2 retains the filament_loaded || current_slot >= 0 behavior.
        //
        // Safe under mutex_ — CFS does not override get_unit_topology(), so the
        // base's per-lane arm reaches only the inline get_topology() constant.
        needs_unload = needs_unload_before_load(system_info_, tool);
    }

    // `tool` is a routing key over firmware's T0-T15 table, not a bay index:
    // plan_load() feeds a lane's mapped_tool here verbatim, and that key can
    // sit high while fewer units are attached. The 1:1 slot identity (CFS bays
    // map 1:1 to tools) is what lets the builders below encode it as a bay
    // TNN; encodability is the only bound a key needs.
    std::string gcode = needs_unload ? swap_gcode(firmware_slot, macro_variant_, fork_select_slot_)
                                     : load_gcode(firmware_slot, macro_variant_, fork_select_slot_);
    if (gcode.empty()) {
        if (firmware_slot < 0) {
            return firmware_slot_unknown(tool);
        }
        // 15 = the last encodable TNN index; slot_to_tnn refuses anything past it.
        return AmsErrorHelper::invalid_slot(lane_noun(), tool, 15);
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::LOADING;
        system_info_.current_slot = tool;
        begin_phase_tracking();
        apply_synthesized_action_locked();
        // Same as load_filament: the aggregate moved without a status frame.
        apply_seated_slot_stamp_locked();
    }
    return dispatch_action_script(std::move(gcode));
}

AmsError AmsBackendCfs::reset() {
    auto err = check_preconditions();
    if (err.result != AmsResult::SUCCESS)
        return err;
    const std::string gcode = reset_gcode(macro_variant_);
    if (gcode.empty()) {
        // Nothing to clear on this dialect: re-read the box so the sidebar
        // shows what the firmware holds now.
        query_box_state();
        return AmsErrorHelper::success();
    }
    return execute_gcode(gcode);
}

AmsError AmsBackendCfs::recover() {
    auto err = check_preconditions();
    if (err.result != AmsResult::SUCCESS)
        return err;
    return execute_gcode(recover_gcode(macro_variant_));
}

void AmsBackendCfs::on_klipper_restarted() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        end_phase_tracking();
    }
    // Discovery runs again on every Klipper start, and the address table may
    // have changed with the SAVE_CONFIG that restarted it.
    begin_unit_settle();
    AmsSubscriptionBackend::on_klipper_restarted();
}

AmsError AmsBackendCfs::cancel() {
    auto err = check_preconditions();
    if (err.result != AmsResult::SUCCESS)
        return err;
    return execute_gcode("CANCEL_PRINT");
}

// --- apply_user_edit ---

namespace {

/// Put @p info's filament fields on @p bay, covering every SlotInfo field the
/// caller may have set, so get_slot_info returns them at once.
void write_filament_fields(SlotInfo& bay, const SlotInfo& info) {
    helix::ams::copy_resolver_owned_identity(bay, info);
}

} // namespace

SlotInfo* AmsBackendCfs::bay_locked(int slot_index) {
    // Find the unit and local slot for this global index
    for (auto& unit : system_info_.units) {
        int first = unit.first_slot_global_index;
        int last = first + static_cast<int>(unit.slots.size()) - 1;
        if (slot_index >= first && slot_index <= last) {
            return unit.absent ? nullptr : &unit.slots[slot_index - first];
        }
    }
    return nullptr;
}

AmsError AmsBackendCfs::apply_user_edit(int slot_index, const SlotInfo& info) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (bay_locked(slot_index) == nullptr) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index,
                                                system_info_.total_slots - 1);
        }
    }
    // A box write changes the same-material refill groups, and a cleared bay
    // its remaining length, under a print that may be drawing on them.
    if (print_holds_printer()) {
        return AmsError(AmsResult::WRONG_STATE, "CFS slot write refused during a print",
                        lv_tr("the CFS can't change a slot while a print is running"), "",
                        slot_index);
    }

    // The Fork module stores a material uppercased, so that is the spelling
    // the lane waits for and the record carries.
    SlotInfo written = info;
    if (macro_variant_ == CfsMacroVariant::Fork) {
        written.material = helix::text_io::to_upper(info.material);
    }

    // The box holds the colour and material, so the edit goes to the box; the
    // lane shows it as pending until the box restates it. What the box holds
    // no field for (brand, spool, weights, temperatures, a material it has no
    // code for) lives in the lane record, which also gives slicers the colour
    // and material, and is saved once Klipper has run the write: a write it
    // rejects saves nothing.
    auto record = record_once_written(slot_index, written);
    auto on_written = [this, slot_index, written, record]() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (SlotInfo* target = bay_locked(slot_index)) {
                write_filament_fields(*target, written);
            }
        }
        record();
    };
    if (auto err = push_slot_identity_to_firmware(slot_index, written, on_written,
                                                  withdraw_edit_if_rejected(slot_index));
        !err.success()) {
        return err;
    }
    if (written.material != info.material) {
        helix::ams::file_pending(
            lane_id(slot_index),
            helix::ams::user_edit_observation(info, written, /*spool_owns_linked_fields=*/false));
    }
    spdlog::info("[AMS CFS] Updated slot {} info: {} {}", slot_index, info.material,
                 info.color_name);
    emit_event(kEventSlotChanged, std::to_string(slot_index));
    return AmsErrorHelper::success();
}

std::string AmsBackendCfs::material_code_locked(const std::string& material,
                                                const std::string& brand,
                                                const std::string& catalog_id,
                                                MaterialCodeReach reach) const {
    if (material.empty()) {
        return {};
    }
    const auto catalog = FilamentCatalog::load_codes_cached("cfs");
    // A catalog id in the full form this box reported it, else the form
    // Creality's generic codes take on the box (a 0 prefix: "000001" is
    // Generic PLA in a K1's tn_data.json). Another brand's prefix digit is the
    // box's own, so an unreported branded code is never written.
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

    // Most to least specific: the catalog product picked, a code this box
    // reported for the brand and material, the generic code for the material,
    // any code this box reported for the material.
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
    // The box pairs spools for its refill by code, so a recycled grade it has
    // no code of goes out as the material it is a recycling of. Any other
    // name it has no code for (a finish, a filler, a hardness) goes out as
    // none: a code of its base polymer would pair it with plain stock.
    if (reach == MaterialCodeReach::OrRecycledBase) {
        if (const std::string base = filament::recycled_polymer(material); !base.empty()) {
            return material_code_locked(base, {}, {}, MaterialCodeReach::ExactOnly);
        }
    }
    return {};
}

void AmsBackendCfs::expect_box_to_restate_locked(int slot_index, std::string uid) {
    unconfirmed_writes_[slot_index] = UnconfirmedWrite{
        std::move(uid), std::chrono::steady_clock::now() + helix::ams::kPendingWriteTimeout};
}

AmsError AmsBackendCfs::push_slot_identity_to_firmware(
    int global_index, const SlotInfo& info, helix::SharedCallback<void()> on_written,
    helix::SharedCallback<void(const MoonrakerError&)> on_rejected) {
    // Validate slot index BEFORE formatting the gcode — invalid args trigger
    // an unhandled TypeError in box_wrapper that Klipper escalates to
    // invoke_shutdown. The bound is the attached unit count (the TNN alphabet
    // while the box size is unknown), so a write for a bay the box has not
    // reported never leaves the app. A malformed frame inflating total_slots
    // past the TNN alphabet is still caught by the static gcode builders,
    // which refuse anything they cannot encode.
    if (auto err = validate_slot_index(global_index); !err.success()) {
        return err;
    }

    // The Fork module holds every identity field a slot has.
    if (macro_variant_ == CfsMacroVariant::Fork) {
        int firmware_slot;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            firmware_slot = firmware_slot_locked(global_index);
        }
        if (firmware_slot < 0) {
            return firmware_slot_unknown(global_index);
        }
        // box.py stores MATERIAL through Python's Unicode upper(), and the
        // lane waits for it to restate text_io::to_upper()'s ASCII-only
        // spelling. Those agree on ASCII alone, so a material outside it is
        // refused rather than left Pending. BRAND and NAME are stored as sent.
        if (std::any_of(info.material.begin(), info.material.end(),
                        [](char c) { return static_cast<unsigned char>(c) > 0x7F; })) {
            return AmsError(AmsResult::WRONG_STATE,
                            "_BOX_SLOT_SET material '" + info.material + "' is not ASCII",
                            lv_tr("the CFS material name can't use accented or non-Latin letters"),
                            "", global_index);
        }
        // `_BOX_SLOT_SET` cannot go without its MATERIAL, so one Klipper would cut
        // the line at refuses the whole write.
        if (helix::text_io::klipper_cuts_line_in(info.material)) {
            return AmsError(AmsResult::WRONG_STATE,
                            "_BOX_SLOT_SET material '" + info.material +
                                "' holds a character Klipper cuts the line at",
                            lv_tr("Couldn't save the material name"), "", global_index);
        }
        // `_BOX_SLOT_SET` requires a colour and stores whatever it is given,
        // so an edit naming none keeps the colour the box holds (or, with
        // none, the module's own unset grey) rather than writing the "no
        // colour" sentinel as a real one.
        uint32_t color_rgb = info.color_rgb;
        if (!helix::ams::is_declarable_color(color_rgb)) {
            const auto firmware = helix::ams::lane_sources(lane_id(global_index)).firmware;
            if (firmware && firmware->color_rgb) {
                color_rgb = *firmware->color_rgb;
            }
        }
        // `_BOX_SLOT_SET` requires a material, so an edit that empties it
        // empties the slot's profile. NAME is the product the bay holds, which
        // the box reports back as the product (file_box_readings), so a catalog
        // pick writes the product's name; without one, the spool's own name.
        const std::string& name = info.product_name.empty() ? info.spool_name : info.product_name;
        const std::string gcode = info.material.empty()
                                      ? "_BOX_SLOT_CLEAR SLOT=" + std::to_string(firmware_slot)
                                      : slot_set_gcode(firmware_slot, info.material, color_rgb,
                                                       info.brand, name, info.spoolman_id);
        if (gcode.empty()) {
            return AmsErrorHelper::invalid_slot(lane_noun(), global_index,
                                                system_info_.total_slots - 1);
        }
        if (auto err = execute_gcode(gcode, on_written, on_rejected, /*silent=*/false);
            !err.success()) {
            return err;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        expect_box_to_restate_locked(
            global_index, info.material.empty()
                              ? std::string{}
                              : compose_cfs_flat_uid(helix::text_io::to_upper(info.material),
                                                     /*has_color=*/true, color_rgb));
        return AmsErrorHelper::success();
    }

    // A flat box we could not identify has no verified write command.
    if (auto err = reject_if_flat_schema("Slot edit"); !err.success()) {
        return err;
    }

    const int unit = (global_index / 4) + 1;           // 1..4
    const char slot_letter = 'A' + (global_index % 4); // A..D
    const std::string target =
        "BOX_MODIFY_TN_DATA ADDR=" + std::to_string(unit) + " NUM=" + slot_letter + " PART=";

    // A material the box has a code for is written as that code, an emptied
    // one as the box's own "-1", and one it has no code for is not written:
    // the lane record holds it, and the parse lets the record's material stand
    // over the code the box still carries.
    std::string material_data;
    std::string base_material;
    bool tag_seated = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto occupied = bay_occupied_.find(global_index);
        tag_seated = occupied != bay_occupied_.end() && occupied->second;
        material_data = info.material.empty()
                            ? std::string("-1")
                            : material_code_locked(info.material, info.brand, info.catalog_id);
        // Presence must know a code on an untagged bay is ours, not a tag
        // read (see pushed_material_codes_). A bay whose last reading was a
        // real code is tagged, and its relabel must not unsuppress the
        // untagged remain_len fallback.
        const auto base = rfid_tracker_.baseline(global_index);
        base_material = base ? base->substr(0, base->find('|')) : std::string{};
        if (material_data.empty() || material_data == "-1") {
            pushed_material_codes_.erase(global_index);
        } else if (is_material_code_sentinel(base_material) ||
                   pushed_material_codes_.count(global_index) != 0) {
            pushed_material_codes_[global_index] = material_data;
        }
    }

    // color_value is 7 hex chars: a constant 0 nibble, then RGB, the
    // firmware's own "0RRGGBB" format. A cleared colour is the box's "-1".
    char color_data[16];
    if (helix::ams::is_declarable_color(info.color_rgb)) {
        std::snprintf(color_data, sizeof(color_data), "0%06X", info.color_rgb & 0xFFFFFFu);
    } else {
        std::snprintf(color_data, sizeof(color_data), "-1");
    }

    std::string gcode;
    if (!material_data.empty()) {
        gcode += target + "material_type DATA=" + material_data + "\n";
    }
    gcode += target + "color_value DATA=" + color_data;
    // Once the code reads unset, a seated tag's latched remain_len would keep
    // the pulled spool reading present (the untagged presence fallback,
    // #1077), so an emptied material forgets the length too.
    if (material_data == "-1" && tag_seated) {
        gcode += "\n" + target + "remain_len DATA=-1";
    }
    spdlog::debug("{} writing slot {} identity: material_type={} color={}", backend_log_tag(),
                  global_index, material_data.empty() ? "(record only)" : material_data,
                  color_data);

    if (auto err = execute_gcode(gcode, on_written, on_rejected, /*silent=*/false);
        !err.success()) {
        std::lock_guard<std::mutex> lock(mutex_);
        pushed_material_codes_.erase(global_index);
        return err;
    }
    {
        // The fingerprint the box will report, spelled as build_cfs_slot_uid
        // spells it: "-1" reads as no half, and an unwritten material keeps
        // the half the box reported last.
        const std::string material_half =
            material_data.empty() ? base_material : (material_data == "-1" ? "" : material_data);
        const std::string color_half = color_data[0] == '-' ? "" : color_data;
        std::lock_guard<std::mutex> lock(mutex_);
        expect_box_to_restate_locked(global_index, material_half.empty() && color_half.empty()
                                                       ? std::string{}
                                                       : material_half + "|" + color_half);
    }

    // Refresh the box's auto-refill equivalence groups. same_material
    // membership requires EXACT color equality, so this write changed group
    // membership — and Creality's own master-server sends this command
    // immediately after its BOX_MODIFY_TN_DATA writes on both families ([A]:
    // string tables in CR4CU220812S11 V2.3.5.34 and CR0CN240110C10 V1.1.4.11).
    // Fire-and-forget like the vendor's own call.
    execute_gcode("BOX_UPDATE_SAME_MATERIAL_LIST");
    return AmsErrorHelper::success();
}

AmsError AmsBackendCfs::can_set_tool_mapping(int tool_number, int slot_index) const {
    // slot_index names a bay, so its bound is the attached unit count (the
    // TNN alphabet while the box size is unknown): a remap naming a bay on an
    // unattached unit is refused instead of leaving firmware's routing table
    // pointing at a bay that cannot feed.
    // tool_number is a routing-table KEY, not a bay: the T0-T15 key space
    // exists wherever firmware's map says it does — a slicer-driven remap or
    // Creality's own UI can hold a high key while fewer units are attached —
    // so its bound is the TNN alphabet.
    // Only the native route writes a table; a Fork pre-print map is sent by
    // build_preprint_gcode() and has no BOX_MODIFY_TN to send here.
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
    // CFS exposes per-print tool→slot remap via the BOX_MODIFY_TN gcode (format
    // observed in box_wrapper.cpython-39.so: "BOX_MODIFY_TN %s=%s"). Both sides
    // use the TNN notation (T1A..T4D) that matches the box.map JSON keys/values
    // returned by Moonraker.
    //
    // Example: set_tool_mapping(0, 5) sends "BOX_MODIFY_TN T1A=T2B" — when the
    // slicer emits T0/T1A, the CFS routes from physical slot T2B (index 5).
    if (auto err = can_set_tool_mapping(tool_number, slot_index); !err.success()) {
        return err;
    }
    const std::string tool_tnn = CfsMaterialDb::slot_to_tnn(tool_number);
    const std::string slot_tnn = CfsMaterialDb::slot_to_tnn(slot_index);

    // Optimistic local update so get_tool_mapping() reflects the new mapping
    // immediately for UI/restore-snapshot reads. The next box-status websocket
    // update will re-confirm (or correct, if Klipper rejected the BOX_MODIFY_TN
    // for some reason) — firmware remains the source of truth.
    //
    // Both directions move together (assign_tool_slot), because the AMS panel's
    // lane badge reads mapped_tool while the filament panel's op buttons read
    // tool_to_slot_map. Writing the forward entry alone left the badge on the
    // lane the tool was moved AWAY from until the next box frame — and on K1,
    // whose box status carries no `map` field at all, no such frame ever
    // arrives (see reports_firmware_tool_mapping).
    //
    // Only lanes the current parse actually knows about can be recorded: a
    // forward entry naming a lane with no SlotInfo has no reverse counterpart
    // to pair with, and resolve_op_button_slot() would hand the filament panel
    // a slot index that get_slot_global() answers with nullptr. The guard
    // above refuses bays past the attached count only once a frame has been
    // parsed; this re-read catches the two windows the guard cannot — a unit
    // detaching between that check and this lock, and a remap issued before
    // the first box frame — where the command still goes out but the local
    // map stays untouched until a frame confirms where the lanes actually are.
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
        // #968 — this is NOT a no-op on K1, despite the reporter observing that
        // "nothing happened". The command updates the wrapper's remap table and
        // persists all 16 keys to creality/userdata/box/tn_data.json; it simply
        // prints nothing to the console, so a bare invocation looks inert.
        //
        // It also lands where we want it. The remap exists for the SLICER's
        // in-print tool changes, and those arrive as T0..T15, which is exactly
        // the firmware entrypoint that resolves Tnn_map. (Our own manual
        // load/swap addresses BOX_EXTRUDE_MATERIAL TNN=<physical> directly and
        // bypasses the table — correct, since we already know the slot.)
        //
        // What is genuinely K1-specific is the lack of an echo: no box frame
        // carrying the updated map ever arrives, which is why
        // reports_firmware_tool_mapping() stays false here. The optimistic local
        // update above is therefore the only confirmation the UI will get.
        // See docs/devel/printer-research/CREALITY_CFS_K1_INTERNALS.md § Tool remap.
        spdlog::debug("[AMS CFS] K1 firmware: BOX_MODIFY_TN persists silently and applies to "
                      "the slicer's T0-T15 changes; no confirming box frame will follow.");
    }
    return execute_gcode(cmd);
}

// --- Bypass / external spool ---

void AmsBackendCfs::derive_stock_bypass_locked() {
    // Stock-dialect bypass state machine, driven by the two signals no stock
    // firmware joins for us: the toolhead filament_switch_sensor (filament at
    // the nozzle) and the box's active-lane report (current_slot).
    //
    // ARMED by the user's declaration only. "Filament present with no active
    // lane" is ambiguous on its own — it is also the #1199 state where the
    // box drops its lane report while bay filament stays threaded, which must
    // stay -1 (no bay may claim it, and neither may bypass). The declaration
    // is what says "the next filament the sensor sees is mine". Engaged maps
    // to the -2 sentinel; filament gone while -2 maps back, so the state does
    // not outlive the spool.
    //
    // Flat/Fork is excluded: that firmware reports the external slot directly
    // via loaded_slot, and this derivation would race it. The action guard
    // keeps a mid-load sensor rise (feed reaches the toolhead before the box
    // frame naming the bay) from reading as a bypass engage.
    //
    // With no unit on the bus no bay can claim the filament, so the sensor
    // alone is unambiguous and needs no declaration.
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
    // The value written holds until a read returns it, the write fails, or a
    // read issued after the write's ack returns something else, so a read that
    // left before the write landed cannot flip the toggle back, and a later
    // write from another screen still wins.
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
                // A printer nobody declared bypass on has no key, so it is
                // written once, as false, while this client holds no
                // declaration (a pending one of its own is held as declared).
                // Not a declaration of this client's: a read of another
                // client's true right after it is adopted as usual.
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

AmsError AmsBackendCfs::enable_bypass() {
    auto err = check_preconditions();
    if (err.result != AmsResult::SUCCESS) {
        return err;
    }

    // With no unit on the bus the external spool is the only path: there is
    // nothing to stand down or re-arm, and a BOX_ENABLE_CFS_PRINT would reach
    // an empty bus. Reachable only through the force override.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.external_spool_only) {
            return AmsErrorHelper::not_supported("Bypass with no CFS unit");
        }
    }

    // Same policy as the other capability questions: the user's force override
    // is folded in by bypass_available_for, never written into
    // supports_bypass itself.
    if (!helix::bypass_available_for(system_info_)) {
        return AmsError(AmsResult::NOT_SUPPORTED, "Bypass not supported",
                        lv_tr("No verified bypass command for this CFS firmware"), "");
    }

    // Filament still loaded from a bay is the caller's problem on backends
    // that refuse chaining (#1229 discipline); CFS allows it, and the sidebar
    // unloads first, but refuse here anyway so a direct API caller cannot
    // strand bay filament behind an external feed.
    if (system_info_.filament_loaded && system_info_.current_slot >= 0) {
        return AmsError(AmsResult::WRONG_STATE, "Filament is loaded",
                        lv_tr("Unload the CFS filament before enabling bypass"), "");
    }

    if (schema_ == CfsSchema::Flat) {
        // Fork dialect: the firmware owns the whole attended flow. Selecting
        // the external slot heats, moves to the wastebin, then waits (EXTERNAL_WAIT = 30 s in
        // box.py) for the user to insert filament before feeding — a gcode
        // that legitimately blocks, so it goes through dispatch_action_script
        // for the homing/verification plumbing like every other CFS action.
        if (macro_variant_ != CfsMacroVariant::Fork || external_slot_index_ < 0) {
            return AmsError(AmsResult::NOT_SUPPORTED, "Bypass not supported",
                            lv_tr("This CFS firmware exposes no external spool slot"), "");
        }
        std::string gcode = fork_slot_gcode(external_slot_index_, fork_select_slot_);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            system_info_.action = AmsAction::LOADING;
            begin_phase_tracking();
        }
        spdlog::info("[AMS CFS] Enabling bypass via fork {} (attended load)", gcode);
        return dispatch_action_script(std::move(gcode));
    }

    // Stock dialect: no Klipper-side command loads from the holder (Creality's
    // own UI drives the box over RS-485), so the load itself is the user
    // hand-feeding. But the box MUST be stood down first — with `enable` left
    // at 1 it stays an active agent: print-file tool changes still route
    // through its feed path and a toolhead-sensor runout still runs
    // BOX_CHECK_MATERIAL_REFILL, either of which drives bay filament into a
    // tube the external spool already occupies. BOX_ENABLE_CFS_PRINT ENABLE=0
    // is [A]-verified on both families (K2 command table; K1 .so symbol list
    // carries both the name and the ENABLE parameter token). Plain
    // execute_gcode, not dispatch_action_script — it is a state flag, not a
    // motion, same as the auto-refill setter.
    {
        auto err = execute_gcode("BOX_ENABLE_CFS_PRINT ENABLE=0");
        if (err.result != AmsResult::SUCCESS) {
            return err;
        }
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++bypass_request_;
        bypass_declared_ = true;
        persist_bypass_declared_locked(true);
        derive_stock_bypass_locked();
    }
    spdlog::info("[AMS CFS] Bypass enabled (stock dialect): CFS print feed stood down, "
                 "declaration latched — feed the external spool by hand");
    return AmsErrorHelper::success();
}

AmsError AmsBackendCfs::disable_bypass() {
    auto err = check_preconditions();
    if (err.result != AmsResult::SUCCESS) {
        return err;
    }

    // With no unit on the bus the external spool is the only path: there is
    // nothing to stand down or re-arm, and a BOX_ENABLE_CFS_PRINT would reach
    // an empty bus. Reachable only through the force override.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.external_spool_only) {
            return AmsErrorHelper::not_supported("Bypass with no CFS unit");
        }
    }

    if (schema_ == CfsSchema::Flat) {
        // BOX_UNLOAD's external branch heats, retracts, cuts, pulls the
        // filament clear and waits for the user to remove it — the same
        // command the bay unload uses, selected by the firmware from
        // loaded_slot.
        if (!is_bypass_active()) {
            return AmsErrorHelper::success();
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            system_info_.action = AmsAction::UNLOADING;
            begin_phase_tracking();
        }
        return dispatch_action_script(unload_gcode(macro_variant_));
    }

    uint64_t request = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!bypass_declared_ && system_info_.current_slot != -2) {
            return AmsErrorHelper::success();
        }
        request = ++bypass_request_;
    }
    const auto withdraw = [this, request]() {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (request != bypass_request_) {
                return;
            }
            // Only the declaration is cleared. current_slot stays with the
            // derivation: if the toolhead sensor still sees the external
            // filament, bypass IS still engaged (the next update would
            // re-derive -2 anyway), and it clears the moment the user pulls the
            // filament free.
            bypass_declared_ = false;
            persist_bypass_declared_locked(false);
        }
        spdlog::info("[AMS CFS] Bypass disabled (stock dialect): CFS print feed re-armed, "
                     "declaration cleared");
        emit_event(EVENT_STATE_CHANGED);
    };
    // Re-arm the box's print participation (the enable=0 sent when bypass was
    // declared). The declaration stands until Klipper has run this: a box left
    // stood down with nothing declared would feed no print, and a second
    // disable would find nothing to undo.
    // ERROR_OWNERSHIP_OK: this execute_gcode() overload sends with
    // caller_surfaces_errors=false, so Klipper's own error line is shown.
    return execute_gcode(
        "BOX_ENABLE_CFS_PRINT ENABLE=1", withdraw, [withdraw](const MoonrakerError& err) {
            if (err.command_may_still_run()) {
                // Still queued behind a longer script, and runs after it.
                withdraw();
                return;
            }
            spdlog::warn("[AMS CFS] CFS print feed not re-armed, bypass stays on: {}", err.message);
        });
}

bool AmsBackendCfs::is_bypass_active() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Fork: purely firmware-reported (loaded_slot named the external entry).
    // Stock: the declaration OR the sensor-derived sentinel — either half
    // keeps the sidebar toggle and the pre-print gates honest. With no unit
    // the external spool is the only path, loaded or not.
    return system_info_.current_slot == -2 || bypass_declared_ || system_info_.external_spool_only;
}

// --- GCode helpers ---

namespace {

/// Wrap a CR_BOX_* operation with the K2 macro envelope.
///
/// Sequence (better-than-stock — see notes below):
///
///   1. SAVE_GCODE_STATE        — preserve caller coordinate mode + feedrate
///   2. BOX_SAVE_FAN            — suppress part-cooling during the op
///   3. BOX_GO_TO_EXTRUDE_POS   — toolhead over waste chute (X=133/Y=378)
///   4. BOX_MODE_WAIT           — wait for box state machine to settle
///                                before the active phase
///   5. <body>                  — CR_BOX_PRE_OPT, EXTRUDE/CUT/RETRUDE/etc.
///   6. BOX_NOZZLE_CLEAN        — (load/swap only) wipe on silicone pad
///                                at X=160-170, Y=374
///   7. BOX_RESTORE_FAN         — restore part-cooling state
///   8. BOX_MOVE_TO_SAFE_POS    — park at safe_pos (X=225/Y=345)
///   9. RESTORE_GCODE_STATE
///
/// Stock K2 BOX_LOAD_MATERIAL_HEATING calls BOX_SET_TEMP, which targets
/// Tn_extrude_temp (220°C). We deliberately omit it: if a user has PETG
/// loaded at 240°C and taps Load, BOX_SET_TEMP would cool the hotend
/// mid-op and the subsequent flush would underextrude. A cold extruder
/// instead surfaces a friendly "Extrude below minimum temp — pre-heat
/// first" modal via the key111 entry in KlipperErrorTable.
///
/// Klipper macros have no try/finally — if the body raises, steps 7-9
/// are skipped. Best-effort unwind (independent BOX_RESTORE_FAN +
/// RESTORE_GCODE_STATE scripts) lives in `dispatch_action_script`'s
/// on_error path.
///
/// `wipe_after` toggles step 6. Load and swap end with the nozzle full
/// of fresh filament — wipe required (observed K2 Plus 2026-05-23: T1
/// load drip-trailed across the bed). Unload ends with the nozzle empty
/// post-cut — wipe omitted to avoid pushing dribble back into the hotend.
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

/// Wrap a BOX_* step body with the K1 official CFS macro envelope (#968).
///
/// Every K1 load/swap/unload sequence shares the same envelope:
///
///   SAVE_GCODE_STATE NAME=helix_cfs_load
///   BOX_SAVE_FAN                 — suppress part-cooling for the whole op
///   BOX_ERROR_CLEAR
///   BOX_CHECK_MATERIAL
///   <body>                       — the variant-specific BOX_* step list
///   BOX_RESTORE_FAN              — restore part-cooling before parking
///   BOX_MOVE_TO_SAFE_POS         — park
///   RESTORE_GCODE_STATE NAME=helix_cfs_load
///
/// BOX_MODE_WAIT is genuinely absent on K1 and stays out. BOX_SAVE_FAN /
/// BOX_RESTORE_FAN are NOT — they were omitted here on a premise that turned
/// out to be unsound, namely "verified absent in the public K1-Max box.cfg
/// dump". They are C-extension commands registered from
/// box_wrapper.cpython-38-mipsel-linux-gnu.so (handlers cmd_save_fan /
/// cmd_restore_fan), never [gcode_macro]s, so no config dump could have listed
/// them and their absence there proved nothing. Symbol grep of the extension in
/// CR4CU220812S11_ota_img_V2.3.5.34 shows both present. Until this, every K1
/// load, cut and flush ran with the part-cooling fan blowing across the nozzle,
/// which is exactly what the K2 envelope has always suppressed (#1278).
///
/// Ordering mirrors the K2 envelope: save before the body so the cut is covered
/// too, restore before the park so a raise during BOX_MOVE_TO_SAFE_POS still
/// leaves the fan in the caller's state.
///
/// `body` carries everything between CHECK_MATERIAL and the restore/park tail,
/// including each builder's own positioning (BOX_GO_TO_EXTRUDE_POS) and wipe
/// (BOX_NOZZLE_CLEAN) — load wipes after the feed, swap wipes before it, and
/// unload has neither, so those steps live in the body rather than the envelope.
///
/// Klipper macros have no try/finally: if the body raises, the restore lines are
/// skipped. The best-effort unwind in `dispatch_action_script`'s on_error path
/// covers that, and now runs BOX_RESTORE_FAN on K1 as well as K2.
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
    // Only the K2 (CR_BOX_*) builders route through here — the K1 builders own
    // their wipe/positioning explicitly and call wrap_with_envelope_k1 directly.
    // The K1 branch (envelope has no wipe knob) is kept for completeness/safety.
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
    if (helix::text_io::klipper_cuts_line_in(material)) {
        spdlog::warn("[AMS CFS] slot_set: material '{}' would cut the line short - skipping write",
                     material);
        return "";
    }
    // A brand or name the line cannot carry goes out empty; the lane record
    // keeps the user's text.
    const auto sendable = [](const std::string& value, const char* field) {
        if (!helix::text_io::klipper_cuts_line_in(value)) {
            return value;
        }
        spdlog::warn("[AMS CFS] slot_set: sending {} empty - '{}' would cut the line short", field,
                     value);
        return std::string{};
    };
    std::string upper = helix::text_io::to_upper(material);
    char color[10];
    std::snprintf(color, sizeof(color), "#%06X", color_rgb & 0xFFFFFFu);
    return "_BOX_SLOT_SET SLOT=" + std::to_string(global_slot_index) +
           " MATERIAL=" + helix::text_io::quote_gcode_param(upper) +
           " COLOR=" + helix::text_io::quote_gcode_param(color) +
           " BRAND=" + helix::text_io::quote_gcode_param(sendable(brand, "BRAND")) +
           " NAME=" + helix::text_io::quote_gcode_param(sendable(name, "NAME")) +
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
        // K1 official CFS upgrade firmware — fresh load, nozzle empty. The feed
        // steps follow the firmware's BOX_LOAD_MATERIAL_WITHOUT_MATERIAL chain
        //   (M104 → CHECK_MATERIAL → EXTRUDE → EXTRUDER_EXTRUDE → FLUSH),
        // carrying explicit TNN= on the two commands that take it rather than
        // relying on the box's implicit "current TN", which keeps the script
        // independent of Tnn_map state.
        //
        // BOX_MATERIAL_FLUSH is emitted BARE. It has no TNN parameter: box.cfg
        // documents it as `BOX_MATERIAL_FLUSH LEN=100 VELOCITY=360 TEMP=220`,
        // and cmd_material_flush reads only LEN/VELOCITY/TEMP/PERCENT,
        // defaulting from the [box] Tn_retrude / Tn_extrude_velocity /
        // Tn_extrude_temp keys.
        //
        // The script ends at the flush: cmd_material_flush finishes with a
        // nozzle clean and a small retract of its own, so a BOX_NOZZLE_CLEAN
        // after it wipes a nozzle that was just wiped and buys a second trip to
        // the cleaning positions. The firmware's WITHOUT_MATERIAL chain ends
        // there for the same reason. A swap wipes explicitly instead, because
        // there the clean clears the OLD material after the cut, before any
        // flush has run.
        //
        // BOX_GO_TO_EXTRUDE_POS is ours — the WITHOUT_MATERIAL chain carries no
        // positioning. It stays because the flush purges wherever the toolhead
        // is standing, and the WITH_MATERIAL chain uses this same command to put
        // it over the configured extrude position first.
        //
        // BOX_EXTRUDER_EXTRUDE drives the toolhead extruder to grab what the
        // cassette just fed; without it the box feeds and the nozzle never
        // extrudes. Homing is handled upstream by dispatch_action_script; do NOT
        // add IF_NEED_HOME here. Envelope (wrap_with_envelope_k1) adds
        // ERROR_CLEAR / CHECK_MATERIAL / fan save+restore / MOVE_TO_SAFE_POS.
        return wrap_with_envelope_k1("BOX_GO_TO_EXTRUDE_POS\n"
                                     "BOX_EXTRUDE_MATERIAL TNN=" +
                                     tnn + "\nBOX_EXTRUDER_EXTRUDE TNN=" + tnn +
                                     "\nBOX_MATERIAL_FLUSH");
    }
    // Use CR_BOX_* commands directly — M8200 macro's Jinja2 `params.I|int` is broken
    // on Creality's Klipper fork (always evaluates to 0, loading T1A regardless of I= value).
    // CR_BOX_PRE_OPT is required before extrude — sets CFS to material-change mode.
    // CR_BOX_WASTE must follow CR_BOX_EXTRUDE (purges transition material).
    // wipe_after=true: nozzle is full of fresh filament; wipe before parking.
    return wrap_with_park(variant,
                          "CR_BOX_PRE_OPT\nCR_BOX_EXTRUDE TNN=" + tnn +
                              "\nCR_BOX_WASTE\nCR_BOX_FLUSH TNN=" + tnn + "\nCR_BOX_END_OPT",
                          /*wipe_after=*/true);
}

std::string AmsBackendCfs::chute_purge_gcode(int length_mm, int feedrate_mm_min) {
    // The envelope the stock operations share: state saved, part-cooling
    // suppressed, toolhead over the configured extrude position before the
    // nozzle moves, M400 so the park does not overlap the extrude, fan
    // restored before the park, then the firmware's own safe position.
    return "SAVE_GCODE_STATE NAME=helix_cfs_purge\n"
           "BOX_SAVE_FAN\n"
           "BOX_GO_TO_EXTRUDE_POS\n"
           "M83\n"
           "G1 E" +
           std::to_string(length_mm) + " F" + std::to_string(feedrate_mm_min) +
           "\nM400\n"
           "BOX_RESTORE_FAN\n"
           "BOX_MOVE_TO_SAFE_POS\n"
           "RESTORE_GCODE_STATE NAME=helix_cfs_purge";
}

std::string AmsBackendCfs::manual_purge_gcode(int length_mm, int feedrate_mm_min) const {
    // The envelope is built from the stock dialect's BOX_* commands; the Fork
    // is not known to register them.
    if (macro_variant_ == CfsMacroVariant::Fork) {
        return {};
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_chute_extrude_pos_) {
            return {};
        }
    }
    // BOX_GO_TO_EXTRUDE_POS is an absolute XY move: unhomed, the caller's
    // in-place extrude is the only purge that cannot hit anything.
    if (!api_ || !helix::axis_is_homed(api_->printer_state(), helix::Axis::X) ||
        !helix::axis_is_homed(api_->printer_state(), helix::Axis::Y)) {
        return {};
    }
    return chute_purge_gcode(length_mm, feedrate_mm_min);
}

std::string AmsBackendCfs::unload_gcode(CfsMacroVariant variant) {
    if (variant == CfsMacroVariant::Fork) {
        // Bare BOX_UNLOAD. It takes an optional MANUAL=0|1 (a user-driven
        // unload that skips the automated path) and explicitly REJECTS SLOT —
        // cmd_unload raises "BOX_UNLOAD no longer accepts SLOT". We always want
        // the automated path, so no parameters at all.
        return "BOX_UNLOAD";
    }
    if (variant == CfsMacroVariant::K1) {
        // K1: the step list follows the firmware's BOX_QUIT_MATERIAL chain
        // (ERROR_CLEAR → CHECK_MATERIAL → CUT → RETRUDE), but parks through the
        // envelope's BOX_MOVE_TO_SAFE_POS where BOX_QUIT_MATERIAL ends at
        // BOX_GO_TO_BOX_EXTRUDE_POS. The divergence is intentional (#1278).
        //
        // safe_pos_y is the coordinate the firmware designates as clear of the
        // box and cutter hardware, and BOX_MOVE_TO_SAFE_POS is where every other
        // box operation parks. BOX_GO_TO_BOX_EXTRUDE_POS moves to the retrude
        // working position instead; inside BOX_QUIT_MATERIAL it is the setup
        // move for a BOX_RETRUDE_MATERIAL_WITH_TNN step that ships commented
        // out, so on stock firmware it leaves the toolhead standing at a work
        // position with nothing following it. A standalone unload is better off
        // ending somewhere the firmware calls safe.
        //
        // BOX_CUT_MATERIAL handles the cut; BOX_RETRUDE_MATERIAL is the no-TNN
        // retract primitive (operates on the currently-loaded slot tracked by
        // the box driver) — the same one BOX_QUIT_MATERIAL uses in box.cfg.
        // Nozzle is empty after the cut+retract, so no wipe. Homing handled
        // upstream.
        return wrap_with_envelope_k1("BOX_CUT_MATERIAL\n"
                                     "BOX_RETRUDE_MATERIAL");
    }
    // The cut is BOX_CUT_MATERIAL, the firmware's own positioned cut. CR_BOX_CUT
    // is a bare cutter primitive that strikes from wherever the toolhead
    // stands, and needs the caller to stand at [box] pre_cut_pos first; the
    // envelope leaves the head at the purge chute, where that strike runs into
    // the frame on a K2 Pro.
    //
    // Unload ends with CR_BOX_RETRUDE — the nozzle is empty (cut + retracted),
    // so no wipe needed. Skipping the wipe also avoids the wipe macro pushing
    // anything back into the hotend during a "filament-out" state.
    // BOX_MODE_WAIT before CR_BOX_RETRUDE mirrors the stock
    // BOX_QUIT_MATERIAL_RETRUDE_MATERIAL sequence (state-machine settle
    // after the cut).
    return wrap_with_park(variant,
                          "CR_BOX_PRE_OPT\nBOX_CUT_MATERIAL\nBOX_MODE_WAIT\n"
                          "CR_BOX_RETRUDE\nCR_BOX_END_OPT",
                          /*wipe_after=*/false);
}

namespace {

/// Back the filament out of the toolhead with the extruder alone.
///
/// With the box stood down the extruder is the only motor left in the path, so
/// it has to cover the whole distance itself. `[box]` sizes the two halves it
/// normally splits: `tn_retrude = -10` at the extruder against `tn_extrude =
/// 140` for the path, with the box's feeder reeling the difference.
///
/// 80 mm because that is what the filament actually needs. Measured on a K2 Plus
/// 2026-08-18: QUIT_MATERIAL's own -13.99 mm left it gripped, and another 50 mm
/// by hand freed it — a release point near 64 mm. Past that the stub is clear of
/// the gears and further travel just spins them, so the margin costs nothing but
/// a few seconds. Also the length filament_unload_fallback_gcode() already uses
/// for a printer with no AMS at all, which is the same physical job.
/// `tn_retrude_velocity = 600` is the box's own retract speed.
///
/// Relative (G91) and restored, so it composes with any caller's positioning
/// mode. M400 so the caller's park does not overlap the pull.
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
        // Creality's own external-spool load, verified in the K2 Plus config
        // dump: SAVE_GCODE_STATE / BOX_GO_TO_EXTRUDE_POS / FILAMENT_RACK_SAVE_FAN
        // / FILAMENT_RACK_PRE_FLUSH / FILAMENT_RACK_SET_TEMP (guarded on the
        // toolhead switch) / FILAMENT_RACK_FLUSH (same guard) /
        // FILAMENT_RACK_RESTORE_FAN / SET_COOL_TEMP / BOX_MOVE_TO_SAFE_POS /
        // RESTORE_GCODE_STATE. Heat, feed and park all live inside it.
        return "LOAD_MATERIAL";
    }

    // Fallback for a CFS printer that does not define LOAD_MATERIAL. The
    // mirror of the unload fallback, using only primitives this dialect already
    // emits, and the same 80 mm at 600 mm/min run the other way: the unload
    // backs the filament out of the toolhead path, so the load pushes it back
    // down the same path. The panel preheats before dispatching either op, so
    // temperature is not this script's job.
    //
    // No purge: the caller has no material temperature to purge at here, and a
    // load that leaves the previous colour in the nozzle is recoverable from the
    // Extrusion panel, while a blind purge at the wrong temperature is not.
    return std::string("SAVE_GCODE_STATE NAME=helix_cfs_bypass\n"
                       "BOX_GO_TO_EXTRUDE_POS\n") +
           feed_gcode(/*retract=*/false) +
           "\nBOX_MOVE_TO_SAFE_POS\n"
           "RESTORE_GCODE_STATE NAME=helix_cfs_bypass";
}

std::string AmsBackendCfs::bypass_unload_gcode(CfsMacroVariant variant, bool has_quit_material) {
    if (has_quit_material) {
        // Creality's own external-spool unload, plus the retract it leaves out.
        //
        // QUIT_MATERIAL is SAVE_GCODE_STATE / BOX_GO_TO_EXTRUDE_POS /
        // FILAMENT_RACK_SET_TEMP (guarded on the toolhead switch) /
        // BOX_MOVE_TO_CUT + M400 / G91 G0 E-10 F360 G90 M400 (same guard) /
        // BOX_MOVE_TO_SAFE_POS / SET_COOL_TEMP / RESTORE_GCODE_STATE. Heat, cut
        // and park all live inside it, so it goes out bare.
        //
        // Its 10 mm is not a full unload and is not meant to be: `[box]` on a
        // K2 Plus carries `tn_retrude = -10` against `tn_extrude = 140`, so the
        // extruder only ever breaks the grip and the box's feeder motors reel
        // the rest back down the tube. A bypass spool has no feeder. Measured on
        // a K2 Plus 2026-08-18: QUIT_MATERIAL alone moved E by -13.99 mm and
        // left the filament still gripped by the gears.
        //
        // The tail runs on a nozzle SET_COOL_TEMP has already targeted to 0.
        // Accepted: the hotend is still within a few degrees of the panel's
        // preheat for the ~14 s the retract takes.
        return "QUIT_MATERIAL\n" + long_retract_gcode();
    }

    // Fallback for a CFS printer that does not define QUIT_MATERIAL. Same shape
    // as the vendor macro, built only from primitives this dialect's own unload
    // already emits, so it introduces no new command-presence risk:
    // BOX_GO_TO_EXTRUDE_POS and BOX_MOVE_TO_SAFE_POS on both, and
    // BOX_CUT_MATERIAL, the firmware's positioned cut, on both. The cutter is
    // toolhead-side and needs no bay. Never the K2's bare CR_BOX_CUT: it
    // strikes from wherever the toolhead stands, and here that is the purge
    // chute, not [box] pre_cut_pos.
    //
    // Deliberately NOT wrap_with_park()/wrap_with_envelope_k1(): those envelopes
    // exist to hand the box a bay operation (BOX_MODE_WAIT, CR_BOX_PRE_OPT /
    // CR_BOX_END_OPT, BOX_CHECK_MATERIAL), and a stood-down box is exactly what
    // has no answer for any of them. The vendor macro skips them too.
    //
    return std::string("SAVE_GCODE_STATE NAME=helix_cfs_bypass\n"
                       "BOX_GO_TO_EXTRUDE_POS\n"
                       "BOX_CUT_MATERIAL\nM400\n") +
           long_retract_gcode() +
           "\nBOX_MOVE_TO_SAFE_POS\n"
           "RESTORE_GCODE_STATE NAME=helix_cfs_bypass";
}

std::string AmsBackendCfs::swap_gcode(int idx, CfsMacroVariant variant, bool fork_select_slot) {
    if (variant == CfsMacroVariant::Fork) {
        // BOX_SELECT_SLOT, or T<n> on firmware without print mapping: box.py
        // routes either through its change engine, which cuts, retracts, loads
        // and flushes as one operation. There is no BOX_CHANGE; that name
        // appears only in a user-written alias macro that this firmware does
        // not define.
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
        // K1: nozzle loaded — follows the firmware BOX_LOAD_MATERIAL_WITH_MATERIAL
        // step list, with explicit TNN= on the commands that take it:
        //   ERROR_CLEAR → CHECK_MATERIAL → CUT → RETRUDE → GO_TO_EXTRUDE_POS →
        //   NOZZLE_CLEAN → EXTRUDE → EXTRUDER_EXTRUDE → FLUSH → safe park.
        // No BOX_MODE_WAIT on K1 firmware. BOX_EXTRUDER_EXTRUDE between EXTRUDE
        // and FLUSH is the same auto-extrude fix as the fresh-load path (#968).
        // Wipe (NOZZLE_CLEAN) precedes the new feed here exactly as the firmware
        // WITH_MATERIAL chain does. BOX_MATERIAL_FLUSH is bare — it takes
        // LEN/VELOCITY/TEMP only, never TNN. Homing handled upstream.
        return wrap_with_envelope_k1("BOX_CUT_MATERIAL\n"
                                     "BOX_RETRUDE_MATERIAL\n"
                                     "BOX_GO_TO_EXTRUDE_POS\n"
                                     "BOX_NOZZLE_CLEAN\n"
                                     "BOX_EXTRUDE_MATERIAL TNN=" +
                                     tnn + "\nBOX_EXTRUDER_EXTRUDE TNN=" + tnn +
                                     "\nBOX_MATERIAL_FLUSH");
    }
    // Full swap: unload current (cut+retract) then load new slot, all in one
    // session. The cut is BOX_CUT_MATERIAL for the same reason as unload_gcode:
    // CR_BOX_CUT strikes from wherever the toolhead stands. BOX_MODE_WAIT
    // interposed after the cut (let the cutter recover) and before
    // CR_BOX_EXTRUDE (new slot's state-machine handoff).
    // Ends with flush of the NEW filament so wipe is required, same as load.
    return wrap_with_park(variant,
                          "CR_BOX_PRE_OPT\nBOX_CUT_MATERIAL\nBOX_MODE_WAIT\n"
                          "CR_BOX_RETRUDE\nBOX_MODE_WAIT\n"
                          "CR_BOX_EXTRUDE TNN=" +
                              tnn + "\nCR_BOX_WASTE\nCR_BOX_FLUSH TNN=" + tnn + "\nCR_BOX_END_OPT",
                          /*wipe_after=*/true);
}

void AmsBackendCfs::abort_action_state(const MoonrakerError& err) {
    // The script is not running (key849, busy, lost printer, etc.), so flip back
    // to IDLE: the UI must not stay on a "loading" spinner.
    spdlog::error("[AMS CFS] Action script failed: {}", err.message);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.action = AmsAction::IDLE;
        end_phase_tracking();
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendCfs::unwind_action_script() {
    // The Fork dialect reimplements the box in Python: its scripts carry no
    // envelope, and it defines no fan macros at all.
    if (!api_ || macro_variant_ == CfsMacroVariant::Fork) {
        return;
    }
    // The wrap_with_park envelope emits BOX_SAVE_FAN + SAVE_GCODE_STATE upfront
    // and relies on the tail of the script to restore them, but Klipper macros
    // have no try/finally: a body that raised mid-sequence (key849, key851,
    // min_extrude_temp, etc.) never ran the restore lines. Each cleanup is its
    // own gcode_script with empty callbacks, so one failing (e.g.
    // RESTORE_GCODE_STATE when no save exists because SAVE never ran) doesn't
    // block the other. Worst case: cleanup is a no-op.
    //
    // BOX_RESTORE_FAN exists on both K1 and K2: a symbol grep of
    // box_wrapper.cpython-38-mipsel-linux-gnu.so in
    // CR4CU220812S11_ota_img_V2.3.5.34 shows K1 has the command (#1278).
    //
    // Both sends declare caller_surfaces_errors=false: the empty error
    // callbacks report nothing, and failure here is EXPECTED (a
    // RESTORE_GCODE_STATE with no prior SAVE is an error by design), so
    // GcodeErrorRouter must stay free to decide rather than dedup against a
    // report nobody made.
    for (const char* gcode : {"BOX_RESTORE_FAN", "RESTORE_GCODE_STATE NAME=helix_cfs_load"}) {
        api_->execute_gcode(
            gcode, []() {}, [](const MoonrakerError&) {}, IMoonrakerAPI::kAmsOperationTimeoutMs,
            /*silent=*/false, /*on_queued=*/nullptr, /*caller_surfaces_errors=*/false);
    }
}

AmsError AmsBackendCfs::dispatch_action_script(std::string gcode) {
    if (!api_) {
        return AmsErrorHelper::not_connected("IMoonrakerAPI not available");
    }

    // finish_action() takes mutex_ itself and owns the verify-then-settle
    // decision. Both the success path and the tests go through it.
    auto on_complete = [this]() { finish_action(); };

    auto token = lifetime_.token();

    // A failure before the payload ships leaves nothing to unwind: the
    // envelope's SAVE_GCODE_STATE and BOX_SAVE_FAN never reached the printer.
    // Sending the restore anyway earns a rejection that Klipper broadcasts on
    // the `!!` stream, which GcodeErrorRouter renders as a second error toast
    // stacked on the real one.
    auto on_predispatch_error = [this, token](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::predispatch_err", [this, err]() { abort_action_state(err); });
    };

    auto on_error = [this, token](const MoonrakerError& err) {
        // L081 Mechanism C: marshal member writes (system_info_) to main.
        token.defer("AmsBackendCfs::action_err", [this, err]() {
            const auto failed = [this](const MoonrakerError& e) {
                abort_action_state(e);
                unwind_action_script();
            };
            if (!err.command_may_still_run()) {
                failed(err);
                return;
            }
            // The unwind repeats what the script's own tail did if it got there.
            wait_out_script(
                [this]() {
                    unwind_action_script();
                    finish_action();
                },
                failed);
        });
    };

    // Homing, timeout, error plumbing and the Fork bypass all live in the base
    // helper now. What stays here is CFS's own unwind: phase tracking, the K2
    // fan restore, and RESTORE_GCODE_STATE.
    // caller_surfaces_errors=false: on_error above only logs, unwinds phase
    // tracking and fires cleanup gcode — nothing the user ever sees. Claiming
    // the report would record the rejection for dedup and silence
    // GcodeErrorRouter's `!!` copy, which is the only surface left. See
    // include/rpc_error_policy.h.
    return ensure_homed_then(std::move(gcode), std::move(on_complete), std::move(on_error),
                             IMoonrakerAPI::kAmsOperationTimeoutMs,
                             /*skip_homing=*/macro_variant_ == CfsMacroVariant::Fork,
                             /*silent=*/false, /*caller_surfaces_errors=*/false,
                             std::move(on_predispatch_error));
}

// ============================================================================
// Sub-phase synthesis (Task #2)
//
// CFS macros decompose into Heat → Cut → Retract → Feed → Purge but the
// backend sets system_info_.action once at dispatch and leaves it until the
// gcode-script completion callback. We synthesize per-phase transitions from
// physical signals so the UI's step indicator advances correctly:
//
//   - filament_switch_sensor edge true→false  ⇒ cut just completed
//   - filament_switch_sensor edge false→true  ⇒ new filament reached extruder
//   - extruder.target rising >10°C above the post-heat baseline ⇒ purge phase
//
// Heat anchoring lives in the UI (AmsOperationSidebar) and overrides any
// action we publish here while current_temp < target - 5°C.
// ============================================================================

void AmsBackendCfs::begin_phase_tracking() {
    phase_tracker_ = PhaseTracker{};
    phase_fault_ = PhaseVerdict::Ok;
    phase_fault_spool_used_up_ = false;
    phase_tracker_.active = true;
    // Latch the intent NOW. Every caller sets system_info_.action immediately
    // before calling us, and apply_synthesized_action_locked() will overwrite
    // that field with CUTTING/PURGING/... as the operation progresses, so this
    // is the only moment the user's actual request is still readable.
    phase_tracker_.intent = system_info_.action;
    phase_tracker_.started_with_filament = system_info_.filament_loaded;
    // Don't latch baseline_target until heating completes — the macro raises
    // target as its first act, and that rise is not a purge signal.
}

void AmsBackendCfs::end_phase_tracking() {
    phase_tracker_ = PhaseTracker{};
}

void AmsBackendCfs::on_filament_transition_locked(bool new_detected) {
    if (!phase_tracker_.active) {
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
    apply_synthesized_action_locked();
}

void AmsBackendCfs::on_extruder_temp_change_locked(int new_temp_deci, int new_target_deci) {
    if (!phase_tracker_.active)
        return;

    if (new_target_deci > 0 && new_temp_deci >= (new_target_deci - 50 /* 5°C deci */)) {
        if (!phase_tracker_.reached_target_once) {
            phase_tracker_.reached_target_once = true;
            phase_tracker_.baseline_target_deci = new_target_deci;
            spdlog::debug("[AMS CFS] Phase: reached target {}°C, baseline latched",
                          helix::ui::temperature::deci_to_degrees(new_target_deci));
        }
    }

    // Purge detection: target rises >10°C above the post-heat baseline. The
    // K2 macro raises target multiple times — a 220→235 "operational" jump
    // very early (before cut), then 235→240 (flush_max_temp) at purge.
    // Macro variants may also do a single 220→240 jump well before feed.
    // Latch the target-jump observation in pending_purge_target regardless
    // of filament state, then promote to seen_purge_signal once the feed
    // physically completes (seen_filament_rise = true). UNLOAD has no rise,
    // so promotion never happens and purge correctly stays off.
    if (phase_tracker_.reached_target_once && phase_tracker_.baseline_target_deci > 0 &&
        new_target_deci > phase_tracker_.baseline_target_deci + 100 /* 10°C deci */ &&
        !phase_tracker_.pending_purge_target) {
        phase_tracker_.pending_purge_target = true;
        spdlog::debug(
            "[AMS CFS] Phase: purge target jump latched (target {}°C > baseline {}°C + 10)",
            helix::ui::temperature::deci_to_degrees(new_target_deci),
            helix::ui::temperature::deci_to_degrees(phase_tracker_.baseline_target_deci));
    }
    if (phase_tracker_.pending_purge_target && phase_tracker_.seen_filament_rise &&
        !phase_tracker_.seen_purge_signal) {
        phase_tracker_.seen_purge_signal = true;
        spdlog::info("[AMS CFS] Phase: purge promoted (target jump + feed complete)");
    }

    apply_synthesized_action_locked();
}

void AmsBackendCfs::apply_synthesized_action_locked() {
    if (!phase_tracker_.active)
        return;
    // Never synthesize over a verification fault. finish_action() ends phase
    // tracking before raising ERROR, so today the guard above already covers
    // this; stating it explicitly keeps a future reordering from silently
    // erasing the fault on the next status frame.
    if (system_info_.action == AmsAction::ERROR)
        return;

    AmsAction synth;
    if (phase_tracker_.seen_purge_signal) {
        synth = AmsAction::PURGING;
    } else if (phase_tracker_.started_with_filament && !phase_tracker_.seen_filament_drop) {
        // Swap or unload, before the cutter trips — Cut/Tip phase.
        synth = AmsAction::CUTTING;
    } else if (phase_tracker_.seen_filament_drop && !phase_tracker_.seen_filament_rise) {
        // After cut, before new filament arrives (or whole unload retract).
        synth = AmsAction::UNLOADING;
    } else {
        // Fresh-load feed, post-feed swap, or post-purge tail.
        synth = AmsAction::LOADING;
    }

    if (system_info_.action != synth && system_info_.action != AmsAction::IDLE) {
        spdlog::info("[AMS CFS] Phase synth: {} -> {}", ams_action_to_string(system_info_.action),
                     ams_action_to_string(synth));
        system_info_.action = synth;
    }
}

AmsBackendCfs::PhaseVerdict AmsBackendCfs::verify_phase_outcome(AmsAction op, bool sensor_ever_read,
                                                                bool filament_at_end,
                                                                bool bypass_unload) {
    // Only the two operations that carry a filament end-state contract are
    // judged. The synthesized sub-phases (CUTTING/PURGING) reach system_info_
    // but never PhaseTracker::intent, and everything else (SELECTING,
    // RESETTING, ...) makes no promise about the nozzle.
    if (op != AmsAction::LOADING && op != AmsAction::UNLOADING) {
        return PhaseVerdict::Ok;
    }

    // Without a real reading, filament_at_end is a default rather than an
    // observation. Claiming a failure from it would put a modal on every
    // successful operation on a printer whose toolhead switch is absent or has
    // not reported yet — strictly worse than staying quiet.
    if (!sensor_ever_read) {
        return PhaseVerdict::Unverifiable;
    }

    if (op == AmsAction::LOADING && !filament_at_end) {
        return PhaseVerdict::LoadDidNotReachNozzle;
    }
    if (op == AmsAction::UNLOADING && filament_at_end) {
        // A bypass unload is finished when the tip is clear of the melt zone,
        // which is well short of the toolhead switch. Filament still detected is
        // the expected end state, not a failure — the manual-pull prompt is what
        // closes the operation out.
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
        return lv_tr("The filament did not reach the nozzle. The CFS reported no error, but "
                     "the toolhead sensor still sees no filament. Check that the spool is "
                     "seated and the path is clear, then try again.");
    case PhaseVerdict::UnloadLeftFilament:
        // The box retract (BOX_RETRUDE_MATERIAL / CR_BOX_RETRUDE) pulls through
        // the box, which no longer holds a used-up spool's tail.
        if (spool_used_up) {
            return std::string(lv_tr("This spool ran out, so the CFS cannot pull the leftover "
                                     "filament back.")) +
                   " " +
                   lv_tr("Remove the leftover filament from the toolhead by hand before "
                         "loading another spool.");
        }
        return lv_tr("Filament is still at the nozzle after unloading. The cut or retract may "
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

void AmsBackendCfs::on_fault_cleared_locked() {
    phase_fault_ = PhaseVerdict::Ok;
    phase_fault_spool_used_up_ = false;
}

void AmsBackendCfs::retire_resolved_phase_fault_locked(bool filament_detected) {
    // Only the fault finish_action raised. A runout or box error may have
    // replaced it since, and the toolhead switch says nothing about those.
    if (system_info_.action != AmsAction::ERROR ||
        system_info_.operation_detail !=
            phase_verdict_message(phase_fault_, phase_fault_spool_used_up_) ||
        !phase_fault_resolved(phase_fault_, filament_detected)) {
        return;
    }
    spdlog::info("{} Toolhead sensor now reads {} - phase fault resolved, ERROR -> IDLE",
                 backend_log_tag(), filament_detected ? "filament" : "empty");
    system_info_.action = AmsAction::IDLE;
    system_info_.operation_detail.clear();
    phase_fault_ = PhaseVerdict::Ok;
    phase_fault_spool_used_up_ = false;
}

std::optional<bool> AmsBackendCfs::toolhead_filament_unaccounted() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Klipper reports filament_detected null until the sensor takes a first
    // reading; before that (and on sensor-less printers) the default is not
    // an observation — refuse to conclude.
    if (!filament_sensor_seen_) {
        return std::nullopt;
    }
    return last_filament_detected_ && system_info_.current_slot < 0;
}

void AmsBackendCfs::finish_action() {
    // AmsState syncs the action subject only on an event, so the settled
    // action is published here rather than left for the next status frame.
    // emit_event() takes mutex_, so it runs after the lock is released.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.action == AmsAction::IDLE) {
            return;
        }
        settle_finished_action_locked();
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendCfs::settle_finished_action_locked() {
    // Gcode acceptance is not evidence the operation worked: the BOX_*
    // primitives record and queue failures instead of raising, so the script
    // drains and every RPC succeeds while nothing moved (#968). Check the
    // toolhead switch, which is the one witness the box cannot fake.
    const AmsAction intent = phase_tracker_.intent;
    const PhaseVerdict verdict = verify_phase_outcome(
        intent, filament_sensor_seen_, last_filament_detected_, phase_tracker_.bypass_unload);
    // filament_useup can be stale (it is set by a runout and cleared only by a
    // successful extrude), so it only words the fault and never stops an unload.
    const bool spool_used_up = system_info_.filament_runout;
    const std::string failure = phase_verdict_message(verdict, spool_used_up);

    end_phase_tracking();

    if (!failure.empty()) {
        spdlog::error("{} Phase verification FAILED after {}: {}", backend_log_tag(),
                      ams_action_to_string(intent), failure);
        system_info_.action = AmsAction::ERROR;
        system_info_.operation_detail = failure;
        phase_fault_ = verdict;
        phase_fault_spool_used_up_ = spool_used_up;
        // No PostOpCooldownManager::schedule() here: the nozzle stays hot so
        // the user can retry or clear without a reheat wait.
        return;
    }

    if (verdict == PhaseVerdict::Unverifiable) {
        spdlog::debug("{} Action complete — no toolhead filament reading, outcome unverified",
                      backend_log_tag());
    }
    spdlog::info("{} Action script complete — action {} -> IDLE", backend_log_tag(),
                 static_cast<int>(system_info_.action));
    system_info_.action = AmsAction::IDLE;
    PostOpCooldownManager::instance().schedule();
}

std::optional<helix::ErrorEvent> AmsBackendCfs::current_error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (system_info_.action != AmsAction::ERROR || system_info_.operation_detail.empty()) {
        return std::nullopt;
    }
    // AmsErrorBridge polls this on the rising edge into ERROR.
    //
    // Deliberately NOT build_recovery_actions(): that set is built for the
    // runout give-up path, where the job is paused and "Resume" is the whole
    // point. A phase-verification failure is usually a manual load from the
    // filament panel with no print running at all, so RESUME would either do
    // nothing or restart an unrelated job.
    //
    // Reset CFS alone. It clears the latched box error, moves no filament, and
    // stays tappable on a cold nozzle. The natural retry is the user tapping
    // Load again, which re-runs the whole envelope from a clean state.
    //
    // The firmware's own retry lever, BOX_TNN_RETRY_PROCESS, is deliberately
    // not wired: it can move axes, heat, flush, AND resume a paused print on
    // success. That last side effect makes it a poor fit for a button on a
    // "load failed" modal, and nobody on the project has a CFS to prove it out.
    // Tracked with the rest of the K1 hardware work in #968.
    std::vector<helix::RecoveryAction> actions;
    if (const std::string clear = reset_gcode(macro_variant_); !clear.empty()) {
        actions.push_back({lv_tr("Reset CFS"), clear, "cfs::error_clear", "danger"});
    }
    return helix::make_ams_fault_event(helix::ErrorSource::CFS, lv_tr("Filament operation failed"),
                                       system_info_.operation_detail, std::move(actions));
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
    if (lifecycle == nullptr || lifecycle->type == LV_SUBJECT_TYPE_INVALID)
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
    // K1 does not have BOX_ERROR_RESUME_PROCESS. Verified by symbol grep of
    // box_wrapper.cpython-38-mipsel-linux-gnu.so in the CR4CU220812S11
    // v2.3.5.34 OTA image: neither the command string nor a
    // cmd_error_resume_process handler is present, so emitting it on a K1
    // returns "Unknown command" and the box is never resumed.
    //
    // BOX_TNN_RETRY_PROCESS is NOT the substitute despite being present. It
    // maps to cmd_Tnn_retry_process and retries a specific tool change — the
    // blob carries "TNN[%s] or LAST_TNN[%s] not in Tnn gcode", so it needs
    // tool-change context a generic recover() has no business inventing.
    //
    // Plain RESUME is the right lever, for the same reason build_recovery_actions()
    // already prefers it on K2: the firmware reaches the box half of recovery FROM
    // RESUME, and it is the only command that also restarts the job. A latched box
    // error still needs reset_gcode() (BOX_ERROR_CLEAR), which K1 does have.
    return variant == CfsMacroVariant::K2 ? "BOX_ERROR_RESUME_PROCESS" : "RESUME";
}

// --- Error-center bridge ---

std::vector<helix::RecoveryAction> AmsBackendCfs::build_recovery_actions() const {
    // Caller holds mutex_.
    std::vector<helix::RecoveryAction> actions;

    // Primary: plain RESUME, deliberately NOT recover_gcode()'s
    // BOX_ERROR_RESUME_PROCESS. That command only drives the box half of the
    // recovery and leaves the job paused; the firmware reaches it FROM `RESUME`
    // via RESUME_EXTERNAL_PROCESS (gcode_macro.cfg), and it early-returns unless
    // the box is enabled AND print_stats.state is already 'paused'. RESUME is
    // therefore the only button that both restarts the job and lets the box do
    // its part. Resuming extrudes on the next move, so the hotend has to be up:
    // the give-up path stops the print and idle_timeout or the post-op cooldown
    // has usually taken the heater down by the time anyone taps this.
    actions.push_back({lv_tr("Resume"), "RESUME", "cfs::resume", "primary",
                       /*needs_hot_nozzle=*/true});

    // Last resort. RESUME silently does nothing when the box latched an error or
    // was disabled (the `enable != 0` half of BOX_ERROR_RESUME_PROCESS's guard),
    // and this is the lever that clears that. Same label and gcode the generic
    // classifier offers for key840 so the button reads the same wherever it
    // appears; reset_gcode() rather than a second "BOX_ERROR_CLEAR" literal.
    // Clears state only — no filament moves, so it stays tappable cold.
    if (const std::string clear = reset_gcode(macro_variant_); !clear.empty()) {
        actions.push_back({lv_tr("Reset CFS"), clear, "cfs::error_clear", "danger"});
    }
    return actions;
}

std::optional<helix::ErrorEvent>
AmsBackendCfs::classify_error(const std::string& raw_line,
                              const helix::ClassifyContext& ctx) const {
    // `!!` lines are NOT ours. Every CFS fault Klipper broadcasts carries a
    // key8xx code that error_classify::classify() already decodes (CRITICAL, and
    // a "Reset CFS" action for key840). Claiming them here would either
    // duplicate that or silently replace it. The give-up messages below arrive
    // on the plain response channel instead, which no classifier looks at today.
    if (helix::is_bang_line(raw_line)) {
        // The one side effect of classifying: a key8xx line marks a box fault
        // the firmware may hold latched, for the job-end clear. Safe from every
        // caller, including the router's synthesized RPC-rejection copy and the
        // demo overlays: a mark too many costs one BOX_ERROR_CLEAR at the end of
        // the job, which clears nothing when no error is latched.
        if (is_box_fault_line(raw_line)) {
            box_fault_reported_ = true;
        }
        return std::nullopt;
    }

    // The box only ever reaches these messages from its runout handler, and that
    // handler runs behind a pause: [filament_switch_sensor filament_sensor] has
    // pause_on_runout = true, so Klipper issues PAUSE first and only then runs
    // runout_gcode -> BOX_CHECK_MATERIAL_REFILL (verified in the live K2 Plus
    // config dump). Requiring PAUSED is what keeps a human echoing the same words
    // into the console, or poking the macro by hand on an idle machine, from
    // popping a runout modal.
    if (!ctx.is_paused) {
        return std::nullopt;
    }

    // Klipper's respond_info() emits "// <text>". Strip it for display; match on
    // the remainder so a firmware that drops the prefix still hits.
    std::string detail(helix::strip_respond_info_prefix(raw_line));

    // The two give-up paths, matched on the distinctive fragment rather than the
    // whole sentence. These are untranslated English literals emitted by one
    // Creality firmware build, so the exact wording is the least durable part of
    // this: matching a fragment survives the surrounding sentence being reworded
    // ("no identical supplies" / "there are no identical supplies", "disable
    // material automatic refill" / "material automatic refill is disabled").
    // All four literals below were read directly out of
    // box_wrapper.cpython-38-mipsel-linux-gnu.so in CR4CU220812S11_ota_img_
    // V2.3.5.34, so these are the firmware's exact words, not guesses.
    const bool no_matching_spool = helix::text_io::contains_ignore_case(detail, "identical suppl");
    // Two spellings for "auto-refill did not run": the long-form
    // "disable material automatic refill" and the terse "no auto refill".
    // The latter shares no fragment with the former — it says "auto refill",
    // not "automatic refill", and never says "disab" — so it needs its own arm.
    const bool refill_disabled =
        (helix::text_io::contains_ignore_case(detail, "automatic refill") &&
         helix::text_io::contains_ignore_case(detail, "disab")) ||
        helix::text_io::contains_ignore_case(detail, "no auto refill");
    // Third give-up path. The wrapper HAS a same_material group for the
    // exhausted slot, but no member of it currently reports material at its
    // sensor — so there is nothing to switch to even though the printer is
    // configured correctly. Different cause and different user fix from
    // no_matching_spool, which means no compatible group exists at all.
    //
    // Note this string contains none of the fragments above and not even
    // "refill", so before this branch existed it fell through every tier
    // including the weak one: the print paused with no modal at all.
    const bool no_tray_available =
        helix::text_io::contains_ignore_case(detail, "tray with ingredient");

    std::lock_guard<std::mutex> lock(mutex_);

    // Fallback tier, for the day the wording changes out from under both matches
    // above. It asks for far less of the string — only that the line is about
    // refilling — and makes up the difference with machine state: the box itself
    // says there is no filament at the gate (filament_useup / the flat schema's
    // filament_detected) and the job is paused. Weaker evidence, so it surfaces
    // the firmware's own words rather than a claim about which give-up path ran.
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
        helix::ErrorSource::CFS, lv_tr("Filament runout"), message, build_recovery_actions());
    // The firmware's untranslated wording is the cross-channel dedup identity —
    // make_ams_fault_event leaves raw_detail empty, and without it the router
    // would record only the translated sentence, which nothing else can match.
    e.raw_detail = detail;
    return e;
}

// --- Capabilities ---

helix::printer::EndlessSpoolCapabilities AmsBackendCfs::get_endless_spool_capabilities() const {
    std::lock_guard<std::mutex> lock(mutex_);
    using namespace helix::printer;

    // No frame has carried the enable bit yet, so endless_spool_enabled is
    // still its constructed default. Answering Off from that default states
    // "will not switch spools on runout" on no evidence, and the real frame
    // then contradicts it. Unknown says we do not know and NotReady says why,
    // same as AmsBackendHappyHare::get_endless_spool_capabilities. A unit
    // being up is no proxy: the box sends units and the bit independently.
    if (!endless_spool_enable_reported_) {
        return {.availability = EndlessSpoolAvailability::Available,
                .enabled = EndlessSpoolEnabled::Unknown,
                .editability = EndlessSpoolEditability::ReadOnly,
                .restriction = EndlessSpoolRestriction::NotReady};
    }

    // Honest enablement (#1391): auto_refill on promises a refill ATTEMPT, but
    // the box only swaps between same_material-identical spools, so when every
    // group is a singleton a runout stops the print despite the setting being
    // on. Say so. Only when the frame actually carried the grouping, though:
    // the flat dialect never sends same_material, and no data is not a
    // negative. endless_spool_config_from_groups() already encodes "a group of
    // one backs nothing up" (and drops singletons), so this reads that rule
    // instead of restating it.
    EndlessSpoolEnabled enabled =
        system_info_.endless_spool_enabled ? EndlessSpoolEnabled::On : EndlessSpoolEnabled::Off;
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
            .switchable = switchable};
}

AmsError AmsBackendCfs::apply_endless_spool_enabled(bool enabled) {
    if (auto err = reject_if_flat_schema("Endless Spool"); !err.success()) {
        return err;
    }
    // Setter, not a toggle: the handler reads ENABLE via gcmd.get_int, and
    // Creality's own master-server sends an explicit ENABLE=1/0 on both
    // families ([A]: string tables in CR4CU220812S11 V2.3.5.34 and
    // CR0CN240110C10 V1.1.4.11). The fork registers its own setter for the
    // same flag.
    const std::string setter = macro_variant_ == CfsMacroVariant::Fork
                                   ? "_BOX_SET_RUNOUT_SWAP ENABLE="
                                   : "BOX_ENABLE_AUTO_REFILL ENABLE=";
    // Recorded only once Klipper has run it: a dispatch proves nothing, and a
    // dialect without the command or a rejected send must leave the cache on
    // the box's last word.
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
    // The box resends the bit only when it changes, so a send it accepts as
    // a no-op is never confirmed, and the status line and switch would go on
    // showing the old value. A later frame that carries the bit overrides
    // this.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        system_info_.endless_spool_enabled = enable;
        endless_spool_enable_reported_ = true;
    }
    emit_event(EVENT_STATE_CHANGED);
}

std::vector<int> AmsBackendCfs::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.tool_to_slot_map;
}

bool AmsBackendCfs::reports_firmware_tool_mapping() const {
    // Everywhere except the K1 official CFS upgrade firmware, which publishes no
    // `map` field in its box status — so no frame confirming a remap ever
    // arrives. Claiming confirmation support there would leave a restore waiting
    // forever and strand pending_remap.json (#1270).
    //
    // This is about the STATUS surface, not the command: BOX_MODIFY_TN itself
    // works on K1 (it persists tnn_map and the firmware's T0-T15 path reads it).
    // The two were conflated while we believed the command was a no-op; the
    // behaviour here is unchanged and still correct, only the reason is.
    return macro_variant_ != CfsMacroVariant::K1;
}

uint64_t AmsBackendCfs::firmware_tool_mapping_generation() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return firmware_map_generation_;
}

namespace {

// Gcode response lines captured while BOX_FIND_CUT_POS runs. Held by
// shared_ptr so the WebSocket-thread handler stays valid regardless of the
// backend's lifetime.
struct CutterWatch {
    std::string found_line; // "Found cut position <axis>: <value>"
    std::string saved_line; // "SAVE_BOX_CFG ok: cut_pos_y=<value>"
};

std::atomic<int> s_gcode_watch_seq{0};

} // namespace

std::vector<helix::printer::DeviceSection> AmsBackendCfs::get_device_sections() const {
    // The box operations are one-shot care commands against the CFS
    // hardware, so a single maintenance section carries them; a split would be
    // a taxonomy with one or two members each. The device-operations overlay
    // renders only actions whose section matches one declared here.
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
    // A link test needs a reading that says whether each box answered: only the
    // Fork's boxes[] carries one. Stock firmware's unit state is not known to
    // drop when a box stops answering, so it could only ever report a pass.
    if (fork_box_links_.load()) {
        actions.push_back(DA::button("comm_test", "Communication Test", "maintenance", "",
                                     "Test RS-485 link to CFS units"));
    }
    if (macro_variant_ == CfsMacroVariant::K1) {
        // Both actions home the toolhead (G28 inside BOX_FIND_CUT_POS, XYZ_ZERO for
        // the chute), and only one calibration may run at a time.
        DA cutter = DA::button("calibrate_cutter", "Calibrate Cutter", "calibration", "",
                               "Home and sweep the cutter to re-find its position")
                        .with_machine_motion();
        cutter.guided_flow = "cfs_cutter";
        DA chute = DA::button("calibrate_purge_chute", "Calibrate Purge Chute", "calibration", "",
                              "Guide the toolhead to the chute's extrude position")
                       .with_machine_motion();
        chute.guided_flow = "cfs_purge_chute";
        for (DA a : {std::move(cutter), std::move(chute)}) {
            if (calibration_in_flight_) {
                a.enabled = false;
                a.disable_reason = TR_NOOP("Calibration in progress");
            }
            actions.push_back(std::move(a));
        }
    }
    return actions;
}

AmsError AmsBackendCfs::do_execute_device_action(const std::string& action_id,
                                                 const std::any& value) {
    if (action_id == "refresh_rfid") {
        // Probe every connected CFS unit's RFID tags. Inserting a spool does NOT
        // auto-read its tag: the box reports vender/color/material as sentinels
        // until BOX_INFO_REFRESH scans them (spool then shows as "unknown"/empty
        // in the UI until refreshed). ADDR is the 1-based unit index; NUM is a
        // per-slot bitflag (A=1, B=2, C=4, D=8), so NUM=15 (0b1111) refreshes all
        // four slots of the unit. Sent verbatim on both K2 and K1 macro variants,
        // like the other BOX_* control commands. (prestonbrown/helixscreen#1077,
        // workflow reported by cubewhy.)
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

    if (action_id == "calibrate_purge_chute") {
        // The section-detail overlay routes this action to the guided chute
        // overlay instead of executing it; landing here means the routing
        // hook did not run (e.g. a future caller bypassing the overlay).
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
    const nlohmann::json* boxes = ju::find_member(box_json, "boxes");
    // Before the first poll boxes[] is empty and data_ready false; neither
    // says anything about the link yet.
    if (boxes == nullptr || !boxes->is_array() || !ju::safe_bool(box_json, "data_ready", false) ||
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
    const nlohmann::json params = {
        {"objects", nlohmann::json::object({{"box", nlohmann::json()}})}};
    auto done = std::make_shared<DeviceActionDone>(std::move(on_done));
    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query", params,
        [token, done](const nlohmann::json& response) {
            const nlohmann::json* box = nullptr;
            if (const auto* result = helix::json_util::find_member(response, "result")) {
                if (const auto* status = helix::json_util::find_member(*result, "status")) {
                    box = helix::json_util::find_member(*status, "box");
                }
            }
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

// ============================================================================
// Cutter / purge-chute calibration (K1 stock dialect only)
// ============================================================================
//
// Both flows below are the stock screen's verified choreography for a K1 Max
// + CFS on fw 2.3.5.33 (prestonbrown/helixscreen#1282). Every entry gates on
// macro_variant_ == K1: the K2 box firmware ships none of these commands
// (its cutter check is MOTOR_CHECK_CUT_POS) and the Kalico fork was never
// observed to expose them either.

AmsError
AmsBackendCfs::calibrate_cutter(std::function<void(bool ok, const std::string& line)> on_result) {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Cutter calibration is K1-stock only");
    }
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    if (calibration_in_flight_) {
        return AmsErrorHelper::busy("calibration");
    }

    // Klipper reports the result on the gcode response stream, not in the
    // gcode/script RPC reply: listen for the terminal lines while the macro
    // runs. The handler touches only the shared watch, so it is safe on the
    // WebSocket thread and after the backend is gone (the entry then stays
    // registered on the client until teardown, updating a watch nobody reads).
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

    auto token = lifetime_.token();
    auto on_complete = [this, on_result, watch, unregister]() {
        calibration_in_flight_ = false;
        unregister();
        const std::string& line =
            !watch->found_line.empty() ? watch->found_line : watch->saved_line;
        if (on_result) {
            on_result(true, line);
        }
    };
    auto on_error = [this, token, on_result, unregister](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::cutcal_err", [this, token, on_result, unregister, err]() {
            calibration_in_flight_ = false;
            unregister();
            if (on_result) {
                on_result(false, err.message);
            }
        });
    };
    const AmsError err =
        execute_gcode("BOX_FIND_CUT_POS", std::move(on_complete), std::move(on_error));
    if (!err.success()) {
        // The send was refused outright; neither callback will fire to drop
        // the watch, so remove it here rather than leaking the handler.
        unregister();
    } else {
        calibration_in_flight_ = true;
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
    // XYZ_ZERO is the flow's own full home (~55s incl. PRTouch Z); PREPARE
    // then parks Y at the box's safe position and extrudes X. Jogging may
    // only start once both acked. Every step boundary polls the cancel flag:
    // once the user has left the flow, no further step goes out.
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

AmsError AmsBackendCfs::jog_chute_y(float delta_mm) {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute jog is K1-stock only");
    }
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    // The stock screen's script form, verbatim: the state save/restore keeps
    // the caller's absolute/relative mode intact and M400 makes the RPC ack
    // wait for the move to finish, so back-to-back jogs cannot accumulate
    // uncommitted travel.
    const std::string script =
        fmt::format("SAVE_GCODE_STATE NAME=myMoveState\n G91\n G0 Y{:.3f} F3000\n M400\n"
                    " RESTORE_GCODE_STATE NAME=myMoveState",
                    delta_mm);
    return execute_gcode(script);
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
    // The firmware reports the pair it wrote on the gcode response stream;
    // capture it the way calibrate_cutter watches its lines, with the same
    // shared_ptr lifetime so the WebSocket-thread handler stays valid even
    // after the backend is gone.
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
    // SAVE_POS reads the LIVE toolhead position into box.cfg's
    // extrude_pos_x/y (HelixScreen sends no coordinate); Y_SAFE re-parks
    // after the save so the flow ends in the parked state. The save only
    // ever runs after PREPARE, so a failure always re-parks.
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

// ============================================================================
// Override layering (shared FilamentSlotOverrideStore)
// ============================================================================

std::map<int, int> AmsBackendCfs::collect_insert_probes_locked(const nlohmann::json& box) {
    std::map<int, int> probes;
    // Stock dialect only. The flat/Fork modules define their own command set
    // and were never observed to expose BOX_GET_RFID.
    if (schema_ == CfsSchema::Flat)
        return probes;

    for (int n = 1; n <= 4; ++n) {
        auto unit_it = box.find("T" + std::to_string(n));
        if (unit_it == box.end() || !unit_it->is_object())
            continue;
        auto vender_it = unit_it->find("vender");
        if (vender_it == unit_it->end() || !vender_it->is_array())
            continue;
        const int bays = std::min(4, static_cast<int>(vender_it->size()));
        for (int bay = 0; bay < bays; ++bay) {
            const auto& v = (*vender_it)[bay];
            if (!v.is_string())
                continue;
            const int global_idx = (n - 1) * 4 + bay;
            const bool occupied = !is_vender_sentinel(v.get<std::string>());
            bay_tag_resolved_[global_idx] = occupied && v.get<std::string>() != "unknown";

            // First sighting of this bay seeds the map WITHOUT probing. Every
            // occupied bay would otherwise look like an insert on the first
            // poll after startup and trigger a burst of reads for spools that
            // have not moved.
            auto prev = bay_occupied_.find(global_idx);
            const bool first_sighting = prev == bay_occupied_.end();
            const bool was_occupied = !first_sighting && prev->second;
            bay_occupied_[global_idx] = occupied;

            if (first_sighting || !occupied || was_occupied)
                continue;

            // Occupied now, empty last poll: a spool went in, so probe it.
            //
            // Deliberately NOT skipped when material_type already holds a real
            // code. material_type LATCHES: bay C on the test rig read a stale
            // 101001 from a spool removed days earlier, so "already resolved"
            // is indistinguishable from "stale" here and skipping on it means
            // never probing the bays that most need it. One redundant refresh
            // on a genuinely unchanged tag is the cheaper mistake.
            probes[n] |= (1 << bay);
        }
    }
    return probes;
}

namespace {

/// The colour a frame states about a bay, as evidence or absent.
std::optional<uint32_t> stated_color(uint32_t color_rgb) {
    return helix::ams::is_declarable_color(color_rgb) ? std::optional<uint32_t>{color_rgb}
                                                      : std::nullopt;
}

} // namespace

bool AmsBackendCfs::check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                               const std::string& observed_uid,
                                               bool edit_in_flight) {
    // A baseline in the other schema's shape cannot equal any reading of this
    // one, so only the colour, the one field both spell alike, still compares.
    // A different colour is a swap and stays a Changed comparison; the same
    // colour, or none on either side, makes the reading a first observation.
    // The observed side must name the current schema too: a reading this
    // schema could also have spelled the other way is compared as usual,
    // which never leaves a slot blind to its own swaps.
    if (const auto base = rfid_tracker_.baseline(slot_index)) {
        const auto base_schema = fingerprint_schema(*base);
        const std::string base_rgb = fingerprint_rgb(*base);
        const std::string observed_rgb = fingerprint_rgb(observed_uid);
        const bool colour_moved =
            !base_rgb.empty() && !observed_rgb.empty() && base_rgb != observed_rgb;
        if (base_schema && *base_schema != schema_ && fingerprint_schema(observed_uid) == schema_ &&
            !colour_moved) {
            spdlog::info("{} Slot {} fingerprint {} is from the other box schema, "
                         "re-baselining on {}",
                         backend_log_tag(), slot_index, *base, observed_uid);
            rfid_tracker_.forget_baseline(slot_index);
        }
    }

    std::string old_uid;
    const auto event = rfid_tracker_.observe(slot_index, observed_uid, &old_uid);

    // A write of ours the box has not yet restated. The box confirms it by
    // reporting exactly what was written, which is that write's own echo;
    // until then, or until
    // kPendingWriteTimeout passes, a change is that write (or an earlier one)
    // coming back. A later edit replaces the expectation, so the echo of an
    // edit made a second before it still lands inside the window.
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
        // The box handing back what our own edits wrote, a field at a time.
        // The spool never moved; the baseline has advanced, so the next
        // genuine swap is judged against the values we wrote.
        spdlog::debug("{} Slot {} RFID fingerprint {} -> {} with an edit unconfirmed - "
                      "override retained",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    auto ovr_it = overrides_.find(slot_index);
    if (ovr_it == overrides_.end()) {
        spdlog::debug("{} Slot {} RFID fingerprint changed {} -> {} (no override to clear)",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    spdlog::info("{} Slot {} RFID fingerprint changed {} -> {}, clearing override "
                 "(physical spool swap detected)",
                 backend_log_tag(), slot_index, old_uid, observed_uid);

    // Delegate erase + field reset + clear_async to the shared helper so
    // hardware-event clears and user-initiated clears share one field-reset
    // policy. Caller already holds mutex_.
    (void)ovr_it;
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

    // Colour and material are the box's own to restate. The FillUnsetOnly
    // auto-mirror writes ONLY color_rgb/color_set and material (see
    // mirror_firmware_to_lane_data), so it can never populate a brand, spool
    // name or Spoolman id. A record carrying any of those came from a user
    // assignment (or a Spoolman link), which survives an empty bay.
    // Without this, a bay that reads EMPTY for one poll (a genuine unload, but
    // equally a transient unreadable-tag read) silently destroys the user's
    // Spoolman linkage.
    //
    // catalog_id belongs in the same list and is NOT redundant with brand: a
    // Generic catalog product carries an empty brand, so a user who picked one
    // leaves brand/spool_name/ids all empty and would fall through to the
    // auto-mirror-residue verdict below. Nothing but a user pick can ever write
    // it — the mirror has no notion of a catalog product.
    if (!o.brand.empty() || !o.spool_name.empty() || o.spoolman_id != 0 ||
        o.spoolman_vendor_id != 0 || !o.catalog_id.empty() || !o.product_name.empty()) {
        return false;
    }

    // What's left in overrides_ for an empty bay is pure firmware auto-mirror
    // residue — color/material describing a spool that is no longer seated.
    // Erase it so the lane_data record stops advertising a stale
    // color/material to OrcaSlicer, and so the lane stops declaring an identity
    // the empty bay would go on ghosting.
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
        // Keep everything and ask. The notice is self-gating, so a lane with
        // nothing the new spool could contradict stays silent.
        helix::ui::queue_update("AmsBackendCfs::judge_insert_locked", [slot_index] {
            helix::ui::offer_clear_after_unverified_insert(slot_index);
        });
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
    if (helix::ams::is_declarable_color(slot.color_rgb)) {
        after.color_rgb = slot.color_rgb;
    }
    after.tag_read_complete = !after.material.empty() || after.color_rgb.has_value();

    const auto prev = bay_present_.find(slot_index);
    if (prev == bay_present_.end()) {
        // The first sighting is the session's baseline, never an edge.
        bay_present_[slot_index] = *present;
        if (*present) {
            bay_evidence_[slot_index] = after;
        }
        return false;
    }
    if (prev->second == *present) {
        // No edge for the bay, but a pending stock insert still moves: every
        // frame is another chance for its probe's answer to land.
        if (schema_ == CfsSchema::Flat || *present) {
            const auto pit = pending_inserts_.find(slot_index);
            if (pit != pending_inserts_.end()) {
                const PendingInsert pending = pit->second;
                if (slot.material == pending.edge_material &&
                    stated_color(slot.color_rgb) == pending.edge_color) {
                    if (insert_probe_deferred_locked(slot_index)) {
                        // The probe is parked until the box is idle, so its
                        // answer has not had its chance: the quiet count holds
                        // at zero rather than expiring into a verdict the
                        // deferred probe still owes, and the wait restarts
                        // once the probe is released.
                        pit->second.quiet_frames = 0;
                        return false;
                    }
                    if (++pit->second.quiet_frames < kInsertProbeWaitFrames) {
                        return false;
                    }
                    pending_inserts_.erase(pit);
                    // The probe had its wait. A vender resolved past "unknown"
                    // is the reader having finished with this seating, and the
                    // values it left standing are the ones it re-read, so they
                    // are judged as the inserted spool's own reading - where a
                    // fingerprint matching the pulled spool's is the same
                    // spool and stays silent. An unresolved vender means the
                    // latched values still describe the PULLED spool and the
                    // reader said nothing about the new one at all.
                    if (bay_tag_resolved_[slot_index]) {
                        helix::ams::SpoolEvidence reread;
                        if (!slot.material.empty()) {
                            reread.material = slot.material;
                        }
                        reread.color_rgb = stated_color(slot.color_rgb);
                        reread.tag_read_complete = true;
                        return judge_insert_locked(slot, slot_index, pending.before, reread);
                    }
                    return judge_insert_locked(slot, slot_index, pending.before,
                                               helix::ams::SpoolEvidence{});
                }
                // A statement different from the latched one is the probe's
                // answer about the inserted spool.
                pending_inserts_.erase(pit);
                bay_evidence_[slot_index] = after;
                return judge_insert_locked(slot, slot_index, pending.before, after);
            }
        }
        return false;
    }
    prev->second = *present;
    if (!*present) {
        // A removal is not an insert. The reading stays filed so the next
        // insert can be compared against the spool that was just pulled, and
        // an insert still awaiting its probe is dropped with the spool: there
        // is nothing in the bay to ask about.
        pending_inserts_.erase(slot_index);
        return false;
    }

    std::optional<helix::ams::SpoolEvidence> before;
    if (auto it = bay_evidence_.find(slot_index); it != bay_evidence_.end()) {
        before = it->second;
    }

    if (schema_ == CfsSchema::Flat) {
        // The fork states each bay's identity fresh every frame, so the edge
        // frame itself is the reading.
        bay_evidence_[slot_index] = after;
        return judge_insert_locked(slot, slot_index, before, after);
    }

    // The stock arrays latch: the edge frame restates the pulled spool's
    // colour and material, so judging it there calls every untagged insert
    // the same spool. Open a pending insert and judge the first frame that
    // states something different - the RFID probe's answer.
    pending_inserts_[slot_index] =
        PendingInsert{before, slot.material, stated_color(slot.color_rgb), 0};
    return false;
}

void AmsBackendCfs::clear_override_fields(SlotInfo& slot) const {
    slot.clear_spoolman_link();
    slot.remaining_weight_g = -1.0f;
    slot.total_weight_g = -1.0f;
    slot.color_name.clear();
    slot.multi_color_hexes.clear();
    slot.color_mode.clear();
    slot.catalog_id.clear();
    slot.product_name.clear();
}

void AmsBackendCfs::update_runout_episode_locked() {
    const bool tripped = system_info_.filament_runout;
    const int previous = runout_latch_seen_;
    runout_latch_seen_ = tripped ? 1 : 0;

    if (!tripped) {
        // The latch cleared: a successful extrude re-established filament at
        // the gate, so this episode is over. Whatever empties the lane next
        // is a deliberate unload, not the runout this capture described.
        if (runout_lane_ >= 0) {
            spdlog::debug("{} runout latch cleared - episode for slot {} ended without a strip",
                          backend_log_tag(), runout_lane_);
            runout_lane_ = -1;
        }
        return;
    }

    // Only a 0 -> 1 rise this session actually witnessed is a runout edge. A
    // first sighting already at 1 (previous == -1, session started mid-runout)
    // has no before-state to rise from, and a latch still 1 from an earlier
    // observation must not arm a second episode.
    if (previous != 0) {
        return;
    }

    // Capture the feeding lane NOW. filament_runout is box-wide and sticky,
    // and current_slot drops to -1 once no unit reports an active lane - by
    // the time the exhausted spool is pulled, the active-lane signal is gone.
    // -2 is the bypass sentinel, not a bay; treat it as no capture rather
    // than storing an unmatchable lane.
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
    if (o.spoolman_id == 0 && o.spoolman_vendor_id == 0) {
        // No remembered link on this lane; the episode stays armed in case a
        // link appears before the latch clears.
        return;
    }

    const int old_id = o.spoolman_id;
    // Drop ONLY the Spoolman handle. Brand, material, color, catalog pick,
    // declarations and temperatures describe the lane's contents and survive -
    // the fresh spool the user loads keeps inheriting a correctly-labeled
    // lane while the exhausted spool's id stops being re-asserted onto it.
    o.spoolman_id = 0;
    o.spoolman_filament_id = 0;
    o.spoolman_vendor_id = 0;
    o.spoolman_orca_filament_id.clear();

    // Immediate visibility on the live SlotInfo. apply_resolved_lane runs after
    // this, so the zeros only survive if no lane source still declares the ids,
    // which is what the retraction below is for. The three handles die together:
    // a filament definition id whose spool id is gone names nothing, and the
    // paint would put it back on the very next poll.
    slot.spoolman_id = 0;
    slot.spoolman_filament_id = 0;
    slot.spoolman_vendor_id = 0;
    slot.spoolman_orca_filament_id.clear();

    // The lane's own records lose the handle too, and only the handle: #1390 is
    // exactly that a bay's identity outlives the spool and labels the one
    // loaded next, so brand, material and colour stay standing. Both declaring
    // sources carry the retraction, since either can hold the id: the user's
    // record the binding they chose, the server's the spool it named.
    helix::ams::retract_lane_declarations(lane_id(slot_index), [](helix::ams::Observation& kept) {
        kept.spoolman_id.reset();
        kept.spoolman_filament_id.reset();
        kept.spoolman_vendor_id.reset();
        kept.spoolman_orca_filament_id.reset();
    });

    spdlog::info("{} slot {} reads empty after a confirmed runout - dropping the remembered "
                 "Spoolman link (spool {}), keeping identity",
                 backend_log_tag(), slot_index, old_id);

    if (override_store_) {
        // POST the whole stripped record - clear_async would DELETE the
        // lane_data entry the identity fields must keep. Callback captures
        // by value only: the store may outlive this backend (same discipline
        // as every other save_async in this file).
        const std::string tag = backend_log_tag();
        override_store_->save_async(slot_index, o, [tag, slot_index](bool ok, std::string err) {
            if (!ok) {
                spdlog::warn("{} save_async failed for slot {}: {}", tag, slot_index, err);
            }
        });
    }

    // One episode, one lane, one strip: consumed here so a later transient
    // EMPTY read while the sticky latch never cleared cannot strip a
    // freshly relinked spool.
    runout_lane_ = -1;
}

void AmsBackendCfs::clear_slot_override(int slot_index) {
    // The lane half of Clear Spool. The box's own clear went out with the
    // cleared edit that precedes this (push_slot_identity_to_firmware), so
    // nothing is written to the box here.
    if (defer_clear_to_firmware_write(slot_index)) {
        return;
    }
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
