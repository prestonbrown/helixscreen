// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_eject_pull_modal.h"

#include "ui_ams_context_menu.h"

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
helix::WidgetSubjects s_subjects{"AmsEjectPullModalSubjects",
                                 StaticSubjectRegistry::Lifetime::Process};
} // namespace

helix::Subject AmsEjectPullModal::title_subject_;
char AmsEjectPullModal::title_buf_[96]{};
helix::Subject AmsEjectPullModal::prompt_subject_;
char AmsEjectPullModal::prompt_buf_[192]{};
helix::Subject AmsEjectPullModal::done_subject_;
char AmsEjectPullModal::done_buf_[160]{};
helix::Subject AmsEjectPullModal::lane_subject_;
char AmsEjectPullModal::lane_buf_[64]{};
helix::Subject AmsEjectPullModal::empty_subject_;
helix::Subject AmsEjectPullModal::color_subject_;

AmsEjectPullModal::AmsEjectPullModal(int slot, LoadBack load_back)
    : slot_(slot), load_back_(std::move(load_back)) {
    init_subjects();
}

void AmsEjectPullModal::init_subjects() {
    s_subjects.ensure_init([] {
        UI_MANAGED_SUBJECT_STRING(title_subject_, title_buf_, "", "ams_eject_pull_title",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(prompt_subject_, prompt_buf_, "", "ams_eject_pull_prompt",
                                  s_subjects);
        UI_MANAGED_SUBJECT_STRING(done_subject_, done_buf_, "", "ams_eject_pull_done", s_subjects);
        UI_MANAGED_SUBJECT_STRING(lane_subject_, lane_buf_, "", "ams_eject_pull_lane", s_subjects);
        UI_MANAGED_SUBJECT_INT(empty_subject_, 0, "ams_eject_pull_empty", s_subjects);
        UI_MANAGED_SUBJECT_COLOR(color_subject_, lv_color_hex(kAmsDefaultSlotColor),
                                 "ams_eject_pull_color", s_subjects);
    });
}

bool AmsEjectPullModal::lane_reads_empty(const SlotInfo& slot) {
    return slot_presence(slot) == std::optional<bool>(false);
}

void AmsEjectPullModal::populate(const AmsBackend* backend, int slot) {
    const std::string lane = AmsContextMenu::lane_label_for(backend, slot);
    std::string unit;
    SlotInfo info;
    if (backend) {
        info = backend->get_slot_info(slot);
        const AmsSystemInfo sys = backend->get_system_info();
        if (const AmsUnit* u = sys.unit_for_slot(slot)) {
            unit = unit_display_name(*u, u->unit_index);
        }
    }
    const std::string title = fmt::format(fmt::runtime(lv_tr("Eject {}")), lane);
    const std::string prompt =
        unit.empty()
            ? fmt::format(fmt::runtime(lv_tr("Pull {}'s filament out of the unit now.")), lane)
            : fmt::format(fmt::runtime(lv_tr("Pull {}'s filament out of {} now.")), lane, unit);
    const std::string done = unit.empty()
                                 ? fmt::format(fmt::runtime(lv_tr("{} is out of the unit.")), lane)
                                 : fmt::format(fmt::runtime(lv_tr("{} is out of {}.")), lane, unit);
    lv_subject_set_string(&title_subject_, title.c_str());
    lv_subject_set_string(&prompt_subject_, prompt.c_str());
    lv_subject_set_string(&done_subject_, done.c_str());
    lv_subject_set_string(&lane_subject_, lane.c_str());
    lv_subject_set_color(&color_subject_, lv_color_hex(info.color_rgb));
    lv_subject_set_int(&empty_subject_, backend && lane_reads_empty(info) ? 1 : 0);
}

void AmsEjectPullModal::refresh() {
    populate(AmsState::instance().get_backend(), slot_);
}

void AmsEjectPullModal::on_show() {
    wire_ok_button("btn_primary");
    wire_cancel_button("btn_secondary");
    refresh();

    // The lane's pill follows each backend sync while the prompt is open.
    auto& ams = AmsState::instance();
    revision_observer_ = observe<int>(
        ams.get_ams_data_revision_subject(), this,
        [](AmsEjectPullModal* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
    backend_observer_ = observe<int>(
        ams.get_backend_count_subject(), this,
        [](AmsEjectPullModal* self, int) { self->refresh(); }, ams.get_subjects_lifetime());
}

void AmsEjectPullModal::on_ok() {
    hide(ModalCloseReason::ButtonPress);
}

void AmsEjectPullModal::on_cancel() {
    spdlog::info("[AmsEjectPullModal] Load It Back for slot {}", slot_);
    // Copied first: hide() can free this instance.
    LoadBack load_back = load_back_;
    const int slot = slot_;
    hide(ModalCloseReason::ButtonPress);
    if (load_back) {
        load_back(slot);
    }
}

void AmsEjectPullModal::on_escape() {
    hide(ModalCloseReason::EscKey);
}

void AmsEjectPullModal::show_for(int slot, LoadBack load_back) {
    auto modal = std::make_unique<AmsEjectPullModal>(slot, std::move(load_back));
    // Stack-owned one-shot: ModalStack frees the instance when its entry goes; a
    // failed show leaves the unique_ptr to free it.
    Modal::show_owned(std::move(modal), lv_screen_active());
}

} // namespace helix::ui
