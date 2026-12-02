// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_lane_pull_out_modal.h"

#include "ui_ams_context_menu.h"
#include "ui_toast_manager.h"

#include "ams_backend.h"
#include "ams_state.h"
#include "core/observer_factory.h"
#include "display_numbering.h"
#include "filament_op_slot_resolver.h"
#include "widget_subjects.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <memory>

namespace helix::ui {

namespace {
// Bound only by the modal's XML and written only by populate(), so the subjects
// stay up across a printer switch; the next instance reads them where they are.
helix::WidgetSubjects s_subjects{"AmsLanePullOutModalSubjects",
                                 StaticSubjectRegistry::Lifetime::Process};

/// The unit holding @p slot, by its display name; empty when it has none.
std::string unit_name_for(const AmsSystemInfo& info, int slot) {
    const AmsUnit* unit = info.unit_for_slot(slot);
    return unit ? unit_display_name(*unit, unit->unit_index) : std::string{};
}

/// One accepted unload being watched for its end, and then the lane its toast
/// opens. One at a time: a newer unload replaces it.
struct UnloadWatch {
    int slot = -1;
    AmsLanePullOutModal::LoadBack load_back;
    bool seen_running = false;
    bool active = false;
    ObserverGuard revision_observer;
    ObserverGuard backend_observer;

    /// Re-read the backend and act once the unload has an outcome. Runs inside an
    /// observer callback, so it only stops acting; the guards go on the next watch.
    void check() {
        if (!active) {
            return;
        }
        AmsBackend* backend = AmsState::instance().get_backend();
        if (!backend) {
            active = false;
            return;
        }
        const AmsSystemInfo info = backend->get_system_info();
        const SlotInfo slot_info = backend->get_slot_info(slot);
        switch (AmsLanePullOutModal::unload_progress(info, slot_info, slot, seen_running)) {
        case AmsLanePullOutModal::UnloadProgress::NotStarted:
            return;
        case AmsLanePullOutModal::UnloadProgress::Running:
            seen_running = true;
            return;
        case AmsLanePullOutModal::UnloadProgress::Dropped:
            spdlog::debug("[AmsLanePullOutModal] Unload of slot {} ended with nothing to pull",
                          slot);
            active = false;
            return;
        case AmsLanePullOutModal::UnloadProgress::Finished:
            active = false;
            toast(*backend, info);
            return;
        }
    }

    void toast(const AmsBackend& backend, const AmsSystemInfo& info) const {
        const std::string lane = AmsContextMenu::lane_label_for(&backend, slot);
        const std::string unit = unit_name_for(info, slot);
        const std::string message =
            unit.empty()
                ? fmt::format(fmt::runtime(lv_tr("{} stays in the unit until you remove it.")),
                              lane)
                : fmt::format(fmt::runtime(lv_tr("{} stays in {} until you remove it.")), lane,
                              unit);
        ToastManager::instance().show_with_action(ToastSeverity::INFO, message.c_str(),
                                                  lv_tr("Remove filament"), open_offer, nullptr,
                                                  10000);
    }

    static void open_offer(void* /*user_data*/);
};

UnloadWatch& unload_watch() {
    static UnloadWatch watch;
    return watch;
}

void UnloadWatch::open_offer(void* /*user_data*/) {
    const UnloadWatch& watch = unload_watch();
    if (watch.slot >= 0) {
        AmsLanePullOutModal::show_for(watch.slot, watch.load_back);
    }
}
} // namespace

helix::Subject AmsLanePullOutModal::prompt_subject_;
char AmsLanePullOutModal::prompt_buf_[192]{};
helix::Subject AmsLanePullOutModal::done_subject_;
char AmsLanePullOutModal::done_buf_[160]{};
helix::Subject AmsLanePullOutModal::lane_subject_;
char AmsLanePullOutModal::lane_buf_[64]{};
helix::Subject AmsLanePullOutModal::state_subject_;
helix::Subject AmsLanePullOutModal::empty_subject_;
helix::Subject AmsLanePullOutModal::load_blocked_subject_;
helix::Subject AmsLanePullOutModal::color_subject_;

AmsLanePullOutModal::AmsLanePullOutModal(int slot, LoadBack load_back)
    : slot_(slot), load_back_(std::move(load_back)) {
    init_subjects();
}

void AmsLanePullOutModal::init_subjects() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_STRING(prompt_subject_, prompt_buf_, "", "ams_pull_out_prompt",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(done_subject_, done_buf_, "", "ams_pull_out_done", s_subjects);
        UI_MANAGED_SUBJECT_STRING(lane_subject_, lane_buf_, "", "ams_pull_out_lane", s_subjects);
        UI_MANAGED_SUBJECT_INT(state_subject_, 0, "ams_pull_out_state", s_subjects);
        UI_MANAGED_SUBJECT_INT(empty_subject_, 0, "ams_pull_out_empty", s_subjects);
        UI_MANAGED_SUBJECT_INT(load_blocked_subject_, 1, "ams_pull_out_load_blocked", s_subjects);
        UI_MANAGED_SUBJECT_COLOR(color_subject_, lv_color_hex(kAmsDefaultSlotColor),
                                 "ams_pull_out_color", s_subjects);
    });
}

bool AmsLanePullOutModal::needs_hand_pull_out(const AmsSystemInfo& info, int slot) {
    const AmsUnit* unit = info.unit_for_slot(slot);
    return unit && unit->unload_leaves_strand_gripped;
}

AmsLanePullOutModal::Stage AmsLanePullOutModal::stage_for(const SlotInfo& slot) {
    return slot_presence(slot) == std::optional<bool>(false) ? Stage::Empty : Stage::Pull;
}

AmsLanePullOutModal::UnloadProgress AmsLanePullOutModal::unload_progress(const AmsSystemInfo& info,
                                                                         const SlotInfo& slot,
                                                                         int slot_index,
                                                                         bool seen_running) {
    if (info.operation_working_slot == slot_index) {
        return UnloadProgress::Running;
    }
    if (!seen_running) {
        return UnloadProgress::NotStarted;
    }
    // The firmware still finishing (AFC reports Ejecting past the command's reply), or
    // the next queued operation under way: its Cancel stays clear of the toast.
    if (info.is_busy()) {
        return UnloadProgress::Running;
    }
    if (info.action == AmsAction::ERROR || slot.has_fault() ||
        slot_presence(slot) == std::optional<bool>(false)) {
        return UnloadProgress::Dropped;
    }
    return UnloadProgress::Finished;
}

bool AmsLanePullOutModal::offer_after_unload(const AmsBackend& backend, int slot,
                                             LoadBack load_back) {
    if (!needs_hand_pull_out(backend.get_system_info(), slot)) {
        return false;
    }
    UnloadWatch& watch = unload_watch();
    watch.revision_observer.reset();
    watch.backend_observer.reset();
    watch.slot = slot;
    watch.load_back = std::move(load_back);
    watch.seen_running = false;
    watch.active = true;
    auto& ams = AmsState::instance();
    watch.revision_observer = observe<int>(
        ams.get_ams_data_revision_subject(), &watch, [](UnloadWatch* w, int) { w->check(); },
        ams.get_subjects_lifetime());
    watch.backend_observer = observe<int>(
        ams.get_backend_count_subject(), &watch, [](UnloadWatch* w, int) { w->check(); },
        ams.get_subjects_lifetime());
    watch.check();
    return true;
}

void AmsLanePullOutModal::withdraw_offer() {
    UnloadWatch& watch = unload_watch();
    if (watch.active) {
        spdlog::debug("[AmsLanePullOutModal] Abort withdraws the offer for slot {}", watch.slot);
    }
    watch.active = false;
}

void AmsLanePullOutModal::populate(const AmsBackend* backend, int slot) {
    const std::string lane = AmsContextMenu::lane_label_for(backend, slot);
    SlotInfo info;
    AmsSystemInfo sys;
    if (backend) {
        info = backend->get_slot_info(slot);
        sys = backend->get_system_info();
    }
    const std::string unit = unit_name_for(sys, slot);
    const std::string prompt =
        unit.empty()
            ? fmt::format(fmt::runtime(lv_tr("Press {}'s lever and pull the filament out.")), lane)
            : fmt::format(fmt::runtime(lv_tr("Press {}'s lever on {} and pull the filament out.")),
                          lane, unit);
    const std::string done = unit.empty()
                                 ? fmt::format(fmt::runtime(lv_tr("{} is out of the unit.")), lane)
                                 : fmt::format(fmt::runtime(lv_tr("{} is out of {}.")), lane, unit);
    lv_subject_set_string(&prompt_subject_, prompt.c_str());
    lv_subject_set_string(&done_subject_, done.c_str());
    lv_subject_set_string(&lane_subject_, lane.c_str());
    lv_subject_set_color(&color_subject_, lv_color_hex(info.color_rgb));
    const Stage stage = stage_for(info);
    lv_subject_set_int(&state_subject_, static_cast<int>(stage));
    lv_subject_set_int(&empty_subject_, stage == Stage::Empty ? 1 : 0);
    lv_subject_set_int(&load_blocked_subject_, stage == Stage::Pull ? 0 : 1);
}

void AmsLanePullOutModal::refresh() {
    populate(AmsState::instance().get_backend(), slot_);
}

void AmsLanePullOutModal::on_show() {
    wire_ok_button("btn_primary");
    wire_cancel_button("btn_secondary");
    refresh();

    // The prompt follows each backend sync while it is open.
    auto& ams = AmsState::instance();
    revision_observer_ = observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](AmsLanePullOutModal* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
    backend_observer_ = observe<int>(
        ams.get_backend_count_subject(), this,
        [](AmsLanePullOutModal* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
}

void AmsLanePullOutModal::on_ok() {
    hide(ModalCloseReason::ButtonPress);
}

void AmsLanePullOutModal::on_cancel() {
    spdlog::info("[AmsLanePullOutModal] Load It Back for slot {}", slot_);
    // Copied first: hide() can free this instance.
    LoadBack load_back = load_back_;
    const int slot = slot_;
    hide(ModalCloseReason::ButtonPress);
    if (load_back) {
        load_back(slot);
    }
}

void AmsLanePullOutModal::on_escape() {
    hide(ModalCloseReason::EscKey);
}

void AmsLanePullOutModal::show_for(int slot, LoadBack load_back) {
    auto modal = std::make_unique<AmsLanePullOutModal>(slot, std::move(load_back));
    // Stack-owned one-shot: ModalStack frees the instance when its entry goes; a
    // failed show leaves the unique_ptr to free it.
    Modal::show_owned(std::move(modal), lv_screen_active());
}

} // namespace helix::ui
