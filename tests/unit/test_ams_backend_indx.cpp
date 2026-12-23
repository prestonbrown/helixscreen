// SPDX-License-Identifier: GPL-3.0-or-later

// AmsBackendIndx against synthetic status shaped like Bondtech's upstream
// macros (BondtechAB/INDX). Gcode is captured, never sent.

#include "ui_batch_filament_modal.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/filament_accounting_cases.h"
#include "../test_helpers/gcode_recording_api.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/recovery_modal_presenter_test_access.h"
#include "../test_helpers/registered_backend.h"
#include "../test_helpers/scoped_language.h"
#include "../test_helpers/seeded_override.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "../ui_test_utils.h"
#include "ams_backend_indx.h"
#include "ams_error_bridge.h"
#include "ams_state.h"
#include "fault_surface_correlation.h"
#include "filament_accounting.h"
#include "gcode_error_router.h"
#include "macro_param_cache.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "recovery_modal_presenter.h"
#include "rpc_error_correlation.h"

#include <any>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;

namespace {

/// The macros phase 3 reads beyond the required contract.
const std::vector<std::string> kPhase3Macros = {
    "MODE_STEALTH",     "MODE_NORMAL",        "MODE_SPORT",       "TC_CYCLE_ALL",
    "MANUAL_TOOL_SEAT", "MANUAL_TOOL_REMOVE", "SET_TOOL_FILAMENT"};

json indx_objects(int tools = 4, const std::vector<std::string>& extra = {}) {
    json objects = json::array({"indx", "save_variables", "extruder", "heater_bed", "toolhead",
                                "gcode_move", "configfile", "gcode_macro TOOL_POSITIONS",
                                "gcode_macro _TOOLCHANGE_VARS", "gcode_macro CHANGE_TOOL",
                                "gcode_macro PARK_TOOL", "gcode_macro LOAD_FILAMENT"});
    for (int i = 0; i < tools; ++i) {
        objects.push_back("gcode_macro T" + std::to_string(i));
    }
    for (const auto& macro : extra) {
        objects.push_back("gcode_macro " + macro);
    }
    return objects;
}

json without(const json& objects, const std::string& name) {
    json out = json::array();
    for (const auto& o : objects) {
        if (o.get<std::string>() != name) {
            out.push_back(o);
        }
    }
    return out;
}

PrinterDiscovery discover(const json& objects, int config_tools = 4) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    const json config = {
        {"gcode_macro TOOL_POSITIONS", {{"variable_tool_count", std::to_string(config_tools)}}}};
    hw.parse_config_keys(config);
    MacroParamCache::instance().populate_from_configfile(config, hw.macros());
    return hw;
}

/// MacroParamCache is process-wide: every case here leaves it empty.
struct IndxFixture {
    ~IndxFixture() {
        MacroParamCache::instance().clear();
    }
};

using IndxHelper = test::GcodeCaptureBackend<AmsBackendIndx>;

json active(int tool) {
    return json{{"save_variables", {{"variables", {{"active_tool", tool}}}}}};
}

} // namespace

TEST_CASE_METHOD(IndxFixture, "INDX backend: the tool count in config or status sizes the slots",
                 "[ams][indx][commands][status]") {
    struct Row {
        int config_tools;
        int status_tools; // 0 = the status names none
        int slots;
    };
    const Row row = GENERATE(Row{6, 0, 6}, Row{0, 3, 3});
    CAPTURE(row.config_tools, row.status_tools);
    IndxHelper b;
    b.set_discovery(discover(indx_objects(), row.config_tools));
    if (row.status_tools) {
        b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"tool_count", row.status_tools}}}});
    }
    CHECK(b.get_type() == AmsType::INDX);
    CHECK(b.get_system_info().total_slots == row.slots);
}

TEST_CASE_METHOD(IndxFixture, "INDX backend: active_tool is the mounted tool",
                 "[ams][indx][status]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects(), 4));
    b.feed(active(2));
    CHECK(b.get_current_tool() == 2);
    CHECK(b.get_current_slot() == 2);
    b.feed(json{{"save_variables", {{"variables", {{"toolchange_count", 9}}}}}});
    CHECK(b.get_current_tool() == 2);
    b.feed(active(7)); // past the tool count: unknown, the last reading stands
    CHECK(b.get_current_tool() == 2);
    CHECK(b.nozzle_heat_blocked_reason().empty());
    b.feed(active(-1));
    CHECK(b.get_current_tool() == -1);
}

TEST_CASE_METHOD(IndxFixture, "INDX backend: change and park send the macro the printer has",
                 "[ams][indx][commands][contract]") {
    struct Row {
        const char* missing; // the macro the printer lacks
        int mounted;
        int change_to;    // -1 = park
        const char* sent; // nullptr = refused
    };
    const Row row = GENERATE(
        Row{"gcode_macro T3", 0, 1, "T1"}, Row{"gcode_macro T3", 0, 3, "CHANGE_TOOL TOOL=3"},
        Row{"gcode_macro T3", 1, -1, "PARK_TOOL"}, Row{"gcode_macro CHANGE_TOOL", 0, 0, nullptr},
        Row{"gcode_macro CHANGE_TOOL", 0, -1, nullptr});
    CAPTURE(row.missing, row.change_to);
    IndxHelper b;
    b.set_discovery(discover(without(indx_objects(), row.missing)));
    b.feed(active(row.mounted));

    const AmsError result = row.change_to < 0 ? b.park_active_tool() : b.change_tool(row.change_to);
    CHECK(result.success() == (row.sent != nullptr));
    if (row.sent) {
        CHECK(b.sent().back() == row.sent);
    } else {
        CHECK(b.sent().empty());
        const auto err = b.current_error();
        REQUIRE(err.has_value());
        CHECK(err->detail.find(row.missing) != std::string::npos);
    }
}

TEST_CASE_METHOD(IndxFixture,
                 "INDX backend: a half-seated tool or uncalibrated docks refuse motion",
                 "[ams][indx][commands]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects()));
    b.feed(json{{"save_variables", {{"variables", {{"active_tool", 0}, {"seat_suspect", 2}}}}}});
    CHECK_FALSE(b.change_tool(1).success());
    REQUIRE(b.current_error().has_value());
    CHECK(b.current_error()->recovery_actions.empty());
    // The fault names its tool, so a language switch re-words it with no new frame.
    ScopedLanguage fr("fr");
    b.refresh_translated_texts();
    CHECK(b.get_system_info().operation_detail.find("mal engagé") != std::string::npos);

    b.feed(json{{"save_variables", {{"variables", {{"seat_suspect", -1}}}}},
                {"indx_api", {{"screen", {{"docks_calibrated", false}}}}}});
    CHECK_FALSE(b.current_error().has_value());
    CHECK_FALSE(b.change_tool(1).success());
    CHECK(b.sent().empty());
}

TEST_CASE_METHOD(IndxFixture, "INDX backend: load names a preset or a temperature",
                 "[ams][indx][commands]") {
    test::RegisteredBackend<IndxHelper> harness;
    IndxHelper& b = *harness;
    b.set_discovery(discover(indx_objects()));
    b.feed(json{
        {"save_variables", {{"variables", {{"active_tool", -1}}}}},
        {"gcode_macro LOAD_FILAMENT",
         {{"filament_presets", {{"PETG", {{"temp", 240}, {"density", 1.27}, {"hc", 1.3}}}}}}}});
    SlotInfo petg = b.get_slot_info(1);
    petg.material = "PETG";
    REQUIRE(test::apply_edit(b, 1, petg).success());
    REQUIRE(b.get_slot_info(1).material == "PETG");
    REQUIRE(b.load_filament(1).success());
    CHECK(b.sent().back() == "LOAD_FILAMENT TOOL=1 TYPE=PETG");
}

TEST_CASE_METHOD(IndxFixture, "INDX backend: unload is manual, a no-heat tool has no filament ops",
                 "[ams][indx][commands]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects()));
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", json::array({3})}}}});
    CHECK(b.head_filament_ops(0).load == FilamentOpSupport::Automatic);
    CHECK(b.head_filament_ops(0).unload == FilamentOpSupport::Manual);
    CHECK(b.head_filament_ops(3).load == FilamentOpSupport::Unavailable);
    CHECK_FALSE(b.load_filament(3).success());
    CHECK(b.sent().empty());

    IndxHelper no_load;
    no_load.set_discovery(discover(without(indx_objects(), "gcode_macro LOAD_FILAMENT")));
    CHECK(no_load.head_filament_ops(0).load == FilamentOpSupport::Manual);
}

TEST_CASE_METHOD(IndxFixture, "INDX backend: heating needs a mounted tool", "[ams][indx][heat]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects()));
    CHECK(b.nozzle_heat_blocked_reason().empty()); // no reading yet
    b.feed(active(-1));
    CHECK_FALSE(b.nozzle_heat_blocked_reason().empty());
    b.feed(active(1));
    CHECK(b.nozzle_heat_blocked_reason().empty());
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", json::array({1})}}}});
    CHECK_FALSE(b.nozzle_heat_blocked_reason().empty());
}

TEST_CASE_METHOD(IndxFixture, "INDX backend: per-extruder usage is never charged to a slot",
                 "[ams][indx][spool]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects()));
    b.feed(active(2));
    CHECK_FALSE(b.slot_for_extruder(0).has_value());
}

TEST_CASE_METHOD(IndxFixture,
                 "INDX backend: reports the manages_active_spool the shared case table claims",
                 "[ams][indx][spool][plugin_filament]") {
    const auto rows = helix::test::ownership_rows_for("INDX");
    REQUIRE(rows.size() >= 2);
    for (const auto& row : rows) {
        INFO(row["name"].get<std::string>());
        auto hw = discover(indx_objects(2), 2);
        MacroParamCache::instance().clear();
        if (row["macros_set_active_spool"].get<bool>()) {
            MacroParamCache::instance().populate_from_configfile(
                json{{"gcode_macro T0", {{"gcode", "SET_ACTIVE_SPOOL ID=3\nCHANGE_TOOL TOOL=0"}}}},
                hw.macros());
        }
        IndxHelper b;
        b.set_discovery(hw);
        CHECK(b.manages_active_spool() == row["manages_active_spool"].get<bool>());
    }
}

TEST_CASE_METHOD(IndxFixture, "INDX backend: the mounted tool is the feed signal",
                 "[ams][indx][spool][plugin_filament]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects(3), 3));
    const auto signals = b.feed_slot_signals();
    REQUIRE(signals.size() == 1);
    CHECK(signals[0].object == "save_variables");
    CHECK(signals[0].path == std::vector<std::string>{"variables", "active_tool"});
    REQUIRE(signals[0].value_slots.size() == 3);
    // Each value is spelled as the status reports it, naming its own slot.
    const auto& last = signals[0].value_slots[2];
    CHECK(last.first == feed_signal_key(active(2)["save_variables"]["variables"]["active_tool"]));
    CHECK(last.second == 2);
}

namespace {

/// An INDX backend whose print is paused, without a printer behind it.
class PausedIndx : public IndxHelper {
  public:
    bool paused = true;

  protected:
    [[nodiscard]] bool print_paused() const override {
        return paused;
    }
};

} // namespace

TEST_CASE_METHOD(IndxFixture, "INDX backend: a paused print loads the mounted tool and no other",
                 "[ams][indx][commands][paused]") {
    PausedIndx b;
    b.set_discovery(discover(indx_objects()));
    b.feed(active(1));
    const AmsError change = b.change_tool(2);
    CHECK_FALSE(change.success());
    CHECK(change.user_msg.find("different nozzle") != std::string::npos);
    CHECK_FALSE(b.park_active_tool().success());
    CHECK_FALSE(b.load_filament(2).success());
    CHECK(b.sent().empty());
    CHECK_FALSE(b.traits().filament_ops_self_home);

    REQUIRE(b.load_filament(1).success());
    CHECK(b.sent().back().rfind("LOAD_FILAMENT TOOL=1 ", 0) == 0);
}

TEST_CASE_METHOD(IndxFixture, "INDX backend: only a frame that changes something is news",
                 "[ams][indx][status][device]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    int events = 0;
    b.set_event_callback([&events](const std::string&, const std::string&) { ++events; });
    const auto news = [&](const json& frame) {
        const int before = events;
        b.feed(frame);
        return events - before;
    };
    const json seated = {{"gcode_macro _TOOLCHANGE_VARS", {{"toolhead_state", 0}}}};
    CHECK(news(active(2)) > 0);
    CHECK(news(active(2)) == 0);
    CHECK(news(seated) == 1);
    CHECK(news(seated) == 0);
    // A new offset beside an unchanged reading.
    CHECK(news(json{{"save_variables",
                     {{"variables", {{"active_tool", 2}, {"t2_offset_z", 0.03}}}}}}) == 1);
}

// Device actions

namespace {

/// An INDX backend whose nozzle target the test sets.
class HeatedIndx : public IndxHelper {
  public:
    double target_c = 0.0;

  protected:
    [[nodiscard]] double nozzle_target_c() const override {
        return target_c;
    }
};

const helix::printer::DeviceAction* find_action(const std::vector<helix::printer::DeviceAction>& as,
                                                const std::string& id, int tool_index = -1) {
    for (const auto& a : as) {
        if (a.id == id && (tool_index < 0 || a.tool_index == tool_index)) {
            return &a;
        }
    }
    return nullptr;
}

std::vector<std::string> section_ids(const AmsBackend& b) {
    std::vector<std::string> ids;
    for (const auto& s : b.get_device_sections()) {
        ids.push_back(s.id);
    }
    return ids;
}

std::string info_text(const helix::printer::DeviceAction* a) {
    REQUIRE(a != nullptr);
    const auto* text = std::any_cast<std::string>(&a->current_value);
    REQUIRE(text != nullptr);
    return *text;
}

} // namespace

TEST_CASE_METHOD(IndxFixture, "INDX device: sections follow the macros present",
                 "[ams][indx][device]") {
    HeatedIndx all;
    all.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    all.feed(active(1));
    CHECK(section_ids(all) ==
          std::vector<std::string>{"speed", "calibration", "maintenance", "tool_offsets"});

    HeatedIndx some;
    some.set_discovery(
        discover(indx_objects(4, {"MANUAL_TOOL_SEAT", "MANUAL_TOOL_REMOVE", "SET_TOOL_FILAMENT"})));
    some.feed(active(1));
    CHECK(section_ids(some) == std::vector<std::string>{"calibration", "tool_offsets"});

    HeatedIndx unrecognized;
    unrecognized.set_discovery(
        discover(without(indx_objects(4, kPhase3Macros), "gcode_macro CHANGE_TOOL")));
    unrecognized.feed(active(1));
    for (const auto& a : unrecognized.get_device_actions()) {
        INFO(a.id);
        CHECK_FALSE((a.section == "speed" || a.section == "maintenance"));
    }
}

TEST_CASE_METHOD(IndxFixture, "INDX device: speed mode reads _TOOLCHANGE_VARS.mode",
                 "[ams][indx][device]") {
    HeatedIndx b;
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b.feed(json{{"gcode_macro _TOOLCHANGE_VARS", {{"mode", "sport"}}}});
    auto actions = b.get_device_actions();
    const auto* speed = find_action(actions, "speed_mode");
    REQUIRE(speed != nullptr);
    CHECK(speed->type == helix::printer::ActionType::DROPDOWN);
    CHECK(speed->options == std::vector<std::string>{"Stealth", "Normal", "Sport"});
    CHECK(std::any_cast<std::string>(speed->current_value) == "Sport");
    CHECK_FALSE(speed->moves_machine);

    b.feed(json{{"gcode_macro _TOOLCHANGE_VARS", {{"mode", "ludicrous"}}}});
    actions = b.get_device_actions();
    speed = find_action(actions, "speed_mode");
    REQUIRE(speed != nullptr);
    CHECK_FALSE(speed->current_value.has_value());
    CHECK(speed->enabled);
    CHECK(b.sent().empty());

    REQUIRE(b.execute_device_action("speed_mode", std::string("Stealth")).success());
    CHECK(b.sent() == std::vector<std::string>{"MODE_STEALTH"});
    CHECK_FALSE(b.execute_device_action("speed_mode", std::string("Warp")).success());
    CHECK(b.sent().size() == 1);
}

TEST_CASE_METHOD(IndxFixture,
                 "INDX device: calibrations need a mounted tool with a hotend and a cold target",
                 "[ams][indx][device]") {
    HeatedIndx b;
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    struct Row {
        int mounted;
        double target_c;
        bool heater;
        bool fan;
        const char* heater_reason; // nullptr = not judged
    };
    const Row rows[] = {{-1, 0.0, false, false, "No tool"},
                        {1, 210.0, false, true, "heater off"},
                        {1, 0.0, true, true, nullptr}};
    for (const auto& row : rows) {
        CAPTURE(row.mounted, row.target_c);
        b.feed(active(row.mounted));
        b.target_c = row.target_c;
        const auto actions = b.get_device_actions();
        const auto* heater = find_action(actions, "calibrate_heater");
        const auto* fan = find_action(actions, "calibrate_fan");
        REQUIRE(heater != nullptr);
        REQUIRE(fan != nullptr);
        CHECK(heater->enabled == row.heater);
        CHECK(fan->enabled == row.fan);
        if (row.heater_reason) {
            CHECK_THAT(heater->disable_reason,
                       Catch::Matchers::ContainsSubstring(row.heater_reason));
        }
        for (const auto* a : {heater, fan}) {
            CHECK(a->moves_machine);
            CHECK_FALSE(a->allowed_while_paused);
        }
        CHECK(heater->guided_flow == "indx_heater_calibration");
        CHECK(fan->guided_flow == "indx_fan_calibration");
    }
}

TEST_CASE_METHOD(IndxFixture, "INDX device: seat a tool by hand", "[ams][indx][device]") {
    struct Row {
        const char* name;
        json objects;
        bool offered;
    };
    const Row row = GENERATE_COPY(
        Row{"seat and remove", indx_objects(6, {"MANUAL_TOOL_SEAT", "MANUAL_TOOL_REMOVE"}), true},
        Row{"seat alone", indx_objects(6, {"MANUAL_TOOL_SEAT"}), true},
        Row{"remove alone", indx_objects(6, {"MANUAL_TOOL_REMOVE"}), false},
        Row{"no macros", indx_objects(6), false},
        Row{"seat, contract not recognized",
            without(indx_objects(6, {"MANUAL_TOOL_SEAT"}), "gcode_macro CHANGE_TOOL"), false});
    INFO(row.name);
    const auto hw = discover(row.objects, 6);
    HeatedIndx b;
    b.set_discovery(hw);
    b.feed(json{{"save_variables", {{"variables", {{"active_tool", -1}, {"seat_suspect", 2}}}}},
                {"indx_api", {{"screen", {{"docks_calibrated", false}}}}}});
    const auto actions = b.get_device_actions();
    const auto* seat = find_action(actions, "seat_by_hand");
    CHECK(indx::supports_seat_by_hand(hw) == row.offered);
    REQUIRE((seat != nullptr) == row.offered);
    if (!seat) {
        return;
    }
    CHECK(seat->section == "calibration");
    CHECK(seat->enabled);
    CHECK(seat->moves_machine);
    CHECK_FALSE(seat->allowed_while_paused);
    CHECK(seat->guided_flow == indx::kSeatByHandFlowId);

    REQUIRE(b.execute_device_action("seat_by_hand", std::any(3)).success());
    CHECK(b.sent() == std::vector<std::string>{"MANUAL_TOOL_SEAT TOOL=3"});
    CHECK_FALSE(b.execute_device_action("seat_by_hand", std::any(9)).success());
    CHECK_FALSE(b.execute_device_action("seat_by_hand", std::any(std::string("3"))).success());
    CHECK(b.sent().size() == 1);
}

TEST_CASE_METHOD(IndxFixture, "INDX device: cycle every tool", "[ams][indx][device]") {
    HeatedIndx b;
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b.feed(json{{"save_variables", {{"variables", {{"active_tool", 0}, {"seat_suspect", 2}}}}}});
    auto actions = b.get_device_actions();
    const auto* cycle = find_action(actions, "cycle_all");
    REQUIRE(cycle != nullptr);
    CHECK_FALSE(cycle->enabled);
    CHECK_THAT(cycle->disable_reason, Catch::Matchers::ContainsSubstring("half seated"));
    CHECK(cycle->guided_flow == "indx_cycle_all");

    b.feed(json{{"save_variables", {{"variables", {{"seat_suspect", -1}}}}}});
    actions = b.get_device_actions();
    cycle = find_action(actions, "cycle_all");
    REQUIRE(cycle != nullptr);
    CHECK(cycle->enabled);
    REQUIRE(b.execute_device_action("cycle_all").success());
    CHECK(b.sent() == std::vector<std::string>{"TC_CYCLE_ALL"});
}

TEST_CASE_METHOD(IndxFixture, "INDX device: tool offsets are read-only rows",
                 "[ams][indx][device]") {
    HeatedIndx b;
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b.feed(json{{"save_variables",
                 {{"variables",
                   {{"active_tool", 0},
                    {"t1_offset_x", 0.12},
                    {"t1_offset_y", -0.045},
                    {"t1_offset_z", 0.03},
                    {"global_z_offset", -0.05}}}}}});
    auto actions = b.get_device_actions();
    CHECK(info_text(find_action(actions, "tool_offset", 0)) == "-");
    for (const auto& a : actions) {
        if (a.section == "tool_offsets") {
            CHECK(a.type == helix::printer::ActionType::INFO);
        }
    }

    // A later delta keeps what it does not name.
    b.feed(json{{"save_variables", {{"variables", {{"t2_offset_z", 0.1}}}}}});
    actions = b.get_device_actions();
    CHECK(info_text(find_action(actions, "tool_offset", 1)) == "X 0.120  Y -0.045  Z 0.030 mm");
    CHECK(info_text(find_action(actions, "tool_offset", 2)) == "X -  Y -  Z 0.100 mm");
    CHECK(info_text(find_action(actions, "global_z_offset")) == "-0.050 mm");
}

namespace {

/// An INDX backend sending through a recording API, so the rpc's own answer
/// and timeout are what the test drives.
class RecordingIndx : public AmsBackendIndx {
  public:
    RecordingIndx(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
        : AmsBackendIndx(api, client) {
        running_ = true;
    }
    ~RecordingIndx() override {
        helix::ui::UpdateQueue::instance().drain();
    }
    void feed(const json& status) {
        handle_status_update(
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
    }

    bool paused = false;

  protected:
    [[nodiscard]] double nozzle_target_c() const override {
        return 0.0;
    }
    [[nodiscard]] bool print_paused() const override {
        return paused;
    }
};

} // namespace

TEST_CASE_METHOD(IndxFixture, "INDX device: a calibration reports when it ends",
                 "[ams][indx][device]") {
    enum class Printer { Answers, TimesOut, Drops, Refuses };
    struct Row {
        const char* action;
        const char* command;
        Printer printer;
        bool hold_ack;
    };
    const Row row =
        GENERATE_COPY(Row{"calibrate_heater", "INDX_CALIBRATE", Printer::Answers, true},
                      Row{"calibrate_heater", "INDX_CALIBRATE", Printer::TimesOut, false},
                      // A dropped connection reads as no answer, not a failure.
                      Row{"calibrate_heater", "INDX_CALIBRATE", Printer::Drops, false},
                      Row{"calibrate_fan", "INDX_FAN_CALIBRATE", Printer::Refuses, false},
                      Row{"cycle_all", "TC_CYCLE_ALL", Printer::Answers, false});
    CAPTURE(row.action, static_cast<int>(row.printer));
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    test::GcodeRecordingApi api{client, state};
    RecordingIndx b{&api, &client};
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b.feed(active(1));
    api.hold_acks = row.hold_ack;
    if (row.printer == Printer::TimesOut) {
        api.time_out = {row.command};
    } else if (row.printer == Printer::Drops) {
        api.connection_lost = {row.command};
    } else if (row.printer == Printer::Refuses) {
        api.fail = {row.command};
    }

    int calls = 0;
    AmsError last;
    REQUIRE(b.run_device_action(row.action, {}, [&](const AmsError& r) {
                 ++calls;
                 last = r;
             }).success());
    CHECK(api.sent == std::vector<std::string>{row.command});
    helix::ui::UpdateQueue::instance().drain();
    if (row.hold_ack) {
        CHECK(api.timeouts == std::vector<uint32_t>{indx::kCalibrationTimeoutMs});
        CHECK(calls == 0);
        api.ack_held();
        helix::ui::UpdateQueue::instance().drain();
    }
    CHECK(calls == 1);
    CHECK(last.success() == (row.printer == Printer::Answers));
    CHECK((last.result == AmsResult::TIMEOUT) ==
          (row.printer == Printer::TimesOut || row.printer == Printer::Drops));
}

// A custom CHANGE_TOOL may refuse (one that never homes inside a change). The
// change is sent as is, and the refusal reaches the user whole: its last words
// say what to do. Real MoonrakerAPI, mock client and GcodeErrorRouter.
TEST_CASE_METHOD(LVGLTestFixture, "INDX: a CHANGE_TOOL refusal reaches the user in full",
                 "[ams][indx][toolchange][errors]") {
    const std::string refusal = "CHANGE_TOOL refused: XYZ is not homed. Inspect the printer and "
                                "run G28 deliberately before changing tools.";
    rpc_error_correlation::clear_for_test();
    fault_surface_correlation::clear_for_test();
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    state.init_subjects(false);
    state.set_klippy_state_sync(KlippyState::READY);
    client.connect("ws://mock/websocket", []() {}, []() {});
    MoonrakerAPI api{client, state};
    {
        RecordingIndx b{&api, &client};
        b.set_discovery(discover(indx_objects()));
        b.feed(active(0));
        helix::ui::RecoveryModalPresenter presenter(&api);
        GcodeErrorRouter router(&api, &client, presenter);
        std::vector<std::string> errors;
        helix::ui::set_test_notification_error_hook(
            [&errors](const std::string& m) { errors.push_back(m); });

        // Klipper's order: the `!!` copy reaches the console, then the rpc fails.
        client.force_next_gcode_console_reply("T1", "!! " + refusal);
        client.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR, refusal, "T1");
        REQUIRE(b.change_tool(1).success());
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(400);
        helix::ui::UpdateQueue::instance().drain();

        CHECK(errors == std::vector<std::string>{refusal});
        helix::ui::set_test_notification_error_hook(nullptr);
    }
    client.stop_temperature_simulation();
    client.disconnect();
    MacroParamCache::instance().clear();
    rpc_error_correlation::clear_for_test();
    fault_surface_correlation::clear_for_test();
}

// Batch Load

namespace {

/// A registered INDX on a recording API with 4 tools, presets for PLA and
/// PETG, PLA on slot 0 and PETG on slot 2.
struct BatchRig {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    test::GcodeRecordingApi api{client, state};
    test::RegisteredBackend<RecordingIndx> harness{&api, &client};
    RecordingIndx& b = *harness;

    explicit BatchRig(const json& objects) {
        b.set_discovery(discover(objects));
        b.feed(json{{"save_variables", {{"variables", {{"active_tool", -1}}}}},
                    {"gcode_macro LOAD_FILAMENT",
                     {{"filament_presets",
                       {{"PLA", {{"temp", 210}, {"density", 1.24}, {"hc", 1.8}}},
                        {"PETG", {{"temp", 240}, {"density", 1.27}, {"hc", 1.3}}}}}}}});
        set_material(0, "PLA");
        set_material(2, "PETG");
    }
    void set_material(int slot, const char* material) {
        SlotInfo info = b.get_slot_info(slot);
        info.material = material;
        REQUIRE(test::apply_edit(b, slot, info).success());
    }
};

} // namespace

TEST_CASE_METHOD(IndxFixture, "INDX batch: one LOAD_FILAMENT per tool, in order",
                 "[ams][indx][batch]") {
    BatchRig rig(indx_objects());
    CHECK(rig.b.max_heads_per_filament_op() == 4);
    REQUIRE(rig.b.load_filament_batch({2, 0}).success());
    REQUIRE(rig.api.sent.size() == 1);
    CHECK(rig.api.sent[0] == "LOAD_FILAMENT TOOL=2 TYPE=PETG\nLOAD_FILAMENT TOOL=0 TYPE=PLA");
    CHECK(rig.api.timeouts[0] == 2 * IMoonrakerAPI::kAmsOperationTimeoutMs);
}

TEST_CASE_METHOD(IndxFixture, "INDX batch: one ineligible tool refuses the whole batch",
                 "[ams][indx][batch]") {
    BatchRig rig(indx_objects());
    rig.b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", json::array({3})}}}});
    const AmsError no_heat = rig.b.load_filament_batch({0, 3});
    CHECK_FALSE(no_heat.success());
    CHECK_THAT(no_heat.user_msg, Catch::Matchers::ContainsSubstring("no hotend"));
    CHECK(rig.api.sent.empty());

    rig.b.feed(json{{"save_variables", {{"variables", {{"seat_suspect", 1}}}}}});
    CHECK_FALSE(rig.b.load_filament_batch({0}).success());
    CHECK(rig.api.sent.empty());

    rig.b.feed(
        json{{"save_variables", {{"variables", {{"seat_suspect", -1}, {"active_tool", 1}}}}}});
    rig.b.paused = true;
    const AmsError docked = rig.b.load_filament_batch({1, 2});
    CHECK_FALSE(docked.success());
    CHECK_THAT(docked.user_msg, Catch::Matchers::ContainsSubstring("different nozzle"));
    CHECK(rig.api.sent.empty());
    REQUIRE(rig.b.load_filament_batch({1}).success());
    REQUIRE(rig.api.sent.size() == 1);
    CHECK(rig.api.sent[0].rfind("LOAD_FILAMENT TOOL=1 ", 0) == 0);
}

TEST_CASE_METHOD(IndxFixture, "INDX batch: unload is not a batch", "[ams][indx][batch]") {
    BatchRig rig(indx_objects());
    CHECK_FALSE(rig.b.unload_filament_batch({0}).success());
    CHECK(rig.api.sent.empty());
}

TEST_CASE_METHOD(IndxFixture, "INDX batch: no LOAD_FILAMENT, no batch", "[ams][indx][batch]") {
    IndxHelper b;
    b.set_discovery(discover(without(indx_objects(), "gcode_macro LOAD_FILAMENT")));
    CHECK(b.max_heads_per_filament_op() == 1);
}

// Heater-model follow-up after a material edit

namespace {

const json kPresetFrame = {{"gcode_macro LOAD_FILAMENT",
                            {{"filament_presets",
                              {{"PLA", {{"temp", 210}, {"density", 1.24}, {"hc", 1.8}}},
                               {"PETG", {{"temp", 240}, {"density", 1.27}, {"hc", 1.3}}},
                               {"ABS", {{"temp", 250}, {"density", 1.04}, {"hc", 1.4}}}}}}}};

SlotInfo with_material(const char* material) {
    SlotInfo s;
    s.material = material;
    return s;
}

} // namespace

TEST_CASE_METHOD(IndxFixture,
                 "INDX follow-up: a new preset material on the mounted tool offers the model",
                 "[ams][indx][follow_up]") {
    struct Row {
        bool macros;
        int mounted;
        const char* before;
        const char* after;
        int tool;
        bool offered;
    };
    const Row row =
        GENERATE(Row{true, 1, "PLA", "PETG", 1, true}, Row{true, 1, "PLA", "PLA", 1, false},
                 Row{true, 1, "PLA", "pla", 1, false}, Row{true, 1, "PLA", "Mystery", 1, false},
                 Row{true, 1, "PLA", "ABS", 2, false}, // another tool is mounted
                 Row{true, 3, "PLA", "ABS", 3, false}, // no hotend
                 Row{true, -1, "PLA", "ABS", 2, true}, Row{true, -1, "PLA", "ABS", 3, false},
                 Row{false, 1, "PLA", "PETG", 1, false});
    CAPTURE(row.macros, row.mounted, row.after, row.tool);
    IndxHelper b;
    b.set_discovery(discover(row.macros ? indx_objects(4, kPhase3Macros) : indx_objects()));
    b.feed(kPresetFrame);
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", json::array({3})}}}});
    b.feed(active(row.mounted));

    const auto offer =
        b.edit_follow_up(row.tool, with_material(row.before), with_material(row.after));
    CHECK(offer.has_value() == row.offered);
    CHECK(b.sent().empty());
    if (offer && row.mounted == row.tool) {
        CHECK_THAT(offer->message, Catch::Matchers::ContainsSubstring("PETG"));
        CHECK_THAT(offer->message, Catch::Matchers::ContainsSubstring("1.27"));
        CHECK_FALSE(offer->title.empty());
        CHECK_FALSE(offer->confirm_label.empty());
        REQUIRE(b.run_edit_follow_up(1, with_material("PLA"), with_material("PETG")).success());
        CHECK(b.sent() == std::vector<std::string>{
                              "SET_TOOL_FILAMENT TOOL=1 DENSITY=1.270 HEAT_CAPACITY=1.300"});
    }
}

TEST_CASE_METHOD(IndxFixture, "INDX follow-up: the confirm re-checks the head before sending",
                 "[ams][indx][follow_up]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b.feed(kPresetFrame);
    b.feed(active(1));
    REQUIRE(b.edit_follow_up(1, with_material("PLA"), with_material("PETG")).has_value());

    // A console CHANGE_TOOL while the dialog is up: T3 now owns the live model.
    b.feed(active(3));
    CHECK_FALSE(b.run_edit_follow_up(1, with_material("PLA"), with_material("PETG")).success());
    CHECK(b.sent().empty());

    b.feed(active(1));
    b.feed(json{{"gcode_macro TOOL_POSITIONS", {{"no_heat_tools", json::array({1})}}}});
    CHECK_FALSE(b.run_edit_follow_up(1, with_material("PLA"), with_material("PETG")).success());
    CHECK_FALSE(b.run_edit_follow_up(1, with_material("PETG"), with_material("PETG")).success());
    CHECK(b.sent().empty());
}

namespace {

struct PrintingIndxFixture : public LVGLTestFixture {
    PrintingIndxFixture() {
        state.init_subjects(false);
    }
    ~PrintingIndxFixture() override {
        MacroParamCache::instance().clear();
    }
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
};

} // namespace

TEST_CASE_METHOD(PrintingIndxFixture, "INDX follow-up: refused while printing",
                 "[ams][indx][follow_up]") {
    test::GcodeRecordingApi api{client, state};
    RecordingIndx b{&api, &client};
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b.feed(kPresetFrame);
    b.feed(active(1));
    REQUIRE(b.edit_follow_up(1, with_material("PLA"), with_material("PETG")).has_value());

    helix::test::set_wire_state(state, helix::PrintJobState::PRINTING);
    CHECK_FALSE(b.edit_follow_up(1, with_material("PLA"), with_material("PETG")).has_value());
    CHECK_FALSE(b.run_edit_follow_up(1, with_material("PLA"), with_material("PETG")).success());
    helix::test::set_wire_state(state, helix::PrintJobState::PAUSED);
    CHECK_FALSE(b.run_edit_follow_up(1, with_material("PLA"), with_material("PETG")).success());
    CHECK(api.sent.empty());
}

TEST_CASE_METHOD(IndxFixture, "INDX device: a tracked run holds the backend busy until it ends",
                 "[ams][indx][device]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    test::GcodeRecordingApi api{client, state};
    RecordingIndx b{&api, &client};
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b.feed(active(1));
    api.hold_acks = true;

    int calls = 0;
    REQUIRE(b.run_device_action("calibrate_heater", {}, [&calls](const AmsError&) {
                 ++calls;
             }).success());
    CHECK(b.device_action_running());

    CHECK_FALSE(b.load_filament(1).success());
    CHECK_FALSE(b.change_tool(2).success());
    CHECK_FALSE(b.execute_device_action("seat_by_hand", std::any(2)).success());
    CHECK_FALSE(b.run_device_action("cycle_all", {}, [](const AmsError&) {}).success());
    auto actions = b.get_device_actions();
    for (const char* id : {"calibrate_heater", "calibrate_fan", "cycle_all", "seat_by_hand"}) {
        INFO(id);
        const auto* a = find_action(actions, id);
        REQUIRE(a != nullptr);
        CHECK_FALSE(a->enabled);
    }
    // Not machine motion: the speed mode still sets.
    CHECK(b.execute_device_action("speed_mode", std::string("Sport")).success());
    CHECK(api.sent == std::vector<std::string>{"INDX_CALIBRATE", "MODE_SPORT"});

    api.ack_held();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(calls == 1);
    CHECK_FALSE(b.device_action_running());
    actions = b.get_device_actions();
    CHECK(find_action(actions, "cycle_all")->enabled);
    api.hold_acks = false;
    CHECK(b.change_tool(2).success());
}

TEST_CASE_METHOD(IndxFixture, "INDX recovery: a half-seated tool holds the ERROR action",
                 "[ams][indx][recovery]") {
    IndxHelper b;
    b.set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b.feed(active(0));
    CHECK(b.get_current_action() == AmsAction::IDLE);
    REQUIRE(b.change_tool(2).success());
    REQUIRE(b.get_current_action() == AmsAction::SELECTING);

    // The fault lands while the change is in flight.
    b.feed(json{{"save_variables", {{"variables", {{"seat_suspect", 2}}}}}});
    CHECK(b.get_current_action() == AmsAction::ERROR);
    CHECK_THAT(b.get_system_info().operation_detail,
               Catch::Matchers::ContainsSubstring("half seated"));

    // The change ends and the fault stays the machine's answer: the frame says
    // the tool is mounted, the macro's reply is refused, Klipper restarts.
    b.feed(json{{"save_variables", {{"variables", {{"active_tool", 2}, {"seat_suspect", 2}}}}}});
    CHECK(b.get_current_action() == AmsAction::ERROR);
    b.reject_last_send(MoonrakerErrorType::JSON_RPC_ERROR, "swap failed");
    CHECK(b.get_current_action() == AmsAction::ERROR);
    b.on_klipper_restarted();
    CHECK(b.get_current_action() == AmsAction::ERROR);

    b.feed(json{{"save_variables", {{"variables", {{"seat_suspect", -1}}}}}});
    CHECK(b.get_current_action() == AmsAction::IDLE);
}

TEST_CASE_METHOD(LVGLUITestFixture, "INDX recovery: the error bridge presents the seat fault",
                 "[ams][indx][recovery]") {
    IndxFixture cache_reset;
    const json fault = {{"save_variables", {{"variables", {{"seat_suspect", 2}}}}}};
    const json cleared = {{"save_variables", {{"variables", {{"seat_suspect", -1}}}}}};

    // Without the macros the fault shows with no button.
    IndxHelper bare;
    bare.set_discovery(discover(indx_objects()));
    bare.feed(fault);
    REQUIRE(bare.current_error().has_value());
    CHECK(bare.current_error()->recovery_actions.empty());

    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto owned = std::make_unique<IndxHelper>();
    IndxHelper* b = owned.get();
    ams.set_backend(std::move(owned));
    b->set_discovery(discover(indx_objects(4, kPhase3Macros)));
    b->feed(active(0));
    helix::ui::UpdateQueue::instance().drain();

    helix::ui::RecoveryModalPresenter presenter(nullptr);
    helix::AmsErrorBridge bridge(presenter);
    bridge.start();

    b->feed(fault);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    REQUIRE(presenter.is_visible());
    const auto& actions = RecoveryModalPresenterTestAccess::active_actions(presenter);
    REQUIRE(actions.size() == 2);
    const auto& seat = actions[0];
    const auto& remove = actions[1];
    CHECK(seat.gcode == "MANUAL_TOOL_SEAT TOOL=2");
    CHECK(remove.gcode == "MANUAL_TOOL_REMOVE");
    CHECK(seat.confirm_message == indx::seat_confirm_message(2));
    CHECK(remove.confirm_message == indx::remove_confirm_message(2));
    CHECK_THAT(seat.confirm_message, Catch::Matchers::ContainsSubstring("Tool 3 (T2)"));
    CHECK_THAT(remove.confirm_message, Catch::Matchers::ContainsSubstring("Tool 3 (T2)"));
    CHECK(seat.style == "primary");
    CHECK(remove.style == "danger");

    b->feed(cleared);
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    CHECK_FALSE(presenter.is_visible());
    CHECK_FALSE(b->current_error().has_value());

    ams.set_backend(nullptr);
}

// Lane truth: T<n>.spool_id is the firmware's link for the tool.

TEST_CASE_METHOD(IndxFixture, "INDX lane truth: a link is written to the tool's spool_id variable",
                 "[ams][indx][lane_truth]") {
    test::RegisteredBackend<IndxHelper> harness;
    IndxHelper& b = *harness;
    b.set_discovery(discover(indx_objects()));
    b.feed(json{{"gcode_macro T0", {{"spool_id", 7}}}});
    REQUIRE(b.get_slot_info(0).spoolman_id == 7);

    SlotInfo linked = b.get_slot_info(0);
    linked.spoolman_id = 42;
    test::edit_slot_as_user(b, 0, linked);
    REQUIRE_FALSE(b.sent().empty());
    CHECK(b.sent().back() == "SET_GCODE_VARIABLE MACRO=T0 VARIABLE=spool_id VALUE=42\n"
                             "SAVE_VARIABLE VARIABLE=t0__spool_id VALUE=42");
    CHECK(b.get_slot_info(0).spoolman_id == 42);

    // The echo ends the edit; a macro or another client changing the
    // variable afterwards is what the lane shows.
    b.feed(json{{"gcode_macro T0", {{"spool_id", 42}}}});
    CHECK_FALSE(helix::ams::lane_sources(b.lane_id(0)).pending.has_value());
    b.feed(json{{"gcode_macro T0", {{"spool_id", 9}}}});
    CHECK(b.get_slot_info(0).spoolman_id == 9);

    SECTION("an unlink writes None, as Mainsail's spool dialog reads it") {
        SlotInfo unlinked = b.get_slot_info(0);
        unlinked.spoolman_id = 0;
        test::edit_slot_as_user(b, 0, unlinked);
        CHECK(b.sent().back() == "SET_GCODE_VARIABLE MACRO=T0 VARIABLE=spool_id VALUE=None\n"
                                 "SAVE_VARIABLE VARIABLE=t0__spool_id VALUE=None");
    }
}

TEST_CASE_METHOD(IndxFixture, "INDX lane truth: None, 0 and a negative spool_id all mean no spool",
                 "[ams][indx][lane_truth]") {
    test::RegisteredBackend<IndxHelper> harness;
    IndxHelper& b = *harness;
    b.set_discovery(discover(indx_objects()));
    const json unlinked = GENERATE(json(nullptr), json(0), json(-1));
    b.feed(json{{"gcode_macro T0", {{"spool_id", 7}}}});
    REQUIRE(b.get_slot_info(0).spoolman_id == 7);
    const auto variable_writes = [&b] {
        return std::count_if(b.sent().begin(), b.sent().end(), [](const std::string& g) {
            return g.find("SET_GCODE_VARIABLE") != std::string::npos;
        });
    };

    // A tool with no spool_id variable gets no write, and neither does a material edit.
    SlotInfo linked = b.get_slot_info(1);
    linked.spoolman_id = 42;
    test::edit_slot_as_user(b, 1, linked);
    SlotInfo petg = b.get_slot_info(0);
    petg.material = "PETG";
    test::edit_slot_as_user(b, 0, petg);
    CHECK(variable_writes() == 0);

    b.feed(json{{"gcode_macro T0", {{"spool_id", unlinked}}}});
    CHECK(b.get_slot_info(0).spoolman_id == 0);
    SlotInfo unlink = b.get_slot_info(0);
    unlink.spoolman_id = 0;
    unlink.material = "ABS";
    test::edit_slot_as_user(b, 0, unlink);
    CHECK(variable_writes() == 0);
}
