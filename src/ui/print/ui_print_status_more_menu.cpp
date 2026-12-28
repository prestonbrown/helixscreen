// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_status_more_menu.h"

#include "ui_callback_helpers.h"

#include "ams_state.h"
#include "app_globals.h"
#include "favorite_macro_config.h"
#include "i_moonraker_api.h"
#include "print_control_buttons.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "standard_macros.h"

#include <spdlog/spdlog.h>

namespace helix::ui {

helix::PausedMoreRows PrintStatusMoreMenu::current_paused_rows() {
    // A resume in flight has already ended the pause as far as a new move goes.
    const bool paused =
        get_printer_state().print_state().get_print_lifecycle() == PrintState::Paused &&
        lv_subject_get_int(PrintControlButtons::instance().pending_action_subject()) !=
            static_cast<int>(PendingAction::Resuming);
    const auto state = [](StandardMacroSlot slot) {
        return helix::macro_button_state(StandardMacros::instance().get(slot));
    };
    std::vector<std::string> macros;
    if (IMoonrakerAPI* api = get_moonraker_api()) {
        macros = helix::pickable_macro_names(api->hardware().macros());
    }
    return helix::decide_paused_more_rows(
        paused, AmsState::instance().get_backend() != nullptr,
        {state(StandardMacroSlot::LoadFilament), state(StandardMacroSlot::UnloadFilament),
         state(StandardMacroSlot::Purge)},
        {helix::read_paused_macro(0), helix::read_paused_macro(1)}, macros);
}

void PrintStatusMoreMenu::register_callbacks() {
    register_xml_callbacks({
        {"print_status_more_camera_cb", [](lv_event_t*) { pick(kActionCamera); }},
        {"print_status_more_timelapse_cb", [](lv_event_t*) { pick(kActionTimelapse); }},
        {"print_status_more_light_cb", [](lv_event_t*) { pick(kActionLight); }},
        {"print_status_more_load_cb", [](lv_event_t*) { pick(kActionLoad); }},
        {"print_status_more_unload_cb", [](lv_event_t*) { pick(kActionUnload); }},
        {"print_status_more_purge_cb", [](lv_event_t*) { pick(kActionPurge); }},
        {"print_status_more_macro_1_cb", [](lv_event_t*) { pick(kActionMacro1); }},
        {"print_status_more_macro_2_cb", [](lv_event_t*) { pick(kActionMacro2); }},
    });
}

void PrintStatusMoreMenu::pick(int action) {
    auto* self = ContextMenu::active_as<PrintStatusMoreMenu>();
    if (!self) {
        spdlog::warn("[PrintStatusMoreMenu] No active instance for event");
        return;
    }
    self->dispatch_action(action);
}

} // namespace helix::ui
