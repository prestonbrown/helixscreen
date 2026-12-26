// src/printer/cfs_status_parse.cpp
// SPDX-License-Identifier: GPL-3.0-or-later

#include "cfs_status_parse.h"

#include "ams_status_json.h"
#include "ams_tool_map_sync.h"
#include "core/text_io.h"
#include "filament_catalog.h"
#include "json_utils.h"
#include "lane_translation.h"
#include "sort_small.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <iterator>

namespace helix::printer {

std::string CfsMaterialDb::strip_code(const std::string& code) {
    if (code == "-1" || code == "None" || code.empty())
        return "";
    // A 6-character code is one prefix digit (the brand class) and the 5-character catalog id. K1
    // dumps have "000003" for catalog id "00003", Generic PETG (#968).
    if (code.size() == 6)
        return code.substr(1);
    return code;
}

uint32_t CfsMaterialDb::parse_color(const std::string& color_str) {
    if (color_str == "-1" || color_str == "None")
        return kDefaultColor;
    // Creality's "0RRGGBB" loses its pad; the rest is hex as every lane producer spells it.
    // Anything else is refused whole, so it shows as no color and not as a wrong one.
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
    return "T" + std::to_string(unit) + letter; // DISPLAY_NUMBERING_OK: CFS address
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

} // namespace helix::printer

namespace helix::cfs {

using printer::CfsMaterialDb;
using printer::FilamentCatalog;

namespace {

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

} // namespace

BoxFrameShape classify_box_frame(const nlohmann::json& box) {
    BoxFrameShape shape;
    using json_util::has_member;
    shape.has_top_level = has_member(box, "filament") || has_member(box, "map") ||
                          has_member(box, "auto_refill") || has_member(box, "state");
    shape.has_unit_data = has_member(box, "T1") || has_member(box, "T2") || has_member(box, "T3") ||
                          has_member(box, "T4");
    return shape;
}

std::optional<FilamentSensorDelta> parse_filament_sensor(const nlohmann::json& params) {
    const auto* it = json_util::find_member(params, "filament_switch_sensor filament_sensor");
    if (it == nullptr) {
        return std::nullopt;
    }
    FilamentSensorDelta d;
    if (it->is_object()) {
        d.filament_detected = ams::read_field<bool>(*it, "filament_detected");
    }
    return d;
}

std::optional<ExtruderTempDelta> parse_extruder(const nlohmann::json& params) {
    const auto* it = json_util::find_member(params, "extruder");
    if (it == nullptr) {
        return std::nullopt;
    }
    ExtruderTempDelta d;
    if (it->is_object()) {
        d.target_c = ams::read_field<double>(*it, "target");
        d.temperature_c = ams::read_field<double>(*it, "temperature");
    }
    return d;
}

std::optional<MotorControlDelta> parse_motor_control(const nlohmann::json& params) {
    const auto* it = json_util::find_member(params, "motor_control");
    if (it == nullptr) {
        return std::nullopt;
    }
    MotorControlDelta d;
    if (it->is_object()) {
        d.motor_ready = ams::read_field<bool>(*it, "motor_ready");
    }
    return d;
}

std::optional<BoxOperation> parse_box_operation(const nlohmann::json& operation) {
    if (!operation.is_object()) {
        return std::nullopt;
    }
    BoxOperation parsed;
    const std::string kind = json_util::safe_string(operation, "kind", "");
    if (kind == "load") {
        parsed.kind = BoxOperationKind::Load;
    } else if (kind == "change") {
        parsed.kind = BoxOperationKind::Change;
    } else if (kind == "unload") {
        parsed.kind = BoxOperationKind::Unload;
    } else if (kind == "runout") {
        parsed.kind = BoxOperationKind::Runout;
    } else if (kind == "resume") {
        parsed.kind = BoxOperationKind::Resume;
    }
    parsed.running = json_util::safe_string(operation, "state", "running") == "running";
    parsed.message = json_util::safe_string(operation, "message", "");
    parsed.target = json_util::safe_int(operation, "target", -1);
    parsed.elapsed = json_util::safe_int(operation, "elapsed", 0);

    const auto* steps = json_util::find_array(operation, "steps");
    if (steps == nullptr) {
        return parsed;
    }
    static constexpr struct {
        const char* name;
        BoxStepName step;
    } kKnown[] = {
        {"heat", BoxStepName::Heat},     {"cut", BoxStepName::Cut},
        {"unload", BoxStepName::Unload}, {"pull", BoxStepName::Pull},
        {"insert", BoxStepName::Insert}, {"load", BoxStepName::Load},
        {"purge", BoxStepName::Purge},   {"temperature", BoxStepName::Temperature},
        {"return", BoxStepName::Return},
    };
    bool all_pending = true;
    for (const auto& entry : *steps) {
        if (!entry.is_object()) {
            continue;
        }
        const std::string name = json_util::safe_string(entry, "name", "");
        const std::string step_state = json_util::safe_string(entry, "state", "");
        const bool active = step_state == "active";
        all_pending = all_pending && step_state == "pending";
        const auto* known = std::find_if(std::begin(kKnown), std::end(kKnown),
                                         [&](const auto& k) { return name == k.name; });
        if (known == std::end(kKnown)) {
            parsed.unknown_steps.push_back(name);
            continue;
        }
        if (active && parsed.active_index < 0) {
            parsed.active_index = static_cast<int>(parsed.steps.size());
            if (const nlohmann::json* t = json_util::find_member(entry, "temperature");
                t != nullptr && t->is_number()) {
                parsed.active_temperature = t->get<double>();
            }
        }
        parsed.steps.push_back(known->step);
        parsed.done.push_back(step_state == "done");
    }
    parsed.nothing_started = all_pending && !parsed.steps.empty();
    return parsed;
}

std::optional<FatalBoxFault> parse_fatal_box_fault(const nlohmann::json& box_state) {
    const auto* boxes = json_util::find_array(box_state, "boxes");
    if (boxes == nullptr) {
        return std::nullopt;
    }
    int position = 0;
    for (const auto& entry : *boxes) {
        const int here = position++;
        const nlohmann::json* fault = json_util::find_object(entry, "fault");
        if (fault == nullptr || json_util::safe_string(*fault, "category", "") != "fatal") {
            continue;
        }
        const std::string title = json_util::safe_string(*fault, "title", "");
        const std::string message = json_util::safe_string(*fault, "message", "");
        FatalBoxFault out;
        out.box = json_util::safe_int(entry, "address", here);
        if (title.empty()) {
            out.text = message.empty() ? json_util::safe_string(*fault, "status", "") : message;
        } else {
            out.text = message.empty() ? title : title + ". " + message;
        }
        return out;
    }
    return std::nullopt;
}

std::optional<ChuteWiperLine> parse_chute_wiper(const nlohmann::json& configfile_settings) {
    const nlohmann::json* box = json_util::find_member(configfile_settings, "box");
    if (!box) {
        return std::nullopt;
    }
    auto read = [box](const char* key) {
        const nlohmann::json* v = json_util::find_member(*box, key);
        return v ? json_util::as_double(*v, std::nan("")) : std::nan("");
    };
    const double left_x = read("clean_left_pos_x");
    const double right_x = read("clean_right_pos_x");
    const double left_y = read("clean_left_pos_y");
    const double right_y = read("clean_right_pos_y");
    if (!std::isfinite(left_x) || !std::isfinite(right_x) || !std::isfinite(left_y) ||
        !std::isfinite(right_y)) {
        return std::nullopt;
    }
    return ChuteWiperLine{std::min(left_x, right_x), std::max(left_x, right_x),
                          std::min(left_y, right_y)};
}

bool has_chute_extrude_pos(const nlohmann::json& configfile_settings) {
    const nlohmann::json* section = json_util::find_member(configfile_settings, "box");
    const nlohmann::json* option =
        section ? json_util::find_member(*section, "has_extrude_pos") : nullptr;
    return option && json_util::as_bool(*option);
}

std::optional<bool> has_cut_position(const nlohmann::json& configfile_settings) {
    const nlohmann::json* section = json_util::find_member(configfile_settings, "box");
    if (!section || !section->is_object()) {
        return std::nullopt;
    }
    const nlohmann::json* option = json_util::find_member(*section, "cut_pos_x");
    return option && std::isfinite(json_util::as_double(*option, std::nan("")));
}

bool has_registered_unit(const nlohmann::json& configfile_settings) {
    const nlohmann::json* section = json_util::find_member(configfile_settings, "auto_addr");
    const nlohmann::json* option =
        section ? json_util::find_member(*section, "mb_addr_table_uniids") : nullptr;
    if (!option) {
        return false;
    }
    const nlohmann::json table =
        option->is_string()
            ? nlohmann::json::parse(option->get_ref<const std::string&>(), nullptr, false)
            : *option;
    if (!table.is_array()) {
        return false;
    }
    for (const auto& entry : table) {
        if (!entry.is_array()) {
            continue;
        }
        for (const auto& byte : entry) {
            if (json_util::as_int64(byte) != 0) {
                return true;
            }
        }
    }
    return false;
}

bool is_vender_sentinel(const std::string& v) {
    return v.empty() || v == "none" || v == "None" || v == "-1";
}

bool is_material_code_sentinel(const std::string& v) {
    return v.empty() || v == "none" || v == "None" || v == "-1" || v == "unknown";
}

bool is_raw_tag_uid(const std::string& v) {
    constexpr size_t kMinUidChars = 8;
    return v.size() >= kMinUidChars &&
           std::all_of(v.begin(), v.end(), [](unsigned char c) { return std::isxdigit(c) != 0; }) &&
           std::any_of(v.begin(), v.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

std::string brand_from_vender(const std::string& vender) {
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
    return (record || is_raw_tag_uid(vender)) ? std::string{} : vender;
}

std::optional<int> tag_record_spoolman_id(std::string_view vender) {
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

std::vector<BayVender> parse_bay_venders(const nlohmann::json& box) {
    std::vector<BayVender> out;
    for (int n = 1; n <= 4; ++n) {
        const auto* unit_it = json_util::find_object(
            box, "T" + std::to_string(n)); // DISPLAY_NUMBERING_OK: firmware status key
        if (unit_it == nullptr) {
            continue;
        }
        auto* vender_it = helix::json_util::find_array(*unit_it, "vender");
        if (vender_it == nullptr) {
            continue;
        }
        const int bays = std::min(kBaysPerBox, static_cast<int>(vender_it->size()));
        for (int bay = 0; bay < bays; ++bay) {
            const auto& v = (*vender_it)[static_cast<size_t>(bay)];
            if (v.is_string()) {
                out.push_back({n, bay, v.get<std::string>()});
            }
        }
    }
    return out;
}

void reserve_address_gaps(AmsSystemInfo& info) {
    helix::sort_small(info.units.begin(), info.units.end(), [](const AmsUnit& a, const AmsUnit& b) {
        return a.first_slot_global_index < b.first_slot_global_index;
    });
    std::vector<AmsUnit> units;
    for (auto& unit : info.units) {
        for (int address = static_cast<int>(units.size()); address < unit.unit_index; ++address) {
            AmsUnit gap;
            gap.unit_index = address;
            gap.name =
                "T" + std::to_string(address + 1); // DISPLAY_NUMBERING_OK: unit name is its box key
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

AmsSystemInfo parse_stock_box(const nlohmann::json& box_json,
                              const std::unordered_map<int, std::string>* own_labels) {
    AmsSystemInfo info;
    info.type = AmsType::CFS;
    info.type_name = "CFS";
    info.tip_method = TipMethod::CUT;
    info.supports_purge = true;
    info.supports_bypass = false;

    // "-1" means absent everywhere in this object and must not read as on, hence the explicit 1.
    info.endless_spool_enabled = helix::json_util::safe_int(box_json, "auto_refill", 0) == 1;

    // box.filament is a selection index that outlives the filament. Only the toolhead switch says
    // it is loaded.
    info.filament_loaded = false;

    // 1 is no filament at the box gate, which is also so before a load; ams_state shows it only on
    // a paused print.
    info.filament_runout = helix::json_util::safe_int(box_json, "filament_useup", 0) == 1;

    if (const auto* tool_map = helix::json_util::find_object(box_json, "map")) {
        int max_tool = -1;
        json_util::for_each_member(*tool_map,
                                   [&](const std::string& tnn_key, const nlohmann::json&) {
                                       int slot = CfsMaterialDb::tnn_to_slot(tnn_key);
                                       if (slot >= 0 && slot > max_tool) {
                                           max_tool = slot;
                                       }
                                   });
        if (max_tool >= 0) {
            info.tool_to_slot_map.resize(max_tool + 1, -1);
            json_util::for_each_member(*tool_map, [&](const std::string& tnn_key,
                                                      const nlohmann::json& tnn_val) {
                // null for an unmapped tool.
                if (!tnn_val.is_string()) {
                    return;
                }
                int src = CfsMaterialDb::tnn_to_slot(tnn_key);
                int dst = CfsMaterialDb::tnn_to_slot(tnn_val.get<std::string>());
                if (src >= 0 && dst >= 0 && src < static_cast<int>(info.tool_to_slot_map.size())) {
                    info.tool_to_slot_map[src] = dst;
                }
            });
        }
    }

    // A group is ["101001", "0000000", ["T1A"], "PLA"]: the name resolves codes the catalog lacks,
    // and the lane list says which bays back each other up (#1391). A frame without the array is
    // not one where nothing groups.
    std::unordered_map<std::string, std::string> same_material_names;
    if (const auto* same_material = helix::json_util::find_array(box_json, "same_material")) {
        info.endless_spool_groups_reported = true;
        // One entry per addressable bay (T1A..T4D, tnn_to_slot's domain), not
        // one per CONNECTED unit: a box whose T1 dropped must not lose T2's
        // groups to a shorter vector.
        info.endless_spool_group_ids.assign(16, -1);
        int group_ordinal = 0;
        for (const auto& group : *same_material) {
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

    // The cached cfs slice: this runs on every spool move, and parsing the whole catalog costs
    // about 870 kB of heap.
    const auto cfs_catalog_snapshot = FilamentCatalog::load_codes_cached("cfs");
    const FilamentCatalog& cfs_catalog = *cfs_catalog_snapshot;

    for (int n = 1; n <= 4; ++n) {
        std::string key = "T" + std::to_string(n); // DISPLAY_NUMBERING_OK: box object key
        const auto* unit_obj = helix::json_util::find_object(box_json, key.c_str());
        if (!unit_obj) {
            spdlog::debug("[AMS CFS] {} not present or not an object", key);
            continue;
        }

        const auto& unit_json = *unit_obj;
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

        std::string ver = helix::json_util::safe_string(unit_json, "version", "-1");
        if (ver != "-1" && ver != "None") {
            unit.firmware_version = ver;
        }
        std::string sn = helix::json_util::safe_string(unit_json, "sn", "-1");
        if (sn != "-1" && sn != "None") {
            unit.serial_number = sn;
        }

        // Documented as strings.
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

        // A unit that dropped out reports a scalar "-1" or "None" where these arrays were, and a
        // string's size() is 1, so anything but an array counts as empty.
        auto array_field = [&unit_json](const char* field) -> nlohmann::json {
            const auto* it = json_util::find_array(unit_json, field);
            if (!it)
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

            std::string color_str = "-1";
            if (i < static_cast<int>(color_arr.size()) && color_arr[i].is_string()) {
                color_str = color_arr[i].get<std::string>();
            }
            slot.color_rgb = CfsMaterialDb::parse_color(color_str);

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

            // `vender` follows the spool: a name, or "unknown", while one is seated and a sentinel
            // when the bay is empty. Color and material latch after a removal (#1077).
            std::string vender_str = "none";
            if (i < static_cast<int>(vender_arr.size()) && vender_arr[i].is_string()) {
                vender_str = vender_arr[i].get<std::string>();
            }
            const bool vender_occupied = !is_vender_sentinel(vender_str);

            // For a code the catalog does not know: the vendor the box names, or Creality for a tag
            // it could not resolve, since the tags are Creality's own.
            if (slot.brand.empty() && vender_occupied) {
                slot.brand = brand_from_vender(vender_str);
            }

            std::string remain_str = "-1";
            if (i < static_cast<int>(remain_arr.size()) && remain_arr[i].is_string()) {
                remain_str = remain_arr[i].get<std::string>();
            }
            if (remain_str != "-1" && remain_str != "None") {
                slot.remaining_length_m =
                    helix::text_io::parse_leading<float>(remain_str).value_or(0.0f);
            }

            // Presence. `vender` decides for a tagged bay. An untagged spool has none, so there
            // `remain_len` stands in (#1077), but it latches after a removal and may be read only
            // where no tag was: a material_type code past its sentinels is a tag's, unless it is
            // one this app wrote (@p own_labels). color_value proves nothing, since it reads a real
            // color on every bay (FILAMENT_BACKEND_CFS.md, "Is a bay occupied").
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
                // What is left on an empty bay is the last spool's. The lane's own declarations are
                // not touched here.
                slot.brand.clear();
                slot.material.clear();
                slot.color_name.clear();
                slot.color_rgb = CfsMaterialDb::parse_color("-1");
                slot.remaining_length_m = 0.0f;
            }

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

    // From box.map alone, both directions; a tool it leaves out maps to its own number.
    printer::sync_tool_map_from_forward(info, /*identity_fallback=*/true);
    unmap_absent_bays(info);

    // The tool routed to the seated lane, which a remap makes another number than the lane's. A
    // lane no tool maps to keeps its own number: the panels read -1 as nothing loaded.
    if (info.current_slot >= 0) {
        const auto* seated = info.get_slot_global(info.current_slot);
        const int seated_tool = seated ? seated->mapped_tool : -1;
        info.current_tool = seated_tool >= 0 ? seated_tool : info.current_slot;
    }

    return info;
}

} // namespace helix::cfs
