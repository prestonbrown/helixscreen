// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_load_cell_overlay.h"

#include "ui_callback_helpers.h"
#include "ui_component_keypad.h"
#include "ui_nav.h"

#include "core/static_panel_registry.h"

#include <spdlog/spdlog.h>

#include <cmath>

namespace helix::ui {

using load_cell::Stage;

LoadCellOverlay& get_load_cell_overlay() {
    return lazy_global<LoadCellOverlay>("LoadCellOverlay");
}

void LoadCellOverlay::register_callbacks() {
    register_xml_callbacks({
        {"on_load_cell_start",
         [](lv_event_t*) {
             if (auto* r = get_load_cell_runner()) {
                 (void)r->start();
             }
         }},
        // Leaving ends the run in on_dismissed().
        {"on_load_cell_back", [](lv_event_t*) { helix::nav::go_back(); }},
        {"on_load_cell_primary", [](lv_event_t*) { get_load_cell_overlay().primary_clicked(); }},
    });
}

void LoadCellOverlay::primary_clicked() {
    auto* runner = get_load_cell_runner();
    const auto* flow = runner ? runner->flow() : nullptr;
    if (!flow || flow->busy()) {
        return;
    }
    switch (flow->stage()) {
    case Stage::Empty:
        runner->bed_is_empty();
        break;
    case Stage::Place:
        enter_weight();
        break;
    case Stage::Result:
        runner->save();
        break;
    case Stage::Saved:
    case Stage::Ended:
        helix::nav::go_back();
        break;
    case Stage::Setup:
    case Stage::Saving:
        break;
    }
}

void LoadCellOverlay::enter_weight() {
    ui_keypad_config_t config{};
    config.min_value = static_cast<float>(load_cell::kMinGrams);
    config.max_value = static_cast<float>(load_cell::kMaxGrams);
    config.title_label = lv_tr("Weight");
    config.unit_label = "g";
    // The keypad covers this screen, which ends lifetime_; object_lifetime_ goes on.
    config.on_confirm = [token = object_lifetime_.token()](float v) {
        if (token.expired()) {
            return;
        }
        if (auto* r = get_load_cell_runner()) {
            r->weigh(static_cast<int>(std::lround(v)));
        }
    };
    ui_keypad_show(&config);
}

void LoadCellOverlay::on_deactivating(DeactivateReason reason) {
    // A screensaver or the keypad on top must not end the run. Leaving is on_dismissed().
    (void)reason;
}

void LoadCellOverlay::on_dismissed() {
    if (auto* r = get_load_cell_runner()) {
        r->leave();
    }
}

void open_load_cell_overlay() {
    auto* runner = get_load_cell_runner();
    if (!runner) {
        spdlog::warn("[LoadCell] open: no runner");
        return;
    }
    runner->prepare_setup();
    get_load_cell_overlay().show(lv_screen_active());
}

} // namespace helix::ui
