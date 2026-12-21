// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "lane_pa_applier.h"

#include "ams_state.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "i_moonraker_api.h"
#include "i_moonraker_sub_apis.h"
#include "klipper_extruder_naming.h"
#include "nozzle_size.h"
#include "pa_tuning.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "spool_tag_controller.h"
#include "tool_state.h"
#include "tune_controller.h"

#include <spdlog/spdlog.h>

namespace helix::lane_pa {

using helix::ui::observe;

LanePaApplier& LanePaApplier::instance() {
    static LanePaApplier applier;
    return applier;
}

LanePaApplier& applier() {
    return LanePaApplier::instance();
}

void LanePaApplier::set_sender(Sender sender) {
    sender_ = std::move(sender);
}

void LanePaApplier::attach() {
    detach();
    auto& ams = AmsState::instance();
    auto& tools = ToolState::instance();
    const auto changed = [](LanePaApplier* self, int) { self->on_lanes_changed(); };
    if (ams.are_subjects_initialized()) {
        slots_observer_ = observe<int>(ams.get_slots_version_subject(), this, changed,
                                       ams.get_subjects_lifetime());
    }
    if (tools.subjects_initialized()) {
        tool_observer_ = observe<int>(tools.get_active_tool_subject(), this, changed,
                                      tools.get_subjects_lifetime());
    }
}

void LanePaApplier::detach() {
    slots_observer_.reset();
    tool_observer_.reset();
    lifetime_.invalidate();
    seen_.clear();
    baselined_ = false;
}

void LanePaApplier::on_lanes_changed() {
    auto& ams = AmsState::instance();
    const auto& tools = ToolState::instance().tools();
    const int active = ToolState::instance().active_tool_index();

    std::map<std::string, int> tools_on;
    for (const ToolInfo& tool : tools) {
        ++tools_on[tool.effective_heater()];
    }
    std::map<std::string, Feeding> now;
    std::map<std::string, SlotInfo> lane_of;
    for (size_t i = 0; i < tools.size(); ++i) {
        const int tool = static_cast<int>(i);
        const std::string extruder = tools[i].effective_heater();
        // Where lanes share one extruder the active tool's lane is what feeds it; each lane
        // of a tool changer feeds its own.
        if (now.count(extruder) > 0 && tool != active) {
            continue;
        }
        const auto lane = ams.lane_feeding_tool(tool);
        if (!lane) {
            continue;
        }
        const LinkedSpool link = spool_link_of(lane->info);
        Feeding feeding;
        feeding.tool = tools_on[extruder] > 1 ? (tool == active ? tool : -1) : tool;
        feeding.slot = lane->slot;
        feeding.spoolman_id = link.spoolman_id;
        feeding.local_spool_id = link.local_spool_id;
        now[extruder] = feeding;
        lane_of[extruder] = lane->info;
    }

    if (!baselined_) {
        // The first look is what was already there, not a lane starting to feed.
        baselined_ = !now.empty();
        seen_ = std::move(now);
        return;
    }
    for (const auto& [extruder, feeding] : now) {
        const auto before = seen_.find(extruder);
        if (before != seen_.end() && before->second == feeding) {
            continue;
        }
        apply(extruder, &lane_of[extruder], feeding.slot, std::nullopt, true,
              "lane " + std::to_string(feeding.slot));
    }
    seen_ = std::move(now);
}

void LanePaApplier::on_spoolman_spool(const SpoolInfo& spool) {
    auto& ams = AmsState::instance();
    auto& state = get_printer_state();
    std::vector<helix::pa::SpoolOnExtruder> mounted;
    const auto& tools = ToolState::instance().tools();
    for (size_t i = 0; i < tools.size(); ++i) {
        const auto lane = ams.lane_feeding_tool(static_cast<int>(i));
        if (lane && lane->info.spoolman_id > 0) {
            mounted.push_back({lane->info.spoolman_id, tools[i].effective_heater()});
        }
    }
    const std::string extruder = helix::pa::extruder_for_spool(
        spool.id, mounted, state.temperature_state().active_extruder_name());

    std::optional<SlotInfo> lane;
    const int slot = ams.lane_holding_spool(LinkedSpool::spoolman(spool.id), -1);
    if (slot >= 0) {
        if (const AmsBackend* backend = ams.get_backend()) {
            lane = backend->get_slot_info(slot);
        }
    }
    apply(extruder, lane ? &*lane : nullptr, slot, spool.pressure_advance, false,
          "Spoolman spool " + std::to_string(spool.id));
}

void LanePaApplier::apply(const std::string& extruder, const SlotInfo* lane, int slot,
                          std::optional<float> filament_k, bool may_fetch, const std::string& why) {
    auto& state = get_printer_state();
    Inputs in;
    in.printing = job_holds_machine(state.print_state().get_print_lifecycle());
    in.nonlinear_model = state.temperature_state().extruder_pa_model(extruder).nonlinear();
    in.owned_elsewhere = helix::spool_tags::controller().owns_pressure_advance();
    if (lane != nullptr && lane->pressure_advance.has_value()) {
        in.lane = LaneK{*lane->pressure_advance, lane->pressure_advance_nozzle_mm};
    }
    in.filament_k = filament_k;
    in.nozzle_mm =
        helix::nozzle_size::head_nozzle(helix::nozzle_size::inputs_from_state(state),
                                        helix::tool_number_for_extruder(extruder).value_or(0));
    in.live_k = state.temperature_state().extruder_pressure_advance(extruder);

    const Decision decision = decide_activation(in);
    if (decision.skip == Skip::NothingSaved && may_fetch && lane != nullptr &&
        lane->spoolman_id > 0) {
        fetch_filament_k_then_apply(extruder, slot, lane->spoolman_id, why);
        return;
    }
    if (decision.skip != Skip::None) {
        static constexpr const char* kReasons[] = {"",
                                                   "during a print",
                                                   "a nonlinear model runs on the extruder",
                                                   "the spool tag reader sets PA",
                                                   "nothing saved",
                                                   "already applied"};
        spdlog::info("[LanePaApplier] {}: {} not applied ({})", why, extruder,
                     kReasons[static_cast<size_t>(decision.skip)]);
        return;
    }
    spdlog::info("[LanePaApplier] {}: K={:.4f} from the {} to {}", why, *decision.k,
                 source_name(decision.source), extruder);
    send(extruder, *decision.k);
}

void LanePaApplier::fetch_filament_k_then_apply(const std::string& extruder, int slot,
                                                int spoolman_id, const std::string& why) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (api == nullptr) {
        return;
    }
    const LifetimeToken token = lifetime_.token();
    api->spoolman().get_spoolman_spool(
        spoolman_id,
        [this, token, extruder, slot, spoolman_id, why](const std::optional<SpoolInfo>& spool) {
            if (!spool || !spool->pressure_advance) {
                return;
            }
            const float k = *spool->pressure_advance;
            token.defer("lane_pa::filament_k", [this, extruder, slot, spoolman_id, why, k]() {
                // The lane may have been reloaded while the fetch was out.
                const AmsBackend* backend = AmsState::instance().get_backend();
                if (backend == nullptr) {
                    return;
                }
                const SlotInfo lane = backend->get_slot_info(slot);
                if (lane.spoolman_id != spoolman_id) {
                    return;
                }
                apply(extruder, &lane, slot, k, false, why);
            });
        },
        [](const MoonrakerError& err) {
            spdlog::debug("[LanePaApplier] filament K unavailable: {}", err.message);
        },
        true);
}

void LanePaApplier::send(const std::string& extruder, float k) {
    if (sender_) {
        sender_(extruder, k);
        return;
    }
    helix::tune::set_pressure_advance(get_moonraker_api(), extruder, k);
}

} // namespace helix::lane_pa
