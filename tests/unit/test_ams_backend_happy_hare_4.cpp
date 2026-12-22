// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/gcode_error_router_test_access.h"
#include "ams_backend_happy_hare_split_common.h"
#include "error_classify.h"
#include "fault_surface_correlation.h"
#include "gcode_error_router.h"
#include "rpc_error_correlation.h"

TEST_CASE("Happy Hare classify_error: which lines it claims, what it says, how to recover",
          "[ams][happy_hare][error-center][1323]") {
    // Happy Hare's fault shape is print_state pause_locked plus reason_for_pause;
    // its action string has no error value. A paused fault leads with Resume, a
    // standalone one (a failed MMU_LOAD outside a print) offers no Resume and
    // leads with Recover. A recognised keyword alone never claims a line unless
    // the print is paused.
    using J = nlohmann::json;
    const J paused_gate2 = {{"print_state", "pause_locked"},
                            {"reason_for_pause", "Gate 2 is empty!"}};
    const auto paused_line = [](const std::string& reason) {
        return "!! MMU issue detected. Print will be paused\nReason: " + reason;
    };
    struct Row {
        const char* name;
        J frame; // null = none
        bool paused;
        std::string line;
        bool claimed;
        std::string detail; // exact ("" = not checked)
        std::string title;  // "" = not checked
        std::vector<const char*> offers;
        std::vector<const char*> withholds;
        const char* first; // first recovery's log tag ("" = not checked)
    };
    const Row rows[] = {
        {"a generic Klipper error",
         nullptr,
         false,
         "Error: generic klipper error",
         false,
         "",
         "",
         {},
         {},
         ""},
        {"!! while paused without a fault",
         nullptr,
         true,
         "!! something unrelated",
         false,
         "",
         "",
         {},
         {},
         ""},
        {"a stale reason while not paused",
         J{{"action", "Idle"},
           {"print_state", "pause_locked"},
           {"reason_for_pause", "Clog detected on gate 0"}},
         false,
         "!! Clog detected",
         false,
         "",
         "",
         {},
         {},
         ""},
        {"a standalone MMU issue",
         nullptr,
         false,
         "!! MMU issue: Gate 2 is empty!",
         true,
         "Gate 2 is empty!",
         "Filament System Error",
         {"hh::recover", "hh::unlock"},
         {"hh::resume"},
         "hh::recover"},
        {"a paused empty gate",
         J{{"action", "Idle"},
           {"print_state", "pause_locked"},
           {"reason_for_pause", "Gate 2 is empty!"},
           {"filament_pos", 8},
           {"filament", "Loaded"}},
         true,
         paused_line("Gate 2 is empty!"),
         true,
         "Gate 2 is empty!",
         "",
         {"hh::recover", "hh::unload", "hh::unlock"},
         {},
         "hh::resume"},
        // The same fault with no filament state at all.
        {"a second fault names its own reason",
         paused_gate2,
         true,
         "!! MMU issue detected whilst printer is paused\nReason: Encoder not detecting",
         true,
         "Encoder not detecting",
         "",
         {},
         {},
         ""},
        {"a multi-line reason",
         J{{"print_state", "pause_locked"},
           {"reason_for_pause", "Runout on gate 0\nEndlessSpool is off"}},
         true,
         paused_line("Runout on gate 0\nEndlessSpool is off"),
         true,
         "Runout on gate 0. EndlessSpool is off",
         "Filament runout",
         {},
         {},
         ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
        AmsBackendHappyHareTestHelper& hh = *hh_reg;
        hh.initialize_test_gates(4);
        if (!row.frame.is_null())
            hh.test_parse_mmu_state(row.frame);
        helix::ClassifyContext ctx;
        ctx.is_paused = row.paused;

        const auto ev = hh.classify_error(row.line, ctx);
        REQUIRE(ev.has_value() == row.claimed);
        if (!row.claimed)
            continue;
        if (!row.detail.empty())
            CHECK(ev->detail == row.detail);
        if (!row.title.empty())
            CHECK(ev->title == row.title);
        for (const char* tag : row.offers)
            CHECK(has_recovery(*ev, tag));
        for (const char* tag : row.withholds)
            CHECK_FALSE(has_recovery(*ev, tag));
        if (*row.first) {
            REQUIRE_FALSE(ev->recovery_actions.empty());
            CHECK(ev->recovery_actions.front().log_tag == row.first);
            CHECK(ev->recovery_actions.front().style == "primary");
            for (const auto& a : ev->recovery_actions)
                if (a.log_tag != row.first && a.log_tag == "hh::recover")
                    CHECK(a.style.empty());
        }
    }
}

TEST_CASE(
    "Happy Hare classify_error: its notices are toasts and a bare load header waits for the dialog",
    "[ams][happy_hare][error_classify]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    struct Row {
        const char* line;
        helix::ErrorSeverity severity;
        const char* detail;
    };
    const Row rows[] = {
        {"!! Alert: Automatically heating extruder to gatemap temp (230C)",
         helix::ErrorSeverity::WARNING, "Automatically heating extruder to gatemap temp (230C)"},
        {"!! Warning: Klipper reported out of range gcode position (x:1, y:2)! Adjusted to (x:1, "
         "y:1) "
         "to prevent move failure",
         helix::ErrorSeverity::WARNING,
         "Klipper reported out of range gcode position (x:1, y:2)! Adjusted to (x:1, y:1) to "
         "prevent move failure"},
        {"!! Load sequence failed because:", helix::ErrorSeverity::INFO,
         "Load sequence failed because:"},
    };
    for (const auto& row : rows) {
        for (const bool paused : {false, true}) {
            INFO(row.line << " paused=" << paused);
            helix::ClassifyContext ctx;
            ctx.is_printing = true;
            ctx.is_paused = paused;
            const auto ev = hh.classify_error(row.line, ctx);
            REQUIRE(ev.has_value());
            CHECK(ev->severity == row.severity);
            CHECK_FALSE(ev->sticky);
            CHECK(ev->recovery_actions.empty());
            CHECK(ev->detail == row.detail);
        }
    }
}

TEST_CASE("Happy Hare classify_error: a runout pause is a CRITICAL fault resumed first",
          "[ams][happy_hare][error-center]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);
    hh.test_parse_mmu_state({{"action", "Idle"},
                             {"print_state", "pause_locked"},
                             {"filament_pos", 8},
                             {"reason_for_pause", "Runout detected on gate 0  EndlessSpool mode is "
                                                  "off - manual intervention is required"}});
    helix::ClassifyContext ctx;
    ctx.is_paused = true;

    const auto ev = hh.classify_error("!! Runout detected", ctx);
    REQUIRE(ev.has_value());
    // The runout fault the hook raises is what the trait claims.
    CHECK(hh.traits().raises_runout_fault);
    CHECK(hh.traits().raises_runout_fault_during_job);
    CHECK(ev->source == helix::ErrorSource::HAPPY_HARE);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    REQUIRE_FALSE(ev->recovery_actions.empty());
    CHECK(ev->recovery_actions.front().gcode == "RESUME");
    // The detail is the descriptive reason, not the bare !! line.
    CHECK(ev->detail.find("Runout detected on gate 0") != std::string::npos);
}

TEST_CASE("Happy Hare classify_error: the pause hint follows the reason",
          "[ams][happy_hare][error-center][pause_hint]") {
    struct Row {
        const char* name;
        const char* hint; // nullptr = before v4.2, no field
        bool resumed;     // the pause ends and a new one begins without a hint
        const char* line_reason;
        const char* detail;
        const char* raw_detail; // nullptr = not judged
    };
    const Row row = GENERATE(
        Row{"v4.2 names what to do next", "Load filament into gate 2\nthen RESUME", false,
            "Gate 2 is empty!", "Gate 2 is empty!\nLoad filament into gate 2. then RESUME",
            "Gate 2 is empty!"},
        Row{"an empty hint adds nothing", "", false, "Gate 2 is empty!", "Gate 2 is empty!",
            nullptr},
        Row{"before v4.2 there is no hint", nullptr, false, "Gate 2 is empty!", "Gate 2 is empty!",
            ""},
        Row{"a later fault does not take the first one's hint", "Load filament into gate 2", false,
            "Encoder not detecting", "Encoder not detecting", nullptr},
        Row{"the hint ends with the pause", "Load filament into gate 2", true, "Gate 2 is empty!",
            "Gate 2 is empty!", nullptr});
    INFO(row.name);

    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);
    nlohmann::json mmu = {{"print_state", "pause_locked"},
                          {"reason_for_pause", "Gate 2 is empty!"}};
    const nlohmann::json without_hint = mmu;
    if (row.hint) {
        mmu["pause_hint"] = row.hint;
    }
    hh.test_parse_mmu_state(mmu);
    if (row.resumed) {
        hh.test_parse_mmu_state({{"print_state", "printing"}, {"reason_for_pause", ""}});
        hh.test_parse_mmu_state(without_hint);
    }
    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    const bool first = std::string(row.line_reason) == "Gate 2 is empty!";

    const auto ev =
        hh.classify_error(std::string(first ? "!! MMU issue detected. Print will be paused"
                                            : "!! MMU issue detected whilst printer is paused") +
                              "\nReason: " + row.line_reason,
                          ctx);
    REQUIRE(ev.has_value());
    CHECK(ev->detail == row.detail);
    if (row.raw_detail) {
        CHECK(ev->raw_detail == row.raw_detail);
    }
}

TEST_CASE("Happy Hare's pre-gate runout lights the gate's prep sensor",
          "[ams][happy_hare][fault][sensor][prep]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    nlohmann::json fault;
    fault["action"] = "Idle";
    fault["gate"] = 2;
    fault["filament_pos"] = 3;
    fault["print_state"] = "pause_locked";
    fault["reason_for_pause"] = "Runout detected on T2 (gate 2) by mmu_entry_2\n"
                                "No alternative gates available after checking Gate 3: empty";
    hh.test_parse_mmu_state(fault);

    REQUIRE(hh.get_slot_info(2).error.has_value());
    CHECK(hh.get_slot_info(2).error->sensor == helix::LaneSensor::PREP);
}

TEST_CASE("Happy Hare pause_locked marks the slot and path, and cancel clears them",
          "[ams][happy_hare][error-center][1323]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);

    nlohmann::json fault;
    fault["action"] = "Idle";
    fault["gate"] = 2;
    fault["filament_pos"] = 3;
    fault["print_state"] = "pause_locked";
    fault["reason_for_pause"] = "Gate 2 is empty!";
    hh.test_parse_mmu_state(fault);

    auto slot = hh.get_slot_info(2);
    REQUIRE(slot.error.has_value());
    CHECK(slot.error->message == "Gate 2 is empty!");
    CHECK(hh.infer_error_segment() == path_segment_from_happy_hare_pos(3));

    // MMU_UNLOCK: still paused, HH keeps publishing the same reason (unchanged, so
    // a delta frame omits it).
    nlohmann::json unlocked;
    unlocked["print_state"] = "paused";
    hh.test_parse_mmu_state(unlocked);
    CHECK(hh.get_slot_info(2).error.has_value());

    // Cancel leaves the paused states; the published reason goes empty.
    nlohmann::json cancelled;
    cancelled["print_state"] = "cancelled";
    cancelled["reason_for_pause"] = "";
    hh.test_parse_mmu_state(cancelled);
    CHECK_FALSE(hh.get_slot_info(2).error.has_value());
    CHECK(hh.infer_error_segment() == PathSegment::NONE);
}

// A Happy Hare notice the router shows, and the error toasts among them: the
// notice draws as a warning, while any other `!!` line stays a "Klipper Error".
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Happy Hare's notices toast as warnings, other !! lines as errors",
                 "[ams][happy_hare][gcode_error]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    hh_reg->initialize_test_gates(4);
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::GcodeErrorRouter router(nullptr, nullptr, presenter);
    std::vector<helix::ui::NotificationEvent> seen;
    helix::ui::set_test_notification_event_hook(
        [&seen](const helix::ui::NotificationEvent& e) { seen.push_back(e); });

    const auto show = [&](const std::string& line) {
        seen.clear();
        helix::fault_surface_correlation::clear_for_test();
        helix::rpc_error_correlation::clear_for_test();
        GcodeErrorRouterTestAccess::process_line(router, line);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(400);
        helix::ui::UpdateQueue::instance().drain();
    };

    show("!! Alert: Automatically heating extruder to gatemap temp (230C)");
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].severity == ToastSeverity::WARNING);
    CHECK(seen[0].message.find("Automatically heating extruder") != std::string::npos);

    // A macro's own `!! Warning:` is no Happy Hare notice.
    show("!! Warning: probe offset out of range");
    REQUIRE(seen.size() == 1);
    CHECK(seen[0].severity == ToastSeverity::ERROR);
    CHECK(seen[0].title == "Klipper Error");

    helix::ui::set_test_notification_event_hook(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Happy Hare's own notice dialog closes when the HH recovery popup shows",
                 "[ams][happy_hare][error-center][1323][pause_dialog_buttons]") {
    struct Row {
        const char* title;
        bool hh_buttons; // ABORT, RESUME, UNLOCK
        const char* own_button;
        bool stays;
    };
    const Row row =
        GENERATE(Row{"Happy Hare Error Notice", false, nullptr, false},
                 Row{"Happy Hare Pause Notice", false, nullptr, false},
                 Row{"Happy Hare Pause Notice", true, nullptr, false},
                 // A macro's own button is a way out the popup does not offer.
                 Row{"Happy Hare Pause Notice", true, "Retry load|_BOX_RETRY_LOAD|primary", true},
                 Row{"Filament Change", false, nullptr, true});
    CAPTURE(row.title, row.hh_buttons, row.stays);

    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);
    CHECK(hh.duplicates_firmware_prompt("Happy Hare Error Notice"));
    CHECK(hh.duplicates_firmware_prompt("Happy Hare Pause Notice"));
    CHECK_FALSE(hh.duplicates_firmware_prompt("Happy Hare"));
    CHECK_FALSE(hh.duplicates_firmware_prompt("Filament Change"));
    CHECK(hh.firmware_prompt_button_is_own("RESUME"));
    CHECK(hh.firmware_prompt_button_is_own("mmu_unlock "));
    CHECK(hh.firmware_prompt_button_is_own("CANCEL_PRINT"));
    CHECK_FALSE(hh.firmware_prompt_button_is_own("_BOX_RETRY_LOAD"));

    helix::ActionPromptManager prompts;
    helix::ActionPromptManager::set_instance(&prompts);
    prompts.process_line(std::string("// action:prompt_begin ") + row.title);
    prompts.process_line("// action:prompt_text Reason: Gate 2 is empty!");
    if (row.own_button) {
        prompts.process_line(std::string("// action:prompt_footer_button ") + row.own_button);
    }
    if (row.hh_buttons) {
        prompts.process_line("// action:prompt_footer_button ABORT|CANCEL_PRINT|error");
        prompts.process_line("// action:prompt_footer_button RESUME|RESUME|warning");
        prompts.process_line("// action:prompt_footer_button UNLOCK|MMU_UNLOCK|primary");
    }
    prompts.process_line("// action:prompt_show");
    REQUIRE(helix::ActionPromptManager::is_showing());

    helix::ClassifyContext ctx;
    auto ev = hh.classify_error("!! MMU issue: Gate 2 is empty!", ctx);
    REQUIRE(ev.has_value());
    helix::ui::RecoveryModalPresenter presenter(nullptr);
    presenter.present(*ev);
    process_lvgl(20);

    CHECK(presenter.is_visible());
    CHECK(helix::ActionPromptManager::is_showing() == row.stays);

    presenter.dismiss();
    process_lvgl(20);
    helix::ActionPromptManager::set_instance(nullptr);
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare connect asks configfile once and applies it to every reader",
                 "[ams][happy_hare][config]") {
    HappyHareTestAccess::on_started(helper);

    REQUIRE(client.rpc_count(kObjectsQuery) == 1);

    REQUIRE(client.reply_to_last(
        kObjectsQuery,
        nlohmann::json{{"result",
                        {{"status",
                          {{"configfile",
                            {{"settings",
                              {{"mmu",
                                {{"form_tip_macro", "_MMU_CUT_TIP"},
                                 {"gear_from_buffer_speed", "175"},
                                 {"heater_max_temp", 65.0}}},
                               {"mmu_machine",
                                {{"selector_type", "VirtualSelector"},
                                 {"filament_heater", "heater_generic box1_heater"}}}}}}}}}}}}));
    helix::ui::UpdateQueue::instance().drain();

    CHECK(helper.get_system_info().tip_method == TipMethod::CUT);
    CHECK(helper.get_topology() == PathTopology::HUB);
    CHECK(helper.get_dryer_info().supported);
    CHECK(helper.get_dryer_info().max_temp_c == Catch::Approx(65.0f));
    CHECK(HappyHareTestAccess::config_defaults(helper).gear_from_buffer_speed ==
          Catch::Approx(175.0f));
    CHECK(HappyHareTestAccess::config_defaults(helper).loaded);
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare connect asks for the save variables and reads the default tool map",
                 "[ams][happy_hare][config][tool_map]") {
    HappyHareTestAccess::on_started(helper);
    REQUIRE(client.rpc_count(kObjectsQuery) == 1);

    // The bowden lengths live in save_variables, which the printer only sends
    // when asked for.
    const auto& asked = client.rpc_calls.back().params["objects"];
    REQUIRE(asked.contains("save_variables"));
    CHECK(asked["save_variables"] == nlohmann::json::array({"variables"}));

    REQUIRE(client.reply_to_last(
        kObjectsQuery,
        nlohmann::json{
            {"result",
             {{"status",
               {{"configfile",
                 {{"settings",
                   {{"mmu", {{"tool_to_gate_map", "3,2,1,0"}, {"endless_spool_groups", "4,4,9,9"}}},
                    {"mmu_machine", {{"selector_type", "VirtualSelector"}}}}}}}}}}}}));
    helix::ui::UpdateQueue::instance().drain();

    // Reset to defaults goes back to what Happy Hare's config says.
    const auto defaults = helper.tool_map_defaults();
    REQUIRE(defaults);
    CHECK(defaults->tool_to_slot == std::vector<int>{3, 2, 1, 0});
    CHECK(defaults->endless_spool == std::vector<int>{0, 0, 2, 2});
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare v4 reads its tunables from the split config sections",
                 "[ams][happy_hare][hh_v4]") {
    connect_with_fixture(helper, client,
                         helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json"));

    const auto info = helper.get_system_info();
    CHECK(info.version == "4.0.0");
    CHECK(info.tip_method == TipMethod::CUT);
    CHECK(helper.get_dryer_info().max_temp_c == Catch::Approx(65.0f));
    const auto& d = HappyHareTestAccess::config_defaults(helper);
    CHECK(d.loaded);
    CHECK(d.gear_from_spool_speed == Catch::Approx(80.0f));
    CHECK(d.gear_from_buffer_speed == Catch::Approx(150.0f));
    CHECK(d.gear_unload_speed == Catch::Approx(120.0f));
    CHECK(d.extruder_load_speed == Catch::Approx(12.0f));
    CHECK(d.extruder_unload_speed == Catch::Approx(12.0f));
    CHECK(d.toolhead_extruder_to_nozzle == Catch::Approx(87.0f));
    CHECK(d.toolhead_sensor_to_nozzle == Catch::Approx(1.0f));
    CHECK(d.toolhead_entry_to_extruder == Catch::Approx(6.0f));
    CHECK(d.sync_to_extruder == 1);
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare v4 multi-unit reads unit parameters from the first unit's section",
                 "[ams][happy_hare][hh_v4]") {
    helper.initialize_test_gates(10);

    connect_with_fixture(helper, client,
                         helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json"));

    CHECK(helper.get_system_info().tip_method == TipMethod::TIP_FORM);
    const auto& d = HappyHareTestAccess::config_defaults(helper);
    CHECK(d.gear_from_spool_speed == Catch::Approx(90.0f));
    CHECK(d.selector_move_speed == Catch::Approx(220.0f));
    CHECK(d.extruder_unload_speed == Catch::Approx(20.0f));
    CHECK(d.toolhead_ooze_reduction == Catch::Approx(1.5f));
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare takes bypass support from the units on v4, printer.mmu on v3",
                 "[ams][happy_hare][hh_v4]") {
    struct Row {
        const char* fixture; // nullptr = a v3 configfile
        bool status_first;
        bool offered;
        bool later_has_bypass; // printer.mmu's word afterwards
        bool offered_after;
    };
    const Row row =
        GENERATE(Row{"happy_hare_v4_single_unit.json", true, false, true, false}, // no unit has one
                 Row{"happy_hare_v4_single_unit.json", false, false, true, false},
                 Row{"happy_hare_v4_two_unit.json", true, true, true, true}, // the ERCF has one
                 Row{"happy_hare_v4_two_unit.json", false, true, true, true},
                 Row{nullptr, false, true, false, false});
    CAPTURE(row.fixture, row.status_first);

    const nlohmann::json fx =
        row.fixture
            ? helix::test::load_happy_hare_fixture(row.fixture)
            : nlohmann::json{
                  {"configfile_settings", {{"mmu", {{"form_tip_macro", "_MMU_FORM_TIP"}}}}},
                  {"mmu_machine",
                   {{"unit_0", {{"name", "ERCF"}, {"has_bypass", false}}}, {"num_units", 1}}},
                  {"mmu_status", {{"gate_status", {1, 1}}, {"has_bypass", true}}}};
    if (row.status_first) {
        auto frame = fx["mmu_status"];
        frame["tangle_prevention"] = nullptr;
        helper.test_parse_mmu_state(frame);
        // No bypass is shown before the units are known.
        CHECK_FALSE(helper.get_system_info().supports_bypass);
        connect_with_fixture(helper, client, fx);
    } else {
        connect_with_fixture(helper, client, fx);
        helper.test_parse_mmu_state(fx["mmu_status"]);
    }
    CHECK(helper.get_system_info().supports_bypass == row.offered);
    helper.test_parse_mmu_state({{"has_bypass", row.later_has_bypass}});
    CHECK(helper.get_system_info().supports_bypass == row.offered_after);
}

TEST_CASE_METHOD(HhHelper, "Happy Hare v4 reads per-gate entry sensors from their Klipper objects",
                 "[ams][happy_hare][hh_v4]") {
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");

    // The first frame carries printer.mmu (gate 7 selected, so its sensors dict
    // holds only generic names) beside the four entry sensor objects of unit 1.
    nlohmann::json params = fx["entry_sensors"];
    params["mmu"] = fx["mmu_status"];
    feed_params(helper, params);

    for (int gate = 0; gate < 6; ++gate) {
        INFO("gate " << gate);
        CHECK_FALSE(helper.slot_has_prep_sensor(gate));
    }
    CHECK(helper.slot_has_prep_sensor(6));
    CHECK(helper.get_gate_sensor(6)->pre_gate_triggered);
    CHECK(helper.get_gate_sensor(7)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(8)->pre_gate_triggered);
    CHECK(helper.get_gate_sensor(9)->pre_gate_triggered);
    CHECK(helper.get_slot_filament_segment(9) == PathSegment::PREP);

    // A later sensors dict naming only the selected gate leaves the rest alone.
    helper.test_parse_mmu_state({{"sensors", {{"mmu_entry", false}, {"mmu_pre_gate", false}}}});
    CHECK(helper.get_gate_sensor(6)->pre_gate_triggered);
    CHECK(helper.get_gate_sensor(9)->pre_gate_triggered);

    // Deltas: one field at a time.
    feed_params(helper, {{"filament_switch_sensor mmu_entry_9", {{"filament_detected", false}}}});
    CHECK_FALSE(helper.get_gate_sensor(9)->pre_gate_triggered);
    feed_params(helper, {{"filament_switch_sensor mmu_entry_8", {{"filament_detected", true}}}});
    CHECK(helper.get_gate_sensor(8)->pre_gate_triggered);
}

TEST_CASE_METHOD(HhHelper, "Happy Hare v4 entry sensor that is disabled reads as not triggered",
                 "[ams][happy_hare][hh_v4]") {
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    nlohmann::json params = fx["entry_sensors"];
    params["mmu"] = fx["mmu_status"];
    feed_params(helper, params);
    // Shared, not a local: the backend keeps the callback past the body, into teardown.
    auto state_events = std::make_shared<int>(0);
    helper.set_event_callback([state_events](const std::string& name, const std::string&) {
        *state_events += name == helix::AmsBackend::EVENT_STATE_CHANGED ? 1 : 0;
    });

    REQUIRE(helper.slot_has_prep_sensor(3));
    CHECK_FALSE(helper.get_gate_sensor(3)->pre_gate_triggered); // detected, but disabled
    CHECK(helper.get_gate_sensor(0)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(2)->pre_gate_triggered);
    feed_params(helper, {{"filament_switch_sensor mmu_entry_3", {{"enabled", true}}}});
    CHECK(helper.get_gate_sensor(3)->pre_gate_triggered);
    CHECK(*state_events == 1); // a sensor-only frame still reaches the UI
    CHECK(helper.get_system_info().units[0].has_slot_sensors);
}

TEST_CASE_METHOD(HhHelper,
                 "Happy Hare v4 sensors dict with no gate selected names gates mmu_entry_N",
                 "[ams][happy_hare][hh_v4]") {
    helper.test_parse_mmu_state({{"gate_status", {1, 1, 0, 1}},
                                 {"gate", -1},
                                 {"sensors",
                                  {{"mmu_entry_0", true},
                                   {"mmu_entry_1", false},
                                   {"mmu_entry_2", nullptr},
                                   {"mmu_shared_exit", false}}}});
    REQUIRE(helper.get_gate_sensor(0));
    CHECK(helper.get_gate_sensor(0)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(1)->pre_gate_triggered);
    REQUIRE(helper.get_gate_sensor(2));
    CHECK_FALSE(helper.get_gate_sensor(2)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(3));
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare names the unit only where v4 multi-unit requires it",
                 "[ams][happy_hare][hh_v4]") {
    SECTION("v3 single unit") {
        helper.initialize_test_gates(4);
        helper.set_config_defaults_for_test();
        CHECK(unit_scoped_commands(helper, 0) ==
              std::vector<std::string>{"MMU_HOME", "MMU_MOTORS_ON", "MMU_MOTORS_OFF",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=60", "MMU_HEATER TEMP=55",
                                       "MMU_HEATER STOP=1", "MMU_SERVO POS=up",
                                       "MMU_CALIBRATE_GATES", "MMU_CALIBRATE_BOWDEN",
                                       "MMU_TEST_GRIP", "MMU_TEST_CONFIG GEAR_FROM_SPOOL_SPEED=70",
                                       "MMU_TEST_CONFIG EXTRUDER_LOAD_SPEED=20",
                                       "MMU_TEST_CONFIG TOOLHEAD_OOZE_REDUCTION=1.0",
                                       "MMU_TEST_CONFIG SYNC_TO_EXTRUDER=1"});
        helper.clear_captured_gcodes();
        helper.execute_device_action("gear_from_buffer_speed", std::any(160.0));
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG GEAR_FROM_BUFFER_SPEED=160"});
    }
    SECTION("v4 single unit") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        CHECK(unit_scoped_commands(helper, 0) ==
              std::vector<std::string>{
                  "MMU_HOME", "MMU_MOTORS_ON", "MMU_MOTORS_OFF",
                  "MMU_HEATER DRY=1 TEMP=50 TIMER=60", "MMU_HEATER TEMP=55", "MMU_HEATER STOP=1",
                  // A VirtualSelector, encoder-less, always-gripped
                  // unit: no servo, gate calibration or sync.
                  "MMU_CALIBRATE_BOWDEN", "MMU_TEST_GRIP", "MMU_TEST_CONFIG GEAR_LOAD_SPEED=70",
                  "MMU_TEST_CONFIG EXTRUDER_LOAD_SPEED=20",
                  "MMU_TEST_CONFIG TOOLHEAD_OOZE_REDUCTION=1.0"});
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper.execute_device_action("gear_from_buffer_speed", std::any(160.0)));
        // Persisted overrides go out under the v4 names, without the ones it lacks.
        auto& overrides = HappyHareTestAccess::user_overrides(helper);
        overrides = {};
        overrides.gear_from_spool_speed = 75.0f;
        overrides.extruder_load_speed = 20.0f;
        overrides.sync_to_extruder = 0;
        overrides.gear_from_buffer_speed = 160.0f;
        helper.test_reapply_overrides();
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG GEAR_LOAD_SPEED=75",
                                       "MMU_TEST_CONFIG EXTRUDER_LOAD_SPEED=20"});
    }
    SECTION("v4 two units, unit 1 selected") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        CHECK(unit_scoped_commands(helper, 1) ==
              std::vector<std::string>{"MMU_HOME UNIT=ALL", "MMU_MOTORS_ON UNIT=ALL",
                                       "MMU_MOTORS_OFF UNIT=ALL",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9",
                                       "MMU_HEATER TEMP=55 UNIT=1 GATES=6,7,8,9",
                                       "MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9",
                                       // The selected Box Turtle has no servo, encoder or ungripped
                                       // drive, so those go to the ERCF.
                                       "MMU_SERVO POS=up UNIT=0", "MMU_CALIBRATE_GATE ALL=1 UNIT=0",
                                       "MMU_CALIBRATE_BOWDEN", "MMU_TEST_GRIP UNIT=1",
                                       "MMU_TEST_CONFIG GEAR_LOAD_SPEED=70 UNIT=1",
                                       "MMU_TEST_CONFIG EXTRUDER_LOAD_SPEED=20",
                                       "MMU_TEST_CONFIG TOOLHEAD_OOZE_REDUCTION=1.0 UNIT=1",
                                       "MMU_TEST_CONFIG SYNC_TO_EXTRUDER=1 UNIT=0"});

        auto& overrides = HappyHareTestAccess::user_overrides(helper);
        overrides = {};
        overrides.gear_from_spool_speed = 75.0f;
        overrides.gear_from_buffer_speed = 160.0f;
        overrides.selector_move_speed = 180.0f;
        overrides.extruder_unload_speed = 25.0f;
        helper.clear_captured_gcodes();
        helper.test_reapply_overrides();
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_TEST_CONFIG GEAR_FROM_FILAMENT_BUFFER_SPEED=160 UNIT=0",
                                       "MMU_TEST_CONFIG GEAR_LOAD_SPEED=75 UNIT=1",
                                       "MMU_TEST_CONFIG SELECTOR_MOVE_SPEED=180 UNIT=0",
                                       "MMU_TEST_CONFIG EXTRUDER_UNLOAD_SPEED=25"});

        helper.set_current_slot(-2);
        helper.clear_captured_gcodes();
        CHECK(helper.disable_bypass().success());
        CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_HOME UNIT=ALL"});
    }
}

TEST_CASE_METHOD(HhHelper, "Happy Hare v4 null telemetry clears the selected unit's readings",
                 "[ams][happy_hare][hh_v4]") {
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");

    helper.test_parse_mmu_state(fx["mmu_status"]);
    helper.test_parse_mmu_state(
        {{"sync_feedback_bias_modelled", 0.25},
         {"sync_feedback_bias_raw", 0.5},
         {"sync_feedback_state", "neutral"},
         {"encoder", {{"flow_rate", 95}}},
         {"flowguard", {{"enabled", true}, {"level", 0.4}, {"encoder_mode", 2}}}});
    auto info = helper.get_system_info();
    REQUIRE(info.sync_feedback_bias == Catch::Approx(0.25f));
    REQUIRE(helix::buffer_reading(info, -1).present());
    REQUIRE(info.encoder_info.enabled);
    REQUIRE(info.flowguard_info.enabled);

    // ...then one with neither: its nulls are "no reading", not the last unit's.
    helper.test_parse_mmu_state({{"sync_feedback_bias_modelled", nullptr},
                                 {"sync_feedback_bias_raw", nullptr},
                                 {"encoder", nullptr},
                                 {"flowguard", nullptr},
                                 {"tangle_prevention", nullptr}});
    info = helper.get_system_info();
    CHECK(info.sync_feedback_bias == Catch::Approx(-2.0f));
    CHECK(info.sync_feedback_bias_raw == Catch::Approx(-2.0f));
    CHECK_FALSE(helix::buffer_reading(info, -1).present());
    CHECK_FALSE(info.encoder_info.enabled);
    CHECK_FALSE(info.flowguard_info.enabled);
    // Fields nothing reset keep their value.
    CHECK(info.encoder_info.flow_rate == 95);
    CHECK(info.flowguard_info.level == Catch::Approx(0.4f));
}

TEST_CASE_METHOD(HhHelper, "Happy Hare v4 shows the selected gate's eSpooler operation",
                 "[ams][happy_hare][hh_v4]") {
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");

    // gate 7, list says "assist", deprecated espooler_active says "".
    helper.test_parse_mmu_state(fx["mmu_status"]);
    CHECK(helper.get_system_info().espooler_state == "assist");

    // The gate moves without the list being resent.
    helper.test_parse_mmu_state({{"gate", 9}});
    CHECK(helper.get_system_info().espooler_state == "rewind");
    CHECK(HappyHareTestAccess::espooler_active(helper) == "rewind");

    // The deprecated alias no longer speaks once the list has.
    helper.test_parse_mmu_state({{"espooler_active", "print"}});
    CHECK(helper.get_system_info().espooler_state == "rewind");

    helper.test_parse_mmu_state({{"gate", -1}});
    CHECK(helper.get_system_info().espooler_state.empty());
}

// Multi-unit from mmu_machine

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare takes each unit's split, name, model and topology from mmu_machine",
                 "[ams][happy_hare][hh_multi_unit]") {
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    const bool status_first = GENERATE(true, false);
    CAPTURE(status_first);

    if (status_first) {
        helper.test_parse_mmu_state(fx["mmu_status"]);
        helper.test_parse_mmu_state(
            {{"gate_color", {"FF0000", "", "", "", "", "", "", "", "", "00FF00"}}});
        REQUIRE(helper.get_system_info().units.size() == 1);
        connect_with_fixture(helper, client, fx);
    } else {
        connect_with_fixture(helper, client, fx);
        helper.test_parse_mmu_state(fx["mmu_status"]);
    }

    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    CHECK(info.units[0].name == "ERCF");
    CHECK(info.units[0].model == "ERCF");
    CHECK(info.units[0].first_slot_global_index == 0);
    CHECK(info.units[0].slot_count == 6);
    CHECK(info.units[0].topology == PathTopology::LINEAR);
    CHECK(info.units[0].has_encoder);
    CHECK(info.units[1].name == "Box Turtle");
    CHECK(info.units[1].model == "BoxTurtle");
    CHECK(info.units[1].first_slot_global_index == 6);
    CHECK(info.units[1].slot_count == 4);
    CHECK(info.units[1].topology == PathTopology::HUB);
    CHECK_FALSE(info.units[1].has_encoder);
    CHECK(helper.get_unit_topology(1) == PathTopology::HUB);
    CHECK(info.total_slots == 10);
    if (status_first) {
        // The re-split keeps every gate's state.
        CHECK(helper.get_slot_info(0).color_rgb == 0xFF0000u);
        CHECK(helper.get_slot_info(9).color_rgb == 0x00FF00u);
        CHECK(helper.get_slot_info(3).status == SlotStatus::EMPTY);
    }
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare names a single v4 unit and its model from mmu_machine",
                 "[ams][happy_hare][hh_multi_unit]") {
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
    // With no display_name the status arrives first, and the split is kept.
    const bool unnamed = GENERATE(true, false);
    CAPTURE(unnamed);

    if (unnamed) {
        fx["mmu_machine"]["unit_0"]["display_name"] = "";
        helper.test_parse_mmu_state(fx["mmu_status"]);
        REQUIRE(helper.get_system_info().units.size() == 1);
        REQUIRE(helper.get_system_info().units[0].model.empty());
        connect_with_fixture(helper, client, fx);
    } else {
        connect_with_fixture(helper, client, fx);
        helper.test_parse_mmu_state(fx["mmu_status"]);
    }

    const auto units = helper.get_system_info().units;
    REQUIRE(units.size() == 1);
    CHECK(units[0].name == (unnamed ? "MMU" : "QIDI-0"));
    if (unnamed) {
        CHECK(units[0].model == "QIDI");
    } else {
        CHECK(units[0].display_name == "QIDI-0");
        CHECK(units[0].topology == PathTopology::HUB);
    }
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare reads every unit's enclosure heaters, not only unit 0's",
                 "[ams][happy_hare][hh_multi_unit]") {
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    connect_with_fixture(helper, client, fx);
    helper.test_parse_mmu_state(fx["mmu_status"]);

    CHECK(helper.get_dryer_info().supported);
    const auto& heaters = HappyHareTestAccess::filament_heaters(helper);
    REQUIRE(heaters.size() == 10);
    CHECK(heaters[0].empty());
    CHECK(heaters[6] == "heater_generic bt_heat0");
    CHECK(heaters[9] == "heater_generic bt_heat1");

    const auto zones = helper.get_environment_zones(-1);
    REQUIRE(zones.size() == 2);
    CHECK(zones[0].gates == std::vector<int>{6, 7});
    CHECK(zones[0].unit_index == 1);
    CHECK(zones[1].gates == std::vector<int>{8, 9});
    CHECK(helper.get_environment_zones(0).empty());
}

TEST_CASE_METHOD(HhHelper, "Happy Hare v4 reads clog detection mode from the encoder mode",
                 "[ams][happy_hare][hh_v4][clog]") {
    helper.test_parse_mmu_state({{"gate_status", {1, 1}}, {"clog_detection_enabled", false}});
    CHECK(helper.get_system_info().encoder_info.detection_mode == 0);

    // A unit with a buffer and an encoder: buffer FlowGuard plus the mode.
    helper.test_parse_mmu_state(
        {{"clog_detection_enabled", false},
         {"flowguard", {{"enabled", true}, {"level", 0.1}, {"trigger", ""}, {"encoder_mode", 1}}}});
    auto info = helper.get_system_info();
    CHECK(info.clog_detection == 1);
    CHECK(info.encoder_info.detection_mode == 1);
    CHECK(info.encoder_info.enabled);
    CHECK(info.flowguard_info.enabled);

    // An encoder-only unit publishes flowguard as {active, enabled,
    // encoder_mode}: the mode, but no buffer FlowGuard to meter.
    helper.test_parse_mmu_state(
        {{"flowguard", {{"active", false}, {"enabled", 1}, {"encoder_mode", 2}}},
         {"encoder", {{"detection_mode", 1}, {"flow_rate", 100}}}});
    info = helper.get_system_info();
    CHECK(info.encoder_info.detection_mode == 2); // configured, not the runtime state
    CHECK(info.encoder_info.enabled);
    CHECK_FALSE(info.flowguard_info.enabled);
    // A runtime encoder state on its own is not the configured mode.
    helper.test_parse_mmu_state({{"encoder", {{"detection_mode", 0}}}});
    CHECK(helper.get_system_info().encoder_info.detection_mode == 2);

    // v3's integer wins whenever it is published.
    helper.test_parse_mmu_state(
        {{"clog_detection_enabled", 2}, {"flowguard", {{"encoder_mode", 1}}}});
    CHECK(helper.get_system_info().encoder_info.detection_mode == 2);
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare clog detection is named the way each version takes it",
                 "[ams][happy_hare][hh_v4][clog]") {
    enum class On { V3Defaults, V340, V342, SingleEncoder, TypeB, TwoUnit };
    struct Row {
        On on;
        int mode;
        float length;
        const char* built;  // nullptr = no encoder mode
        const char* picked; // the settings action's value; nullptr = none
        const char* sent;
        std::optional<float> length_setting; // judged on 3.42 and two units
    };
    const char* v3 = "MMU_TEST_CONFIG enable_clog_detection=1 mmu_calibration_clog_length=12.0";
    const char* encoder =
        "MMU_TEST_CONFIG flowguard_encoder_mode=1 flowguard_encoder_max_motion=12.0";
    const Row row = GENERATE_COPY(
        Row{On::V3Defaults, 1, 12.0f, v3, "Manual", "MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=1", {}},
        Row{On::V340, 1, 12.0f, v3, "Auto", "MMU_TEST_CONFIG ENABLE_CLOG_DETECTION=2", {}},
        Row{On::V342, 1, 12.0f, encoder, "Off", "MMU_TEST_CONFIG FLOWGUARD_ENCODER_MODE=0", 18.0f},
        Row{On::SingleEncoder,
            1,
            12.0f,
            encoder,
            "Off",
            "MMU_TEST_CONFIG FLOWGUARD_ENCODER_MODE=0",
            {}},
        Row{On::TypeB, 2, 0.0f, nullptr, nullptr, nullptr, {}},
        Row{On::TwoUnit, 2, 0.0f, "MMU_TEST_CONFIG flowguard_encoder_mode=2 UNIT=0", "Auto",
            "MMU_TEST_CONFIG FLOWGUARD_ENCODER_MODE=2 UNIT=0", 25.0f});
    CAPTURE(static_cast<int>(row.on));

    if (row.on != On::TwoUnit) {
        helper.initialize_test_gates(4);
    }
    if (row.on == On::V3Defaults || row.on == On::SingleEncoder || row.on == On::TypeB) {
        helper.set_config_defaults_for_test();
    }
    if (row.on == On::V340 || row.on == On::V342) {
        connect_with_fixture(helper, client, v3_fixture(row.on == On::V340 ? 3.40 : 3.42));
    } else if (row.on != On::V3Defaults) {
        auto fx = helix::test::load_happy_hare_fixture(row.on == On::TwoUnit
                                                           ? "happy_hare_v4_two_unit.json"
                                                           : "happy_hare_v4_single_unit.json");
        if (row.on == On::SingleEncoder) {
            fx["mmu_machine"]["unit_0"]["selector_type"] = "LinearSelector";
            fx["configfile_settings"]["mmu_unit unit0"]["encoder"] = "unit0_encoder";
        } else if (row.on == On::TwoUnit) {
            fx["mmu_status"]["unit"] = 0;
            fx["mmu_status"]["gate"] = 2;
        }
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
    }
    helper.clear_captured_gcodes();

    CHECK(helper.clog_detection_mode_gcode(row.mode, row.length) ==
          (row.built ? std::optional<std::string>(row.built) : std::nullopt));
    if (row.picked) {
        helper.execute_device_action("clog_detection", std::string(row.picked));
        CHECK(helper.captured_gcodes == std::vector<std::string>{row.sent});
    }
    if (row.on == On::V340) {
        CHECK_FALSE(helper.clog_detection_length_setting());
        CHECK(HappyHareTestAccess::config_defaults(helper).clog_detection == 1);
    }
    if (row.length_setting) {
        CHECK(helper.clog_detection_length_setting() == row.length_setting);
    }
    if (row.on == On::TwoUnit) {
        CHECK(helper.clog_detection_mode_gcode(1, 12.0f) ==
              std::optional<std::string>(std::string(encoder) + " UNIT=0"));
        // Selecting the unit with no encoder still names the one that has it.
        helper.test_parse_mmu_state({{"unit", 1}, {"gate", 7}});
        CHECK(helper.clog_detection_mode_gcode(2, 0.0f) == std::optional<std::string>(row.built));
    }
}

TEST_CASE_METHOD(HhHelperWithClient, "Happy Hare v4 disables the actions no unit's hardware takes",
                 "[ams][happy_hare][hh_v4]") {
    SECTION("one QIDI unit: hub, no encoder, no buffer, always gripped, no toolhead sensor") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        for (const char* id : {"servo_up", "selector_speed", "calibrate_encoder", "calibrate_gates",
                               "clog_detection", "sync_to_extruder", "gear_from_buffer_speed",
                               "toolhead_sensor_to_nozzle"}) {
            INFO(id);
            CHECK_FALSE(action_enabled(helper, id));
        }
        for (const char* id : {"gear_from_spool_speed", "toolhead_entry_to_extruder",
                               "toolhead_ooze_reduction", "calibrate_bowden"}) {
            INFO(id);
            CHECK(action_enabled(helper, id));
        }
        helper.clear_captured_gcodes();
        CHECK_FALSE(helper.execute_device_action("toolhead_sensor_to_nozzle", std::any(30.0)));
        CHECK_FALSE(helper.execute_device_action("servo_up", {}));
        CHECK(helper.captured_gcodes.empty());
    }
    SECTION("ERCF beside a Box Turtle: every action has a unit to go to") {
        const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
        helper.test_parse_mmu_state(fx["mmu_status"]);
        connect_with_fixture(helper, client, fx);
        for (const char* id : {"servo_up", "selector_speed", "calibrate_gates", "sync_to_extruder",
                               "gear_from_buffer_speed", "toolhead_sensor_to_nozzle"}) {
            INFO(id);
            CHECK(action_enabled(helper, id));
        }
    }
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare v4 whole-machine drying sends one MMU_HEATER per heated unit",
                 "[ams][happy_hare][hh_v4]") {
    auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");
    helper.test_parse_mmu_state(fx["mmu_status"]);

    SECTION("only the Box Turtle has heaters") {
        connect_with_fixture(helper, client, fx);
        helper.clear_captured_gcodes();
        CHECK(helper.stop_drying(-1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER STOP=1 UNIT=1 GATES=6,7,8,9"});
    }
    SECTION("both units heated") {
        fx["mmu_machine"]["unit_0"]["filament_heater"] = "heater_generic ercf_heater";
        connect_with_fixture(helper, client, fx);
        helper.clear_captured_gcodes();
        CHECK(helper.start_drying(50.0f, 60, -1, -1).success());
        CHECK(helper.captured_gcodes ==
              std::vector<std::string>{"MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=0 GATES=0,1,2,3,4,5",
                                       "MMU_HEATER DRY=1 TEMP=50 TIMER=60 UNIT=1 GATES=6,7,8,9"});
    }
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare re-split keeps sensors, the tool map and the hub state",
                 "[ams][happy_hare][hh_multi_unit]") {
    const auto fx = helix::test::load_happy_hare_fixture("happy_hare_v4_two_unit.json");

    nlohmann::json params = fx["entry_sensors"];
    params["mmu"] = fx["mmu_status"];
    params["mmu"]["ttg_map"] = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0};
    params["mmu"]["filament_pos"] = 5;
    feed_params(helper, params);
    REQUIRE(helper.get_system_info().units.size() == 1);
    REQUIRE(helper.get_system_info().units[0].hub_sensor_triggered);

    connect_with_fixture(helper, client, fx);
    const auto info = helper.get_system_info();
    REQUIRE(info.units.size() == 2);
    CHECK_FALSE(info.units[0].hub_sensor_triggered);
    CHECK(info.units[1].hub_sensor_triggered); // gate 7 is the Box Turtle's
    CHECK(info.units[1].has_slot_sensors);
    CHECK(helper.get_gate_sensor(7)->pre_gate_triggered);
    CHECK_FALSE(helper.get_gate_sensor(8)->pre_gate_triggered);
    CHECK(helper.get_tool_mapping() == std::vector<int>{9, 8, 7, 6, 5, 4, 3, 2, 1, 0});
    CHECK(helper.get_slot_info(0).mapped_tool == 9);
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare v3 connect keeps the hub state of a split it already has",
                 "[ams][happy_hare][hh_multi_unit]") {
    helper.test_parse_mmu_state({{"gate_status", {1, 1, 1, 1}}, {"gate", 1}, {"filament_pos", 5}});
    REQUIRE(helper.get_system_info().units[0].hub_sensor_triggered);
    connect_with_fixture(helper, client,
                         {{"configfile_settings",
                           {{"mmu", {{"happy_hare_version", 3.42}}},
                            {"mmu_machine", {{"selector_type", "LinearSelector"}}}}},
                          {"mmu_machine",
                           {{"unit_0", {{"name", "ERCF"}, {"num_gates", 4}, {"first_gate", 0}}},
                            {"num_units", 1}}}});
    const auto info = helper.get_system_info();
    CHECK(info.version == "3.42");
    REQUIRE(info.units.size() == 1);
    CHECK(info.units[0].hub_sensor_triggered);
}

TEST_CASE_METHOD(HhFourGates,
                 "Happy Hare's unit exit sensor reads filament from the moment it homes there",
                 "[ams][happy_hare][hub_sensor]") {
    const auto hub = [&](int filament_pos) {
        helper.test_parse_mmu_state({{"gate", 1}, {"filament_pos", filament_pos}});
        return helper.get_system_info().units[0].hub_sensor_triggered;
    };
    CHECK_FALSE(hub(0)); // still at the spool
    CHECK(hub(1));       // homed at the gate's exit
    CHECK(hub(2));
    CHECK(hub(3));
    CHECK(hub(10)); // loaded to the nozzle
}

TEST_CASE_METHOD(HhFourGates,
                 "Happy Hare frames that carry only a path sensor or only the totals reach the UI",
                 "[ams][happy_hare][state_events]") {
    struct Row {
        const char* params;
        int events;
        bool repeat; // the same frame again must add no event
    };
    const Row row = GENERATE(Row{R"({"filament_switch_sensor mmu_shared_exit":
                {"filament_detected": true, "enabled": true}})",
                                 1, false},
                             Row{R"({"save_variables": {"variables":
                {"mmu_statistics_swaps": {"total_swaps": 12}}}})",
                                 1, true},
                             Row{R"({"toolhead": {"position": [1, 2, 3, 4]}})", 0, false});
    CAPTURE(row.params);
    helper.test_parse_mmu_state({{"gate", 0}, {"filament_pos", 3}});
    auto state_events = std::make_shared<int>(0);
    helper.set_event_callback([state_events](const std::string& name, const std::string&) {
        *state_events += name == helix::AmsBackend::EVENT_STATE_CHANGED ? 1 : 0;
    });

    const auto params = nlohmann::json::parse(row.params, nullptr, false);
    feed_params(helper, params);
    CHECK(*state_events == row.events);
    if (row.repeat) {
        feed_params(helper, params); // the same totals again tell the screen nothing
        CHECK(*state_events == row.events);
    }
}
