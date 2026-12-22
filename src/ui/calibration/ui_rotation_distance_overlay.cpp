// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_rotation_distance_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_nav.h"
#include "ui_toast_manager.h"

#include "core/static_panel_registry.h"
#include "rotation_distance_runner.h"

#include <spdlog/spdlog.h>

#include <cstdlib>

namespace helix::ui {

using rotation_distance::Stage;

namespace {

/// The integer an XML event carries in user_data, or 0.
int user_int(lv_event_t* e) {
    const char* v = static_cast<const char*>(lv_event_get_user_data(e));
    return v ? std::atoi(v) : 0;
}

template <typename F> void with_runner(F&& fn) {
    if (auto* r = get_rotation_distance_runner()) {
        fn(*r);
    }
}

} // namespace

RotationDistanceOverlay& get_rotation_distance_overlay() {
    return lazy_global<RotationDistanceOverlay>("RotationDistanceOverlay");
}

void RotationDistanceOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_rot_dist_preset",
         [](lv_event_t* e) {
             const int slot = user_int(e);
             with_runner([slot](RotationDistanceRunner& r) { r.select_preset(slot); });
         }},
        {"on_rot_dist_start",
         [](lv_event_t*) { with_runner([](RotationDistanceRunner& r) { (void)r.start(); }); }},
        {"on_rot_dist_back",
         [](lv_event_t*) {
             get_rotation_distance_overlay().clicked(&RotationDistanceButtons::back);
         }},
        {"on_rot_dist_skip",
         [](lv_event_t*) {
             get_rotation_distance_overlay().clicked(&RotationDistanceButtons::skip);
         }},
        {"on_rot_dist_primary",
         [](lv_event_t*) {
             get_rotation_distance_overlay().clicked(&RotationDistanceButtons::primary);
         }},
        {"on_rot_dist_edit_mark",
         [](lv_event_t*) { get_rotation_distance_overlay().enter_distance(); }},
        {"on_rot_dist_edit",
         [](lv_event_t*) { with_runner([](RotationDistanceRunner& r) { r.edit_measurement(); }); }},
        {"on_rot_dist_match",
         [](lv_event_t* e) {
             const int index = user_int(e);
             with_runner([index](RotationDistanceRunner& r) { r.select_gear(index); });
         }},
    });
}

void RotationDistanceOverlay::enter_distance() {
    auto* runner = get_rotation_distance_runner();
    const auto* flow = runner ? runner->flow() : nullptr;
    if (!flow) {
        return;
    }
    const bool after = flow->stage() == Stage::Measure;
    const bool correcting = flow->stage() == Stage::Result;
    ui_keypad_config_t config{};
    config.min_value = 0.0f;
    config.max_value = static_cast<float>(rotation_distance::kMaxMarkMm);
    config.allow_decimal = true;
    config.max_fraction_digits = 2;
    config.title_label = after ? lv_tr("Remaining distance") : lv_tr("Distance to the mark");
    config.unit_label = "mm";
    // The keypad covers this screen, which ends lifetime_; object_lifetime_ goes on.
    config.on_confirm = [after, correcting, token = object_lifetime_.token()](float v) {
        if (token.expired()) {
            return;
        }
        with_runner([after, correcting, v](RotationDistanceRunner& r) {
            const auto mm = static_cast<double>(v);
            if (after) {
                r.measured(mm);
            } else if (correcting) {
                r.correct_mark(mm);
            } else {
                r.set_mark(mm);
            }
        });
    };
    ui_keypad_show(&config);
}

void RotationDistanceOverlay::clicked(RotationDistanceButton RotationDistanceButtons::*button) {
    auto* runner = get_rotation_distance_runner();
    const auto* flow = runner ? runner->flow() : nullptr;
    // Without a run the footer has only the way out.
    const auto act =
        flow ? (rotation_distance_buttons(*flow).*button).act : RotationDistanceAct::Leave;
    switch (act) {
    case RotationDistanceAct::None:
        break;
    case RotationDistanceAct::Leave:
        // Leaving ends the run in on_dismissed().
        helix::nav::go_back();
        break;
    case RotationDistanceAct::EnterDistance:
        enter_distance();
        break;
    case RotationDistanceAct::Prime:
        runner->prime();
        break;
    case RotationDistanceAct::Extrude:
        runner->extrude();
        break;
    case RotationDistanceAct::MarkGone:
        runner->mark_gone();
        break;
    case RotationDistanceAct::Save:
        runner->save();
        break;
    case RotationDistanceAct::Again:
        runner->again();
        break;
    case RotationDistanceAct::ShowGears:
        runner->show_gears();
        break;
    case RotationDistanceAct::SaveGear:
        runner->save_gear();
        break;
    case RotationDistanceAct::BackToResult:
        runner->back_to_result();
        break;
    case RotationDistanceAct::NoMatch:
        runner->no_match();
        break;
    }
}

void RotationDistanceOverlay::on_deactivating(DeactivateReason reason) {
    // The runner owns the run: a screensaver or the keypad on top must not end it.
    // Leaving is on_dismissed().
    (void)reason;
}

void RotationDistanceOverlay::on_dismissed() {
    with_runner([](RotationDistanceRunner& r) {
        const bool was_hot = r.running() && r.flow()->holds_heater();
        r.cancel();
        // The screen that showed the run is gone, so say that the run is too.
        if (was_hot && !r.flow()->holds_heater() &&
            r.flow()->end_reason() == rotation_distance::EndReason::Canceled) {
            ToastManager::instance().show(ToastSeverity::INFO,
                                          lv_tr("Calibration stopped. The nozzle heater is off."));
        }
    });
}

void open_rotation_distance_overlay() {
    auto* runner = get_rotation_distance_runner();
    if (!runner) {
        spdlog::warn("[RotationDistance] open: no runner");
        return;
    }
    runner->prepare_setup();
    get_rotation_distance_overlay().show(lv_screen_active());
}

} // namespace helix::ui
