// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "filament_insert_watcher.h"

#include "ui_ams_context_menu.h"
#include "ui_ams_edit_overlay.h"
#include "ui_external_spool_menu.h"
#include "ui_insert_notice.h"
#include "ui_nav.h"
#include "ui_panel_spoolman.h"

#include "ams_backend.h"
#include "ams_insert_signals.h"
#include "ams_state.h"
#include "app_globals.h"
#include "connection_state.h"
#include "core/timer_guard.h"
#include "filament_insert_policy.h"
#include "filament_sensor_manager.h"
#include "print_lifecycle_state.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix {

namespace {

std::optional<bool> sensed_presence() {
    auto& mgr = FilamentSensorManager::instance();
    return manual_load_presence(lv_subject_get_int(mgr.get_entry_detected_subject()),
                                lv_subject_get_int(mgr.get_toolhead_detected_subject()));
}

/// What an insert is judged on for a backend without its own reading: the slot status,
/// on lanes with a prep sensor.
std::optional<bool> presence_from_slot_status(const AmsBackend& backend, int slot_index) {
    if (!backend.slot_has_prep_sensor(slot_index)) {
        return std::nullopt;
    }
    return slot_status_reports_filament(backend.get_slot_info(slot_index).status);
}

/// The slot the open spool list fills, if one is open for a slot.
std::optional<int> list_open_for() {
    const SpoolmanPanel* list = lazy_global_if_exists<SpoolmanPanel>();
    return list ? list->choosing_for() : std::nullopt;
}

/// The editor is still open while something (QR scanner, keyboard) covers it, and
/// reopening it then would replace the edit in progress. A spool list open to fill a place
/// counts too: the user is choosing what the editor would ask for.
bool editor_open() {
    lv_obj_t* root = ui::get_ams_edit_overlay().get_root();
    return (root && (nav::is_in_stack(root) || nav::is_push_pending(root))) || list_open_for();
}

/// The slot the open list fills, or the open editor edits.
bool editor_open_on(int slot_index) {
    return editor_open() &&
           list_open_for().value_or(ui::get_ams_edit_overlay().place_slot()) == slot_index;
}

constexpr uint32_t kRecheckMs = 250;

} // namespace

FilamentInsertWatcher::FilamentInsertWatcher(IMoonrakerAPI* api) : api_(api) {}

FilamentInsertWatcher::~FilamentInsertWatcher() {
    ui::lv_timer_cancel_safe(recheck_timer_);
}

bool FilamentInsertWatcher::has_held_insert() const {
    return sensor_held_ ||
           std::find(lane_held_.begin(), lane_held_.end(), true) != lane_held_.end();
}

void FilamentInsertWatcher::sync_recheck_timer() {
    if (has_held_insert()) {
        if (!recheck_timer_) {
            recheck_timer_ = lv_timer_create(
                [](lv_timer_t* t) {
                    static_cast<FilamentInsertWatcher*>(lv_timer_get_user_data(t))->recheck_held();
                },
                kRecheckMs, this);
        }
    } else if (recheck_timer_) {
        ui::lv_timer_cancel_safe(recheck_timer_);
        recheck_timer_ = nullptr;
    }
}

void FilamentInsertWatcher::recheck_held() {
    on_ams_changed();
    if (sensor_held_) {
        on_sensor_changed();
    }
    sync_recheck_timer();
}

void FilamentInsertWatcher::start() {
    auto& ams = AmsState::instance();
    ams_observer_ = ui::observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](FilamentInsertWatcher* self, int) { self->on_ams_changed(); },
        ams.get_subjects_lifetime());

    auto& sensors = FilamentSensorManager::instance();
    auto on_sensor = [](FilamentInsertWatcher* self, int) { self->on_sensor_changed(); };
    entry_observer_ = ui::observe<int>(sensors.get_entry_detected_subject(), this, on_sensor,
                                       sensors.subjects_lifetime());
    toolhead_observer_ = ui::observe<int>(sensors.get_toolhead_detected_subject(), this, on_sensor,
                                          sensors.subjects_lifetime());

    auto on_reseed = [](FilamentInsertWatcher* self, int) { self->reseed(); };
    auto& net = get_printer_state().network_state();
    connection_observer_ = ui::observe<int>(net.get_printer_connection_state_subject(), this,
                                            on_reseed, get_printer_state().get_subjects_lifetime());
    klippy_observer_ = ui::observe<int>(net.get_klippy_state_subject(), this, on_reseed,
                                        get_printer_state().get_subjects_lifetime());
    config_observer_ = ui::observe<int>(sensors.get_config_revision_subject(), this, on_reseed,
                                        sensors.subjects_lifetime());
}

void FilamentInsertWatcher::fill_guards(FilamentInsertContext& ctx) const {
    const auto action =
        static_cast<AmsAction>(lv_subject_get_int(AmsState::instance().get_ams_action_subject()));
    const auto& macro = get_printer_state().app_macro_activity();
    ctx.print_active = job_holds_machine(get_printer_state().print_state().get_print_lifecycle());
    ctx.operation_busy = ams_action_is_busy(action) || macro.recently_active();
    ctx.unload_busy = ams_action_is_unload(action) || macro.unload_active();
    ctx.setting_enabled = SettingsManager::instance().get_filament_auto_open_editor();
    ctx.editor_open = editor_open();
}

void FilamentInsertWatcher::reseed() {
    // A reconnect, a Klipper restart or a sensor reconfiguration moves readings
    // without anyone inserting filament; whatever arrives next is a snapshot.
    lane_prev_.assign(lane_prev_.size(), std::nullopt);
    lane_waiting_.assign(lane_waiting_.size(), false);
    lane_held_.assign(lane_held_.size(), false);
    sensor_prev_.reset();
    sensor_held_ = false;
    sync_recheck_timer();
    ui::release_all_insert_prompts();
}

void FilamentInsertWatcher::on_ams_changed() {
    auto* backend = AmsState::instance().get_backend();
    if (!backend) {
        lane_prev_.clear();
        lane_held_.clear();
        sync_recheck_timer();
        return;
    }
    FilamentInsertContext ctx;
    fill_guards(ctx);

    const int open_slot = judge_lanes(*backend, ctx);
    if (open_slot >= 0) {
        open_lane(open_slot);
    }
    sync_recheck_timer();
}

int FilamentInsertWatcher::judge_lanes(const AmsBackend& backend, FilamentInsertContext ctx) {
    const IInsertSignals* const signals = backend.as<IInsertSignals>();
    const int count = std::max(0, backend.get_system_info().total_slots);
    lane_prev_.resize(count);
    lane_waiting_.resize(count, false);
    lane_held_.resize(count, false);
    int open_slot = -1;
    for (int i = 0; i < count; ++i) {
        ctx.is_present =
            signals ? signals->slot_insert_presence(i) : presence_from_slot_status(backend, i);
        // An insert held for the lane's tag reader is judged as the edge it was.
        const bool waiting = lane_waiting_[i];
        const bool held = lane_held_[i];
        ctx.editor_on_holder = ctx.editor_open && editor_open_on(i);
        ctx.was_present = (waiting || held) ? std::optional<bool>(false) : lane_prev_[i];
        lane_prev_[i] = ctx.is_present;
        lane_waiting_[i] = false;
        lane_held_[i] = false;
        if (insert_held(ctx)) {
            lane_held_[i] = true;
            // The editor prompts only once the guard clears and claims then.
            if (waiting) {
                ui::release_insert_prompt(i);
            }
            continue;
        }
        if (!should_open_editor_on_insert(ctx)) {
            // A held insert a guard now blocks gets no prompt from the editor,
            // so it gives the claim back.
            if (waiting || ctx.is_present != true) {
                ui::release_insert_prompt(i);
            }
            continue;
        }
        switch (lane_insert_action(
            signals ? signals->slot_insert_identity(i) : InsertIdentity::NotRead, waiting)) {
        case InsertEditorAction::Wait:
            lane_waiting_[i] = true;
            ui::claim_insert_prompt(i);
            break;
        case InsertEditorAction::Open:
            // The editor is this insert's one prompt. Only the first lane to
            // fill opens it; later ones are not queued and claim nothing.
            if (open_slot < 0) {
                open_slot = i;
                ui::claim_insert_prompt(i);
            } else {
                ui::release_insert_prompt(i);
            }
            break;
        case InsertEditorAction::Ignore:
            ui::release_insert_prompt(i);
            break;
        }
    }
    return open_slot;
}

bool FilamentInsertWatcher::judge_sensor(FilamentInsertContext ctx) {
    // An insert held for a guard is judged as the edge it was.
    ctx.was_present = sensor_held_ ? std::optional<bool>(false) : sensor_prev_;
    sensor_prev_ = ctx.is_present;
    sensor_held_ = insert_held(ctx);
    return !sensor_held_ && should_open_editor_on_insert(ctx);
}

void FilamentInsertWatcher::on_sensor_changed() {
    FilamentInsertContext ctx;
    ctx.is_present = sensed_presence();

    // With an AMS in charge its lanes (or an operation) own the filament; only a
    // printer without one, or with bypass engaged, is hand-fed.
    auto& ams = AmsState::instance();
    if (ams.get_backend() && !ams.any_bypass_active()) {
        sensor_prev_ = ctx.is_present;
        sensor_held_ = false;
        return;
    }
    fill_guards(ctx);
    ctx.editor_on_holder = ctx.editor_open && editor_open_on(ui::kExternalSpoolSlot);
    if (judge_sensor(ctx)) {
        open_external();
    }
    sync_recheck_timer();
}

void FilamentInsertWatcher::open_lane(int slot_index) {
    spdlog::info("[FilamentInsertWatcher] Filament inserted in slot {}, opening editor",
                 slot_index);
    ui::open_slot_editor(lv_screen_active(), api_, slot_index);
}

void FilamentInsertWatcher::open_external() {
    spdlog::info(
        "[FilamentInsertWatcher] Filament inserted by hand, opening external spool editor");
    ui::open_external_spool_editor(lv_screen_active());
}

} // namespace helix
