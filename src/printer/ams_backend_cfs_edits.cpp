// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

// AmsBackendCfs edits: what a slot edit or a tool remap writes to the box.

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_internal.h"
#include "ams_tool_map_sync.h"
#include "cfs_status_parse.h"
#include "core/text_io.h"
#include "filament_catalog.h"
#include "filament_slot_override.h"
#include "filament_variants.h"
#include "i_moonraker_api.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "moonraker_error.h"
#include "notice.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <functional>
#include <optional>
#include <string>
#include <utility>

namespace helix::printer {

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
                                  helix::SharedCallback<void()> taken,
                                  helix::SharedCallback<void(const MoonrakerError&)> refused) {
    std::optional<helix::cfs::DaemonMaterial> notice;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = unconfirmed_writes_.find(slot_index); it != unconfirmed_writes_.end()) {
            notice = it->second.notice;
        }
    }
    // The daemon hears of a write only once Klipper has run it.
    const auto written = [this, notice, taken] {
        taken();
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

} // namespace helix::printer

#endif // HELIX_HAS_CFS
