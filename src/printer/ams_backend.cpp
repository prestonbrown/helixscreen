// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend.h"

#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_indx.h"
#include "ams_backend_lane_status.h"
#include "ams_backend_openams.h"
#include "ams_dryer.h"
#include "ams_lane_nouns.h"
#include "ams_shared_spool_lanes.h"
#include "ams_state.h"
#include "ams_step_model.h"
#include "display_numbering.h"
#include "settings_manager.h"
#include "system/afc_message_dedup.h"
#ifdef HELIX_ENABLE_MOCKS
#include "ams_backend_mock.h"
#include "app_globals.h"
#include "mock_persona.h"
#include "moonraker_client_mock.h"
#endif
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_row.h"
#include "ams_backend_toolchanger.h"
#include "core/text_io.h"
#include "filament_database.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "filament_variants.h"
#include "i_moonraker_api.h"
#include "lane_apply.h"
#include "lane_translation.h"
#include "lvgl.h"
#include "printer_discovery.h"
#include "runtime_config.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <string_view>
#include <tuple>

namespace helix {
namespace {

/// What a row takes from a backend's class. Empty for a backend this build
/// leaves out, which is all that a HELIX_HAS_* gate decides in this file.
struct BackendClassOps {
    AmsBackendRow::Construct construct = nullptr;
    AmsBackendRow::OwnsFilamentSensor owns_filament_sensor = nullptr;
    AmsBackendRow::RequiredStatusObjects required_status_objects = nullptr;
    const char* private_lane_record_namespace = nullptr;
};

template <class Backend>
std::unique_ptr<AmsBackend> construct_backend(IMoonrakerAPI* api, IMoonrakerClient* client,
                                              const PrinterDiscovery* /*hw*/) {
    return std::make_unique<Backend>(api, client);
}

} // namespace
} // namespace helix

#if HELIX_HAS_IFS
namespace helix {
namespace {
nlohmann::json ifs_required_status_objects(const PrinterDiscovery& hw) {
    nlohmann::json objects = nlohmann::json::object();
    if (hw.mmu_type() == AmsType::AD5X_IFS) {
        for (const auto& name : AmsBackendAd5xIfs::required_status_objects(hw)) {
            objects[name] = nullptr;
        }
    }
    return objects;
}
constexpr BackendClassOps kIfsOps{
    construct_backend<AmsBackendAd5xIfs>, AmsBackendAd5xIfs::owns_filament_sensor,
    ifs_required_status_objects, AmsBackendAd5xIfs::kOverrideNamespace};
} // namespace
} // namespace helix
#else
namespace helix {
namespace {
constexpr BackendClassOps kIfsOps{};
} // namespace
} // namespace helix
#endif

#if HELIX_HAS_CFS
#include "ams_backend_cfs.h"
namespace helix {
namespace {
constexpr BackendClassOps kCfsOps{construct_backend<printer::AmsBackendCfs>,
                                  printer::AmsBackendCfs::owns_filament_sensor,
                                  printer::AmsBackendCfs::required_status_objects};
} // namespace
} // namespace helix
#else
namespace helix {
namespace {
constexpr BackendClassOps kCfsOps{};
} // namespace
} // namespace helix
#endif

#if HELIX_HAS_ACE
#include "ams_backend_ace.h"
namespace helix {
namespace {
constexpr BackendClassOps kAceOps{construct_backend<AmsBackendAce>, nullptr,
                                  AmsBackendAce::required_status_objects,
                                  AmsBackendAce::kOverrideNamespace};
} // namespace
} // namespace helix
#else
namespace helix {
namespace {
constexpr BackendClassOps kAceOps{};
} // namespace
} // namespace helix
#endif

#if HELIX_HAS_QIDI
#include "ams_backend_qidi.h"
namespace helix {
namespace {
constexpr BackendClassOps kQidiOps{construct_backend<AmsBackendQidi>, nullptr,
                                   AmsBackendQidi::required_status_objects};
} // namespace
} // namespace helix
#else
namespace helix {
namespace {
constexpr BackendClassOps kQidiOps{};
} // namespace
} // namespace helix
#endif

#if HELIX_HAS_SNAPMAKER
#include "ams_backend_multiace.h"
#include "ams_backend_snapmaker.h"
namespace helix {
namespace {
std::unique_ptr<AmsBackend> construct_snapmaker(IMoonrakerAPI* api, IMoonrakerClient* client,
                                                const PrinterDiscovery* hw) {
    if (hw && multiace::present(*hw)) {
        spdlog::debug("[AMS Backend] Snapmaker SnapSwap has multiACE");
        return std::make_unique<AmsBackendMultiAce>(api, client);
    }
    return std::make_unique<AmsBackendSnapmaker>(api, client);
}
constexpr BackendClassOps kSnapmakerOps{construct_snapmaker, nullptr,
                                        AmsBackendSnapmaker::required_status_objects};
} // namespace
} // namespace helix
#else
namespace helix {
namespace {
constexpr BackendClassOps kSnapmakerOps{};
} // namespace
} // namespace helix
#endif

namespace helix {

namespace {
// ACE (500ms REST poll) and AD5X IFS (5s whole-file HTTP poll) are the only
// AMS backends that need a raw HTTP transport instead of the WebSocket
// JSON-RPC channel every other backend rides. On ESP32 that transport is
// EspHttpLane: a single dedicated worker thread with a bounded, capped fetch
// model, and an evaluation arm pending a real-hardware budget/latency
// measurement, so it is gated by CONFIG_HELIX_AMS_HTTP_POLL_BACKENDS (default
// n). Flipping the flag is the only delta between "unsupported on this
// screen" and a real backend. Desktop always supports both (unconditional
// real HTTP stack).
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

// Endless Spool - shared validation, reset loop and eligibility rule

namespace {

/// The one self-backup rejection, so every backend phrases the condition the same
/// way.
AmsError endless_spool_self_backup_error(int slot_index) {
    return AmsError(AmsResult::INVALID_SLOT,
                    "Slot " + std::to_string(slot_index) +
                        " cannot be its own endless spool backup",
                    "A slot cannot back itself up", "Select a different backup slot", slot_index);
}

/// The one refusal of an edit the firmware would drop while the feature is off.
AmsError endless_spool_off_error() {
    return AmsError(AmsResult::WRONG_STATE,
                    "The firmware ignores endless spool edits while the feature is off",
                    lv_tr("Endless Spool is turned off"),
                    lv_tr("Turn Endless Spool on, then edit the backups"));
}

/// Whether @p caps refuses an edit right now because the feature is off.
bool endless_spool_edit_needs_enabling(const helix::printer::EndlessSpoolCapabilities& caps) {
    return caps.edits_need_enabled && caps.enabled != helix::printer::EndlessSpoolEnabled::On;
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
    if (endless_spool_edit_needs_enabling(caps)) {
        return endless_spool_off_error();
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

#if HELIX_HAS_TOOL_MAP_EDITOR
// Whole-map editing

bool AmsBackend::tool_map_tools_editable() const {
    if (!owns_tool_mapping_table()) {
        return false;
    }
    const std::vector<int> mapping = get_tool_mapping();
    if (mapping.empty()) {
        return false;
    }
    return can_set_tool_mapping(0, std::max(0, mapping[0])).success();
}

helix::printer::ToolMapState AmsBackend::tool_map_state() const {
    helix::printer::ToolMapState state;
    state.tool_to_slot = get_tool_mapping();
    const auto caps = get_endless_spool_capabilities();
    if (caps.editable()) {
        state.endless_spool = helix::printer::endless_spool_draft_vector(
            get_endless_spool_config(), caps.editability, endless_spool_slot_count());
    }
    return state;
}

AmsError AmsBackend::apply_tool_map(const helix::printer::ToolMapState& target) {
    const helix::printer::ToolMapState live = tool_map_state();
    const bool tools_change = target.tool_to_slot != live.tool_to_slot;
    const bool endless_change = target.endless_spool != live.endless_spool;

    if (tools_change) {
        if (target.tool_to_slot.size() != live.tool_to_slot.size()) {
            return AmsError(AmsResult::WRONG_STATE, "Tool count changed under the edit",
                            lv_tr("The printer's tools changed. Reopen the Tool Map."), "");
        }
        for (size_t tool = 0; tool < target.tool_to_slot.size(); ++tool) {
            if (target.tool_to_slot[tool] == live.tool_to_slot[tool]) {
                continue;
            }
            AmsError err = can_set_tool_mapping(static_cast<int>(tool), target.tool_to_slot[tool]);
            if (!err.success()) {
                return err;
            }
        }
    }
    if (endless_change) {
        const auto caps = get_endless_spool_capabilities();
        if (!caps.editable()) {
            return caps.available() ? endless_spool_read_only_error(caps.restriction)
                                    : AmsErrorHelper::not_supported("Endless spool");
        }
        if (endless_spool_edit_needs_enabling(caps)) {
            return endless_spool_off_error();
        }
        const int slot_count = endless_spool_slot_count();
        if (slot_count <= 0 || target.endless_spool.size() != static_cast<size_t>(slot_count)) {
            return endless_spool_read_only_error(helix::printer::EndlessSpoolRestriction::NotReady);
        }
        for (int slot = 0; slot < slot_count; ++slot) {
            const int value = target.endless_spool[static_cast<size_t>(slot)];
            if (caps.editability == helix::printer::EndlessSpoolEditability::Group) {
                if (value < 0) {
                    return AmsErrorHelper::invalid_slot(lane_noun(), slot, slot_count - 1);
                }
            } else if (value == slot) {
                return endless_spool_self_backup_error(slot);
            } else if (value < -1 || value >= slot_count) {
                return AmsErrorHelper::invalid_slot(lane_noun(), value, slot_count - 1);
            }
        }
    }

    if (tools_change) {
        spdlog::info("[AMS Backend] Applying tool map edit");
        AmsError result = apply_tool_mapping_batch(target.tool_to_slot);
        if (!result.success()) {
            return result;
        }
        std::lock_guard<std::mutex> lock(authored_mappings_mutex_);
        for (size_t tool = 0; tool < target.tool_to_slot.size(); ++tool) {
            if (target.tool_to_slot[tool] != live.tool_to_slot[tool]) {
                authored_mappings_[static_cast<int>(tool)] = target.tool_to_slot[tool];
            }
        }
    }
    if (endless_change) {
        spdlog::info("[AMS Backend] Applying endless spool edit");
        return apply_endless_spool_batch(target.endless_spool);
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackend::apply_tool_mapping_batch(const std::vector<int>& target) {
    const std::vector<int> live = get_tool_mapping();
    for (size_t tool = 0; tool < target.size() && tool < live.size(); ++tool) {
        if (target[tool] == live[tool]) {
            continue;
        }
        AmsError result = set_tool_mapping_impl(static_cast<int>(tool), target[tool]);
        if (!result.success()) {
            return result;
        }
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackend::apply_endless_spool_batch(const std::vector<int>& target) {
    const auto caps = get_endless_spool_capabilities();
    if (caps.editability != helix::printer::EndlessSpoolEditability::PerSlot) {
        return AmsErrorHelper::not_supported("Endless spool group edit");
    }
    const std::vector<int> live = tool_map_state().endless_spool;
    for (size_t slot = 0; slot < target.size() && slot < live.size(); ++slot) {
        if (target[slot] == live[slot]) {
            continue;
        }
        AmsError result = apply_endless_spool_backup(static_cast<int>(slot), target[slot]);
        if (!result.success()) {
            return result;
        }
    }
    return AmsErrorHelper::success();
}
#endif // HELIX_HAS_TOOL_MAP_EDITOR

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

OperationStepModel operation_step_model(const AmsBackend& backend, StepOperationType op) {
    if (const IStepOperation* const steps = backend.as<IStepOperation>()) {
        return steps->get_operation_step_model(op);
    }
    // The coarse bar follows the action, so an operation the action does not
    // show (AFC's lane eject) has nothing for it to step through.
    if (backend.get_system_info().hidden_operation) {
        OperationStepModel none;
        none.suppressed = true;
        return none;
    }
    OperationStepModel model;
    for (const auto& p : backend.toolchange_phase_template(op)) {
        model.steps.push_back({p.label, -1, p.optional, false, std::nullopt});
    }
    return model;
}

lv_subject_t* operation_step_index_subject(AmsBackend& backend, StepOperationType op) {
    if (IStepOperation* const steps = backend.as<IStepOperation>()) {
        return steps->get_operation_step_index_subject(op);
    }
    if (!backend.toolchange_phase_template(op).empty()) {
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
        const DryerInfo dryer = dryer_info(*this, unit_idx);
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
                          : helix::ui::unit_display_name(au, unit_idx);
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

DryerInfo dryer_info(const AmsBackend& backend, int unit) {
    const IDryer* const dryer = backend.as<IDryer>();
    return dryer ? dryer->get_dryer_info(unit) : DryerInfo{.supported = false};
}

helix::ui::LaneNoun lane_noun_for(const AmsBackend& backend, int global_slot) {
    const auto* const nouns = backend.as<ILaneNouns>();
    return nouns ? nouns->lane_noun_for(global_slot) : backend.lane_noun();
}

std::optional<int> upstream_slot(const AmsBackend& backend, int slot_index) {
    const auto* const shared = backend.as<ISharedSpoolLanes>();
    return shared ? shared->upstream_slot(slot_index) : std::nullopt;
}

int spool_display_number(const AmsBackend& backend, int slot_index) {
    const auto* const shared = backend.as<ISharedSpoolLanes>();
    return shared ? shared->spool_display_number(slot_index) : ui::lane_number(slot_index);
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

AmsError AmsBackend::unload_active_filament() {
    // Single source of truth for "unload active slot". Reads current_slot ONCE
    // from the same get_system_info() snapshot the caller would use, then
    // forwards. Backends' unload_filament overrides do not re-resolve -1 →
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

namespace {

/// @p edited, unlinked when it keeps a spool of the printer's registry and gives it another
/// brand, material or name. The registry's record says what that spool is, and a lane edit does
/// not rewrite it, so a lane described as something else no longer holds that spool.
SlotInfo unlink_redescribed_local_spool(const SlotInfo& original, const SlotInfo& edited) {
    SlotInfo out = edited;
    const LinkedSpool link = spool_link_of(edited);
    const auto moved = [](const std::string& before, const std::string& after) {
        return helix::text_io::to_lower(before) != helix::text_io::to_lower(after);
    };
    const bool renamed = edited.spool_name != original.spool_name;
    if (link.local_spool_id > 0 && link == spool_link_of(original) &&
        (renamed || moved(original.brand, edited.brand) ||
         moved(original.material, edited.material))) {
        out.unlink_as_different_filament(original);
        if (renamed) {
            out.spool_name = edited.spool_name;
        }
    }
    return out;
}

} // namespace

AmsError AmsBackend::commit_user_edit(int slot_index, const SlotInfo& original,
                                      const SlotInfo& requested) {
    const helix::ams::LaneId lane = lane_id(slot_index);
    const SlotInfo info = unlink_redescribed_local_spool(original, requested);
    const LinkedSpool new_link = spool_link_of(info);
    const bool binding_changed = spool_link_of(original) != new_link;

    // An edit that keeps a spool cannot move what the spool states about
    // itself. A catalog pick names the product of the spool that was bound, so
    // binding a different spool takes it off the slot; an unlink keeps it.
    SlotInfo applied = firmware_owns_lane_identity()
                           ? info
                           : helix::ams::keep_spool_owned_identity(
                                 original, info, helix::ams::lane_sources(lane).spoolman);
    if (binding_changed && new_link.any()) {
        applied.catalog_id.clear();
        applied.product_name.clear();
    }
    // The snapshot's tool is as old as the snapshot. An edit that moved no tool leaves the
    // lane on the one it serves now, whatever remapped it meanwhile.
    if (requested.mapped_tool == original.mapped_tool) {
        applied.mapped_tool = get_slot_info(slot_index).mapped_tool;
    }

    // The lane shows the edit from the moment it is written until its echo
    // lands. The edit states the new binding, so an earlier Pending it amends
    // names the new spool too.
    const std::uint64_t filed_before = helix::ams::pending_filings(lane);
    helix::ams::Observation edit =
        helix::ams::user_edit_observation(original, applied, !firmware_owns_lane_identity());
    narrow_edit_to_echoes(edit);
    helix::ams::file_pending(lane, edit);

    // Nor did an edit that left the weight alone state one: the snapshot's is what the spool
    // weighed when the editor opened, and a print meters it down meanwhile. Binding another
    // spool states that spool's weight, whatever the number.
    if (info.remaining_weight_g == original.remaining_weight_g &&
        !(binding_changed && new_link.any())) {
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
        const auto drop_previous = [lane, new_link]() {
            const auto spoolman = helix::ams::lane_sources(lane).spoolman;
            if (spoolman.has_value() && helix::ams::described_spool(*spoolman) != new_link) {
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
    return normalize_material_to(material, get_supported_materials());
}

std::string
AmsBackend::normalize_material_to(const std::string& material,
                                  const std::optional<std::vector<std::string>>& supported) const {
    if (!supported || supported->empty()) {
        return material;
    }
    // Fallback: first whitelist entry (typically the safest / most common).
    return match_material(material, *supported, get_material_aliases())
        .value_or(supported->front());
}

#ifdef HELIX_ENABLE_MOCKS

// `mock_client` (when non-null) is the client the caller wants the AMS mock
// bound to. The AMS mock subscribes to its active-gcode-tool notifications so
// the active-tool indicator follows the gcode (mock-side proxy for production's
// printer.mmu.tool / toolchanger.tool_number).
static std::unique_ptr<AmsBackendMock>
create_mock_with_features(int gate_count, IMoonrakerClient* mock_client = nullptr) {
    const std::string ams_type = helix::mock::effective_mock_ams(std::getenv("HELIX_MOCK_AMS"),
                                                                 std::getenv("HELIX_MOCK_PRINTER"));
    if (const int real = helix::mock::mock_real_lane_count(ams_type, gate_count);
        real != gate_count) {
        spdlog::info("[AMS Backend] Mock {} is built with {} lanes; ignoring {} gates", ams_type,
                     real, gate_count);
        gate_count = real;
    }
    // HELIX_MOCK_AMS_UNITS=<lanes>,<lanes>,...: Happy Hare with one MMU unit per entry,
    // which sets the lane count.
    std::vector<int> unit_layout;
    if (const char* units_env = std::getenv("HELIX_MOCK_AMS_UNITS")) {
        std::string_view rest(units_env);
        while (!rest.empty()) {
            const size_t comma = rest.find(',');
            const auto lanes =
                helix::text_io::parse_leading<int>(std::string(rest.substr(0, comma)));
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            if (lanes && *lanes > 0) {
                unit_layout.push_back(*lanes);
            }
        }
        if (!unit_layout.empty()) {
            gate_count = 0;
            for (const int lanes : unit_layout) {
                gate_count += lanes;
            }
        }
    }
    auto mock = std::make_unique<AmsBackendMock>(gate_count);
    if (unit_layout.size() > 1) {
        mock->set_unit_layout(unit_layout);
        spdlog::info("[AMS Backend] Mock Happy Hare with {} units", unit_layout.size());
    }

    // Find the moonraker mock to subscribe to. get_moonraker_client_mock() is
    // the registered client narrowed to the concrete mock type — non-null only
    // when the client really is a MoonrakerClientMock, which is what a
    // dynamic_cast would establish (the firmware builds -fno-rtti).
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

    // HELIX_MOCK_AMS — topology/type selection
    if (!ams_type.empty()) {
        // A Happy Hare unit reaches here only on a persona that publishes no `mmu`.
        if (const helix::mock::HappyHareMockUnit* unit =
                helix::mock::happy_hare_mock_unit(ams_type);
            unit && unit != &helix::mock::kHappyHareErcf) {
            mock->set_unit_model(std::string(unit->vendor), unit->selector_type == "VirtualSelector"
                                                                ? PathTopology::HUB
                                                                : PathTopology::LINEAR);
            spdlog::info("[AMS Backend] Mock Happy Hare {} unit", unit->vendor);
        }
    }

    // HELIX_MOCK_REMAP_READY — declared remap route, not usable yet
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

    // HELIX_MOCK_REMAP — seed per-tool→slot mapping (test-only)
    // CSV of "tool:slot" pairs, e.g. "0:3,2:1". Sets each named slot's
    // firmware tool mapping so FilamentMapper::compute_defaults() resolves the
    // tool to that slot — lets the two-tone swatch show a non-identity remap.
    if (const char* remap_env = std::getenv("HELIX_MOCK_REMAP")) {
        mock->apply_remap_overrides(remap_env);
        spdlog::info("[AMS Backend] Mock remap overrides applied: '{}'", remap_env);
    }

    // HELIX_MOCK_AMS_STATE — visual scenario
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

    // Orthogonal features (kept separate)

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

    // HELIX_MOCK_AMS_FILL=<pct>,<pct>,...: each lane's remaining weight as a share of its spool;
    // "empty" clears that lane to a bare bay, "ghost" takes its spool out and keeps its name,
    // "prepfault" faults it at its prep sensor.
    if (const char* fill_env = std::getenv("HELIX_MOCK_AMS_FILL")) {
        std::string_view rest(fill_env);
        for (int slot = 0; !rest.empty(); ++slot) {
            const size_t comma = rest.find(',');
            const std::string_view item = rest.substr(0, comma);
            rest = comma == std::string_view::npos ? std::string_view{} : rest.substr(comma + 1);
            if (item == "empty") {
                mock->force_slot_cleared(slot);
                continue;
            }
            // A lane whose spool was taken out but whose identity is kept: a ghost.
            if (item == "ghost") {
                mock->force_slot_status(slot, SlotStatus::EMPTY);
                continue;
            }
            if (item == "prepfault") {
                mock->set_slot_error(slot, SlotError{"Runout at the prep sensor", SlotError::ERROR,
                                                     LaneSensor::PREP});
                continue;
            }
            const auto pct = helix::text_io::parse_leading<float>(std::string(item));
            const float total = mock->get_slot_info(slot).total_weight_g;
            if (pct && total > 0.0f)
                mock->update_slot_weight(slot, total * *pct / 100.0f, total, false);
        }
        spdlog::info("[AMS Backend] Mock lane fill: {}", fill_env);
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
    // Mock HARDWARE, not a mock backend: MoonrakerClientMock seeds the objects and
    // frames that firmware publishes, and declining here lets real discovery build
    // the production backend against them, the same escape hatch
    // HELIX_MOCK_AMS=none uses.
    const char* printer_env = std::getenv("HELIX_MOCK_PRINTER");
    if (const char* backend = helix::mock::mock_hardware_backend(mode, printer_env)) {
        spdlog::info("[AMS Backend] HELIX_MOCK_AMS={} selects mock hardware ({}), not a mock "
                     "backend - deferring to real discovery",
                     mode, backend);
        return nullptr;
    }

    // Everything else stays on AmsBackendMock. The fictional screenshot topologies
    // (mixed, multi, torture, stealth, vivid, htlf_toolchanger) model no single
    // firmware: they combine units no one controller publishes, to fill and overflow
    // the panel's layouts, so there is no production backend for mock frames to drive.
    // The default Happy Hare lands here too when a scenario knob only this mock
    // serves (helix::mock::kMockBackendKnobs) is set.
    spdlog::debug("[AMS Backend] Creating mock backend with {} gates (mock mode enabled)",
                  config->mock_ams_gate_count);
    return create_mock_with_features(config->mock_ams_gate_count, mock_client);
}
#endif

// One row per backend

namespace {

constexpr BackendClassOps kHappyHareOps{
    construct_backend<AmsBackendHappyHare>, AmsBackendHappyHare::owns_filament_sensor,
    AmsBackendHappyHare::required_status_objects, AmsBackendHappyHare::kOverrideNamespace};
constexpr BackendClassOps kAfcOps{
    construct_backend<AmsBackendAfc>, AmsBackendAfc::owns_filament_sensor,
    AmsBackendAfc::required_status_objects, AmsBackendAfc::kOverrideNamespace};
constexpr BackendClassOps kOpenAmsOps{construct_backend<AmsBackendOpenAms>, nullptr,
                                      AmsBackendOpenAms::required_status_objects};
// Sized and wired by set_discovery() before start().
constexpr BackendClassOps kIndxOps{construct_backend<AmsBackendIndx>, nullptr,
                                   AmsBackendIndx::required_status_objects};
constexpr BackendClassOps kLaneStatusOps{construct_backend<AmsBackendLaneStatus>, nullptr,
                                         AmsBackendLaneStatus::required_status_objects};
// The caller names the tools through set_discovered_tools() after creation.
constexpr BackendClassOps kToolChangerOps{construct_backend<AmsBackendToolChanger>};

// Exact spellings: case matters.
constexpr std::string_view kAfcAliases[] = {"afc", "AFC"};
constexpr std::string_view kHappyHareAliases[] = {"mmu", "happy_hare", "Happy Hare"};
constexpr std::string_view kOpenAmsAliases[] = {"openams", "OpenAMS", "oams_manager"};
constexpr std::string_view kIndxAliases[] = {"indx", "INDX"};
constexpr std::string_view kIfsAliases[] = {"ad5x_ifs", "ad5x ifs", "ad5x", "ifs"};
// The bare "box" is Creality's K2 wording; a QIDI Box needs an explicit spelling.
constexpr std::string_view kCfsAliases[] = {"cfs", "CFS", "box"};
constexpr std::string_view kAceAliases[] = {"valgace", "ValgACE", "bunnyace", "BunnyACE",
                                            "duckace", "DuckACE", "ace",      "ACE Pro"};
constexpr std::string_view kQidiAliases[] = {"qidi_box", "QIDI Box", "qidibox"};
constexpr std::string_view kSnapmakerAliases[] = {"snapmaker", "Snapmaker", "snapswap", "SnapSwap"};
constexpr std::string_view kLaneStatusAliases[] = {"lane_status", "Lane Status"};
constexpr std::string_view kToolChangerAliases[] = {"toolchanger", "tool_changer", "Tool Changer"};

constexpr AmsBackendRow make_row(AmsType type, const BackendClassOps& ops, bool needs_http_poll,
                                 bool tool_changer, bool filament_system,
                                 AmsNameAliases name_aliases,
                                 const char* telemetry_feature = nullptr) {
    return {type,
            ops.construct,
            needs_http_poll,
            ops.owns_filament_sensor,
            ops.required_status_objects,
            tool_changer,
            filament_system,
            name_aliases,
            telemetry_feature,
            ops.private_lane_record_namespace};
}

// NONE comes first: it answers for a value with no row. AmsBackend::required_status_objects()
// merges in this order, and a later row wins a key two rows share.
//
//       type, class, needs_http_poll, tool_changer, filament_system, aliases, telemetry feature
constexpr AmsBackendRow kBackendRows[] = {
    make_row(AmsType::NONE, {}, false, false, false, {}),
    make_row(AmsType::AFC, kAfcOps, false, false, true, kAfcAliases, "mmu_afc"),
    make_row(AmsType::HAPPY_HARE, kHappyHareOps, false, false, true, kHappyHareAliases,
             "mmu_happy_hare"),
    make_row(AmsType::OPENAMS, kOpenAmsOps, false, false, true, kOpenAmsAliases),
    make_row(AmsType::INDX, kIndxOps, false, true, false, kIndxAliases),
    make_row(AmsType::AD5X_IFS, kIfsOps, true, false, true, kIfsAliases),
    make_row(AmsType::CFS, kCfsOps, false, false, true, kCfsAliases),
    make_row(AmsType::ACE, kAceOps, true, false, true, kAceAliases),
    make_row(AmsType::QIDI_BOX, kQidiOps, false, false, true, kQidiAliases),
    // A U1 is both: it swaps heads and feeds each from a lane.
    make_row(AmsType::SNAPMAKER, kSnapmakerOps, false, true, true, kSnapmakerAliases),
    make_row(AmsType::LANE_STATUS, kLaneStatusOps, false, false, true, kLaneStatusAliases),
    make_row(AmsType::TOOL_CHANGER, kToolChangerOps, false, true, false, kToolChangerAliases,
             "tool_changer"),
};

} // namespace

const AmsBackendRow& ams_backend_row(AmsType type) {
    for (const auto& row : kBackendRows) {
        if (row.type == type) {
            return row;
        }
    }
    return kBackendRows[0];
}

bool is_tool_changer(AmsType type) {
    return ams_backend_row(type).tool_changer;
}

bool is_filament_system(AmsType type) {
    return ams_backend_row(type).filament_system;
}

AmsType ams_type_from_string(std::string_view str) {
    for (const auto& row : kBackendRows) {
        for (const std::string_view alias : row.name_aliases) {
            if (str == alias) {
                return row.type;
            }
        }
    }
    return AmsType::NONE;
}

bool AmsBackend::sensor_belongs_to_backend(AmsType type, const std::string& bare_name,
                                           const helix::PrinterDiscovery& discovery) {
    // A backend's named (keyword-free) filament sensors, by the patterns it declares
    // in its own translation unit (#1054). Every other sensor is caught only by the
    // keyword substring path in PrinterHardware.
    const auto owns = ams_backend_row(type).owns_filament_sensor;
    return owns && owns(bare_name, discovery);
}

std::vector<std::string> AmsBackend::private_lane_record_namespaces() {
    std::vector<std::string> out;
    for (const auto& row : kBackendRows) {
        if (row.private_lane_record_namespace != nullptr) {
            out.emplace_back(row.private_lane_record_namespace);
        }
    }
    return out;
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
    for (const auto& row : kBackendRows) {
        if (!row.required_status_objects) {
            continue;
        }
        const nlohmann::json from = row.required_status_objects(hw);
        for (auto it = from.begin(); it != from.end(); ++it) {
            objects[it.key()] = it.value();
        }
    }
    // A tag reader that is not the producer publishes its own object, read by
    // whichever backend names the lanes it reports (SPEC.md §2.4).
    if (hw.mmu_type() != AmsType::NONE) {
        for (const auto& name : helix::lane_tags::reader_objects(hw.printer_objects())) {
            objects[name] = nullptr;
        }
    }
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
#ifdef HELIX_ENABLE_MOCKS
    if (auto mock = try_create_mock(client)) {
        return mock;
    }
#endif

    const AmsBackendRow& row = ams_backend_row(detected_type);
    const char* const name = ams_type_to_string(row.type);
    if (row.type == AmsType::NONE) {
        spdlog::debug("[AMS Backend] No AMS detected");
        return nullptr;
    }
    if (!row.construct) {
        spdlog::info("[AMS Backend] {} support not compiled in", name);
        return nullptr;
    }
    if (!api || !client) {
        spdlog::error("[AMS Backend] {} requires IMoonrakerAPI and MoonrakerClient", name);
        return nullptr;
    }
    if (row.needs_http_poll && !http_poll_ams_backends_supported()) {
        spdlog::info("[AMS Backend] AMS backend '{}' unsupported on this screen", name);
        return nullptr;
    }
    spdlog::debug("[AMS Backend] Creating {} backend", name);
    return row.construct(api, client, hw);
}

// Routing provenance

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
