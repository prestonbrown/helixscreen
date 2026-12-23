// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_nav.h"
#include "ui_nav_manager.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_start_grace.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/print_status_widget_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/widget_in_tree.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "filament_op_router.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lvgl/lvgl.h"
#include "macro_param_cache.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_discovery.h"
#include "printer_network_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/print_status_model.h"
#include "src/ui/panel_widgets/print_status_widget.h"
#include "src/ui/panel_widgets/tip_line.h"
#include "standard_macros.h"

#include <map>
#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Access = PrintStatusWidgetTestAccess;
using helix::CachedMacroInfo;
using helix::MacroExecuteCallback;
using helix::PrintStatusWidget;
using helix::PrintStatusWidgetTestAccess;

// Which taps on the home Print Status tile open Print Files
//
// On the home grid every descendant of a tile bubbles its events up to the
// tile (set_event_bubble_recursive, for edit mode). A tap on a child with its
// own action must not also run the tile's, and a tile disabled for want of a
// connection must not act on a tap that bubbled up from a child: LVGL checks
// DISABLED only on the object the finger landed on.

namespace {

constexpr int kConnected = 2;
constexpr int kDisconnected = 0;

struct PrintStatusTapFixture : public LVGLUITestFixture {
    PrintStatusTapFixture() {
        // The tile ignores taps for a second after process start; a test run
        // that reaches here sooner would pass for that reason alone.
        helix::test::wait_out_print_start_grace();
        // Production registers these with the widget at startup.
        TipLine::register_xml_callbacks();
        lv_xml_register_event_cb(nullptr, "print_card_clicked_cb",
                                 PrintStatusWidget::print_card_clicked_cb);
        page_ = lv_obj_create(test_screen());
        lv_obj_set_size(page_, 800, 600);
        tile_ = static_cast<lv_obj_t*>(lv_xml_create(page_, "panel_widget_print_status", nullptr));
        REQUIRE(tile_ != nullptr);
        // What the home grid does to every page it fills.
        ui::set_event_bubble_recursive(page_);
        widget_.attach_tile(tile_, test_screen());
        process_lvgl(10);
    }

    ~PrintStatusTapFixture() override {
        widget_.detach_tile();
        if (page_ && test::widget_in_tree(page_)) {
            lv_obj_delete(page_);
        }
        ui::UpdateQueue::instance().drain();
    }

    void set_connection(int value) {
        lv_subject_set_int(
            get_printer_state().network_state().get_printer_connection_state_subject(), value);
        ui::UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    /// Sends a click to `target` the way the indev does, so it bubbles, and
    /// reports the base panel afterwards.
    PanelId tap(const char* target_name) {
        lv_obj_t* target = lv_obj_find_by_name(tile_, target_name);
        REQUIRE(target != nullptr);
        NavigationManager::instance().set_active(PanelId::Home);
        lv_obj_send_event(target, LV_EVENT_CLICKED, nullptr);
        ui::UpdateQueue::instance().drain();
        return NavigationManager::instance().get_active();
    }

    PrintStatusWidget widget_{PrintStatusWidget::kWidgetId};
    lv_obj_t* page_ = nullptr;
    lv_obj_t* tile_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(PrintStatusTapFixture, "A tap on the idle tip opens the tip, not Print Files",
                 "[print_status][print_status_taps]") {
    set_connection(kConnected);

    // The tile's own tap opens Print Files from a child without an action.
    REQUIRE(tap("ps_idle_greeting") == PanelId::PrintSelect);

    CHECK(tap("tip_container") == PanelId::Home);
}

TEST_CASE_METHOD(PrintStatusTapFixture,
                 "A disconnected tile ignores a tap that bubbles up from a child",
                 "[print_status][print_status_taps]") {
    set_connection(kConnected);
    REQUIRE(tap("ps_idle_greeting") == PanelId::PrintSelect);

    set_connection(kDisconnected);
    REQUIRE(lv_obj_has_state(tile_, LV_STATE_DISABLED));

    CHECK(tap("ps_idle_greeting") == PanelId::Home);
}

// PrintStatusWidget's cached widgets must read nullptr once its tile tree
//        is deleted raw (prestonbrown/helixscreen#1298)
//
// A raw lv_obj_delete() of the page frees the tile without calling detach(), so
// the widget's observers and timers stay live. Every deferred path guards on
// widget_obj_, so that pointer must track the tree's lifetime, not the owner's.

namespace {

lv_obj_t* make_page(lv_obj_t* screen) {
    lv_obj_t* page = lv_obj_create(screen);
    lv_obj_set_size(page, 800, 600);
    return page;
}

lv_obj_t* make_print_status(lv_obj_t* parent) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "panel_widget_print_status", nullptr));
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "print_status thumbnail and idle paths skip a tree that died under a live owner",
                 "[print_status][panel_widget][teardown][uaf][1298]") {
    bool root_null = false;
    {
        PrintStatusWidget widget(PrintStatusWidget::kWidgetId);
        lv_obj_t* page = make_page(test_screen());
        lv_obj_t* comp = make_print_status(page);
        REQUIRE(comp != nullptr);
        widget.attach(comp, test_screen());
        // The active thumbnail exists only while a print holds the machine.
        helix::test::set_wire_state(get_printer_state(), PrintJobState::PRINTING);
        process_lvgl(10);
        process_lvgl(30);
        REQUIRE(lv_obj_find_by_name(comp, "ps_active_thumb_top") != nullptr);

        lv_obj_delete(page);
        root_null = Access::widget_obj(widget) == nullptr;

        // The observers are still subscribed: a new active-print thumbnail and
        // an idle reset both reach the widget after its tree is gone.
        lv_subject_set_string(get_printer_state().print_state().get_print_thumbnail_path_subject(),
                              "A:assets/images/benchy_thumbnail_white.png");
        Access::reset_to_idle(widget);
        process_lvgl(30);
    }
    CHECK(root_null);
}

// The home print-status card must not read idle during a committed start.
//
// During a host-side pre-print block the printer still reports standby, so the card reads
// the print lifecycle (idle variants 0-2, active 3-4) rather than print_state_enum.
//
// The state is driven through the real inputs - update_from_status() plus
// set_print_start_state() - never by writing print_state_enum, which does not
// reach the widget.

namespace {

class PreparingCardFixture : public LVGLTestFixture {
  public:
    PreparingCardFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        PanelWidgetManager::instance().init_widget_subjects();
        helix::print_status_model_init_subjects();

        mock_client.connect("ws://mock/websocket", []() {}, []() {});
        api = std::make_unique<MoonrakerAPI>(mock_client, get_printer_state());
        previous_api_ = get_moonraker_api();
        set_moonraker_api(api.get());

        auto& ps = get_printer_state();
        PrinterStateTestAccess::reset(ps);
        ps.init_subjects(false);
        AmsState::instance().init_subjects(true);
        AmsState::instance().clear_backends();
        set_lifecycle(PrintJobState::STANDBY, PrintStartPhase::IDLE);
    }

    ~PreparingCardFixture() override {
        auto& ps = get_printer_state();
        if (ps.print_state().has_preparing_job()) {
            ps.print_state().retire_preparing(PreparingExit::Superseded);
        }
        ps.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        settle();
        set_moonraker_api(previous_api_);
        AmsState::instance().clear_backends();
        settle();
        mock_client.stop_temperature_simulation();
        mock_client.disconnect();
        api.reset();
    }

    /// One drain is not enough - a handler running during a drain queues more.
    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// PHASE FIRST, then the wire. update_from_status() republishes the lifecycle
    /// using whatever phase is live at that instant, so raising the wire first
    /// publishes a transient Printing on the way to Preparing.
    static void set_lifecycle(PrintJobState wire, PrintStartPhase phase) {
        auto& ps = get_printer_state();
        ps.print_state().set_print_start_state(phase, "", 0);
        settle();
        helix::test::set_wire_state(ps, wire);
        settle();
    }

    /// The app has committed to a job the printer has not accepted: the whole of
    /// a host-side pre-start block.
    static void enter_host_side_preparing() {
        auto& ps = get_printer_state();
        ps.print_state().begin_preparing(PrintJobRef{"chosen.gcode", "", ""});
        ps.print_state().set_print_start_state(PrintStartPhase::HOMING, "", 0);
        settle();
        REQUIRE(ps.print_state().get_print_job_state() == PrintJobState::STANDBY);
        REQUIRE(ps.print_state().get_print_lifecycle() == PrintState::Preparing);
    }

    /// A bare root: whether the tile reads as printing is its active subject,
    /// which the XML's two branches bind.
    lv_obj_t* create_mock_tree() {
        return lv_obj_create(test_screen());
    }

    static bool card_is_active() {
        lv_subject_t* active = lv_xml_get_subject(nullptr, "print_status_tile_active");
        REQUIRE(active != nullptr);
        return lv_subject_get_int(active) == 1;
    }

    MoonrakerClientMock mock_client;
    std::unique_ptr<MoonrakerAPI> api;

  private:
    IMoonrakerAPI* previous_api_ = nullptr;
};

} // namespace

TEST_CASE_METHOD(PreparingCardFixture, "Print card reads the lifecycle from idle to paused",
                 "[print_status_widget][print_state]") {
    PrintStatusWidget w("print_status");
    lv_obj_t* container = create_mock_tree();
    w.attach(container, test_screen());
    settle();
    process_lvgl(50);
    REQUIRE_FALSE(card_is_active());

    // print_stats reads standby for the whole of a host-side pre-print block.
    enter_host_side_preparing();
    process_lvgl(20);
    CHECK(card_is_active());

    get_printer_state().print_state().retire_preparing(PreparingExit::Superseded);
    set_lifecycle(PrintJobState::STANDBY, PrintStartPhase::IDLE);
    process_lvgl(20);
    REQUIRE_FALSE(card_is_active());

    // Firmware-side PRINT_START: Klipper already reports printing.
    set_lifecycle(PrintJobState::PRINTING, PrintStartPhase::HOMING);
    REQUIRE(get_printer_state().print_state().get_print_lifecycle() == PrintState::Preparing);
    process_lvgl(20);
    CHECK(card_is_active());

    for (const PrintJobState wire : {PrintJobState::PRINTING, PrintJobState::PAUSED}) {
        CAPTURE(static_cast<int>(wire));
        set_lifecycle(wire, PrintStartPhase::IDLE);
        process_lvgl(20);
        CHECK(card_is_active());
    }

    w.detach();
}

// The fourth filament dispatch surface: the IDLE runout dialog.
//
// Its "Load filament" button goes through plan_load() like every other filament surface,
// with ParamPolicy::Suppress: nothing is printing, and a second modal must not stack on the
// live guidance dialog.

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
