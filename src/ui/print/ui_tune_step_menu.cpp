// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_tune_step_menu.h"

#include "ui_callback_helpers.h"

namespace helix::ui {

void TuneStepMenu::register_callbacks() {
    register_xml_callbacks({{"on_tune_step_choice", [](lv_event_t* e) {
                                 auto* menu = ContextMenu::active_as<TuneStepMenu>();
                                 const auto pick = event_user_int(e);
                                 if (menu && pick) {
                                     menu->dispatch_action(*pick);
                                 }
                             }}});
}

} // namespace helix::ui
