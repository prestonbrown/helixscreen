// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

// AmsBackendCfs G-code for its three dialects (FILAMENT_BACKEND_CFS.md, "Why the scripts are what
// they are").

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_internal.h"
#include "cfs_status_parse.h"
#include "core/text_io.h"
#include "filament_op_dispatch.h"
#include "i_moonraker_api.h"
#include "lane_source_store.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <map>
#include <set>
#include <string>

namespace helix::printer {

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

std::string AmsBackendCfs::reset_gcode(CfsMacroVariant variant) {
    return variant == CfsMacroVariant::Fork ? std::string{} : std::string{"BOX_ERROR_CLEAR"};
}

std::string AmsBackendCfs::recover_gcode(CfsMacroVariant variant) {
    // The other modules have no BOX_ERROR_RESUME_PROCESS; on a K1 it is an unknown command. RESUME
    // reaches the box's half of the recovery by itself (CREALITY_CFS_K1_INTERNALS.md).
    return variant == CfsMacroVariant::K2 ? "BOX_ERROR_RESUME_PROCESS" : "RESUME";
}

} // namespace helix::printer

#endif // HELIX_HAS_CFS
