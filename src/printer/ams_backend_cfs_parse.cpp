// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

// AmsBackendCfs parsing: the two shapes of the `box` status, its console lines, and the spool
// fingerprints read off either.

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_internal.h"
#include "ams_tool_map_sync.h"
#include "cfs_status_parse.h"
#include "filament_catalog.h"
#include "filament_op_dispatch.h"
#include "json_utils.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hv/json.hpp"

namespace helix::printer {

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

bool is_versioned_flat(const nlohmann::json& box_json) {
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

int find_external_slot_index(const nlohmann::json& box_json) {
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

std::vector<int> flat_bay_indices(const nlohmann::json& box_json) {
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

// A lane color as every producer spells it (read_lane_color()), not CfsMaterialDb's "0RRGGBB" form,
// which is Creality's alone. Empty and malformed both give the default color.
static uint32_t parse_flat_slot_color(const std::string& raw) {
    const auto reading = helix::ams::read_lane_color(raw);
    return reading.kind == helix::ams::ColorReadingKind::Observed ? reading.rgb
                                                                  : kAmsDefaultSlotColor;
}

std::optional<bool> flat_gate_filament_present(const nlohmann::json& box_json) {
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

std::optional<SlotInfo> find_external_slot_reading(const nlohmann::json& box_json) {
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

std::string build_cfs_slot_uid(const nlohmann::json& unit_json, int local_index) {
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

std::string compose_cfs_flat_uid(const std::string& material, bool has_color, uint32_t color_rgb) {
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

std::string fingerprint_rgb(const std::string& fingerprint) {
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

std::string build_cfs_flat_slot_uid(const nlohmann::json& slot_json) {
    const auto color =
        helix::ams::read_lane_color(helix::json_util::safe_string(slot_json, "color"));
    return compose_cfs_flat_uid(flat_text_field(slot_json, "material"),
                                color.kind == helix::ams::ColorReadingKind::Observed, color.rgb);
}

bool AmsBackendCfs::detect_fork_dialect(const nlohmann::json& box_json) {
    return box_json.is_object() && helix::json_util::safe_int(box_json, "api_version", 0) == 1;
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

} // namespace helix::printer

#endif // HELIX_HAS_CFS
