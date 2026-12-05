// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Auto-clear Creality's latched box_save.error (BOX_ERROR_CLEAR) when an active
// print terminates via Cancelled or Error on stock CFS firmware (#2250).

#include "../lvgl_test_fixture.h"
#include "../test_helpers/cfs_test_fixtures.h"
#include "ams_backend_cfs.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "printer_discovery.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/print_state_test_drivers.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;
using namespace helix;
using helix::test::CfsLifecycleHelper;
using helix::test::make_flat_box;
using helix::test::make_flat_fork_box;
using helix::test::set_wire_state;

namespace {

// CfsLifecycleHelper wired with its MoonrakerClientMock so start()/stop() run
// the real subscription + print-lifecycle observer path while execute_gcode()
// captures emitted commands.
class CfsCancelClearHelper : public CfsLifecycleHelper {
  public:
    CfsCancelClearHelper() {
        client_ = &client;
    }

    ~CfsCancelClearHelper() override {
        stop();
    }

    void fire_box_status(const nlohmann::json& box) {
        handle_status(nlohmann::json{{"box", box}});
    }

    void reset_for_klipper_restart() {
        on_klipper_restarted();
    }
};

void drain_lifecycle(LVGLTestFixture& fixture) {
    fixture.process_lvgl(10);
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

void drive_wire(LVGLTestFixture& fixture, CfsCancelClearHelper& backend, PrintJobState s) {
    set_wire_state(backend.state, s);
    drain_lifecycle(fixture);
}

int count_box_error_clear(const std::vector<std::string>& cmds) {
    int count = 0;
    for (const auto& cmd : cmds) {
        if (cmd == "BOX_ERROR_CLEAR") {
            ++count;
        }
    }
    return count;
}

} // namespace

TEST_CASE_METHOD(
    LVGLTestFixture,
    "CFS clears latched stock box error when an active print cancels or errors (#2250)",
    "[ams][cfs][cancel-clear]") {
    CfsCancelClearHelper backend;
    drive_wire(*this, backend, PrintJobState::STANDBY);
    REQUIRE(backend.start().success());
    drain_lifecycle(*this);
    REQUIRE(backend.captured.empty());

    SECTION("Printing -> Cancelled emits BOX_ERROR_CLEAR once on stock K2") {
        drive_wire(*this, backend, PrintJobState::PRINTING);
        CHECK(backend.captured.empty());

        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ERROR_CLEAR"});
    }

    SECTION("Printing -> Paused -> Cancelled emits BOX_ERROR_CLEAR only on cancel") {
        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::PAUSED);
        CHECK(backend.captured.empty());

        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ERROR_CLEAR"});
    }

    SECTION("Preparing -> Cancelled emits BOX_ERROR_CLEAR once") {
        backend.state.print_state().set_print_start_state(PrintStartPhase::HOMING, "", 0);
        drain_lifecycle(*this);
        REQUIRE(backend.state.print_state().get_print_lifecycle() == PrintState::Preparing);
        CHECK(backend.captured.empty());

        backend.state.print_state().set_print_start_state(PrintStartPhase::IDLE, "", 0);
        set_wire_state(backend.state, PrintJobState::CANCELLED);
        drain_lifecycle(*this);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ERROR_CLEAR"});
    }

    SECTION("Printing -> Error emits BOX_ERROR_CLEAR once") {
        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::ERROR);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ERROR_CLEAR"});
    }

    SECTION("Stock K1 dialect also emits BOX_ERROR_CLEAR on cancel") {
        CfsTestAccess::set_macro_variant_k1(backend);
        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(backend.captured == std::vector<std::string>{"BOX_ERROR_CLEAR"});
    }

    SECTION("Normal completion and resume do not emit BOX_ERROR_CLEAR") {
        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::PAUSED);
        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::COMPLETE);
        CHECK(backend.captured.empty());
    }

    SECTION("Idle -> Cancelled and duplicate Cancelled do not emit BOX_ERROR_CLEAR") {
        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(backend.captured.empty());

        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(count_box_error_clear(backend.captured) == 1);

        // Repeat Cancelled without another active print: no second clear.
        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(count_box_error_clear(backend.captured) == 1);

        // A second cancelled print clears again.
        drive_wire(*this, backend, PrintJobState::STANDBY);
        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(count_box_error_clear(backend.captured) == 2);
    }

    SECTION("Fork flat schema does not emit BOX_ERROR_CLEAR on cancel") {
        PrinterDiscovery discovery;
        discovery.parse_objects(
            nlohmann::json::array({"box", "gcode_macro BOX_LOAD", "gcode_macro BOX_UNLOAD",
                                   "gcode_macro _BOX_SLOT_SET", "gcode_macro _BOX_SLOT_CLEAR"}));
        backend.set_discovery(discovery);
        backend.fire_box_status(make_flat_fork_box());
        REQUIRE(CfsTestAccess::schema(backend) == CfsSchema::Flat);
        REQUIRE(CfsTestAccess::macro_variant(backend) == CfsMacroVariant::Fork);

        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(backend.captured.empty());
    }

    SECTION("Unidentified flat schema does not emit BOX_ERROR_CLEAR on cancel") {
        backend.fire_box_status(make_flat_box("PLA", "eSUN", "Black PLA", "#111111"));
        REQUIRE(CfsTestAccess::schema(backend) == CfsSchema::Flat);

        drive_wire(*this, backend, PrintJobState::PRINTING);
        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(backend.captured.empty());
    }

    SECTION("stop() unsubscribes from print lifecycle") {
        drive_wire(*this, backend, PrintJobState::PRINTING);
        backend.stop();
        drive_wire(*this, backend, PrintJobState::CANCELLED);
        CHECK(backend.captured.empty());
    }

    SECTION(
        "on_klipper_restarted() resets prior print state so post-restart error does not clear") {
        drive_wire(*this, backend, PrintJobState::PRINTING);
        backend.reset_for_klipper_restart();
        drive_wire(*this, backend, PrintJobState::ERROR);
        CHECK(backend.captured.empty());
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CFS does not emit BOX_ERROR_CLEAR on startup when printer is already Cancelled",
                 "[ams][cfs][cancel-clear]") {
    CfsCancelClearHelper backend;
    set_wire_state(backend.state, PrintJobState::CANCELLED);
    drain_lifecycle(*this);

    REQUIRE(backend.start().success());
    drain_lifecycle(*this);
    CHECK(backend.captured.empty());
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "CFS clears latched box error when printer starts up Paused and then cancels (#2250)",
    "[ams][cfs][cancel-clear]") {
    CfsCancelClearHelper backend;
    set_wire_state(backend.state, PrintJobState::PAUSED);
    drain_lifecycle(*this);

    REQUIRE(backend.start().success());
    drain_lifecycle(*this);
    REQUIRE(backend.captured.empty());

    drive_wire(*this, backend, PrintJobState::CANCELLED);
    CHECK(backend.captured == std::vector<std::string>{"BOX_ERROR_CLEAR"});
}
