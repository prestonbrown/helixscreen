// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_subscription_backend.h"

#include "ams_unit_link.h"
#include "core/http_executor.h"
#include "core/text_io.h"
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
    // Common defaults -- derived constructors set type-specific fields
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
    // Release without unsubscribe -- MoonrakerClient may already be destroyed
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

        // Derived class extra checks (e.g., ToolChanger requires tools discovered)
        auto extra_check = additional_start_checks();
        if (!extra_check.success()) {
            return extra_check;
        }

        helix::SubscriptionId id =
            client_->register_notify_frame([this, token = lifetime_.token(), clock = local_clock_](
                                               const NotificationPtr& notification) {
                // L081 Mechanism C: handle_status_update mutates members + emits events.
                // High-volume WS notify path: every status frame goes through queue_update,
                // matching the rest of printer state which is already main-thread-marshaled.
                // Plain defer is enough for the first-fire baseline state (the initial
                // subscription frame from Klipper) across the splash→home scoped_freeze():
                // defer buffers rather than drops, and buffered callbacks splice back into
                // pending_ when the freeze releases.
                // The arrival is stamped here, as the frame comes in: the main thread may
                // run it seconds later, and the reactor clock reads arrival - eventtime.
                // The clock is the callback's own copy: `this` may already be gone.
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
        spdlog::info("{} Backend started, subscription ID: {}", backend_log_tag(), id);
        should_emit = true;
    }

    // Emit initial state event OUTSIDE the lock to avoid deadlock
    if (should_emit) {
        emit_event(EVENT_STATE_CHANGED);
    }

    // Derived class post-start work (version detection, config loading, etc.)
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
    handle_status((*params)[0]);
    if (tags_changed) {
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

void AmsSubscriptionBackend::clear_override_locked(int slot_index, SlotInfo* slot) {
    note_local_link_dropped_locked(slot_index);
    edit_awaiting_echo_.erase(slot_index);
    // A record saying the lane is unset over the firmware's stand-in stays:
    // deleted, it would bring the stand-in back as the lane's filament.
    std::optional<helix::ams::FilamentSlotOverride::FirmwarePair> unset_over;
    if (const auto held = overrides_.find(slot_index); held != overrides_.end()) {
        unset_over = held->second.cleared_over;
    }
    overrides_.erase(slot_index);
    // The next read counts as a change, so a clear that did not land repaints
    // the record it left.
    lane_wire_seen_.erase(slot_index);
    // The lane's own records go with it: a clear that reached only one store
    // would leave resolve() still reporting the identity just removed.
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
    } else if (override_store_) {
        // Capture by value: clear_async's Moonraker callback can fire after
        // the backend itself is gone.
        const std::string tag = backend_log_tag();
        override_store_->clear_async(slot_index, [tag, slot_index](bool ok, std::string err) {
            if (!ok) {
                spdlog::warn("{} clear_async failed for slot {}: {}", tag, slot_index, err);
            }
        });
    }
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
                // A read the replaced store asked for failing says nothing
                // about the new store's, which may be waiting on it.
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
            // One of our writes crossed this read, so it may hold the record
            // that write replaced. Adopting it would hand the old record to
            // the next whole-record writer. A write still out re-reads when
            // it lands; otherwise read again now.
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
        overrides_.clear();
        for (const auto& [slot, entry] : records) {
            overrides_[slot] = entry.record;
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

    // Every read is filed whole, so a record another client rewrote shows on
    // the next poll, and a Pending edit it echoes is withdrawn. The bypass
    // spool's record is the printer's bypass lane, not a slot's; the primary
    // backend is the one that holds it (AmsState asks backend 0).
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
    std::vector<std::pair<int, helix::ams::Observation>> unedited; // what the firmware states
    {
        std::lock_guard<std::mutex> lock(mutex_);
        bound = slot_index_bound_locked();
        for (int slot = 0; slot < bound; ++slot) {
            // An eject can leave a record that states nothing, which is no edit.
            const auto held = overrides_.find(slot);
            const auto wire = lane_wire_seen_.find(slot);
            const bool edited = held != overrides_.end() &&
                                (wire == lane_wire_seen_.end() ||
                                 !helix::ams::is_blank_own_record(wire->second, held->second));
            // A gap in the unit chain has not said what its slots hold.
            if (edited || system_info_.slot_absent(slot)) {
                continue;
            }
            if (auto stated = firmware_identity_locked(slot)) {
                unedited.emplace_back(slot, std::move(*stated));
            }
        }
    }
    if (bound == 0) {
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
    for (const auto& [slot, wire] : copies) {
        if (slot >= bound) {
            withdraw(slot);
        }
    }
    for (const auto& [slot, stated] : unedited) {
        const helix::ams::LaneSources sources = helix::ams::lane_sources(lane_id(slot));
        if (sources.pending || firmware_edit_out(slot) || !sources.sensed ||
            !sources.sensed->present) {
            continue;
        }
        const std::string material = stated.material.value_or(std::string{});
        if (!*sources.sensed->present || filament::is_placeholder_type(material)) {
            withdraw(slot);
            continue;
        }
        const auto copy = helix::ams::firmware_copy_record(material, stated.color_rgb);
        // Only what the firmware states decides a rewrite. Temperatures and ids
        // are derived, and two HelixScreen versions that derive them
        // differently would rewrite each other's copy every poll.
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
    // A record with no writer at an index past the lanes is a bypass record
    // written before records named their writer or the bypass; it is ours.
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
    // A Fork CFS numbers its external slot after the boxes it sees, so the
    // index can name a bay whose box is off the bus; that bay's record stays.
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
    // Only this backend's lanes: it is the one that repaints them.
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

void AmsSubscriptionBackend::persist_user_record_locked(int slot_index, const SlotInfo& info) {
    persist_user_record_locked(slot_index, info, info.material);
}

void AmsSubscriptionBackend::persist_user_record_locked(int slot_index, const SlotInfo& info,
                                                        const std::string& material) {
    const helix::ams::FilamentSlotOverride& staged =
        helix::ams::stage_user_override(overrides_, slot_index, info, material);
    if (override_store_) {
        helix::ams::save_override_async(override_store_.get(), slot_index, staged,
                                        backend_log_tag(), "Override", lane_id(slot_index));
    }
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

    // The firmware's echo of a new color carries no color list, and no alpha
    // where it states none. The mirror clears both on a color change it does
    // not know to be an edit's echo.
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
    if (override_store_) {
        helix::ams::save_override_async(override_store_.get(), slot_index, staged,
                                        backend_log_tag(), "Override", lane_id(slot_index));
    }
}

void AmsSubscriptionBackend::lane_emptied(int slot_index, bool keep_identity) {
    std::lock_guard<std::mutex> lock(mutex_);
    // A spool that left takes any edit still waiting for its echo with it.
    edit_awaiting_echo_.erase(slot_index);
    const auto it = overrides_.find(slot_index);
    if (it == overrides_.end()) {
        return;
    }
    if (!keep_identity) {
        // Lane Status Surface: an empty lane keeps its record, with nothing known. The
        // lane's sources and the painted slot let go of the spool at once, as
        // a clear does.
        note_local_link_dropped_locked(slot_index);
        helix::ams::FilamentSlotOverride emptied;
        emptied.fingerprint = it->second.fingerprint;
        // The stand-in pair a Clear hid stays hidden: dropped, the next
        // statement of it would read as the lane's filament again.
        emptied.cleared_over = it->second.cleared_over;
        it->second = emptied;
        helix::ams::reset_lane_to_machine_readings(lane_id(slot_index));
        if (SlotInfo* slot = cached_slot_locked(slot_index)) {
            helix::ams::blank_slot_filament(*slot, kept_on_clear());
        }
    }
    it->second.loaded = false;
    if (override_store_) {
        helix::ams::save_override_async(override_store_.get(), slot_index, it->second,
                                        backend_log_tag(), "eject");
    }
}

void AmsSubscriptionBackend::forget_edit_awaiting_echo(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    edit_awaiting_echo_.erase(slot_index);
}

bool AmsSubscriptionBackend::mirror_firmware_identity_locked(int slot_index, uint32_t color,
                                                             const std::string& material,
                                                             std::optional<bool> translucent) {
    // Another writer's record is not ours to copy into: the save would be
    // refused, and refused again at every frame or poll. A private store keeps
    // no colour or material to copy, the firmware's own lane_data carrying them.
    if (lane_records_unread_ ||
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

helix::SharedCallback<void()> AmsSubscriptionBackend::record_once_written(int slot_index,
                                                                          SlotInfo recorded) {
    auto fate = std::make_shared<FirmwareEditFate>();
    fate->recorded = std::move(recorded);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        firmware_edits_out_[slot_index] = fate;
    }
    return [this, slot_index, fate]() { record_firmware_edit(slot_index, fate); };
}

void AmsSubscriptionBackend::record_firmware_edit(int slot_index,
                                                  const std::shared_ptr<FirmwareEditFate>& fate) {
    bool clear = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = firmware_edits_out_.find(slot_index);
        if (it != firmware_edits_out_.end() && it->second.lock() == fate) {
            firmware_edits_out_.erase(it);
        }
        clear = fate->clear_after;
        if (!clear) {
            persist_user_record_locked(slot_index, fate->recorded);
        }
    }
    if (clear) {
        clear_slot_override(slot_index);
    }
}

helix::SharedCallback<void(const MoonrakerError&)>
AmsSubscriptionBackend::withdraw_edit_if_rejected(int slot_index) {
    std::shared_ptr<FirmwareEditFate> fate;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (const auto it = firmware_edits_out_.find(slot_index); it != firmware_edits_out_.end()) {
            fate = it->second.lock();
        }
    }
    return [this, slot_index, fate](const MoonrakerError& err) {
        if (err.unanswered()) {
            spdlog::warn("{} edit of slot {} unanswered, kept: {}", backend_log_tag(), slot_index,
                         err.message);
            if (fate) {
                record_firmware_edit(slot_index, fate);
            }
            return;
        }
        spdlog::warn("{} edit of slot {} not written: {}", backend_log_tag(), slot_index,
                     err.message);
        if (fate) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (fate->clear_after) {
                spdlog::warn("{} Clear of slot {} not applied: its record is kept",
                             backend_log_tag(), slot_index);
            }
            const auto it = firmware_edits_out_.find(slot_index);
            if (it != firmware_edits_out_.end() && it->second.lock() == fate) {
                firmware_edits_out_.erase(it);
            }
        }
        helix::ams::withdraw_pending(lane_id(slot_index), err.message);
        repaint_slot_from_lane(slot_index);
        emit_event(kEventSlotChanged, std::to_string(slot_index));
    };
}

std::shared_ptr<AmsSubscriptionBackend::EditUndo>
AmsSubscriptionBackend::begin_edit_undo_locked(int slot_index, const SlotInfo& shown,
                                               const SlotInfo& edited) {
    auto undo = std::make_shared<EditUndo>();
    undo->slot_index = slot_index;
    EditSnapshot before;
    before.answer = undo;
    before.shown = shown;
    before.edited_weight_g = edited.remaining_weight_g;
    if (const auto it = overrides_.find(slot_index); it != overrides_.end()) {
        before.record = it->second;
    }
    before.spoolman = helix::ams::lane_sources(lane_id(slot_index)).spoolman;
    std::vector<EditSnapshot>& edits = edit_undos_[slot_index];
    edits.erase(edits.begin(), std::find_if(edits.begin(), edits.end(), [](const EditSnapshot& e) {
                    return !e.answer.expired();
                }));
    edits.push_back(std::move(before));
    return undo;
}

float AmsSubscriptionBackend::undone_weight(float before_g, float edited_g, float live_g) {
    if (before_g < 0.0f || edited_g < 0.0f || live_g < 0.0f || live_g >= edited_g) {
        return before_g;
    }
    return std::max(0.0f, before_g - (edited_g - live_g));
}

namespace {

/// Every field of @p state that still reads as in @p base goes to @p onto's.
template <class Fields>
void move_unchanged_fields(Fields state, const Fields& base, const Fields& onto) {
    std::apply(
        [&](auto&... field) {
            std::apply(
                [&](const auto&... was) {
                    std::apply(
                        [&](const auto&... to) {
                            ((field == was ? void(field = to) : void()), ...);
                        },
                        onto);
                },
                base);
        },
        state);
}

/// What a user's edit states in a lane's record.
auto edited_record_fields(helix::ams::FilamentSlotOverride& o) {
    return std::tie(o.brand, o.spool_name, o.spoolman_id, o.spoolman_filament_id,
                    o.spoolman_vendor_id, o.local_spool_id, o.spoolman_orca_filament_id,
                    o.remaining_weight_g, o.total_weight_g, o.pressure_advance,
                    o.pressure_advance_nozzle_mm, o.pressure_advance_source, o.color_rgb,
                    o.color_set, o.multi_color_hexes, o.color_mode, o.colors_stated, o.translucent,
                    o.color_name, o.material, o.catalog_id, o.product_name, o.bed_temp,
                    o.nozzle_temp, o.spool_link_adopted, o.firmware_copy, o.cleared_over);
}

} // namespace

void AmsSubscriptionBackend::RefusedEdit::take_off(
    SlotInfo& shown, std::optional<helix::ams::FilamentSlotOverride>& record) const {
    const float weight = reweighed
                             ? shown.remaining_weight_g
                             : undone_weight(before.shown.remaining_weight_g,
                                             before.edited_weight_g, shown.remaining_weight_g);
    if (!next) {
        shown.assign_filament_fields(before.shown);
        record = before.record;
    } else {
        SlotInfo base = next->shown;
        SlotInfo onto = before.shown;
        move_unchanged_fields(SlotInfo::filament_fields(shown), SlotInfo::filament_fields(base),
                              SlotInfo::filament_fields(onto));
        // A later edit that cleared the record leaves none to put fields back in.
        if (record || !next->record) {
            const helix::ams::FilamentSlotOverride none;
            auto merged = record.value_or(none);
            auto record_base = next->record.value_or(none);
            auto record_onto = before.record.value_or(none);
            move_unchanged_fields(edited_record_fields(merged), edited_record_fields(record_base),
                                  edited_record_fields(record_onto));
            auto unset = none;
            if (edited_record_fields(merged) == edited_record_fields(unset)) {
                record.reset();
            } else {
                record = std::move(merged);
            }
        }
    }
    shown.remaining_weight_g = weight;
    if (weight != before.shown.remaining_weight_g && record && record->remaining_weight_g >= 0.0f) {
        record->remaining_weight_g = weight;
    }
}

std::optional<AmsSubscriptionBackend::RefusedEdit>
AmsSubscriptionBackend::settle_refused_edit_locked(const std::shared_ptr<EditUndo>& undo) {
    std::vector<EditSnapshot>& edits = edit_undos_[undo->slot_index];
    auto it = std::find_if(edits.begin(), edits.end(),
                           [&undo](const EditSnapshot& e) { return e.answer.lock() == undo; });
    if (it == edits.end()) {
        return std::nullopt;
    }
    RefusedEdit refused;
    refused.before = std::move(*it);
    it = edits.erase(it);
    if (it != edits.end()) {
        refused.next = *it;
    }
    std::shared_ptr<EditUndo> unanswered;
    for (; it != edits.end(); ++it) {
        const bool states_weight = it->shown.remaining_weight_g != it->edited_weight_g;
        refused.take_off(it->shown, it->record);
        if (!it->spoolman) {
            it->spoolman = refused.before.spoolman;
        }
        refused.reweighed = refused.reweighed || states_weight;
        if (!unanswered) {
            unanswered = it->answer.lock();
        }
    }
    if (unanswered) {
        if (undo->also_undo) {
            unanswered->also_undo = undo->also_undo;
        }
        return std::nullopt;
    }
    return refused;
}

void AmsSubscriptionBackend::undo_edit(const std::shared_ptr<EditUndo>& undo,
                                       const std::string& reason) {
    const int slot_index = undo->slot_index;
    const helix::ams::LaneId lane = lane_id(slot_index);
    std::optional<RefusedEdit> refused;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        refused = settle_refused_edit_locked(undo);
    }
    if (!refused) {
        return;
    }
    spdlog::warn("{} edit of slot {} undone: {}", backend_log_tag(), slot_index, reason);
    // Ahead of the record's own save, whose answer would settle it as written.
    helix::ams::withdraw_pending(lane, reason);
    std::optional<float> weight_less_used;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        edit_awaiting_echo_.erase(slot_index);
        SlotInfo* slot = cached_slot_locked(slot_index);
        SlotInfo shown = slot != nullptr ? *slot : refused->before.shown;
        std::optional<helix::ams::FilamentSlotOverride> record;
        if (const auto it = overrides_.find(slot_index); it != overrides_.end()) {
            record = it->second;
        }
        refused->take_off(shown, record);
        if (!refused->reweighed &&
            shown.remaining_weight_g != refused->before.shown.remaining_weight_g) {
            weight_less_used = shown.remaining_weight_g;
        }
        if (!undo->recorded) {
            // The edit left the record alone.
        } else if (record) {
            overrides_[slot_index] = *record;
            if (override_store_) {
                helix::ams::save_override_async(override_store_.get(), slot_index, *record,
                                                backend_log_tag(), "Undone edit", lane);
            }
        } else {
            overrides_.erase(slot_index);
            if (override_store_) {
                helix::ams::clear_override_async(override_store_.get(), slot_index,
                                                 backend_log_tag(), "Undone edit", lane);
            }
        }
        if (slot != nullptr) {
            slot->assign_filament_fields(shown);
        }
    }
    if (weight_less_used) {
        helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
        metered.remaining_weight_g = *weight_less_used;
        helix::ams::ingest(lane, metered);
    }
    if (refused->before.spoolman && !helix::ams::lane_sources(lane).spoolman) {
        helix::ams::ingest(lane, *refused->before.spoolman);
    }
    if (undo->also_undo) {
        undo->also_undo();
    }
    repaint_slot_from_lane(slot_index);
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

helix::SharedCallback<void(const MoonrakerError&)>
AmsSubscriptionBackend::undo_edit_if_rejected(std::shared_ptr<EditUndo> undo,
                                              std::function<void()> also_undo) {
    undo->also_undo = std::move(also_undo);
    return [this, undo = std::move(undo)](const MoonrakerError& err) {
        if (!err.unanswered()) {
            undo_edit(undo, err.message);
        }
    };
}

bool AmsSubscriptionBackend::edit_answer_out_locked(int slot_index) const {
    const auto edits = edit_undos_.find(slot_index);
    return edits != edit_undos_.end() &&
           std::any_of(edits->second.begin(), edits->second.end(),
                       [](const EditSnapshot& edit) { return !edit.answer.expired(); });
}

bool AmsSubscriptionBackend::firmware_edit_out(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = firmware_edits_out_.find(slot_index);
    return it != firmware_edits_out_.end() && !it->second.expired();
}

bool AmsSubscriptionBackend::defer_clear_to_firmware_write(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = firmware_edits_out_.find(slot_index);
    if (it == firmware_edits_out_.end()) {
        return false;
    }
    const std::shared_ptr<FirmwareEditFate> fate = it->second.lock();
    if (!fate) {
        firmware_edits_out_.erase(it);
        return false;
    }
    fate->clear_after = true;
    spdlog::info("{} Slot {} record clear waits for the firmware write", backend_log_tag(),
                 slot_index);
    return true;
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
        clear_override_locked(slot_index, slot);
        if (slot) {
            after_override_cleared_locked(slot_index, *slot);
        }
    }
    emit_event(kEventSlotChanged, std::to_string(slot_index));
}

void AmsSubscriptionBackend::repaint_slot_from_lane(int slot_index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (SlotInfo* slot = cached_slot_locked(slot_index)) {
        prepare_lane_repaint_locked(slot_index, *slot);
        apply_resolved_lane(*slot, slot_index);
    }
}

void AmsSubscriptionBackend::apply_record_temps_locked(int slot_index, SlotInfo& slot) const {
    const auto it = overrides_.find(slot_index);
    if (it == overrides_.end() || it->second.external_mirror || !lane_records_describe_slots()) {
        return;
    }
    const helix::ams::FilamentSlotOverride& record = it->second;
    const std::string shown =
        helix::ams::resolved_lane(lane_id(slot_index)).material.value_or(slot.material);
    if (!record.material.empty() && !helix::text_io::equals_ignore_case(record.material, shown)) {
        return;
    }
    // A record naming no temperature is saved with its material's defaults
    // (to_lane_data_record()), so one equal to the default states nothing
    // against a temperature the firmware gives.
    helix::ams::FilamentSlotOverride unstated;
    unstated.material = record.material;
    const helix::ams::ResolvedTemps defaults = helix::ams::resolved_temps(unstated);
    const auto stands = [](int recorded, int by_default, int firmware) {
        return recorded > 0 && recorded != firmware && (firmware == 0 || recorded != by_default);
    };
    if (stands(record.nozzle_temp, defaults.nozzle_temp, slot.nozzle_print_temp())) {
        slot.nozzle_temp_min = record.nozzle_temp;
        slot.nozzle_temp_max = record.nozzle_temp;
    }
    if (stands(record.bed_temp, defaults.bed_temp, slot.bed_temp)) {
        slot.bed_temp = record.bed_temp;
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
        // Pushing or pulling filament through the hotend, and swapping what is
        // on the carriage, are toolhead motion on every backend there is. No
        // override path exists for these on purpose.
        return true;
    case FilamentOp::SelectSlot:
        // The one genuinely per-backend answer. See select_slot_moves_toolhead().
        return select_slot_moves_toolhead();
    }
    return true; // Unreachable; fail closed if the enum ever grows.
}

AmsError AmsSubscriptionBackend::claim_filament_op(FilamentOp op, bool check_state) {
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
    // The started/busy read and the claim share ONE critical section. Split
    // across two, a second op could read IDLE between the first op's read and
    // its claim.
    //
    // The read is under mutex_ for the same reason every other system_info_ read
    // in this class is: it is the field's declared discipline. Every writer today
    // happens to land on the main thread — handle_status_update() and the gcode
    // acks all marshal through token.defer() — so an unlocked read here is
    // formally a race and practically quiet. Do not take that as licence to skip
    // the lock; the next background writer would make it loud.
    if (check_state) {
        if (auto e = state_preconditions_unlocked(); !e.success()) {
            return e;
        }
    } else if (auto e = unit_link_refusal(*this); !e.success()) {
        // A unit that does not answer refuses whichever gate its backend runs.
        return e;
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
                                                 const std::vector<int>* batch) {
    // Order of refusals is load-bearing and matches what check_preconditions()
    // has always produced: not-started, then busy, then print-active.
    if (auto e = claim_filament_op(op, filament_op_gate() == FilamentOpGate::Standard);
        !e.success()) {
        return e;
    }
    // Owns the claim from here. Every return below releases it, including the
    // print refusal — a claim that outlived a refused op would wedge the backend
    // into a permanent busy with no action to explain it.
    FilamentOpClaim claim(this);

    // Deliberately NOT under mutex_: this reads PrinterState, which has its own
    // synchronization and nothing in system_info_ to be atomic with, and the
    // claim already excludes a second op for the whole window.
    if (op_moves_toolhead(op)) {
        // Parking leaves no tool for a paused job to resume with, so a paused
        // job refuses it on every backend, whatever the others allow. A tool
        // change answers to a buried home only.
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

    // mutex_ is NOT held across the hook. The hooks issue gcode and Moonraker
    // JSON-RPC, several call emit_event() (which takes mutex_ to copy the
    // callback), and AD5X's unload re-enters eject_lane() which locks — holding
    // it here would deadlock on the first two and serialize the network on the
    // third. The claim is a flag, not a lock: a contending op is refused
    // immediately rather than blocked behind the send.
    if (batch != nullptr) {
        return do_filament_batch(*batch, op == FilamentOp::Load);
    }
    switch (op) {
    case FilamentOp::Load:
        return do_load_filament(arg);
    case FilamentOp::LoadMeasured:
        return do_load_filament_measured(arg);
    case FilamentOp::Unload:
        // The three sentinels name a target each backend resolves itself; any
        // other index must name a slot, or a backend that unloads whatever is
        // loaded would send its unload for a slot that does not exist.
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
    // Unsupported is the answer whatever state the backend is in, so it comes
    // before the gate's not-started and busy refusals.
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

AmsError AmsSubscriptionBackend::state_preconditions_unlocked() const {
    if (!running_) {
        return AmsErrorHelper::not_connected(std::string(backend_log_tag()) +
                                             " backend not started");
    }
    if (system_info_.is_busy()) {
        return AmsErrorHelper::busy(ams_action_to_string(system_info_.action));
    }
    // A calibration or tool cycle the printer is still running: Klipper would
    // queue the op behind it, to run unattended minutes later.
    if (tracked_run_active_.load()) {
        return AmsErrorHelper::busy("a device action");
    }
    return unit_link_refusal(*this);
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

AmsError AmsSubscriptionBackend::check_preconditions(bool requires_toolhead_motion) const {
    if (auto e = state_preconditions_unlocked(); !e.success()) {
        return e;
    }
    // Toolhead-motion ops (load/unload/tool-change) additionally refuse while a
    // print is active — no-motion ops (eject_lane, select, unlock) pass false.
    if (requires_toolhead_motion) {
        if (auto e = refuse_if_printing(); !e.success()) {
            return e;
        }
    }
    return AmsErrorHelper::success();
}

namespace {

/// Map a print-block verdict onto an AmsError. @p self_homes: the op would run a
/// firmware home now, so pausing is not a recovery to suggest.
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
    // A non-self-homing backend that reaches here is PRINTING, and pausing is a
    // recovery it can actually offer — say so instead of "finish or cancel".
    return AmsErrorHelper::print_active(is_paused, /*pause_allows_ops=*/!self_homes);
}

} // namespace

AmsError AmsSubscriptionBackend::refuse_if_printing(bool paused_blocks) const {
    // The AmsError face of print_blocks_filament_op(), which states the rule and
    // why each lifecycle answers as it does. Only the parts specific to being
    // the BACKEND end of it live here.
    //
    // This layer has to cover the window Layer 1 cannot. Layer 1
    // (helix::api::reject_homing_during_active_print) refuses every app-emitted
    // G28 while PRINTING or PAUSED, but it cannot see a `_G28` buried inside a
    // firmware macro, which is what filament_ops_self_home() reports and why a
    // self-homing backend is refused even while paused. Layer 1
    // also deliberately stops short of PREPARING — it would refuse the app's own
    // pre-start block, sent through execute_gcode() and free to contain a G28 —
    // so PREPARING has to be caught here or nowhere.
    //
    // api_ can be null in unit tests / cold-boot; when it is, print state is
    // unknown and we do not block (mirrors ensure_homed_then's null-client path).
    if (!api_) {
        return AmsErrorHelper::success();
    }
    const auto lifecycle = api_->printer_state().print_state().get_print_lifecycle();
    const bool self_homes = paused_blocks || paused_refuses_filament_ops();
    // print_blocks_filament_op() is the rule, shared with every surface that
    // greys a filament-op button. This function's job is to map its answer onto
    // an AmsError, not to decide it a second time.
    return refuse_print_block(backend_log_tag(), lifecycle,
                              print_blocks_filament_op(lifecycle, self_homes), self_homes);
}

AmsError AmsSubscriptionBackend::refuse_load_if_printing() const {
    if (!api_) {
        return AmsErrorHelper::success();
    }
    const auto lifecycle = api_->printer_state().print_state().get_print_lifecycle();
    // A homed toolhead skips the firmware's own home where the backend says so,
    // and the load then homes no more than a backend that never self-homes.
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
    // self_homes=true: PAUSED holds it too, the same span machine_motion_blocked greys.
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
    // Only an action the backend offers right now runs: one it no longer lists
    // (its hardware went away, its config changed) has no moves_machine answer
    // to gate it by.
    const auto actions = get_device_actions();
    const auto it = std::find_if(actions.begin(), actions.end(),
                                 [&](const auto& a) { return a.id == action_id; });
    if (it == actions.end()) {
        spdlog::warn("{} Refusing device action '{}': not offered now", backend_log_tag(),
                     action_id);
        return AmsErrorHelper::not_supported("Device action " + action_id);
    }
    // Listed but unavailable (no hardware for it, config still loading): every
    // caller is refused, the UI's own checks aside.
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
        // No connection: callers fall back to dispatching directly, so the
        // answer is not consulted. Report homed so no G28 is ever synthesized
        // against a printer we cannot talk to.
        return true;
    }
    return helix::toolhead_is_homed(api_->printer_state());
}

AmsError AmsSubscriptionBackend::ensure_homed_then(
    std::string gcode, helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const MoonrakerError&)> on_error, uint32_t timeout_ms,
    bool skip_homing, bool silent, std::optional<bool> caller_surfaces_errors,
    helix::SharedCallback<void(const MoonrakerError&)> on_predispatch_error,
    bool bypass_busy_gate) {
    // The homed answer comes from the live homed_axes subject, not an RPC:
    // toolhead is in the standing objects.subscribe set, so querying it again
    // would be a redundant round trip. skip_homing short-circuits the check
    // entirely -- toolhead_homed() is never called -- for firmware macros that
    // home themselves (CFS Fork variant). delegates_homing_to_printer()
    // short-circuits the same way when the printer-side system homes (AFC
    // auto_home) — no G28 from us.
    if (skip_homing || delegates_homing_to_printer() || toolhead_homed()) {
        return dispatch_payload(std::move(gcode), std::move(on_complete), std::move(on_error),
                                timeout_ms, silent, caller_surfaces_errors, bypass_busy_gate);
    }

    // An operation that needs a home just homes first, with no confirmation:
    // asking for the op is consent to the home it requires.
    spdlog::info("{} Sending G28 before operation", backend_log_tag());
    // A failure here happens BEFORE the payload ships, so it routes to
    // on_predispatch_error when the caller supplied one.
    auto pre_err = on_predispatch_error ? on_predispatch_error : on_error;

    // No API: emit the G28 through the VIRTUAL execute_gcode rather than
    // skipping it. api_ is null only in fixtures, and they override the
    // virtual to capture - routing around it here would make the unhomed
    // branch untestable and silently drop the G28 from the recorded sequence.
    // The real path below cannot use the virtual because it needs an error
    // callback and kHomingTimeoutMs, which the virtual forms do not take.
    // Fixtures are synchronous (no real RPC), so the AmsError the virtual
    // returns IS the only failure signal available here -- there is no async
    // MoonrakerError to forward, so a failure is translated into one.
    if (!api_) {
        AmsError g28_result = execute_gcode("G28");
        if (!g28_result.success()) {
            MoonrakerError synthetic;
            synthetic.type = MoonrakerErrorType::UNKNOWN;
            synthetic.message = g28_result.technical_msg;
            handle_dispatch_error(synthetic, pre_err);
            return AmsErrorHelper::success();
        }
        dispatch_payload(std::move(gcode), std::move(on_complete), std::move(on_error), timeout_ms,
                         silent, caller_surfaces_errors, bypass_busy_gate);
        return AmsErrorHelper::success();
    }

    auto token = lifetime_.token();
    api_->execute_gcode(
        "G28",
        [this, token, gcode = std::move(gcode), on_complete, on_error, timeout_ms, silent,
         caller_surfaces_errors, bypass_busy_gate]() {
            // L081 Mechanism C: the ack lands on a bg thread and dispatch_payload
            // touches api_/members. Marshal to main.
            token.defer("AmsSubscriptionBackend::ensure_homed_then_g28_success",
                        [this, gcode, on_complete, on_error, timeout_ms, silent,
                         caller_surfaces_errors, bypass_busy_gate]() {
                            dispatch_payload(gcode, on_complete, on_error, timeout_ms, silent,
                                             caller_surfaces_errors, bypass_busy_gate);
                        });
        },
        [this, token, pre_err](const MoonrakerError& err) {
            token.defer("AmsSubscriptionBackend::ensure_homed_then_g28_error",
                        [this, err, pre_err]() { handle_dispatch_error(err, pre_err); });
        },
        IMoonrakerAPI::kHomingTimeoutMs, /*silent=*/false, /*on_queued=*/nullptr,
        // The G28 error leg lands in handle_dispatch_error(), which without a
        // caller callback only logs and resets the action to IDLE. Its ownership
        // answer is the caller's, not this wrapper's — and on this leg the
        // caller's callback is pre_err.
        caller_surfaces_errors.value_or(pre_err != nullptr));

    return AmsErrorHelper::success();
}

void AmsSubscriptionBackend::handle_dispatch_error(
    const MoonrakerError& err, const helix::SharedCallback<void(const MoonrakerError&)>& on_error) {
    if (on_error) {
        on_error(err);
        return;
    }
    // A caller that passes no on_error gets the default unwind: log and reset
    // to IDLE so the UI doesn't get stuck on a "loading" spinner after a failed
    // G28/payload.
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
    // Default shape: dispatch through the 1-arg and 2-arg execute_gcode()
    // virtuals. ~20 fixtures override ONLY those two (see the
    // dispatch_payload() doc comment in the header); a payload with no
    // on_complete must reach the 1-arg override or those tests silently stop
    // capturing anything. Callers that pass no on_error/timeout_ms/silent
    // always land here.
    if (!on_error && timeout_ms == IMoonrakerAPI::kAmsOperationTimeoutMs && silent) {
        return on_complete ? execute_gcode(gcode, std::move(on_complete)) : execute_gcode(gcode);
    }

    const char* tag = backend_log_tag();
    auto token = lifetime_.token();

    // An error callback that only unwinds state, at the standard timeout, is
    // exactly the 4-arg execute_gcode() virtual's contract, so it goes through
    // that virtual: fixtures capture it there the way they capture the shapes
    // above. That virtual already runs the completion on main; the error leg
    // still hops here because a refusal for want of an IMoonrakerAPI arrives
    // synchronously, and handle_dispatch_error() takes mutex_.
    // A caller that reports errors itself or bypasses the busy gate needs the direct
    // path below: the virtual carries neither. With no API (fixtures) nothing is sent
    // either way, so both still capture through it.
    const bool needs_direct_send =
        api_ && (bypass_busy_gate || caller_surfaces_errors.value_or(on_error != nullptr));
    if (timeout_ms == IMoonrakerAPI::kAmsOperationTimeoutMs && !needs_direct_send) {
        return execute_gcode(
            gcode, std::move(on_complete),
            [this, token, on_error](const MoonrakerError& err) {
                token.defer("AmsSubscriptionBackend::dispatch_payload_error",
                            [this, err, on_error]() { handle_dispatch_error(err, on_error); });
            },
            silent);
    }

    // A caller asked for its own error/timeout/toast policy -- the hardcoded
    // virtuals above can't carry that (they fix kAmsOperationTimeoutMs and
    // silent=true, and their error handling only logs). Talk to IMoonrakerAPI
    // directly.
    if (!api_) {
        return refuse_dispatch_no_api(on_error);
    }

    // Captured from the CALLER's on_error, before the wrapper below makes the
    // callback we hand to IMoonrakerAPI unconditionally non-null. A caller that
    // passed none gets handle_dispatch_error()'s log-and-reset-to-IDLE, which no
    // user ever sees, so the `!!` router must keep the report. A caller whose
    // own on_error also only logs overrides this explicitly (CFS does). See
    // include/rpc_error_policy.h.
    const bool caller_surfaces = caller_surfaces_errors.value_or(on_error != nullptr);

    api_->execute_gcode(
        gcode,
        [tag, token, on_complete = std::move(on_complete)]() {
            spdlog::debug("{} G-code executed successfully", tag);
            if (!on_complete) {
                return;
            }
            // The answer lands on the libhv response thread, while the status
            // frames that arrived before it are still queued for main. A
            // completion that judges state (CFS reads the toolhead switch) must
            // run behind them, on main, or it reads values those frames are
            // about to replace.
            token.defer("AmsSubscriptionBackend::dispatch_payload_complete",
                        [on_complete]() { on_complete(); });
        },
        [this, token, on_error](const MoonrakerError& err) {
            // L081 Mechanism C: this lands on the libhv response thread and
            // touches system_info_/mutex_ (default path) or arbitrary caller
            // logic (on_error). Marshal to main either way.
            token.defer("AmsSubscriptionBackend::dispatch_payload_error",
                        [this, err, on_error]() { handle_dispatch_error(err, on_error); });
        },
        timeout_ms, silent, /*on_queued=*/nullptr, caller_surfaces, bypass_busy_gate);
    return AmsErrorHelper::success();
}

AmsError AmsSubscriptionBackend::clear_fault(int /*slot_index*/) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (system_info_.action != AmsAction::ERROR) {
            return AmsErrorHelper::success();
        }
        if (!fault_is_own_locked()) {
            return AmsErrorHelper::not_supported("Clearing a fault the firmware reports");
        }
        system_info_.action = AmsAction::IDLE;
        system_info_.operation_detail.clear();
        on_fault_cleared_locked();
    }
    spdlog::info("{} Fault cleared: ERROR -> IDLE", backend_log_tag());
    emit_event(EVENT_STATE_CHANGED);
    return AmsErrorHelper::success();
}

AmsError AmsSubscriptionBackend::execute_gcode(const std::string& gcode) {
    if (!api_) {
        return AmsErrorHelper::not_connected("IMoonrakerAPI not available");
    }
    const char* tag = backend_log_tag();
    spdlog::info("{} Executing G-code: {}", tag, gcode);
    api_->execute_gcode(
        gcode, [tag]() { spdlog::debug("{} G-code executed successfully", tag); },
        [tag, gcode](const MoonrakerError& err) {
            if (err.type == MoonrakerErrorType::TIMEOUT) {
                spdlog::warn("{} G-code response timed out (may still be running): {}", tag, gcode);
            } else if (err.type == MoonrakerErrorType::NOT_READY) {
                // IMoonrakerAPI already logs a [warning] when refusing g-code on a halted
                // Klipper. AD5X-IFS retries _IFS_VARS on every Adventurer5M.json poll, so
                // duplicating at [error] floods the log post-halt.
                spdlog::debug("{} G-code skipped (Klipper halted): {}", tag, gcode);
            } else {
                spdlog::error("{} G-code failed: {} - {}", tag, gcode, err.message);
            }
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs,
        // silent=true: the phase tracker + IFS_STATUS own operation completion,
        // so the RPC timeout is advisory for these long macros. A cold-start
        // load can legitimately run past the 300s ceiling (heat-from-cold +
        // load + double purge + clean), completing fine ~47s later — silent suppresses ONLY the
        // false REQUEST_TIMEOUT toast and the tracker's generic fallback.
        /*silent=*/true, /*on_queued=*/nullptr,
        // caller_surfaces_errors=false: the error_cb above only writes to the
        // log, which the user never sees. Declaring otherwise would silence
        // GcodeErrorRouter, so a real AFC/Happy Hare/CFS macro rejection would
        // reach nobody. With this false, Klipper's `!!` broadcast stays free to
        // surface it. See include/rpc_error_policy.h.
        /*caller_surfaces_errors=*/false);
    return AmsErrorHelper::success();
}

AmsError AmsSubscriptionBackend::execute_gcode(const std::string& gcode,
                                               helix::SharedCallback<void()> on_complete) {
    // silent=true: completion is owned by the phase tracker + IFS_STATUS, not
    // the RPC return, so the advisory 300s timeout must not surface a false
    // "timed out" toast for a legitimately-long macro,
    // along with the tracker's generic fallback.
    return AmsSubscriptionBackend::execute_gcode(gcode, std::move(on_complete), nullptr,
                                                 /*silent=*/true);
}

AmsError AmsSubscriptionBackend::execute_gcode(
    const std::string& gcode, helix::SharedCallback<void()> on_complete,
    helix::SharedCallback<void(const MoonrakerError&)> on_error, bool silent) {
    if (!api_) {
        // The send never went out, but on_error still owes the caller its
        // unwind: an optimistic AmsAction set before this dispatch stays set
        // forever if only the return value reports the refusal. Callers may
        // hold mutex_ here, so this leg touches no backend state itself.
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
            // The answer lands on the libhv response thread, while the status
            // frames that arrived before it are still queued for main. The
            // completion runs behind them, on main, so it judges the state
            // those frames report rather than the state they are about to
            // replace.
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
            // Same thread and ordering as the completion. A refusal can also
            // arrive synchronously, on the caller's stack, while it holds
            // mutex_.
            token.defer("AmsSubscriptionBackend::execute_gcode_error",
                        [on_error, err]() { on_error(err); });
        },
        IMoonrakerAPI::kAmsOperationTimeoutMs, silent, /*on_queued=*/nullptr,
        // caller_surfaces_errors=false: on_error unwinds caller state but does
        // not put anything on screen, so declaring otherwise would silence
        // GcodeErrorRouter and a real macro rejection would reach nobody.
        // See include/rpc_error_policy.h.
        /*caller_surfaces_errors=*/false);
    return AmsErrorHelper::success();
}

void AmsSubscriptionBackend::wait_out_script(
    helix::SharedCallback<void()> on_ended,
    helix::SharedCallback<void(const MoonrakerError&)> on_error) {
    spdlog::warn("{} A script outlasted its answer; waiting for Klipper to finish it",
                 backend_log_tag());
    execute_gcode(
        "M400", on_ended,
        [this, on_ended, on_error](const MoonrakerError& err) {
            if (err.command_may_still_run()) {
                wait_out_script(on_ended, on_error);
            } else {
                on_error(err);
            }
        },
        /*silent=*/true);
}

} // namespace helix
