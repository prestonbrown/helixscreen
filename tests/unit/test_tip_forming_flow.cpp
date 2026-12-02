// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tip_forming_flow.cpp
 * @brief The passes of a tip forming tune: what each event sends, and what every
 *        ending puts back (#2187).
 *
 * Run with: ./build/bin/helix-tests "[tip_forming_flow]"
 */

#include "tip_forming_flow.h"

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::tip;
using Catch::Approx;

namespace {

constexpr int kLane = 0;

TipFormSetup setup(bool form_tip_on = true) {
    TipFormSetup s;
    s.slot = kLane;
    s.print_temp_c = 220;
    s.min_temp_c = 180;
    s.zones = *hotend_zones({21.0f, 24.5f, 19.0f});
    s.loaded = TipFormValues{};
    s.first = suggest(s.zones, 220, s.loaded);
    s.form_tip_on = form_tip_on;
    return s;
}

/// One pass from Confirm to Judge with the lane not in the toolhead.
void run_pass(TipFormFlow& f) {
    REQUIRE(f.stage() == TipFormStage::Confirm);
    (void)f.confirmed(-1);
    (void)f.op_finished(true, "");
    (void)f.op_finished(true, "");
    (void)f.op_finished(true, "");
    REQUIRE(f.stage() == TipFormStage::Judge);
}

} // namespace

TEST_CASE("a tune is refused in the order the reasons matter", "[tip_forming_flow]") {
    CHECK(tip_form_refusal(PrintState::Printing, false, false, true, false, true) ==
          TipFormRefusal::JobHoldsMachine);
    CHECK(tip_form_refusal(PrintState::Paused, true, true, false, true, false) ==
          TipFormRefusal::JobHoldsMachine);
    CHECK(tip_form_refusal(PrintState::Idle, false, true, false, true, false) ==
          TipFormRefusal::NotReady);
    CHECK(tip_form_refusal(PrintState::Idle, true, false, false, true, false) ==
          TipFormRefusal::NoTipForming);
    CHECK(tip_form_refusal(PrintState::Idle, true, true, true, true, false) ==
          TipFormRefusal::CutterInUse);
    CHECK(tip_form_refusal(PrintState::Idle, true, true, false, false, false) ==
          TipFormRefusal::NoLane);
    CHECK(tip_form_refusal(PrintState::Idle, true, true, false, true, true) ==
          TipFormRefusal::SystemBusy);
    CHECK(tip_form_refusal(PrintState::Idle, true, true, false, true, false) == TipFormRefusal::Ok);
}

TEST_CASE("one pass applies the values, then loads, forms and ejects the lane",
          "[tip_forming_flow]") {
    TipFormFlow f(setup(/*form_tip_on=*/false));
    CHECK(f.start_pass().empty());
    REQUIRE(f.stage() == TipFormStage::Confirm);

    const TipFormActions go = f.confirmed(-1);
    CHECK(go.apply);
    CHECK(go.form_tip == 1);
    CHECK(go.load_slot == kLane);
    CHECK(go.unload_slot == -1);
    CHECK(f.stage() == TipFormStage::Loading);
    CHECK(f.pass() == 1);

    const TipFormActions form = f.op_finished(true, "");
    CHECK(form.unload_slot == kLane);
    CHECK_FALSE(form.apply);
    CHECK(f.stage() == TipFormStage::Forming);

    const TipFormActions eject = f.op_finished(true, "");
    CHECK(eject.eject_slot == kLane);
    CHECK(f.stage() == TipFormStage::Ejecting);

    CHECK(f.op_finished(true, "").empty());
    CHECK(f.stage() == TipFormStage::Judge);
}

TEST_CASE("a lane already in the toolhead goes straight to forming", "[tip_forming_flow]") {
    TipFormFlow f(setup());
    (void)f.start_pass();
    const TipFormActions a = f.confirmed(kLane);
    CHECK(a.apply);
    CHECK(a.form_tip == -1); // already on
    CHECK(a.load_slot == -1);
    CHECK(a.unload_slot == kLane);
    CHECK(f.stage() == TipFormStage::Forming);
}

TEST_CASE("another lane in the toolhead leaves with its own values first", "[tip_forming_flow]") {
    TipFormFlow f(setup());
    (void)f.start_pass();
    const TipFormActions clear = f.confirmed(2);
    CHECK(clear.clear_slot == 2);
    CHECK_FALSE(clear.apply);
    CHECK(f.stage() == TipFormStage::Clearing);
    CHECK(f.pass() == 0);

    const TipFormActions load = f.op_finished(true, "");
    CHECK(load.apply);
    CHECK(load.load_slot == kLane);
    CHECK(f.stage() == TipFormStage::Loading);
    CHECK(f.pass() == 1);
}

TEST_CASE("a failed operation stops the pass and keeps the error", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    (void)f.start_pass();
    (void)f.confirmed(-1);
    (void)f.op_finished(true, "");
    REQUIRE(f.stage() == TipFormStage::Forming);
    CHECK(f.op_finished(false, "Hub not clear").empty());
    CHECK(f.stage() == TipFormStage::Failed);
    CHECK(f.error() == "Hub not clear");

    const TipFormActions out = f.leave();
    CHECK(out.apply_loaded);
    CHECK(out.form_tip == 0);
    CHECK(out.release_heat);
    CHECK(f.ended());
}

TEST_CASE("try again runs the adjusted values as the next pass", "[tip_forming_flow]") {
    TipFormFlow f(setup());
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::Blob);
    REQUIRE(f.stage() == TipFormStage::Result);
    CHECK(f.last_adjustment().next.cooling_moves == 10);

    (void)f.try_again();
    CHECK(f.stage() == TipFormStage::Confirm);
    CHECK(f.next_values().cooling_moves == 10);
    CHECK(f.next_values().toolchange_temp == Approx(185.0f));
    const TipFormActions a = f.confirmed(-1);
    CHECK(a.apply);
    CHECK(f.values().cooling_moves == 10);
    CHECK(f.pass() == 2);
}

TEST_CASE("back from the confirm returns where it came from", "[tip_forming_flow]") {
    TipFormFlow f(setup());
    (void)f.start_pass();
    CHECK(f.back().empty());
    CHECK(f.stage() == TipFormStage::Setup);
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::CleanTaper);
    (void)f.start_pass();
    (void)f.back();
    CHECK(f.stage() == TipFormStage::Result);
}

TEST_CASE("leaving unsaved puts the firmware's values and form_tip back", "[tip_forming_flow]") {
    TipFormFlow f(setup(/*form_tip_on=*/false));
    (void)f.start_pass();
    run_pass(f);
    const TipFormActions out = f.leave();
    CHECK(out.apply_loaded);
    CHECK(out.form_tip == 0);
    CHECK(out.release_heat);
    CHECK_FALSE(out.save);
}

TEST_CASE("leaving before any pass sends nothing", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    CHECK(f.leave().empty());
    CHECK(f.ended());
}

TEST_CASE("leaving after a save keeps the saved values", "[tip_forming_flow]") {
    TipFormFlow f(setup(/*form_tip_on=*/false));
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::CleanTaper);

    SECTION("tip forming turned on with the save stays on") {
        const TipFormActions s = f.save(true);
        CHECK(s.save);
        CHECK(s.save_form_tip_on);
        CHECK(s.apply); // the firmware runs what is saved, restarted since or not
        CHECK(s.form_tip == 1);
        CHECK(f.save_finished(true, "").record);
        CHECK(f.stage() == TipFormStage::Saved);
        const TipFormActions out = f.leave();
        CHECK_FALSE(out.apply_loaded);
        CHECK(out.form_tip == -1);
        CHECK(out.release_heat);
    }
    SECTION("tip forming left off goes back off") {
        const TipFormActions s = f.save(false);
        CHECK_FALSE(s.save_form_tip_on);
        CHECK(s.apply);
        CHECK(s.form_tip == -1);
        (void)f.save_finished(true, "");
        const TipFormActions out = f.leave();
        CHECK_FALSE(out.apply_loaded);
        CHECK(out.form_tip == 0);
    }
}

TEST_CASE("a failed save returns to the result with the error", "[tip_forming_flow]") {
    TipFormFlow f(setup());
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::CleanTaper);
    (void)f.save(false);
    CHECK_FALSE(f.save_finished(false, "no [AFC_form_tip] section").record);
    CHECK(f.stage() == TipFormStage::Result);
    CHECK(f.error() == "no [AFC_form_tip] section");
    CHECK(f.leave().apply_loaded);
}

TEST_CASE("leaving mid-operation ends the tune when the operation does", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    (void)f.start_pass();
    (void)f.confirmed(-1);
    CHECK(f.leave().empty());
    CHECK_FALSE(f.ended());
    const TipFormActions out = f.op_finished(true, "");
    CHECK(out.load_slot == -1);
    CHECK(out.unload_slot == -1);
    CHECK(out.apply_loaded);
    CHECK(out.form_tip == 0);
    CHECK(f.ended());
}

TEST_CASE("a print starting mid-pass puts the values back and moves nothing more",
          "[tip_forming_flow]") {
    TipFormFlow f(setup(/*form_tip_on=*/false));
    (void)f.start_pass();
    (void)f.confirmed(-1);
    REQUIRE(f.stage() == TipFormStage::Loading);
    const TipFormActions out = f.interrupted("A print started");
    CHECK(out.apply_loaded);
    CHECK(out.form_tip == 0);
    CHECK(out.load_slot == -1);
    CHECK(out.unload_slot == -1);
    CHECK(f.stage() == TipFormStage::Failed);
    CHECK(f.op_finished(true, "").empty());
    CHECK(f.stage() == TipFormStage::Failed);
    // Put back once: leaving later sends nothing more back.
    const TipFormActions left = f.leave();
    CHECK_FALSE(left.apply_loaded);
    CHECK(left.form_tip == -1);
}

TEST_CASE("a print starting between passes puts the values back too", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::Blob);
    const TipFormActions out = f.interrupted("A print started");
    CHECK(out.apply_loaded);
    CHECK(out.form_tip == 0);
    CHECK(f.stage() == TipFormStage::Failed);
}

TEST_CASE("after a firmware restart nothing is sent back", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    (void)f.start_pass();
    (void)f.confirmed(-1);
    CHECK(f.interrupted("Klipper restarted", /*firmware_restarted=*/true).empty());
    CHECK(f.stage() == TipFormStage::Failed);
    CHECK_FALSE(f.leave().apply_loaded);
}

TEST_CASE("every pass switches tip forming on while it was off", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::Blob);
    (void)f.try_again();
    CHECK(f.confirmed(-1).form_tip == 1);
}

TEST_CASE("leaving mid-save ends the tune when the save answers", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::CleanTaper);
    (void)f.save(false);
    CHECK(f.leave().empty());
    CHECK_FALSE(f.ended());

    SECTION("a save that lands is kept and recorded") {
        const TipFormActions out = f.save_finished(true, "");
        CHECK(out.record);
        CHECK_FALSE(out.apply_loaded);
        CHECK(out.form_tip == 0);
        CHECK(f.ended());
    }
    SECTION("a save that fails puts the values back") {
        const TipFormActions out = f.save_finished(false, "upload failed");
        CHECK_FALSE(out.record);
        CHECK(out.apply_loaded);
        CHECK(f.ended());
    }
}

TEST_CASE("abandoning mid-save keeps the values being saved", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::CleanTaper);
    (void)f.save(false);
    const TipFormActions out = f.abandon();
    CHECK_FALSE(out.apply_loaded);
    CHECK_FALSE(out.record);
    CHECK(f.ended());
}

TEST_CASE("abandoning mid-operation ends the tune at once", "[tip_forming_flow]") {
    TipFormFlow f(setup(false));
    (void)f.start_pass();
    (void)f.confirmed(-1);
    const TipFormActions out = f.abandon();
    CHECK(out.apply_loaded);
    CHECK(out.form_tip == 0);
    CHECK(f.ended());
    CHECK(f.abandon().empty());
}

TEST_CASE("values tried again are not the pass's until a pass runs them", "[tip_forming_flow]") {
    TipFormFlow f(setup());
    (void)f.start_pass();
    run_pass(f);
    (void)f.judged(TipShape::Blob);
    (void)f.try_again();
    SECTION("refused") {
        (void)f.refused("Put the strand back");
    }
    SECTION("backed out of") {
        (void)f.back();
    }
    REQUIRE(f.stage() == TipFormStage::Result);
    CHECK(f.values().cooling_moves == 8);
    CHECK(f.save(false).save);
    CHECK(f.values().cooling_moves == 8); // what the save writes: the pass that ran
}
