// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_ad5x_ifs_internal.h"
#include "core/run_after.h"
#include "firmware_lane_writer.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_translation.h"
#include "print_start_params.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <cstdio>
#include <lvgl.h>

namespace helix {

using json = nlohmann::json;

bool AmsBackendAd5xIfs::sync_override_to_firmware_locked(int slot_index, uint32_t firmware_color,
                                                         const std::string& firmware_material) {
    drop_outgoing_temps_locked(slot_index, firmware_material);
    // The record repeats what the firmware holds, for OrcaSlicer and other readers of lane_data.
    // The lane itself shows the firmware's reading, whatever the record says.
    if (!mirror_firmware_identity_locked(slot_index, firmware_color, firmware_material)) {
        // No later reading repeats this change: the first record read copies it.
        if (!lane_records_ready()) {
            record_copy_owed_.insert(slot_index);
        }
        return false;
    }

    ++external_sync_count_;
    return true;
}

void AmsBackendAd5xIfs::on_lane_records_read_locked() {
    if (override_store_ && override_store_->holds_extras_only() && !private_store_empty_) {
        private_store_empty_ = overrides_.empty();
        carry_over_lane_extras_locked();
    }
    for (const int slot_index : std::exchange(record_copy_owed_, {})) {
        const auto color = last_firmware_color_.find(slot_index);
        const auto material = last_firmware_material_.find(slot_index);
        if (color == last_firmware_color_.end() || material == last_firmware_material_.end()) {
            continue;
        }
        if (sync_override_to_firmware_locked(slot_index, color->second, material->second)) {
            ifs_vars_push_owed_ = true;
        }
    }
}

namespace {
/// Klipper is not there to answer, as opposed to one that answered or timed out.
bool klippy_unavailable(const MoonrakerError& err) {
    return err.type == MoonrakerErrorType::NOT_READY ||
           err.type == MoonrakerErrorType::CONNECTION_LOST ||
           err.message.find("Klippy") != std::string::npos;
}
} // namespace

void AmsBackendAd5xIfs::query_lane_writer(int attempt) {
    if (!client_ || firmware_writes_lane_records_) {
        return;
    }
    lane_writer_waits_for_klippy_ = false;
    json objects = json_util::null_object(lane_writer_objects_);
    auto token = lifetime_.token();
    const uint64_t session = lane_writer_session_;
    client_->send_jsonrpc(
        "printer.objects.query", json_util::objects_params(std::move(objects)),
        [this, token, session](const json& response) {
            json status = json::object();
            if (const json* found = json_util::find_path(response, "result", "status")) {
                status = *found;
            }
            token.defer("Ad5xIfsBackend::lane_writer_answer", [this, status, session]() {
                if (session != lane_writer_session_) {
                    return;
                }
                apply_lane_writer_status(status);
                // A reply that does not say leaves HelixScreen the writer.
                if (!firmware_writes_lane_records_) {
                    open_ifs_lane_records(false);
                }
            });
        },
        [this, token, attempt, session](const MoonrakerError& err) {
            token.defer("Ad5xIfsBackend::lane_writer_unanswered", [this, attempt, err, session]() {
                if (session != lane_writer_session_ || firmware_writes_lane_records_) {
                    return;
                }
                // Asked again once Klipper is ready.
                if (klippy_unavailable(err)) {
                    spdlog::info("{} lane_data writer query: Klipper not ready ({}); asking "
                                 "once it is",
                                 backend_log_tag(), err.message);
                    lane_writer_waits_for_klippy_ = true;
                    return;
                }
                if (attempt > static_cast<int>(kLaneWriterRetryDelaysMs.size())) {
                    spdlog::warn("{} lane_data writer never answered ({}); HelixScreen writes "
                                 "lane_data",
                                 backend_log_tag(), err.message);
                    open_ifs_lane_records(false);
                    return;
                }
                const uint32_t delay = kLaneWriterRetryDelaysMs[static_cast<size_t>(attempt - 1)];
                spdlog::info("{} lane_data writer query failed ({}); asking again in {} ms",
                             backend_log_tag(), err.message, delay);
                schedule_lane_writer_query(attempt + 1, delay);
            });
        },
        kLaneWriterQueryTimeoutMs, /*silent=*/true);
}

void AmsBackendAd5xIfs::schedule_lane_writer_query(int attempt, uint32_t delay_ms) {
    auto token = lifetime_.token();
    const uint64_t session = lane_writer_session_;
    auto ask = [this, token, attempt, session]() {
        token.defer("Ad5xIfsBackend::lane_writer_retry", [this, attempt, session]() {
            if (session == lane_writer_session_) {
                query_lane_writer(attempt);
            }
        });
    };
    if (lv_is_initialized()) {
        helix::run_after_ms(delay_ms, std::move(ask));
    } else {
        ask();
    }
}

void AmsBackendAd5xIfs::register_lane_writer_ready_listener() {
    if (!client_) {
        return;
    }
    auto token = lifetime_.token();
    client_->register_method_callback(
        "notify_klippy_ready", kLaneWriterReadyHandler, [this, token](const json& /*msg*/) {
            token.defer("Ad5xIfsBackend::lane_writer_klippy_ready", [this]() {
                if (lane_writer_waits_for_klippy_ && !firmware_writes_lane_records_) {
                    query_lane_writer(1);
                }
            });
        });
}

void AmsBackendAd5xIfs::apply_lane_writer_status(const json& status) {
    const std::optional<bool> writes = helix::lane_writer::firmware_writes_lane_records(status);
    if (!writes || writes == firmware_writes_lane_records_ || !api_) {
        return;
    }
    // A lower version later in the session does not hand lane_data back: we would overwrite the
    // firmware's records.
    if (firmware_writes_lane_records_ == true) {
        spdlog::warn("{} the firmware no longer reports writing lane_data; keeping it the "
                     "writer until reconnect",
                     backend_log_tag());
        return;
    }
    open_ifs_lane_records(*writes);
}

void AmsBackendAd5xIfs::open_ifs_lane_records(bool firmware_writes) {
    firmware_writes_lane_records_ = firmware_writes;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        own_lane_extras_.reset();
        private_store_empty_.reset();
        lane_extras_carried_ = false;
        for (int slot = 0; slot < port_count(); ++slot) {
            update_slot_from_state(slot);
        }
    }
    spdlog::info("{} lane records: {}", backend_log_tag(),
                 firmware_writes ? "the firmware writes lane_data; ours are kept privately"
                                 : "HelixScreen writes lane_data");
    if (firmware_writes) {
        open_lane_record_store("ifs", kOverrideNamespace);
    } else {
        open_lane_record_store("ifs");
    }
}

helix::ams::ExtrasFields AmsBackendAd5xIfs::private_extras_fields() {
    helix::ams::ExtrasFields fields;
    fields.remaining_weight = true;
    fields.total_weight = true;
    return fields;
}

void AmsBackendAd5xIfs::configure_lane_record_store_locked(
    helix::ams::FilamentSlotOverrideStore& store) {
    // Vendor and name stay here too, for text the firmware's command cannot carry. It has no field
    // for weights.
    store.set_extras_fields(private_extras_fields());
}

void AmsBackendAd5xIfs::refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) {
    if (!api_ || !store.holds_extras_only()) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (own_lane_extras_) {
            return;
        }
    }
    auto token = lifetime_.token();
    api_->database_get_namespace(
        helix::ams::kLaneDataNamespace,
        [this, token](const json& doc) {
            token.defer("Ad5xIfsBackend::adopt_own_lane_extras",
                        [this, doc]() { adopt_own_lane_extras(doc); });
        },
        [this, token](const MoonrakerError& err) {
            // An empty namespace, not an unreachable one.
            if (err.is_not_found()) {
                token.defer("Ad5xIfsBackend::no_own_lane_extras",
                            [this]() { adopt_own_lane_extras(json::object()); });
            }
        });
}

void AmsBackendAd5xIfs::adopt_own_lane_extras(const json& namespace_doc) {
    if (firmware_writes_lane_records_ != true) {
        return;
    }
    std::unordered_map<int, helix::ams::FilamentSlotOverride> own_extras;
    for (auto& [slot, entry] : helix::ams::parse_namespace_document(
             namespace_doc, helix::ams::LaneKeyStyle::Lane, backend_log_tag())) {
        if (entry.record.external_mirror) {
            continue;
        }
        // Signed by us, or carrying our keys under another writer's signature.
        if (helix::ams::written_by_helixscreen(entry.wire)) {
            own_extras.emplace(slot,
                               helix::ams::extras_only(entry.record, private_extras_fields()));
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!own_lane_extras_) {
        own_lane_extras_ = std::move(own_extras);
        carry_over_lane_extras_locked();
    }
}

bool AmsBackendAd5xIfs::apply_firmware_identities_locked(const json& status) {
    // Kept before the firmware has said who writes lane_data, and for every port the hardware can
    // have: the status repeats a slot only when it changes.
    bool changed = false;
    for (auto& [slot, identity] : helix::lane_writer::slot_identities(status)) {
        if (slot >= ad5x::kMaxPorts) {
            continue;
        }
        const auto it = firmware_identities_.find(slot);
        if (it != firmware_identities_.end() && it->second.spool_id == identity.spool_id &&
            it->second.vendor == identity.vendor && it->second.name == identity.name &&
            it->second.filament_id == identity.filament_id &&
            it->second.bed_temp == identity.bed_temp) {
            continue;
        }
        firmware_identities_[slot] = std::move(identity);
        changed = changed || firmware_writes_lane_records_ == true;
    }
    return changed;
}

void AmsBackendAd5xIfs::carry_over_lane_extras_locked() {
    if (lane_extras_carried_ || !own_lane_extras_ || !private_store_empty_ || !override_store_) {
        return;
    }
    lane_extras_carried_ = true;
    if (!*private_store_empty_) {
        return;
    }
    // Once, and never over a record of ours made since the read. lane_data is the firmware's and
    // stays as it is.
    int carried = 0;
    for (const auto& [slot, extras] : *own_lane_extras_) {
        if (overrides_.count(slot) > 0) {
            continue;
        }
        overrides_[slot] = extras;
        helix::ams::save_override_async(override_store_.get(), slot, extras, backend_log_tag(),
                                        "Carried-over record", lane_id(slot));
        ++carried;
    }
    if (carried > 0) {
        spdlog::info("{} carried {} lane record(s) of ours into {}", backend_log_tag(), carried,
                     kOverrideNamespace);
    }
}

std::string AmsBackendAd5xIfs::firmware_identity_params_locked(int slot_index,
                                                               const SlotInfo& before,
                                                               const SlotInfo& edited,
                                                               const std::string& material) const {
    if (firmware_writes_lane_records_ != true) {
        return {};
    }
    // The lane_data record this edit would leave were it ours to write.
    std::unordered_map<int, helix::ams::FilamentSlotOverride> staged;
    if (const auto held = overrides_.find(slot_index); held != overrides_.end()) {
        staged.insert(*held);
    }
    const helix::ams::FilamentSlotOverride& record =
        helix::ams::stage_user_override(staged, slot_index, edited, material);
    helix::lane_writer::SlotIdentity identity;
    identity.spool_id = record.spoolman_id;
    identity.vendor = record.brand;
    identity.name = record.spool_name;
    // A Generic preset is only a material claim: sent empty, the firmware
    // names its own profile for the type.
    const helix::ams::OrcaFilamentId orca = helix::ams::orca_filament_id_for(record);
    identity.filament_id = orca.generic ? std::string() : orca.id;
    // A temperature goes out only when this edit set or cleared it: one set on the printer's own
    // screen is the firmware's to keep.
    if (edited.bed_temp != before.bed_temp) {
        identity.bed_temp = edited.bed_temp;
    }
    if (edited.nozzle_print_temp() != before.nozzle_print_temp()) {
        identity.nozzle_temp = edited.nozzle_print_temp();
    }
    return helix::lane_writer::slot_identity_params(identity);
}

helix::FirmwareRouting AmsBackendAd5xIfs::firmware_default_routing() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // The plugin's table persists, so it is a standing default. The module's lasts one print, so
    // there the answer is lane per tool.
    if (!has_ifs_vars_) {
        return helix::FirmwareRouting::identity();
    }

    helix::FirmwareRouting routing;
    routing.head_for_tool.reserve(static_cast<size_t>(kToolMapSize));
    for (int t = 0; t < kToolMapSize; ++t) {
        const int port = tool_map_[static_cast<size_t>(t)]; // 1-based; kUnmappedPort = none
        routing.head_for_tool.push_back(valid_port(port) ? port - 1 : -1);
    }
    routing.fallback_head = -1; // tools past the table have no port
    return routing;
}

helix::ams::EditPlan AmsBackendAd5xIfs::plan_edit_locked(int slot_index, const SlotInfo& before,
                                                         const SlotInfo& edited) const {
    helix::ams::EditPlan plan;
    // Which command and which record an edit takes depend on who writes lane_data.
    if (lane_writer_awaited_ && !firmware_writes_lane_records_) {
        plan.refusal = AmsError(AmsResult::BUSY, "apply_user_edit: lane_data writer not known yet",
                                lv_tr("Still reading the printer's lane records"),
                                lv_tr("Try again in a moment."));
        return plan;
    }
    // The firmware refuses a type outside its list ("Invalid material type").
    const std::string material =
        edited.material.empty() ? std::string{} : normalize_material(edited.material);
    if (material != edited.material) {
        plan.stored = edited;
        plan.stored->material = material;
    }
    if (firmware_writes_lane_records_ == true) {
        // The firmware keeps the bed's temperature and states it back.
        plan.recorded = plan.stored.value_or(edited);
        plan.recorded->bed_temp = 0;
    }
    // An unknown color goes out as none, never as gray: the printer purges in full after one,
    // and shorter after a close color.
    const std::string hex = ams::is_declarable_color(edited.color_rgb)
                                ? fmt::format("{:06X}", edited.color_rgb & 0xFFFFFF)
                                : std::string{};
    if (ifs_module_live_.load()) {
        // The module owns Adventurer5M.json. An empty value clears, and Klipper's parser would
        // eat a '#' as a comment.
        const int port = slot_index + 1; // DISPLAY_NUMBERING_OK: 1-based SLOT= gcode parameter
        plan.command =
            fmt::format("IFS_SET_MATERIAL SLOT={} TYPE={} COLOR={}", port, material, hex) +
            firmware_identity_params_locked(slot_index, before, edited, material);
    } else {
        plan.command = ams_backend_ad5x_ifs_detail::ffm_fields_for_slot(slot_index, hex, material);
    }
    return plan;
}

std::function<void()> AmsBackendAd5xIfs::on_edit_started_locked(int slot_index,
                                                                const SlotInfo& /*before*/,
                                                                const SlotInfo& edited) {
    // Only where nothing senses the lanes: an identity survives an eject by design (#1071), so
    // it must not bring back a lane a sensor reads empty.
    if (!has_per_port_sensors_ && !ifs_status_ports_seen_.load()) {
        port_presence_[static_cast<size_t>(slot_index)] =
            !edited.material.empty() || ams::is_declarable_color(edited.color_rgb);
        if (auto* entry = slots_.get_mut(slot_index)) {
            entry->info.status = slot_status_locked(slot_index);
        }
    }
    return {};
}

void AmsBackendAd5xIfs::record_edit_locked(int slot_index, const SlotInfo& edited) {
    // Color and type reach the record with the firmware's echo, so it never names one the
    // firmware refused.
    persist_record_beside_firmware_locked(slot_index, edited);
}

AmsError AmsBackendAd5xIfs::send_edit(int slot_index, const std::string& command,
                                      helix::SharedCallback<void(const MoonrakerError&)> refused) {
    if (ifs_module_live_.load()) {
        return AmsEngineBackend::send_edit(slot_index, command, std::move(refused));
    }
    // Z-Mod reads the file anew on every GET_ZCOLOR. Its CHANGE_ZCOLOR would open a dialog in
    // Mainsail and on the printer's own screen.
    if (AmsError err = write_adventurer_json(slot_index, command); !err.success()) {
        return err;
    }
    if (!has_ifs_vars_) {
        return AmsErrorHelper::success();
    }
    // The plugins keep a copy of their own, for their purge skip and runout swap.
    const auto [color, type] = ams_backend_ad5x_ifs_detail::ffm_field_values(slot_index, command);
    std::string colors;
    std::string types;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        colors = build_ifs_list_value(/*colors=*/true, slot_index, color);
        types = build_ifs_list_value(/*colors=*/false, slot_index, type);
    }
    push_ifs_vars(colors, types);
    return AmsErrorHelper::success();
}

SlotInfo* AmsBackendAd5xIfs::identity_slot_locked(int slot_index) {
    return cached_slot_locked(slot_index);
}

SlotInfo* AmsBackendAd5xIfs::cached_slot_locked(int slot_index) {
    // The port's readings still hold; only what is laid over them is stale.
    auto* entry = slots_.get_mut(slot_index);
    return entry ? &entry->info : nullptr;
}

void AmsBackendAd5xIfs::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const auto it = overrides_.find(slot_index);
    const helix::ams::FilamentSlotOverride* ovr = it == overrides_.end() ? nullptr : &it->second;
    helix::ams::clear_lane_only_identity(slot, ovr);
    // The firmware has no color name, so one here comes from a record.
    if (ovr != nullptr && !ovr->color_name.empty()) {
        slot.color_name = ovr->color_name;
    } else {
        slot.color_name.clear();
    }
    slot.nozzle_temp_min = 0;
    slot.nozzle_temp_max = 0;
    slot.nozzle_temp_recommended = 0;
    // A firmware that writes lane_data states the bed temperature it holds.
    if (firmware_writes_lane_records_ != true) {
        slot.bed_temp = 0;
    }
}

void AmsBackendAd5xIfs::drop_outgoing_temps_locked(int slot_index,
                                                   const std::string& observed_material) {
    const auto it = overrides_.find(slot_index);
    if (it == overrides_.end() || observed_material.empty()) {
        return;
    }
    const auto baseline = last_firmware_material_.find(slot_index);
    const bool has_baseline = baseline != last_firmware_material_.end();
    const auto& pending = helix::ams::lane_sources(lane_id(slot_index)).pending;
    bool outgoing = false;
    if (pending && pending->material) {
        // The firmware still states the old type until the edit's echo.
        outgoing = has_baseline && baseline->second != observed_material &&
                   *pending->material != observed_material;
    } else {
        const std::string owner = !it->second.material.empty() ? it->second.material
                                  : has_baseline               ? baseline->second
                                                               : std::string{};
        outgoing = !owner.empty() && owner != observed_material;
    }
    if (outgoing) {
        it->second.nozzle_temp = 0;
        it->second.bed_temp = 0;
    }
}

bool AmsBackendAd5xIfs::remap_ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ifs_tool_map_live_ || has_ifs_vars_ || print_start_takes_tool_slots_;
}

helix::PrintStartParams
AmsBackendAd5xIfs::print_start_params(const std::map<int, int>& tool_slots) const {
    // A start with a lane map turns the IFS on, which is what bypass is there to stop.
    if (!print_start_takes_tool_slots_ || is_bypass_active()) {
        return {};
    }
    std::map<int, int> ports;
    for (const auto& [tool, slot] : tool_slots) {
        if (valid_slot(slot)) {
            ports[tool] = slot + 1; // DISPLAY_NUMBERING_OK: the firmware's 1-based port
        }
    }
    return helix::print_start::tool_slot_params(ports);
}

bool AmsBackendAd5xIfs::owns_tool_mapping_table() const {
    std::lock_guard<std::mutex> lock(mutex_);
    // Without one there is no table to read.
    return ifs_tool_map_live_ || has_ifs_vars_;
}

std::vector<int> AmsBackendAd5xIfs::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!ifs_tool_map_live_ && !has_ifs_vars_) {
        return {};
    }
    std::vector<int> result(kToolMapSize, -1);
    int highest_mapped = -1;
    for (size_t t = 0; t < kToolMapSize; ++t) {
        int port = tool_map_[t];
        if (valid_port(port)) {
            result[t] = port - 1;
            highest_mapped = static_cast<int>(t);
        }
    }
    // The length is the tool count of the machine the UI shows, so it ends at the highest mapped
    // tool. Unmapped tools below it keep their place.
    result.resize(static_cast<size_t>(highest_mapped + 1));
    return result;
}

AmsError AmsBackendAd5xIfs::can_set_tool_mapping(int tool_number, int slot_index) const {
    if (tool_number < 0 || tool_number >= kToolMapSize) {
        return AmsErrorHelper::invalid_parameter("Invalid tool number");
    }
    bool wire_backed = false;
    bool plugin_backed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wire_backed = ifs_tool_map_live_;
        plugin_backed = has_ifs_vars_;
    }
    if (wire_backed) {
        return validate_slot_index(slot_index);
    }
    // The plugin's table cannot name a lane past the fourth. Any other slot out of range is stored
    // as unmapped.
    if (plugin_backed && slot_index >= kDefaultPorts && valid_slot(slot_index)) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, kDefaultPorts - 1);
    }
    return AmsErrorHelper::success();
}

AmsError AmsBackendAd5xIfs::set_tool_mapping_impl(int tool_number, int slot_index) {
    if (auto err = can_set_tool_mapping(tool_number, slot_index); !err.success()) {
        return err;
    }

    bool wire_backed = false;
    bool plugin_backed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        wire_backed = ifs_tool_map_live_;
        plugin_backed = has_ifs_vars_;
    }

    // The module applies it and sends its new table back, so nothing changes here until then and a
    // refusal leaves the real table showing. Every tool there always has a lane, so an unmapped one
    // cannot be sent.
    if (wire_backed) {
        std::string verb = "IFS_MAP_TOOL TOOL=" + std::to_string(tool_number) + " SLOT=";
        verb += std::to_string(slot_index + 1); // DISPLAY_NUMBERING_OK: gcode wire, not a label
        return execute_gcode(verb);
    }

    const int port = valid_slot(slot_index) ? (slot_index + 1) : kUnmappedPort;
    std::string tools_val;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        tool_map_[static_cast<size_t>(tool_number)] = port;
        rebuild_slot_tool_mapping_locked();
        if (plugin_backed) {
            tools_val = build_tool_map_value();
        }
    }
    AmsError result = plugin_backed ? write_ifs_var("tools", tools_val) : AmsErrorHelper::success();
    // Z-Mod's own AFC panels keep a lane map that does not route the print, so it only follows the
    // pick and a refusal costs nothing. Without AFC there is no SET_MAP.
    if (keeps_afc_lane_map_ && port != kUnmappedPort) {
        AmsError lane_map =
            execute_gcode(fmt::format("SET_MAP LANE=lane{} MAP=T{}", port, tool_number));
        if (result.success() && !lane_map.success()) {
            result = lane_map;
        }
    }
    return result;
}

AmsError AmsBackendAd5xIfs::reset_tool_mappings() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ifs_tool_map_live_) {
            // The plugin has no reset.
            return AmsErrorHelper::not_supported("IFS tool map not available");
        }
    }
    return execute_gcode("IFS_MAP_TOOL RESET=1");
}

std::string AmsBackendAd5xIfs::build_color_list_value() const {
    return build_ifs_list_value(/*colors=*/true);
}

std::string AmsBackendAd5xIfs::build_type_list_value() const {
    return build_ifs_list_value(/*colors=*/false);
}

std::string AmsBackendAd5xIfs::build_ifs_list_value(bool colors, int override_slot,
                                                    const std::string& override_value) const {
    // lessWaste looks for a backup lane by scanning all 16 tools (_RUNOUT_HEAD), so a 4-entry list
    // would leave it none; bambufy indexes by port (#1247).
    const auto port_entry = [&](int port) -> const std::string& {
        if (port - 1 == override_slot) {
            return override_value;
        }
        const auto i = static_cast<size_t>(port - 1);
        // The parse's "no color" placeholder is no gray to match a lane by.
        static const std::string kNoColor;
        if (colors && colors_[i] == "808080") {
            return kNoColor;
        }
        return colors ? colors_[i] : materials_[i];
    };
    std::string ss = "\"[";
    if (var_prefix_ != "less_waste") {
        for (int i = 0; i < kDefaultPorts; ++i) {
            if (i > 0)
                ss += ", ";
            ss += "'" + port_entry(i + 1) + "'";
        }
        ss += "]\"";
        return ss;
    }

    // Until the plugin's table has been read: T0..T3 to ports 1..4, as the plugin starts out.
    bool any_mapped = false;
    for (int port : tool_map_) {
        if (valid_port(port)) {
            any_mapped = true;
            break;
        }
    }
    for (int t = 0; t < kToolMapSize; ++t) {
        if (t > 0)
            ss += ", ";
        int port = tool_map_[static_cast<size_t>(t)];
        if (!any_mapped) {
            port = (t < kDefaultPorts) ? t + 1 : kUnmappedPort;
        }
        if (valid_port(port)) {
            ss += "'" + port_entry(port) + "'";
        } else {
            // lessWaste never picks a tool without a port.
            ss += "''";
        }
    }
    ss += "]\"";
    return ss;
}

std::string AmsBackendAd5xIfs::build_tool_map_value() const {
    std::string ss = "\"[";
    for (int i = 0; i < kToolMapSize; ++i) {
        if (i > 0)
            ss += ", ";
        const int port = tool_map_[static_cast<size_t>(i)];
        ss +=
            std::to_string((port >= 1 && port <= kDefaultPorts) ? port : ad5x::kPluginUnmappedPort);
    }
    ss += "]\"";
    return ss;
}

AmsError AmsBackendAd5xIfs::write_ifs_var(const std::string& key, const std::string& value) {
    if (!api_) {
        return AmsErrorHelper::invalid_parameter("No API connection");
    }

    // The macro stores the value under the plugin's own prefix.
    std::string gcode = "_IFS_VARS " + key + "=" + value;
    spdlog::debug("{} Writing IFS var: {} = {}", backend_log_tag(), key, value);
    return execute_gcode(gcode);
}

void AmsBackendAd5xIfs::push_ifs_vars(const std::string& colors, const std::string& types,
                                      const std::string& suffix) {
    for (const std::string& list : {"colors=" + colors, "types=" + types}) {
        if (AmsError err = execute_gcode("_IFS_VARS " + list + suffix); !err.success()) {
            spdlog::warn("{} _IFS_VARS {} failed: {}", backend_log_tag(), list, err.technical_msg);
        }
    }
}

void AmsBackendAd5xIfs::dispatch_ifs_vars_repair() {
    std::string colors;
    std::string types;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        // A Klipper restart between staging and here can have taken the macro away.
        if (!has_ifs_vars_) {
            return;
        }
        colors = build_color_list_value();
        types = build_type_list_value();
    }
    spdlog::info("{} Repairing truncated lessWaste colors/types arrays (#1247)", backend_log_tag());
    push_ifs_vars(colors, types);
}

} // namespace helix

#endif // HELIX_HAS_IFS
