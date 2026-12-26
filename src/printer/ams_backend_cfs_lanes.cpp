// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

// AmsBackendCfs lanes: readings filed, spools swapped, put in and run out.

#include "ams_backend_cfs.h"
#include "ams_backend_cfs_internal.h"
#include "cfs_status_parse.h"
#include "core/text_io.h"
#include "filament_catalog.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_source_store.h"
#include "lane_translation.h"

#include <spdlog/spdlog.h>

#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "hv/json.hpp"

namespace helix::printer {

void AmsBackendCfs::on_lane_records_read_locked() {
    // Stored fingerprints in the older four-field shape would all read as swaps.
    for (auto& entry : overrides_) {
        entry.second.fingerprint = normalize_legacy_flat_fingerprint(entry.second.fingerprint);
    }
    helix::ams::bind_fingerprint_persistence(rfid_tracker_, override_store_, overrides_);
}

void AmsBackendCfs::file_box_readings(const AmsSystemInfo& new_info,
                                      const nlohmann::json& box_state) {
    // Filed from the parse, never from system_info_, whose slots already carry the lane's own
    // values: read back, a user's edit would pass for something the box remembers. A bay this frame
    // did not describe keeps its last reading.
    std::unordered_map<int, int> tag_spools;
    for (const auto& unit : new_info.units) {
        if (unit.absent) {
            continue;
        }
        for (const auto& slot : unit.slots) {
            if (const auto id = stock_tag_spoolman_id(box_state, slot.global_index)) {
                tag_spools[slot.global_index] = *id;
            }
        }
    }
    {
        // The tag readings below are under mutex_; ingest() takes only the
        // lane store's own lock.
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& unit : new_info.units) {
            // A box off the bus said nothing about its bays.
            if (unit.absent) {
                continue;
            }
            for (const auto& slot : unit.slots) {
                const helix::ams::LaneId lane = lane_id(slot.global_index);
                if (slot.material.empty()) {
                    bays_without_material_.insert(slot.global_index);
                } else {
                    bays_without_material_.erase(slot.global_index);
                }

                helix::ams::Observation sensed(helix::ams::ObservationSource::Sensed);
                sensed.present = slot_status_reports_filament(slot.status);
                helix::ams::ingest(lane, sensed);

                // A stored declaration, never evidence of what is loaded. `name` is the product the
                // bay holds.
                helix::ams::Observation cache(helix::ams::ObservationSource::Firmware);
                const FirmwareYield yield = firmware_yields_to_record_locked(
                    !slot.material.empty(), slot.brand, helix::ams::lane_sources(lane).record);
                if (yield.keep_material)
                    cache.material = slot.material;
                if (yield.keep_brand)
                    cache.brand = slot.brand;
                if (!slot.spool_name.empty())
                    cache.product_name = slot.spool_name;
                if (helix::ams::is_declarable_color(slot.color_rgb))
                    cache.color_rgb = slot.color_rgb;
                if (slot.spoolman_id > 0)
                    cache.spoolman_id = slot.spoolman_id;
                helix::ams::ingest(lane, cache);
                // What the box holds may be an edit or a tag; it does not say which, so it is no
                // tag reading.
                if (schema_ == CfsSchema::Flat) {
                    continue;
                }
                // The temperatures are the catalog's for the material code.
                helix::ams::keep_tag_reading(
                    tag_readings_, slot.global_index, cache,
                    slot.nozzle_temp_min > 0 ? std::optional<int>(slot.nozzle_temp_min)
                                             : std::nullopt,
                    slot.nozzle_temp_max > 0 ? std::optional<int>(slot.nozzle_temp_max)
                                             : std::nullopt);
                if (const auto spool = tag_spools.find(slot.global_index);
                    spool != tag_spools.end()) {
                    tag_readings_[slot.global_index].spoolman_id = spool->second;
                }
            }
        }
    }
}

AmsBackendCfs::FirmwareYield AmsBackendCfs::firmware_yields_to_record_locked(
    bool box_has_material_code, std::string_view box_brand,
    const std::optional<helix::ams::Observation>& record) const {
    // A code the box carries for a label the record has replaced describes
    // nothing, brand included.
    const bool record_stands = record_material_stands_locked(record);
    const bool record_has_brand =
        record.has_value() && record->brand.has_value() && !record->brand->empty();
    // A generic code states no brand: an edit writes one for a brand the box has no code for. With
    // no code at all, the brand is a guess from `vender` and gives way to one the user set.
    const bool brand_is_vender_guess = !box_has_material_code && record_has_brand;
    FirmwareYield out;
    out.keep_material = box_has_material_code && !record_stands;
    out.keep_brand =
        !box_brand.empty() && box_brand != "Generic" && !record_stands && !brand_is_vender_guess;
    return out;
}

bool AmsBackendCfs::record_material_stands_locked(
    const std::optional<helix::ams::Observation>& record) const {
    if (schema_ == CfsSchema::Flat) {
        return false;
    }
    if (!record || !record->material || record->material->empty()) {
        return false;
    }
    return material_code_locked(*record->material, record->brand.value_or(std::string{}),
                                record->catalog_id.value_or(std::string{}),
                                MaterialCodeReach::ExactOnly)
        .empty();
}

void AmsBackendCfs::reconcile_firmware_for_record(int slot_index,
                                                  const helix::ams::Observation& record) {
    const helix::ams::LaneId lane = lane_id(slot_index);
    const auto existing = helix::ams::lane_sources(lane).firmware;
    if (!existing.has_value() ||
        (!existing->brand.has_value() && !existing->material.has_value())) {
        return;
    }
    const std::optional<std::string> seen_material = existing->material;
    const std::optional<std::string> seen_brand = existing->brand;

    bool drop_material = false;
    bool drop_brand = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (schema_ == CfsSchema::Flat) {
            return;
        }
        const bool box_has_material = bays_without_material_.count(slot_index) == 0;
        std::string_view effective_brand =
            seen_brand.has_value() ? std::string_view(*seen_brand) : std::string_view{};
        // An edit that wrote a generic code comes back with no brand.
        if (record.brand && !record.brand->empty() && record.material &&
            !record.material->empty()) {
            const std::string code = material_code_locked(*record.material, *record.brand,
                                                          record.catalog_id.value_or(std::string{}),
                                                          MaterialCodeReach::ExactOnly);
            if (!code.empty()) {
                const auto catalog = FilamentCatalog::load_codes_cached("cfs");
                const auto* f = catalog->resolve_code("cfs", CfsMaterialDb::strip_code(code));
                if (f != nullptr && f->brand == "Generic") {
                    effective_brand = "Generic";
                }
            }
        }
        const FirmwareYield yield =
            firmware_yields_to_record_locked(box_has_material, effective_brand, record);
        drop_material = !yield.keep_material;
        drop_brand = !yield.keep_brand;
    }

    if (!drop_material && !drop_brand) {
        return;
    }
    // Only while the field still holds the value judged: a frame may have filed a new tag since.
    helix::ams::retract_firmware_fields(
        lane, [drop_material, drop_brand, seen_material, seen_brand](helix::ams::Observation& fw) {
            if (drop_material && fw.material == seen_material) {
                fw.material.reset();
            }
            if (drop_brand && fw.brand == seen_brand) {
                fw.brand.reset();
            }
        });
}

void AmsBackendCfs::converge_box_lanes_locked(BoxFrame& f) {
    const auto& observed_uids = f.observed_uids;

    // The swap checks and the mirror read what the firmware said, so the lane goes over it last.
    for (auto& unit : system_info_.units) {
        // An absent box's bays keep every record they had until it
        // reports again; its placeholder EMPTY is not a removal.
        if (unit.absent) {
            continue;
        }
        for (size_t j = 0; j < unit.slots.size(); ++j) {
            auto& slot = unit.slots[j];
            int global_idx = unit.first_slot_global_index + static_cast<int>(j);

            auto uid_it = observed_uids.find(global_idx);
            const std::string& observed_uid =
                (uid_it != observed_uids.end()) ? uid_it->second : std::string{};

            // Both clear paths run BEFORE apply_resolved_lane so a
            // clear's field reset isn't masked by a stale declaration.
            bool cleared = check_hardware_event_clear(slot, global_idx, observed_uid,
                                                      f.edits_in_flight.count(global_idx) != 0);
            cleared |= clear_stale_override_on_removal_locked(slot, global_idx);
            // After them: an untagged insert is seen only here.
            cleared |= note_insert_edge_locked(slot, global_idx);

            // The box's color and material go to lane_data for OrcaSlicer, filling only what the
            // record leaves unset: an edit writes both, and a material without a code lives only in
            // the record. Not after a clear, whose DELETE this POST would race, and not before the
            // records are first read, when it would post a bare one over the stored one. A runout's
            // link goes first, so the mirror sees the stripped record.
            if (!cleared && lane_records_ready()) {
                strip_spoolman_link_on_runout_locked(slot, global_idx);
                helix::ams::mirror_firmware_to_lane_data(
                    override_store_.get(), overrides_, global_idx, slot.color_rgb, slot.material,
                    slot.status == SlotStatus::AVAILABLE, helix::ams::MirrorPolicy::FillUnsetOnly,
                    backend_log_tag());
            }
            overlay_lane_locked(global_idx, slot);
        }
    }
}

std::map<int, int>
AmsBackendCfs::collect_insert_probes_locked(const std::vector<cfs::BayVender>& bays) {
    std::map<int, int> probes;
    // Stock dialect only. The flat/Fork modules define their own command set
    // and were never observed to expose BOX_GET_RFID.
    if (schema_ == CfsSchema::Flat)
        return probes;

    for (const auto& [unit, bay, vender] : bays) {
        const int global_idx = (unit - 1) * cfs::kBaysPerBox + bay;
        const bool occupied = !is_vender_sentinel(vender);
        bay_tag_resolved_[global_idx] = occupied && vender != "unknown";

        // The first look at a bay is no insert, or every start would probe every spool.
        auto prev = bay_occupied_.find(global_idx);
        const bool first_sighting = prev == bay_occupied_.end();
        const bool was_occupied = !first_sighting && prev->second;
        bay_occupied_[global_idx] = occupied;

        if (first_sighting || !occupied || was_occupied)
            continue;

        // A bay with a material code is probed too: the code latches, so it may be the last
        // spool's.
        probes[unit] |= (1 << bay);
    }
    return probes;
}

namespace {

/// The color a frame states about a bay, as evidence or absent.
std::optional<uint32_t> stated_color(uint32_t color_rgb) {
    return helix::ams::is_declarable_color(color_rgb) ? std::optional<uint32_t>{color_rgb}
                                                      : std::nullopt;
}

/// Whether @p record already describes what the box now reads from @p slot.
bool record_states_reading(const helix::ams::FilamentSlotOverride& record, const SlotInfo& slot) {
    return record.color_set && record.color_rgb == slot.color_rgb && !record.material.empty() &&
           helix::text_io::equals_ignore_case(record.material, slot.material) &&
           (slot.brand.empty() || record.brand.empty() ||
            helix::text_io::equals_ignore_case(record.brand, slot.brand));
}

} // namespace

bool AmsBackendCfs::check_hardware_event_clear(SlotInfo& slot, int slot_index,
                                               const std::string& observed_uid,
                                               bool edit_in_flight) {
    // A baseline from the other schema can only be compared by color. The same color, or none,
    // makes this a first reading; another color is a swap.
    if (const auto base = rfid_tracker_.baseline(slot_index)) {
        const auto base_schema = fingerprint_schema(*base);
        const std::string base_rgb = fingerprint_rgb(*base);
        const std::string observed_rgb = fingerprint_rgb(observed_uid);
        const bool color_moved =
            !base_rgb.empty() && !observed_rgb.empty() && base_rgb != observed_rgb;
        if (base_schema && *base_schema != schema_ && fingerprint_schema(observed_uid) == schema_ &&
            !color_moved) {
            spdlog::info("{} Slot {} fingerprint {} is from the other box schema, "
                         "re-baselining on {}",
                         backend_log_tag(), slot_index, *base, observed_uid);
            rfid_tracker_.forget_baseline(slot_index);
        }
    }

    std::string old_uid;
    const auto event = rfid_tracker_.observe(slot_index, observed_uid, &old_uid);

    // Confirmed by the box reporting exactly what was written. A later edit replaces the
    // expectation.
    bool write_unconfirmed = false;
    if (const auto it = unconfirmed_writes_.find(slot_index); it != unconfirmed_writes_.end()) {
        const bool confirmed = observed_uid == it->second.uid;
        write_unconfirmed = confirmed || std::chrono::steady_clock::now() < it->second.deadline;
        if (confirmed || !write_unconfirmed) {
            unconfirmed_writes_.erase(it);
        }
    }

    switch (event) {
    case helix::ams::FingerprintEvent::NoSignal:
        // No RFID tag / sentinel material_type / sentinel color_value, or the
        // slot wasn't in this incremental update. Baseline untouched, no clear.
        return false;

    case helix::ams::FingerprintEvent::Baseline:
        spdlog::debug("{} Slot {} baseline RFID fingerprint: {}", backend_log_tag(), slot_index,
                      observed_uid);
        return false;

    case helix::ams::FingerprintEvent::Unchanged:
        return false;

    case helix::ams::FingerprintEvent::Changed:
        break;
    }

    if (edit_in_flight || write_unconfirmed) {
        // Our own edit coming back. The baseline has moved on, so the next real swap still shows.
        spdlog::debug("{} Slot {} RFID fingerprint {} -> {} with an edit unconfirmed - "
                      "override retained",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    const auto record = overrides_.find(slot_index);
    if (record != overrides_.end() && record_states_reading(record->second, slot)) {
        // Another client's edit: its record was read before the box reported what it wrote.
        spdlog::debug("{} Slot {} RFID fingerprint {} -> {} is what its record already says",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    if (record == overrides_.end()) {
        spdlog::debug("{} Slot {} RFID fingerprint changed {} -> {} (no override to clear)",
                      backend_log_tag(), slot_index, old_uid, observed_uid);
        return false;
    }

    spdlog::info("{} Slot {} RFID fingerprint changed {} -> {}, clearing override "
                 "(physical spool swap detected)",
                 backend_log_tag(), slot_index, old_uid, observed_uid);

    clear_override_locked(slot_index, &slot, helix::ams::WriteCause::Reading);
    return true;
}

bool AmsBackendCfs::clear_stale_override_on_removal_locked(SlotInfo& slot, int slot_index) {
    if (slot.status != SlotStatus::EMPTY)
        return false;

    auto it = overrides_.find(slot_index);
    if (it == overrides_.end())
        return false;

    const auto& o = it->second;

    // The mirror writes only color and material, so anything else is the user's and stays through
    // an empty bay. catalog_id counts by itself: a Generic product has no brand.
    if (!o.brand.empty() || !o.spool_name.empty() || has_tracked_spool(o) ||
        o.spoolman_vendor_id != 0 || !o.catalog_id.empty() || !o.product_name.empty()) {
        return false;
    }

    // What is left describes a spool that is gone, and OrcaSlicer would go on reading it.
    spdlog::info("{} Slot {} reads EMPTY — clearing auto-mirrored override for the removed spool",
                 backend_log_tag(), slot_index);
    clear_override_locked(slot_index, &slot, helix::ams::WriteCause::Reading);
    return true;
}

bool AmsBackendCfs::judge_insert_locked(SlotInfo& slot, int slot_index,
                                        const std::optional<helix::ams::SpoolEvidence>& before,
                                        const helix::ams::SpoolEvidence& after) {
    switch (helix::ams::classify_insert(before, after)) {
    case helix::ams::InsertVerdict::DifferentSpool:
        spdlog::info("{} Slot {} insert carries a different spool's reading - dropping what "
                     "described the previous one",
                     backend_log_tag(), slot_index);
        clear_override_locked(slot_index, &slot, helix::ams::WriteCause::Reading);
        return true;
    case helix::ams::InsertVerdict::NoEvidence:
        offer_same_spool(slot_index);
        return false;
    case helix::ams::InsertVerdict::SameSpool:
        break;
    }
    return false;
}

bool AmsBackendCfs::insert_probe_deferred_locked(int slot_index) const {
    const auto it = deferred_probes_.find(slot_index / 4 + 1);
    return it != deferred_probes_.end() && (it->second & (1 << (slot_index % 4))) != 0;
}

bool AmsBackendCfs::note_insert_edge_locked(SlotInfo& slot, int slot_index) {
    const auto present = slot_status_reports_filament(slot.status);
    if (!present.has_value()) {
        return false;
    }

    // What this frame states about the seated spool.
    helix::ams::SpoolEvidence after;
    after.material = slot.material;
    after.color_rgb = stated_color(slot.color_rgb);
    after.tag_read_complete = !after.material.empty() || after.color_rgb.has_value();

    const bool put_in = spool_put_in_locked(slot_index, present);
    // Filed at the first look only; the readings after it are filed where they are judged. A
    // removal leaves it, so the next spool is compared with the one just pulled.
    std::optional<helix::ams::SpoolEvidence>& filed =
        bay_evidence_.try_emplace(slot_index, *present ? std::optional(after) : std::nullopt)
            .first->second;
    if (!*present) {
        pending_inserts_.erase(slot_index); // nothing in the bay to ask about
        return false;
    }
    if (!put_in) {
        return judge_pending_insert_locked(slot, slot_index, after);
    }
    if (schema_ == CfsSchema::Flat) {
        // The fork states each bay's identity fresh every frame, so this frame is the reading.
        return judge_insert_locked(slot, slot_index, std::exchange(filed, after), after);
    }
    // The stock arrays latch: this frame still states the pulled spool's color and material, so
    // the verdict waits for the RFID probe's answer.
    pending_inserts_[slot_index] = PendingInsert{filed, slot.material, after.color_rgb, 0};
    return false;
}

bool AmsBackendCfs::judge_pending_insert_locked(SlotInfo& slot, int slot_index,
                                                const helix::ams::SpoolEvidence& stated) {
    const auto it = pending_inserts_.find(slot_index);
    if (it == pending_inserts_.end()) {
        return false;
    }
    const PendingInsert pending = it->second;
    if (slot.material != pending.edge_material || stated.color_rgb != pending.edge_color) {
        // A statement different from the latched one is the probe's answer.
        pending_inserts_.erase(it);
        bay_evidence_[slot_index] = stated;
        return judge_insert_locked(slot, slot_index, pending.before, stated);
    }
    if (insert_probe_deferred_locked(slot_index)) {
        it->second.quiet_frames = 0; // the probe has not gone out, so its wait has not begun
        return false;
    }
    if (++it->second.quiet_frames < kInsertProbeWaitFrames) {
        return false;
    }
    pending_inserts_.erase(it);
    // A vender past "unknown" is the reader having finished with this spool, so the unchanged
    // values are its own. Otherwise they still describe the pulled one and say nothing.
    helix::ams::SpoolEvidence reread;
    if (bay_tag_resolved_[slot_index]) {
        reread = stated;
        reread.tag_read_complete = true;
    }
    return judge_insert_locked(slot, slot_index, pending.before, reread);
}

void AmsBackendCfs::update_runout_episode_locked() {
    const bool tripped = system_info_.filament_runout;
    const int previous = runout_latch_seen_;
    runout_latch_seen_ = tripped ? 1 : 0;

    if (!tripped) {
        // Filament is back at the gate, so what empties the bay next is an unload.
        if (runout_lane_ >= 0) {
            spdlog::debug("{} runout latch cleared - episode for slot {} ended without a strip",
                          backend_log_tag(), runout_lane_);
            runout_lane_ = -1;
        }
        return;
    }

    // Only a rise seen here: a session that starts tripped does not know which lane it was.
    if (previous != 0) {
        return;
    }

    // Now, because the active lane is gone by the time the spool is pulled. -2 is not a bay.
    runout_lane_ = system_info_.current_slot;
    if (runout_lane_ >= 0) {
        spdlog::info("{} runout observed on slot {} - its Spoolman link will be dropped once "
                     "the bay reads empty",
                     backend_log_tag(), runout_lane_);
    } else {
        spdlog::debug("{} runout observed with no active lane reported - no episode captured",
                      backend_log_tag());
        runout_lane_ = -1;
    }
}

void AmsBackendCfs::strip_spoolman_link_on_runout_locked(SlotInfo& slot, int slot_index) {
    if (runout_lane_ != slot_index || slot.status != SlotStatus::EMPTY) {
        return;
    }
    auto it = overrides_.find(slot_index);
    if (it == overrides_.end()) {
        return;
    }
    auto& o = it->second;
    if (!has_tracked_spool(o) && o.spoolman_vendor_id == 0) {
        // No remembered link on this lane; the episode stays armed in case a
        // link appears before the latch clears.
        return;
    }

    const LinkedSpool old_link = spool_link_of(o);
    note_local_link_dropped_locked(slot_index);
    // Only the link: the rest describes the lane, and the next spool may well be the same.
    set_spool_link(o, LinkedSpool{});
    o.spoolman_filament_id = 0;
    o.spoolman_vendor_id = 0;
    o.spoolman_orca_filament_id.clear();

    // On the live slot too; the retraction below keeps the next overlay from putting it back.
    set_spool_link(slot, LinkedSpool{});
    slot.spoolman_filament_id = 0;
    slot.spoolman_vendor_id = 0;
    slot.spoolman_orca_filament_id.clear();

    // Either of the lane's declaring sources can hold the id.
    helix::ams::retract_lane_declarations(lane_id(slot_index), [](helix::ams::Observation& kept) {
        kept.spoolman_id.reset();
        kept.local_spool_id.reset();
        kept.spoolman_filament_id.reset();
        kept.spoolman_vendor_id.reset();
        kept.spoolman_orca_filament_id.reset();
    });

    spdlog::info("{} slot {} reads empty after a confirmed runout - dropping the remembered "
                 "spool link (Spoolman {}, registry {}), keeping identity",
                 backend_log_tag(), slot_index, old_link.spoolman_id, old_link.local_spool_id);

    if (override_store_) {
        // A save, since a clear would delete what must stay. The callback must not touch the
        // backend, which the store may outlive.
        const std::string tag = backend_log_tag();
        override_store_->save_async(
            slot_index, o,
            [tag, slot_index](bool ok, std::string err) {
                if (!ok) {
                    spdlog::warn("{} save_async failed for slot {}: {}", tag, slot_index, err);
                }
            },
            helix::ams::WriteCause::Reading);
    }

    // One link per runout: the latch may stay set after the bay has a new spool.
    runout_lane_ = -1;
}

void AmsBackendCfs::clear_slot_override(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto* slot = system_info_.get_slot_global(slot_index);
        if (!slot || system_info_.slot_absent(slot_index)) {
            spdlog::warn("{} clear_slot_override: no bay at global index {}", backend_log_tag(),
                         slot_index);
            return;
        }
        spdlog::info("{} Slot {} override cleared by user request", backend_log_tag(), slot_index);
        clear_override_locked(slot_index, slot, helix::ams::WriteCause::User);
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

} // namespace helix::printer

#endif // HELIX_HAS_CFS
