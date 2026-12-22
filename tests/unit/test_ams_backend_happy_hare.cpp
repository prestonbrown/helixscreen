// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_happy_hare_split_common.h"
#include "moonraker_client_mock.h"

TEST_CASE("Happy Hare persistence: an edit writes exactly the fields it changed",
          "[ams][happy_hare][persistence][1597]") {
    // kKeep leaves a field at its SlotInfo default. Grey is the "no colour"
    // sentinel and is never written; pure black is a deliberate pick and is.
    constexpr int kKeep = -99;
    struct Row {
        const char* name;
        int gate;
        int prior_spool;
        int color;
        const char* material;
        int spool;
        int mapped_tool;
        const char* exact;    // a command that must be sent verbatim ("" = none)
        const char* contains; // a fragment some command must carry ("" = none)
        const char* absent;   // a fragment no command may carry ("" = none)
        bool sends_nothing;
        int mapping_after; // gate's mapped_tool afterwards (kKeep = not checked)
    };
    const Row rows[] = {
        {"colour, uppercase hex without #", 0, 0, 0xFF0000, nullptr, kKeep, kKeep,
         "MMU_GATE_MAP GATE=0 COLOR=FF0000 TEMP=0", "", "", false, kKeep},
        {"colour on another gate", 1, 0, 0x00FF00, nullptr, kKeep, kKeep,
         "MMU_GATE_MAP GATE=1 COLOR=00FF00 TEMP=0", "", "", false, kKeep},
        {"material alone", 1, 0, kKeep, "PLA", kKeep, kKeep,
         "MMU_GATE_MAP GATE=1 MATERIAL=PLA TEMP=0", "", "", false, kKeep},
        {"Spoolman id", 2, 0, kKeep, nullptr, 42, kKeep, "", "SPOOLID=42", "", false, kKeep},
        {"unlinking a spool sends -1", 0, 123, kKeep, nullptr, 0, kKeep, "", "SPOOLID=-1", "",
         false, kKeep},
        {"every field", 0, 0, 0x0000FF, "PETG", 99, kKeep,
         "MMU_GATE_MAP GATE=0 COLOR=0000FF MATERIAL=PETG SPOOLID=99 TEMP=0", "", "", false, kKeep},
        {"default grey is not a colour", 0, 0, 0x808080, "PLA", kKeep, kKeep, "", "",
         "COLOR=", false, kKeep},
        {"pure black is a colour", 0, 0, 0x000000, "ABS", kKeep, kKeep,
         "MMU_GATE_MAP GATE=0 COLOR=000000 MATERIAL=ABS TEMP=0", "", "", false, kKeep},
        {"empty material is not written", 0, 0, 0xFF0000, "", kKeep, kKeep, "", "",
         "MATERIAL=", false, kKeep},
        {"no spool before or after", 0, 0, 0xFF0000, nullptr, 0, kKeep, "", "", "SPOOLID=", false,
         kKeep},
        {"nothing set sends nothing", 0, 0, 0x808080, "", 0, kKeep, "", "", "", true, kKeep},
        {"gate 3", 3, 0, 0xFF0000, nullptr, kKeep, kKeep, "", "MMU_GATE_MAP GATE=3", "", false,
         kKeep},
        {"gate 7", 7, 0, 0xFF0000, nullptr, kKeep, kKeep, "", "MMU_GATE_MAP GATE=7", "", false,
         kKeep},
        {"a tool remap sends MMU_TTG_MAP", 0, 0, kKeep, nullptr, kKeep, 2,
         "MMU_TTG_MAP TOOL=2 GATE=0", "", "", false, kKeep},
        {"the same tool sends no MMU_TTG_MAP", 0, 0, kKeep, "PLA", kKeep, 0, "", "", "MMU_TTG_MAP ",
         false, kKeep},
        {"a default -1 tool leaves the mapping", 2, 0, kKeep, "PLA", kKeep, kKeep, "", "",
         "MMU_TTG_MAP ", false, 2},
    };

    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(8);
        if (row.prior_spool != 0) {
            helper.get_mutable_slot(row.gate)->spoolman_id = row.prior_spool;
        }

        SlotInfo info;
        if (row.color != kKeep)
            info.color_rgb = static_cast<uint32_t>(row.color);
        if (row.material)
            info.material = row.material;
        if (row.spool != kKeep)
            info.spoolman_id = row.spool;
        if (row.mapped_tool != kKeep)
            info.mapped_tool = row.mapped_tool;
        helix::test::apply_edit(helper, row.gate, info);

        if (row.sends_nothing)
            CHECK(helper.captured_gcodes.empty());
        if (*row.exact)
            CHECK(helper.has_gcode(row.exact));
        if (*row.contains)
            CHECK(helper.has_gcode_containing(row.contains));
        if (*row.absent)
            CHECK_FALSE(helper.has_gcode_containing(row.absent));
        if (row.mapping_after != kKeep)
            CHECK(helper.get_slot_entry(row.gate)->info.mapped_tool == row.mapping_after);
    }
}

TEST_CASE("Happy Hare writes the gate map with a cleared field named empty",
          "[ams][happy_hare][persistence]") {
    struct Filament {
        const char* material;
        uint32_t color;
        const char* brand;
        const char* name;
        int temp_min, temp_max;
    };
    struct Row {
        const char* name;
        bool v4;
        Filament before, after;
        const char* sent;
    };
    constexpr uint32_t kNone = helix::kAmsDefaultSlotColor;
    const Filament none{"", kNone, "", "", 0, 0};
    const Filament red{"PLA", 0xED2C2C, "", "", 0, 0};
    const Filament branded{"", 0xFF0000, "Prusament", "", 0, 0};
    const Row row = GENERATE_COPY(Row{"material cleared",
                                      false,
                                      red,
                                      {"", 0xED2C2C, "", "", 0, 0},
                                      "MMU_GATE_MAP GATE=0 COLOR=ED2C2C MATERIAL= TEMP=0"},
                                  Row{"colour cleared",
                                      false,
                                      red,
                                      {"PLA", kNone, "", "", 0, 0},
                                      "MMU_GATE_MAP GATE=0 COLOR= MATERIAL=PLA TEMP=0"},
                                  Row{"name and temperature",
                                      false,
                                      none,
                                      {"PLA", kNone, "", "PolyTerra", 200, 220},
                                      "MMU_GATE_MAP GATE=0 MATERIAL=PLA NAME=PolyTerra TEMP=210"},
                                  Row{"name cleared",
                                      false,
                                      {"PLA", kNone, "", "PolyTerra", 0, 0},
                                      {"PLA", kNone, "", "", 0, 0},
                                      "MMU_GATE_MAP GATE=0 MATERIAL=PLA NAME= TEMP=0"},
                                  Row{"material alone",
                                      false,
                                      none,
                                      {"PLA", kNone, "", "", 0, 0},
                                      "MMU_GATE_MAP GATE=0 MATERIAL=PLA TEMP=0"},
                                  Row{"v4 writes the vendor", true, none, branded,
                                      "MMU_GATE_MAP GATE=0 COLOR=FF0000 VENDOR=Prusament TEMP=0"},
                                  Row{"v3 has no vendor field", false, none, branded,
                                      "MMU_GATE_MAP GATE=0 COLOR=FF0000 TEMP=0"});
    INFO(row.name);

    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);
    if (row.v4) {
        helper.feed_mmu_status({{"tangle_prevention", {{"enabled", false}}}});
    }
    auto apply = [](SlotInfo& slot, const Filament& f) {
        slot.material = f.material;
        slot.color_rgb = f.color;
        slot.brand = f.brand;
        slot.spool_name = f.name;
        slot.nozzle_temp_min = f.temp_min;
        slot.nozzle_temp_max = f.temp_max;
    };
    apply(*helper.get_mutable_slot(0), row.before);
    SlotInfo edit = *helper.get_mutable_slot(0);
    apply(edit, row.after);

    REQUIRE(helix::test::apply_edit(helper, 0, edit).success());
    CHECK(helper.has_gcode(row.sent));
    CHECK_FALSE(helper.has_gcode_containing("SPOOLID="));
    CHECK_FALSE(helper.has_gcode_containing("QUIET=1"));
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare clear: the wipe names every gate-map field and the gate stays blank",
                 "[ams][happy_hare][clear]") {
    struct Row {
        const char* name;
        const char* config; // nullptr = no configfile yet
        const char* tail;
    };
    const Row row =
        GENERATE(Row{"no configfile", nullptr, " QUIET=1"},
                 Row{"v3 keeps the default in [mmu]",
                     R"({"configfile_settings": {"mmu": {"default_extruder_temp": 215}}})",
                     " TEMP=215 QUIET=1"},
                 // Klipper's parsed value is a float.
                 Row{"v4 keeps it in [mmu_parameters]",
                     R"({"configfile_settings": {"mmu_machine": {"happy_hare_version": "4.2.0"},
                                        "mmu_parameters": {"default_extruder_temp": 215.0}},
                "mmu_machine": {"happy_hare_version": "4.2.0"}})",
                     " TEMP=215 WEIGHT=-1 INITIAL_WEIGHT=-1 QUIET=1"});
    INFO(row.name);
    if (row.config) {
        connect_with_fixture(helper, client, nlohmann::json::parse(row.config, nullptr, false));
    }

    SlotInfo* slot = helper.get_mutable_slot(1);
    REQUIRE(slot != nullptr);
    slot->material = "PETG";
    slot->color_rgb = 0xFF0000;
    slot->brand = "Prusa";
    slot->spool_name = "Galaxy Black";
    slot->spoolman_id = 123;
    slot->nozzle_temp_min = 240;
    helper.clear_captured_gcodes();

    REQUIRE(helix::test::apply_edit(helper, 1, funnel_cleared_copy(*slot)).success());
    CHECK(helper.has_gcode(std::string("MMU_GATE_MAP GATE=1 MATERIAL= COLOR= NAME= VENDOR= "
                                       "SPOOLID=-1") +
                           row.tail));
    CHECK_FALSE(helper.has_gcode_containing("RESET="));
    CHECK_FALSE(helper.has_gcode_containing("AVAILABLE="));

    auto check_blank = [&] {
        const SlotInfo* live = helper.get_mutable_slot(1);
        CHECK(live->material.empty());
        CHECK(live->color_rgb == helix::kAmsDefaultSlotColor);
        CHECK(live->spoolman_id == 0);
    };
    check_blank();
    helper.test_parse_mmu_state({{"gate_material", {"", "", "", ""}},
                                 {"gate_color", {"", "", "", ""}},
                                 {"gate_spool_id", {0, 0, 0, 0}}});
    check_blank();
}

TEST_CASE("Happy Hare in Spoolman pull mode refuses an edit whole, but saves a tool remap",
          "[ams][happy_hare][clear]") {
    enum class Edit { Clear, Fields, Relink, Remap };
    const Edit kind = GENERATE(Edit::Clear, Edit::Fields, Edit::Relink, Edit::Remap);
    CAPTURE(static_cast<int>(kind));

    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);
    helper.test_parse_mmu_state(nlohmann::json{{"spoolman_support", "pull"}});
    REQUIRE(helper.get_system_info().spoolman_mode == SpoolmanMode::PULL);

    SlotInfo* slot = helper.get_mutable_slot(0);
    REQUIRE(slot != nullptr);
    // The remap is made on a blank gate, so nothing but the tool differs.
    if (kind != Edit::Remap) {
        slot->material = "PLA";
        slot->spoolman_id = 123;
    }

    SlotInfo edit = *slot;
    if (kind == Edit::Clear) {
        edit = funnel_cleared_copy(*slot);
    } else if (kind == Edit::Fields) {
        edit.material = "PETG";
        edit.mapped_tool = 1;
    } else if (kind == Edit::Relink) {
        edit.spoolman_id = 456;
    } else {
        edit = SlotInfo{};
        edit.mapped_tool = 1;
    }
    const AmsError err = helix::test::apply_edit(helper, 0, edit);

    CHECK(err.success() == (kind == Edit::Remap));
    CHECK_FALSE(err.partially_applied);
    CHECK_FALSE(helper.has_gcode_containing("MMU_GATE_MAP"));
    CHECK(helper.has_gcode_containing("MMU_TTG_MAP TOOL=1 GATE=0") == (kind == Edit::Remap));
    if (kind != Edit::Remap) {
        const SlotInfo* after = helper.get_mutable_slot(0);
        CHECK(after->material == "PLA");
        CHECK(after->spoolman_id == 123);
    }
}

TEST_CASE("Happy Hare clear mid-print: the active gate's firmware write is skipped",
          "[ams][happy_hare][clear]") {
    PrintLifecycleFixture fx;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(fx.api.get(),
                                                                             &fx.mock_client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(2);
    helper.set_current_slot(0);
    helix::test::set_wire_state(fx.state, helix::PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();

    for (int i : {0, 1}) {
        SlotInfo* slot = helper.get_mutable_slot(i);
        REQUIRE(slot != nullptr);
        slot->material = "PLA";
        slot->spoolman_id = 100 + i;
    }

    // The gate feeding the print: local layer cleared, firmware untouched.
    const AmsError active =
        helix::test::apply_edit(helper, 0, funnel_cleared_copy(*helper.get_mutable_slot(0)));
    REQUIRE_FALSE(active.success());
    REQUIRE(active.partially_applied);
    REQUIRE_FALSE(helper.has_gcode_containing("MMU_GATE_MAP"));
    REQUIRE(helper.get_mutable_slot(0)->material.empty());

    // Any other gate still clears normally.
    REQUIRE(helix::test::apply_edit(helper, 1, funnel_cleared_copy(*helper.get_mutable_slot(1)))
                .success());
    REQUIRE(
        helper.has_gcode("MMU_GATE_MAP GATE=1 MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1 QUIET=1"));
}

TEST_CASE("Happy Hare reset_tool_mappings sends one identity MMU_TTG_MAP per tool",
          "[ams][happy_hare][tool_mapping][reset]") {
    for (int gates : {0, 4, 8}) {
        INFO(gates << " gates");
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        if (gates > 0)
            helper.initialize_test_gates(gates);

        REQUIRE(helper.reset_tool_mappings().success());
        CHECK(helper.captured_gcodes.size() == static_cast<size_t>(gates));
        for (int t = 0; t < gates; ++t) {
            CHECK(helper.has_gcode("MMU_TTG_MAP TOOL=" + std::to_string(t) +
                                   " GATE=" + std::to_string(t)));
        }
    }
}

// Endless spool

TEST_CASE("Happy Hare endless spool edits send MMU_ENDLESS_SPOOL",
          "[ams][happy_hare][endless_spool]") {
    using Op = std::function<AmsError(AmsBackendHappyHareTestHelper&)>;
    struct Row {
        const char* name;
        std::vector<int> groups; // preset endless_spool_group per gate; empty = ungrouped
        Op op;
        const char* gcode;
        bool two_units = false;
    };
    const Row rows[] = {
        // ENABLE=1 so HH does not skip RESET while endless spool is disabled.
        {"reset",
         {},
         [](auto& h) { return h.reset_endless_spool(); },
         "MMU_ENDLESS_SPOOL ENABLE=1 RESET=1 QUIET=1"},
        // Ungrouped gates take standalone ids 0,1,2,3; joining gate 0 to gate 2's
        // group gives 2,1,2,3. No ENABLE= on an edit: it would persist a state
        // change the user did not ask for.
        {"join gate 2's group",
         {},
         [](auto& h) { return h.set_endless_spool_backup(0, 2); },
         "MMU_ENDLESS_SPOOL QUIET=1 GROUPS=2,1,2,3"},
        // Removing a backup moves the gate to a fresh standalone group (max+1).
        {"remove a backup",
         {0, 0, 1, 1},
         [](auto& h) { return h.set_endless_spool_backup(0, -1); },
         "MMU_ENDLESS_SPOOL QUIET=1 GROUPS=2,0,1,1"},
        {"switch on",
         {},
         [](auto& h) { return h.set_endless_spool_enabled(true); },
         "MMU_ENDLESS_SPOOL ENABLE=1 QUIET=1"},
        {"switch off",
         {},
         [](auto& h) { return h.set_endless_spool_enabled(false); },
         "MMU_ENDLESS_SPOOL ENABLE=0 QUIET=1"},
        // GROUPS= carries one id per gate of the whole machine.
        {"join across units",
         {},
         [](auto& h) { return h.set_endless_spool_backup(5, 1); },
         "MMU_ENDLESS_SPOOL QUIET=1 GROUPS=0,1,2,3,4,1,6,7",
         true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        if (row.two_units) {
            helper.initialize_test_gates_multi({4, 4});
        } else {
            helper.initialize_test_gates(4);
        }
        for (size_t i = 0; i < row.groups.size(); ++i)
            helper.get_mutable_slot(static_cast<int>(i))->endless_spool_group = row.groups[i];

        const auto caps = helper.get_endless_spool_capabilities();
        CHECK(caps.available());
        CHECK(caps.editable());
        CHECK(caps.switchable);
        CHECK(caps.editability == helix::printer::EndlessSpoolEditability::Group);

        CHECK(row.op(helper).success());
        CHECK(helper.has_gcode(row.gcode));
    }
}

TEST_CASE("Happy Hare unload under bypass needs filament at the toolhead",
          "[ams][happy_hare][bypass]") {
    const bool loaded = GENERATE(true, false);
    CAPTURE(loaded);

    MoonrakerClientMock client;
    helix::PrinterState state;
    helix::test::GcodeRecordingApi api{client, state};
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(&api);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.set_filament_loaded(loaded);
    helper.set_current_slot(-2); // bypass sentinel

    const auto result = helper.unload_filament(-2);

    helix::ui::UpdateQueue::instance().drain(); // a pre-op G28 hands off on the queue
    CHECK(result.result == (loaded ? AmsResult::SUCCESS : AmsResult::WRONG_STATE));
    CHECK(api.contains("MMU_UNLOAD") == loaded);
}

TEST_CASE_METHOD(HhFourGates, "Happy Hare loads the gate it is asked for, wherever the selector is",
                 "[ams][happy_hare][load][2328]") {
    // MMU_LOAD loads the selected gate and ignores GATE=, so a gate the selector
    // is not on has to go through a tool mapped to it.
    struct Row {
        const char* name;
        int selector_gate;
        int current_tool;
        std::vector<int> ttg_map;
        int target;
        const char* sent; // "" = refused, nothing sent
    };
    const Row rows[] = {
        {"selector on the gate", 0, 0, {0, 1, 2, 3}, 0, "MMU_LOAD"},
        {"selector on another gate", 3, 3, {0, 1, 2, 3}, 0, "T0"},
        {"a remapped tool", 3, 3, {2, 1, 0, 3}, 0, "T2"},
        {"the current tool among several", 3, 1, {0, 0, 2, 3}, 0, "T1"},
        {"from bypass", -2, -2, {0, 1, 2, 3}, 1, "T1"},
        {"no tool maps to it", 3, 3, {0, 0, 2, 3}, 1, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helper.captured_gcodes.clear();
        helper.set_running(true);
        helper.feed_mmu_status({{"gate", row.selector_gate},
                                {"tool", row.current_tool},
                                {"ttg_map", row.ttg_map},
                                {"filament", "Unloaded"}});

        const AmsError err = helper.load_filament(row.target);
        helix::ui::UpdateQueue::instance().drain();
        if (std::string(row.sent).empty()) {
            CHECK_FALSE(err.success());
            CHECK_FALSE(helper.can_load_lane(row.target).success());
            CHECK(helper.captured_gcodes.empty());
        } else {
            CHECK(err.success());
            CHECK(helper.can_load_lane(row.target).success());
            CHECK(helper.captured_gcodes == std::vector<std::string>{row.sent});
        }
    }
}

TEST_CASE("Happy Hare eject_lane and clear_fault address one gate or refuse",
          "[ams][happy_hare][eject][recovery][slot_index]") {
    // MMU_RECOVER is bookkeeping, not a filament move, so clear_fault is a
    // per-gate fault clear. -1 is the documented "no particular gate": bare
    // MMU_RECOVER re-syncs the whole selector. Zero gates means nothing is
    // discovered yet, which must not blame the index the user picked.
    enum class Op { Eject, ClearFault };
    struct Row {
        const char* name;
        Op op;
        int gates;
        bool running;
        int slot;
        AmsResult result;
        const char* gcode; // sent verbatim on success ("" = none)
    };
    const Row rows[] = {
        {"eject gate 0", Op::Eject, 4, true, 0, AmsResult::SUCCESS, "MMU_EJECT GATE=0"},
        {"eject gate 2", Op::Eject, 4, true, 2, AmsResult::SUCCESS, "MMU_EJECT GATE=2"},
        {"eject out of range", Op::Eject, 4, true, 99, AmsResult::INVALID_SLOT, ""},
        {"eject with no gates", Op::Eject, 0, true, 0, AmsResult::NOT_CONNECTED, ""},
        {"eject when stopped", Op::Eject, 4, false, 0, AmsResult::NOT_CONNECTED, ""},
        {"clear gate 2", Op::ClearFault, 4, true, 2, AmsResult::SUCCESS, "MMU_RECOVER GATE=2"},
        {"clear gate 3", Op::ClearFault, 4, true, 3, AmsResult::SUCCESS, "MMU_RECOVER GATE=3"},
        {"clear out of range", Op::ClearFault, 4, true, 99, AmsResult::INVALID_SLOT, ""},
        {"clear no particular gate", Op::ClearFault, 4, true, -1, AmsResult::SUCCESS,
         "MMU_RECOVER"},
        {"clear when stopped", Op::ClearFault, 4, false, 0, AmsResult::NOT_CONNECTED, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(row.gates);
        helper.set_running(row.running);

        const AmsError err =
            row.op == Op::Eject ? helper.eject_lane(row.slot) : helper.clear_fault(row.slot);
        if (row.result == AmsResult::SUCCESS) {
            CHECK(err.success());
            // Exactly the one command: a gated MMU_RECOVER beside the bare one fails.
            CHECK(helper.captured_gcodes == std::vector<std::string>{row.gcode});
        } else {
            CHECK_FALSE(err.success());
            CHECK(err.result == row.result);
            CHECK(helper.captured_gcodes.empty());
        }
    }
}

TEST_CASE_METHOD(HhFourGates, "Happy Hare recover command names only what the user asserted",
                 "[ams][happy_hare][recovery]") {
    struct Row {
        int slot;
        bool bypass;
        std::optional<bool> loaded;
        const char* sent; // nullptr = refused
        bool running, has_bypass;
    };
    const Row row = GENERATE(Row{-1, false, std::nullopt, "MMU_RECOVER", true, true},
                             Row{-1, false, false, "MMU_RECOVER LOADED=0", true, true},
                             Row{-1, false, true, "MMU_RECOVER LOADED=1", true, true},
                             Row{1, false, std::nullopt, "MMU_RECOVER GATE=1", true, true},
                             Row{1, false, false, "MMU_RECOVER GATE=1 LOADED=0", true, true},
                             Row{2, false, true, "MMU_RECOVER GATE=2 LOADED=1", true, true},
                             Row{0, false, std::nullopt, "MMU_RECOVER GATE=0", true, true},
                             Row{-1, true, std::nullopt, "MMU_RECOVER BYPASS=1", true, true},
                             Row{1, true, false, "MMU_RECOVER BYPASS=1 LOADED=0", true, true},
                             Row{1, true, true, "MMU_RECOVER BYPASS=1 LOADED=1", true, true},
                             Row{0, false, true, nullptr, false, true},
                             Row{4, false, std::nullopt, nullptr, true, true},
                             Row{-1, true, std::nullopt, nullptr, true, false});
    CAPTURE(row.slot, row.bypass, row.running, row.has_bypass);
    helper.set_running(row.running);
    helper.set_supports_bypass(row.has_bypass);
    CHECK(helper.supports_recover_with_state());

    const AmsError err = helper.recover_with_state(recover_req(row.slot, row.bypass, row.loaded));
    CHECK(err.success() == (row.sent != nullptr));
    CHECK(helper.captured_gcodes ==
          (row.sent ? std::vector<std::string>{row.sent} : std::vector<std::string>{}));
    if (row.slot == 4) {
        CHECK(err.result == AmsResult::INVALID_SLOT);
    }
}

TEST_CASE("Happy Hare error-popup Recover lets HH detect the filament position",
          "[ams][happy_hare][recovery]") {
    // Our loaded flag reads false for every position HH calls Unknown, so
    // echoing it as LOADED=0 would tell HH "unloaded" about filament stuck
    // mid-bowden. Bare MMU_RECOVER has HH read its own sensors.
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> hh_reg;
    AmsBackendHappyHareTestHelper& hh = *hh_reg;
    hh.initialize_test_gates(4);
    struct Pos {
        int filament_pos;
        const char* filament;
    };
    const Pos pos = GENERATE(Pos{8, "Loaded"}, Pos{0, "Unloaded"}, Pos{3, "Unknown"});
    nlohmann::json mmu;
    mmu["action"] = "Idle";
    mmu["print_state"] = "pause_locked";
    mmu["filament_pos"] = pos.filament_pos;
    mmu["filament"] = pos.filament;
    mmu["reason_for_pause"] = "Clog detected";
    hh.test_parse_mmu_state(mmu);

    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    auto ev = hh.classify_error("!! Clog detected", ctx);
    REQUIRE(ev.has_value());
    std::string recover_gcode;
    for (const auto& a : ev->recovery_actions)
        if (a.log_tag == "hh::recover")
            recover_gcode = a.gcode;
    INFO(pos.filament);
    CHECK(recover_gcode == "MMU_RECOVER");
}

// preload_lane() Tests

TEST_CASE_METHOD(HhFourGates, "Happy Hare preload_lane sends MMU_PRELOAD for the gate",
                 "[ams][happy_hare][preload]") {
    helper.set_running(true);

    CHECK(helper.supports_lane_preload());
    REQUIRE(helper.preload_lane(2).success());
    CHECK(helper.captured_gcodes == std::vector<std::string>{"MMU_PRELOAD GATE=2"});

    helper.clear_captured_gcodes();
    CHECK(helper.preload_lane(4).result == AmsResult::INVALID_SLOT);
    CHECK(helper.captured_gcodes.empty());
}

TEST_CASE("Happy Hare preload and mark available wait for a running print",
          "[ams][happy_hare][preload][mark_available]") {
    PrintLifecycleFixture fx;
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg(fx.api.get(),
                                                                             &fx.mock_client);
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(4);
    helper.set_running(true);
    helper.feed_mmu_gate_status({1, 0, 1, 1});

    helix::test::set_wire_state(fx.state, helix::PrintJobState::PRINTING);
    // Happy Hare's MMU_PRELOAD opens with check_if_printing().
    CHECK(helper.preload_lane(1).result == AmsResult::WRONG_STATE);
    CHECK(helper.mark_gate_available(1).result == AmsResult::WRONG_STATE);
    CHECK(helper.captured_gcodes.empty());

    helix::test::set_wire_state(fx.state, helix::PrintJobState::PAUSED);
    REQUIRE(helper.mark_gate_available(1).success());
    CHECK(helper.has_gcode_containing("MMU_GATE_MAP GATE=1 AVAILABLE=1"));
}

// mark_gate_available(): the recovery Happy Hare's failed-pickup error names

TEST_CASE_METHOD(HhFourGates, "Happy Hare marks an empty gate available with MMU_GATE_MAP",
                 "[ams][happy_hare][mark_available]") {
    helper.set_running(true);
    helper.feed_mmu_gate_status({1, 0, -1, 2});

    CHECK_FALSE(helper.gate_marked_empty(0));
    CHECK(helper.gate_marked_empty(1));
    CHECK_FALSE(helper.gate_marked_empty(2)); // unknown is not empty
    CHECK_FALSE(helper.gate_marked_empty(3));
    CHECK_FALSE(helper.gate_marked_empty(4));
    CHECK_FALSE(helper.gate_marked_empty(-1));

    REQUIRE(helper.mark_gate_available(1).success());
    // TEMP=0 keeps the gate's temperature; an omitted TEMP resets it.
    CHECK(helper.captured_gcodes ==
          std::vector<std::string>{"MMU_GATE_MAP GATE=1 AVAILABLE=1 TEMP=0 QUIET=1"});

    helper.clear_captured_gcodes();
    CHECK(helper.mark_gate_available(4).result == AmsResult::INVALID_SLOT);
    CHECK(helper.captured_gcodes.empty());
}

// Gate weights (Happy Hare 4.2): the gate map holds remaining and initial weight

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare 4.2 gate weights reach the slot as the firmware's",
                 "[ams][happy_hare][gate_weights]") {
    connect_with_fixture(helper, client, happy_hare_fixture_at("4.2.0"));
    helper.feed_mmu_status({{"gate_remaining_weight", {750, -1, 0, 120}},
                            {"gate_initial_weight", {1000, -1, 1000, -1}}});

    CHECK(helper.get_slot_info(0).remaining_weight_g == Catch::Approx(750.0F));
    CHECK(helper.get_slot_info(0).total_weight_g == Catch::Approx(1000.0F));
    CHECK(helper.get_slot_info(2).remaining_weight_g == Catch::Approx(0.0F));
    CHECK(helper.get_slot_info(3).remaining_weight_g == Catch::Approx(120.0F));
    // -1 is Happy Hare not knowing: no firmware weight on the lane.
    const auto firmware = [&](int gate) {
        const auto sources = helix::ams::lane_sources(helper.lane_id(gate));
        REQUIRE(sources.firmware.has_value());
        return *sources.firmware;
    };
    CHECK_FALSE(firmware(1).remaining_weight_g);
    CHECK_FALSE(firmware(3).total_weight_g);
    CHECK(firmware(0).remaining_weight_g == Catch::Approx(750.0F));

    // A gate whose weight Happy Hare forgets drops the firmware's figure.
    helper.feed_mmu_status({{"gate_remaining_weight", {-1, -1, 0, 120}}});
    CHECK_FALSE(firmware(0).remaining_weight_g);

    // Clear Spool names the weights: a gate with no spool id keeps them otherwise.
    helper.get_mutable_slot(3)->material = "PLA";
    helix::test::apply_edit(helper, 3, funnel_cleared_copy(helper.get_slot_info(3)));
    CHECK(helper.has_gcode("MMU_GATE_MAP GATE=3 MATERIAL= COLOR= NAME= VENDOR= SPOOLID=-1 "
                           "WEIGHT=-1 INITIAL_WEIGHT=-1 QUIET=1"));
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare Clear Spool empties a gate that held only a registry spool",
                 "[ams][happy_hare][gate_weights][local_spools]") {
    connect_with_fixture(helper, client, happy_hare_fixture_at("4.2.0"));
    helper.get_mutable_slot(3)->material.clear();
    helper.get_mutable_slot(3)->local_spool_id = 7;
    REQUIRE(helper.get_slot_info(3).local_spool_id == 7);
    helper.clear_captured_gcodes();

    helix::test::apply_edit(helper, 3, funnel_cleared_copy(helper.get_slot_info(3)));
    CHECK(helper.has_gcode_containing("MMU_GATE_MAP GATE=3 MATERIAL= COLOR= NAME= VENDOR="));
}

TEST_CASE_METHOD(HhFourGatesWithClient,
                 "Happy Hare writes a gate weight only where the gate map owns it",
                 "[ams][happy_hare][gate_weights]") {
    struct Row {
        const char* name;
        const char* version;
        bool metered; // false = an edit in the UI
        bool linked;
        bool pull;
        const char* sent; // nullptr = no gate map write
    };
    const Row row =
        GENERATE(Row{"4.2 pull mode refuses an edit", "4.2.0", false, false, true, nullptr},
                 Row{"4.1 edit stays out", "4.1.0", false, false, false, nullptr},
                 Row{"4.1 metered stays out", "4.1.0", true, false, false, nullptr},
                 Row{"4.2 metered, unlinked gate", "4.2.0", true, false, false,
                     "MMU_GATE_MAP GATE=1 WEIGHT=280 INITIAL_WEIGHT=1000 TEMP=0 QUIET=1"},
                 Row{"4.2 metered, Spoolman owns the weight", "4.2.0", true, true, false, nullptr},
                 Row{"4.2 metered, pull mode", "4.2.0", true, false, true, nullptr});
    INFO(row.name);
    connect_with_fixture(helper, client, happy_hare_fixture_at(row.version));
    if (row.pull) {
        helper.test_parse_mmu_state(nlohmann::json{{"spoolman_support", "pull"}});
    }
    if (row.linked) {
        helper.get_mutable_slot(1)->spoolman_id = 7;
    }

    if (row.metered) {
        helper.persist_slot_weight(1, 280.4F, 1000.0F);
    } else {
        SlotInfo edit = helper.get_slot_info(1);
        edit.remaining_weight_g = 300.0F;
        const AmsError err = helix::test::apply_edit(helper, 1, edit);
        CHECK(err.result == (row.pull ? AmsResult::COMMAND_FAILED : AmsResult::SUCCESS));
    }

    if (row.sent) {
        CHECK(helper.captured_gcodes == std::vector<std::string>{row.sent});
    } else {
        CHECK_FALSE(helper.has_gcode_containing("MMU_GATE_MAP"));
    }
}

// form_tip_macro: empty means no tip forming from Happy Hare 4.2

TEST_CASE_METHOD(HhHelperWithClient, "Happy Hare empty form_tip_macro shows no tip step from 4.2",
                 "[ams][happy_hare][tip_method]") {
    helper.initialize_test_gates(4);
    const auto tip_method_for = [&](const std::string& version, const std::string& macro) {
        nlohmann::json fx = happy_hare_fixture_at(version);
        fx["configfile_settings"]["mmu_parameters"]["form_tip_macro"] = macro;
        connect_with_fixture(helper, client, fx);
        return helper.get_system_info().tip_method;
    };
    CHECK(tip_method_for("4.2.0", "") == TipMethod::NONE);
    CHECK(tip_method_for("4.2.0", "_MMU_FORM_TIP") == TipMethod::TIP_FORM);
    CHECK(tip_method_for("4.2.0", "_MMU_CUT_TIP") == TipMethod::CUT);
    // Before 4.2 an empty macro made Happy Hare fail the unload looking for it.
    CHECK(tip_method_for("4.1.0", "") == TipMethod::TIP_FORM);
}

// printer.mmu.drying: the cycle Happy Hare is running, whoever started it

TEST_CASE_METHOD(HhFourGates, "Happy Hare drying cycle reports its time left from end_time",
                 "[ams][happy_hare][dryer][drying_cycle]") {
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    helper.test_parse_mmu_state({{"drying_state", {{"active", false}}}});
    const auto feed = [&](const nlohmann::json& mmu, double eventtime) {
        helper.feed_mmu_status_at(mmu, eventtime);
    };

    SECTION("a cycle started elsewhere") {
        // Started at reactor 1000 s for 240 min; this frame is a minute in.
        feed({{"drying",
               {{{"temp", 55},
                 {"time", 240},
                 {"humidity_target", nullptr},
                 {"start_time", 1000.0},
                 {"end_time", 1000.0 + 240 * 60}}}}},
             1060.0);
        CHECK(helper.get_dryer_info(0).remaining_min == 239);
        CHECK(helper.get_dryer_info(0).duration_min == 240);
        // Ten minutes later on the wall clock, with no frame in between.
        wall += 600;
        CHECK(helper.get_dryer_info(0).remaining_min == 229);
    }
    SECTION("the subscription's snapshot carries no eventtime; the next frame does") {
        feed({{"drying", {{{"time", 60}, {"start_time", 50.0}, {"end_time", 3650.0}}}}}, 0.0);
        feed({{"action", "Idle"}}, 650.0);
        CHECK(helper.get_dryer_info(0).remaining_min == 50);
    }
    SECTION("no cycle, or a Happy Hare without the field, keeps HelixScreen's own clock") {
        if (GENERATE(true, false)) {
            feed({{"drying", {nullptr}}}, 500.0);
        }
        REQUIRE(helper.start_drying(50.0f, 90, -1, 0).success());
        wall += 30 * 60;
        CHECK(helper.get_dryer_info(0).remaining_min == 60);
    }
}

// Released Happy Hare publishes only drying_state; a cycle's time and settings reach
// a client through MMU_HEATER's console report.

namespace {
const char* const kConsoleDryStart = "// MMU filament drying cycle started:\n"
                                     "// Drying filaments in gates: 0,1,2,3\n"
                                     "// Cycle time: 5 hours (remaining: 4 hours 59 minutes)\n"
                                     "// Target humidity: 15.0% (current: 17.0%)\n"
                                     "// Drying temp: 35.0\xC2\xB0"
                                     "C (current: 28.5\xC2\xB0"
                                     "C)";
const nlohmann::json kAllGatesDrying = {{"drying_state", {"active", "active", "active", "active"}}};
const nlohmann::json kNoGateDrying = {{"drying_state", {"", "", "", ""}}};

/// The read-only MMU_HEATER sends: no STOP, TEMP or DRY, whatever unit or gates they name.
std::vector<std::string> heater_query_sends(const std::vector<std::string>& gcodes) {
    std::vector<std::string> out;
    for (const auto& g : gcodes) {
        if (g.rfind("MMU_HEATER", 0) == 0 && g.find("STOP=") == std::string::npos &&
            g.find("TEMP=") == std::string::npos && g.find("DRY=") == std::string::npos) {
            out.push_back(g);
        }
    }
    return out;
}

int heater_queries(const std::vector<std::string>& gcodes) {
    return static_cast<int>(heater_query_sends(gcodes).size());
}
} // namespace

TEST_CASE_METHOD(HhFourGates, "Happy Hare cycle started at the console shows its own time",
                 "[ams][happy_hare][dryer][drying_report]") {
    HappyHareTestAccess::dryer_info(helper).supported = true;
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    // The report and the frame that shows the gates drying arrive in either order.
    if (GENERATE(true, false)) {
        helper.test_parse_mmu_state(kAllGatesDrying);
        helper.feed_console(kConsoleDryStart);
    } else {
        helper.feed_console(kConsoleDryStart);
        helper.test_parse_mmu_state(kAllGatesDrying);
    }

    const DryerInfo d = helper.get_dryer_info(0);
    CHECK(d.remaining_min == 299);
    CHECK(d.duration_min == 300);
    CHECK(d.cycle_humidity_target == 15.0f);
    wall += 600;
    CHECK(helper.get_dryer_info(0).remaining_min == 289);
    // Happy Hare described it, so nothing asks it to.
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 0);

    // Once the gates stop drying the cycle is over and nothing of it is shown again.
    helper.test_parse_mmu_state(kNoGateDrying);
    helper.test_parse_mmu_state(kAllGatesDrying);
    const DryerInfo next = helper.get_dryer_info(0);
    CHECK(next.remaining_min == 0);
    CHECK(next.duration_min == 0);
    CHECK_FALSE(next.cycle_humidity_target);
}

TEST_CASE_METHOD(HhFourGates, "Happy Hare cycle nothing described shows no time and is asked once",
                 "[ams][happy_hare][dryer][drying_report]") {
    HappyHareTestAccess::dryer_info(helper).supported = true;
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    // HelixScreen's own earlier cycle, finished at the printer an hour later.
    REQUIRE(helper.start_drying(50.0f, 90, -1, 0).success());
    helper.test_parse_mmu_state(kAllGatesDrying);
    wall += 3600;
    helper.test_parse_mmu_state(kNoGateDrying);
    helper.clear_captured_gcodes();

    // A cycle started by a macro while HelixScreen was away: drying_state alone.
    helper.test_parse_mmu_state(kAllGatesDrying);
    const DryerInfo d = helper.get_dryer_info(0);
    CHECK(d.active);
    CHECK(d.remaining_min == 0);
    CHECK(d.duration_min == 0);
    CHECK_FALSE(d.cycle_humidity_target);

    // A start's own report follows within moments, so the query waits for it.
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 0);
    wall += 5;
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 1);
    wall += 60;
    helper.test_parse_mmu_state({{"action", "Idle"}});
    helix::ui::UpdateQueue::instance().drain();
    CHECK(heater_queries(helper.captured_gcodes) == 1);

    // Its answer is the status form of the report.
    helper.feed_console("// MMU is in filament drying cycle:\n"
                        "// Drying filaments in gates: 0,1,2,3\n"
                        "// Cycle time: 2 hours (remaining: 1 hour 30 minutes)\n"
                        "// Target humidity: 25.0% (current: 30.0%)");
    CHECK(helper.get_dryer_info(0).remaining_min == 90);
    CHECK(helper.get_dryer_info(0).duration_min == 120);
    CHECK(helper.get_dryer_info(0).cycle_humidity_target == 25.0f);
}

TEST_CASE_METHOD(HhFourGates, "Happy Hare asks for a drying report only when nothing described it",
                 "[ams][happy_hare][dryer][drying_report]") {
    enum class Is { AllDrying, Published };
    struct Row {
        const char* name;
        Is frame;
        bool own_start; // HelixScreen started 50 C for 90 minutes first
        bool printing;
        bool send_fails;
        std::vector<std::string> console;
        int remaining;  // -1 = not judged
        float humidity; // 0 = none
        int queries;    // -1 = not judged
    };
    // Per-gate heaters with one gate waiting: Happy Hare names no length and no end.
    const std::string per_gate =
        "// MMU filament drying cycle started:\n"
        "// Drying filaments in gates: 0,1\n"
        "// Per-gate dryer mode (max concurrent heaters: 1). Humidity target 20.0%\n"
        "// Gate 0: Drying PLA 41.0\xC2\xB0"
        "C (target 50.0\xC2\xB0"
        "C), 1 hour 29 minutes remaining\n"
        "// Gate 1: (queued waiting for heater slot, target 50.0\xC2\xB0"
        "C)";
    const Row row = GENERATE_COPY(
        // Happy Hare 3 and 4 log the end as the cycle stops, before drying_state moves on.
        Row{"the end line ends it at once",
            Is::AllDrying,
            false,
            false,
            false,
            {kConsoleDryStart, "// Drying cycle terminated because humidity goal 15.0% reached"},
            0,
            0,
            0},
        Row{"not asked mid-print", Is::AllDrying, false, true, false, {}, 0, 0, 0},
        Row{"a Happy Hare that publishes drying", Is::Published, false, false, false, {}, 0, 0, 0},
        Row{"a report missing a value keeps our own",
            Is::AllDrying,
            true,
            false,
            false,
            {per_gate},
            90,
            20.0f,
            -1},
        Row{"the opening line alone describes nothing",
            Is::AllDrying,
            false,
            false,
            false,
            {"// MMU is in filament drying cycle:\n// Drying filaments in gates: 0,1,2,3"},
            -1,
            0,
            1},
        Row{"a query that fails is tried once more",
            Is::AllDrying,
            false,
            false,
            true,
            {},
            -1,
            0,
            2});
    INFO(row.name);

    HappyHareTestAccess::dryer_info(helper).supported = true;
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    // Shared, not a local: the fixture's teardown drain may still ask whether a job runs.
    auto printing = std::make_shared<bool>(row.printing);
    HappyHareTestAccess::job_running_fn(helper) = [printing] { return *printing; };
    if (row.send_fails) {
        helper.fail_gcode = "MMU_HEATER";
    }
    if (row.own_start) {
        REQUIRE(helper.start_drying(50.0f, 90, -1, 0).success());
    }
    if (row.frame == Is::Published) {
        helper.test_parse_mmu_state(
            {{"drying_state", {"active", "active", "active", "active"}}, {"drying", {nullptr}}});
    } else {
        helper.test_parse_mmu_state(kAllGatesDrying);
    }
    for (const auto& line : row.console) {
        helper.feed_console(line);
    }

    if (row.remaining >= 0) {
        const DryerInfo d = helper.get_dryer_info(0);
        CHECK(d.remaining_min == row.remaining);
        CHECK(d.duration_min == row.remaining);
        CHECK(d.cycle_humidity_target.value_or(0.0f) == row.humidity);
    }
    auto tick = [&] {
        for (int i = 0; i < 4; ++i) {
            wall += 5;
            helper.test_parse_mmu_state({{"action", "Idle"}});
            helix::ui::UpdateQueue::instance().drain();
        }
    };
    tick();
    if (row.queries >= 0) {
        CHECK(heater_queries(helper.captured_gcodes) == row.queries);
    }
    if (row.printing) {
        // The query waits for the print to end.
        *printing = false;
        tick();
        CHECK(heater_queries(helper.captured_gcodes) == 1);
    }
}

TEST_CASE_METHOD(HhFourGates, "HelixScreen's own restart survives the old cycle's end",
                 "[ams][happy_hare][dryer][drying_report]") {
    HappyHareTestAccess::dryer_info(helper).supported = true;
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    REQUIRE(helper.start_drying(50.0f, 90, -1, 0).success());
    helper.test_parse_mmu_state(kAllGatesDrying);

    // A restart: stop, then start at once. The old cycle's end reaches the screen after.
    REQUIRE(helper.stop_drying(0).success());
    REQUIRE(helper.start_drying(55.0f, 60, -1, 0).success());
    helper.feed_console("// Cancelled drying cycle");
    helper.test_parse_mmu_state(kNoGateDrying);
    helper.test_parse_mmu_state(kAllGatesDrying);
    CHECK(helper.get_dryer_info(0).remaining_min == 60);
    CHECK(helper.get_dryer_info(0).duration_min == 60);

    // A cycle that ends once the restart has settled still ends.
    wall += 60;
    helper.test_parse_mmu_state(kNoGateDrying);
    helper.test_parse_mmu_state(kAllGatesDrying);
    CHECK(helper.get_dryer_info(0).remaining_min == 0);
    CHECK(helper.get_dryer_info(0).duration_min == 0);
}

namespace {
/// Two four-gate units, each with its own heater, both drying a cycle started elsewhere.
struct HhTwoUnitsDrying : HhHelper {
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    HhTwoUnitsDrying() {
        helper.initialize_test_gates_multi({4, 4});
        HappyHareTestAccess::dryer_info(helper).supported = true;
        helper.test_parse_mmu_state(
            {{"drying_state",
              {"active", "active", "active", "active", "active", "active", "active", "active"}}});
    }
    void settle() {
        wall += 5;
        helper.test_parse_mmu_state({{"action", "Idle"}});
        helix::ui::UpdateQueue::instance().drain();
    }
};

std::string unit_report(const char* gates) {
    return std::string("// MMU is in filament drying cycle:\n// Drying filaments in gates: ") +
           gates + "\n// Cycle time: 2 hours (remaining: 1 hour)";
}
} // namespace

TEST_CASE_METHOD(HhTwoUnitsDrying, "Happy Hare asks each unit drying undescribed",
                 "[ams][happy_hare][dryer][drying_report]") {
    settle();
    const auto sends = heater_query_sends(helper.captured_gcodes);
    REQUIRE(sends.size() == 2);
    CHECK(sends[0] != sends[1]);
}

TEST_CASE_METHOD(HhTwoUnitsDrying, "Happy Hare end line on two drying units asks the one left",
                 "[ams][happy_hare][dryer][drying_report]") {
    helper.feed_console(unit_report("0,1,2,3"));
    helper.feed_console(unit_report("4,5,6,7"));
    settle();
    REQUIRE(heater_queries(helper.captured_gcodes) == 0);
    REQUIRE(helper.get_dryer_info(1).remaining_min > 0);

    // The line names no unit; the next frame says unit 0's cycle is the one that ended.
    helper.feed_console("// Drying cycle terminated because humidity goal 25.0% reached");
    CHECK(helper.get_dryer_info(1).remaining_min == 0);
    helper.test_parse_mmu_state({{"drying_state",
                                  {"complete", "complete", "complete", "complete", "active",
                                   "active", "active", "active"}}});
    settle();
    const auto sends = heater_query_sends(helper.captured_gcodes);
    REQUIRE(sends.size() == 1);
    CHECK((sends[0].find("UNIT=1") != std::string::npos ||
           sends[0].find("GATES=4,5,6,7") != std::string::npos));
    helper.feed_console(unit_report("4,5,6,7"));
    CHECK(helper.get_dryer_info(1).remaining_min == 60);
}

TEST_CASE_METHOD(HhFourGatesWithClient, "Happy Hare drying report arrives through the console",
                 "[ams][happy_hare][dryer][drying_report]") {
    connect_with_fixture(helper, client, happy_hare_fixture_at("4.2.0"));
    std::time_t& wall = helper.test_wall_clock(1'000'000);
    helper.test_parse_mmu_state(kAllGatesDrying);

    REQUIRE(client.fire_notification("notify_gcode_response",
                                     nlohmann::json{{"params", {kConsoleDryStart}}}));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(helper.get_dryer_info(0).remaining_min == 299);

    // Stopping leaves no console handler behind.
    helper.set_running(true);
    helper.stop();
    CHECK(client.handler_count("notify_gcode_response", "hh_drying_report") == 0);
}

TEST_CASE_METHOD(HhHelperWithClient,
                 "Happy Hare cycle HelixScreen started reports its humidity target",
                 "[ams][happy_hare][dryer][drying_report]") {
    // HUMIDITY= is Happy Hare 4's.
    connect_with_fixture(helper, client,
                         helix::test::load_happy_hare_fixture("happy_hare_v4_single_unit.json"));
    HappyHareTestAccess::dryer_info(helper).supported = true;
    REQUIRE(helper.get_dryer_info(0).supports_humidity_target);
    REQUIRE(helper.start_drying_to_humidity(50.0f, 90, 20.0f, 0, 0).success());
    helper.test_parse_mmu_state(kAllGatesDrying);
    CHECK(helper.get_dryer_info(0).duration_min == 90);
    CHECK(helper.get_dryer_info(0).cycle_humidity_target == 20.0f);
}

TEST_CASE("Happy Hare per-gate arrays land on their own gates and skip unreadable entries",
          "[ams][happy_hare][v4][edge]") {
    helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
    AmsBackendHappyHareTestHelper& helper = *helper_reg;
    helper.initialize_test_gates(8);
    // Gates 4 to 7 get no entry; gates 1 and 3 get unreadable ones.
    helper.test_parse_mmu_state({{"gate_temperature", {210, "not_a_number", 230, nullptr}},
                                 {"gate_name", {"Red PLA", "", "Black ABS", ""}},
                                 {"gate_spool_id", {5, "bad", 12, nullptr, 3, 20}}});
    // A negative id unlinks.
    helper.test_parse_mmu_state({{"gate_spool_id", {5, "bad", 12, nullptr, -1, 20}}});

    REQUIRE(helper.get_system_info().total_slots == 8);
    const int temps[] = {210, 0, 230, 0, 0, 0, 0, 0};
    const char* names[] = {"Red PLA", "", "Black ABS", "", "", "", "", ""};
    const int spools[] = {5, 0, 12, 0, 0, 20, 0, 0};
    for (int g = 0; g < 8; ++g) {
        INFO("gate " << g);
        const SlotInfo slot = helper.get_slot_info(g);
        CHECK(slot.nozzle_temp_min == temps[g]);
        CHECK(slot.nozzle_temp_max == temps[g]);
        CHECK(slot.color_name == names[g]);
        CHECK(slot.spoolman_id == spools[g]);
    }
}

TEST_CASE_METHOD(HhFourGates,
                 "Happy Hare bowden_progress is clamped to -1..100 and ignores non-integers",
                 "[ams][happy_hare][v4][bowden][edge]") {
    CHECK(helper.get_bowden_progress() == -1); // not available until reported

    // Applied in order: a string leaves the previous value standing.
    const std::pair<nlohmann::json, int> steps[] = {
        {75, 75}, {-1, -1}, {0, 0}, {100, 100}, {50, 50}, {"invalid", 50}, {150, 100}, {-5, -1},
    };
    for (const auto& [value, expected] : steps) {
        INFO("bowden_progress " << value.dump());
        helper.test_parse_mmu_state({{"bowden_progress", value}});
        CHECK(helper.get_bowden_progress() == expected);
    }
}

TEST_CASE("SpoolmanMode reads Happy Hare's spellings and defaults to OFF",
          "[ams][happy_hare][v4][edge]") {
    const std::pair<const char*, SpoolmanMode> rows[] = {
        {"off", SpoolmanMode::OFF},           {"Off", SpoolmanMode::OFF},
        {"readonly", SpoolmanMode::READONLY}, {"Read Only", SpoolmanMode::READONLY},
        {"push", SpoolmanMode::PUSH},         {"Push", SpoolmanMode::PUSH},
        {"pull", SpoolmanMode::PULL},         {"Pull", SpoolmanMode::PULL},
        {"PUSH", SpoolmanMode::OFF},          {"", SpoolmanMode::OFF},
        {"sync", SpoolmanMode::OFF},          {"unknown", SpoolmanMode::OFF},
    };
    for (const auto& [text, mode] : rows) {
        INFO("spoolman_support \"" << text << "\"");
        CHECK(spoolman_mode_from_string(text) == mode);
    }
    CHECK(std::string(spoolman_mode_to_string(SpoolmanMode::OFF)) == "Off");
    CHECK(std::string(spoolman_mode_to_string(SpoolmanMode::PUSH)) == "Push");
    CHECK(std::string(spoolman_mode_to_string(SpoolmanMode::PULL)) == "Pull");
}

TEST_CASE("Happy Hare v4 status fields: values, defaults, wrong types and deltas",
          "[ams][happy_hare][v4][status][edge]") {
    // Each field keeps its default against a frame that omits it or sends the
    // wrong type, and frames merge as deltas.
    using J = nlohmann::json;
    struct Expect {
        std::string espooler;
        std::string sync_state;
        bool sync_drive;
        int clog;
        int flow;
        float purge;
        SpoolmanMode spoolman;
        int pending;
    };
    const Expect defaults{"", "", false, 0, -1, 0.0f, SpoolmanMode::OFF, -1};
    struct Row {
        const char* name;
        std::vector<J> frames;
        Expect expect;
    };
    const Row rows[] = {
        {"wrong types",
         {J{{"espooler_active", 42},
            {"sync_feedback_state", true},
            {"sync_drive", "yes"},
            {"clog_detection_enabled", "2"},
            {"encoder", "not_object"},
            {"toolchange_purge_volume", "big"}}},
         defaults},
        {"encoder without flow_rate", {J{{"encoder", {{"some_other_field", 42}}}}}, defaults},
        {"separate frames merge",
         {J{{"espooler_active", "rewind"}}, J{{"clog_detection_enabled", 1}}},
         {"rewind", "", false, 1, -1, 0.0f, SpoolmanMode::OFF, -1}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        helper.initialize_test_gates(4);
        for (const auto& frame : row.frames) {
            helper.test_parse_mmu_state(frame);
        }
        const auto info = helper.get_system_info();
        CHECK(info.espooler_state == row.expect.espooler);
        CHECK(info.sync_feedback_state == row.expect.sync_state);
        CHECK(info.sync_drive == row.expect.sync_drive);
        CHECK(info.clog_detection == row.expect.clog);
        CHECK(info.encoder_flow_rate == row.expect.flow);
        CHECK(info.toolchange_purge_volume == Catch::Approx(row.expect.purge));
        CHECK(info.spoolman_mode == row.expect.spoolman);
        CHECK(info.pending_spool_id == row.expect.pending);
    }
}

TEST_CASE("Happy Hare splits gates across units from per-unit counts or evenly",
          "[ams][happy_hare][v4][multi-unit][edge]") {
    // Per-unit counts (unit_gate_counts, else a num_gates string) apply only
    // when they sum to the gate count and match num_units; otherwise the
    // gates split evenly. num_units below 1 means one unit.
    using J = nlohmann::json;
    struct Row {
        const char* name;
        J setup; // sent first; null = none
        J frame;
        std::vector<int> counts;
    };
    const std::vector<int> g8(8, 1), g10(10, 1);
    const Row rows[] = {
        {"num_gates string",
         J{{"num_units", 2}},
         J{{"num_gates", "6,4"}, {"gate_status", {1, 1, 0, 1, 1, 1, 1, 0, 1, 1}}},
         {6, 4}},
        {"no per-unit counts", J{{"num_units", 2}}, J{{"gate_status", g8}}, {4, 4}},
        {"counts that do not sum to the gates",
         J{{"num_units", 2}},
         J{{"num_gates", "6,4"}, {"gate_status", g8}},
         {4, 4}},
        {"unit_gate_counts outranks num_gates",
         J{{"num_units", 2}},
         J{{"num_gates", "5,5"}, {"unit_gate_counts", {3, 7}}, {"gate_status", g10}},
         {3, 7}},
        {"an unreadable token",
         J{{"num_units", 2}},
         J{{"num_gates", "6,abc"}, {"gate_status", g8}},
         {4, 4}},
        {"one unit", J(), J{{"num_units", 1}, {"gate_status", {1, 1, 1, 1}}}, {4}},
        {"num_units 0", J(), J{{"num_units", 0}, {"gate_status", {1, 1, 1, 1}}}, {4}},
        {"num_units -1", J(), J{{"num_units", -1}, {"gate_status", {1, 1, 1, 1}}}, {4}},
        {"with an active unit",
         J(),
         J{{"num_units", 2}, {"unit", 1}, {"gate_status", {1, 1, 1, 1, 0, 0, 0, 0}}},
         {4, 4}},
        {"num_gates as a one-entry array", J(), J{{"gate_status", g8}, {"num_gates", {8}}}, {8}},
        {"num_gates as a per-unit array",
         J{{"num_units", 2}},
         J{{"gate_status", g10}, {"num_gates", {6, 4}}},
         {6, 4}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        helix::test::RegisteredBackend<AmsBackendHappyHareTestHelper> helper_reg;
        AmsBackendHappyHareTestHelper& helper = *helper_reg;
        if (!row.setup.is_null())
            helper.test_parse_mmu_state(row.setup);
        helper.test_parse_mmu_state(row.frame);

        const auto info = helper.get_system_info();
        REQUIRE(info.units.size() == row.counts.size());
        int first = 0;
        for (size_t u = 0; u < row.counts.size(); ++u) {
            INFO("unit " << u);
            CHECK(info.units[u].slot_count == row.counts[u]);
            CHECK(info.units[u].first_slot_global_index == first);
            first += row.counts[u];
        }
        CHECK(info.total_slots == first);
        if (row.counts.size() == 1) {
            CHECK(info.units[0].name == "MMU");
            // "MMU" is a fallback, not a name to show in place of the system's.
            CHECK(info.units[0].display_name.empty());
        }
    }
}
