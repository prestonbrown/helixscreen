// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_runout_other_head.cpp
 * @brief Continuing a runout-paused print on another loaded head (#2137).
 *
 * assess() is the generic eligibility every filament system shares; build_plan()
 * is the per-system row. The Snapmaker U1 row is the only one: its firmware takes
 * no new tool map while paused, so the plan labels the empty head with the chosen
 * head's filament record and asks the firmware's Auto-Replenish to re-route.
 */

#include "runout_other_head.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::runout_other_head;
using helix::AmsType;

namespace {

FilamentRecord record(std::string type, std::string color, std::string subtype = "Basic",
                      std::string vendor = "Snapmaker") {
    FilamentRecord r;
    r.vendor = std::move(vendor);
    r.type = std::move(type);
    r.subtype = std::move(subtype);
    r.colors = {std::move(color)};
    return r;
}

HeadFacts head(int index, std::optional<FilamentRecord> rec, bool fed = true, double nozzle = 0.4,
               std::string flow = "standard") {
    HeadFacts h;
    h.head = index;
    h.nozzle_diameter = nozzle;
    h.nozzle_flow = std::move(flow);
    h.loaded_by_feeder = fed;
    h.record = std::move(rec);
    return h;
}

/// Head 0 ran out of red PLA; heads 1-3 hold filament through their feeders.
RunoutFacts paused_runout_on_head0() {
    RunoutFacts f;
    f.runout_head = 0;
    f.active_head = 0;
    f.paused = true;
    f.auto_switch_enabled = true;
    f.original = record("PLA", "FF0000");
    f.heads = {head(0, record("PLA", "FF0000"), false), head(1, record("PLA", "FF0000", "Matte")),
               head(2, record("PETG", "FF0000")), head(3, record("PLA", "0000FF"))};
    return f;
}

const HeadVerdict& verdict(const std::vector<HeadVerdict>& all, int head_index) {
    for (const auto& v : all) {
        if (v.head == head_index) {
            return v;
        }
    }
    FAIL("no verdict for head " << head_index);
    return all.front();
}

} // namespace

TEST_CASE("runout other head: what makes each head eligible, warned about or refused",
          "[runout_other_head]") {
    struct Row {
        const char* name;
        void (*change)(RunoutFacts&);
        int head;
        HeadRefusal refusal;
        bool color_differs = false; // read on eligible rows
        bool variant_differs = false;
    };
    const auto same = [](RunoutFacts&) {};
    const Row rows[] = {
        {"the head that ran out", same, 0, HeadRefusal::IsRunoutHead},
        {"PLA Matte for PLA Basic", same, 1, HeadRefusal::None, false, true},
        {"another polymer", same, 2, HeadRefusal::MaterialMismatch},
        {"another color", same, 3, HeadRefusal::None, true, false},
        {"a filled grade for a plain one",
         [](RunoutFacts& f) { f.heads[1].record = record("PLA-CF", "FF0000"); }, 1,
         HeadRefusal::MaterialMismatch},
        {"support stands in only for itself",
         [](RunoutFacts& f) {
             f.original->type = "HIPS";
             f.heads[1].record->type = "ABS";
         },
         1, HeadRefusal::MaterialMismatch},
        {"another nozzle size", [](RunoutFacts& f) { f.heads[1].nozzle_diameter = 0.6; }, 1,
         HeadRefusal::NozzleSize},
        {"another nozzle flow type", [](RunoutFacts& f) { f.heads[3].nozzle_flow = "high_flow"; },
         3, HeadRefusal::NozzleFlow},
        {"its nozzle unreported", [](RunoutFacts& f) { f.heads[1].nozzle_diameter.reset(); }, 1,
         HeadRefusal::NozzleUnknown},
        {"the runout head's nozzle unreported",
         [](RunoutFacts& f) { f.heads[0].nozzle_flow.clear(); }, 3, HeadRefusal::NozzleUnknown},
        {"not fed by its feeder", [](RunoutFacts& f) { f.heads[1].loaded_by_feeder = false; }, 1,
         HeadRefusal::NotFedByFeeder},
        {"no filament record", [](RunoutFacts& f) { f.heads[1].record.reset(); }, 1,
         HeadRefusal::NoFilamentRecord},
        {"a record with no subtype", [](RunoutFacts& f) { f.heads[3].record->subtype.clear(); }, 3,
         HeadRefusal::NoFilamentRecord},
        {"an unknown material", [](RunoutFacts& f) { f.heads[3].record->type = "Unobtainium"; }, 3,
         HeadRefusal::MaterialUnknown},
        {"the same unknown material on both",
         [](RunoutFacts& f) {
             f.original->type = "Unobtainium";
             f.heads[1].record->type = "Unobtainium";
         },
         1, HeadRefusal::MaterialUnknown},
        {"another head active", [](RunoutFacts& f) { f.active_head = 2; }, 1,
         HeadRefusal::RunoutHeadNotActive},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto f = paused_runout_on_head0();
        row.change(f);
        const auto all = assess(f);
        REQUIRE(all.size() == 4);
        const HeadVerdict& v = verdict(all, row.head);
        CHECK(v.refusal == row.refusal);
        if (row.refusal == HeadRefusal::None) {
            CHECK(v.color_differs == row.color_differs);
            CHECK(v.variant_differs == row.variant_differs);
        }
    }
}

TEST_CASE("runout other head: nothing to compare against offers nothing", "[runout_other_head]") {
    auto f = paused_runout_on_head0();
    f.original.reset();
    CHECK(assess(f).empty());
}

TEST_CASE("runout other head: only the U1 has a row", "[runout_other_head]") {
    CHECK(supported(AmsType::SNAPMAKER));
    CHECK_FALSE(supported(AmsType::AFC));
    CHECK_FALSE(supported(AmsType::HAPPY_HARE));
    const auto plan = build_plan(AmsType::AFC, paused_runout_on_head0(), 1);
    CHECK(plan.refusal == PlanRefusal::Unsupported);
    CHECK(plan.gcode.empty());
}

TEST_CASE("runout other head: U1 copies the chosen head's record, then runs Auto-Replenish",
          "[runout_other_head]") {
    struct Row {
        const char* name;
        void (*change)(FilamentRecord&);
        const char* label;
    };
    const Row rows[] = {
        {"a plain record", [](FilamentRecord&) {},
         "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=0 VENDOR=\"Snapmaker\" FILAMENT_TYPE=PLA "
         "FILAMENT_SUBTYPE=Basic COLOR_NUMS=1 COLORS=0000FF MULTI_MODE=0 ALPHA=255 FORCE=1"},
        {"a multi-color record",
         [](FilamentRecord& r) {
             r.subtype = "Silk";
             r.colors = {"FF0000", "00ff00"};
             r.alpha = 0x80;
             r.multi_mode = 1;
         },
         "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=0 VENDOR=\"Snapmaker\" FILAMENT_TYPE=PLA "
         "FILAMENT_SUBTYPE=Silk COLOR_NUMS=2 COLORS=FF0000,00ff00 MULTI_MODE=1 ALPHA=128 "
         "FORCE=1"},
        // An unquoted apostrophe opens a quoted string in the firmware's parameter split
        // and swallows every parameter after it.
        {"a vendor with an apostrophe", [](FilamentRecord& r) { r.vendor = "O'Brien Rapid"; },
         "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=0 VENDOR=\"O'Brien Rapid\" FILAMENT_TYPE=PLA "
         "FILAMENT_SUBTYPE=Basic COLOR_NUMS=1 COLORS=0000FF MULTI_MODE=0 ALPHA=255 FORCE=1"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto f = paused_runout_on_head0();
        row.change(*f.heads[3].record);
        const auto plan = build_plan(AmsType::SNAPMAKER, f, 3);
        REQUIRE(plan.ok());
        CHECK(plan.gcode ==
              std::vector<std::string>{row.label, "INNER_AUTO_REPLENISH_FILAMENT EXTRUDER=0"});
        CHECK(plan.continues_on == 3);
        CHECK_FALSE(plan.switches_auto_switch_on);
    }
}

TEST_CASE("runout other head: U1 refuses a record it cannot write, in the list and in the plan",
          "[runout_other_head]") {
    struct Row {
        const char* name;
        void (*change)(FilamentRecord&);
    };
    const Row rows[] = {
        {"a color name", [](FilamentRecord& r) { r.colors = {"blue"}; }},
        // FILAMENT_COLOR= stores RRGGBBAA
        {"a color with alpha", [](FilamentRecord& r) { r.colors = {"0000FFFF"}; }},
        {"six colors", [](FilamentRecord& r) { r.colors = std::vector<std::string>(6, "0000FF"); }},
        {"a newline in the subtype", [](FilamentRecord& r) { r.subtype = "Basic\nG28"; }},
        {"a semicolon in the vendor", [](FilamentRecord& r) { r.vendor = "Bad;Vendor"; }},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        auto f = paused_runout_on_head0();
        row.change(*f.heads[3].record);
        CHECK(verdict(assess(AmsType::SNAPMAKER, f), 3).refusal == HeadRefusal::RecordNotWritable);
        CHECK(build_plan(AmsType::SNAPMAKER, f, 3).refusal == PlanRefusal::HeadNotEligible);
    }
    // The generic rule has no opinion.
    auto f = paused_runout_on_head0();
    f.heads[1].record->colors = {"FF0000FF"};
    CHECK(verdict(assess(f), 1).eligible());
}

TEST_CASE("runout other head: U1 turns Auto-Replenish on for this switch only",
          "[runout_other_head]") {
    auto f = paused_runout_on_head0();
    f.auto_switch_enabled = false;
    const auto plan = build_plan(AmsType::SNAPMAKER, f, 3);
    REQUIRE(plan.ok());
    CHECK(plan.switches_auto_switch_on);
    REQUIRE(plan.gcode.size() == 4);
    CHECK(plan.gcode[0] == "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=1");
    CHECK(plan.gcode[2] == "INNER_AUTO_REPLENISH_FILAMENT EXTRUDER=0");
    CHECK(plan.gcode[3] == "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0");
    // A failed script stops before its last line; the caller sends this alone.
    CHECK(plan.restore_gcode == "SET_PRINT_PREFERENCES AUTO_REPLENISH_FILAMENT=0");
    CHECK(build_plan(AmsType::SNAPMAKER, paused_runout_on_head0(), 3).restore_gcode.empty());
}

TEST_CASE("runout other head: U1 refuses while the switch state is unknown",
          "[runout_other_head]") {
    // Turning it on with nothing known to restore would leave it on.
    auto f = paused_runout_on_head0();
    f.auto_switch_enabled.reset();
    CHECK(build_plan(AmsType::SNAPMAKER, f, 3).refusal == PlanRefusal::AutoSwitchUnknown);
}

TEST_CASE("runout other head: a runout head its feeder can still supply offers nothing",
          "[runout_other_head]") {
    // Filament at the port after a jam or tangle: the firmware resumes on the
    // runout head itself and never looks at the others.
    auto f = paused_runout_on_head0();
    f.heads[0].feeder_can_supply = true;
    const auto all = assess(f);
    CHECK(verdict(all, 0).refusal == HeadRefusal::IsRunoutHead);
    CHECK(verdict(all, 1).refusal == HeadRefusal::RunoutHeadStillFeeds);
    CHECK(verdict(all, 3).refusal == HeadRefusal::RunoutHeadStillFeeds);
    CHECK(build_plan(AmsType::SNAPMAKER, f, 3).refusal == PlanRefusal::HeadNotEligible);
}

TEST_CASE("runout other head: the routing moving onto one head is what a switch looks like",
          "[runout_other_head]") {
    auto before = paused_runout_on_head0();
    before.routing = {0, 1, 2, 3, 0};
    auto now = before;
    CHECK(moved_onto(before, now) == -1); // declined: nothing moved
    now.routing = {3, 1, 2, 3, 3};
    CHECK(moved_onto(before, now) == 3);
    CHECK(moved_to(before, now, 3));
    CHECK_FALSE(moved_to(before, now, 1));
    now.routing = {3, 1, 2, 3, 1}; // split across two heads: not one switch
    CHECK(moved_onto(before, now) == -1);
    // No routing seen before sending: the first routing frame is no evidence.
    before.routing.clear();
    now.routing = {3, 1, 2, 3, 3};
    CHECK(moved_onto(before, now) == -1);
}

namespace {

/// The frames a sent switch to head 3 produces, in order, as the firmware's
/// INNER_AUTO_REPLENISH_FILAMENT runs: it rewrites the routing, then its
/// RESUME heats and purges with the print still paused, then prints.
struct SwitchFrames {
    RunoutFacts sent = paused_runout_on_head0();
    RunoutFacts rerouted;
    RunoutFacts printing;
    SwitchFrames() {
        sent.routing = {0, 1, 2, 3};
        rerouted = sent;
        rerouted.routing = {3, 1, 2, 3};
        rerouted.printer_busy = true; // PRINT_REPLENISHING
        printing = rerouted;
        printing.paused = false;
        printing.printer_busy = false;
        printing.active_head = 3;
    }
};

} // namespace

TEST_CASE("runout other head: a switch is done when the print moved to the target and resumed",
          "[runout_other_head]") {
    const SwitchFrames f;
    CHECK(judge_switch(f.sent, f.sent, 3, SendReply::None, 0, 100) == SwitchStep::Wait);
    // Heating and purging on the new head: the print is still paused.
    CHECK(judge_switch(f.sent, f.rerouted, 3, SendReply::None, 0, 60000) == SwitchStep::Wait);
    CHECK(judge_switch(f.sent, f.printing, 3, SendReply::None, 0, 90000) == SwitchStep::Done);
    CHECK(judge_switch(f.sent, f.printing, 3, SendReply::Ok, 0, 90000) == SwitchStep::Done);
    // A timed-out send may still be heating and purging: wait for the outcome.
    CHECK(judge_switch(f.sent, f.sent, 3, SendReply::TransportLost, 60000, 150000) ==
          SwitchStep::Wait);
    CHECK(judge_switch(f.sent, f.printing, 3, SendReply::TransportLost, 60000, 170000) ==
          SwitchStep::Done);
}

TEST_CASE("runout other head: the pause ending alone is not the switch", "[runout_other_head]") {
    // The firmware's own Auto-Replenish refed the runout head in place, or the
    // user resumed it: printing again, routing untouched.
    const SwitchFrames f;
    auto resumed_in_place = f.sent;
    resumed_in_place.paused = false;
    CHECK(judge_switch(f.sent, resumed_in_place, 3, SendReply::None, 0, 1000) == SwitchStep::Wait);
    CHECK(judge_switch(f.sent, resumed_in_place, 3, SendReply::Ok, kSwitchSettleMs, 9000) ==
          SwitchStep::Fail);
    // Without a routing reported before sending, only the pause ending counts.
    auto blind = f.sent;
    blind.routing.clear();
    CHECK(judge_switch(blind, resumed_in_place, 3, SendReply::None, 0, 1000) == SwitchStep::Done);
}

TEST_CASE("runout other head: a switch onto another head than the target is diverted",
          "[runout_other_head]") {
    const SwitchFrames f;
    auto elsewhere = f.printing;
    elsewhere.routing = {1, 1, 2, 3};
    CHECK(judge_switch(f.sent, elsewhere, 3, SendReply::Ok, 0, 9000) == SwitchStep::Diverted);
}

TEST_CASE("runout other head: a silent decline fails once the reply has settled",
          "[runout_other_head]") {
    const SwitchFrames f;
    CHECK(judge_switch(f.sent, f.sent, 3, SendReply::Ok, 100, 100) == SwitchStep::Wait);
    CHECK(judge_switch(f.sent, f.sent, 3, SendReply::Ok, kSwitchSettleMs, 9000) ==
          SwitchStep::Fail);
    CHECK(judge_switch(f.sent, f.sent, 3, SendReply::Refused, kSwitchSettleMs, 9000) ==
          SwitchStep::Fail);
    CHECK(judge_switch(f.sent, f.sent, 3, SendReply::None, 0, kSwitchGiveUpMs) == SwitchStep::Fail);
}

TEST_CASE("runout other head: a resume that fails after the routing moved strands the print",
          "[runout_other_head]") {
    // INNER_AUTO_REPLENISH rewrote the routing, then its RESUME raised
    // (CHECK_FILAMENT_RUNOUT on the new head, a feed that failed): the script
    // stops with an error and the print stays paused on the moved routing.
    const SwitchFrames f;
    auto failed = f.rerouted;
    failed.printer_busy = false; // the RESUME error path sets IDLE
    CHECK(judge_switch(f.sent, failed, 3, SendReply::Refused, 0, 30000) == SwitchStep::Stranded);
    CHECK(judge_switch(f.sent, failed, 3, SendReply::Ok, 100, 30000) == SwitchStep::Wait);
    CHECK(judge_switch(f.sent, failed, 3, SendReply::Ok, kSwitchSettleMs, 30000) ==
          SwitchStep::Stranded);
    CHECK(judge_switch(f.sent, failed, 3, SendReply::None, 0, kSwitchGiveUpMs) ==
          SwitchStep::Stranded);
    // A load that retries outlasts the send's timeout and the give-up: while
    // the firmware still works, nothing is judged.
    CHECK(judge_switch(f.sent, f.rerouted, 3, SendReply::TransportLost, 150000, 300000) ==
          SwitchStep::Wait);
    CHECK(judge_switch(f.sent, f.rerouted, 3, SendReply::TransportLost, 0, kSwitchBusyGiveUpMs) ==
          SwitchStep::Stranded);
    // A failed load on the new head is the filament system's own fault to report.
    CHECK_FALSE(load_failed_by_switch(f.sent, failed, 3));
    failed.heads[3].load_failed = true;
    CHECK(load_failed_by_switch(f.sent, failed, 3));
    CHECK_FALSE(load_failed_by_switch(f.sent, failed, 1));
    // A failure the head already showed when the switch went out brings no new
    // fault: the stranded dialog is the only report.
    auto stale = f.sent;
    stale.heads[3].load_failed = true;
    CHECK_FALSE(load_failed_by_switch(stale, failed, 3));
    // The way out resumes on the new head, as the firmware's own replenish does.
    const auto plan = build_plan(AmsType::SNAPMAKER, f.sent, 3);
    REQUIRE(plan.ok());
    CHECK(plan.resume_gcode == "RESUME REPLENISH=1 REPLENISH_EXTRUDER=3");
    // A moved routing is not offered again.
    CHECK_FALSE(worth_offering(failed));
    CHECK(build_plan(AmsType::SNAPMAKER, failed, 1).refusal == PlanRefusal::PrinterBusy);
}

TEST_CASE("runout other head: nothing is offered or sent while the firmware switches by itself",
          "[runout_other_head]") {
    // Auto-Replenish on: the sensor's PAUSE runs INNER_AUTO_REPLENISH, which
    // finds a match and RESUMEs with PRINT_REPLENISHING held, still paused.
    auto f = paused_runout_on_head0();
    CHECK(worth_offering(f));
    f.printer_busy = true;
    CHECK_FALSE(worth_offering(f));
    const auto all = assess(f);
    CHECK(verdict(all, 1).refusal == HeadRefusal::PrinterBusy);
    CHECK(verdict(all, 3).refusal == HeadRefusal::PrinterBusy);
    CHECK(build_plan(AmsType::SNAPMAKER, f, 3).refusal == PlanRefusal::PrinterBusy);
    // Its routing write lands before PRINT_REPLENISHING is set.
    f = paused_runout_on_head0();
    f.routing = {1, 1, 2, 3};
    CHECK_FALSE(worth_offering(f));
    CHECK(verdict(assess(f), 3).refusal == HeadRefusal::AlreadyMoved);
}

TEST_CASE("runout other head: U1 clears the borrowed label once the print left the empty head",
          "[runout_other_head]") {
    const auto plan = build_plan(AmsType::SNAPMAKER, paused_runout_on_head0(), 3);
    REQUIRE(plan.ok());
    // The firmware's own clear shape: never an Auto-Replenish candidate.
    CHECK(plan.clear_label_gcode ==
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=0 VENDOR=\"NONE\" FILAMENT_TYPE=NONE "
          "FILAMENT_SUBTYPE=NONE COLOR_NUMS=1 COLORS=FFFFFF MULTI_MODE=0 ALPHA=255 FORCE=1");
}

TEST_CASE("runout other head: U1 puts the empty head's record back after a failed switch",
          "[runout_other_head]") {
    // The firmware cleared the runout head at the runout; its backup still
    // holds the original, which the label write replaced.
    auto f = paused_runout_on_head0();
    f.heads[0].record.reset();
    const auto plan = build_plan(AmsType::SNAPMAKER, f, 3);
    REQUIRE(plan.ok());
    CHECK(plan.unlabel_gcode ==
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=0 VENDOR=\"Snapmaker\" FILAMENT_TYPE=PLA "
          "FILAMENT_SUBTYPE=Basic COLOR_NUMS=1 COLORS=FF0000 MULTI_MODE=0 ALPHA=255 FORCE=1\n"
          "SET_PRINT_FILAMENT_CONFIG CONFIG_EXTRUDER=0 VENDOR=\"NONE\" FILAMENT_TYPE=NONE "
          "FILAMENT_SUBTYPE=NONE COLOR_NUMS=1 COLORS=FFFFFF MULTI_MODE=0 ALPHA=255 FORCE=1");
}

TEST_CASE("runout other head: a restore left pending is applied once nothing is in flight",
          "[runout_other_head]") {
    CHECK(pending_restore_step(false, false, true) == PendingRestoreStep::Keep);
    // The switch's own script turns it off; never race it.
    CHECK(pending_restore_step(true, true, true) == PendingRestoreStep::Keep);
    CHECK(pending_restore_step(true, false, std::nullopt) == PendingRestoreStep::Keep);
    CHECK(pending_restore_step(true, false, true) == PendingRestoreStep::Send);
    CHECK(pending_restore_step(true, false, false) == PendingRestoreStep::Clear);
}

TEST_CASE("runout other head: U1 predicts the firmware's choice in head order",
          "[runout_other_head]") {
    // A lower twin whose nozzle is not reported here still wins at the
    // firmware, which knows it; a twin with a known other nozzle does not.
    auto f = paused_runout_on_head0();
    f.heads[1].record = record("PLA", "0000FF");
    f.heads[1].nozzle_flow.clear();
    CHECK(build_plan(AmsType::SNAPMAKER, f, 3).continues_on == 1);
    f.heads[1].nozzle_flow = "high_flow";
    CHECK(build_plan(AmsType::SNAPMAKER, f, 3).continues_on == 3);
}

TEST_CASE("runout other head: what a failed switch left behind and when to offer one",
          "[runout_other_head]") {
    auto f = paused_runout_on_head0();
    const FilamentRecord blue = *f.heads[3].record;
    CHECK_FALSE(label_written(f, blue)); // the record write was refused
    f.heads[0].record = blue;
    CHECK(label_written(f, blue));

    f = paused_runout_on_head0();
    CHECK(worth_offering(f));
    f.heads[0].feeder_can_supply = true; // Resume refeeds the runout head
    CHECK_FALSE(worth_offering(f));
    f = paused_runout_on_head0();
    f.runout_head = 9;
    CHECK_FALSE(worth_offering(f));
}

TEST_CASE("runout other head: U1 refuses outside a runout pause on the runout head",
          "[runout_other_head]") {
    auto f = paused_runout_on_head0();
    f.paused = false;
    CHECK(build_plan(AmsType::SNAPMAKER, f, 3).refusal == PlanRefusal::NotPaused);

    f = paused_runout_on_head0();
    f.active_head = 2;
    CHECK(build_plan(AmsType::SNAPMAKER, f, 3).refusal == PlanRefusal::RunoutHeadNotActive);

    f = paused_runout_on_head0();
    const auto refused = build_plan(AmsType::SNAPMAKER, f, 2); // PETG
    CHECK(refused.refusal == PlanRefusal::HeadNotEligible);
    CHECK(refused.gcode.empty());
    CHECK(refused.continues_on == -1);
    CHECK(build_plan(AmsType::SNAPMAKER, f, 0).refusal == PlanRefusal::HeadNotEligible);
    CHECK(build_plan(AmsType::SNAPMAKER, f, 7).refusal == PlanRefusal::HeadNotEligible);
}

TEST_CASE("runout other head: the runout head stays in charge only while the printer waits on it",
          "[runout_other_head]") {
    auto f = paused_runout_on_head0();
    f.routing = {0, 1, 2, 3};
    CHECK(runout_head_in_charge(f));

    // The window the U1 log showed: its own switch rerouted to head 3 and holds
    // PRINT_REPLENISHING while it heats and purges.
    f.printer_busy = true;
    CHECK_FALSE(runout_head_in_charge(f));

    f = paused_runout_on_head0();
    f.routing = {3, 1, 2, 3};
    CHECK_FALSE(runout_head_in_charge(f));

    f = paused_runout_on_head0();
    f.active_head = 3;
    CHECK_FALSE(runout_head_in_charge(f));
}
