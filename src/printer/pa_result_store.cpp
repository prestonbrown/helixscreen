// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "pa_result_store.h"

#include "ams_state.h"
#include "app_globals.h"
#include "display_numbering.h"
#include "i_moonraker_api.h"
#include "klipper_extruder_naming.h"
#include "lane_pressure_advance.h"
#include "moonraker_db_item.h"
#include "nozzle_size.h"
#include "printer_state.h"
#include "tool_state.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <ctime>

namespace helix::pa {

SpoolLookup classify_spool(const std::optional<SpoolInfo>& spool) {
    return spool && spool->filament_id > 0 ? SpoolLookup::Found : SpoolLookup::NoSpool;
}

int result_tool(int tuned_tool) {
    return tuned_tool >= 0 ? tuned_tool : ToolState::instance().active_tool_index();
}

int spool_feeding_tool(int tool) {
    const auto lane = AmsState::instance().lane_feeding_tool(tool);
    return lane && lane->info.spoolman_id > 0 ? lane->info.spoolman_id : 0;
}

std::optional<LaneTarget> lane_for_result(int tool) {
    auto lane = AmsState::instance().lane_feeding_tool(tool);
    if (!lane) {
        return std::nullopt;
    }
    lane->info.global_index = lane->slot;
    return lane_target(lane->info);
}

std::optional<LaneTarget> lane_target(const SlotInfo& lane) {
    const AmsBackend* backend = AmsState::instance().get_backend();
    if (backend == nullptr || !lane.is_present()) {
        return std::nullopt;
    }
    return LaneTarget{lane.global_index, ui::backend_lane_label(*backend, lane.global_index)};
}

std::optional<double> nozzle_on(const std::string& extruder) {
    return nozzle_size::nozzle_on_extruder(get_printer_state(), extruder);
}

AmsError save_to_lane(const LaneTarget& lane, float k, std::optional<double> nozzle_mm,
                      std::string_view source) {
    auto& ams = AmsState::instance();
    const AmsBackend* backend = ams.get_backend();
    const std::optional<SlotInfo> info =
        backend != nullptr && lane.slot >= 0
            ? std::optional<SlotInfo>(backend->get_slot_info(lane.slot))
            : std::nullopt;
    if (!info || !info->is_present() || !lane_pa::valid_k(k)) {
        return AmsError(AmsResult::SLOT_NOT_AVAILABLE,
                        "no spool in lane slot " + std::to_string(lane.slot),
                        lv_tr("No lane to save to"), lv_tr("Load a spool into the lane first"));
    }
    SlotInfo edited = *info;
    edited.pressure_advance = k;
    edited.pressure_advance_nozzle_mm = nozzle_mm;
    edited.pressure_advance_source = std::string(source);
    return ams.commit_slot_edit(lane.slot, *info, edited, SlotEditOrigin::User);
}

std::string saved_note(const std::optional<LaneTarget>& lane, const std::string& filament_name) {
    if (lane && !filament_name.empty()) {
        return fmt::format(fmt::runtime(lv_tr("Saved to {} and its Spoolman filament.")),
                           lane->label);
    }
    if (lane) {
        return fmt::format(fmt::runtime(lv_tr("Saved to {}.")), lane->label);
    }
    if (!filament_name.empty()) {
        return fmt::format(fmt::runtime(lv_tr("Saved to {}. It applies whenever this filament "
                                              "becomes active.")),
                           filament_name);
    }
    return {};
}

void save_result(IMoonrakerAPI* api, const std::optional<LaneTarget>& lane, float k,
                 std::optional<double> nozzle_mm, const std::optional<SpoolInfo>& spool,
                 SaveCallbacks callbacks) {
    if (lane) {
        const AmsError err = save_to_lane(*lane, k, nozzle_mm, "calibration");
        if (!err.success()) {
            ui::notify_ams_error(err, "Save pressure advance to lane");
            if (callbacks.lane_refused) {
                callbacks.lane_refused();
            }
            return;
        }
    }
    const bool to_filament = api != nullptr && spool && spool->filament_id > 0;
    const std::string name = to_filament ? spool->display_name() : std::string();
    if (!to_filament) {
        if (callbacks.saved) {
            callbacks.saved(saved_note(lane, name));
        }
        return;
    }
    save_to_filament(
        *api, spool->filament_id, k, lv_tr("Pressure advance"),
        [lane, name, saved = callbacks.saved]() {
            if (saved) {
                saved(saved_note(lane, name));
            }
        },
        [failed = callbacks.spoolman_failed](const MoonrakerError& err) {
            if (failed) {
                failed(err);
            }
        });
}

namespace {

void fetch_spool(IMoonrakerAPI& api, int spool_id,
                 std::function<void(SpoolLookup, const std::optional<SpoolInfo>&)> done) {
    api.spoolman().get_spoolman_spool(
        spool_id,
        [done](const std::optional<SpoolInfo>& spool) { done(classify_spool(spool), spool); },
        [done](const MoonrakerError&) { done(SpoolLookup::NoSpool, std::nullopt); });
}

} // namespace

void find_result_spool(IMoonrakerAPI& api, int tool_spool_id,
                       std::function<void(SpoolLookup, const std::optional<SpoolInfo>&)> done) {
    if (tool_spool_id > 0) {
        fetch_spool(api, tool_spool_id, std::move(done));
        return;
    }
    api.spoolman().get_spoolman_status(
        [&api, done](bool connected, int spool_id) {
            if (!connected || spool_id <= 0) {
                done(SpoolLookup::NoSpool, std::nullopt);
                return;
            }
            fetch_spool(api, spool_id, done);
        },
        [done](const MoonrakerError&) { done(SpoolLookup::Unavailable, std::nullopt); });
}

SavedK with_spool(SavedK saved, const std::optional<SpoolInfo>& spool) {
    if (spool) {
        saved.spool_id = spool->id;
        saved.filament_id = spool->filament_id;
        saved.filament_name = spool->display_name();
    }
    return saved;
}

void publish_result(IMoonrakerAPI& api, const SavedK& saved) {
    // Read-modify-write so results for other filaments and extruders survive.
    read_item_for_update(
        api, kMoonrakerNamespace, kMoonrakerKey,
        [&api, saved](const nlohmann::json& existing) {
            api.database_post_item(
                kMoonrakerNamespace, kMoonrakerKey, merge_moonraker_record(existing, saved),
                [source = saved.source]() {
                    spdlog::debug("[PA] Result ({}) published to Moonraker", source);
                },
                [](const MoonrakerError& err) {
                    spdlog::warn("[PA] Could not publish to Moonraker: {}", err.message);
                });
        },
        [](const MoonrakerError& err) {
            spdlog::warn("[PA] Not published, the stored record is unreadable: {}", err.message);
        });
}

void save_to_filament(IMoonrakerAPI& api, int filament_id, float k, const std::string& field_label,
                      std::function<void()> on_saved,
                      std::function<void(const MoonrakerError&)> on_error) {
    api.spoolman().set_spoolman_filament_extra_number(filament_id, kSpoolmanPaExtraKey, field_label,
                                                      k, std::move(on_saved), std::move(on_error));
}

std::string utc_now_iso() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    gmtime_r(&now, &tm);
    char buf[32];
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

} // namespace helix::pa
