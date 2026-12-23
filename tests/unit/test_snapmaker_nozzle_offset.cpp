// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_snapmaker_nozzle_offset_overlay.h"

#include "../lvgl_test_fixture.h"
#include "app_globals.h"
#include "calibration_history_store.h"
#include "cleanup_hold.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"
#include "snapmaker_nozzle_offset.h"
#include "snapmaker_nozzle_properties.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix::snapmaker::nozzle_offset;
using namespace helix;
using Phase = helix::snapmaker::nozzle_offset::Runner::Phase;
using nlohmann::json;
using namespace helix::snapmaker::nozzle;

// The U1 multi-toolhead offset calibration plan and its runner
//
// The invariant the runner tests pin is the exit discipline: every command
// after PRESTART refuses outside the firmware's XYZ_OFFSET_CALIBRATE state,
// and EXIT is the only way out, so a finished, failed or cancelled run sends
// it exactly once and a run that never started sends nothing.

namespace {

/// Records every command the runner sends and lets the test finish them.
struct Harness {
    struct Sent {
        std::string gcode;
        uint32_t timeout_ms;
        Runner::Completion done;
    };
    std::vector<Sent> sent;
    int aborts = 0;
    int changes = 0;
    Runner runner{Runner::Hooks{
        [this](const std::string& gcode, uint32_t timeout_ms, Runner::Completion done) {
            sent.push_back({gcode, timeout_ms, std::move(done)});
        },
        [this]() { ++aborts; }, [this]() { ++changes; }}};

    /// Completes the most recent command.
    void finish(bool ok = true, const std::string& error = {}) {
        REQUIRE_FALSE(sent.empty());
        auto done = sent.back().done;
        done(ok, error);
    }

    /// Completes commands and confirms prompts until the runner is waiting on
    /// @p gcode (sent, not yet finished) or leaves the run.
    void advance_to(const std::string& gcode) {
        for (int guard = 0; guard < 100; ++guard) {
            if (runner.phase() == Runner::Phase::AwaitingUser) {
                runner.confirm();
                continue;
            }
            if (runner.phase() != Runner::Phase::Running) {
                return;
            }
            if (sent.back().gcode == gcode) {
                return;
            }
            finish();
        }
        FAIL("runner did not reach " << gcode);
    }

    [[nodiscard]] int exits() const {
        int n = 0;
        for (const auto& s : sent) {
            n += s.gcode == kExitGcode ? 1 : 0;
        }
        return n;
    }
};

} // namespace

TEST_CASE("the plan follows the stock screen's order", "[snapmaker][nozzle_offset]") {
    const auto steps = build_sequence();
    std::vector<std::string> gcode;
    for (const auto& s : steps) {
        gcode.push_back(s.gcode);
    }
    std::vector<std::string> expected = {"EXTRUDER_OFFSET_ACTION_PRESTART"};
    for (int t = 0; t < kHeads; ++t) {
        const std::string id = "T" + std::to_string(t);
        expected.push_back("EXTRUDER_OFFSET_ACTION_HEAT TOOL_ID=" + id);
        expected.push_back("EXTRUDER_OFFSET_ACTION_AUTO_CLEAN TOOL_ID=" + id +
                           " SAFE_MOVE_Y_POS=250");
        expected.push_back("EXTRUDER_OFFSET_ACTION_MANUAL_CLEAN TOOL_ID=" + id);
        expected.push_back("EXTRUDER_OFFSET_ACTION_WAIT_COOL TOOL_ID=" + id + " TEMP=140");
    }
    expected.push_back("EXTRUDER_OFFSET_ACTION_DETECT_PLATE PRESENCE=0");
    for (int t = 0; t < kHeads; ++t) {
        expected.push_back("EXTRUDER_OFFSET_ACTION_PROBE_CALIBRATE TOOL_ID=T" + std::to_string(t));
    }
    REQUIRE(gcode == expected);

    SECTION("the user cleans each nozzle after it is parked, before it cools") {
        for (const auto& s : steps) {
            const bool cool = s.kind == StepKind::WaitCool;
            REQUIRE((s.prompt_before == Prompt::CleanNozzle) == cool);
        }
    }
    SECTION("the PEI sheet comes off before the plate check, and nowhere else") {
        int plate_prompts = 0;
        for (const auto& s : steps) {
            if (s.prompt_before == Prompt::RemovePlate) {
                ++plate_prompts;
                REQUIRE(s.kind == StepKind::DetectPlate);
            }
        }
        REQUIRE(plate_prompts == 1);
    }
    SECTION("per-head steps name their head") {
        for (const auto& s : steps) {
            const bool machine_wide =
                s.kind == StepKind::Prestart || s.kind == StepKind::DetectPlate;
            REQUIRE((s.tool == -1) == machine_wide);
        }
    }
}

TEST_CASE("a coded firmware fault reads as words", "[snapmaker][nozzle_offset]") {
    SECTION("the firmware's own msg when we have no wording for the code") {
        REQUIRE(
            failure_text(R"({"coded": "0003-0530-0000-0009", "msg":"Operation requires state"})") ==
            "Operation requires state");
    }
    SECTION("plain text passes through") {
        REQUIRE(failure_text("Probe samples exceed tolerance") == "Probe samples exceed tolerance");
    }
    SECTION("a malformed object passes through as it arrived") {
        REQUIRE(failure_text(R"({"coded": broken)") == R"({"coded": broken)");
    }
}

TEST_CASE("results come from each head's extruder_offset", "[snapmaker][nozzle_offset]") {
    nlohmann::json response = {{"result",
                                {{"status",
                                  {{"extruder", {{"extruder_offset", {0.07, -0.03, 0.0}}}},
                                   {"extruder1", {{"extruder_offset", {0.08, 0.03, 0.09}}}},
                                   {"extruder2", {{"extruder_offset", {0.01, 0.02, 0.27}}}},
                                   {"extruder3", {{"extruder_offset", {-0.08, -0.01, 0.06}}}}}}}}};
    const auto offsets = offsets_from_query(response);
    REQUIRE(offsets.has_value());
    REQUIRE(offsets->size() == 4);
    REQUIRE((*offsets)[0][0] == Catch::Approx(0.07));
    REQUIRE((*offsets)[2][2] == Catch::Approx(0.27));
    REQUIRE((*offsets)[3][1] == Catch::Approx(-0.01));

    SECTION("a missing head reads as no result") {
        response["result"]["status"].erase("extruder2");
        REQUIRE_FALSE(offsets_from_query(response).has_value());
    }
    SECTION("the query asks for exactly those fields") {
        const auto params = offsets_query_params();
        for (const char* name : {"extruder", "extruder1", "extruder2", "extruder3"}) {
            REQUIRE(params["objects"][name] == nlohmann::json::array({"extruder_offset"}));
        }
    }
}

TEST_CASE("a full run walks every step and exits once", "[snapmaker][nozzle_offset]") {
    Harness h;
    h.runner.start();
    REQUIRE(h.runner.phase() == Runner::Phase::Running);
    REQUIRE(h.sent.size() == 1);
    REQUIRE(h.sent[0].gcode == "EXTRUDER_OFFSET_ACTION_PRESTART");
    REQUIRE(h.sent[0].timeout_ms == kStepTimeoutMs);

    SECTION("a parked nozzle waits for the user before it cools") {
        h.advance_to("EXTRUDER_OFFSET_ACTION_MANUAL_CLEAN TOOL_ID=T0");
        const size_t before = h.sent.size();
        h.finish();
        REQUIRE(h.runner.phase() == Runner::Phase::AwaitingUser);
        REQUIRE(h.runner.prompt() == Prompt::CleanNozzle);
        REQUIRE(h.runner.current_step()->tool == 0);
        REQUIRE(h.sent.size() == before);
        h.runner.confirm();
        REQUIRE(h.runner.phase() == Runner::Phase::Running);
        REQUIRE(h.sent.back().gcode == "EXTRUDER_OFFSET_ACTION_WAIT_COOL TOOL_ID=T0 TEMP=140");
    }

    SECTION("the last probe ends in EXIT, then Done") {
        h.advance_to("EXTRUDER_OFFSET_ACTION_PROBE_CALIBRATE TOOL_ID=T3");
        h.finish();
        REQUIRE(h.runner.phase() == Runner::Phase::Finishing);
        REQUIRE(h.sent.back().gcode == kExitGcode);
        h.finish();
        REQUIRE(h.runner.phase() == Runner::Phase::Done);
        REQUIRE(h.exits() == 1);
        REQUIRE(h.aborts == 0);
        h.runner.cancel();
        REQUIRE(h.exits() == 1);
        REQUIRE(h.runner.phase() == Runner::Phase::Done);
    }
}

TEST_CASE("a failed step exits and reports why", "[snapmaker][nozzle_offset]") {
    Harness h;
    h.runner.start();
    h.advance_to("EXTRUDER_OFFSET_ACTION_HEAT TOOL_ID=T1");
    h.finish(false, R"({"coded": "0003-0530-0000-0009", "msg":"Heater extruder1 not heating"})");
    REQUIRE(h.runner.phase() == Runner::Phase::Failed);
    REQUIRE(h.runner.error() == "Heater extruder1 not heating");
    REQUIRE(h.sent.back().gcode == kExitGcode);
    REQUIRE(h.exits() == 1);

    SECTION("the EXIT's own completion leaves the failure standing") {
        h.finish();
        REQUIRE(h.runner.phase() == Runner::Phase::Failed);
        REQUIRE(h.runner.error() == "Heater extruder1 not heating");
    }
    SECTION("cancelling a failed run sends nothing more") {
        h.runner.cancel();
        REQUIRE(h.exits() == 1);
    }
}

TEST_CASE("a PEI sheet still on the bed asks again instead of failing",
          "[snapmaker][nozzle_offset]") {
    Harness h;
    h.runner.start();
    h.advance_to("EXTRUDER_OFFSET_ACTION_DETECT_PLATE PRESENCE=0");
    h.finish(false, R"({"coded": "0003-0530-0000-0011", "msg":"The plate has not been removed"})");
    REQUIRE(h.runner.phase() == Runner::Phase::AwaitingUser);
    REQUIRE(h.runner.prompt() == Prompt::RemovePlate);
    REQUIRE_FALSE(h.runner.error().empty());
    REQUIRE(h.exits() == 0);

    h.runner.confirm();
    REQUIRE(h.sent.back().gcode == "EXTRUDER_OFFSET_ACTION_DETECT_PLATE PRESENCE=0");
    h.finish();
    REQUIRE(h.runner.error().empty());
    REQUIRE(h.sent.back().gcode == "EXTRUDER_OFFSET_ACTION_PROBE_CALIBRATE TOOL_ID=T0");

    SECTION("any other plate-check failure ends the run") {
        Harness other;
        other.runner.start();
        other.advance_to("EXTRUDER_OFFSET_ACTION_DETECT_PLATE PRESENCE=0");
        other.finish(false, "Probe triggered prior to movement");
        REQUIRE(other.runner.phase() == Runner::Phase::Failed);
        REQUIRE(other.exits() == 1);
    }
}

TEST_CASE("cancel exits once and drops late completions", "[snapmaker][nozzle_offset]") {
    SECTION("before start nothing is sent") {
        Harness h;
        h.runner.cancel();
        REQUIRE(h.sent.empty());
        REQUIRE(h.runner.phase() == Runner::Phase::Idle);
    }
    SECTION("mid-step: EXIT goes out and the step's late answer is ignored") {
        Harness h;
        h.runner.start();
        h.advance_to("EXTRUDER_OFFSET_ACTION_AUTO_CLEAN TOOL_ID=T0 SAFE_MOVE_Y_POS=250");
        auto in_flight = h.sent.back().done;
        h.runner.cancel();
        REQUIRE(h.runner.phase() == Runner::Phase::Cancelled);
        REQUIRE(h.sent.back().gcode == kExitGcode);
        REQUIRE(h.aborts == 0);
        const size_t count = h.sent.size();
        in_flight(true, {});
        REQUIRE(h.runner.phase() == Runner::Phase::Cancelled);
        REQUIRE(h.sent.size() == count);
    }
    SECTION("while waiting on the user") {
        Harness h;
        h.runner.start();
        h.advance_to("EXTRUDER_OFFSET_ACTION_MANUAL_CLEAN TOOL_ID=T0");
        h.finish();
        REQUIRE(h.runner.phase() == Runner::Phase::AwaitingUser);
        h.runner.cancel();
        REQUIRE(h.exits() == 1);
        h.runner.confirm();
        REQUIRE(h.exits() == 1);
        REQUIRE(h.sent.back().gcode == kExitGcode);
    }
    SECTION("during a probe the pass is aborted before EXIT") {
        Harness h;
        REQUIRE_FALSE(h.runner.probing());
        h.runner.start();
        h.advance_to("EXTRUDER_OFFSET_ACTION_DETECT_PLATE PRESENCE=0");
        REQUIRE_FALSE(h.runner.probing());
        h.advance_to("EXTRUDER_OFFSET_ACTION_PROBE_CALIBRATE TOOL_ID=T1");
        REQUIRE(h.runner.probing());
        h.runner.cancel();
        REQUIRE_FALSE(h.runner.probing());
        REQUIRE(h.aborts == 1);
        REQUIRE(h.exits() == 1);
        clear_exit_pending();
    }
    SECTION("twice is still one EXIT") {
        Harness h;
        h.runner.start();
        h.runner.cancel();
        h.runner.cancel();
        REQUIRE(h.exits() == 1);
    }
    SECTION("reset forgets an ended run but never a live one") {
        Harness h;
        h.runner.start();
        h.runner.reset();
        REQUIRE(h.runner.phase() == Runner::Phase::Running);
        h.advance_to("EXTRUDER_OFFSET_ACTION_MANUAL_CLEAN TOOL_ID=T0");
        h.finish();
        h.runner.reset();
        REQUIRE(h.runner.phase() == Runner::Phase::AwaitingUser);
        h.runner.cancel();
        h.runner.reset();
        REQUIRE(h.runner.phase() == Runner::Phase::Idle);
        REQUIRE(h.runner.current_step() == nullptr);
    }
    SECTION("a fresh start after a cancel runs from the top") {
        Harness h;
        h.runner.start();
        h.runner.cancel();
        h.runner.start();
        REQUIRE(h.runner.phase() == Runner::Phase::Running);
        REQUIRE(h.runner.step_index() == 0);
        REQUIRE(h.sent.back().gcode == "EXTRUDER_OFFSET_ACTION_PRESTART");
    }
}

TEST_CASE("the run shows the E-stop throughout and keeps the screen up at the prompts",
          "[snapmaker][nozzle_offset][calibration_holds]") {
    using helix::ui::nozzle_offset_stage_needs;
    using Screen = helix::ui::SnapmakerNozzleOffsetOverlay::Screen;
    for (Screen s : {Screen::Working, Screen::CleanNozzle, Screen::RemovePlate}) {
        CHECK(nozzle_offset_stage_needs(s).machine_busy);
    }
    CHECK_FALSE(nozzle_offset_stage_needs(Screen::Working).hands_on);
    CHECK(nozzle_offset_stage_needs(Screen::CleanNozzle).hands_on);
    CHECK(nozzle_offset_stage_needs(Screen::RemovePlate).hands_on);
    for (Screen s : {Screen::Intro, Screen::Done, Screen::Failed}) {
        CHECK_FALSE(nozzle_offset_stage_needs(s).machine_busy);
        CHECK_FALSE(nozzle_offset_stage_needs(s).hands_on);
    }
}

TEST_CASE("an EXIT that never lands leaves the exit pending",
          "[snapmaker][nozzle_offset][reconcile]") {
    clear_exit_pending();
    Harness h;
    h.runner.start();
    h.advance_to("EXTRUDER_OFFSET_ACTION_HEAT TOOL_ID=T1");

    SECTION("a step lost to a disconnect, then its EXIT too") {
        h.finish(false, "Websocket disconnected");
        REQUIRE(h.sent.back().gcode == kExitGcode);
        REQUIRE_FALSE(exit_pending());
        h.finish(false, "Not connected to the printer");
        REQUIRE(exit_pending());
    }
    SECTION("a cancel whose EXIT fails") {
        h.runner.cancel();
        h.finish(false, "Not connected to the printer");
        REQUIRE(exit_pending());
        SECTION("the next run owns the state and forgets it") {
            h.runner.start();
            REQUIRE_FALSE(exit_pending());
        }
    }
    SECTION("an EXIT that lands clears it") {
        mark_exit_pending();
        h.runner.cancel();
        h.finish();
        REQUIRE_FALSE(exit_pending());
    }
    clear_exit_pending();
}

TEST_CASE("a run is live from start until it ends", "[snapmaker][nozzle_offset][reconcile]") {
    REQUIRE_FALSE(run_live());
    {
        Harness h;
        h.runner.start();
        REQUIRE(run_live());
        h.advance_to("EXTRUDER_OFFSET_ACTION_MANUAL_CLEAN TOOL_ID=T0");
        h.finish();
        REQUIRE(h.runner.phase() == Runner::Phase::AwaitingUser);
        REQUIRE(run_live());
        h.runner.cancel();
        REQUIRE_FALSE(run_live());

        h.runner.start();
        h.advance_to("EXTRUDER_OFFSET_ACTION_PROBE_CALIBRATE TOOL_ID=T3");
        h.finish();
        REQUIRE(h.runner.phase() == Runner::Phase::Finishing);
        REQUIRE(run_live());
        h.finish();
        REQUIRE_FALSE(run_live());

        h.runner.start();
        REQUIRE(run_live());
    }
    // A runner destroyed mid-run stops counting.
    REQUIRE_FALSE(run_live());
}

TEST_CASE("a live run holds the heater until it ends", "[snapmaker][nozzle_offset][sigterm]") {
    using helix::CleanupHold;
    auto runner = std::make_unique<Runner>(
        Runner::Hooks{[](const std::string&, uint32_t, Runner::Completion) {}, nullptr, nullptr});
    REQUIRE_FALSE(CleanupHold::any_held_signal_safe());
    runner->start();
    REQUIRE(runner->phase() == Runner::Phase::Running);
    REQUIRE(CleanupHold::any_held_signal_safe());

    SECTION("abandoned") {
        runner->abandon();
        CHECK_FALSE(CleanupHold::any_held_signal_safe());
    }
    SECTION("cancelled: EXIT is on its way") {
        runner->cancel();
        CHECK_FALSE(CleanupHold::any_held_signal_safe());
    }
    SECTION("destroyed") {
        runner.reset();
        CHECK_FALSE(CleanupHold::any_held_signal_safe());
    }
}

// A finished U1 toolhead offset calibration shows up as run on the Calibration screen

namespace {

/// Every gcode succeeds at once; database writes go nowhere.
class AcceptingAPI : public MoonrakerAPI {
  public:
    using MoonrakerAPI::MoonrakerAPI;
    void execute_gcode(const std::string&, SuccessCallback on_success, ErrorCallback, uint32_t,
                       bool, SuccessCallback, bool, bool) override {
        if (on_success) {
            on_success();
        }
    }
    void database_post_item(const std::string&, const std::string&, const nlohmann::json&,
                            helix::SharedCallback<void()>, ErrorCallback) override {}
};

struct NozzleRunFixture : public LVGLTestFixture {
    NozzleRunFixture() {
        state.init_subjects(false);
        set_moonraker_api(&api);
        calibration::CalibrationHistory::instance().clear();
        overlay.init_subjects();
        overlay.runner().reset();
    }
    ~NozzleRunFixture() override {
        overlay.runner().reset();
        calibration::CalibrationHistory::instance().clear();
        set_moonraker_api(saved_api);
    }
    static bool recorded() {
        return calibration::CalibrationHistory::instance().entry("tool_offsets") != nullptr;
    }

    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    PrinterState state;
    AcceptingAPI api{client, state};
    helix::IMoonrakerAPI* saved_api = get_moonraker_api();
    ui::SnapmakerNozzleOffsetOverlay& overlay = ui::get_snapmaker_nozzle_offset_overlay();
};

} // namespace

TEST_CASE_METHOD(NozzleRunFixture, "a finished nozzle offset run is recorded as a tool offsets run",
                 "[snapmaker][nozzle_offset][history]") {
    REQUIRE_FALSE(recorded());
    overlay.runner().start();
    for (int i = 0; i < 100 && overlay.runner().phase() != Phase::Done; ++i) {
        ui::UpdateQueue::instance().drain();
        if (overlay.runner().phase() == Phase::AwaitingUser) {
            overlay.runner().confirm();
        }
    }
    REQUIRE(overlay.runner().phase() == Phase::Done);
    CHECK(recorded());
}

TEST_CASE_METHOD(NozzleRunFixture, "a failed nozzle offset run is not recorded",
                 "[snapmaker][nozzle_offset][history]") {
    overlay.runner().start();
    ui::UpdateQueue::instance().drain();
    overlay.runner().cancel();
    ui::UpdateQueue::instance().drain();
    CHECK_FALSE(recorded());
}

// The U1's per-head nozzle call: option text, the params a pick sends, and
//        how the firmware's reply is read.

namespace {

Nozzle nozzle_of(double mm, const char* type) {
    return Nozzle{mm, std::string(type)};
}

Nozzle diameter_only(double mm) {
    return Nozzle{mm, std::nullopt};
}

Nozzle flow_only(const char* type) {
    return Nozzle{std::nullopt, std::string(type)};
}

} // namespace

TEST_CASE("each nozzle option names exactly one firmware value, both ways",
          "[snapmaker][nozzle][nozzle_properties]") {
    CHECK(diameter_options() == std::vector<std::string>{"0.2 mm", "0.4 mm", "0.6 mm", "0.8 mm"});
    CHECK(flow_options() == std::vector<std::string>{"Standard", "High Flow"});

    for (const auto& [mm, option] :
         {std::pair{0.2, "0.2 mm"}, {0.4, "0.4 mm"}, {0.6, "0.6 mm"}, {0.8, "0.8 mm"}}) {
        CAPTURE(mm);
        CHECK(diameter_option(mm) == option);
        CHECK(diameter_from_option(option) == std::optional<double>(mm));
    }
    CHECK(diameter_option(static_cast<double>(0.2f)) == "0.2 mm");
    CHECK(diameter_option(0.25).empty());
    CHECK(diameter_option(1.0).empty());
    CHECK_FALSE(diameter_from_option("0.25 mm").has_value());
    CHECK_FALSE(diameter_from_option("0.4").has_value());

    for (const auto& [value, option] :
         {std::pair{"standard", "Standard"}, {"high_flow", "High Flow"}}) {
        CAPTURE(value);
        CHECK(flow_option(value) == option);
        CHECK(volume_type_from_option(option) == std::optional<std::string>(value));
    }
    CHECK(flow_option("High Flow").empty());
    CHECK(flow_option("").empty());
    CHECK_FALSE(volume_type_from_option("high_flow").has_value());
}

TEST_CASE("the flow type can be changed where it matters",
          "[snapmaker][nozzle][nozzle_properties]") {
    CHECK(flow_selectable(nozzle_of(0.4, "standard")));
    CHECK(flow_selectable(nozzle_of(0.4, "high_flow")));
    // A head must always be able to leave High Flow.
    CHECK(flow_selectable(nozzle_of(0.6, "high_flow")));
    CHECK_FALSE(flow_selectable(nozzle_of(0.2, "standard")));
    CHECK_FALSE(flow_selectable(nozzle_of(0.6, "standard")));
    CHECK_FALSE(flow_selectable(nozzle_of(0.8, "standard")));
    CHECK_FALSE(flow_selectable(nozzle_of(0.5, "high_flow")));
    CHECK_FALSE(flow_selectable(flow_only("high_flow")));
}

TEST_CASE("a pick builds the params the firmware needs", "[snapmaker][nozzle][nozzle_properties]") {
    struct Row {
        const char* name;
        int head;
        Nozzle report;
        Nozzle pick;
        json params; // null: nothing is sent
    };
    const Nozzle standard = nozzle_of(0.4, "standard");
    const Nozzle high = nozzle_of(0.4, "high_flow");
    const Row rows[] = {
        {"a new size sends the size alone",
         2,
         standard,
         diameter_only(0.6),
         {{"extruder", 2}, {"diameter", 0.6}}},
        {"a flow pick names the head's own size",
         0,
         standard,
         flow_only("high_flow"),
         {{"extruder", 0}, {"diameter", 0.4}, {"volume_type", "high_flow"}}},
        {"no size reported", 1, Nozzle{}, flow_only("standard"), nullptr},
        {"no usable size", 1, diameter_only(0.5), flow_only("high_flow"), nullptr},
        {"leaving 0.4 for 0.2 drops High Flow",
         3,
         high,
         diameter_only(0.2),
         {{"extruder", 3}, {"diameter", 0.2}, {"volume_type", "standard"}}},
        {"leaving 0.4 for 0.8 drops High Flow",
         3,
         high,
         diameter_only(0.8),
         {{"extruder", 3}, {"diameter", 0.8}, {"volume_type", "standard"}}},
        {"stuck on High Flow can leave it",
         1,
         nozzle_of(0.6, "high_flow"),
         flow_only("standard"),
         {{"extruder", 1}, {"diameter", 0.6}, {"volume_type", "standard"}}},
        {"but not enter it", 1, nozzle_of(0.6, "standard"), flow_only("high_flow"), nullptr},
        {"same size", 0, standard, diameter_only(0.4), nullptr},
        {"same flow", 0, standard, flow_only("standard"), nullptr},
        {"same both", 0, standard, standard, nullptr},
        // Writing 0.2 again would needlessly clear the head's filament info.
        {"a float 0.2 reading is the 0.2 option", 0, diameter_only(static_cast<double>(0.2f)),
         diameter_only(0.2), nullptr},
        {"nothing picked", 0, standard, Nozzle{}, nullptr},
        {"unreported size differs from any pick",
         3,
         Nozzle{},
         diameter_only(0.2),
         {{"extruder", 3}, {"diameter", 0.2}}},
        {"an unlisted size is never sent", 0, standard, diameter_only(0.5), nullptr},
    };
    for (const Row& r : rows) {
        INFO(r.name);
        const auto p = change_params(r.head, r.report, r.pick);
        CHECK(p.value_or(json()) == r.params);
    }
}
