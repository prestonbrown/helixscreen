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
using rotation_distance::Verdict;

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
        {"on_rot_dist_back", [](lv_event_t*) { get_rotation_distance_overlay().back_clicked(); }},
        {"on_rot_dist_skip", [](lv_event_t*) { get_rotation_distance_overlay().skip_clicked(); }},
        {"on_rot_dist_primary",
         [](lv_event_t*) { get_rotation_distance_overlay().primary_clicked(); }},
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

void RotationDistanceOverlay::back_clicked() {
    auto* runner = get_rotation_distance_runner();
    if (runner && runner->flow() && runner->flow()->stage() == Stage::Gear) {
        runner->back_to_result();
        return;
    }
    // Leaving ends the run in on_dismissed().
    helix::nav::go_back();
}

void RotationDistanceOverlay::skip_clicked() {
    auto* runner = get_rotation_distance_runner();
    const auto* flow = runner ? runner->flow() : nullptr;
    if (!flow) {
        return;
    }
    switch (flow->stage()) {
    case Stage::Mark:
        if (flow->mark_mm() > 0.0) {
            enter_distance();
        } else {
            runner->prime();
        }
        break;
    case Stage::Measure:
        runner->mark_gone();
        break;
    case Stage::Result:
        if (flow->matches().empty()) {
            runner->save();
        } else {
            runner->again();
        }
        break;
    case Stage::Gear:
        runner->no_match();
        break;
    case Stage::Saved:
        runner->again();
        break;
    default:
        break;
    }
}

void RotationDistanceOverlay::primary_clicked() {
    auto* runner = get_rotation_distance_runner();
    const auto* flow = runner ? runner->flow() : nullptr;
    if (!flow) {
        return;
    }
    switch (flow->stage()) {
    case Stage::Mark:
        if (flow->planned_mm() > 0.0) {
            runner->extrude();
        } else {
            enter_distance();
        }
        break;
    case Stage::Measure:
        enter_distance();
        break;
    case Stage::Result:
        if (flow->result().verdict == Verdict::Trim) {
            runner->save();
        } else if (flow->result().verdict == Verdict::Accurate) {
            helix::nav::go_back();
        } else if (!flow->matches().empty()) {
            runner->show_gears();
        } else {
            runner->again();
        }
        break;
    case Stage::Gear:
        runner->save_gear();
        break;
    case Stage::Saved:
        if (flow->must_verify()) {
            runner->again();
        } else {
            helix::nav::go_back();
        }
        break;
    case Stage::Ended:
        helix::nav::go_back();
        break;
    default:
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
