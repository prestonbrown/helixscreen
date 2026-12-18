// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_tip_forming_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_modal.h"
#include "ui_nav.h"

#include "core/static_panel_registry.h"
#include "tip_forming_runner.h"

#include <spdlog/spdlog.h>

#include <cstdlib>

namespace helix::ui {

namespace {

/// The integer an XML event carries in user_data, or 0.
int user_int(lv_event_t* e) {
    const char* v = static_cast<const char*>(lv_event_get_user_data(e));
    return v ? std::atoi(v) : 0;
}

template <typename F> void with_runner(F&& fn) {
    if (auto* r = get_tip_form_runner()) {
        fn(*r);
    }
}

void adjust(TipGeometryField field, lv_event_t* e) {
    const int delta = user_int(e);
    with_runner([field, delta](TipFormRunner& r) { r.adjust_geometry(field, delta); });
}

} // namespace

TipFormingOverlay& get_tip_forming_overlay() {
    return lazy_global<TipFormingOverlay>("TipFormingOverlay");
}

void TipFormingOverlay::save_clicked() {
    auto* runner = get_tip_form_runner();
    if (!runner || !runner->flow()) {
        return;
    }
    if (runner->flow()->setup().form_tip_on) {
        runner->save(false);
        return;
    }
    // AFC forms no tip on unloads until form_tip is on, so the saved values would
    // never run: ask, rather than switch it on silently.
    ConfirmOptions options;
    options.cancel_text = lv_tr("Leave it off");
    options.on_cancel = [] { with_runner([](TipFormRunner& r) { r.save(false); }); };
    options.owner_token = lifetime_.token();
    modal_confirm(
        lv_tr("Save tip forming"), lv_tr("Tip forming is off. Turn it on too?"),
        ModalSeverity::Info, lv_tr("Turn it on"),
        [] { with_runner([](TipFormRunner& r) { r.save(true); }); }, options);
}

void TipFormingOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_tip_form_lane",
         [](lv_event_t* e) {
             const int step = user_int(e);
             with_runner([step](TipFormRunner& r) { r.select_lane(step); });
         }},
        {"on_tip_form_hotend",
         [](lv_event_t* e) {
             const auto choice =
                 user_int(e) == 1 ? TipHotendChoice::Measured : TipHotendChoice::Profile;
             with_runner([choice](TipFormRunner& r) { r.select_hotend(choice); });
         }},
        {"on_tip_form_geo_0", [](lv_event_t* e) { adjust(TipGeometryField::NozzleToBlockTop, e); }},
        {"on_tip_form_geo_1",
         [](lv_event_t* e) { adjust(TipGeometryField::BlockTopToSinkTop, e); }},
        {"on_tip_form_geo_2", [](lv_event_t* e) { adjust(TipGeometryField::Heatsink, e); }},
        {"on_tip_form_start",
         [](lv_event_t*) { with_runner([](TipFormRunner& r) { (void)r.start(); }); }},
        {"on_tip_form_confirm",
         [](lv_event_t*) { with_runner([](TipFormRunner& r) { r.confirm(); }); }},
        {"on_tip_form_back", [](lv_event_t*) { with_runner([](TipFormRunner& r) { r.back(); }); }},
        {"on_tip_form_judge",
         [](lv_event_t* e) {
             const int shape = user_int(e);
             if (tip::tip_shape_valid(shape)) {
                 with_runner(
                     [shape](TipFormRunner& r) { r.judge(static_cast<tip::TipShape>(shape)); });
             }
         }},
        {"on_tip_form_try_again",
         [](lv_event_t*) { with_runner([](TipFormRunner& r) { r.try_again(); }); }},
        {"on_tip_form_retry",
         [](lv_event_t*) { with_runner([](TipFormRunner& r) { r.retry(); }); }},
        {"on_tip_form_save", [](lv_event_t*) { get_tip_forming_overlay().save_clicked(); }},
        // Closing ends the tune in on_dismissed().
        {"on_tip_form_close", [](lv_event_t*) { helix::nav::go_back(); }},
    });
}

void TipFormingOverlay::on_deactivating(DeactivateReason reason) {
    // The runner owns the tune: a screensaver or a view pushed on top must not end
    // a pass the printer is in the middle of. Leaving is on_dismissed().
    (void)reason;
}

void TipFormingOverlay::on_dismissed() {
    with_runner([](TipFormRunner& r) { r.leave(); });
}

void open_tip_forming_overlay() {
    auto* runner = get_tip_form_runner();
    if (!runner) {
        spdlog::warn("[TipForm] open: no runner");
        return;
    }
    runner->prepare_setup();
    get_tip_forming_overlay().show(lv_screen_active());
}

} // namespace helix::ui
