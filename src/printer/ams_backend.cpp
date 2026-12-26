// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend.h"

#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_indx.h"
#include "ams_backend_openams.h"
#include "ams_state.h"
#include "settings_manager.h"
#include "system/afc_message_dedup.h"
#include "ui/ams_drawing_utils.h"
#ifdef HELIX_ENABLE_MOCKS
#include "ams_backend_mock.h"
#include "app_globals.h"
#include "env_knobs.h"
#include "mock_persona.h"
#include "moonraker_client_mock.h"
#endif
#include "ams_backend_ad5x_ifs.h"
#if HELIX_HAS_CFS
#include "ams_backend_cfs.h"
#endif
#if HELIX_HAS_ACE
#include "ams_backend_ace.h"
#endif
#if HELIX_HAS_QIDI
#include "ams_backend_qidi.h"
#endif
#if HELIX_HAS_SNAPMAKER
#include "ams_backend_multiace.h"
#include "ams_backend_snapmaker.h"
#endif
#include "ams_backend_toolchanger.h"
#include "filament_database.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "i_moonraker_api.h"
#include "lane_apply.h"
#include "lane_translation.h"
#include "lvgl/src/others/translation/lv_translation.h"
#include "printer_discovery.h"
#include "runtime_config.h"
#include "text_io.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string_view>
#include <tuple>

namespace helix {

namespace {
// Task 15 R2: ACE (500ms REST poll) and AD5X IFS (5s whole-file HTTP poll)
// are the only AMS backends that need a raw HTTP transport instead of the
// WebSocket JSON-RPC channel every other backend rides. On ESP32 that
// transport is the Task 10 HTTP lane (EspHttpLane) — a single dedicated
// worker thread with a bounded, capped fetch model — still an evaluation arm
// pending a real-hardware budget/latency measurement, so it's gated by
// CONFIG_HELIX_AMS_HTTP_POLL_BACKENDS (default n). Flipping the flag is the
// only delta between "unsupported on this screen" and a real backend.
// Desktop always supports both (unconditional real HTTP stack).
#if defined(ESP_PLATFORM)
bool http_poll_ams_backends_supported() {
    // A Kconfig bool set to 'n' (the default) is OMITTED from sdkconfig.h
    // entirely, not defined as 0 — so this must be a preprocessor #if, not a
    // runtime return of the macro's value (the latter fails to compile when
    // off: the token is simply undeclared).
#if CONFIG_HELIX_AMS_HTTP_POLL_BACKENDS
    return true;
#else
    return false;
#endif
}
#else
constexpr bool http_poll_ams_backends_supported() {
    return true;
}
#endif
} // namespace

// ============================================================================
// Endless Spool - shared validation, reset loop and eligibility rule
// ============================================================================

namespace {

/// The one self-backup rejection. Three backends used to phrase this three
/// different ways for the same condition.
AmsError endless_spool_self_backup_error(int slot_index) {
    return AmsError(AmsResult::INVALID_SLOT,
                    "Slot " + std::to_string(slot_index) +
                        " cannot be its own endless spool backup",
                    "A slot cannot back itself up", "Select a different backup slot", slot_index);
}

/// The one read-only rejection, carrying the backend's translated reason.
AmsError endless_spool_read_only_error(helix::printer::EndlessSpoolRestriction restriction) {
    std::string reason = helix::printer::endless_spool_restriction_text(restriction);
    return AmsError(AmsResult::NOT_SUPPORTED,
                    "Endless spool is read-only on this backend" +
                        (reason.empty() ? std::string() : " (" + reason + ")"),
                    reason.empty() ? std::string("Endless Spool cannot be changed here") : reason,
                    "");
}

} // namespace

int AmsBackend::endless_spool_slot_count() const {
    return get_system_info().total_slots;
}

std::optional<int> AmsBackend::runout_backup_for(int slot) const {
    const auto caps = get_endless_spool_capabilities();
    const auto config = get_endless_spool_config();
    if (!caps.editable() && config.empty()) {
        return std::nullopt;
    }
    return helix::printer::endless_spool_backup_for(config, slot);
}

AmsError AmsBackend::set_endless_spool_backup(int slot_index, int backup_slot) {
    const auto caps = get_endless_spool_capabilities();
    if (!caps.available()) {
        return AmsErrorHelper::not_supported("Endless spool");
    }
    if (!caps.editable()) {
        return endless_spool_read_only_error(caps.restriction);
    }

    const int slot_count = endless_spool_slot_count();
    if (slot_count <= 0) {
        return endless_spool_read_only_error(helix::printer::EndlessSpoolRestriction::NotReady);
    }
    const int max_slot = slot_count - 1;

    if (slot_index < 0 || slot_index > max_slot) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, max_slot);
    }
    if (backup_slot != -1) {
        if (backup_slot < 0 || backup_slot > max_slot) {
            return AmsErrorHelper::invalid_slot(lane_noun(), backup_slot, max_slot);
        }
        if (backup_slot == slot_index) {
            return endless_spool_self_backup_error(slot_index);
        }
    }

    return apply_endless_spool_backup(slot_index, backup_slot);
}

AmsError AmsBackend::set_endless_spool_enabled(bool enabled) {
    const auto caps = get_endless_spool_capabilities();
    if (!caps.available()) {
        return AmsErrorHelper::not_supported("Endless spool");
    }
    if (!caps.switchable) {
        return endless_spool_read_only_error(caps.restriction);
    }
    spdlog::info("[AMS Backend] Switching Endless Spool {}", enabled ? "on" : "off");
    return apply_endless_spool_enabled(enabled);
}

AmsError AmsBackend::reset_endless_spool() {
    const auto caps = get_endless_spool_capabilities();
    if (!caps.available()) {
        return AmsErrorHelper::not_supported("Reset endless spool");
    }
    if (!caps.editable()) {
        return endless_spool_read_only_error(caps.restriction);
    }

    // Same guard as set_endless_spool_backup(): a backend that is editable() but
    // has not yet reported total_slots would otherwise skip the loop entirely and
    // hand back success() — the user confirms a destructive warning, nothing is
    // cleared, and nothing says so.
    const int slot_count = endless_spool_slot_count();
    if (slot_count <= 0) {
        return endless_spool_read_only_error(helix::printer::EndlessSpoolRestriction::NotReady);
    }
    spdlog::info("[AMS Backend] Clearing endless spool backups for {} slots", slot_count);

    // Continue past failures so as many slots as possible end up cleared, and
    // report the first error.
    AmsError first_error = AmsErrorHelper::success();
    for (int slot = 0; slot < slot_count; ++slot) {
        AmsError result = set_endless_spool_backup(slot, -1);
        if (!result.success()) {
            spdlog::error("[AMS Backend] Failed to clear endless spool backup for slot {}: {}",
                          slot, result.technical_msg);
            if (first_error.success()) {
                first_error = result;
            }
        }
    }
    return first_error;
}

helix::printer::BackupEligibility
AmsBackend::endless_spool_backup_eligibility(int slot_index, int backup_slot) const {
    using helix::printer::BackupEligibility;
    if (slot_index < 0 || backup_slot < 0 || slot_index == backup_slot) {
        return BackupEligibility::Incompatible;
    }
    // An unknown material on either side is eligible rather than blocking a
    // slot the user has simply not labelled yet.
    const std::string material = get_slot_info(slot_index).material;
    const std::string backup_material = get_slot_info(backup_slot).material;
    if (material.empty() || backup_material.empty()) {
        return BackupEligibility::Eligible;
    }
    if (!filament::materials_compatible(material, backup_material)) {
        return BackupEligibility::Incompatible;
    }
    // Same polymer. A filled grade still prints, so this is a heads-up rather
    // than a refusal - see BackupEligibility's own note.
    return filament::grades_match(material, backup_material) ? BackupEligibility::Eligible
                                                             : BackupEligibility::GradeDiffers;
}

lv_subject_t* AmsBackend::get_operation_step_index_subject(StepOperationType op) {
    // Narration-capable backends drive their step index through the
    // GcodeNarrationRouter, which writes AmsState's toolchange_step subject.
    if (!toolchange_phase_template(op).empty()) {
        return AmsState::instance().get_toolchange_step_subject();
    }
    return nullptr;
}

std::vector<helix::printer::EnvironmentZone> AmsBackend::get_environment_zones(int unit) const {
    using helix::printer::EnvironmentZone;
    using helix::printer::ZoneDryingState;

    std::vector<EnvironmentZone> zones;
    const AmsSystemInfo info = get_system_info();

    for (size_t u = 0; u < info.units.size(); ++u) {
        const int unit_idx = static_cast<int>(u);
        if (unit >= 0 && unit_idx != unit) {
            continue;
        }
        const AmsUnit& au = info.units[u];
        const DryerInfo dryer = get_dryer_info(unit_idx);
        // Only a running cycle is visible here. Queued needs a firmware report that
        // this layer does not receive, so a backend that caps concurrent heaters
        // overrides to say so.
        const ZoneDryingState state =
            dryer.active ? ZoneDryingState::Active : ZoneDryingState::Idle;

        const bool per_slot = std::any_of(au.slots.begin(), au.slots.end(), [](const SlotInfo& s) {
            return s.environment.has_value();
        });

        if (per_slot) {
            for (const SlotInfo& s : au.slots) {
                if (!s.environment.has_value()) {
                    continue;
                }
                // slot_index is unit-relative; a zone's gates are global.
                const int gate = au.first_slot_global_index + s.slot_index;
                EnvironmentZone z;
                z.id = au.name + "#" + std::to_string(gate);
                z.gates = {gate};
                z.unit_index = unit_idx;
                z.env = *s.environment;
                z.dryer = dryer;
                // A dryer that heats gates one by one reports each lane's own part in
                // the cycle; one running gate does not make the whole unit Active.
                z.state = dryer.supports_gate_selection ? s.drying_state : state;
                if (dryer.supports_gate_selection) {
                    z.dryer.active = z.state == ZoneDryingState::Active;
                }
                zones.push_back(std::move(z));
            }
        } else if (au.environment.has_value() || dryer.supported) {
            EnvironmentZone z;
            // Falls back to an ordinal rather than the empty string: AmsUnit::name
            // carries no non-empty invariant, and two empty names would otherwise
            // collide on id == "" and let update_from_backend()'s id-match bind the
            // wrong zone's values.
            z.id = au.name.empty() ? "unit-" + std::to_string(unit_idx) : au.name;
            // The unit's name as every other screen shows it. A nameless unit keeps the
            // empty label, which zone_display_label() turns into a translated one.
            z.label = au.display_name.empty() && au.name.empty()
                          ? std::string{}
                          : ams_draw::get_unit_display_name(au, unit_idx);
            z.unit_index = unit_idx;
            z.gates.reserve(static_cast<size_t>(au.slot_count));
            for (int g = 0; g < au.slot_count; ++g) {
                z.gates.push_back(au.first_slot_global_index + g);
            }
            if (au.environment.has_value()) {
                z.env = *au.environment;
            }
            z.dryer = dryer;
            z.state = state;
            zones.push_back(std::move(z));
        }
    }
    return zones;
}

AmsError AmsBackend::start_drying_request(const DryingRequest& request) {
    if (!request.gates.empty() || request.rotate) {
        return AmsErrorHelper::not_supported("Drying selected gates");
    }
    if (request.humidity_pct) {
        return start_drying_to_humidity(request.temp_c, request.duration_min, *request.humidity_pct,
                                        request.fan_pct, request.unit);
    }
    return start_drying(request.temp_c, request.duration_min, request.fan_pct, request.unit);
}

AmsError AmsBackend::stop_drying_gates(int unit, const std::vector<int>& gates) {
    if (!gates.empty()) {
        return AmsErrorHelper::not_supported("Drying selected gates");
    }
    return stop_drying(unit);
}

HeadFilamentOps AmsBackend::head_filament_ops(int /*head*/) const {
    HeadFilamentOps ops;
    if (unload_is_manual()) {
        ops.unload = FilamentOpSupport::Manual;
        ops.unload_reason = lv_tr("This printer has no automatic unload. Cut the filament at the "
                                  "head and pull it out by hand.");
    }
    return ops;
}

std::optional<int> AmsBackend::head_source_slot(int head, const AmsSystemInfo& info) const {
    for (int slot = 0; slot < info.total_slots; ++slot) {
        const SlotInfo* lane = info.get_slot_global(slot);
        if (lane && lane->mapped_tool == head && head_for_slot(slot) == head) {
            return slot;
        }
    }
    return std::nullopt;
}

std::optional<int> AmsBackend::head_unload_slot(int head, const AmsSystemInfo& info) const {
    if (const auto source = head_source_slot(head, info)) {
        return source;
    }
    if (head_for_slot(head) == head) {
        return head;
    }
    return std::nullopt;
}

AmsError AmsBackend::unload_active_filament() {
    // Single source of truth for "unload active slot". Reads current_slot ONCE
    // from the same get_system_info() snapshot the caller would use, then
    // forwards. Backends' unload_filament overrides no longer re-resolve -1 →
    // current_slot themselves, so the UI's "is anything loaded?" check and the
    // unload call can't diverge on different snapshots.
    //
    // If current_slot is -1 (no active tool), -1 is forwarded — each backend
    // documents its own behavior for that case (Snapmaker: bare leaf macro,
    // Toolchanger: not_loaded, AFC: bare TOOL_UNLOAD).
    return unload_filament(get_system_info().current_slot);
}

void AmsBackend::update_slot_weight(int slot_index, float remaining_weight_g, float total_weight_g,
                                    bool persist) {
    // File the reading before the backend stores it, so a backend that refuses
    // the write still leaves the meter's own number on the lane rather than a
    // record that disagrees with every store.
    //
    // Only what this call states is filed. A total below zero is the caller
    // saying it has no total to report, and the record says so rather than
    // carrying an old one forward: an unobserved total leaves whatever the
    // backend holds standing, which is the same "leave it unchanged" the
    // parameter asks for.
    helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
    if (remaining_weight_g >= 0.0F) {
        metered.remaining_weight_g = remaining_weight_g;
    }
    if (total_weight_g >= 0.0F) {
        metered.total_weight_g = total_weight_g;
    }
    if (metered.remaining_weight_g.has_value() || metered.total_weight_g.has_value()) {
        helix::ams::ingest(lane_id(slot_index), metered);
    }
    // The meter's write is newer than an edit's weight still waiting to echo,
    // so that weight would never echo: it is superseded, not failed.
    if (persist && metered.remaining_weight_g.has_value()) {
        helix::ams::supersede_pending_weight(lane_id(slot_index));
    }

    update_slot_weight_impl(slot_index, remaining_weight_g, total_weight_g, persist);
}

void AmsBackend::persist_external_identity(int slot_index) {
    const std::optional<helix::ams::Observation> spoolman =
        helix::ams::lane_sources(lane_id(slot_index)).spoolman;
    if (!spoolman.has_value()) {
        return;
    }
    persist_external_identity_impl(slot_index, *spoolman);
}

void AmsBackend::apply_resolved_lane(SlotInfo& slot, int slot_index) {
    helix::ams::apply_resolved(slot, helix::ams::resolved_lane(lane_id(slot_index)));
}

AmsError AmsBackend::commit_user_edit(int slot_index, const SlotInfo& original,
                                      const SlotInfo& info) {
    const helix::ams::LaneId lane = lane_id(slot_index);
    const bool binding_changed = original.spoolman_id != info.spoolman_id;

    // An edit that keeps a spool cannot move what the spool states about
    // itself. A catalog pick names the product of the spool that was bound, so
    // binding a different spool takes it off the slot; an unlink keeps it.
    SlotInfo applied = firmware_owns_lane_identity()
                           ? info
                           : helix::ams::keep_spool_owned_identity(
                                 original, info, helix::ams::lane_sources(lane).spoolman);
    if (binding_changed && info.spoolman_id > 0) {
        applied.catalog_id.clear();
        applied.product_name.clear();
    }
    // The snapshot's tool is as old as the snapshot. An edit that moved no tool leaves the
    // lane on the one it serves now, whatever remapped it meanwhile.
    if (info.mapped_tool == original.mapped_tool) {
        applied.mapped_tool = get_slot_info(slot_index).mapped_tool;
    }

    // The lane shows the edit from the moment it is written until its echo
    // lands. The edit states the new binding, so an earlier Pending it amends
    // names the new spool too.
    const std::uint64_t filed_before = helix::ams::pending_filings(lane);
    helix::ams::Observation edit =
        helix::ams::user_edit_observation(original, applied, !firmware_owns_lane_identity());
    // A backend with no record of a lane's colors never states them back, so
    // the edit waits only on what can echo.
    if (!stores_multi_color()) {
        edit.multi_color_hexes.reset();
        edit.color_mode.reset();
    }
    helix::ams::file_pending(lane, edit);

    // Nor did an edit that left the weight alone state one: the snapshot's is what the spool
    // weighed when the editor opened, and a print meters it down meanwhile. Binding another
    // spool states that spool's weight, whatever the number.
    if (info.remaining_weight_g == original.remaining_weight_g &&
        !(binding_changed && info.spoolman_id > 0)) {
        applied.remaining_weight_g = get_slot_info(slot_index).remaining_weight_g;
    }

    AmsError err = apply_user_edit(slot_index, applied);
    // A partly applied edit still changed what it applied.
    if (!err.success() && !err.partially_applied) {
        helix::ams::withdraw_pending(lane, err.user_msg);
        repaint_slot_from_lane(slot_index);
        return err;
    }
    // The previous spool's details go once the new binding is written; a
    // refused relink keeps the spool still bound described. A binding the
    // firmware has yet to answer for is written once its echo lands.
    if (binding_changed) {
        const int new_spool = info.spoolman_id;
        const auto drop_previous = [lane, new_spool]() {
            const auto spoolman = helix::ams::lane_sources(lane).spoolman;
            if (spoolman.has_value() && spoolman->spoolman_id != new_spool) {
                helix::ams::drop_lane_source(lane, helix::ams::ObservationSource::Spoolman);
            }
        };
        if (firmware_edit_out(slot_index)) {
            helix::ams::await_pending(
                lane, filed_before,
                [drop_previous](helix::ams::PendingOutcome outcome, const std::string&) {
                    if (outcome == helix::ams::PendingOutcome::Echoed) {
                        drop_previous();
                    }
                });
        } else {
            drop_previous();
        }
    }
    repaint_slot_from_lane(slot_index);

    // The rest of the edit is saved, but a field the user moved and the spool
    // kept is not, and reporting success would tell them it was.
    const std::vector<std::string_view> kept =
        helix::ams::spool_owned_fields_dropped(original, info, applied);
    if (kept.empty()) {
        return err;
    }
    std::string kept_names;
    for (const std::string_view name : kept) {
        if (!kept_names.empty()) {
            kept_names += ", ";
        }
        kept_names += name;
    }
    if (!err.success()) {
        spdlog::warn("[AMS Backend] slot {} kept spool {}'s {} beside its own error: {}",
                     slot_index, info.spoolman_id, kept_names, err.technical_msg);
        return err;
    }
    AmsError kept_by_spool(AmsResult::WRONG_STATE,
                           fmt::format("slot {} is linked to spool {}; kept Spoolman's {}",
                                       slot_index, info.spoolman_id, kept_names),
                           lv_tr("Brand and material come from Spoolman"),
                           lv_tr("Everything else was saved. Change them in Spoolman."),
                           slot_index);
    kept_by_spool.partially_applied = true;
    return kept_by_spool;
}

std::optional<std::string>
match_material(const std::string& material, const std::vector<std::string>& list,
               const std::vector<std::pair<std::string, std::string>>& aliases) {
    const std::string input_lc = helix::text_io::to_lower(material);

    // Case-insensitive exact match against the whitelist.
    for (const auto& s : list) {
        if (helix::text_io::to_lower(s) == input_lc) {
            return s;
        }
    }

    // Firmware-specific aliases (e.g. "Silk PLA" -> "SILK" on AD5X, which the
    // shared filament DB groups differently).
    for (const auto& [alias, target] : aliases) {
        if (helix::text_io::to_lower(alias) == input_lc) {
            return target;
        }
    }

    // compat_group match via the filament database.
    auto info = filament::find_material(material);
    if (info.has_value() && info->compat_group != nullptr) {
        std::string_view group(info->compat_group);
        for (const auto& s : list) {
            auto s_info = filament::find_material(s);
            if (s_info.has_value() && s_info->compat_group != nullptr &&
                std::string_view(s_info->compat_group) == group) {
                return s;
            }
        }
    }
    return std::nullopt;
}

std::string AmsBackend::normalize_material(const std::string& material) const {
    auto supported = get_supported_materials();
    if (!supported || supported->empty()) {
        return material;
    }
    // Fallback: first whitelist entry (typically the safest / most common).
    return match_material(material, *supported, get_material_aliases())
        .value_or(supported->front());
}

#ifdef HELIX_ENABLE_MOCKS

// Helper to create mock backend with optional features.
//
// `mock_client` (when non-null) is the client the caller wants the AMS mock
// bound to. The AMS mock subscribes to its active-gcode-tool notifications so
// the active-tool indicator follows the gcode (mock-side proxy for production's
// printer.mmu.tool / toolchanger.tool_number).
static std::unique_ptr<AmsBackendMock>
create_mock_with_features(int gate_count, IMoonrakerClient* mock_client = nullptr) {
    auto mock = std::make_unique<AmsBackendMock>(gate_count);

    // Find the moonraker mock to subscribe to. get_moonraker_client_mock() is
    // the registered client narrowed to the concrete mock type — non-null only
    // when the client really is a MoonrakerClientMock, which is what the
    // dynamic_cast here used to establish (the firmware builds -fno-rtti).
    // When the caller named a client explicitly, it only counts if it is that
    // same object. The AmsState init path calls AmsBackend::create(NONE, null,
    // null) before the factory hooks up specific backends, so the registered
    // mock is the only handle we have at that point.
    ::MoonrakerClientMock* mc = get_moonraker_client_mock();
    if (mc && mock_client && static_cast<IMoonrakerClient*>(mc) != mock_client) {
        mc = nullptr;
    }
    if (mc) {
        AmsBackendMock* mock_ptr = mock.get();
        mc->add_active_gcode_tool_observer([mock_ptr](int tool, uint32_t color) {
            mock_ptr->on_simulated_gcode_tool_changed(tool, color);
        });
        spdlog::info("[AMS Backend] Mock backend subscribed to MoonrakerClientMock "
                     "active-gcode-tool notifications");
    } else {
        spdlog::debug("[AMS Backend] No MoonrakerClientMock available; mock backend "
                      "current_tool will stay at default (not simulator-driven)");
    }

    // ========================================================================
    // HELIX_MOCK_AMS — topology/type selection
    // ========================================================================
    const std::string ams_type = helix::mock::effective_mock_ams(std::getenv("HELIX_MOCK_AMS"),
                                                                 std::getenv("HELIX_MOCK_PRINTER"));

    if (!ams_type.empty()) {
        if (ams_type == "afc" || ams_type == "box_turtle" || ams_type == "boxturtle") {
            mock->set_afc_mode(true);
            spdlog::info("[AMS Backend] Mock AFC mode enabled");
        } else if (ams_type == "toolchanger" || ams_type == "tool_changer" || ams_type == "tc") {
            mock->set_tool_changer_mode(true);
            spdlog::info("[AMS Backend] Mock tool changer mode enabled");
        } else if (ams_type == "mixed") {
            mock->set_mixed_topology_mode(true);
            spdlog::info("[AMS Backend] Mock mixed topology mode enabled");
        } else if (ams_type == "multi") {
            mock->set_multi_unit_mode(true);
            spdlog::info("[AMS Backend] Mock multi-unit mode enabled");
        } else if (ams_type == "torture") {
            mock->set_torture_mode(true);
            spdlog::info("[AMS Backend] Mock torture profile enabled (5 units / 16 lanes)");
        } else if (ams_type == "stealth") {
            mock->set_stealth_mode(true);
            spdlog::info("[AMS Backend] Mock stealth profile enabled (5 units / 7 toolheads)");
        } else if (ams_type == "afc_direct") {
            mock->set_afc_direct_mode(true);
            spdlog::info("[AMS Backend] Mock direct-tool profile enabled (6 units / 4 extruders)");
        } else if (ams_type == "vivid") {
            mock->set_vivid_mixed_mode(true);
            spdlog::info("[AMS Backend] Mock ViViD mixed mode enabled");
        } else if (ams_type == "ifs" || ams_type == "ad5x" || ams_type == "ad5x_ifs") {
            mock->set_ifs_mode(true);
            // Z-Mod with its built-in AFC: the print start carries the map.
            mock->set_print_start_takes_tool_slots(helix::env_flag("HELIX_MOCK_ZMOD_AFC"));
            spdlog::info("[AMS Backend] Mock AD5X IFS mode enabled");
        } else if (ams_type == "htlf_toolchanger" || ams_type == "htlf_tc" || ams_type == "htlf") {
            mock->set_htlf_toolchanger_mode(true);
            spdlog::info("[AMS Backend] Mock HTLF+Toolchanger mode enabled");
        } else if (ams_type == "snapmaker" || ams_type == "snapswap" || ams_type == "u1") {
            mock->set_snapmaker_mode(true);
            spdlog::info("[AMS Backend] Mock Snapmaker U1 mode enabled");
        }
    }

    // ========================================================================
    // HELIX_MOCK_REMAP_READY — declared remap route, not usable yet
    // ========================================================================
    // The AD5X-IFS-before-`_IFS_VARS` shape: RemapStrategy::Native declared,
    // remap_ready() false, so every "can this printer remap" gate answers no.
    // It is the state all three readiness-gated UI surfaces act on (the
    // pre-flight Remap button, the detail-view chip tap, the AMS edit overlay's
    // tool dropdown), and without this knob it is unreachable in a --test run,
    // which is how a backend could declare a route it cannot use and no mock run
    // would show it.
    if (const char* ready_env = std::getenv("HELIX_MOCK_REMAP_READY")) {
        if (std::string(ready_env) == "0") {
            mock->set_remap_ready(false);
            spdlog::info("[AMS Backend] Mock remap route declared but NOT ready "
                         "(AD5X-before-_IFS_VARS shape)");
        }
    }

    // ========================================================================
    // HELIX_MOCK_REMAP — seed per-tool→slot mapping (test-only)
    // CSV of "tool:slot" pairs, e.g. "0:3,2:1". Sets each named slot's
    // firmware tool mapping so FilamentMapper::compute_defaults() resolves the
    // tool to that slot — lets the two-tone swatch show a non-identity remap.
    // ========================================================================
    if (const char* remap_env = std::getenv("HELIX_MOCK_REMAP")) {
        mock->apply_remap_overrides(remap_env);
        spdlog::info("[AMS Backend] Mock remap overrides applied: '{}'", remap_env);
    }

    // ========================================================================
    // HELIX_MOCK_AMS_STATE — visual scenario
    // ========================================================================
    const char* mock_state_env = std::getenv("HELIX_MOCK_AMS_STATE");
    std::string state_scenario;

    if (mock_state_env) {
        state_scenario = helix::text_io::to_lower(mock_state_env);
    }

    if (!state_scenario.empty() && state_scenario != "idle") {
        // All non-idle scenarios are applied after start() for consistency.
        // loading/bypass: require running_=true (use interruptible sleep + thread)
        // error: applied directly in start() (no thread needed, but deferred for uniformity)
        mock->set_initial_state_scenario(state_scenario);
        spdlog::info("[AMS Backend] Mock state scenario: {}", state_scenario);
    }

    // ========================================================================
    // Orthogonal features (kept separate)
    // ========================================================================

    // Enable mock dryer by default (disable with HELIX_MOCK_DRYER=0)
    const char* dryer_env = std::getenv("HELIX_MOCK_DRYER");
    bool dryer_enabled =
        !dryer_env || (std::string(dryer_env) != "0" && std::string(dryer_env) != "false");
    if (dryer_enabled) {
        mock->set_dryer_enabled(true);
        spdlog::info("[AMS Backend] Mock dryer enabled");

        // HELIX_MOCK_DRYER_HUMIDITY_TARGET=1: the dryer also takes a humidity target.
        if (const char* hum = std::getenv("HELIX_MOCK_DRYER_HUMIDITY_TARGET");
            hum && std::string(hum) != "0" && std::string(hum) != "false") {
            mock->set_dryer_humidity_target(true);
        }
        // HELIX_MOCK_DRYER_DEFAULT_HUMIDITY=<pct>: the target a start with none applies.
        if (const char* def = std::getenv("HELIX_MOCK_DRYER_DEFAULT_HUMIDITY")) {
            if (const auto pct = helix::text_io::parse_leading<float>(def); pct && *pct > 0.0f) {
                mock->set_dryer_default_humidity(*pct);
            }
        }

        // Optionally run an active drying session so the countdown ticks live
        // (HELIX_MOCK_DRYING). Uses the real countdown thread, so it respects
        // HELIX_MOCK_DRYER_SPEED. A 6h / 55 C session already ~1/3 through (4:00
        // left) so the countdown and progress bar read consistently with a typical
        // 6h preset.
        if (std::getenv("HELIX_MOCK_DRYING")) {
            mock->set_dryer_initial_elapsed_min(120);
            mock->start_drying(55.0f, 360, 50, 0);
            spdlog::info("[AMS Backend] Mock drying session started (HELIX_MOCK_DRYING)");
        }
    }

    // Environment sensor mode (auto-detects from dryer state if not specified)
    const char* env_mode_env = std::getenv("HELIX_MOCK_AMS_ENV");
    if (env_mode_env) {
        std::string env_mode = helix::text_io::to_lower(env_mode_env);
        mock->set_environment_mode(env_mode);
        spdlog::info("[AMS Backend] Mock environment mode: {}", env_mode);
    }

    // Simulate mid-print tool change progress (3rd of 5 swaps) for visual testing
    mock->set_toolchange_progress(2, 5);

    return mock;
}

// Check if mock mode is requested and not explicitly disabled via HELIX_MOCK_AMS=none
static std::unique_ptr<AmsBackend> try_create_mock(IMoonrakerClient* mock_client = nullptr) {
    const auto* config = get_runtime_config();
    if (!config->should_mock_ams()) {
        return nullptr;
    }

    const std::string mode = helix::mock::effective_mock_ams(std::getenv("HELIX_MOCK_AMS"),
                                                             std::getenv("HELIX_MOCK_PRINTER"));
    if (mode == "none") {
        spdlog::info("[AMS Backend] Mock AMS disabled via HELIX_MOCK_AMS=none");
        return nullptr;
    }
    // The MedusaHC modes are mock HARDWARE, not a mock backend: MoonrakerClientMock
    // seeds the discovery objects and status a real hotend changer publishes, and
    // the point is to exercise the production AmsBackendToolChanger +
    // toolchanger_addon path against them. Declining here is what lets real
    // discovery run, the same escape hatch HELIX_MOCK_AMS=none uses.
    if (helix::mock::medusa_variant(mode) != helix::mock::MedusaVariant::NONE) {
        spdlog::info("[AMS Backend] HELIX_MOCK_AMS={} selects mock hardware, not a mock "
                     "backend - deferring to real discovery",
                     mode);
        return nullptr;
    }
    // multiACE on a U1 and INDX: mock hardware the same way. MoonrakerClientMock
    // seeds their objects and frames, and the production AmsBackendMultiAce /
    // AmsBackendIndx run against them (multiACE pairs with
    // HELIX_MOCK_PRINTER=snapmaker_u1).
    if (mode == "multiace" || mode == "indx") {
        spdlog::info("[AMS Backend] HELIX_MOCK_AMS={} selects mock hardware, not a mock "
                     "backend - deferring to real discovery",
                     mode);
        return nullptr;
    }
    // Personas that model firmware HelixScreen talks to through a production
    // backend are mock hardware too: decline, and real discovery builds that
    // backend against the mock's objects. Decided from the header-only persona table: the
    // firmware build's link check reads this object and must find no MoonrakerClientMock symbol.
    const char* printer_env = std::getenv("HELIX_MOCK_PRINTER");
    if (mode.empty() && printer_env && helix::mock::is_hardware_persona(printer_env)) {
        spdlog::info("[AMS Backend] Mock printer persona is mock hardware - deferring to real "
                     "discovery");
        return nullptr;
    }

    spdlog::debug("[AMS Backend] Creating mock backend with {} gates (mock mode enabled)",
                  config->mock_ams_gate_count);
    return create_mock_with_features(config->mock_ams_gate_count, mock_client);
}
#endif

bool AmsBackend::sensor_belongs_to_backend(AmsType type, const std::string& bare_name,
                                           const helix::PrinterDiscovery& discovery) {
    // Route to the backend that owns its named (keyword-free) filament sensors.
    // Each backend declares its own patterns in its translation unit (#1054), so
    // adding a backend no longer means editing PrinterHardware. Backends with no
    // named-sensor case (ACE, Tool Changer, Snapmaker, QIDI Box, NONE) fall
    // through to false — their sensors are caught only by the keyword substring
    // path in PrinterHardware, exactly as before.
    switch (type) {
    case AmsType::HAPPY_HARE:
        return AmsBackendHappyHare::owns_filament_sensor(bare_name, discovery);
    case AmsType::AFC:
        return AmsBackendAfc::owns_filament_sensor(bare_name, discovery);
    case AmsType::AD5X_IFS:
#if HELIX_HAS_IFS
        return AmsBackendAd5xIfs::owns_filament_sensor(bare_name, discovery);
#else
        return false;
#endif
    case AmsType::CFS:
#if HELIX_HAS_CFS
        return printer::AmsBackendCfs::owns_filament_sensor(bare_name, discovery);
#else
        return false;
#endif
    case AmsType::ACE:
    case AmsType::TOOL_CHANGER:
    case AmsType::INDX:
    case AmsType::SNAPMAKER:
    case AmsType::QIDI_BOX:
    case AmsType::OPENAMS:
    case AmsType::NONE:
    default:
        return false;
    }
}

bool AmsBackend::sensor_name_names_filament_system(std::string_view lower_name) {
    const auto has_any = [lower_name](const auto& keywords) {
        for (const char* keyword : keywords) {
            if (lower_name.find(keyword) != std::string_view::npos) {
                return true;
            }
        }
        return false;
    };
    return has_any(AmsBackendAfc::kSensorNameKeywords) ||
           has_any(AmsBackendHappyHare::kSensorNameKeywords);
}

nlohmann::json AmsBackend::required_status_objects(const helix::PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    const auto merge = [&objects](const nlohmann::json& from) {
        for (auto it = from.begin(); it != from.end(); ++it) {
            objects[it.key()] = it.value();
        }
    };

    merge(AmsBackendAfc::required_status_objects(hw));
    merge(AmsBackendHappyHare::required_status_objects(hw));
    merge(AmsBackendOpenAms::required_status_objects(hw));
    merge(AmsBackendIndx::required_status_objects(hw));
#if HELIX_HAS_IFS
    if (hw.mmu_type() == AmsType::AD5X_IFS) {
        for (const auto& name : AmsBackendAd5xIfs::required_status_objects(hw)) {
            objects[name] = nullptr;
        }
    }
#endif
#if HELIX_HAS_CFS
    merge(printer::AmsBackendCfs::required_status_objects(hw));
#endif
#if HELIX_HAS_ACE
    merge(AmsBackendAce::required_status_objects(hw));
#endif
#if HELIX_HAS_QIDI
    merge(AmsBackendQidi::required_status_objects(hw));
#endif
#if HELIX_HAS_SNAPMAKER
    merge(AmsBackendSnapmaker::required_status_objects(hw));
#endif
    return objects;
}

void AmsBackend::init_persistent_state(const std::string& config_dir) {
    AfcMessageDedup::instance().init(config_dir);
}

void AmsBackend::shutdown_persistent_state() {
    AfcMessageDedup::instance().shutdown();
}

std::unique_ptr<AmsBackend> AmsBackend::create(AmsType detected_type, IMoonrakerAPI* api,
                                               IMoonrakerClient* client,
                                               const helix::PrinterDiscovery* hw) {
    (void)hw; // only variant-bearing types read it, and those can be compiled out
#ifdef HELIX_ENABLE_MOCKS
    if (auto mock = try_create_mock(client)) {
        return mock;
    }
#endif

    switch (detected_type) {
    case AmsType::HAPPY_HARE:
        if (!api || !client) {
            spdlog::error("[AMS Backend] Happy Hare requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating Happy Hare backend");
        return std::make_unique<AmsBackendHappyHare>(api, client);

    case AmsType::AFC:
        if (!api || !client) {
            spdlog::error("[AMS Backend] AFC requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating AFC backend");
        return std::make_unique<AmsBackendAfc>(api, client);

    case AmsType::ACE:
#if HELIX_HAS_ACE
        if (!api || !client) {
            spdlog::error("[AMS Backend] ACE requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        if (!http_poll_ams_backends_supported()) {
            spdlog::info("[AMS Backend] AMS backend 'ACE' unsupported on this screen");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating ACE backend");
        return std::make_unique<AmsBackendAce>(api, client);
#else
        spdlog::info("[AMS Backend] ACE support not compiled in");
        return nullptr;
#endif

    case AmsType::TOOL_CHANGER:
        if (!api || !client) {
            spdlog::error("[AMS Backend] Tool changer requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating Tool Changer backend");
        // Note: Caller must use set_discovered_tools() after creation to set tool names
        return std::make_unique<AmsBackendToolChanger>(api, client);

    case AmsType::INDX:
        if (!api || !client) {
            spdlog::error("[AMS Backend] INDX requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating INDX backend");
        // Sized and wired by set_discovery() before start()
        return std::make_unique<AmsBackendIndx>(api, client);

    case AmsType::AD5X_IFS:
#if HELIX_HAS_IFS
        if (!api || !client) {
            spdlog::error("[AMS Backend] AD5X IFS requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        if (!http_poll_ams_backends_supported()) {
            spdlog::info("[AMS Backend] AMS backend 'AD5X IFS' unsupported on this screen");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating AD5X IFS backend");
        return std::make_unique<AmsBackendAd5xIfs>(api, client);
#else
        spdlog::info("[AMS Backend] IFS support not compiled in");
        return nullptr;
#endif

    case AmsType::CFS:
#if HELIX_HAS_CFS
        if (!api || !client) {
            spdlog::error("[AMS Backend] CFS requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating CFS backend");
        return std::make_unique<printer::AmsBackendCfs>(api, client);
#else
        spdlog::info("[AMS Backend] CFS support not compiled in");
        return nullptr;
#endif

    case AmsType::SNAPMAKER:
#if HELIX_HAS_SNAPMAKER
        if (!api || !client) {
            spdlog::error("[AMS Backend] Snapmaker requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        if (hw && multiace::present(*hw)) {
            spdlog::debug("[AMS Backend] Creating Snapmaker SnapSwap backend with multiACE");
            return std::make_unique<AmsBackendMultiAce>(api, client);
        }
        spdlog::debug("[AMS Backend] Creating Snapmaker SnapSwap backend");
        return std::make_unique<AmsBackendSnapmaker>(api, client);
#else
        spdlog::info("[AMS Backend] Snapmaker support not compiled in");
        return nullptr;
#endif

    case AmsType::QIDI_BOX:
#if HELIX_HAS_QIDI
        if (!api || !client) {
            spdlog::error("[AMS Backend] QIDI Box requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating QIDI Box backend (stub)");
        return std::make_unique<AmsBackendQidi>(api, client);
#else
        spdlog::info("[AMS Backend] QIDI Box support not compiled in");
        return nullptr;
#endif

    case AmsType::OPENAMS:
        if (!api || !client) {
            spdlog::error("[AMS Backend] OpenAMS requires IMoonrakerAPI and MoonrakerClient");
            return nullptr;
        }
        spdlog::debug("[AMS Backend] Creating OpenAMS backend");
        return std::make_unique<AmsBackendOpenAms>(api, client);

    case AmsType::NONE:
    default:
        spdlog::debug("[AMS Backend] No AMS detected");
        return nullptr;
    }
}

// ============================================================================
// Routing provenance
// ============================================================================

AmsError AmsBackend::set_tool_mapping(int tool_number, int slot_index) {
    AmsError result = set_tool_mapping_impl(tool_number, slot_index);
    if (!result.success()) {
        return result;
    }
    std::lock_guard<std::mutex> lock(authored_mappings_mutex_);
    authored_mappings_[tool_number] = slot_index;
    return result;
}

bool AmsBackend::firmware_reported_tool_mapping() const {
    return reports_firmware_tool_mapping() && firmware_tool_mapping_generation() > 0;
}

helix::FirmwareRouting AmsBackend::firmware_default_routing() const {
    if (firmware_picks_lanes_at_print()) {
        return helix::FirmwareRouting::picked_at_print();
    }
    // Only a table the firmware keeps, and has reported at least once, is what
    // it routes by. A table no frame has stated yet holds nothing but our own
    // optimistic writes, and a per-print map is not a standing table at all.
    if (!firmware_reported_tool_mapping() || get_remap_strategy() != RemapStrategy::Native) {
        return helix::FirmwareRouting::identity();
    }
    // A tool no lane is mapped to has nowhere to run.
    return helix::FirmwareRouting::from_table(get_tool_mapping());
}

helix::printer::ToolMappingOrigin AmsBackend::tool_mapping_origin() const {
    // A printer that publishes its own live table has already said what will
    // print. Nothing about the shape of that answer makes it less true, so it
    // needs no second opinion from us.
    if (firmware_reported_tool_mapping()) {
        return helix::printer::ToolMappingOrigin::Deliberate;
    }

    // Otherwise the routing is vouched for only where it still reflects a lane
    // somebody aimed a tool at here. A table that has moved on since is back to
    // speaking for itself.
    const std::vector<int> routing = get_tool_mapping();
    std::lock_guard<std::mutex> lock(authored_mappings_mutex_);
    for (const auto& [tool, slot] : authored_mappings_) {
        if (tool >= 0 && static_cast<size_t>(tool) < routing.size() &&
            routing[static_cast<size_t>(tool)] == slot) {
            return helix::printer::ToolMappingOrigin::Deliberate;
        }
    }
    return helix::printer::ToolMappingOrigin::Unvouched;
}

const char* filament_op_eligibility_reason(AmsBackend::FilamentOpEligibility e) {
    switch (e) {
    case AmsBackend::FilamentOpEligibility::Eligible:
        return "";
    case AmsBackend::FilamentOpEligibility::Empty:
        return "empty";
    case AmsBackend::FilamentOpEligibility::AlreadyLoaded:
        return "already loaded";
    case AmsBackend::FilamentOpEligibility::NotLoaded:
        return "not loaded";
    case AmsBackend::FilamentOpEligibility::FeederUnavailable:
        return "feeder not in automatic mode";
    case AmsBackend::FilamentOpEligibility::SensorDisabled:
        return "filament sensor disabled";
    case AmsBackend::FilamentOpEligibility::Busy:
        return "busy";
    case AmsBackend::FilamentOpEligibility::Error:
        return "feeder error";
    case AmsBackend::FilamentOpEligibility::NotSupported:
        return "not supported";
    }
    return "";
}

} // namespace helix
