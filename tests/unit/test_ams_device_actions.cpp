// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_icon_codepoints.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "afc_defaults.h"
#include "ams_backend_ace.h"
#include "ams_backend_cfs.h"
#include "ams_backend_qidi.h"
#include "ams_device_action_value.h"
#include "ams_device_sections.h"
#include "ams_types.h"
#include "hh_defaults.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include <any>
#include <cmath>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;

TEST_CASE("ACE device actions refuse what they cannot run", "[ams][device_actions][ace]") {
    helix::AmsBackendAce backend(nullptr, nullptr);
    struct Row {
        const char* id;
        std::any value;
        helix::AmsResult result;
    };
    const Row rows[] = {
        {"nonexistent_action", {}, helix::AmsResult::NOT_SUPPORTED},
        {"nonexistent_action", 42, helix::AmsResult::NOT_SUPPORTED},
        {"ace_manual_feed", {}, helix::AmsResult::NOT_CONNECTED},
        {"ace_manual_retract", {}, helix::AmsResult::NOT_CONNECTED},
        // Nothing is loaded, so feed assist is refused either way round, and with no value.
        {"ace_feed_assist_toggle", true, helix::AmsResult::WRONG_STATE},
        {"ace_feed_assist_toggle", false, helix::AmsResult::WRONG_STATE},
        {"ace_feed_assist_toggle", {}, helix::AmsResult::WRONG_STATE},
    };
    for (const auto& row : rows) {
        INFO(row.id << " with a value: " << row.value.has_value());
        const auto result = backend.execute_device_action(row.id, row.value);
        CHECK_FALSE(result);
        CHECK(result.result == row.result);
    }
}

// device_action_value: the one reader of a control's value
TEST_CASE("device_action_value reads what a control sends and refuses the rest",
          "[ams][device_actions][device_action_value]") {
    // The section overlay's sliders send float; backends and tests hold double or int.
    for (const std::any& v : {std::any(42.0f), std::any(42.0), std::any(42), std::any(42L)}) {
        const auto [as_double, err_d] = device_action_value<double>(v, "speed");
        CHECK(err_d.success());
        CHECK(as_double == 42.0);
        const auto [as_float, err_f] = device_action_value<float>(v, "speed");
        CHECK(err_f.success());
        CHECK(as_float == 42.0f);
    }
    CHECK(device_action_number(std::any(-2.5f)) == -2.5);
    CHECK(device_action_value<bool>(std::any(true), "state").first);
    CHECK(device_action_value<std::string>(std::any(std::string("Auto")), "mode").first == "Auto");
    CHECK(device_action_macro_choice(std::any(std::string("ACE_BYPASS_ON"))).first ==
          "ACE_BYPASS_ON");

    const auto [missing, missing_err] = device_action_value<double>(std::any{}, "speed");
    CHECK(missing_err.result == helix::AmsResult::WRONG_STATE);
    CHECK(missing_err.user_msg == "Missing value");
    const auto [text, text_err] = device_action_value<float>(std::any(std::string("42")), "speed");
    CHECK(text_err.result == helix::AmsResult::WRONG_STATE);
    CHECK(text_err.user_msg == "Invalid value type");
    CHECK_FALSE(device_action_value<bool>(std::any(1), "sync state").second.success());
    CHECK_FALSE(device_action_value<std::string>(std::any("Auto"), "mode").second.success());
    CHECK_FALSE(device_action_number(std::any(std::nan(""))).has_value());
    CHECK_FALSE(device_action_value<double>(std::any(std::nan("")), "speed").second.success());
    CHECK(device_action_macro_choice(std::any(std::string(""))).second.result ==
          helix::AmsResult::WRONG_STATE);
    CHECK_FALSE(device_action_macro_choice(std::any(3)).second.success());
    CHECK_FALSE(device_action_macro_choice(std::any{}).second.success());
}

// Tracked device actions and edit follow-ups (AmsSubscriptionBackend gate)

namespace {

/// A subscription backend whose device actions and follow-up are fixed, so the
/// base gate is what is tested. QIDI is only the concrete carrier.
class GatedActionsBackend : public helix::AmsBackendQidi {
  public:
    using AmsBackendQidi::AmsBackendQidi;

    std::vector<DeviceAction> get_device_actions() const override {
        DeviceAction off = DeviceAction::button("off", "Off", "setup");
        off.enabled = false;
        off.disable_reason = "Nope";
        return {DeviceAction::button("go", "Go", "setup"), off,
                DeviceAction::button("move", "Move", "setup").with_machine_motion()};
    }

    int executed = 0;
    int runs = 0;
    int follow_ups = 0;

  protected:
    helix::AmsError do_execute_device_action(const std::string&, const std::any&) override {
        ++executed;
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError do_run_device_action(const std::string& id, const std::any& value,
                                         DeviceActionDone on_done) override {
        ++runs;
        return AmsBackendQidi::do_run_device_action(id, value, std::move(on_done));
    }
    helix::AmsError do_run_edit_follow_up(int, const helix::SlotInfo&,
                                          const helix::SlotInfo&) override {
        ++follow_ups;
        return helix::AmsErrorHelper::success();
    }
};

struct GatedActionsFixture : public LVGLTestFixture {
    GatedActionsFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
        backend = std::make_unique<GatedActionsBackend>(api.get(), &mock_client);
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    std::unique_ptr<GatedActionsBackend> backend;
};

} // namespace

TEST_CASE_METHOD(GatedActionsFixture, "run_device_action shares execute_device_action's gate",
                 "[ams][device_actions]") {
    int done = 0;
    helix::AmsError last;
    auto on_done = [&](const helix::AmsError& r) {
        ++done;
        last = r;
    };

    CHECK_FALSE(backend->run_device_action("unlisted", {}, on_done).success());
    CHECK(done == 0);
    CHECK(backend->runs == 0);

    auto off = backend->run_device_action("off", {}, on_done);
    CHECK(off.result == helix::AmsResult::WRONG_STATE);
    CHECK(done == 0);
    CHECK(backend->runs == 0);

    CHECK(backend->run_device_action("go", {}, on_done).success());
    CHECK(backend->runs == 1);
    CHECK(backend->executed == 1);
    CHECK(done == 1);
    CHECK(last.success());

    helix::test::set_wire_state(state, helix::PrintJobState::PRINTING);
    CHECK_FALSE(backend->run_device_action("move", {}, on_done).success());
    CHECK(backend->runs == 1);
    CHECK(done == 1);
}

TEST_CASE("default device actions: which move the machine and which run while paused",
          "[ams][device_actions]") {
    struct Row {
        const char* name;
        std::vector<DeviceAction> actions;
        std::set<std::string> moving;
        std::set<std::string> while_paused;
    };
    const Row rows[] = {
        {"AFC",
         afc_default_actions(),
         {"calibration_wizard", "test_lanes", "change_blade", "park", "brush"},
         {}},
        {"Happy Hare",
         hh_default_actions(),
         {"calibrate_bowden", "calibrate_encoder", "calibrate_gear", "calibrate_gates",
          "load_extruder", "unload_extruder", "test_load", "test_move", "test_grip",
          "motors_toggle", "servo_up", "servo_move", "servo_down"},
         // gear_sync is Happy Hare's own in-print control, and servo_buzz only reads the angle.
         // The ones allowed while paused free a jam.
         {"load_extruder", "unload_extruder", "test_grip", "servo_up", "servo_move", "servo_down"}},
        {"ACE",
         helix::AmsBackendAce(nullptr, nullptr).get_device_actions(),
         {"ace_manual_feed", "ace_manual_retract"},
         {}},
        {"CFS", AmsBackendCfs(nullptr, nullptr).get_device_actions(), {"nozzle_clean"}, {}},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        std::set<std::string> moving;
        std::set<std::string> while_paused;
        for (const auto& a : row.actions) {
            if (a.moves_machine) {
                moving.insert(a.id);
            }
            if (a.allowed_while_paused) {
                while_paused.insert(a.id);
            }
        }
        CHECK(moving == row.moving);
        CHECK(while_paused == row.while_paused);
    }
}

TEST_CASE("every backend's default sections and actions are well-formed",
          "[ams][device_actions][device_sections][icons]") {
    for (const auto& kind : helix::printer::kDeviceSectionKinds) {
        INFO(kind.id);
        CHECK(helix::ui::icon::lookup_codepoint(kind.icon) != nullptr);
    }

    const helix::AmsBackendAce ace(nullptr, nullptr);
    const AmsBackendCfs cfs(nullptr, nullptr);
    struct Row {
        const char* name;
        std::vector<DeviceSection> sections;
        std::vector<DeviceAction> actions;
    };
    const Row rows[] = {
        {"AFC", afc_default_sections(), afc_default_actions()},
        {"Happy Hare", hh_default_sections(), hh_default_actions()},
        {"ACE", ace.get_device_sections(), ace.get_device_actions()},
        {"CFS", cfs.get_device_sections(), cfs.get_device_actions()},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        REQUIRE_FALSE(row.sections.empty());
        REQUIRE_FALSE(row.actions.empty());
        std::set<std::string> section_ids;
        int last_order = -1;
        for (const auto& section : row.sections) {
            INFO("section " << section.id);
            const auto* kind = helix::printer::find_device_section_kind(section.id);
            REQUIRE(kind != nullptr);
            CHECK(section.label == kind->label);
            CHECK(section.icon == kind->icon);
            CHECK_FALSE(section.description.empty());
            CHECK(section.display_order > last_order);
            last_order = section.display_order;
            CHECK(section_ids.insert(section.id).second);
        }
        std::set<std::string> action_ids;
        for (const auto& a : row.actions) {
            INFO("action " << a.id << " icon " << a.icon);
            CHECK_FALSE(a.id.empty());
            CHECK_FALSE(a.label.empty());
            CHECK(section_ids.count(a.section) == 1);
            CHECK(action_ids.insert(a.id).second);
            if (!a.icon.empty()) {
                CHECK(helix::ui::icon::lookup_codepoint(a.icon.c_str()) != nullptr);
            }
            if (a.type == ActionType::SLIDER) {
                CHECK(a.min_value < a.max_value);
                CHECK_FALSE(a.unit.empty());
            }
            if (a.type == ActionType::DROPDOWN) {
                CHECK(a.options.size() >= 2);
            }
        }
    }
}
