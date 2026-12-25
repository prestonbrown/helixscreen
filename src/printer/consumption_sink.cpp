// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "consumption_sink.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "filament_database.h"
#include "lane_source_store.h"
#include "load_cell_manager.h"
#include "lvgl/lvgl.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>

namespace helix {

namespace {
constexpr uint32_t kPersistIntervalMs = 60'000;
constexpr float kDeltaWriteThresholdG = 0.05f;
constexpr float kRebaselineThresholdG = 0.5f;

// Neither SlotInfo nor the external spool carries a diameter, so every spool is
// metered at the diameter the printer's extruder is configured for.
float printer_filament_diameter_mm() {
    return get_printer_state().get_discovery().filament_diameter_mm();
}

// The counted weight files as the bypass lane's Metered record so resolve()
// ranks a live meter above the weight a manual edit left - the same source
// AmsBackend::update_slot_weight files for a slot.
void file_metered_weight(float remaining_weight_g, float total_weight_g) {
    helix::ams::Observation metered(helix::ams::ObservationSource::Metered);
    if (remaining_weight_g >= 0.0F) {
        metered.remaining_weight_g = remaining_weight_g;
    }
    if (total_weight_g >= 0.0F) {
        metered.total_weight_g = total_weight_g;
    }
    helix::ams::ingest(helix::ams::kBypassLaneId, metered);
}
} // namespace

std::string_view ExternalSpoolSink::name() const {
    return "external";
}

bool ExternalSpoolSink::is_trackable() const {
    return active_;
}

uint32_t ExternalSpoolSink::persist_interval_ms() const {
    return persist_interval_override_ms_ ? persist_interval_override_ms_ : kPersistIntervalMs;
}

void ExternalSpoolSink::snapshot(float filament_used_mm) {
    active_ = false;

    // If a spool weight load cell is available, use it as the source of truth instead.
    if (sensors::LoadCellManager::instance().has_spool_weight_load_cell()) {
        return;
    }

    auto info_opt = AmsState::instance().raw_external_spool_info();
    if (!info_opt.has_value()) {
        spdlog::debug("[ConsumptionSink:external] No external spool; skipping");
        return;
    }
    const auto& info = *info_opt;
    if (info.spoolman_id != 0) {
        spdlog::debug("[ConsumptionSink:external] Spoolman-linked (id={}); skipping",
                      info.spoolman_id);
        return;
    }
    if (info.remaining_weight_g < 0.0f) {
        spdlog::debug("[ConsumptionSink:external] Unknown remaining weight; skipping");
        return;
    }
    auto material = filament::find_material(info.material);
    if (!material.has_value() || material->density_g_cm3 <= 0.0f) {
        spdlog::warn("[ConsumptionSink:external] Cannot resolve density for material '{}'; "
                     "consumption tracking disabled for this print",
                     info.material);
        return;
    }
    density_g_cm3_ = material->density_g_cm3;
    diameter_mm_ = printer_filament_diameter_mm();
    snapshot_mm_ = filament_used_mm;
    snapshot_weight_g_ = info.remaining_weight_g;
    last_written_weight_g_ = info.remaining_weight_g;
    last_persisted_weight_g_ = info.remaining_weight_g;
    last_persist_tick_ms_ = lv_tick_get();
    active_ = true;
    spdlog::info("[ConsumptionSink:external] Snapshot: material={}, density={} g/cm3, "
                 "weight={} g, filament_used_mm={}",
                 info.material, density_g_cm3_, snapshot_weight_g_, snapshot_mm_);
}

void ExternalSpoolSink::apply_delta(float filament_used_mm) {
    if (!active_) {
        return;
    }

    auto info_opt = AmsState::instance().raw_external_spool_info();
    if (!info_opt.has_value()) {
        return;
    }
    SlotInfo info = *info_opt;

    // Same rule as a slot: a linked spool's server tracks its own consumption,
    // and the poll re-fetches that number, so a local meter would only fight
    // it. Re-evaluated each tick because the user can link mid-print.
    if (info.spoolman_id != 0) {
        spdlog::info("[ConsumptionSink:external] Spoolman-linked mid-stream (id={}); pausing",
                     info.spoolman_id);
        active_ = false;
        return;
    }

    // External-write detection: the record moved away from what this sink last
    // wrote to it (a user edit, another client). Treat it as authoritative.
    if (std::abs(info.remaining_weight_g - last_persisted_weight_g_) > kRebaselineThresholdG) {
        spdlog::info("[ConsumptionSink:external] External write detected (was {} g, now "
                     "{} g); rebaselining",
                     last_persisted_weight_g_, info.remaining_weight_g);
        rebaseline(filament_used_mm);
        return;
    }

    float consumed_mm = filament_used_mm - snapshot_mm_;
    if (consumed_mm < 0.0f) {
        // filament_used was reset under us (e.g. new print). Rebase.
        snapshot_mm_ = filament_used_mm;
        snapshot_weight_g_ = last_written_weight_g_;
        return;
    }

    float consumed_g = filament::length_to_weight_g(consumed_mm, density_g_cm3_, diameter_mm_);
    float new_remaining_g = snapshot_weight_g_ - consumed_g;
    if (new_remaining_g < 0.0f) {
        new_remaining_g = 0.0f;
    }

    // Avoid noise writes for sub-gram changes the UI can't show anyway.
    if (std::abs(new_remaining_g - last_written_weight_g_) < kDeltaWriteThresholdG) {
        return;
    }

    file_metered_weight(new_remaining_g, info.total_weight_g);
    AmsState::instance().refresh_external_spool();
    last_written_weight_g_ = new_remaining_g;

    // Throttled write of the bypass record (crash-safety).
    if (lv_tick_elaps(last_persist_tick_ms_) >= persist_interval_ms()) {
        persist(info);
    }
}

void ExternalSpoolSink::persist(SlotInfo info) {
    info.remaining_weight_g = last_written_weight_g_;
    AmsState::instance().set_external_spool_info(info);
    last_persisted_weight_g_ = last_written_weight_g_;
    last_persist_tick_ms_ = lv_tick_get();
}

void ExternalSpoolSink::flush() {
    auto info_opt = AmsState::instance().raw_external_spool_info();
    if (!info_opt.has_value() || !active_) {
        return;
    }
    if (std::abs(last_written_weight_g_ - last_persisted_weight_g_) < kDeltaWriteThresholdG) {
        return;
    }
    persist(*info_opt);
}

void ExternalSpoolSink::rebaseline(float filament_used_mm) {
    auto info_opt = AmsState::instance().raw_external_spool_info();
    if (!info_opt.has_value()) {
        active_ = false;
        return;
    }
    snapshot_mm_ = filament_used_mm;
    snapshot_weight_g_ = info_opt->remaining_weight_g;
    last_written_weight_g_ = info_opt->remaining_weight_g;
    last_persisted_weight_g_ = info_opt->remaining_weight_g;
    // The record's number is now the meter's baseline, so the lane's Metered
    // record must say so - otherwise resolve() keeps showing the count the
    // external write just replaced.
    file_metered_weight(info_opt->remaining_weight_g, info_opt->total_weight_g);
}

// ---------------------------------------------------------------------------
// AmsSlotSink
// ---------------------------------------------------------------------------

AmsSlotSink::AmsSlotSink(int backend_index, int slot_index)
    : backend_index_(backend_index), slot_index_(slot_index),
      name_("ams:" + std::to_string(backend_index) + ":" + std::to_string(slot_index)) {}

std::string_view AmsSlotSink::name() const {
    return name_;
}

bool AmsSlotSink::is_trackable() const {
    return active_;
}

uint32_t AmsSlotSink::persist_interval_ms() const {
    return persist_interval_override_ms_ ? persist_interval_override_ms_ : kPersistIntervalMs;
}

std::optional<SlotInfo> AmsSlotSink::current_info() const {
    AmsBackend* backend = AmsState::instance().get_backend(backend_index_);
    if (!backend) {
        return std::nullopt;
    }
    return backend->get_slot_info(slot_index_);
}

void AmsSlotSink::snapshot(float filament_used_mm) {
    active_ = false;
    AmsBackend* backend = AmsState::instance().get_backend(backend_index_);
    if (!backend) {
        spdlog::debug("[ConsumptionSink:{}] Backend not registered; skipping", name_);
        return;
    }
    if (backend->tracks_consumption_natively()) {
        spdlog::debug("[ConsumptionSink:{}] Backend tracks consumption natively; skipping", name_);
        return;
    }
    auto info_opt = current_info();
    if (!info_opt.has_value()) {
        spdlog::debug("[ConsumptionSink:{}] Slot info unavailable; skipping", name_);
        return;
    }
    const auto& info = *info_opt;
    if (info.remaining_weight_g < 0.0f) {
        spdlog::debug("[ConsumptionSink:{}] Unknown remaining weight; skipping", name_);
        return;
    }
    if (info.spoolman_id != 0) {
        spdlog::debug("[ConsumptionSink:{}] Spoolman-linked (id={}); skipping", name_,
                      info.spoolman_id);
        return;
    }
    auto material = filament::find_material(info.material);
    if (!material.has_value() || material->density_g_cm3 <= 0.0f) {
        spdlog::warn("[ConsumptionSink:{}] Cannot resolve density for material '{}'; "
                     "consumption tracking disabled for this print",
                     name_, info.material);
        return;
    }
    density_g_cm3_ = material->density_g_cm3;
    diameter_mm_ = printer_filament_diameter_mm();
    snapshot_mm_ = filament_used_mm;
    snapshot_weight_g_ = info.remaining_weight_g;
    last_written_weight_g_ = info.remaining_weight_g;
    last_persisted_weight_g_ = info.remaining_weight_g;
    last_persist_tick_ms_ = lv_tick_get();
    active_ = true;
    spdlog::info("[ConsumptionSink:{}] Snapshot: material={}, density={} "
                 "g/cm3, weight={} g, filament_used_mm={}",
                 name_, info.material, density_g_cm3_, snapshot_weight_g_, snapshot_mm_);
}

void AmsSlotSink::apply_delta(float filament_used_mm) {
    if (!active_) {
        return;
    }
    AmsBackend* backend = AmsState::instance().get_backend(backend_index_);
    if (!backend) {
        active_ = false;
        return;
    }
    auto info_opt = current_info();
    if (!info_opt.has_value()) {
        active_ = false;
        return;
    }
    SlotInfo info = *info_opt;

    // Re-evaluate gating each tick: user may link to Spoolman mid-print, or
    // the backend may flip native-tracking (unlikely but cheap). Stop
    // decrementing without flushing — last_written_weight_g_ is already the
    // latest we applied.
    if (info.spoolman_id != 0 || backend->tracks_consumption_natively()) {
        spdlog::info("[ConsumptionSink:{}] Slot became untrackable mid-stream "
                     "(spoolman_id={}, native={}); pausing",
                     name_, info.spoolman_id, backend->tracks_consumption_natively());
        active_ = false;
        return;
    }

    // External-write detection: someone other than us changed
    // remaining_weight_g between ticks (user edit, Spoolman poll that didn't
    // also set spoolman_id, etc.). Rebase from their value.
    if (externally_written(info.remaining_weight_g)) {
        spdlog::info("[ConsumptionSink:{}] External write detected (was {} g, now "
                     "{} g); rebaselining",
                     name_, last_written_weight_g_, info.remaining_weight_g);
        rebaseline(filament_used_mm);
        return;
    }

    float consumed_mm = filament_used_mm - snapshot_mm_;
    if (consumed_mm < 0.0f) {
        // Filament-used reset (new print). Rebase.
        snapshot_mm_ = filament_used_mm;
        snapshot_weight_g_ = last_written_weight_g_;
        return;
    }

    float consumed_g = filament::length_to_weight_g(consumed_mm, density_g_cm3_, diameter_mm_);
    float new_remaining_g = std::max(0.0f, snapshot_weight_g_ - consumed_g);

    if (std::abs(new_remaining_g - info.remaining_weight_g) < kDeltaWriteThresholdG) {
        return;
    }

    info.remaining_weight_g = new_remaining_g;
    const bool persist_now = lv_tick_elaps(last_persist_tick_ms_) >= persist_interval_ms();
    // Weight-only update: must NOT re-emit material/color or re-lock identity.
    // apply_user_edit() here would rewrite the firmware store on every persist and
    // revert externally-set materials (#981).
    backend->update_slot_weight(slot_index_, info.remaining_weight_g, info.total_weight_g,
                                /*persist=*/persist_now);
    if (persist_now) {
        last_persist_tick_ms_ = lv_tick_get();
        last_persisted_weight_g_ = new_remaining_g;
    }
    last_written_weight_g_ = new_remaining_g;
}

void AmsSlotSink::flush() {
    // Only persist sinks that actually tracked consumption this print. The
    // tracker registers ONE sink per slot and flush_all_sinks() flushes every
    // one at PAUSE/COMPLETE (filament_consumption_tracker.cpp) — without this
    // guard a flush fires a per-slot weight persist for slots that were never
    // tracked (unknown weight / Spoolman-linked / no consumption), churning the
    // override store and, before the weight-only split, rewriting Adventurer5M
    // .json for every slot at pause (the #981 revert trigger). active_ is set in
    // snapshot() and cleared when a slot goes untrackable mid-print.
    if (!active_) {
        return;
    }
    AmsBackend* backend = AmsState::instance().get_backend(backend_index_);
    if (!backend) {
        return;
    }
    auto info_opt = current_info();
    if (!info_opt.has_value()) {
        return;
    }
    // The slot may show its record's weight rather than the meter's (see
    // externally_written()), so the meter's own number is the one to save.
    const float remaining_g = externally_written(info_opt->remaining_weight_g)
                                  ? info_opt->remaining_weight_g
                                  : last_written_weight_g_;
    // A lane the meter has not moved since its last persist already holds this
    // weight on the printer, so rewriting it is a printer write with nothing in it.
    if (std::abs(remaining_g - last_persisted_weight_g_) < kDeltaWriteThresholdG) {
        return;
    }
    // Weight-only flush (see apply_delta) — identity must not be re-asserted.
    backend->update_slot_weight(slot_index_, remaining_g, info_opt->total_weight_g,
                                /*persist=*/true);
    last_written_weight_g_ = remaining_g;
    last_persisted_weight_g_ = remaining_g;
    last_persist_tick_ms_ = lv_tick_get();
}

bool AmsSlotSink::externally_written(float remaining_weight_g) const {
    return std::abs(remaining_weight_g - last_written_weight_g_) > kRebaselineThresholdG &&
           std::abs(remaining_weight_g - last_persisted_weight_g_) > kRebaselineThresholdG;
}

void AmsSlotSink::rebaseline(float filament_used_mm) {
    auto info_opt = current_info();
    if (!info_opt.has_value()) {
        active_ = false;
        return;
    }
    snapshot_mm_ = filament_used_mm;
    snapshot_weight_g_ = info_opt->remaining_weight_g;
    last_written_weight_g_ = info_opt->remaining_weight_g;
    last_persisted_weight_g_ = info_opt->remaining_weight_g;
}

} // namespace helix
