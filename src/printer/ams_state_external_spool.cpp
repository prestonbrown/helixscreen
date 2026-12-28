// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file ams_state_external_spool.cpp
 * @brief AmsState: the external (bypass) spool's lane record and its edit funnel
 *
 * One of the files AmsState's definitions are split across by concern; the
 * class and its threading contract are in ams_state.h.
 */

#include "ams_state.h"
#include "ams_state_internal.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_accounting_controller.h"
#include "filament_slot_override_store.h"
#include "i_moonraker_api.h"
#include "lane_apply.h"
#include "lane_binding.h"
#include "lane_resolver.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "notice.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "spoolman_manager.h"

#include <spdlog/spdlog.h>

namespace helix {
using ams_state_detail::assert_main_thread;

namespace {
/// How often AmsState re-reads the bypass record it keeps itself, the same
/// period a backend polls its lane records at.
constexpr uint32_t kBypassPollPeriodMs = 10'000;

/// AmsState keeps the bypass record at lane 0 of lane_data: with no filament
/// system the bypass spool is the printer's only lane.
constexpr int kOwnBypassIndex = 0;

constexpr const char* kBypassTag = "[AmsState bypass]";

/// How long the startup frames of a new filament system, or of one Klipper has
/// just restarted, have before an unclaimed toolhead counts: a system still preparing its lanes has
/// not said yet which one, if any, holds the filament.
constexpr uint32_t kUnclaimedToolheadGraceMs = 15'000;
} // namespace

AmsBackend* AmsState::bypass_record_holder() const {
    AmsBackend* primary = registry_.get(0);
    return primary != nullptr && primary->holds_bypass_record() ? primary : nullptr;
}

std::optional<helix::ams::FilamentSlotOverride> AmsState::bypass_record() const {
    if (AmsBackend* holder = bypass_record_holder()) {
        // A record still being handed over is the bypass spool until the
        // holder's own read shows it.
        if (bypass_handover_carried_.has_value()) {
            return bypass_handover_carried_;
        }
        return holder->bypass_record();
    }
    return bypass_record_read_;
}

std::optional<SlotInfo> AmsState::raw_external_spool_info() const {
    assert_main_thread();
    const helix::ams::LaneSources all = helix::ams::lane_sources(helix::ams::kBypassLaneId);
    // An edit on its way that states nothing is the deletion of the record.
    const bool edited = all.pending.has_value() && helix::ams::any_observed(*all.pending);
    if (!all.record.has_value() && !edited) {
        return std::nullopt;
    }
    // The record's temps have no lane source to ride, so they come from the
    // record itself; everything else from what the bypass lane holds.
    SlotInfo out;
    if (const auto record = all.record.has_value() ? bypass_record() : std::nullopt) {
        out = helix::ams::external_spool_from_record(*record);
    } else {
        out = helix::ams::external_spool_from_record(helix::ams::FilamentSlotOverride{});
    }
    helix::ams::LaneSources held;
    held.record = all.record;
    held.pending = all.pending;
    helix::ams::apply_resolved(out, helix::ams::resolve(held));
    return out;
}

std::optional<SlotInfo> AmsState::get_external_spool_info() const {
    assert_main_thread();
    helix::ams::LaneSources sources = helix::ams::lane_sources(helix::ams::kBypassLaneId);
    std::optional<SlotInfo> out = raw_external_spool_info();
    if (!out.has_value()) {
        // A spool weight load cell meters a spool nobody has recorded.
        if (!sources.metered.has_value()) {
            return out;
        }
        out = helix::ams::external_spool_from_record(helix::ams::FilamentSlotOverride{});
    }
    // The record's weights are the base the meter counts down from, so the
    // meter and the Spoolman record rank above them here.
    if (sources.record.has_value()) {
        sources.record->remaining_weight_g.reset();
        sources.record->total_weight_g.reset();
    }
    helix::ams::apply_resolved(*out, helix::ams::resolve(sources));
    return out;
}

void AmsState::set_external_spool_info(const SlotInfo& info) {
    assert_main_thread();
    store_external_spool_info(info);
    notify_external_spool_changed(get_external_spool_info().value_or(info));
}

void AmsState::store_external_spool_info(const SlotInfo& info) {
    // Moving the binding to a different spool retires the previous spool's
    // records: its Spoolman record and the meter's count describe a spool
    // that is no longer bound. Every writer passes through here (the edit
    // funnel, the active-spool sync, the meter), so the reconcile lives here.
    const SlotInfo original = raw_external_spool_info().value_or(SlotInfo{});
    if (spool_link_of(original) != spool_link_of(info)) {
        helix::ams::drop_previous_spool_declarations(helix::ams::kBypassLaneId);
        helix::ams::drop_lane_source(helix::ams::kBypassLaneId,
                                     helix::ams::ObservationSource::Metered);
    }
    helix::ams::file_pending(helix::ams::kBypassLaneId,
                             helix::ams::user_edit_observation(original, info));
    const helix::ams::FilamentSlotOverride record = helix::ams::external_lane_record(info);
    write_bypass_record(&record);
}

void AmsState::write_bypass_record(const helix::ams::FilamentSlotOverride* record) {
    ++bypass_write_generation_;
    if (AmsBackend* holder = bypass_record_holder()) {
        // A write supersedes a move still waiting on the holder: the carried
        // record is older than this one and must never be published after it.
        if (bypass_handover_carried_.has_value()) {
            bypass_handover_carried_.reset();
            bypass_handover_done_ = true;
            // AmsState's copy goes once the holder's read shows this write; a
            // refused or failed write leaves it as the last record there is.
            bypass_superseded_by_ = record != nullptr
                                        ? std::optional<helix::ams::FilamentSlotOverride>(*record)
                                        : std::nullopt;
            bypass_supersede_pending_ = true;
        }
        holder->publish_external_spool_lane(record);
        return;
    }
    if (!bypass_store_) {
        spdlog::warn("{} not written: no Moonraker connection", kBypassTag);
        helix::ams::withdraw_pending(helix::ams::kBypassLaneId, "no Moonraker connection");
        return;
    }
    if (record != nullptr) {
        helix::ams::save_override_async(bypass_store_.get(), kOwnBypassIndex, *record, kBypassTag,
                                        "Bypass spool", helix::ams::kBypassLaneId);
        return;
    }
    bypass_record_read_.reset();
    helix::ams::clear_override_async(bypass_store_.get(), kOwnBypassIndex, kBypassTag,
                                     "Bypass spool", helix::ams::kBypassLaneId);
}

void AmsState::restart_bypass_reads() {
    bypass_poll_.reset();
    bypass_store_.reset();
    bypass_record_read_.reset();
    bypass_store_read_ = false;
    bypass_handover_done_ = false;
    bypass_handover_carried_.reset();
    bypass_supersede_pending_ = false;
    bypass_superseded_by_.reset();
    bypass_reclaim_done_ = false;
    bypass_reclaim_taken_ = false;
    ++bypass_connection_generation_;
    bypass_read_in_flight_ = false;
    bypass_read_again_ = false;
    if (api_ == nullptr) {
        sync_lane_records_ready();
        return;
    }
    bypass_store_ = std::make_unique<helix::ams::FilamentSlotOverrideStore>(
        api_, "bypass", helix::ams::LaneKeyStyle::Lane);
    sync_lane_records_ready();
    bypass_store_->set_on_written([token = async_lifetime_.token()]() {
        token.defer("AmsState::refresh_bypass_record",
                    []() { AmsState::instance().refresh_bypass_record(); });
    });
    if (lv_is_initialized()) {
        bypass_poll_.reset(lv_timer_create(
            [](lv_timer_t*) {
                AmsState& self = AmsState::instance();
                // An edit nothing answered ends here, also when no screen reads the spool.
                if (!helix::ams::expire_pending(std::chrono::steady_clock::now(),
                                                {helix::ams::kBypassLaneId})
                         .empty()) {
                    self.notify_external_spool_changed(
                        self.get_external_spool_info().value_or(SlotInfo{}));
                }
                self.refresh_bypass_record();
                // A handover waiting on the holder retries off the holder's
                // own reads, which raise no event when nothing changed.
                self.hand_bypass_record_to_holder();
            },
            kBypassPollPeriodMs, nullptr));
    }
}

void AmsState::refresh_bypass_record() {
    assert_main_thread();
    if (!bypass_store_ || bypass_record_holder() != nullptr) {
        return;
    }
    if (bypass_read_in_flight_) {
        bypass_read_again_ = true;
        return;
    }
    bypass_read_in_flight_ = true;
    auto token = async_lifetime_.token();
    helix::ams::FilamentSlotOverrideStore* store = bypass_store_.get();
    const uint64_t generation = bypass_write_generation_;
    const uint64_t connection = bypass_connection_generation_;
    store->reload_async(
        [token, connection, generation](std::unordered_map<int, helix::ams::LaneDataRecord> records,
                                        const helix::ams::FirmwareCopies& /*copies*/) {
            token.defer("AmsState::adopt_bypass_records",
                        [connection, generation, records = std::move(records)]() {
                            AmsState& self = AmsState::instance();
                            // A reconnect replaced the store while this read was out.
                            if (self.bypass_connection_generation_ != connection) {
                                return;
                            }
                            self.bypass_read_in_flight_ = false;
                            // Read before a write of ours landed: it says nothing about the
                            // record now, so it is not filed; the write's own read follows.
                            if (generation == self.bypass_write_generation_) {
                                self.adopt_bypass_records(records);
                            } else {
                                self.bypass_read_again_ = true;
                            }
                            if (self.bypass_read_again_) {
                                self.bypass_read_again_ = false;
                                self.refresh_bypass_record();
                            }
                        });
        },
        [token]() {
            token.defer("AmsState::bypass_record_unread", []() {
                AmsState& self = AmsState::instance();
                self.bypass_read_in_flight_ = false;
                self.bypass_read_again_ = false;
            });
        });
}

void AmsState::adopt_bypass_records(
    const std::unordered_map<int, helix::ams::LaneDataRecord>& records) {
    bypass_store_->adopt_read(records);
    const auto found = helix::ams::find_bypass_record(records);
    std::optional<helix::ams::FilamentSlotOverride> record;
    if (found.has_value()) {
        record = found->second;
    }
    helix::ams::file_bypass_record(record ? &*record : nullptr);
    bypass_record_read_ = std::move(record);
    bypass_store_read_ = true;
    sync_lane_records_ready();
    refresh_external_spool();
    run_legacy_spool_import();
}

void AmsState::hand_bypass_record_to_holder() {
    assert_main_thread();
    AmsBackend* holder = bypass_record_holder();
    if (holder != nullptr && bypass_supersede_pending_) {
        const std::optional<helix::ams::FilamentSlotOverride> held = holder->bypass_record();
        const bool echoed =
            bypass_superseded_by_.has_value()
                ? held.has_value() && helix::ams::same_bypass_spool(*held, *bypass_superseded_by_)
                : !held.has_value();
        if (echoed) {
            bypass_supersede_pending_ = false;
            bypass_superseded_by_.reset();
            delete_own_bypass_copy();
        }
    }
    if (holder == nullptr || bypass_handover_done_ || !holder->lane_records_ready()) {
        return;
    }
    // A holder reading lane_data reads AmsState's record as its own already:
    // there is one copy, and it is the holder's.
    if (!holder->lane_records_private()) {
        bypass_handover_done_ = true;
        return;
    }
    const std::optional<helix::ams::FilamentSlotOverride> held = holder->bypass_record();
    if (!bypass_handover_carried_.has_value()) {
        if (!bypass_record_read_.has_value()) {
            bypass_handover_done_ = true;
            return;
        }
        if (held.has_value()) {
            // The holder's own record stands, and AmsState never writes over
            // it: AmsState's copy is stale or the same.
            bypass_handover_done_ = true;
            delete_own_bypass_copy();
            return;
        }
        bypass_handover_carried_ = bypass_record_read_;
        bypass_handover_published_at_ = holder->lane_record_reads();
        spdlog::info("{} the filament system holds the bypass record now; moving {} to it",
                     kBypassTag, bypass_handover_carried_->material);
        holder->publish_external_spool_lane(&*bypass_handover_carried_);
        helix::ams::file_bypass_record(&*bypass_handover_carried_);
        return;
    }
    if (!held.has_value() || !helix::ams::same_bypass_spool(*held, *bypass_handover_carried_)) {
        // The holder's read files what it holds, which is not this yet; the
        // bypass spool stays the carried record meanwhile.
        helix::ams::file_bypass_record(&*bypass_handover_carried_);
        // A refused or failed write shows on the holder's next read; publish
        // once more per read until one lands.
        const uint64_t reads = holder->lane_record_reads();
        if (reads > bypass_handover_published_at_) {
            bypass_handover_published_at_ = reads;
            spdlog::info("{} the filament system does not show the bypass record yet; "
                         "writing it again",
                         kBypassTag);
            holder->publish_external_spool_lane(&*bypass_handover_carried_);
        }
        return;
    }
    // AmsState's copy goes only once the holder's own read shows the record.
    bypass_handover_done_ = true;
    bypass_handover_carried_.reset();
    delete_own_bypass_copy();
}

void AmsState::delete_own_bypass_copy() {
    assert_main_thread();
    if (!bypass_store_) {
        return;
    }
    auto token = async_lifetime_.token();
    const uint64_t connection = bypass_connection_generation_;
    helix::ams::FilamentSlotOverrideStore* store = bypass_store_.get();
    // Read first: the key may name a lane of the firmware's own by now, and only
    // the bypass record is AmsState's to delete.
    store->reload_async(
        [token, connection, store](std::unordered_map<int, helix::ams::LaneDataRecord> records,
                                   const helix::ams::FirmwareCopies& /*copies*/) {
            token.defer("AmsState::delete_own_bypass_copy", [connection, store,
                                                             records = std::move(records)]() {
                AmsState& self = AmsState::instance();
                if (self.bypass_connection_generation_ != connection) {
                    return;
                }
                const auto found = helix::ams::find_bypass_record(records);
                if (!found.has_value() || found->first != kOwnBypassIndex) {
                    return;
                }
                store->adopt_read(records);
                store->clear_async(kOwnBypassIndex, [](bool ok, const std::string& err) {
                    if (!ok) {
                        spdlog::warn("{} deleting the moved record failed: {}", kBypassTag, err);
                    }
                });
            });
        });
}

void AmsState::reclaim_orphaned_bypass_record() {
    assert_main_thread();
    if (!bypass_store_ || api_ == nullptr || bypass_reclaim_done_ || registry_.count() > 0) {
        return;
    }
    bypass_reclaim_done_ = true;
    auto token = async_lifetime_.token();
    const uint64_t connection = bypass_connection_generation_;
    helix::ams::FilamentSlotOverrideStore* own = bypass_store_.get();
    own->reload_async([token, connection,
                       own](std::unordered_map<int, helix::ams::LaneDataRecord> mine,
                            const helix::ams::FirmwareCopies& /*copies*/) {
        token.defer("AmsState::reclaim_orphaned_bypass_record", [connection, own,
                                                                 mine = std::move(mine)]() {
            AmsState& self = AmsState::instance();
            if (self.bypass_connection_generation_ != connection || self.registry_.count() > 0 ||
                helix::ams::find_bypass_record(mine).has_value()) {
                return;
            }
            own->adopt_read(mine);
            // A plain read: the private copy is never written or deleted from
            // here. It is what survives when a returning system wipes lane_data
            // at its boot.
            for (const std::string& ns : AmsBackend::private_lane_record_namespaces()) {
                auto inner = self.async_lifetime_.token();
                self.api_->database_get_namespace(
                    ns,
                    [inner, connection, ns](const nlohmann::json& doc) {
                        inner.defer("AmsState::reclaim_orphaned_bypass_record_found", [connection,
                                                                                       ns, doc]() {
                            AmsState::instance().take_orphaned_bypass_record(connection, ns, doc);
                        });
                    },
                    [](const MoonrakerError&) {});
            }
        });
    });
}

void AmsState::take_orphaned_bypass_record(uint64_t connection, const std::string& ns,
                                           const nlohmann::json& doc) {
    assert_main_thread();
    if (bypass_connection_generation_ != connection || registry_.count() > 0 ||
        bypass_reclaim_taken_ || bypass_record_read_.has_value() || !doc.is_object()) {
        return;
    }
    const auto record = helix::ams::find_bypass_record(
        helix::ams::parse_namespace_document(doc, helix::ams::LaneKeyStyle::Lane, "bypass"));
    if (!record.has_value()) {
        return;
    }
    // One reclaim per connection: the first namespace that answers with a
    // record is taken.
    bypass_reclaim_taken_ = true;
    spdlog::info("{} no filament system holds the bypass record; copying {} from {}", kBypassTag,
                 record->second.material, ns);
    // Through the one writer, so a poll read already out cannot file over it.
    write_bypass_record(&record->second);
}

void AmsState::restart_unclaimed_toolhead_grace() {
    assert_main_thread();
    unclaimed_toolhead_gate_.reset();
    start_unclaimed_toolhead_grace();
}

void AmsState::start_unclaimed_toolhead_grace() {
    unclaimed_toolhead_grace_over_ = false;
    unclaimed_toolhead_grace_timer_.reset();
    if (!lv_is_initialized()) {
        return;
    }
    lv_timer_t* timer = lv_timer_create(
        [](lv_timer_t*) {
            AmsState& self = AmsState::instance();
            self.unclaimed_toolhead_grace_over_ = true;
            self.unclaimed_toolhead_grace_timer_.reset();
            if (AmsBackend* backend = self.get_backend()) {
                self.sync_unclaimed_toolhead(backend, *self.read_system_info());
            }
        },
        kUnclaimedToolheadGraceMs, nullptr);
    lv_timer_set_repeat_count(timer, 1);
    unclaimed_toolhead_grace_timer_.reset(timer);
}

helix::ams::UnclaimedToolheadReading AmsState::read_unclaimed_toolhead(AmsBackend* backend,
                                                                       const AmsSystemInfo& info) {
    helix::ams::UnclaimedToolheadReading reading;
    reading.settled = unclaimed_toolhead_grace_over_ && backend->lane_records_ready();
    reading.printing = job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
    reading.busy = backend->get_current_action() != AmsAction::IDLE;
    reading.filament_unclaimed = backend->toolhead_filament_unaccounted().value_or(false);
    reading.bypass_active = backend->is_bypass_active();
    reading.bypass_switchable = info.supports_bypass && !info.has_hardware_bypass_sensor;
    return reading;
}

void AmsState::sync_unclaimed_toolhead(AmsBackend* backend, const AmsSystemInfo& info) {
    assert_main_thread();
    switch (unclaimed_toolhead_gate_.observe(read_unclaimed_toolhead(backend, info))) {
    case helix::ams::UnclaimedToolheadVerdict::Open:
        spdlog::info("[AmsState] Filament at the toolhead and no lane loaded, bypass off: asking");
        helix::publish_ui_request({helix::UiRequestKind::OfferUnclaimedToolheadAsBypass});
        return;
    case helix::ams::UnclaimedToolheadVerdict::Dismiss:
        spdlog::info("[AmsState] The toolhead's filament is accounted for now: closing the prompt");
        helix::publish_ui_request({helix::UiRequestKind::DismissUnclaimedToolheadPrompt});
        return;
    case helix::ams::UnclaimedToolheadVerdict::None:
        return;
    }
}

bool AmsState::unclaimed_toolhead_now() {
    assert_main_thread();
    AmsBackend* backend = get_backend();
    if (backend == nullptr) {
        return false;
    }
    const helix::ams::UnclaimedToolheadReading r =
        read_unclaimed_toolhead(backend, *read_system_info());
    return !r.busy && !r.printing && helix::ams::unclaimed_toolhead_filament(r);
}

void AmsState::unclaimed_toolhead_prompt_closed() {
    assert_main_thread();
    unclaimed_toolhead_gate_.prompt_closed();
}

void AmsState::refresh_external_spool() {
    assert_main_thread();
    if (!initialized_) {
        return;
    }
    if (const auto info = get_external_spool_info()) {
        notify_external_spool_changed(*info);
        return;
    }
    // Force notification even when color was already 0 (e.g. previous spool was
    // black, RGB=0x000000) — observers read full spool info, not just the color.
    if (lv_subject_get_int(&external_spool_color_) == 0) {
        lv_subject_set_int(&external_spool_color_, 1);
    }
    lv_subject_set_int(&external_spool_color_, 0);
    lv_subject_set_string(&external_spool_material_, "");
    if (registry_.count() == 0) {
        sync_current_loaded_from_backend();
    }
}

void AmsState::persist_external_spool_identity() {
    assert_main_thread();
    const helix::ams::LaneSources sources = helix::ams::lane_sources(helix::ams::kBypassLaneId);
    std::optional<helix::ams::FilamentSlotOverride> record = bypass_record();
    if (!sources.spoolman.has_value() || !sources.record.has_value() || !record.has_value()) {
        return;
    }
    // The record read so far predates an edit still on its way, so amending it
    // would write that edit away.
    if (sources.pending.has_value()) {
        return;
    }
    std::unordered_map<int, helix::ams::FilamentSlotOverride> amended{{kOwnBypassIndex, *record}};
    if (!helix::ams::persist_override_external_identity(nullptr, amended, kOwnBypassIndex,
                                                        *sources.spoolman, kBypassTag)) {
        return;
    }
    write_bypass_record(&amended[kOwnBypassIndex]);
}

void AmsState::notify_external_spool_changed(const SlotInfo& info) {
    if (!initialized_) {
        return;
    }
    // Always notify observers — spool data (weight, name, etc.) may change
    // even when color stays the same
    int new_color = static_cast<int>(info.color_rgb);
    int old_color = lv_subject_get_int(&external_spool_color_);
    if (old_color == new_color) {
        // Force notification by toggling value
        lv_subject_set_int(&external_spool_color_, new_color ^ 1);
    }
    lv_subject_set_int(&external_spool_color_, new_color);
    // Material string reflector — copy_string only notifies on change, and
    // color observers re-read full spool info anyway, so no force-fire needed.
    lv_subject_set_string(&external_spool_material_, info.material.c_str());
    if (registry_.count() == 0) {
        sync_current_loaded_from_backend();
    }
}

void AmsState::clear_external_spool_info(helix::ams::PendingSettled done) {
    assert_main_thread();
    const std::optional<helix::ams::FilamentSlotOverride> held = bypass_record();
    // The record's absence has to reach the sources that described it, or
    // resolve() keeps returning the identity the clear just removed.
    helix::ams::reset_lane_to_machine_readings(helix::ams::kBypassLaneId);
    // The deletion is an edit on its way like any other: nothing of it shows, and its end is
    // the store's to report.
    const std::uint64_t filed_before = helix::ams::pending_filings(helix::ams::kBypassLaneId);
    helix::ams::Observation cleared(helix::ams::ObservationSource::Pending);
    cleared.material = std::string();
    helix::ams::file_pending(helix::ams::kBypassLaneId, cleared);
    write_bypass_record(nullptr);
    const auto ended =
        [held, generation = bypass_write_generation_, connection = bypass_connection_generation_,
         done = std::move(done)](helix::ams::PendingOutcome outcome, const std::string& reason) {
            AmsState& self = AmsState::instance();
            // A later write says what is there now, and another printer has a spool of its own.
            if (outcome != helix::ams::PendingOutcome::Echoed && held &&
                self.bypass_write_generation_ == generation &&
                self.bypass_connection_generation_ == connection) {
                if (self.bypass_record_holder() == nullptr) {
                    self.bypass_record_read_ = held;
                }
                helix::ams::file_bypass_record(&*held);
                self.refresh_external_spool();
            }
            if (done) {
                done(outcome, reason);
            }
        };
    helix::ams::await_pending(
        helix::ams::kBypassLaneId, filed_before,
        [token = async_lifetime_.token(), ended](helix::ams::PendingOutcome outcome,
                                                 const std::string& reason) {
            token.defer("AmsState::external_clear_ended",
                        [ended, outcome, reason]() { ended(outcome, reason); });
        });
    refresh_external_spool();
}

void AmsState::clear_external_spool(helix::ams::PendingSettled done) {
    assert_main_thread();
    const SlotInfo original = raw_external_spool_info().value_or(SlotInfo{});
    if (api_ && external_spool_feeds()) {
        clear_active_spool_if(get_external_spool_info().value_or(SlotInfo{}).spoolman_id);
    }
    invalidate_stale_external_identity(SlotInfo{});
    clear_external_spool_info(std::move(done));
    if (lane_edit_listener_) {
        lane_edit_listener_(helix::ams::kBypassSlotIndex, original, SlotInfo{},
                            SlotEditOrigin::User);
    }
}

void AmsState::apply_external_spool_store(const SlotInfo& info, SlotEditOrigin origin) {
    // Same emptiness predicate as the FilamentPanel completion arm.
    const SlotInfo original = raw_external_spool_info().value_or(SlotInfo{});
    // A spool that only lost its link is still there, also with no material to its name.
    const bool unlinked = has_tracked_spool(original) && info.has_filament_info();
    if (has_tracked_spool(info) || !info.material.empty() || unlinked) {
        store_external_spool_info(info);
        // The record is the edit; a meter count from before it no longer
        // describes the spool.
        if (info.remaining_weight_g != original.remaining_weight_g) {
            helix::ams::drop_lane_source(helix::ams::kBypassLaneId,
                                         helix::ams::ObservationSource::Metered);
        }
        notify_external_spool_changed(get_external_spool_info().value_or(info));
    } else {
        clear_external_spool_info();
    }
    if (lane_edit_listener_) {
        lane_edit_listener_(helix::ams::kBypassSlotIndex, original, info, origin);
    }
}

void AmsState::invalidate_stale_external_identity(const SlotInfo& info) {
    // A stale identity otherwise survives until a server 404.
    const int previous_id = get_external_spool_info().value_or(SlotInfo{}).spoolman_id;
    if (previous_id > 0 && previous_id != info.spoolman_id) {
        SpoolmanManager::invalidate_identity(previous_id);
    }
}

void AmsState::commit_external_spool_edit(const SlotInfo& info, SlotEditOrigin origin) {
    assert_main_thread();

    // Match the server active spool to what we are committing, only
    // while the external spool is what feeds: set it unless the printer keeps
    // its own assignment; an unlink clears the spool it unlinked.
    if (api_ && external_spool_feeds()) {
        const int previous_id = get_external_spool_info().value_or(SlotInfo{}).spoolman_id;
        if (info.spoolman_id > 0 &&
            helix_sets_active_spool_on_edit(get_backend(), /*external_spool=*/true)) {
            api_->spoolman().set_active_spool(
                info.spoolman_id, []() {},
                [](const MoonrakerError& err) {
                    spdlog::warn("[AmsState] Failed to set active spool: {}", err.message);
                });
        } else if (info.spoolman_id == 0) {
            // A manual entry (id=0, material set) over a linked spool takes
            // the server link back too: the UI no longer shows it in use.
            clear_active_spool_if(previous_id);
        }
    }

    invalidate_stale_external_identity(info);

    apply_external_spool_store(info, origin);
}

void AmsState::commit_external_spool_edit(const SlotInfo& info, std::function<void()> on_committed,
                                          std::function<void(const MoonrakerError& err)> on_error) {
    assert_main_thread();

    invalidate_stale_external_identity(info);

    const bool feeds = api_ && external_spool_feeds();
    if (feeds && info.spoolman_id > 0 &&
        helix_sets_active_spool_on_edit(get_backend(), /*external_spool=*/true)) {
        // Server-first: the store subset waits for the server round-trip. The
        // API callbacks fire on a background thread, so both the store write
        // and the caller's completion are marshalled to the main thread.
        api_->spoolman().set_active_spool(
            info.spoolman_id,
            [info, on_committed = std::move(on_committed)]() {
                helix::ui::queue_update("AmsState::commit_external_spool_edit",
                                        [info, on_committed]() {
                                            if (ams_state_detail::shutting_down()) {
                                                return;
                                            }
                                            AmsState::instance().apply_external_spool_store(info);
                                            if (on_committed) {
                                                on_committed();
                                            }
                                        });
            },
            [on_error = std::move(on_error)](const MoonrakerError& err) {
                helix::ui::queue_update("AmsState::commit_external_spool_edit", [on_error, err]() {
                    if (on_error) {
                        on_error(err);
                    }
                });
            });
        return;
    }

    // Manual entry, clear, a spool something else makes active, or one that is
    // not feeding: no server identity gates the store write. The clear arm
    // (replacing a linked spool with an empty record) still tells the server,
    // fire-and-forget, exactly like the sync commit.
    if (feeds && info.spoolman_id == 0) {
        clear_active_spool_if(get_external_spool_info().value_or(SlotInfo{}).spoolman_id);
    }

    apply_external_spool_store(info);
    if (on_committed) {
        on_committed();
    }
}
} // namespace helix
