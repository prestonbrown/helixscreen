// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_widget_preparing_card.cpp
 * @brief The home print-status card must not read idle during a committed start.
 *
 * Run with: ./build/bin/helix-tests "[print_status_widget][print_state]"
 *
 * During a host-side pre-print block the printer still reports standby, so the card reads
 * the print lifecycle (idle variants 0-2, active 3-4) rather than print_state_enum.
 *
 * The state is driven through the real inputs - update_from_status() plus
 * set_print_start_state() - never by writing print_state_enum, which does not
 * reach the widget.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/printer_state_test_access.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "print_lifecycle_state.h"
#include "print_start_phase.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "src/ui/panel_widgets/print_status_model.h"
#include "src/ui/panel_widgets/print_status_widget.h"

#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;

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
