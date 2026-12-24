// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_skew_ring_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_filament_slot_picker.h"
#include "ui_nav.h"
#include "ui_panel_print_status.h"

#include "core/static_panel_registry.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

namespace {

/// A caliper reads no further; a longer number is a typing slip the runner refuses.
constexpr float kMaxReadingMm = 999.0f;

/// A new page of the save list starts at its first line.
void rewind_save_list() {
    if (lv_obj_t* root = get_skew_ring_overlay().get_root()) {
        if (lv_obj_t* list = lv_obj_find_by_name(root, "skew_ring_save_list")) {
            lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
        }
    }
}

template <typename F> void with_runner(F&& fn) {
    if (auto* r = get_skew_ring_runner()) {
        fn(*r);
    }
}

/// The lane list for the ring's filament, or for its letters and dots.
void pick_lane(lv_event_t* e, bool marks) {
    auto* runner = get_skew_ring_runner();
    if (!runner) {
        return;
    }
    // Never destroyed: its destructor deletes LVGL objects, and a static's runs after
    // lv_deinit() has freed them.
    static FilamentSlotPicker* picker = new FilamentSlotPicker();
    const auto now = marks ? runner->marks_lane() : runner->lane();
    FilamentSlotPicker::Selection current;
    if (now) {
        current.slot_index = now->slot_index;
        current.backend_index = now->backend_index;
    }
    FilamentSlotPicker::Options options;
    options.highlight_trigger = false;
    if (marks) {
        options.extra_choice = lv_tr("Same as the ring");
    }
    options.cancel_choice = lv_tr("Cancel");
    picker->show(
        lv_screen_active(), lv_event_get_current_target_obj(e),
        marks ? runner->marks_lanes() : runner->lanes(), current,
        [marks](const FilamentSlotPicker::Selection& sel) {
            with_runner([&](SkewRingRunner& r) {
                if (!marks) {
                    r.select_lane(sel.slot_index);
                } else if (sel.is_extra) {
                    r.select_marks_lane(std::nullopt);
                } else {
                    r.select_marks_lane(sel.slot_index);
                }
            });
        },
        options);
}

} // namespace

SkewRingOverlay& get_skew_ring_overlay() {
    return lazy_global<SkewRingOverlay>("SkewRingOverlay");
}

void SkewRingOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_skew_ring_preset",
         [](lv_event_t* e) {
             const int slot = event_user_int(e).value_or(0);
             with_runner([slot](SkewRingRunner& r) { r.select_preset(slot); });
         }},
        {"on_skew_ring_lane", [](lv_event_t* e) { pick_lane(e, false); }},
        {"on_skew_ring_marks", [](lv_event_t* e) { pick_lane(e, true); }},
        {"on_skew_ring_print",
         [](lv_event_t*) { with_runner([](SkewRingRunner& r) { r.print_ring(); }); }},
        {"on_skew_ring_have",
         [](lv_event_t*) { with_runner([](SkewRingRunner& r) { r.have_ring(); }); }},
        {"on_skew_ring_continue",
         [](lv_event_t*) { with_runner([](SkewRingRunner& r) { r.continue_measuring(); }); }},
        {"on_skew_ring_show_last",
         [](lv_event_t*) { with_runner([](SkewRingRunner& r) { r.show_last(); }); }},
        {"on_skew_ring_choose",
         [](lv_event_t* e) {
             const int ring = event_user_int(e).value_or(0);
             with_runner([ring](SkewRingRunner& r) { r.choose_ring(ring); });
         }},
        {"on_skew_ring_reading",
         [](lv_event_t*) {
             auto* runner = get_skew_ring_runner();
             if (runner && runner->buttons().primary.act == SkewRingAct::EnterReading) {
                 get_skew_ring_overlay().clicked(&SkewRingButtons::primary);
             }
         }},
        {"on_skew_ring_remove",
         [](lv_event_t*) {
             rewind_save_list();
             with_runner([](SkewRingRunner& r) { r.remove_skew(); });
         }},
        {"on_skew_ring_back",
         [](lv_event_t*) { get_skew_ring_overlay().clicked(&SkewRingButtons::back); }},
        {"on_skew_ring_skip",
         [](lv_event_t*) { get_skew_ring_overlay().clicked(&SkewRingButtons::skip); }},
        {"on_skew_ring_primary",
         [](lv_event_t*) { get_skew_ring_overlay().clicked(&SkewRingButtons::primary); }},
    });
}

void SkewRingOverlay::clicked(SkewRingButton SkewRingButtons::*button) {
    auto* runner = get_skew_ring_runner();
    const auto act = runner ? (runner->buttons().*button).act : SkewRingAct::Leave;
    switch (act) {
    case SkewRingAct::None:
        break;
    case SkewRingAct::Leave:
        helix::nav::go_back();
        break;
    case SkewRingAct::RingGood:
        runner->ring_good();
        break;
    case SkewRingAct::PrintAgain:
        runner->print_again();
        break;
    case SkewRingAct::SaveSkew:
        rewind_save_list();
        runner->save_skew();
        break;
    case SkewRingAct::SaveConfirm:
        rewind_save_list();
        runner->saver().confirm();
        break;
    case SkewRingAct::SaveClose:
        runner->close_save();
        break;
    case SkewRingAct::SkipCooling:
        runner->skip_cooling();
        break;
    case SkewRingAct::EnterReading:
        enter_reading();
        break;
    case SkewRingAct::Next:
        runner->next();
        break;
    case SkewRingAct::Back:
        runner->back();
        break;
    case SkewRingAct::Clear:
        runner->clear();
        break;
    case SkewRingAct::MeasureAgain:
        runner->measure_again();
        break;
    case SkewRingAct::ToSetup:
        runner->prepare_setup();
        break;
    }
}

void SkewRingOverlay::enter_reading() {
    ui_keypad_config_t config{};
    config.min_value = 0.0f;
    config.max_value = kMaxReadingMm;
    config.allow_decimal = true;
    config.max_fraction_digits = 3;
    config.title_label = lv_tr("Caliper reading");
    config.unit_label = "mm";
    // The keypad covers this screen, which ends lifetime_; object_lifetime_ goes on.
    config.on_confirm = [token = object_lifetime_.token()](float v) {
        if (!token.expired()) {
            with_runner([v](SkewRingRunner& r) { r.enter(static_cast<double>(v)); });
        }
    };
    ui_keypad_show(&config);
}

void SkewRingOverlay::return_from_print() {
    // Off the print's own call stack: the job's observer is what asked.
    object_lifetime_.defer("SkewRingOverlay::return_from_print", [this]() {
        if (auto* print_status = helix::lazy_global_if_exists<PrintStatusPanel>()) {
            lv_obj_t* page = print_status->get_panel();
            if (page && helix::nav::is_in_stack(page)) {
                helix::nav::close_overlay(page);
            }
        }
        object_lifetime_.defer("SkewRingOverlay::raise", [this]() {
            if (get_root() && helix::nav::is_in_stack(get_root())) {
                raise_to_top();
            } else {
                show(lv_screen_active());
            }
        });
    });
}

void open_skew_ring_overlay() {
    auto* runner = get_skew_ring_runner();
    if (!runner) {
        spdlog::warn("[SkewRing] open: no runner");
        return;
    }
    runner->prepare_setup();
    get_skew_ring_overlay().show(lv_screen_active());
}

void return_to_skew_ring_overlay() {
    get_skew_ring_overlay().return_from_print();
}

} // namespace helix::ui
