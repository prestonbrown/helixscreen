// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ams_backend_cfs_split_common.h"
#include "moonraker_client_mock.h"
using helix::test::GcodeRecordingApi;

TEST_CASE("CFS: an absent box's bays refuse every operation", "[ams][cfs][1464]") {
    // Box 2 is missing on both; the Fork list is {1,3}, the stock box T1 + T3.
    const bool fork = GENERATE(true, false);
    CAPTURE(fork);
    json box = fork ? make_fork_box_with_boxes({1, 3}) : make_multi_unit_box(3);
    if (!fork) {
        box["T2"] = json{{"state", "None"}};
        box["T3"]["filament"] = "B";
        const auto parsed = AmsBackendCfs::parse_box_status(box);
        REQUIRE(parsed.get_slot_global(8) != nullptr);
        CHECK(parsed.current_slot == 9);
        CHECK(parsed.total_slots >= 12);
    }

    helix::test::StartedBackend<CfsRemapHelper> backend;
    helix::ams::FilamentSlotOverride kept;
    kept.spool_name = "T2B spool";
    CfsTestAccess::seed_override(backend, 5, kept);
    backend.fire_status(make_cfs_notification(box));
    backend.fire_status(make_cfs_notification(box));

    CHECK(backend.load_filament(5).result == AmsResult::INVALID_SLOT);
    CHECK(backend.change_tool(5).result == AmsResult::INVALID_SLOT);
    CHECK(backend.dispatched.empty());
    CHECK_FALSE(CfsTestAccess::last_rfid_uid(backend, 5).has_value());
    static_cast<helix::AmsBackend&>(backend).clear_slot_override(5);
    if (fork) {
        SlotInfo edit;
        edit.material = "PETG";
        edit.color_rgb = 0x0A2989;
        CHECK(helix::test::apply_edit(backend, 5, edit).result == AmsResult::INVALID_SLOT);
        backend.push(5, "PETG", "eSUN", "", 0x0A2989);
        CHECK(backend.get_system_info().present_slot_count() == 8);
        CHECK(backend.get_slot_info(5).status == SlotStatus::EMPTY);
        CHECK(backend.get_slot_info(5).mapped_tool == -1);
    } else {
        CHECK(backend.set_tool_mapping(0, 5).result == AmsResult::INVALID_SLOT);
    }
    CHECK(backend.captured.empty());
    REQUIRE(CfsTestAccess::get_override(backend, 5).has_value());
    CHECK(CfsTestAccess::get_override(backend, 5)->spool_name == "T2B spool");

    // The box behind the gap still loads.
    REQUIRE(backend.load_filament(9).result == AmsResult::SUCCESS);
    REQUIRE(backend.dispatched.size() == 1);
    CHECK(backend.dispatched[0].find(fork ? "T9" : "TNN=T3B") != std::string::npos);
}

TEST_CASE("CFS stock: a delta frame naming one unit leaves the others as they were",
          "[ams][cfs][1464]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    json full = make_multi_unit_box(3);
    full["T1"]["vender"] = json::array({"Creality", "none", "none", "none"});
    full["T1"]["remain_len"] = json::array({"300", "-1", "-1", "-1"});
    full["T1"]["color_value"] = json::array({"0FF5500", "-1", "-1", "-1"});
    backend.fire_status(make_cfs_notification(full));
    REQUIRE(backend.get_system_info().units.size() == 3);

    // Klipper's status deltas carry only the objects that changed.
    json delta = json::object();
    delta["T3"] = full["T3"];
    delta["T3"]["filament"] = "B";
    backend.fire_status(make_cfs_notification(delta));

    const auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 3);
    for (const auto& unit : info.units) {
        INFO("unit " << unit.unit_index);
        CHECK_FALSE(unit.absent);
    }
    CHECK(info.present_slot_count() == 12);
    CHECK(backend.get_slot_info(0).color_rgb == 0xFF5500u);
    CHECK(info.current_slot == 9);

    json gone = json::object();
    gone["T2"] = json{{"state", "None"}};
    backend.fire_status(make_cfs_notification(gone));
    CHECK(backend.get_system_info().slot_absent(5));
    CHECK(backend.get_slot_info(0).color_rgb == 0xFF5500u);

    // A restart forgets every unit seen before it.
    CfsTestAccess::call_on_started(backend);
    backend.fire_status(make_cfs_notification(make_multi_unit_box(1)));
    CHECK(backend.get_system_info().units.size() == 1);
    CHECK(backend.get_system_info().total_slots == 4);
}

// The all-units slot row keeps an absent box's bays in place but disabled, the
// card's treatment: dimmed, and a tap reaches nothing (#1464).
TEST_CASE_METHOD(LVGLUITestFixture, "CFS: the all-units slot row disables an absent unit's bays",
                 "[ams][cfs][1464]") {
    ui_spool_canvas_register();
    ui_ams_slot_register();
    auto& ams = helix::AmsState::instance();
    ams.clear_backends();
    ams.deinit_subjects();
    ams.init_subjects(true);
    auto owned = std::make_unique<helix::test::WiredBackend<CfsRemapHelper>>();
    auto* backend = owned.get();
    ams.set_backend(std::move(owned));
    REQUIRE(backend->start().success());
    json box = make_multi_unit_box(3);
    box["T2"] = json{{"state", "None"}};
    backend->fire_status(make_cfs_notification(box));

    lv_obj_t* area = lv_obj_create(test_screen());
    lv_obj_set_size(area, 800, 200);
    AmsDetailWidgets w;
    w.slot_grid = lv_obj_create(area);
    helix::ui::WidgetRef slots[16];
    const auto result =
        ams_detail_create_slots(w, slots, 16, /*unit_index=*/-1, [](lv_event_t*) {}, nullptr);
    REQUIRE(result.slot_count == 12);
    auto check_disabled = [&](bool box2_absent) {
        for (int bay = 0; bay < 12; ++bay) {
            INFO("bay " << bay);
            REQUIRE(slots[bay] != nullptr);
            CHECK(lv_obj_has_state(slots[bay], LV_STATE_DISABLED) ==
                  (box2_absent && bay >= 4 && bay < 8));
        }
    };
    check_disabled(true);

    // Same span either way, so no rebuild: a refresh follows the box.
    json back = make_multi_unit_box(3);
    backend->fire_status(make_cfs_notification(back));
    helix::ui::ams_detail_sync_slot_states(slots, result.slot_count);
    check_disabled(false);

    backend->fire_status(make_cfs_notification(box));
    helix::ui::ams_detail_sync_slot_states(slots, result.slot_count);
    check_disabled(true);

    int count = result.slot_count;
    ams_detail_destroy_slots(w, slots, count);
    ams.clear_backends();
    helix::ui::UpdateQueue::instance().drain();
    ams.deinit_subjects();
}

// Tapping a bay of a box that is not on the bus opens no menu (#1464).
TEST_CASE_METHOD(LVGLUITestFixture, "CFS: an absent bay's tap opens no context menu",
                 "[ams][cfs][context_menu][1464]") {
    REQUIRE(lv_xml_register_component_from_file("A:ui_xml/ams_context_menu.xml") == LV_RESULT_OK);
    helix::test::RegisteredWired<CfsRemapHelper> backend;
    json box = make_multi_unit_box(3);
    box["T2"] = json{{"state", "None"}};
    backend->fire_status(make_cfs_notification(box));

    helix::ui::SlotMenuHost host;
    host.parent_screen = test_screen();
    helix::ui::AmsContextMenu menu;
    helix::ui::open_slot_context_menu(menu, host, 5, test_screen());
    CHECK_FALSE(menu.is_visible());
    helix::ui::open_slot_context_menu(menu, host, 8, test_screen());
    CHECK(menu.is_visible());
    menu.hide();
}

// The last box dropping leaves no placeholder: its bays fall outside the span,
// and what was kept for them waits there unchanged until it returns.
TEST_CASE("CFS fork: a trailing box dropping leaves its state untouched",
          "[ams][cfs][fork][lane][1464]") {
    helix::test::RegisteredWired<CfsRemapHelper> backend;
    backend->fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
    helix::ams::FilamentSlotOverride box3a;
    box3a.spool_name = "Box 3 A spool";
    box3a.spoolman_id = 108;
    CfsTestAccess::seed_override(*backend, 8, box3a);
    const auto baseline = CfsTestAccess::last_rfid_uid(*backend, 8);

    backend->fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 2})));
    CHECK(backend->get_system_info().total_slots == 8);
    CHECK(backend->get_system_info().present_slot_count() == 8);
    CHECK(backend->load_filament(8).result == AmsResult::INVALID_SLOT);
    REQUIRE(CfsTestAccess::get_override(*backend, 8).has_value());
    CHECK(CfsTestAccess::get_override(*backend, 8)->spool_name == "Box 3 A spool");
    CHECK(CfsTestAccess::last_rfid_uid(*backend, 8) == baseline);
    const auto lane = helix::ams::lane_sources(backend.lane(8));
    REQUIRE(lane.firmware.has_value());
    CHECK(lane.firmware->product_name == std::optional<std::string>("Box 3 A"));

    backend->fire_status(make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
    REQUIRE(CfsTestAccess::get_override(*backend, 8).has_value());
    CHECK(CfsTestAccess::get_override(*backend, 8)->spool_name == "Box 3 A spool");
}

// The shared state layer publishes per-slot subjects over 0..total_slots, so
// T3 behind a missing T2 is only visible when total_slots spans it (#1464).
TEST_CASE_METHOD(LVGLTestFixture, "CFS stock: AmsState publishes a unit behind a missing one",
                 "[ams][cfs][1464]") {
    auto& ams = helix::AmsState::instance();
    ams.clear_backends();
    ams.deinit_subjects();
    get_printer_state().init_subjects(false);
    ams.init_subjects(true);

    auto owned = std::make_unique<helix::test::WiredBackend<CfsRemapHelper>>();
    auto* backend = owned.get();
    ams.set_backend(std::move(owned));
    REQUIRE(backend->start().success());

    json box = make_multi_unit_box(3);
    box["T2"] = json{{"state", "None"}};
    box["T3"]["vender"] = json::array({"Creality", "Creality", "none", "none"});
    box["T3"]["remain_len"] = json::array({"300", "300", "-1", "-1"});
    box["T3"]["color_value"] = json::array({"0FFFFFF", "0FF5500", "-1", "-1"});
    backend->fire_status(make_cfs_notification(box));
    ams.sync_from_backend();

    CHECK(lv_subject_get_int(ams.get_slot_count_subject()) == 12);
    CHECK(lv_subject_get_int(ams.get_slot_color_subject(9)) == 0xFF5500);
    CHECK(backend->get_system_info().present_slot_count() == 8);

    // The unit card binds this to show the missing box disabled and labelled.
    const auto absent = [](int unit) {
        lv_subject_t* subject =
            lv_xml_get_subject(nullptr, helix::AmsState::unit_absent_subject_name(unit).c_str());
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    };
    CHECK(absent(0) == 0);
    CHECK(absent(1) == 1);
    CHECK(absent(2) == 0);

    ams.clear_backends();
    helix::ui::UpdateQueue::instance().drain();
    ams.deinit_subjects();
}

TEST_CASE("CFS: a failed pre-op G28 does not send the envelope unwind", "[ams][cfs][homing]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::CREALITY_K1};
    helix::PrinterState state;
    GcodeRecordingApi api{client, state};
    api.fail = {"G28"}; // Klipper's homing failure

    UnhomedCfsBackend backend{&api, &client};

    CfsTestAccess::dispatch_action_script(backend, "CR_BOX_LOAD TNN=0");
    // token.defer() can queue from inside a drain, so drain until quiet or the
    // callback is left behind and the isolation-leak gate names this test.
    helix::ui::UpdateQueue::instance().drain_until_empty();

    // The G28 went out and failed, so the payload never shipped.
    REQUIRE(api.contains("G28"));
    REQUIRE_FALSE(api.contains("CR_BOX_LOAD"));

    // Nothing was saved, so nothing may be restored. Sending the restore anyway
    // draws a Klipper rejection that surfaces as a second error toast beside the
    // homing failure the user actually needs to read.
    CHECK_FALSE(api.contains("RESTORE_GCODE_STATE"));
    CHECK_FALSE(api.contains("BOX_RESTORE_FAN"));
}

TEST_CASE("CFS: a failed payload still sends the envelope unwind", "[ams][cfs][homing]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::CREALITY_K1};
    helix::PrinterState state;
    GcodeRecordingApi api{client, state};
    api.fail.insert("CR_BOX_LOAD TNN=0"); // G28 succeeds; the body is what fails

    UnhomedCfsBackend backend{&api, &client};

    CfsTestAccess::dispatch_action_script(backend, "CR_BOX_LOAD TNN=0");
    // token.defer() can queue from inside a drain, so drain until quiet or the
    // callback is left behind and the isolation-leak gate names this test.
    helix::ui::UpdateQueue::instance().drain_until_empty();

    CHECK(api.sent == std::vector<std::string>{"G28", "CR_BOX_LOAD TNN=0", "BOX_RESTORE_FAN",
                                               "RESTORE_GCODE_STATE NAME=helix_cfs_load"});
}

// Own-write echo suppression (prestonbrown/helixscreen#1633) and the insert
// rule (prestonbrown/helixscreen#1710)

TEST_CASE("CFS frames after an insert keep, clear or ask about the assignment (#1710)",
          "[ams][cfs][1710]") {
    // Latched: the bay is occupied again and the arrays still name the pulled
    // spool. Busy: the same while the box is busy, so the probe waits.
    enum class Frame { Latched, Busy, Reread, Answer, Gone };
    struct Step {
        Frame frame;
        size_t toasts;
    };
    struct Row {
        const char* name;
        std::vector<Step> steps;
    };
    using F = Frame;
    const Row row = GENERATE(
        Row{"three silent frames ask once",
            {{F::Latched, 0}, {F::Latched, 0}, {F::Latched, 0}, {F::Latched, 1}, {F::Latched, 1}}},
        Row{"the probe's answer decides", {{F::Latched, 0}, {F::Answer, 0}}},
        Row{"the bay emptying ends the wait",
            {{F::Latched, 0}, {F::Latched, 0}, {F::Gone, 0}, {F::Latched, 0}}},
        Row{"a re-read identical tag",
            {{F::Latched, 0}, {F::Reread, 0}, {F::Reread, 0}, {F::Reread, 0}, {F::Reread, 0}}},
        Row{"a deferred probe holds the verdict",
            {{F::Busy, 0},
             {F::Busy, 0},
             {F::Busy, 0},
             {F::Busy, 0},
             {F::Busy, 0},
             {F::Busy, 0},
             {F::Busy, 0},
             {F::Latched, 0},
             {F::Answer, 0}}});
    INFO(row.name);

    CfsInsertRuleRig rig;
    auto& backend = rig.backend;

    bool answered = false;
    for (size_t i = 0; i < row.steps.size(); ++i) {
        CAPTURE(i);
        const Frame kind = row.steps[i].frame;
        json frame = rig.reinserted;
        if (kind == F::Busy) {
            frame["filament_useup"] = 1;
        } else if (kind == F::Reread) {
            frame["T1"]["vender"][0] = "Creality";
        } else if (kind == F::Gone) {
            frame["T1"]["vender"][0] = "none";
            frame["T1"]["remain_len"][0] = "-1";
        } else if (kind == F::Answer) {
            frame =
                make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"});
            frame["filament_useup"] = 0;
            answered = true;
        }
        backend.fire_status(make_cfs_notification(frame));
        rig.drain();
        CHECK(rig.toasts.size() == row.steps[i].toasts);
        CHECK(CfsTestAccess::get_override(backend, 0).has_value() == !answered);
    }
    for (const auto& toast : rig.toasts) {
        CHECK(toast.first == ToastSeverity::INFO);
    }
}

TEST_CASE("CFS flat insert edge verdicts (#1710)", "[ams][cfs][1710]") {
    struct Row {
        const char* name;
        const char* patch; // over slot 0 as the box first reported it
        bool kept;
        size_t asked;
    };
    const Row row = GENERATE(
        Row{"a different spool",
            R"({"material": "PETG", "color": "#0A2989", "brand": "Jayo", "name": "Blue PETG"})",
            false, 0},
        Row{"a colour-only swap", R"({"color": "#0A2989"})", false, 0},
        Row{"no evidence asks",
            R"({"material": "None", "color": "None", "brand": "None", "name": "None"})", true, 1},
        Row{"the same spool back in bay 2", nullptr, true, 0});
    INFO(row.name);

    helix::test::RegisteredWired<CfsRemapHelper> backend_reg;
    auto& backend = *backend_reg;

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::reset_insert_offers_for_test();
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });

    backend.fire_status(make_cfs_notification(make_flat_fork_box()));

    SlotInfo edit = backend.get_slot_info(0);
    edit.color_rgb = 0x7EC8E3;
    helix::test::edit_slot_as_user(backend, 0, edit);

    auto pull = [](json& box, int bay) {
        box["slots"][bay]["present"] = false;
        for (const char* key : {"material", "brand", "name", "color"}) {
            box["slots"][bay][key] = "None";
        }
    };
    json pulled = make_flat_fork_box();
    pull(pulled, 0);
    pulled["slots"][0]["loaded"] = false;
    pulled["loaded_slot"] = -1;
    pulled["loaded_mask"] = 0;
    pulled["runout"] = nullptr;
    backend.fire_status(make_cfs_notification(pulled));
    REQUIRE(CfsTestAccess::get_override(backend, 0).has_value());
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.empty());

    if (row.patch) {
        json inserted = make_flat_fork_box();
        inserted["slots"][0].update(json::parse(row.patch, nullptr, false));
        backend.fire_status(make_cfs_notification(inserted));
    } else {
        json both = pulled;
        pull(both, 2);
        backend.fire_status(make_cfs_notification(both));
        REQUIRE(backend.get_slot_info(2).material.empty());
        backend.fire_status(make_cfs_notification(pulled));
        REQUIRE(backend.get_slot_info(2).material == "PETG");
        CHECK(backend.get_slot_info(2).color_rgb == 0x0A2989u);
    }
    CHECK(CfsTestAccess::get_override(backend, 0).has_value() == row.kept);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(toasts.size() == row.asked);
    if (row.asked) {
        CHECK(toasts[0].first == ToastSeverity::INFO);
    }

    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE("CFS flat fingerprint upgrade folds stored composites (#1710)", "[ams][cfs][1710]") {
    // The fold itself: only the legacy four-field shape moves, and anything
    // else - the current shape, the stock composite, a value no build of ours
    // wrote - passes through untouched.
    CHECK(AmsBackendCfs::normalize_legacy_flat_fingerprint("PLA|") == "PLA|");
    CHECK(AmsBackendCfs::normalize_legacy_flat_fingerprint("101001|0FF5500") == "101001|0FF5500");

    // The upgrade itself: a fork override persisted by a build whose
    // fingerprint counted brand and the product line, with the box reporting
    // the same spool under a different brand and product line, must not read
    // as a swap at the first poll.
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredWired<AmsBackendCfs> backend_reg(&api);
    auto& backend = *backend_reg;

    helix::ams::FilamentSlotOverride ovr;
    ovr.material = "PLA";
    ovr.color_rgb = 0x111111;
    ovr.color_set = true;
    ovr.fingerprint = "PLA|eSUN|Black PLA|111111";
    mock_printer.client.mock_db_set("lane_data", "lane1", helix::ams::to_lane_data_record(0, ovr));

    CfsTestAccess::call_on_started(backend);
    REQUIRE(CfsTestAccess::get_override(backend, 0).has_value());
    const auto baseline = CfsTestAccess::last_rfid_uid(backend, 0);
    REQUIRE(baseline.has_value());
    CHECK(*baseline == "PLA|111111");

    // Brand and the product line are presentation, not identity: the same
    // material and colour keep the override.
    json same_spool = make_flat_fork_box();
    same_spool["slots"][0]["brand"] = "Polymaker";
    same_spool["slots"][0]["name"] = "PolyLite PLA";
    backend.fire_status(make_cfs_notification(same_spool));
    // The write it made re-reads the records through the update queue.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(CfsTestAccess::get_override(backend, 0).has_value());

    // A colour change is a different spool under the two-field composite.
    json swapped = json(same_spool);
    swapped["slots"][0]["color"] = "#0A2989";
    backend.fire_status(make_cfs_notification(swapped));
    // The write it made re-reads the records through the update queue.
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK_FALSE(CfsTestAccess::get_override(backend, 0).has_value());
    // The last session's poll reads (records and the bypass key) answer
    // through the queue after its backend is gone; settle them here.
}

TEST_CASE("CFS clear_slot_override writes nothing to the box", "[ams][cfs][fork]") {
    // The lane half of Clear Spool: the box's own clear goes out with the
    // cleared edit before it ("Clear Spool writes the box's clear once").
    helix::test::StartedBackend<CfsRemapHelper> backend;
    backend.fire_status(make_cfs_notification(make_single_unit_box(
        {"101001", "101001", "101001", "101001"}, {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"})));
    helix::AmsBackend& base = backend;
    base.clear_slot_override(2);
    CHECK(backend.captured.empty());

    backend.fire_status(make_cfs_notification(make_flat_fork_box()));
    base.clear_slot_override(2);
    CHECK(backend.captured.empty());
}

TEST_CASE("CFS routing is the box's own tool table, not our unconfirmed write",
          "[ams][cfs][remap][routing]") {
    helix::test::RegisteredWired<CfsRemapHelper> reg;
    auto& helper = *reg;
    auto status = make_cfs_status_json();
    auto fire = [&] {
        helper.fire_status(
            {{"method", "notify_status_update"}, {"params", json::array({status, 0})}});
        helix::ui::UpdateQueue::instance().drain();
    };
    status["box"].erase("map");
    fire();
    REQUIRE(helper.firmware_tool_mapping_generation() == 0);
    REQUIRE(helper.get_remap_strategy() == AmsBackend::RemapStrategy::Native);

    REQUIRE(helper.set_tool_mapping(1, 3).result == AmsResult::SUCCESS);
    REQUIRE(helper.get_tool_mapping().size() > 1);
    REQUIRE(helper.get_tool_mapping()[1] == 3);
    CHECK(helper.firmware_default_routing().head(1) == 1);

    status["box"]["map"] = {{"T1A", "T1A"}, {"T1B", "T1D"}, {"T1C", "T1C"}, {"T1D", "T1B"}};
    fire();
    REQUIRE(helper.firmware_tool_mapping_generation() > 0);
    const auto live = helper.get_tool_mapping();
    REQUIRE(live.size() == 4);
    REQUIRE(live[1] == 3);
    CHECK(helper.firmware_default_routing().head(1) == 3);
    CHECK(helper.firmware_default_routing().head(3) == 1);

    // A tool whose colour the file does not state seeds from the routing.
    GcodeToolInfo t1{};
    t1.tool_index = 1;
    t1.color_rgb = 0x808080;
    t1.color_known = false;
    auto& ams = AmsState::instance();
    const auto seed = ams.seed_tool_mappings({t1}, ams.collect_available_slots(), false);
    REQUIRE(seed.size() == 1);
    CHECK(seed[0].mapped_slot == live[1]);
}

TEST_CASE_METHOD(LVGLTestFixture, "the print-start fit check reads the CFS printable-Y shrink",
                 "[ams][cfs][print_start]") {
    struct Row {
        const char* type;
        bool cfs; // false = a system that takes no bed area
        double mm;
    };
    const Row row = GENERATE(Row{"Creality K1C", true, 5.0}, Row{"Creality K1 Max", true, 5.0},
                             Row{"Creality K2 Plus", true, 0.0}, Row{"Creality K1C", false, 0.0});
    CAPTURE(row.type, row.cfs);

    auto* config = Config::get_instance();
    const std::string type_path = config->df() + "type";
    const std::string saved = config->get<std::string>(type_path, "");
    config->set<std::string>(type_path, row.type);

    if (row.cfs) {
        helix::test::RegisteredBackend<AmsBackendCfs> backend(nullptr, nullptr);
        CHECK(AmsState::instance().printable_y_shrink_mm() == row.mm);
    } else {
        helix::test::RegisteredBackend<AmsBackendMock> backend(4);
        CHECK(AmsState::instance().printable_y_shrink_mm() == row.mm);
    }

    config->set<std::string>(type_path, saved);
}

// The parse stamps LOADED on the seated bay

TEST_CASE("CFS stamps LOADED on the lane the toolhead is fed from", "[ams][cfs][1199]") {
    // A step is a box frame naming an active letter, or a toolhead switch edge.
    // "A2" is a two-unit box whose second unit names A.
    struct Row {
        const char* name;
        std::vector<const char*> steps;
        int current;
        int loaded; // -1 = no bay is stamped
        bool filament;
    };
    const Row row =
        GENERATE(Row{"letter without the switch", {"B"}, 1, -1, false},
                 Row{"letter plus the switch", {"B", "on"}, 1, 1, true},
                 Row{"a box frame after the switch", {"B", "on", "B"}, 1, 1, true},
                 Row{"a toolchange", {"A", "on", "B"}, 1, 1, true},
                 Row{"second unit's offset", {"A2", "on"}, 4, 4, true},
                 Row{"the switch opens", {"B", "on", "off"}, 1, -1, false},
                 Row{"an empty bay is stamped", {"C", "on"}, 2, 2, true},
                 Row{"and reads empty again, not a spool", {"C", "on", "off"}, 2, -1, false},
                 Row{"no unit names a lane", {"B", "on", "None"}, -1, -1, true});
    INFO(row.name);

    helix::test::StartedBackend<CfsRemapHelper> cfs;
    int bays = 4;
    for (const std::string step : row.steps) {
        if (step == "on" || step == "off") {
            cfs.fire_status(toolhead_sensor_frame(step == "on"));
        } else if (step == "A2") {
            json box{{"filament", 0}, {"T1", per_slot_unit("None")}, {"T2", per_slot_unit("A")}};
            cfs.fire_status(make_cfs_notification(box));
            bays = 8;
        } else {
            cfs.fire_status(make_cfs_notification(per_slot_box(step)));
        }
    }

    CHECK(cfs.get_current_slot() == row.current);
    CHECK(cfs.is_filament_loaded() == row.filament);
    for (int i = 0; i < bays; ++i) {
        INFO("bay " << i);
        // Bays 0 and 1 of each unit hold a spool.
        const SlotStatus idle = i % 4 < 2 ? SlotStatus::AVAILABLE : SlotStatus::EMPTY;
        CHECK(cfs.get_slot_info(i).status == (i == row.loaded ? SlotStatus::LOADED : idle));
        CHECK(cfs.slot_is_actively_loaded(i) == (i == row.loaded));
        CHECK(cfs.can_unload_from_toolhead(i) == (i == row.loaded));
    }
    if (row.loaded >= 0) {
        CHECK(cfs.get_slot_filament_segment(row.loaded) == PathSegment::NOZZLE);
    }
}

// Un-stamping restores what firmware said, not a guess

TEST_CASE("CFS RFID fingerprint change clears override (hardware swap detected)",
          "[ams][cfs][filament_slot_override]") {
    CfsTmpCacheDir tmp("task14_uid_swap_clears");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredWired<AmsBackendCfs> backend_reg(&api);
    auto& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    // Seed override AND the corresponding DB entry so we can verify
    // clear_async deletes it on swap.
    mock_printer.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spool_name = "PolyLite Orange";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    CfsTestAccess::seed_override(backend, 0, ovr);

    // First parse: material=101001, color=0FF5500 establishes the baseline.
    // No clear.
    json box1 = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                     {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"});
    backend.fire_status(make_cfs_notification(box1));

    REQUIRE(CfsTestAccess::get_override(backend, 0).has_value());
    REQUIRE(CfsTestAccess::last_rfid_uid(backend, 0) == "101001|0FF5500");
    REQUIRE(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // Second parse: DIFFERENT fingerprint on slot 0 (material=102001, new
    // color) — physical swap detected.
    //
    // Sequence inside handle_status for this slot:
    //   1. check_hardware_event_clear fires clear_override_locked, which
    //      erases the user-set override (brand, spool_name, spoolman_id,
    //      material, color) AND deletes the lane_data record.
    //   2. mirror_firmware_to_lane_data is SKIPPED on this parse. A clear_async
    //      DELETE and a save_async POST against the same lane_data key are
    //      independently ordered, so firing both in one pass races — a DELETE
    //      landing second would drop the record we just published. The
    //      republish happens on the next parse instead.
    json box2 = make_single_unit_box({"102001", "101001", "101001", "101001"},
                                     {"000FF00", "0FFFFFF", "00A2989", "0C12E1F"});
    backend.fire_status(make_cfs_notification(box2));

    CHECK(CfsTestAccess::last_rfid_uid(backend, 0) == "102001|000FF00");

    // The swap parse leaves nothing behind: override erased, record deleted.
    CHECK_FALSE(CfsTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // Next parse (same new spool, unchanged fingerprint) republishes firmware
    // truth for the NEW spool.
    backend.fire_status(make_cfs_notification(box2));

    // Override now holds the auto-mirrored firmware values (no user metadata):
    // new color, no spool_name / spoolman_id / brand from the wiped override.
    auto post_swap = CfsTestAccess::get_override(backend, 0);
    REQUIRE(post_swap.has_value());
    CHECK(post_swap->color_rgb == 0x00FF00u);
    CHECK(post_swap->spoolman_id == 0);

    auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(!stored.is_null());
    CHECK(stored["color"] == "#00FF00");
    CHECK(stored["spool_id"].is_null());
}

TEST_CASE("CFS runout invalidates the exhausted lane's remembered spool link",
          "[ams][cfs][filament_slot_override][local_spools][1390]") {
    const bool local = GENERATE(false, true); // registry link, else Spoolman
    CAPTURE(local);
    CfsOverrideRig rig("cfs_runout_strips_link");
    rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));

    if (local) {
        SlotInfo edit = rig.backend->get_slot_info(3);
        edit.material = "ASA-CF";
        edit.brand = "Elegoo";
        edit.spool_name = "Black ASA";
        helix::set_spool_link(edit, helix::LinkedSpool::local(7));
        helix::test::edit_slot_as_user(*rig.backend, 3, edit);
        REQUIRE(CfsTestAccess::get_override(*rig.backend, 3)->local_spool_id == 7);
    } else {
        link_lane_four_to_spool_137(*rig.backend);
        REQUIRE(rig.client.mock_db_get("lane_data", "lane4").value("spool_id", 0) == 137);
    }

    rig.poll(make_runout_seated_box(/*useup=*/1, /*active=*/"D"));
    rig.poll(make_runout_removed_box(/*useup=*/1, /*active=*/"None"));

    // Only the handle is gone, from the override, the live slot and disk.
    const auto ovr = CfsTestAccess::get_override(*rig.backend, 3);
    REQUIRE(ovr.has_value());
    CHECK(ovr->spoolman_id == 0);
    CHECK(ovr->spoolman_filament_id == 0);
    CHECK(ovr->spoolman_vendor_id == 0);
    CHECK(ovr->local_spool_id == 0);
    CHECK(ovr->material == "ASA-CF");
    CHECK(ovr->brand == "Elegoo");
    CHECK(ovr->spool_name == "Black ASA");

    const auto info = rig.backend->get_slot_info(3);
    CHECK(info.spoolman_id == 0);
    CHECK(info.spoolman_filament_id == 0);
    CHECK(info.spoolman_vendor_id == 0);
    CHECK(info.local_spool_id == 0);
    CHECK(info.material == "ASA-CF");
    CHECK(info.status == SlotStatus::EMPTY);

    const auto stored = rig.client.mock_db_get("lane_data", "lane4");
    REQUIRE(!stored.is_null());
    CHECK(stored["spool_id"].is_null());
    CHECK(stored.value("helix_spoolman_filament_id", 0) == 0);
    CHECK(stored.value("spoolman_vendor_id", 0) == 0);
    CHECK(stored["vendor_name"] == "Elegoo");
    CHECK(stored["filament_type"] == "ASA-CF");
    CHECK(stored["name"] == "Black ASA");
}

TEST_CASE("CFS: an EMPTY bay keeps a linked spool and clears a weights-only edit",
          "[ams][cfs][filament_slot_override][local_spools]") {
    const bool linked = GENERATE(true, false);
    CAPTURE(linked);
    CfsOverrideRig rig("cfs_empty_bay_record");
    rig.poll(make_unbranded_bay_box("46"));
    REQUIRE(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);

    SlotInfo edit = rig.backend->get_slot_info(0);
    if (linked) {
        helix::set_spool_link(edit, helix::LinkedSpool::local(7));
    } else {
        edit.remaining_weight_g = kEditedRemainingG;
    }
    helix::test::edit_slot_as_user(*rig.backend, 0, edit);

    // Nothing but the link or the weight: no identity of its own.
    const auto staged = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(staged.has_value());
    REQUIRE(staged->material.empty());
    REQUIRE(staged->brand.empty());
    REQUIRE(staged->spool_name.empty());
    REQUIRE(staged->spoolman_id == 0);
    REQUIRE(staged->catalog_id.empty());
    REQUIRE(staged->product_name.empty());
    if (!linked) {
        const auto before = helix::ams::lane_sources(rig.registration->lane(0));
        REQUIRE(before.pending.has_value());
        REQUIRE(before.pending->remaining_weight_g == kEditedRemainingG);
        REQUIRE_FALSE(before.pending->color_rgb.has_value());
    }

    rig.poll(make_unbranded_bay_box("-1"));
    REQUIRE(rig.backend->get_slot_info(0).status == SlotStatus::EMPTY);

    const auto kept = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(kept.has_value() == linked);
    if (linked) {
        CHECK(kept->local_spool_id == 7);
    } else {
        CHECK_FALSE(helix::ams::lane_sources(rig.registration->lane(0)).pending.has_value());
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CFS reads the chute wiper and purge position from the configfile each Klipper "
                 "start",
                 "[ams][cfs][chute][2007][purge_chute]") {
    get_printer_state().init_subjects(false); // the purge reads its homed axes
    helix::test::StartedBackend<UnansweredClientCfs> cfs;
    auto& client = cfs.wire().fake_client();
    auto answer_configfile = [&client](const json& settings) {
        const auto it =
            std::find_if(client.rpc_calls.rbegin(), client.rpc_calls.rend(), [](const auto& c) {
                return c.params.contains("objects") && c.params["objects"].contains("configfile");
            });
        REQUIRE(it != client.rpc_calls.rend());
        auto cb = it->success_cb;
        cb(json{{"result", {{"status", {{"configfile", {{"settings", settings}}}}}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };
    CHECK_FALSE(cfs.chute_wiper());
    // BOX_GO_TO_EXTRUDE_POS is an absolute XY move, so the chute purge needs X and Y homed.
    const IPrintRouting& routing = cfs;
    get_printer_state().update_from_status(json{{"toolhead", {{"homed_axes", "xy"}}}});
    CHECK(routing.manual_purge_gcode(50, 600).empty());

    answer_configfile(json::parse(R"({"box": {"clean_left_pos_x": 153.5, "has_extrude_pos": 1,
        "clean_left_pos_y": 225.3, "clean_right_pos_x": 178.0, "clean_right_pos_y": 225.3}})"));
    CHECK(routing.manual_purge_gcode(50, 600) == AmsBackendCfs::chute_purge_gcode(50, 600));
    CHECK(AmsBackendCfs::chute_purge_gcode(50, 600).find(
              "BOX_GO_TO_EXTRUDE_POS\nM83\nG1 E50 F600") != std::string::npos);
    get_printer_state().update_from_status(json{{"toolhead", {{"homed_axes", "xz"}}}});
    CHECK(routing.manual_purge_gcode(50, 600).empty());
    get_printer_state().update_from_status(json{{"toolhead", {{"homed_axes", "xy"}}}});
    const auto wiper = cfs.chute_wiper();
    REQUIRE(wiper);
    CHECK(wiper->x_min == Catch::Approx(153.5));
    CHECK(wiper->x_max == Catch::Approx(178.0));
    CHECK(wiper->y == Catch::Approx(225.3));

    cfs.on_klipper_restarted();
    answer_configfile(no_unit_settings());
    CHECK_FALSE(cfs.chute_wiper());
    CHECK(routing.manual_purge_gcode(50, 600).empty());
    get_printer_state().update_from_status(json{{"toolhead", {{"homed_axes", ""}}}});
}

TEST_CASE("CFS runout backup: another loaded spool of the same group, or none",
          "[ams][cfs][endless_spool][lane_runout]") {
    helix::test::StartedBackend<CfsRemapHelper> backend;
    SECTION("stock: the group's other loaded spool") {
        json box = make_runout_box(0);
        box["same_material"] =
            json::array({json::array({"101001", "01A1A1A", json::array({"T1B", "T1C"}), "PLA"}),
                         json::array({"101001", "0FFFFFF", json::array({"T1A"}), "PLA"})});
        backend.fire_status(make_cfs_notification(box));
        CHECK(backend.runout_backup_for(1) == std::optional<int>(2));
        CHECK(backend.runout_backup_for(2) == std::optional<int>(1));
        // A singleton group, and an ungrouped slot: nothing to refill from.
        CHECK(backend.runout_backup_for(0) == std::optional<int>(-1));
        CHECK(backend.runout_backup_for(3) == std::optional<int>(-1));
    }
    SECTION("no grouping data: the box cannot say in advance") {
        backend.fire_status(make_cfs_notification(make_runout_box(0)));
        CHECK_FALSE(backend.runout_backup_for(1).has_value());
    }
}

TEST_CASE("CFS flat: a re-described bay names its new product before the box restates it",
          "[ams][cfs][lane_identity]") {
    struct Row {
        const char* material;
        const char* brand;
        const char* product; // "" = none picked
        const char* shown;
    };
    const Row row = GENERATE(Row{"ASA", "Polymaker", "PolyLite ASA", "PolyLite ASA"},
                             Row{"PLA", "Creality", "", "Creality PLA"});
    CAPTURE(row.material, row.product);

    helix::test::RegisteredWired<CfsRemapHelper> backend_reg;
    auto& backend = *backend_reg;
    json box = make_flat_fork_box();
    box["slots"][3]["material"] = "ABS";
    box["slots"][3]["brand"] = "Elegoo";
    box["slots"][3]["name"] = "ABS";
    box["slots"][3]["color"] = "#1A1A1A";
    backend.fire_status(make_cfs_notification(box));
    REQUIRE(backend.get_slot_info(3).product_name == "ABS");

    SlotInfo picked = backend.get_slot_info(3);
    picked.material = row.material;
    picked.brand = row.brand;
    picked.product_name = row.product;
    picked.catalog_id.clear();
    picked.spool_name.clear();
    backend.captured.clear();
    helix::test::edit_slot_as_user(backend, 3, picked);

    REQUIRE(backend.captured.size() == 1);
    CHECK(backend.captured[0].find(" NAME=\"" + std::string(row.shown) + "\" ") !=
          std::string::npos);
    const SlotInfo written = backend.get_slot_info(3);
    CHECK(written.material == row.material);
    CHECK(written.brand == row.brand);
    CHECK(written.product_name == row.shown);
}
