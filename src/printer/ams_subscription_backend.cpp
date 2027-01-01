// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_subscription_backend.h"

#include "ams_unit_link.h"
#include "filament_op_dispatch.h"
#include "filament_variants.h"
#include "json_utils.h"
#include "lane_apply.h"
#include "lane_source_store.h"
#include "lane_translation.h"
#include "moonraker_error.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "toolhead_homing.h"

#include <chrono>
#include <utility>

#include "hv/json.hpp"

namespace helix {

AmsSubscriptionBackend::AmsSubscriptionBackend(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
    : api_(api), client_(client) {
    system_info_.version = "unknown";
    system_info_.current_tool = -1;
    system_info_.current_slot = -1;
    system_info_.filament_loaded = false;
    system_info_.action = AmsAction::IDLE;
    system_info_.total_slots = 0;
}

AmsSubscriptionBackend::~AmsSubscriptionBackend() {
    {
        std::lock_guard<std::mutex> lock(debounce_cancel_->mutex);
        debounce_cancel_->cancelled = true;
    }
    debounce_cancel_->cv.notify_all();
    lane_record_poll_.reset();
    held_clear_timer_.reset();
    // Not unsubscribed: the MoonrakerClient may be gone already.
    subscription_.release();
}

bool AmsSubscriptionBackend::debounce_wait(const std::shared_ptr<DebounceCancel>& cancel,
                                           std::chrono::milliseconds window) {
    std::unique_lock<std::mutex> lock(cancel->mutex);
    return !cancel->cv.wait_for(lock, window, [&cancel] { return cancel->cancelled; });
}

AmsError AmsSubscriptionBackend::start() {
    bool should_emit = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);

        if (running_) {
            return AmsErrorHelper::success();
        }

        if (!client_) {
            spdlog::error("{} Cannot start: MoonrakerClient is null", backend_log_tag());
            return AmsErrorHelper::not_connected("MoonrakerClient not provided");
        }

        if (!api_) {
            spdlog::error("{} Cannot start: IMoonrakerAPI is null", backend_log_tag());
            return AmsErrorHelper::not_connected("IMoonrakerAPI not provided");
        }

        auto extra_check = additional_start_checks();
        if (!extra_check.success()) {
            return extra_check;
        }

        helix::SubscriptionId id =
            client_->register_notify_frame([this, token = lifetime_.token(), clock = local_clock_](
                                               const NotificationPtr& notification) {
                // Every frame goes to the main thread. The arrival is stamped here: the main thread
                // may run it seconds later, and the reactor clock is measured from it. The clock is
                // the callback's own copy, since `this` may be gone.
                const auto arrived = clock();
                token.defer("AmsSubscriptionBackend::notify_update",
                            [this, notification, arrived]() {
                                handle_status_update(*notification, arrived);
                            });
            });

        if (id == helix::kInvalidSubscriptionId) {
            spdlog::error("{} Failed to register for status updates", backend_log_tag());
            return AmsErrorHelper::not_connected("Failed to subscribe to Moonraker updates");
        }

        subscription_ = SubscriptionGuard(client_, id);
        running_ = true;
        spdlog::debug("{} Backend started, subscription ID: {}", backend_log_tag(), id);
        should_emit = true;
    }

    if (should_emit) {
        emit_event(EVENT_STATE_CHANGED);
    }

    on_started();
    if (lv_is_initialized()) {
        lane_record_poll_.reset(lv_timer_create(
            [](lv_timer_t* timer) {
                static_cast<AmsSubscriptionBackend*>(lv_timer_get_user_data(timer))
                    ->poll_lane_records();
            },
            static_cast<uint32_t>(std::chrono::milliseconds(kLaneRecordPollPeriod).count()), this));
    }

    return AmsErrorHelper::success();
}

SlotInfo AmsSubscriptionBackend::get_slot_info(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const SlotInfo* slot = slot_info_locked(slot_index);
    return slot ? *slot : SlotInfo{};
}

void AmsSubscriptionBackend::handle_status_update(const nlohmann::json& notification) {
    handle_status_update(notification, local_clock_());
}

void AmsSubscriptionBackend::handle_status_update(
    const nlohmann::json& notification, helix::ReactorClock::LocalClock::time_point arrived) {
    auto params = notification.find("params");
    if (params == notification.end() || !params->is_array() || params->empty() ||
        !(*params)[0].is_object()) {
        return;
    }
    status_eventtime_ =
        params->size() > 1 && (*params)[1].is_number() ? (*params)[1].get<double>() : 0.0;
    bool tags_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        reactor_clock_.observe(status_eventtime_, arrived);
        tags_changed = lane_tags_.apply((*params)[0]);
        if (tags_changed) {
            for (const auto& [source, tags] : lane_tags_.sources()) {
                for (const auto& [lane, tag] : tags.lanes) {
                    spdlog::debug("{} {}: lane {} tag {} uid '{}'", backend_log_tag(), source, lane,
                                  tag.present ? "present" : "absent", tag.uid);
                }
            }
        }
    }
    // A subscription refresh answers with whole objects. The discovery replay is marked
    // cached and is stripped, so discovery hands the unstripped snapshot in itself.
    if (helix::json_util::safe_bool(notification, helix::kWholeObjectsMarker) &&
        !helix::json_util::safe_bool(notification, helix::kCachedSnapshotMarker)) {
        drop_unstated_switchers((*params)[0]);
    }
    handle_status((*params)[0]);
    if (tags_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

bool AmsSubscriptionBackend::component_switches_active_spool() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return lane_tags_.switches_active_spool();
}

void AmsSubscriptionBackend::retain_switchers(const std::vector<std::string>& printer_objects) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = lane_tags_.retain_switchers(printer_objects);
    }
    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsSubscriptionBackend::drop_unstated_switchers(const nlohmann::json& whole_status) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        changed = lane_tags_.drop_unstated_switchers(whole_status);
    }
    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

std::optional<helix::lane_tags::LaneTag> AmsSubscriptionBackend::lane_tag(int slot_index) const {
    const std::string lane = tag_lane_name(slot_index);
    if (lane.empty()) {
        return std::nullopt;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    return lane_tags_.lane(lane);
}

void AmsSubscriptionBackend::stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_) {
            return;
        }
        on_stopping();
        subscription_.reset();
        lane_record_poll_.reset();
        held_clear_timer_.reset();
        // A read still out settles nothing. The next start gives each its delay again.
        for (auto& [slot, held] : held_clears_) {
            held.due = std::chrono::steady_clock::time_point::max();
        }
        running_ = false;
        spdlog::info("{} Backend stopped", backend_log_tag());
    }
    on_stopped();
}

void AmsSubscriptionBackend::note_local_link_dropped_locked(int slot_index) {
    const auto it = overrides_.find(slot_index);
    if (it != overrides_.end() && it->second.local_spool_id > 0) {
        note_dropped_local_link(slot_index, it->second.local_spool_id);
    }
}

void AmsSubscriptionBackend::clear_override_locked(int slot_index, SlotInfo* slot,
                                                   helix::ams::WriteCause cause) {
    note_local_link_dropped_locked(slot_index);
    edit_awaiting_echo_.erase(slot_index);
    held_clears_.erase(slot_index);
    // A record saying the lane is unset over the firmware's stand-in stays: deleted, it would bring
    // the stand-in back as the lane's filament.
    std::optional<helix::ams::FilamentSlotOverride::FirmwarePair> unset_over;
    if (const auto held = overrides_.find(slot_index); held != overrides_.end()) {
        unset_over = held->second.cleared_over;
    }
    const bool had_record = overrides_.erase(slot_index) != 0;
    // Makes the next read count as a change, so a clear that did not land shows the record it left.
    lane_wire_seen_.erase(slot_index);
    helix::ams::reset_lane_to_machine_readings(lane_id(slot_index));

    if (slot) {
        helix::ams::blank_slot_filament(*slot, kept_on_clear());
    }

    if (unset_over) {
        helix::ams::FilamentSlotOverride& kept = overrides_[slot_index];
        kept.cleared_over = unset_over;
        if (override_store_) {
            helix::ams::save_override_async(override_store_.get(), slot_index, kept,
                                            backend_log_tag(), "Clear", lane_id(slot_index));
        }
    } else if (override_store_ && (had_record || cause == helix::ams::WriteCause::User)) {
        // The answer can come after the backend is gone.
        const std::string tag = backend_log_tag();
        override_store_->clear_async(
            slot_index,
            [tag, slot_index](bool ok, std::string err) {
                if (!ok) {
                    spdlog::warn("{} clear_async failed for slot {}: {}", tag, slot_index, err);
                }
            },
            cause);
    }
    if (cause == helix::ams::WriteCause::Reading) {
        on_spool_replaced_locked(slot_index);
    }
}

bool AmsSubscriptionBackend::clear_after_reread_locked(int slot_index, SlotInfo& slot) {
    if (!override_store_) {
        clear_override_locked(slot_index, &slot, helix::ams::WriteCause::Reading);
        after_override_cleared_locked(slot_index, slot);
        return true;
    }
    const auto record = overrides_.find(slot_index);
    if (record == overrides_.end()) {
        return false;
    }
    // A second change starts over from the record as last read: that is what a client still
    // to save this change would rewrite.
    held_clears_.insert_or_assign(
        slot_index, HeldClear{local_clock_() + kHeldClearDelay, record->second, slot});
    arm_held_clear_timer_locked();
    return false;
}

void AmsSubscriptionBackend::arm_held_clear_timer_locked() {
    if (!lv_is_initialized()) {
        return;
    }
    // A little over, so the read goes out past the due time. The poll takes any this one misses.
    held_clear_timer_.reset(lv_timer_create(
        [](lv_timer_t* timer) {
            auto* self = static_cast<AmsSubscriptionBackend*>(lv_timer_get_user_data(timer));
            self->held_clear_timer_.reset();
            self->refresh_lane_records();
        },
        static_cast<uint32_t>(kHeldClearDelay.count()) + 100, this));
    lv_timer_set_repeat_count(held_clear_timer_.get(), 1);
}

namespace {
/// Whether @p now names another filament than @p before did. The spool link and the weights are
/// left out: a meter or a runout moves them with no edit.
bool restated(const helix::ams::FilamentSlotOverride& before,
              const helix::ams::FilamentSlotOverride& now) {
    return before.color_set != now.color_set || before.color_rgb != now.color_rgb ||
           before.material != now.material || before.brand != now.brand ||
           before.product_name != now.product_name || before.catalog_id != now.catalog_id;
}
} // namespace

void AmsSubscriptionBackend::settle_held_clears() {
    std::vector<int> cleared;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<int> due;
        for (const auto& [slot, held] : held_clears_) {
            // An edit of ours the printer has yet to answer decides first: saved, it ends the hold.
            if (held.due <= lane_read_sent_ && held_saves_.count(slot) == 0) {
                due.push_back(slot);
            }
        }
        for (const int slot_index : due) {
            const auto record = overrides_.find(slot_index);
            if (record != overrides_.end() &&
                restated(held_clears_.at(slot_index).before, record->second)) {
                spdlog::info("{} Slot {} changed by another client's edit, its record stays",
                             backend_log_tag(), slot_index);
                held_clears_.erase(slot_index);
                continue;
            }
            // No record: another HelixScreen saw the same swap and cleared it first.
            spdlog::info("{} Slot {} holds another spool, clearing its record", backend_log_tag(),
                         slot_index);
            SlotInfo* slot = identity_slot_locked(slot_index);
            if (slot) {
                slot->assign_filament_fields(held_clears_.at(slot_index).read);
            }
            clear_override_locked(slot_index, slot, helix::ams::WriteCause::Reading);
            if (slot) {
                after_override_cleared_locked(slot_index, *slot);
            }
            cleared.push_back(slot_index);
        }
    }
    for (const int slot_index : cleared) {
        repaint_slot_from_lane(slot_index);
        emit_event(kEventSlotChanged, std::to_string(slot_index));
    }
}

void AmsSubscriptionBackend::bind_fingerprints_locked(helix::ams::SlotFingerprintTracker& tracker) {
    helix::ams::bind_fingerprint_persistence(
        tracker, override_store_, overrides_,
        [this](int slot_index) { return clear_held_locked(slot_index); });
}

void AmsSubscriptionBackend::release_subscriptions() {
    subscription_.release();
}

bool AmsSubscriptionBackend::is_running() const {
    return running_;
}

void AmsSubscriptionBackend::request_resync() {
    refresh_lane_records();
}

void AmsSubscriptionBackend::reread_lane_records() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane_wire_seen_.clear();
        lane_records_unread_ = true;
    }
    refresh_lane_records();
}

void AmsSubscriptionBackend::schedule_lane_refresh() {
    lifetime_.token().defer("AmsSubscriptionBackend::schedule_lane_refresh",
                            [this]() { refresh_lane_records(); });
}

void AmsSubscriptionBackend::open_lane_record_store(std::string backend_id, std::string ns) {
    if (!api_) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        override_store_ = std::make_unique<helix::ams::FilamentSlotOverrideStore>(
            api_, std::move(backend_id), helix::ams::lane_key_style_for(get_type()), std::move(ns));
        override_store_->set_on_written([this, token = lifetime_.token()]() {
            token.defer("AmsSubscriptionBackend::refresh_after_write",
                        [this]() { refresh_lane_records(); });
        });
        override_store_->set_on_write_failed([this, token = lifetime_.token()](int slot_index) {
            token.defer("AmsSubscriptionBackend::repaint_after_failed_write", [this, slot_index]() {
                repaint_slot_from_lane(slot_index);
                emit_event(kEventSlotChanged, std::to_string(slot_index));
                refresh_lane_records();
            });
        });
        override_store_->require_read_before_write();
        configure_lane_record_store_locked(*override_store_);
        overrides_.clear();
        lane_wire_seen_.clear();
        lane_records_unread_ = true;
        for (auto& [slot, held] : held_clears_) {
            held.due = local_clock_() + kHeldClearDelay;
        }
        if (!held_clears_.empty()) {
            arm_held_clear_timer_locked();
        }
    }
    firmware_copies_due_ = false;
    refresh_lane_records();
}

void AmsSubscriptionBackend::refresh_lane_records() {
    helix::ams::FilamentSlotOverrideStore* store = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        store = override_store_.get();
    }
    if (store == nullptr) {
        return;
    }
    refresh_backend_keys(*store);
    if (refresh_in_flight_) {
        refresh_again_ = true;
        return;
    }
    refresh_in_flight_ = true;
    lane_read_sent_ = local_clock_();
    auto token = lifetime_.token();
    const auto ticket = store->read_ticket();
    store->reload_async(
        [this, token, store, ticket](std::unordered_map<int, helix::ams::LaneDataRecord> records,
                                     helix::ams::FirmwareCopies copies) {
            token.defer("AmsSubscriptionBackend::adopt_lane_records",
                        [this, store, ticket, records = std::move(records),
                         copies = std::move(copies)]() mutable {
                            adopt_lane_records(store, ticket, std::move(records), copies);
                        });
        },
        [this, token, store]() {
            token.defer("AmsSubscriptionBackend::lane_records_unread", [this, store]() {
                refresh_in_flight_ = false;
                bool current = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    current = override_store_.get() == store;
                }
                // The failed read was the replaced store's; the new one's may be waiting on it.
                if (!current && refresh_again_) {
                    refresh_again_ = false;
                    refresh_lane_records();
                    return;
                }
                spdlog::debug("{} lane records not read; the next poll retries", backend_log_tag());
                refresh_again_ = false;
            });
        });
}

void AmsSubscriptionBackend::adopt_lane_records(
    helix::ams::FilamentSlotOverrideStore* store,
    helix::ams::FilamentSlotOverrideStore::ReadTicket ticket,
    std::unordered_map<int, helix::ams::LaneDataRecord> records,
    const helix::ams::FirmwareCopies& copies) {
    refresh_in_flight_ = false;
    bool changed = false;
    bool discarded = false;
    std::unordered_map<int, nlohmann::json> previous;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (override_store_.get() != store) {
            // A reconnect replaced the store while this read was out.
            discarded = true;
        } else if (!store->read_still_current(ticket)) {
            // A write of ours crossed this read, which may hold the record it replaced: adopted,
            // the next writer of a whole record would bring that back. A write still out reads
            // again when it lands.
            discarded = true;
            if (!store->write_in_flight()) {
                refresh_again_ = true;
            }
        }
    }
    if (discarded) {
        if (refresh_again_) {
            refresh_again_ = false;
            refresh_lane_records();
        }
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (override_store_.get() != store) {
            return;
        }
        store->adopt_read(records);
        // The read holds the record from before an edit whose save is still held.
        const auto awaits_save = [this](int slot) {
            const auto held = held_saves_.find(slot);
            return held != held_saves_.end() && held->second.due;
        };
        for (auto it = overrides_.begin(); it != overrides_.end();) {
            it = awaits_save(it->first) ? std::next(it) : overrides_.erase(it);
        }
        for (const auto& [slot, entry] : records) {
            if (!awaits_save(slot)) {
                overrides_[slot] = entry.record;
            }
        }
        previous = std::move(lane_wire_seen_);
        lane_wire_seen_.clear();
        for (const auto& [slot, entry] : records) {
            lane_wire_seen_[slot] = entry.wire;
        }
        changed = lane_records_unread_ || previous != lane_wire_seen_;
        lane_records_unread_ = false;
        ++lane_record_reads_;
        on_lane_records_read_locked();
    }

    // Each read is filed whole, so what another client rewrote shows and a pending edit it echoes
    // ends. The bypass record is no slot's; the primary backend holds it.
    const bool file_records = lane_records_describe_slots();
    for (const auto& [slot, entry] : records) {
        if (!file_records || entry.record.external_mirror) {
            continue;
        }
        const helix::ams::LaneId lane = lane_id(slot);
        const bool had_pending = helix::ams::lane_sources(lane).pending.has_value();
        helix::ams::Observation record = helix::ams::record_observation(entry.record);
        drop_firmware_held_fields(record);
        reconcile_firmware_for_record(slot, record);
        helix::ams::ingest(lane, record);
        changed = changed || had_pending != helix::ams::lane_sources(lane).pending.has_value();
    }
    for (const auto& [slot, wire] : previous) {
        if (records.count(slot) == 0) {
            helix::ams::drop_lane_source(lane_id(slot), helix::ams::ObservationSource::Record);
        }
    }
    if (backend_index() == 0) {
        const auto bypass = helix::ams::find_bypass_record(records);
        const bool had_pending =
            helix::ams::lane_sources(helix::ams::kBypassLaneId).pending.has_value();
        helix::ams::file_bypass_record(bypass ? &bypass->second : nullptr);
        changed =
            changed ||
            had_pending != helix::ams::lane_sources(helix::ams::kBypassLaneId).pending.has_value();
    }

    settle_held_clears();

    if (changed) {
        spdlog::debug("{} lane records read: {} record(s)", backend_log_tag(), records.size());
        int bound = 0;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            bound = slot_index_bound_locked();
        }
        for (int slot = 0; slot < bound; ++slot) {
            repaint_slot_from_lane(slot);
        }
        emit_event(EVENT_STATE_CHANGED);
    }
    if (std::exchange(firmware_copies_due_, false)) {
        sync_firmware_copies(*store, copies);
    }
    if (refresh_again_) {
        refresh_again_ = false;
        refresh_lane_records();
    }
}

void AmsSubscriptionBackend::sync_firmware_copies(helix::ams::FilamentSlotOverrideStore& store,
                                                  const helix::ams::FirmwareCopies& copies) {
    if (!publishes_firmware_copies() || store.holds_extras_only()) {
        return;
    }
    int bound = 0;
    bool no_slots = false;
    std::vector<int> gone; // copies of slots the firmware no longer has
    std::vector<std::pair<int, helix::ams::Observation>> unedited; // what the firmware states
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bound = slot_index_bound_locked();
        no_slots = firmware_states_no_slots_locked();
        // An eject can leave a record that states nothing, which is no edit.
        const auto edited = [this](int slot) {
            const auto held = overrides_.find(slot);
            const auto wire = lane_wire_seen_.find(slot);
            return held != overrides_.end() &&
                   (wire == lane_wire_seen_.end() ||
                    !helix::ams::is_blank_own_record(wire->second, held->second));
        };
        for (const auto& [slot, wire] : copies) {
            // A delete goes to the key of the slot's own record where it has one.
            if (slot >= bound && !edited(slot)) {
                gone.push_back(slot);
            }
        }
        for (int slot = 0; slot < bound; ++slot) {
            // A gap in the unit chain has not said what its slots hold.
            if (edited(slot) || system_info_.slot_absent(slot)) {
                continue;
            }
            if (auto stated = firmware_identity_locked(slot)) {
                unedited.emplace_back(slot, std::move(*stated));
            }
        }
    }
    if (bound == 0 && !no_slots) {
        return;
    }
    const std::string tag = backend_log_tag();
    const auto withdraw = [&](int slot) {
        if (copies.count(slot) != 0) {
            store.clear_async(slot, [tag, slot](bool ok, const std::string& err) {
                if (!ok) {
                    spdlog::warn("{} firmware copy delete failed for slot {}: {}", tag, slot, err);
                }
            });
        }
    };
    for (const int slot : gone) {
        withdraw(slot);
    }
    for (const auto& [slot, stated] : unedited) {
        const helix::ams::LaneSources sources = helix::ams::lane_sources(lane_id(slot));
        if (sources.pending || !sources.sensed || !sources.sensed->present) {
            continue;
        }
        const std::string material = stated.material.value_or(std::string{});
        if (!*sources.sensed->present || filament::is_placeholder_type(material)) {
            withdraw(slot);
            continue;
        }
        const auto copy = helix::ams::firmware_copy_record(material, stated.color_rgb);
        // Only what the firmware states decides a rewrite: two HelixScreen versions that derive
        // temperatures and ids differently would otherwise rewrite each other's copy at every poll.
        const nlohmann::json wanted = helix::ams::to_lane_data_record(slot, copy);
        const auto held = copies.find(slot);
        const auto same = [&](const char* key) {
            return helix::json_util::safe_string(held->second, key) ==
                   helix::json_util::safe_string(wanted, key);
        };
        if (held == copies.end() || !same("filament_type") || !same("color")) {
            helix::ams::save_override_async(&store, slot, copy, tag, "Firmware copy");
        }
    }
}

bool AmsSubscriptionBackend::stores_multi_color() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return override_store_ != nullptr && !override_store_->holds_extras_only();
}

void AmsSubscriptionBackend::narrow_edit_to_echoes(helix::ams::Observation& edit) const {
    if (!lane_records_private()) {
        return;
    }
    edit.multi_color_hexes.reset();
    edit.color_mode.reset();
    if (!firmware_states_translucency()) {
        edit.translucent.reset();
    }
}

bool AmsSubscriptionBackend::lane_records_private() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return override_store_ != nullptr && override_store_->holds_extras_only();
}

std::optional<helix::ams::FilamentSlotOverride> AmsSubscriptionBackend::bypass_record() const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (const auto& [slot, record] : overrides_) {
        if (record.external_mirror) {
            return record;
        }
    }
    return std::nullopt;
}

void AmsSubscriptionBackend::publish_external_spool_lane(
    const helix::ams::FilamentSlotOverride* record) {
    helix::ams::FilamentSlotOverrideStore* store = nullptr;
    int index = -1;
    int stale = -1;
    bool slot_record_there = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        store = override_store_.get();
        index = bypass_lane_index_locked();
        for (const auto& [slot, held] : overrides_) {
            if (held.external_mirror && slot != index) {
                stale = slot;
            } else if (!held.external_mirror && slot == index) {
                slot_record_there = true;
            }
        }
    }
    // A record without a writer past the lanes is an old bypass record of ours.
    if (slot_record_there && index >= 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto wire = lane_wire_seen_.find(index);
        const bool legacy = wire == lane_wire_seen_.end() ||
                            helix::json_util::safe_string(wire->second, "writer").empty();
        slot_record_there = !legacy || index < slot_index_bound_locked();
    }
    const std::string tag = backend_log_tag();
    const auto refuse = [&tag](const std::string& why) {
        spdlog::warn("{} bypass spool record not written: {}", tag, why);
        helix::ams::withdraw_pending(helix::ams::kBypassLaneId, why);
    };
    if (store == nullptr || index < 0) {
        refuse("the lane records are not open");
        return;
    }
    // A Fork CFS numbers its external slot after the boxes it sees, so the index can name a bay
    // whose box is off the bus. That bay's record stays.
    if (slot_record_there) {
        refuse(fmt::format("lane {} holds a slot's record", index));
        return;
    }
    if (stale >= 0) {
        store->clear_async(stale, [tag, stale](bool ok, const std::string& err) {
            if (!ok) {
                spdlog::warn("{} deleting the bypass record at lane {} failed: {}", tag, stale,
                             err);
            }
        });
    }
    if (record != nullptr) {
        helix::ams::save_override_async(store, index, *record, tag, "Bypass spool",
                                        helix::ams::kBypassLaneId);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (auto it = overrides_.find(index);
            it != overrides_.end() && it->second.external_mirror) {
            overrides_.erase(it);
        }
    }
    helix::ams::clear_override_async(store, index, tag, "Bypass spool", helix::ams::kBypassLaneId);
}

void AmsSubscriptionBackend::poll_lane_records() {
    int bound = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bound = slot_index_bound_locked();
    }
    std::vector<helix::ams::LaneId> lanes;
    lanes.reserve(static_cast<std::size_t>(bound));
    for (int slot = 0; slot < bound; ++slot) {
        lanes.push_back(lane_id(slot));
    }
    // Only this backend's lanes: only it repaints them.
    if (!helix::ams::expire_pending(std::chrono::steady_clock::now(), lanes).empty()) {
        for (int slot = 0; slot < bound; ++slot) {
            repaint_slot_from_lane(slot);
        }
        emit_event(EVENT_STATE_CHANGED);
    }
    firmware_copies_due_ = true;
    refresh_lane_records();
}

void AmsSubscriptionBackend::persist_override(int slot_index, const char* noun) {
    helix::ams::FilamentSlotOverrideStore* store = nullptr;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        store = override_store_.get();
    }
    helix::ams::persist_staged_override(store, mutex_, overrides_, slot_index, backend_log_tag(),
                                        noun, lane_id(slot_index));
}

void AmsSubscriptionBackend::save_edited_record_locked(
    int slot_index, const helix::ams::FilamentSlotOverride& record) {
    if (const auto held = held_saves_.find(slot_index); held != held_saves_.end()) {
        held->second.due = true;
        return;
    }
    held_clears_.erase(slot_index);
    if (override_store_) {
        helix::ams::save_override_async(override_store_.get(), slot_index, record,
                                        backend_log_tag(), "Override", lane_id(slot_index));
    }
}

void AmsSubscriptionBackend::hold_record_save_locked(int slot_index) {
    if (override_store_ && !override_store_->holds_extras_only()) {
        ++held_saves_[slot_index].unanswered;
    }
}

void AmsSubscriptionBackend::answer_record_save(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto held = held_saves_.find(slot_index);
    if (held == held_saves_.end() || --held->second.unanswered > 0) {
        return;
    }
    const bool due = held->second.due;
    held_saves_.erase(held);
    if (const auto record = overrides_.find(slot_index); due && record != overrides_.end()) {
        save_edited_record_locked(slot_index, record->second);
    }
}

void AmsSubscriptionBackend::persist_user_record_locked(int slot_index, const SlotInfo& info) {
    persist_user_record_locked(slot_index, info, info.material);
}

void AmsSubscriptionBackend::persist_user_record_locked(int slot_index, const SlotInfo& info,
                                                        const std::string& material) {
    const helix::ams::FilamentSlotOverride& staged =
        helix::ams::stage_user_override(overrides_, slot_index, info, material);
    save_edited_record_locked(slot_index, staged);
}

void AmsSubscriptionBackend::persist_record_beside_firmware_locked(int slot_index,
                                                                   const SlotInfo& info) {
    const auto prior = overrides_.find(slot_index);
    const bool had_prior = prior != overrides_.end();
    const uint32_t color = had_prior ? prior->second.color_rgb : 0;
    const bool color_set = had_prior && prior->second.color_set;
    const std::string material = had_prior ? prior->second.material : std::string{};
    // Kept until the firmware echoes it only where the firmware states one.
    const std::optional<bool> translucent = !firmware_states_translucency()
                                                ? std::optional<bool>(info.translucent)
                                            : had_prior ? prior->second.translucent
                                                        : std::optional<bool>{};

    // The echo of a new color carries no color list, and no alpha where the firmware states none.
    // The mirror clears both on a color it does not know for an echo.
    if (helix::ams::is_declarable_color(info.color_rgb) &&
        (!color_set || (color & 0xFFFFFFu) != (info.color_rgb & 0xFFFFFFu))) {
        EditAwaitingEcho awaiting;
        awaiting.color_rgb = info.color_rgb & 0xFFFFFFu;
        awaiting.deadline = std::chrono::steady_clock::now() + helix::ams::kPendingWriteTimeout;
        if (!firmware_states_translucency()) {
            awaiting.translucent = info.translucent;
        }
        edit_awaiting_echo_[slot_index] = std::move(awaiting);
    } else {
        edit_awaiting_echo_.erase(slot_index);
    }

    helix::ams::FilamentSlotOverride& staged =
        helix::ams::stage_user_override(overrides_, slot_index, info);
    if (const auto awaiting = edit_awaiting_echo_.find(slot_index);
        awaiting != edit_awaiting_echo_.end()) {
        awaiting->second.multi_color_hexes = staged.multi_color_hexes;
        awaiting->second.color_mode = staged.color_mode;
    }
    staged.color_rgb = color;
    staged.color_set = color_set;
    staged.translucent = translucent;
    staged.material = material;
    held_clears_.erase(slot_index);
    // At once: what it states is not the printer's to refuse.
    if (override_store_) {
        helix::ams::save_override_async(override_store_.get(), slot_index, staged,
                                        backend_log_tag(), "Override", lane_id(slot_index));
    }
}

void AmsSubscriptionBackend::lane_emptied(int slot_index, bool keep_identity) {
    std::lock_guard<std::mutex> lock(mutex_);
    edit_awaiting_echo_.erase(slot_index);
    const auto it = overrides_.find(slot_index);
    if (it == overrides_.end()) {
        return;
    }
    if (!keep_identity) {
        held_clears_.erase(slot_index);
        // An empty lane keeps its record, with nothing known (Lane Status Surface).
        note_local_link_dropped_locked(slot_index);
        helix::ams::FilamentSlotOverride emptied;
        emptied.fingerprint = it->second.fingerprint;
        // What a Clear hid stays hidden, or the firmware's next statement of it would read as the
        // lane's filament.
        emptied.cleared_over = it->second.cleared_over;
        it->second = emptied;
        helix::ams::reset_lane_to_machine_readings(lane_id(slot_index));
        if (SlotInfo* slot = cached_slot_locked(slot_index)) {
            helix::ams::blank_slot_filament(*slot, kept_on_clear());
        }
        on_spool_replaced_locked(slot_index);
    }
    it->second.loaded = false;
    if (override_store_) {
        helix::ams::save_override_async(override_store_.get(), slot_index, it->second,
                                        backend_log_tag(), "eject", helix::ams::kInvalidLaneId,
                                        helix::ams::WriteCause::Reading);
    }
}

void AmsSubscriptionBackend::forget_edit_awaiting_echo(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    edit_awaiting_echo_.erase(slot_index);
}

bool AmsSubscriptionBackend::mirror_firmware_identity_locked(int slot_index, uint32_t color,
                                                             const std::string& material,
                                                             std::optional<bool> translucent) {
    // A save into another writer's record would be refused at every frame. A private store keeps
    // neither color nor material.
    if (lane_records_unread_ || clear_held_locked(slot_index) ||
        (override_store_ && (override_store_->written_by_another(slot_index) ||
                             override_store_->holds_extras_only()))) {
        return false;
    }
    bool edit_echo = false;
    if (const auto awaiting = edit_awaiting_echo_.find(slot_index);
        awaiting != edit_awaiting_echo_.end() &&
        awaiting->second.color_rgb == (color & 0xFFFFFFu) &&
        std::chrono::steady_clock::now() < awaiting->second.deadline) {
        const auto record = overrides_.find(slot_index);
        edit_echo = record == overrides_.end() || !record->second.color_set ||
                    (record->second.color_rgb & 0xFFFFFFu) != (color & 0xFFFFFFu);
        if (edit_echo) {
            if (!translucent) {
                translucent = awaiting->second.translucent;
            }
            if (!awaiting->second.multi_color_hexes.empty()) {
                helix::ams::FilamentSlotOverride& ovr = overrides_[slot_index];
                ovr.multi_color_hexes = awaiting->second.multi_color_hexes;
                ovr.color_mode = awaiting->second.color_mode;
                ovr.colors_stated = true;
            }
            edit_awaiting_echo_.erase(awaiting);
        }
    }
    return helix::ams::mirror_firmware_to_lane_data(
        override_store_.get(), overrides_, slot_index, color, material,
        /*slot_has_filament=*/true, helix::ams::MirrorPolicy::OverwriteAlways, backend_log_tag(),
        translucent, /*keeps_color_list=*/edit_echo);
}

void AmsSubscriptionBackend::restate_pending_as_stored(int slot_index,
                                                       std::optional<uint32_t> color,
                                                       const std::string& material,
                                                       std::optional<float> remaining_weight_g,
                                                       std::optional<float> total_weight_g) {
    if (color) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto awaiting = edit_awaiting_echo_.find(slot_index);
            awaiting != edit_awaiting_echo_.end()) {
            awaiting->second.color_rgb = *color & 0xFFFFFFu;
        }
    }
    const helix::ams::LaneId lane = lane_id(slot_index);
    const auto pending = helix::ams::lane_sources(lane).pending;
    if (!pending.has_value()) {
        return;
    }
    helix::ams::Observation stored(helix::ams::ObservationSource::Pending);
    if (color && pending->color_rgb && (*pending->color_rgb & 0xFFFFFFu) != (*color & 0xFFFFFFu)) {
        stored.color_rgb = *color;
    }
    if (!material.empty() && pending->material && *pending->material != material) {
        stored.material = material;
    }
    if (remaining_weight_g && pending->remaining_weight_g &&
        *pending->remaining_weight_g != *remaining_weight_g) {
        stored.remaining_weight_g = *remaining_weight_g;
    }
    if (total_weight_g && pending->total_weight_g && *pending->total_weight_g != *total_weight_g) {
        stored.total_weight_g = *total_weight_g;
    }
    if (stored.color_rgb || stored.material || stored.remaining_weight_g || stored.total_weight_g) {
        helix::ams::file_pending(lane, stored);
    }
}

void AmsSubscriptionBackend::update_slot_weight_impl(int slot_index, float remaining_weight_g,
                                                     float total_weight_g, bool persist) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        SlotInfo* live = cached_slot_locked(slot_index);
        if (live == nullptr) {
            live = system_info_.get_slot_global(slot_index);
        }
        if (live == nullptr) {
            return;
        }
        live->remaining_weight_g = remaining_weight_g;
        if (total_weight_g >= 0.0f) {
            live->total_weight_g = total_weight_g;
        }
    }
    if (persist) {
        persist_slot_weight(slot_index, remaining_weight_g, total_weight_g);
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

void AmsSubscriptionBackend::put_record_back_locked(
    int slot_index, const std::optional<helix::ams::FilamentSlotOverride>& record) {
    const helix::ams::LaneId lane = lane_id(slot_index);
    if (const auto held = held_saves_.find(slot_index); held != held_saves_.end()) {
        held->second.due = false; // saved here
    }
    if (record) {
        overrides_[slot_index] = *record;
        if (override_store_) {
            helix::ams::save_override_async(override_store_.get(), slot_index, *record,
                                            backend_log_tag(), "Undone edit", lane);
        }
    } else {
        overrides_.erase(slot_index);
        if (override_store_) {
            helix::ams::clear_override_async(override_store_.get(), slot_index, backend_log_tag(),
                                             "Undone edit", lane);
        }
    }
}

void AmsSubscriptionBackend::persist_slot_weight(int slot_index, float remaining_weight_g,
                                                 float total_weight_g) {
    std::lock_guard<std::mutex> lock(mutex_);
    helix::ams::persist_override_weight(override_store_.get(), overrides_, slot_index,
                                        remaining_weight_g, total_weight_g, backend_log_tag());
}

void AmsSubscriptionBackend::persist_external_identity_impl(
    int slot_index, const helix::ams::Observation& spoolman) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (clear_held_locked(slot_index)) {
        return;
    }
    helix::ams::persist_override_external_identity(override_store_.get(), overrides_, slot_index,
                                                   spoolman, backend_log_tag());
}

void AmsSubscriptionBackend::clear_slot_override(int slot_index) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        SlotInfo* slot = identity_slot_locked(slot_index);
        if (!slot && !clears_override_without_slot()) {
            spdlog::warn("{} clear_slot_override: no slot entry for index {}", backend_log_tag(),
                         slot_index);
            return;
        }
        spdlog::info("{} Slot {} override cleared by user request", backend_log_tag(), slot_index);
        clear_override_locked(slot_index, slot, helix::ams::WriteCause::User);
        if (slot) {
            after_override_cleared_locked(slot_index, *slot);
        }
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

void AmsSubscriptionBackend::on_spool_replaced(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    on_spool_replaced_locked(slot_index);
}

void AmsSubscriptionBackend::repaint_slot_from_lane(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (SlotInfo* slot = cached_slot_locked(slot_index)) {
        prepare_lane_repaint_locked(slot_index, *slot);
        apply_resolved_lane(*slot, slot_index);
    }
}

void AmsSubscriptionBackend::set_event_callback(EventCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    event_callback_ = std::move(callback);
}

void AmsSubscriptionBackend::emit_event(const std::string& event, const std::string& data) {
    EventCallback cb;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        cb = event_callback_;
    }
    if (cb) {
        cb(event, data);
    }
}

void AmsSubscriptionBackend::on_klipper_restarted() {
    // Firmware that owns lane_data rewrites it at boot.
    refresh_lane_records();
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!ams_action_is_busy(system_info_.action)) {
            return;
        }
        spdlog::warn("{} {} ended with a Klipper restart; no longer reporting it busy",
                     backend_log_tag(), ams_action_to_string(system_info_.action));
        system_info_.action = AmsAction::IDLE;
        system_info_.operation_detail.clear();
    }
    emit_event(EVENT_STATE_CHANGED);
}

AmsAction AmsSubscriptionBackend::get_current_action() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return published_action_locked();
}

int AmsSubscriptionBackend::get_current_tool() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.current_tool;
}

int AmsSubscriptionBackend::get_current_slot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.current_slot;
}

bool AmsSubscriptionBackend::is_filament_loaded() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.filament_loaded;
}

std::vector<int> AmsSubscriptionBackend::get_tool_mapping() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return system_info_.tool_to_slot_map;
}

AmsError AmsSubscriptionBackend::set_tool_mapping_impl(int tool_number, int slot_index) {
    return can_set_tool_mapping(tool_number, slot_index);
}

bool AmsSubscriptionBackend::op_moves_toolhead(FilamentOp op) const {
    switch (op) {
    case FilamentOp::Load:
    case FilamentOp::LoadMeasured:
    case FilamentOp::Unload:
    case FilamentOp::ChangeTool:
    case FilamentOp::ParkTool:
        return true;
    case FilamentOp::SelectSlot:
        return select_slot_moves_toolhead();
    }
    return true; // Unreachable; fail closed if the enum ever grows.
}

AmsError AmsSubscriptionBackend::claim_filament_op(FilamentOp op) {
    AmsAction pending = AmsAction::LOADING;
    switch (op) {
    case FilamentOp::Load:
    case FilamentOp::LoadMeasured:
        pending = AmsAction::LOADING;
        break;
    case FilamentOp::Unload:
    case FilamentOp::ParkTool:
        pending = AmsAction::UNLOADING;
        break;
    case FilamentOp::SelectSlot:
    case FilamentOp::ChangeTool:
        pending = AmsAction::SELECTING;
        break;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (AmsError refused =
            filament_ops_need_idle() ? ready_for_locked(Need::Idle) : unit_link_refusal(*this);
        !refused.success()) {
        return refused;
    }
    if (filament_op_in_flight_) {
        return AmsErrorHelper::busy(ams_action_to_string(filament_op_claimed_action_));
    }
    filament_op_in_flight_ = true;
    filament_op_claimed_action_ = pending;
    return AmsErrorHelper::success();
}

void AmsSubscriptionBackend::release_filament_op_claim() {
    std::lock_guard<std::mutex> lock(mutex_);
    filament_op_in_flight_ = false;
    filament_op_claimed_action_ = AmsAction::IDLE;
}

AmsError AmsSubscriptionBackend::run_filament_op(FilamentOp op, int arg,
                                                 const std::vector<int>* batch,
                                                 std::optional<int> head) {
    // The refusals in the order the user should read them: not started, busy, printing.
    if (auto e = claim_filament_op(op); !e.success()) {
        return e;
    }
    // Released on every return below.
    FilamentOpClaim claim(this);

    // Without mutex_: PrinterState has its own synchronization, and the claim keeps a second
    // operation out.
    if (op_moves_toolhead(op)) {
        // A paused job has no tool to resume with after a park, so every backend refuses that while
        // paused.
        const bool load = op == FilamentOp::Load || op == FilamentOp::LoadMeasured;
        const bool tool_change = op == FilamentOp::ChangeTool || op == FilamentOp::SelectSlot;
        const AmsError e = load ? refuse_load_if_printing()
                           : tool_change
                               ? refuse_tool_change_if_printing()
                               : refuse_if_printing(/*paused_blocks=*/op == FilamentOp::ParkTool);
        if (!e.success()) {
            return e;
        }
    }

    // Without mutex_: the hooks send, emit events and lock it themselves.
    if (batch != nullptr) {
        return do_filament_batch(*batch, op == FilamentOp::Load);
    }
    switch (op) {
    case FilamentOp::Load:
        return head ? do_load_into_head(arg, *head) : do_load_filament(arg);
    case FilamentOp::LoadMeasured:
        return do_load_filament_measured(arg);
    case FilamentOp::Unload:
        // Any index but a sentinel has to name a slot, or a backend that unloads whatever is loaded
        // would do so for a slot that does not exist.
        if (arg != helix::ui::kActiveHeadSlot && arg != helix::ui::kExternalSpoolSlot &&
            arg != kClearToolheadSlot) {
            if (AmsError valid = validate_slot_index(arg); !valid.success()) {
                return valid;
            }
        }
        return do_unload_filament(arg);
    case FilamentOp::SelectSlot:
        return do_select_slot(arg);
    case FilamentOp::ChangeTool:
        return do_change_tool(arg);
    case FilamentOp::ParkTool:
        return do_park_active_tool();
    }
    return AmsErrorHelper::success(); // Unreachable; the enum is exhaustive.
}

AmsError AmsSubscriptionBackend::load_filament(int slot_index) {
    return run_filament_op(FilamentOp::Load, slot_index);
}

AmsError AmsSubscriptionBackend::run_load_into_head(int slot_index, int head) {
    return run_filament_op(FilamentOp::Load, slot_index, nullptr, head);
}

AmsError AmsSubscriptionBackend::load_filament_measured(int slot_index) {
    return run_filament_op(FilamentOp::LoadMeasured, slot_index);
}

AmsError AmsSubscriptionBackend::unload_filament(int slot_index) {
    return run_filament_op(FilamentOp::Unload, slot_index);
}

AmsError AmsSubscriptionBackend::select_slot(int slot_index) {
    return run_filament_op(FilamentOp::SelectSlot, slot_index);
}

AmsError AmsSubscriptionBackend::change_tool(int tool_number) {
    return run_filament_op(FilamentOp::ChangeTool, tool_number);
}

bool AmsSubscriptionBackend::operation_in_flight() const {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.action != AmsAction::IDLE || system_info_.hidden_operation ||
            filament_op_in_flight_) {
            return true;
        }
    }
    return tracked_run_active_.load();
}

AmsError AmsSubscriptionBackend::cancel() {
    if (!operation_in_flight()) {
        spdlog::info("{} Cancel with no operation in flight: nothing sent", backend_log_tag());
        return AmsErrorHelper::success();
    }
    return do_cancel();
}

AmsError AmsSubscriptionBackend::run_park_active_tool(bool supported) {
    // Whatever state the backend is in, so ahead of its refusals.
    if (!supported) {
        return AmsErrorHelper::not_supported("Tool park");
    }
    return run_filament_op(FilamentOp::ParkTool, -1);
}

AmsError AmsSubscriptionBackend::load_filament_batch(const std::vector<int>& slots) {
    return run_filament_op(FilamentOp::Load, -1, &slots);
}

AmsError AmsSubscriptionBackend::unload_filament_batch(const std::vector<int>& slots) {
    return run_filament_op(FilamentOp::Unload, -1, &slots);
}

AmsError AmsSubscriptionBackend::ready_for_locked(Need need) const {
    if (!running_) {
        return AmsErrorHelper::not_connected(std::string(backend_log_tag()) +
                                             " backend not started");
    }
    if (need == Need::Started) {
        return AmsErrorHelper::success();
    }
    if (system_info_.is_busy()) {
        return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
    }
    // Klipper would queue the operation behind a calibration or tool cycle still running, and run
    // it unattended minutes later.
    if (tracked_run_active_.load()) {
        return AmsErrorHelper::busy("a device action");
    }
    if (AmsError offline = unit_link_refusal(*this); !offline.success()) {
        return offline;
    }
    return need == Need::NoPrint ? refuse_if_printing() : AmsErrorHelper::success();
}

AmsError AmsSubscriptionBackend::validate_slot_index_locked(int slot_index) const {
    const int bound = slot_index_bound_locked();
    if (bound <= 0) {
        return AmsErrorHelper::no_slots_discovered(lane_noun());
    }
    if (slot_index < 0 || slot_index >= bound || system_info_.slot_absent(slot_index)) {
        return AmsErrorHelper::invalid_slot(lane_noun(), slot_index, bound - 1);
    }
    return AmsErrorHelper::success();
}

AmsError AmsSubscriptionBackend::validate_slot_index(int slot_index) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return validate_slot_index_locked(slot_index);
}

namespace {

/// @p self_homes: the operation would home now, so pausing is no way around it.
AmsError refuse_print_block(const char* tag, PrintState lifecycle, bool blocked, bool self_homes) {
    const bool is_paused = (lifecycle == PrintState::Paused);
    if (!blocked) {
        if (is_paused) {
            spdlog::info("{} Allowing filament operation on a PAUSED print "
                         "(no firmware home will run; Layer 1 still blocks any G28)",
                         tag);
        }
        return AmsErrorHelper::success();
    }
    spdlog::warn("{} Refusing filament operation while a print is active (lifecycle={}, "
                 "self_homes={})",
                 tag, static_cast<int>(lifecycle), self_homes);
    // Without a home of its own, only PRINTING gets here, and pausing helps.
    return AmsErrorHelper::print_active(is_paused, /*pause_allows_ops=*/!self_homes);
}

} // namespace

AmsError AmsSubscriptionBackend::refuse_if_printing(bool paused_blocks) const {
    // reject_homing_during_active_print() refuses every G28 the app sends, but cannot see one
    // inside a firmware macro, and lets PREPARING through for the app's own block before the start.
    // Both are caught here.
    if (!api_) {
        return AmsErrorHelper::success();
    }
    const auto lifecycle = api_->printer_state().print_state().get_print_lifecycle();
    const bool self_homes = paused_blocks || paused_refuses_filament_ops();
    return refuse_print_block(backend_log_tag(), lifecycle,
                              print_blocks_filament_op(lifecycle, self_homes), self_homes);
}

AmsError AmsSubscriptionBackend::refuse_load_if_printing() const {
    if (!api_) {
        return AmsErrorHelper::success();
    }
    const auto lifecycle = api_->printer_state().print_state().get_print_lifecycle();
    // Homed, a macro that homes only when needed homes no more than any other.
    const bool unloads_first = load_unloads_toolhead_now();
    const bool refuses_paused = paused_refuses_filament_ops();
    const bool homes_now =
        unloads_first ? refuses_paused
                      : filament_load_homes_now(refuses_paused, self_home_skipped_when_homed(),
                                                toolhead_homed());
    return refuse_print_block(backend_log_tag(), lifecycle,
                              print_blocks_filament_load(lifecycle, refuses_paused,
                                                         self_home_skipped_when_homed(),
                                                         toolhead_homed(), unloads_first),
                              homes_now);
}

AmsError AmsSubscriptionBackend::refuse_tool_change_if_printing() const {
    if (!api_) {
        return AmsErrorHelper::success();
    }
    const auto lifecycle = api_->printer_state().print_state().get_print_lifecycle();
    const bool self_homes = filament_ops_self_home();
    return refuse_print_block(backend_log_tag(), lifecycle,
                              print_blocks_filament_op(lifecycle, self_homes), self_homes);
}

bool AmsSubscriptionBackend::print_holds_printer() const {
    // PAUSED holds it too.
    return api_ &&
           print_blocks_filament_op(api_->printer_state().print_state().get_print_lifecycle(),
                                    /*backend_self_homes=*/true);
}

AmsError AmsSubscriptionBackend::refuse_motion_if_printing() const {
    if (!print_holds_printer()) {
        return AmsErrorHelper::success();
    }
    spdlog::warn("{} Refusing machine motion while a print holds the printer (lifecycle={})",
                 backend_log_tag(),
                 static_cast<int>(api_->printer_state().print_state().get_print_lifecycle()));
    return AmsErrorHelper::busy_with_print();
}

AmsError AmsSubscriptionBackend::send_endless_spool_switch(const std::string& gcode,
                                                           std::function<void()> on_sent) {
    auto token = lifetime_.token();
    return execute_gcode(
        gcode,
        [on_sent = std::move(on_sent)]() {
            if (on_sent) {
                on_sent();
            }
        },
        [this, token](const MoonrakerError&) {
            token.defer("AmsSubscriptionBackend::endless_spool_refused",
                        [this]() { emit_event(kEventEndlessSpoolRefused); });
        });
}

AmsError AmsSubscriptionBackend::device_action_refusal(const std::string& action_id) const {
    // An action no longer listed (its hardware went away) has no moves_machine to go by.
    const auto actions = get_device_actions();
    const auto it = std::find_if(actions.begin(), actions.end(),
                                 [&](const auto& a) { return a.id == action_id; });
    if (it == actions.end()) {
        spdlog::warn("{} Refusing device action '{}': not offered now", backend_log_tag(),
                     action_id);
        return AmsErrorHelper::not_supported("Device action " + action_id);
    }
    if (!it->enabled) {
        spdlog::warn("{} Refusing device action '{}': {}", backend_log_tag(), action_id,
                     it->disable_reason);
        return AmsError(AmsResult::WRONG_STATE, "Device action " + action_id + " is unavailable",
                        lv_tr("Not available now"), lv_tr(it->disable_reason.c_str()));
    }
    if (it->moves_machine) {
        if (tracked_run_active_.load()) {
            return AmsErrorHelper::busy("a device action");
        }
        return it->allowed_while_paused ? refuse_if_printing() : refuse_motion_if_printing();
    }
    return AmsErrorHelper::success();
}

bool AmsSubscriptionBackend::begin_tracked_run() {
    bool expected = false;
    return tracked_run_active_.compare_exchange_strong(expected, true);
}

void AmsSubscriptionBackend::end_tracked_run() {
    tracked_run_active_.store(false);
}

AmsError AmsSubscriptionBackend::execute_device_action(const std::string& action_id,
                                                       const std::any& value) {
    if (auto refused = device_action_refusal(action_id); !refused.success()) {
        return refused;
    }
    return do_execute_device_action(action_id, value);
}

AmsError AmsSubscriptionBackend::run_device_action(const std::string& action_id,
                                                   const std::any& value,
                                                   DeviceActionDone on_done) {
    if (auto refused = device_action_refusal(action_id); !refused.success()) {
        return refused;
    }
    return do_run_device_action(action_id, value, std::move(on_done));
}

AmsError AmsSubscriptionBackend::do_run_device_action(const std::string& action_id,
                                                      const std::any& value,
                                                      DeviceActionDone on_done) {
    AmsError result = do_execute_device_action(action_id, value);
    if (result.success() && on_done) {
        on_done(result);
    }
    return result;
}

AmsError AmsSubscriptionBackend::run_edit_follow_up(int slot_index, const SlotInfo& before,
                                                    const SlotInfo& after) {
    if (auto refused = refuse_if_printing(/*paused_blocks=*/true); !refused.success()) {
        return refused;
    }
    return do_run_edit_follow_up(slot_index, before, after);
}

bool AmsSubscriptionBackend::toolhead_homed() const {
    if (!api_) {
        // Without a connection nothing is sent, so no G28 is made up either.
        return true;
    }
    return helix::toolhead_is_homed(api_->printer_state());
}

AmsError AmsSubscriptionBackend::ensure_homed_then(
    std::string gcode, helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const MoonrakerError&)> on_error, uint32_t timeout_ms,
    bool skip_homing, bool silent, std::optional<bool> caller_surfaces_errors,
    helix::SharedCallback<void(const MoonrakerError&)> on_predispatch_error, bool bypass_busy_gate,
    helix::SharedCallback<bool()> still_wanted) {
    if (skip_homing || delegates_homing_to_printer() || toolhead_homed()) {
        return dispatch_payload(std::move(gcode), std::move(on_complete), std::move(on_error),
                                timeout_ms, silent, caller_surfaces_errors, bypass_busy_gate);
    }

    // No confirmation: asking for the operation is consent to the home it needs.
    spdlog::info("{} Sending G28 before operation", backend_log_tag());
    auto pre_err = on_predispatch_error ? on_predispatch_error : on_error;

    const auto send_payload = [this, gcode = std::move(gcode), on_complete, on_error, timeout_ms,
                               silent, caller_surfaces_errors, bypass_busy_gate, still_wanted]() {
        if (still_wanted && !still_wanted()) {
            return;
        }
        dispatch_payload(gcode, on_complete, on_error, timeout_ms, silent, caller_surfaces_errors,
                         bypass_busy_gate);
    };

    // Only tests have no IMoonrakerAPI. They record the virtual execute_gcode(), so the G28 goes
    // through it, and its result is the only failure there is.
    if (!api_) {
        AmsError g28_result = execute_gcode("G28");
        if (!g28_result.success()) {
            MoonrakerError synthetic;
            synthetic.type = MoonrakerErrorType::UNKNOWN;
            synthetic.message = g28_result.technical_msg;
            handle_dispatch_error(synthetic, pre_err);
            return AmsErrorHelper::success();
        }
        send_payload();
        return AmsErrorHelper::success();
    }

    auto token = lifetime_.token();
    api_->execute_gcode(
        "G28",
        [token, send_payload]() {
            token.defer("AmsSubscriptionBackend::ensure_homed_then_g28_success", send_payload);
        },
        [this, token, pre_err](const MoonrakerError& err) {
            token.defer("AmsSubscriptionBackend::ensure_homed_then_g28_error",
                        [this, err, pre_err]() { handle_dispatch_error(err, pre_err); });
        },
        IMoonrakerAPI::kHomingTimeoutMs, /*silent=*/false, /*on_queued=*/nullptr,
        // This wrapper only logs, so whether the user is told is the caller's answer.
        caller_surfaces_errors.value_or(pre_err != nullptr));

    return AmsErrorHelper::success();
}

void AmsSubscriptionBackend::handle_dispatch_error(
    const MoonrakerError& err, const helix::SharedCallback<void(const MoonrakerError&)>& on_error) {
    if (on_error) {
        on_error(err);
        return;
    }
    spdlog::error("{} G-code failed: {}", backend_log_tag(), err.message);
    std::lock_guard<std::mutex> lock(mutex_);
    system_info_.action = AmsAction::IDLE;
}

AmsError AmsSubscriptionBackend::refuse_dispatch_no_api(
    const helix::SharedCallback<void(const MoonrakerError&)>& on_error) {
    MoonrakerError synthetic;
    synthetic.type = MoonrakerErrorType::CONNECTION_LOST;
    synthetic.message = "IMoonrakerAPI not available";
    handle_dispatch_error(synthetic, on_error);
    return AmsErrorHelper::not_connected("IMoonrakerAPI not available");
}

AmsError AmsSubscriptionBackend::dispatch_payload(
    std::string gcode, helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const MoonrakerError&)> on_error, uint32_t timeout_ms, bool silent,
    std::optional<bool> caller_surfaces_errors, bool bypass_busy_gate) {
    // Tests record the G-code by overriding the 1- and 2-argument forms, so a script without a
    // callback goes through the first.
    if (!on_error && timeout_ms == IMoonrakerAPI::kAmsOperationTimeoutMs && silent) {
        return on_complete ? execute_gcode(gcode, std::move(on_complete)) : execute_gcode(gcode);
    }

    const char* tag = backend_log_tag();
    auto token = lifetime_.token();

    // The same for an @p on_error that only unwinds state, except past the busy gate, which the
    // virtual cannot pass. Its error comes at once without an IMoonrakerAPI, and
    // handle_dispatch_error() takes mutex_, so it goes through the main loop.
    if (timeout_ms == IMoonrakerAPI::kAmsOperationTimeoutMs &&
        !caller_surfaces_errors.value_or(on_error != nullptr) && !(bypass_busy_gate && api_)) {
        return execute_gcode(
            gcode, std::move(on_complete),
            [this, token, on_error](const MoonrakerError& err) {
                token.defer("AmsSubscriptionBackend::dispatch_payload_error",
                            [this, err, on_error]() { handle_dispatch_error(err, on_error); });
            },
            silent);
    }

    if (!api_) {
        return refuse_dispatch_no_api(on_error);
    }

    // Read before the wrapper below gives IMoonrakerAPI a callback in any case. rpc_error_policy.h.
    const bool caller_surfaces = caller_surfaces_errors.value_or(on_error != nullptr);

    api_->execute_gcode(
        gcode,
        [tag, token, on_complete = std::move(on_complete)]() {
            spdlog::debug("{} G-code executed successfully", tag);
            if (!on_complete) {
                return;
            }
            // Behind the status frames that came before the answer, which a completion may judge
            // by.
            token.defer("AmsSubscriptionBackend::dispatch_payload_complete",
                        [on_complete]() { on_complete(); });
        },
        [this, token, on_error](const MoonrakerError& err) {
            token.defer("AmsSubscriptionBackend::dispatch_payload_error",
                        [this, err, on_error]() { handle_dispatch_error(err, on_error); });
        },
        timeout_ms, silent, /*on_queued=*/nullptr, caller_surfaces, bypass_busy_gate);
    return AmsErrorHelper::success();
}

AmsError AmsSubscriptionBackend::execute_gcode(const std::string& gcode) {
    return AmsSubscriptionBackend::execute_gcode(gcode, nullptr, nullptr);
}

AmsError AmsSubscriptionBackend::execute_gcode(const std::string& gcode,
                                               helix::SharedCallback<void()> on_complete) {
    return AmsSubscriptionBackend::execute_gcode(gcode, std::move(on_complete), nullptr);
}

AmsError AmsSubscriptionBackend::execute_gcode(
    const std::string& gcode, helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const MoonrakerError&)> on_error, bool silent) {
    if (!api_) {
        // Still tell the caller, which may have set an action to take back. Touches no state: it
        // may hold mutex_.
        if (on_error) {
            MoonrakerError synthetic;
            synthetic.type = MoonrakerErrorType::CONNECTION_LOST;
            synthetic.message = "IMoonrakerAPI not available";
            synthetic.not_sent = true;
            on_error(synthetic);
        }
        return AmsErrorHelper::not_connected("IMoonrakerAPI not available");
    }
    const char* tag = backend_log_tag();
    spdlog::info("{} Executing G-code: {}", tag, gcode);
    auto token = lifetime_.token();
    api_->execute_gcode(
        gcode,
        [tag, token, on_complete = std::move(on_complete)]() {
            spdlog::debug("{} G-code executed successfully", tag);
            if (!on_complete) {
                return;
            }
            // Behind the status frames that came before the answer, which a completion may judge
            // by.
            token.defer("AmsSubscriptionBackend::execute_gcode_complete",
                        [on_complete]() { on_complete(); });
        },
        [tag, token, gcode, on_error = std::move(on_error)](const MoonrakerError& err) {
            if (err.type == MoonrakerErrorType::TIMEOUT) {
                spdlog::warn("{} G-code response timed out (may still be running): {}", tag, gcode);
            } else if (err.type == MoonrakerErrorType::NOT_READY) {
                spdlog::debug("{} G-code skipped (Klipper halted): {}", tag, gcode);
            } else {
                spdlog::error("{} G-code failed: {} - {}", tag, gcode, err.message);
            }
            if (!on_error) {
                return;
            }
            // A refusal can also come at once, on the caller's stack, while it holds mutex_.
            token.defer("AmsSubscriptionBackend::execute_gcode_error",
                        [on_error, err]() { on_error(err); });
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs, silent, /*on_queued=*/nullptr,
        // @p on_error shows nothing, so GcodeErrorRouter has to keep the report.
        // rpc_error_policy.h.
        /*caller_surfaces_errors=*/false);
    return AmsErrorHelper::success();
}

} // namespace helix
