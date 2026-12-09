// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_spaghetti_detection_modal.h"

#include "ui_resume_dispatch.h"
#include "ui_toast_manager.h"

#include "abort_manager.h"
#include "app_globals.h"
#include "core/observer_factory.h"
#include "core/static_subject_registry.h"
#include "display_manager.h"
#include "i_moonraker_api.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "settings_manager.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <memory>

helix::Subject SpaghettiDetectionModal::tune_available_subject_;
char SpaghettiDetectionModal::message_buf_[256];
helix::Subject SpaghettiDetectionModal::message_subject_;
helix::Subject SpaghettiDetectionModal::preview_shown_subject_;
SubjectManager SpaghettiDetectionModal::subjects_;
bool SpaghettiDetectionModal::subjects_initialized_ = false;

void SpaghettiDetectionModal::init_subjects() {
    if (subjects_initialized_)
        return;
    UI_MANAGED_SUBJECT_INT(tune_available_subject_, 0, "spaghetti_tune_available", subjects_);
    UI_MANAGED_SUBJECT_STRING(message_subject_, message_buf_, "", "spaghetti_message", subjects_);
    UI_MANAGED_SUBJECT_INT(preview_shown_subject_, 0, "spaghetti_preview_shown", subjects_);
    subjects_initialized_ = true;

    // The subjects must die before lv_deinit(), and a re-initialised LVGL
    // must see them registered again.
    StaticSubjectRegistry::instance().register_deinit("SpaghettiDetectionModal", [] {
        if (!subjects_initialized_)
            return;
        subjects_.deinit_all();
        subjects_initialized_ = false;
    });
}

void SpaghettiDetectionModal::on_show() {
    // Wire the four action buttons programmatically (mirrors the runout-guidance
    // modal). No XML callbacks on these buttons, so there's no double-wiring.
    //   btn_primary    → on_ok()        → Resume
    //   btn_secondary  → on_cancel()    → Abort
    //   btn_tertiary   → on_tertiary()  → Tune (hidden via subject when the source can't tune)
    //   btn_quaternary → on_quaternary()→ Turn off detection
    wire_ok_button("btn_primary");
    wire_cancel_button("btn_secondary");
    wire_tertiary_button("btn_tertiary");
    wire_quaternary_button("btn_quaternary");

    // Publish what the XML binds: a dead Tune button is worse than none, so
    // its flag (with its divider's) rides spaghetti_tune_available, and the
    // message text rides spaghetti_message.
    lv_subject_set_int(&tune_available_subject_, on_tune_ ? 1 : 0);
    lv_subject_set_string(&message_subject_, message_.c_str());

    // Optional camera frame preview. Hidden entirely until a frame arrives so
    // it doesn't reserve empty space.
    lv_subject_set_int(&preview_shown_subject_, 0);
    lv_obj_t* preview = find_widget("detection_preview");
    if (preview) {
        show_preview(preview);
    } else {
        spdlog::warn("[SpaghettiDetectionModal] detection_preview widget not found");
    }
}

namespace {
void free_preview_buf(lv_event_t* e) {
    lv_draw_buf_destroy(static_cast<lv_draw_buf_t*>(lv_event_get_user_data(e)));
}
} // namespace

void SpaghettiDetectionModal::show_preview(lv_obj_t* preview) {
    if (frame_.empty())
        return;
    lv_draw_buf_t* buf = helix::to_draw_buf(frame_);
    frame_ = {};
    if (!buf)
        return;
    // The widget owns the pixels: the buffer outlives every draw of the
    // image and is freed with it.
    lv_obj_add_event_cb(preview, free_preview_buf, LV_EVENT_DELETE, buf);
    lv_image_set_src(preview, buf);
    lv_subject_set_int(&preview_shown_subject_, 1);
}

void SpaghettiDetectionModal::attach_frame(const helix::CameraFrame& frame) {
    if (frame.empty())
        return;
    frame_ = frame;
    if (dialog_) {
        if (lv_obj_t* preview = find_widget("detection_preview")) {
            show_preview(preview);
        }
    }
}

void SpaghettiDetectionModal::request_camera_frame(const helix::CameraFrameSources& sources) {
    // The preview is a thumbnail: bounded by a fraction of the screen so a
    // small board never holds a full-resolution frame.
    lv_display_t* disp = lv_display_get_default();
    const int max_w = lv_display_get_horizontal_resolution(disp) * 2 / 5;
    const int max_h = lv_display_get_vertical_resolution(disp) * 3 / 10;
    auto frame = helix::acquire_camera_frame(sources, max_w, max_h, lifetime_.token(),
                                             [this](helix::CameraFrame f) { attach_frame(f); });
    attach_frame(frame);
}

namespace helix::detection {

bool BedCheckModal::job_still_paused() const {
    if (!bound_) {
        return true;
    }
    auto& ps = get_printer_state().print_state();
    // RAW_PRINT_STATE_OK: the printer's own paused state is what the bed check
    // left behind; nothing the app committed to stands in for it.
    const bool paused = lv_subject_get_int(ps.get_print_state_enum_subject()) ==
                        static_cast<int>(PrintJobState::PAUSED);
    const char* current = lv_subject_get_string(ps.get_print_filename_subject());
    return paused && current && bound_filename_ == current;
}

void BedCheckModal::on_show() {
    wire_ok_button("btn_primary");
    wire_tertiary_button("btn_tertiary");
    wire_quaternary_button("btn_quaternary");
    if (!bound_) {
        return;
    }
    // RAW_PRINT_STATE_OK: the dialog answers the printer's pause, so it closes
    // on the wire state leaving PAUSED.
    pause_observer_ = helix::ui::observe_print_state<BedCheckModal>(
        get_printer_state().print_state().get_print_state_enum_subject(), this,
        [](BedCheckModal* self, PrintJobState state) {
            if (state != PrintJobState::PAUSED && self->is_visible()) {
                spdlog::info("[BedCheckModal] the print left the pause - closing");
                self->hide();
            }
        },
        get_printer_state().get_subjects_lifetime());
}

void BedCheckModal::on_hide() {
    pause_observer_.reset();
}

void BedCheckModal::act_on_job(const Action& action, const char* what) {
    if (!job_still_paused()) {
        spdlog::warn("[BedCheckModal] {} refused: the printer is no longer paused on '{}'", what,
                     bound_filename_);
        ToastManager::instance().show(ToastSeverity::WARNING,
                                      lv_tr("That print is no longer paused"), 4000);
    } else if (action) {
        action();
    }
    hide();
}

void BedCheckModal::on_ok() {
    act_on_job(on_restart_, "Restart");
}

void BedCheckModal::on_quaternary() {
    act_on_job(on_cancel_print_, "Cancel");
}

namespace {
void present_bed_check(const DetectionEvent& e) {
    spdlog::info("[Detection] bed check stopped the print: {}", e.message);
    if (auto* dm = DisplayManager::instance()) {
        dm->wake_display();
    }
    auto modal = std::make_unique<BedCheckModal>();
    // The job is the one paused now; Restart reprints that file even if the
    // printer reports another by the time the user answers (it then refuses).
    const std::string filename =
        lv_subject_get_string(get_printer_state().print_state().get_print_filename_subject());
    modal->bind_to_paused_job(filename);
    modal->set_on_restart([filename] {
        helix::ui::restart_print_from_beginning(get_moonraker_api(), filename, "[BedCheck]",
                                                nullptr);
    });
    modal->set_on_cancel_print([] { helix::AbortManager::instance().start_abort(); });
    modal->set_on_disable_check([] {
        DetectionManager::instance().set_bed_check_enabled(false, [] {
            ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Bed check turned off"), 4000);
        });
    });
    Modal::show_owned(std::move(modal), lv_screen_active());
}
} // namespace

void present_detection(const DetectionEvent& e, DetectionPolicy p) {
    if (e.kind == DetectionKind::DirtyBed) {
        present_bed_check(e);
        return;
    }
    using DetectionResponse = helix::detection::DetectionResponse;
    const auto response = DetectionManager::instance().response_for(p);
    if (response == DetectionResponse::Suppressed)
        return;
    // A detection pause waits on the user; a sleeping screen would hide it.
    if (auto* dm = DisplayManager::instance()) {
        dm->wake_display();
    }
    // Warn-only still owes a self-paused print the Resume/Abort decision: a
    // print the firmware already paused cannot be left on a vanishing toast
    // with no path forward, so it escalates to the modal below.
    if (response == DetectionResponse::WarnOnly && !e.already_paused) {
        ToastManager::instance().show(ToastSeverity::WARNING, lv_tr("Spaghetti detected"), 8000);
        return;
    }
    // A print the source did not already pause pauses here; sources only
    // report. already_paused covers both pause-on-detect on (a firmware
    // pause makes ours redundant) and the warn-only escalation above.
    if (!e.already_paused) {
        get_moonraker_api()->job().pause_print([] { spdlog::info("[Detection] print paused"); },
                                               [](const MoonrakerError& err) {
                                                   spdlog::warn("[Detection] pause failed: {}",
                                                                err.message);
                                               });
    }
    // Stack-owned via Modal::show_owned() (#1382): ModalStack frees the
    // instance when its entry goes, on every teardown path.
    auto modal = std::make_unique<SpaghettiDetectionModal>();
    // A confidence-bearing source (K2) gets the translated line; a source
    // whose message is the printer's own string (U1) shows that verbatim.
    char display[128];
    if (e.confidence) {
        const int pct = static_cast<int>(*e.confidence * 100.0f + 0.5f);
        snprintf(display, sizeof(display), lv_tr("Spaghetti detected (%d%%)"), pct);
    } else {
        snprintf(display, sizeof(display), "%s", e.message.c_str());
    }
    modal->set_detection(display);
    modal->request_camera_frame(helix::live_camera_sources());
    modal->set_on_resume(
        [] { get_moonraker_api()->job().resume_print([] {}, [](const MoonrakerError&) {}); });
    modal->set_on_abort([] { helix::AbortManager::instance().start_abort(); });
    modal->set_on_disable([] {
        DetectionManager::instance().set_detection_enabled(false);
        ToastManager::instance().show(ToastSeverity::INFO, lv_tr("Detection turned off"), 4000);
    });
    // The source owns its tuning command; can_tune() sources that run their
    // own model (the K2 polls it directly) decline the button.
    if (DetectionManager::instance().source_can_tune(e.source_id))
        modal->set_on_tune([id = e.source_id] { DetectionManager::instance().tune_source(id); });
    SpaghettiDetectionModal* raw = modal.get();
    if (Modal::show_owned(std::move(modal), lv_screen_active())) {
        raw->set_alert(helix::alerts::Alert::SpaghettiDetected);
    }
}

} // namespace helix::detection
