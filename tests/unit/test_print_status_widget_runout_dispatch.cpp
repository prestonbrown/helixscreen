// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_widget_runout_dispatch.cpp
 * @brief The fourth filament dispatch surface: the IDLE runout dialog.
 *
 * Run with: ./build/bin/helix-tests "[print_status_widget][dispatch]"
 *
 * Its "Load filament" button goes through plan_load() like every other filament surface,
 * with ParamPolicy::Suppress: nothing is printing, and a second modal must not stack on the
 * live guidance dialog.
 */

#include "ui_nav_manager.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_status_widget_test_access.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_op_router.h"
#include "macro_param_cache.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/print_status_model.h"
#include "standard_macros.h"

#include <map>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::CachedMacroInfo;
using helix::MacroExecuteCallback;
using helix::PrintStatusWidget;
using helix::PrintStatusWidgetTestAccess;

namespace {

/// Gcode the tier-3 load fallback must contain (filament_load_fallback_gcode()).
constexpr const char* kLoadFallbackMarker = "G1 E56";

bool s_widget_subjects_ready = false;

class IdleRunoutDispatchFixture : public LVGLTestFixture {
  public:
    IdleRunoutDispatchFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        if (!s_widget_subjects_ready) {
            helix::PanelWidgetManager::instance().init_widget_subjects();
            s_widget_subjects_ready = true;
        }
        // PrintStatusWidget's static-inline subjects come from its own ctor, not
        // from init_widget_subjects(): the "print_status" registry row carries a
        // null init_subjects hook. Idempotent.
        helix::print_status_model_init_subjects();

        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, state);
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());

        // No AMS backend: the shape a basic runout-sensor printer has, and the
        // one a navigate-away handler would mishandle.
        helix::AmsState::instance().clear_backends();
        // Empty cache => MacroParamKnowledge::UNKNOWN, i.e. the branch that WOULD
        // prompt. The only way to prove Suppress suppresses something.
        helix::MacroParamCache::instance().clear();

        helix::ui::set_filament_param_prompter([this](const std::string&, const CachedMacroInfo&,
                                                      const std::map<std::string, std::string>&,
                                                      MacroExecuteCallback) { ++prompt_count; });
    }

    ~IdleRunoutDispatchFixture() override {
        helix::ui::set_filament_param_prompter({});
        set_moonraker_api(previous_api_);
        StandardMacros::instance().reset();
        helix::MacroParamCache::instance().clear();
        helix::AmsState::instance().clear_backends();
        helix::ui::UpdateQueue::instance().drain();
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    void configure_filament_macros() {
        helix::PrinterDiscovery hardware;
        nlohmann::json objects = {"extruder", "gcode_macro LOAD_FILAMENT"};
        hardware.parse_objects(objects);
        StandardMacros::instance().reset();
        StandardMacros::instance().init(hardware);
        REQUIRE_FALSE(StandardMacros::instance().get(StandardMacroSlot::LoadFilament).is_empty());
    }

    void clear_filament_macros() {
        StandardMacros::instance().reset();
        REQUIRE(StandardMacros::instance().get(StandardMacroSlot::LoadFilament).is_empty());
    }

    [[nodiscard]] bool gcode_sent_containing(const std::string& needle) const {
        for (const auto& script : mock_client.gcode_script_history()) {
            if (script.find(needle) != std::string::npos) {
                return true;
            }
        }
        return false;
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPI> api;

    int prompt_count = 0;

  private:
    helix::IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

// The dialog stays up while it loads: navigating would tear the dashboard out from under it,
// and a MacroParamModal (the UNKNOWN-params branch) would stack on it.
TEST_CASE_METHOD(IdleRunoutDispatchFixture,
                 "Idle runout load sends the macro with no prompt and no navigation",
                 "[print_status_widget][dispatch][runout][params]") {
    configure_filament_macros();
    REQUIRE(helix::AmsState::instance().get_backend() == nullptr);
    const helix::PanelId before = NavigationManager::instance().get_active();

    PrintStatusWidget widget("print_status");
    PrintStatusWidgetTestAccess::dispatch_load(widget);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing("LOAD_FILAMENT"));
    CHECK(NavigationManager::instance().get_active() == before);
}

TEST_CASE_METHOD(IdleRunoutDispatchFixture,
                 "Idle runout load with no backend and no macro falls back to raw gcode",
                 "[print_status_widget][dispatch][runout]") {
    clear_filament_macros();

    PrintStatusWidget widget("print_status");
    PrintStatusWidgetTestAccess::dispatch_load(widget);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(prompt_count == 0);
    CHECK(gcode_sent_containing(kLoadFallbackMarker));
}
