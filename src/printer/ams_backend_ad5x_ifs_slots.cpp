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
    // The record carries what the firmware holds, for OrcaSlicer and other
    // lane_data readers; the lane itself shows the firmware reading filed
    // beside it, so an LCD or CHANGE_ZCOLOR edit wins whatever the record says.
    if (!mirror_firmware_identity_locked(slot_index, firmware_color, firmware_material)) {
        // The baseline already moved, so no later reading repeats this change:
        // the first record read copies it instead.
        if (!lane_records_ready()) {
            record_copy_owed_.insert(slot_index);
        }
        return false;
    }

    // parse_adventurer_json reads external_sync_count_ before/after its loop
    // to decide whether to also push an _IFS_VARS mirror to the
    // lessWaste/bambufy plugin's save_variables — see the comment block there
    // for why that's required (the plugins don't self-sync).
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
/// Whether @p err says Klipper is not there to answer (restarting, or Moonraker
/// not connected to it), as opposed to a printer that answered or timed out.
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
                // A reply that does not say leaves HelixScreen the writer, as on
                // a firmware that never is one.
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
                // Klipper not there yet says nothing about who writes lane_data:
                // ask again once it is ready (register_lane_writer_ready_listener()).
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
    // Once the firmware has taken lane_data, a lower version later in the same
    // session would hand its records back to a whole-record writer of ours.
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
        // The identity frames that came before the answer are the firmware's.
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
    // The firmware holds type, color, spool link, vendor and name. Vendor and
    // name stay here as well, for the text its command cannot carry; weights
    // it has no field for.
    store.set_extras_fields(private_extras_fields());
}

void AmsBackendAd5xIfs::refresh_backend_keys(helix::ams::FilamentSlotOverrideStore& store) {
    if (!api_ || !store.holds_extras_only()) {
        return;
    }
    {
        // The firmware's identity arrives by status; lane_data is read only
        // until the carry-over has it.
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
            // Nothing written yet is an empty namespace, not an unreachable one.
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
        // Records HelixScreen wrote while it was the writer hold its notes, signed
        // by it or carrying its keys under another writer's signature.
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
    // Kept before the firmware's answer too: the status sends a slot again
    // only when it changes.
    // Every port the hardware can have is kept, not only today's count: the
    // frame that raises the count is read after this, and update_slot_from_state()
    // reads only the ports that exist.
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
    // The private store starts empty when the firmware takes lane_data: the
    // notes HelixScreen kept in its own lane_data records move there once.
    // lane_data itself is the firmware's and is left as it is.
    // A slot that already holds a record of ours (an edit made since the read)
    // keeps it.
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

std::string AmsBackendAd5xIfs::firmware_identity_params_locked(
    int slot_index, const std::string& material,
    const helix::ams::FilamentSlotOverride& prior) const {
    if (firmware_writes_lane_records_ != true) {
        return {};
    }
    const auto staged = overrides_.find(slot_index);
    if (staged == overrides_.end()) {
        return {};
    }
    // The record's identity as the edit leaves it, with the type the firmware
    // will store: the Orca id and temperatures are the ones a lane_data record
    // of ours would carry.
    helix::ams::FilamentSlotOverride o = staged->second;
    o.material = material;
    helix::lane_writer::SlotIdentity identity;
    identity.spool_id = o.spoolman_id;
    identity.vendor = o.brand;
    identity.name = o.spool_name;
    // A Generic preset is only a material claim: sent empty, the firmware
    // names its own profile for the type.
    const helix::ams::OrcaFilamentId orca = helix::ams::orca_filament_id_for(o);
    identity.filament_id = orca.generic ? std::string() : orca.id;
    // A temperature goes out only when this edit set or cleared it: one set on
    // the printer's own screen is the firmware's to keep. The firmware states
    // the bed temperature it holds, which is what the edit changes; it states
    // no user nozzle temperature, so that one is compared with our record.
    int bed_before = prior.bed_temp;
    if (const auto stated = firmware_identities_.find(slot_index);
        stated != firmware_identities_.end() && stated->second.bed_temp) {
        bed_before = *stated->second.bed_temp;
    }
    if (o.bed_temp != bed_before) {
        identity.bed_temp = o.bed_temp;
    }
    if (o.nozzle_temp != prior.nozzle_temp) {
        identity.nozzle_temp = o.nozzle_temp;
    }
    return helix::lane_writer::slot_identity_params(identity);
}

helix::FirmwareRouting AmsBackendAd5xIfs::firmware_default_routing() const {
    std::lock_guard<std::mutex> lock(mutex_);

    // A DEFAULT is what the firmware routes with no help. The lessWaste/bambufy
    // plugin's table persists, so it is a standing default and the branch below
    // reports it. The [ifs] module's tool_map is per-print state (identity
    // until IFS_MAP_TOOL, cleared at print end), so a wire-table rig has no
    // standing table either — and reporting one full of -1 would strand every
    // tool unresolved, so answer the majority shape instead.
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

std::string AmsBackendAd5xIfs::write_port_locked(int slot_index, SlotInfo& slot,
                                                 const SlotInfo& info) {
    auto idx = static_cast<size_t>(slot_index);

    // colors_[idx] / materials_[idx] are firmware-truth caches: only a printer
    // frame (a parse) moves them. The edit's own values travel with the
    // callers below and the firmware writers in apply_user_edit(); the echo
    // parse is what finally lands them in the caches.

    // Normalize material to a value the IFS firmware will accept.
    // Empty input stays empty (an empty slot has no material), but any
    // non-empty input is coerced to the firmware whitelist so we never
    // send "PLA+" or "Silk PLA" and hit "Invalid material type".
    const std::string normalized_material =
        info.material.empty() ? std::string{} : normalize_material(info.material);

    // With no presence reading of any kind, infer it from the identity the
    // caller supplied: colour or material means occupied, neither means
    // empty. This is a last resort for devices that report nothing, and it
    // must stand down the moment a real reading exists. Identity survives an
    // eject by design (#1071), so on a device whose silk sensors have
    // spoken, inferring from it resurrects a lane the sensors reported
    // empty. Same guard as the three other inference sites: apply_zcolor's
    // slot lines, the Adventurer5M.json poll, and schedule_zcolor_query.
    if (!has_per_port_sensors_ && !ifs_status_ports_seen_.load()) {
        bool has_data = !normalized_material.empty() || ams::is_declarable_color(info.color_rgb);
        port_presence_[idx] = has_data;
    }

    spdlog::debug("{} slot {} written: color={:06X}, material={} (raw={}), "
                  "presence={}",
                  backend_log_tag(), slot_index, info.color_rgb & 0xFFFFFF, normalized_material,
                  info.material, port_presence_[idx]);

    // Update entry directly. Covers every resolver-owned SlotInfo field the
    // caller may have set, not just the IFS-native color/material, otherwise a
    // sync would silently drop brand / spool_name / spoolman_* / color_name and
    // the UI would snap back to the previous values on the next
    // get_slot_info(). material comes from normalized_material: firmware
    // re-reads the spelling it issued, not the string the user typed.
    helix::ams::copy_resolver_owned_identity(slot, info);
    slot.material = normalized_material;

    return normalized_material;
}

void AmsBackendAd5xIfs::settle_port_locked(int slot_index) {
    auto* entry = slots_.get_mut(slot_index);
    if (!entry) {
        return;
    }

    // write_port_locked() has already put the caller's identity on the slot.
    // Recalculate slot status now that port_presence may have changed, and
    // keep that identity across the recalculation.
    //
    // update_slot_from_state() repaints identity from the firmware-truth
    // caches and the lane's filed records. The write that led here is on
    // neither: an edit's declaration is filed by commit_user_edit() once
    // apply_user_edit() returns, and a sync files nothing at all. Worse, on a
    // re-bind the lane still holds the records describing the spool this write
    // replaces, and user_edit_observation() declares the id alone, so those
    // records never speak for the new binding at all. A paint run here
    // therefore lays the OUTGOING spool's identity over the incoming one
    // (prestonbrown/helixscreen#1672).
    //
    // So snapshot what the caller wrote, let the parse run for the status and
    // presence it recomputes, and put the identity back over its answer. The
    // repaint commit_user_edit() runs once the declaration is filed is what
    // lays down the lane's real verdict.
    const SlotInfo caller = entry->info;
    update_slot_from_state(slot_index);

    if (auto* settled = slots_.get_mut(slot_index)) {
        helix::ams::copy_resolver_owned_identity(settled->info, caller);
    }
}

helix::ams::EditPlan AmsBackendAd5xIfs::plan_edit_locked(int /*slot_index*/,
                                                         const SlotInfo& /*before*/,
                                                         const SlotInfo& /*edited*/) const {
    return {}; // apply_user_edit() stores the edit itself
}

AmsError AmsBackendAd5xIfs::apply_user_edit(int slot_index, const SlotInfo& info) {
    if (auto err = validate_slot_index(slot_index); !err.success()) {
        return err;
    }

    // Assigned inside the locked block below; hoisted here so the write paths
    // (outside the lock, further down) carry the same normalized value
    // write_port_locked() returned.
    std::string normalized_material;
    // What the firmware edit command takes beyond type and color, where the
    // firmware writes lane_data.
    std::string identity_params;
    std::shared_ptr<EditUndo> undo;

    {
        std::lock_guard<std::mutex> lock(mutex_);

        auto* entry = slots_.get_mut(slot_index);
        if (!entry) {
            return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, port_count() - 1);
        }
        // Which command and which record an edit takes depend on who writes
        // lane_data, so it waits, refused, until the firmware has said.
        if (lane_writer_awaited_ && !firmware_writes_lane_records_) {
            spdlog::info("{} slot {} edit refused: the lane records are not open yet",
                         backend_log_tag(), slot_index);
            return AmsError(AmsResult::BUSY, "apply_user_edit: lane_data writer not known yet",
                            lv_tr("Still reading the printer's lane records"),
                            lv_tr("Try again in a moment."));
        }
        undo = begin_edit_undo_locked(slot_index, entry->info, info);
        normalized_material = write_port_locked(slot_index, entry->info, info);

        // Brand, spool, weights, colour name and temperatures go in the
        // lane_data record. Colour and type go to the firmware below; the
        // record takes them from the firmware's echo, so it never names a
        // colour the firmware refused.
        // The record before this edit: what the edit changed is sent.
        const auto prior = overrides_.find(slot_index);
        const helix::ams::FilamentSlotOverride prior_record =
            prior != overrides_.end() ? prior->second : helix::ams::FilamentSlotOverride{};
        persist_record_beside_firmware_locked(slot_index, info);
        identity_params =
            firmware_identity_params_locked(slot_index, normalized_material, prior_record);

        settle_port_locked(slot_index);
    }

    restate_pending_as_stored(slot_index, std::nullopt, normalized_material);

    // Bare-hex spelling of the edit's colour — the wire form IFS_SET_MATERIAL,
    // Adventurer5M.json and the _IFS_VARS payloads all carry. The caches still
    // hold the printer's last reading until the echo parse; every writer below
    // takes the edit's own values, not theirs.
    char color_hex[7];
    snprintf(color_hex, sizeof(color_hex), "%06X", info.color_rgb & 0xFFFFFF);

    if (ifs_module_live_.load()) {
        // Standalone module: IFS_SET_MATERIAL is the writer. The module
        // owns Adventurer5M.json itself ("a stock UI that writes it stays
        // in agreement" is its design rule), so writing the file directly
        // from here would race the module's own mtime-cached view — and
        // the _IFS_VARS mirror below has no plugin to talk to. TYPE=/
        // COLOR= absent means leave-alone and empty means clear; we hold
        // the full post-edit state, so always send both. COLOR is bare
        // hex because klipper's parser eats '#' as a comment start — the
        // module re-prefixes it on its side. An unknown color goes out empty:
        // the module purges in full after one, and shorter after a close one.
        auto err = execute_gcode(
            "IFS_SET_MATERIAL SLOT=" +
                std::to_string(slot_index + 1) + // DISPLAY_NUMBERING_OK: gcode wire, not a label
                " TYPE=" + normalized_material + " COLOR=" +
                (ams::is_declarable_color(info.color_rgb) ? color_hex : "") + identity_params,
            nullptr, undo_edit_if_rejected(undo));
        if (!err.success()) {
            undo_edit(undo, err.user_msg);
            return err;
        }
    } else {
        // Write directly to Adventurer5M.json — zmod's authoritative store.
        // CHANGE_ZCOLOR is the macro-level equivalent but always emits the
        // Mainsail "Select print materials" prompt and (on display=True
        // setups) a native AD5X-screen popup, both of which the user must
        // dismiss manually. zmod re-reads Adventurer5M.json on every
        // GET_ZCOLOR call (no in-memory cache), so direct file writes are
        // picked up without ceremony.
        auto err = write_adventurer_json(slot_index, color_hex, normalized_material);
        if (!err.success()) {
            undo_edit(undo, err.user_msg);
            return err;
        }

        // lessWaste/bambufy users: also persist to the plugin's save_variables
        // store so its purge-skip logic sees consistent colors. zmod does not
        // read these — both writes are required for fully-synchronized state.
        // Best-effort: a failure here doesn't fail the operation because zmod's
        // truth (Adventurer5M.json) is already current.
        if (has_ifs_vars_) {
            std::string colors_val;
            std::string types_val;
            // The color the file got, without its '#'.
            std::string plugin_color =
                ams_backend_ad5x_ifs_detail::ffm_fields_for_slot(color_hex, normalized_material)
                    .color;
            if (!plugin_color.empty()) {
                plugin_color.erase(0, 1);
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                // The payload replaces the plugin's whole list, so splice the
                // edited lane's values over the firmware-truth arrays; every
                // other lane keeps what the printer last said.
                colors_val = build_ifs_list_value(/*colors=*/true, slot_index, plugin_color);
                types_val = build_ifs_list_value(/*colors=*/false, slot_index, normalized_material);
            }
            auto colors_err = write_ifs_var("colors", colors_val);
            if (!colors_err.success()) {
                spdlog::warn("{} _IFS_VARS colors write failed for slot {}: {}", backend_log_tag(),
                             slot_index, colors_err.technical_msg);
            }
            auto types_err = write_ifs_var("types", types_val);
            if (!types_err.success()) {
                spdlog::warn("{} _IFS_VARS types write failed for slot {}: {}", backend_log_tag(),
                             slot_index, types_err.technical_msg);
            }
        }
    } // zmod/plugin write path (module path dispatched above)

    emit_event(kEventSlotChanged, std::to_string(slot_index));
    return AmsErrorHelper::success();
}

SlotInfo* AmsBackendAd5xIfs::identity_slot_locked(int slot_index) {
    return cached_slot_locked(slot_index);
}

SlotInfo* AmsBackendAd5xIfs::cached_slot_locked(int slot_index) {
    // Only the lane's resolution goes stale between frames: the readings and
    // baselines update_slot_from_state() took are still this port's own, so a
    // repaint re-runs the paint alone.
    auto* entry = slots_.get_mut(slot_index);
    return entry ? &entry->info : nullptr;
}

void AmsBackendAd5xIfs::prepare_lane_repaint_locked(int slot_index, SlotInfo& slot) {
    const auto it = overrides_.find(slot_index);
    const helix::ams::FilamentSlotOverride* ovr = it == overrides_.end() ? nullptr : &it->second;
    helix::ams::clear_lane_only_identity(slot, ovr);
    // colour_name joins the shared set here and not in the helper: AD5X
    // firmware has no name key at all, where Happy Hare's gate map states one.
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
    if (ovr != nullptr) {
        paint_record_temps_locked(slot_index, slot, *ovr);
    }
}

void AmsBackendAd5xIfs::paint_record_temps_locked(
    int slot_index, SlotInfo& slot, const helix::ams::FilamentSlotOverride& ovr) const {
    const auto& pending = helix::ams::lane_sources(lane_id(slot_index)).pending;
    const std::string& firmware_material = materials_[static_cast<size_t>(slot_index)];
    std::string material;
    if (pending && pending->material) {
        // The record already holds the edit's temperatures.
        material = *pending->material;
    } else if (ovr.material.empty() || ovr.material == firmware_material) {
        material = firmware_material;
    } else {
        return;
    }

    int nozzle = ovr.nozzle_temp;
    int bed = ovr.bed_temp;
    if (firmware_writes_lane_records_ == true) {
        bed = 0;
    } else {
        // Our lane_data record always names temperatures, the material's own
        // where nobody set any. Those stay unsaid: as one number they would
        // narrow the material's range.
        helix::ams::FilamentSlotOverride unset;
        unset.material = material;
        const helix::ams::ResolvedTemps defaults = helix::ams::resolved_temps(unset);
        nozzle = nozzle == defaults.nozzle_temp ? 0 : nozzle;
        bed = bed == defaults.bed_temp ? 0 : bed;
    }
    if (nozzle > 0) {
        slot.nozzle_temp_min = nozzle;
        slot.nozzle_temp_max = nozzle;
    }
    if (bed > 0) {
        slot.bed_temp = bed;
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
    // Native is declared unconditionally because that is what this backend is
    // built to do. Whether the write can LAND is this question, and two
    // firmware stacks answer it: the Forge-X [ifs] module echoing its
    // tool_map, or ZMOD with the lessWaste/bambufy plugin's _IFS_VARS macro.
    // Either one alone enables remapping for its population, as does a print
    // start that carries the map.
    return ifs_tool_map_live_ || has_ifs_vars_ || print_start_takes_tool_slots_;
}

helix::PrintStartParams
AmsBackendAd5xIfs::print_start_params(const std::map<int, int>& tool_slots) const {
    // A start that carries a lane map turns the IFS on for that print
    // (Z-Mod adds SILENT=1), which is what bypass is there to stop.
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
    // Same gate, different question: get_tool_mapping() returns {} without a
    // contract, so there is no table for a ToolTopology to be built from.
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
    // Stop at the highest tool the firmware actually maps. AmsState's
    // build_ams_topology() takes ToolTopology::tool_count straight from this
    // vector's length, so returning all 16 addressable T-numbers makes a 4-port,
    // single-hotend AD5X advertise a 16-tool machine. Trailing -1 padding is the
    // only thing dropped: entries below the cut keep their index, so an unmapped
    // T1 stays a -1 hole rather than sliding T2 down into its place. An entirely
    // unmapped register yields an empty vector, which is what the
    // !ifs_tool_map_live_ path above already returns and what
    // build_ams_topology() reads as "fall back to a 1:1 map from the slot
    // count".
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
    // The plugin table is four ports wide, so a lane past the fourth that an
    // IFS Jacker adds cannot be written there. Any other out-of-range slot is
    // stored as unmapped.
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

    // Forge-X [ifs] module: the wire owns the table. The module applies the
    // verb and echoes the new tool_map by subscription, so there is no
    // optimistic local write — a firmware refusal (aiming a tool at a lane
    // with no filament) leaves get_tool_mapping() reporting what the printer
    // actually has, and the gcode error path reports the refusal itself.
    // slot_index is the AmsBackend contract's 0-based slot; SLOT= is the
    // 1-based lane the module speaks. The module has no "unmapped" state
    // (every tool always aims at a lane), so an out-of-range slot is a
    // structural error, not a verb to send. Takes precedence when both
    // contracts are detected (apply_ifs_tool_map_locked logs that case).
    if (wire_backed) {
        std::string verb = "IFS_MAP_TOOL TOOL=" + std::to_string(tool_number) + " SLOT=";
        verb += std::to_string(slot_index + 1); // DISPLAY_NUMBERING_OK: gcode wire, not a label
        return execute_gcode(verb);
    }

    // ZMOD + lessWaste/bambufy: the plugin's save_variables table. Applied
    // locally (the read-back is polled, not pushed) and persisted through the
    // _IFS_VARS macro the plugin replays at print start.
    // can_set_tool_mapping() refused a lane the plugin table cannot name.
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
    // No contract detected: nothing echoes or replays a mapping, the answer
    // remap_ready() already gives before a caller gets here.
    AmsError result = plugin_backed ? write_ifs_var("tools", tools_val) : AmsErrorHelper::success();
    // Z-Mod's built-in AFC keeps its own lane map for the Fluidd/Mainsail AFC
    // panels, lane N being port N. It does not route the print, which takes
    // the map at the start (print_start_params()), so it only follows the pick,
    // and a refused SET_MAP never costs the table above its write. With AFC
    // off there is no SET_MAP, though the print start may still take the map.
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
            // Only the [ifs] module has a reset verb; the plugin contract has
            // none (its table is 16 independently-written entries), so the
            // base's not_supported answer stands for the ZMOD path.
            return AmsErrorHelper::not_supported("IFS tool map not available");
        }
    }
    // The module restores the identity itself and the echo frame rewrites our
    // copy, so no local state is touched here.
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
    // Shape is plugin-specific (#1247):
    //
    //   * bambufy: 4-entry, PORT-indexed. `_RUNOUT_HEAD` iterates `ifs.types`
    //     (4 entries) and indexes `ifs.colors[port-1]` — the port-indexed
    //     payload this builder produces for it.
    //   * lessWaste: 16-entry, TOOL-indexed. `variable_tools` maps tool->port
    //     (`[1,2,3,4,5,5,...]`) and `_RUNOUT_HEAD` scans ALL 16 tool slots
    //     comparing `ifs.colors[ifs.current_tool] == ifs.colors[index]` (plus
    //     type + the candidate's own port sensor) to find a backup lane. A
    //     4-entry port-indexed payload is a wholesale replacement
    //     (`_IFS_VARS` does SET_GCODE_VARIABLE + SAVE_VARIABLE), so one push
    //     truncates the arrays to 4 — after which the scan of tools 4..15
    //     reads out of range and no backup can ever match, and the runout
    //     falls through to a plain pause with an empty toolhead.
    //
    // `_IFS_VARS` passes the value straight to SET_GCODE_VARIABLE, which evals
    // it as a Python literal; both shapes ride that unchanged.
    //
    // Entries come from the firmware-truth arrays; an edit's push splices its
    // own value over its lane (the arrays still hold the printer's last
    // reading until the echo parse). override_slot < 0 reads arrays only, and
    // an EMPTY override_value is a value — a cleared material — so the slot
    // index alone discriminates.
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

    // Tool-indexed projection. Until the plugin's `<prefix>_tools` array has
    // been parsed, tool_map_ is all-UNMAPPED; lessWaste's own default mapping
    // there is identity (T0..T3 -> ports 1..4), so fall back to that rather
    // than overwrite a fresh plugin's defaults with 16 empty entries.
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
            // Unmapped tool: no lane, no colour. A candidate on an unmapped
            // tool can never pass lessWaste's port-sensor check, so the empty
            // entry is inert in `_RUNOUT_HEAD`'s comparisons.
            ss += "''";
        }
    }
    ss += "]\"";
    return ss;
}

std::string AmsBackendAd5xIfs::build_tool_map_value() const {
    // Integer list — no quotes around elements; the plugin writes "no port"
    // as kPluginUnmappedPort.
    // Example: "[1, 2, 3, 4, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5]"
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

    // Use _IFS_VARS macro to persist state — works for both lessWaste and bambufy.
    // The macro updates in-memory gcode variables AND writes SAVE_VARIABLE with the
    // correct prefix automatically.
    std::string gcode = "_IFS_VARS " + key + "=" + value;
    spdlog::debug("{} Writing IFS var: {} = {}", backend_log_tag(), key, value);
    return execute_gcode(gcode);
}

void AmsBackendAd5xIfs::dispatch_ifs_vars_repair() {
    // lessWaste-only by construction (only apply_save_variables_locked' lessWaste
    // branch stages it). Re-check the gate under the lock so a macro that went
    // missing between staging and dispatch (FIRMWARE_RESTART mid-frame) can't
    // get an _IFS_VARS write — the Unknown-command self-heal path relies on us
    // not prodding a dead macro.
    std::string colors_val, types_val;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!has_ifs_vars_) {
            return;
        }
        colors_val = build_color_list_value();
        types_val = build_type_list_value();
    }
    spdlog::info("{} Repairing truncated lessWaste colors/types arrays "
                 "(_IFS_VARS mirror, #1247)",
                 backend_log_tag());
    // No SHOW=0 suffix — lessWaste's _IFS_VARS has no SHOW param (bambufy-only).
    if (auto err = execute_gcode("_IFS_VARS colors=" + colors_val); !err.success()) {
        spdlog::warn("{} repair colors write failed: {}", backend_log_tag(), err.technical_msg);
    }
    if (auto err = execute_gcode("_IFS_VARS types=" + types_val); !err.success()) {
        spdlog::warn("{} repair types write failed: {}", backend_log_tag(), err.technical_msg);
    }
}

} // namespace helix

#endif // HELIX_HAS_IFS
