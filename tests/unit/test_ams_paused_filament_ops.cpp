// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_paused_filament_ops.cpp
 * @brief The backend's print gate on filament ops that move the toolhead.
 *
 *   state              | self-homes (AD5X) | does not (AFC, Happy Hare, QIDI, U1)
 *   -------------------+-------------------+-------------------------------------
 *   PRINTING/PREPARING | refuse            | refuse
 *   PAUSED             | refuse            | allow
 *
 * A paused runout is recovered by swapping filament, so only a backend whose op homes by itself
 * (AD5X's `_IFS_REMOVE_CURRENT_PRUTOK` runs a buried `_G28` onto the part) refuses it there.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "printer_print_state.h"
#include "test_helpers/backend_harness.h"
// AD5X IFS is feature-gated (mk/cross.mk).
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_error.h"
#include "filament_op_execute.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "print_start_phase.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/afc_test_access.h"
#include "test_helpers/snapmaker_test_access.h"
#include "toolchanger_addon.h"
#if HELIX_HAS_IFS
#include "test_helpers/ad5x_ifs_test_access.h"
#endif

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::AmsError;
using helix::AmsErrorHelper;
using helix::AmsResult;

namespace {

/// Raises running_ so check_preconditions() reaches the print gate, reaches the protected
/// refuse_if_printing(), and captures the G-code, so a refusal is checked for leaking a send.
template <typename Backend> class PausedGateDouble : public Backend {
  public:
    PausedGateDouble(MoonrakerAPI* api, helix::MoonrakerClient* client) : Backend(api, client) {
        this->running_.store(true);
    }
    AmsError call_refuse_if_printing() const {
        return this->refuse_if_printing();
    }
    AmsError call_refuse_load_if_printing() const {
        return this->refuse_load_if_printing();
    }
    /// The running flag this double raises stands in for a subscription; a case
    /// that drives frames needs the real one.
    void subscribe() {
        this->running_.store(false);
        REQUIRE(this->start().success());
    }

    std::vector<std::string> dispatched;

    AmsError execute_gcode(const std::string& gcode) override {
        dispatched.push_back(gcode);
        return AmsErrorHelper::success();
    }
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()>,
                           helix::SharedCallback<void(const MoonrakerError&)>, bool) override {
        dispatched.push_back(gcode);
        return AmsErrorHelper::success();
    }
};

struct PausedGateFixture : public LVGLTestFixture {
    PausedGateFixture() : mock_client(MoonrakerClientMock::PrinterType::VORON_24) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(mock_client, state);
    }

    void set_print_state(helix::PrintJobState s) {
        helix::test::set_wire_state(state, s);
    }

    void set_homed_axes(const char* axes) {
        state.update_from_status({{"toolhead", {{"homed_axes", axes}}}});
    }

    /// A host-side pre-print block: the wire still reads standby.
    void set_preprint_phase(helix::PrintStartPhase phase) {
        state.print_state().set_print_start_state(phase, "", 0);
        helix::ui::UpdateQueue::instance().drain();
    }

    template <typename Backend> std::unique_ptr<PausedGateDouble<Backend>> make() {
        return std::make_unique<PausedGateDouble<Backend>>(api.get(), &mock_client);
    }

    MoonrakerClientMock mock_client;
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
};

} // namespace

TEST_CASE_METHOD(PausedGateFixture, "PRINTING refuses toolhead-motion ops on every backend",
                 "[ams][safety][paused]") {
    set_print_state(helix::PrintJobState::PRINTING);

    const AmsError err = make<helix::AmsBackendAfc>()->check_preconditions(true);
    CHECK(err.result == AmsResult::WRONG_STATE);
    CHECK(err.user_msg == "Cannot run filament operation while printing");
    // AFC can do the op paused, so the copy names pausing instead of giving up the print.
    CHECK(err.suggestion.find("Pause the print") != std::string::npos);

    CHECK_FALSE(make<helix::AmsBackendHappyHare>()->check_preconditions(true).success());
    // QIDI's ops skip the running_/busy gate and call refuse_if_printing() themselves.
    CHECK_FALSE(make<helix::AmsBackendQidi>()->call_refuse_if_printing().success());
#if HELIX_HAS_IFS
    const AmsError ad5x = make<helix::AmsBackendAd5xIfs>()->check_preconditions(true);
    CHECK_FALSE(ad5x.success());
    CHECK(ad5x.suggestion.find("Finish or cancel") != std::string::npos);
    CHECK(ad5x.suggestion.find("Pause the print") == std::string::npos);
#endif // HELIX_HAS_IFS
}

#if HELIX_HAS_IFS
TEST_CASE_METHOD(PausedGateFixture, "PAUSED still refuses on AD5X — the buried _G28 would collide",
                 "[ams][safety][paused]") {
    set_print_state(helix::PrintJobState::PAUSED);
    auto backend = make<helix::AmsBackendAd5xIfs>();

    AmsError err = backend->check_preconditions(/*requires_toolhead_motion=*/true);
    REQUIRE_FALSE(err.success());
    CHECK(err.result == AmsResult::WRONG_STATE);
    CHECK(err.user_msg == "Can't move filament while the print is paused");

    // Both routes named work on an AD5X: feed past the toolhead sensor by hand, or cancel.
    CHECK(err.suggestion.find("Resume") != std::string::npos);
    CHECK(err.suggestion.find("cancel") != std::string::npos);
    // "while printing" on a paused job reads as a bug.
    CHECK(err.user_msg.find("printing") == std::string::npos);

    // Blocking no-motion ops would strand filament the user could eject.
    CHECK(backend->check_preconditions(/*requires_toolhead_motion=*/false).success());
}
#endif // HELIX_HAS_IFS

TEST_CASE("print_blocks_filament_load: the paused cell follows the homed toolhead",
          "[ams][safety][paused][ad5x]") {
    using helix::print_blocks_filament_load;
    // Self-homing, home skipped once homed (zMod's conditional _G28).
    CHECK_FALSE(print_blocks_filament_load(PrintState::Paused, true, true, /*homed=*/true, false));
    CHECK(print_blocks_filament_load(PrintState::Paused, true, true, /*homed=*/false, false));
    // A home that always runs never lets a paused job load, homed or not.
    CHECK(print_blocks_filament_load(PrintState::Paused, true, false, true, false));
    // Printing and preparing refuse whatever the toolhead says.
    CHECK(print_blocks_filament_load(PrintState::Printing, true, true, true, false));
    CHECK(print_blocks_filament_load(PrintState::Preparing, true, true, true, false));
    CHECK(print_blocks_filament_load(PrintState::Printing, false, false, true, false));
    // Idle is unchanged.
    CHECK_FALSE(print_blocks_filament_load(PrintState::Idle, true, true, false, false));
    // A backend that never self-homes loads while paused, homed or not.
    CHECK_FALSE(print_blocks_filament_load(PrintState::Paused, false, false, false, false));
    // A load that unloads the toolhead first is an unload: paused and homed,
    // a self-homing backend still refuses it; one that never homes allows it.
    CHECK(print_blocks_filament_load(PrintState::Paused, true, true, true, /*unloads=*/true));
    CHECK_FALSE(print_blocks_filament_load(PrintState::Paused, false, false, true, true));
    CHECK_FALSE(print_blocks_filament_load(PrintState::Idle, true, true, true, true));
}

#if HELIX_HAS_IFS
TEST_CASE_METHOD(PausedGateFixture, "a paused AD5X loads only on a homed toolhead",
                 "[ams][safety][paused][ad5x]") {
    auto backend = make<helix::AmsBackendAd5xIfs>();
    REQUIRE(backend->self_home_skipped_when_homed());
    auto seat_other_lane = [&](bool present) {
        helix::Ad5xIfsTestAccess::set_seated_chan(*backend, 2);
        helix::Ad5xIfsTestAccess::set_head_switch(*backend, /*seen=*/true, present);
    };

    SECTION("paused + homed: the load goes through, everything else still refuses") {
        set_print_state(helix::PrintJobState::PAUSED);
        set_homed_axes("xyz");
        CHECK(backend->call_refuse_load_if_printing().success());
        CHECK(backend->unload_filament(0).user_msg ==
              "Can't move filament while the print is paused");
        // The load reaches the firmware macro, and homes nothing on the way.
        CHECK(backend->load_filament(0).success());
        REQUIRE_FALSE(backend->dispatched.empty());
        CHECK(backend->dispatched.front() == "INSERT_PRUTOK_IFS PRUTOK=1");
        CHECK(
            std::none_of(backend->dispatched.begin(), backend->dispatched.end(),
                         [](const std::string& g) { return g.find("G28") != std::string::npos; }));
        CHECK_FALSE(backend->call_refuse_if_printing().success());
        CHECK_FALSE(backend->check_preconditions(/*requires_toolhead_motion=*/true).success());
    }
    SECTION("paused + homed + another lane seated: the load would unload it, so refuse") {
        set_print_state(helix::PrintJobState::PAUSED);
        set_homed_axes("xyz");
        seat_other_lane(/*present=*/true);
        REQUIRE(backend->load_unloads_toolhead_now());
        AmsError err = backend->load_filament(0);
        REQUIRE_FALSE(err.success());
        CHECK(err.user_msg == "Can't move filament while the print is paused");
        CHECK(backend->dispatched.empty());
        // Every Load surface asks the same question.
        CHECK(helix::ui::print_blocks_load_now(backend.get(), state));
    }
    SECTION("paused + homed + head switch empty: the load unloads nothing, so it goes through") {
        set_print_state(helix::PrintJobState::PAUSED);
        set_homed_axes("xyz");
        seat_other_lane(/*present=*/false);
        REQUIRE_FALSE(backend->load_unloads_toolhead_now());
        CHECK(backend->call_refuse_load_if_printing().success());
        CHECK_FALSE(helix::ui::print_blocks_load_now(backend.get(), state));
    }
    SECTION("paused + empty head: the head view's Load follows the homed toolhead") {
        set_print_state(helix::PrintJobState::PAUSED);
        helix::Ad5xIfsTestAccess::set_head_switch(*backend, /*seen=*/true, /*present=*/false);
        REQUIRE_FALSE(backend->load_unloads_toolhead_now());

        set_homed_axes("xyz");
        auto view = helix::ui::read_filament_head_view(backend.get(), state);
        REQUIRE_FALSE(view.heads.empty());
        REQUIRE(view.heads[0].ops.load == helix::FilamentOpSupport::Automatic);
        CHECK(view.print_blocks_op);
        CHECK(view.print_blocks_load == std::optional<bool>(false));
        CHECK(helix::ui::decide_slot_actions(view, 0).load.enabled);
        // Unload still answers to the paused refusal.
        CHECK_FALSE(helix::ui::decide_slot_actions(view, 0).unload.enabled);

        set_homed_axes("xy");
        view = helix::ui::read_filament_head_view(backend.get(), state);
        CHECK(view.print_blocks_load == std::optional<bool>(true));
        CHECK_FALSE(helix::ui::decide_slot_actions(view, 0).load.enabled);
    }
    SECTION("paused + homed on the standalone module: IFS_LOAD keeps the paused refusal") {
        set_print_state(helix::PrintJobState::PAUSED);
        set_homed_axes("xyz");
        helix::Ad5xIfsTestAccess::set_module_live(*backend, true);
        REQUIRE_FALSE(backend->load_unloads_toolhead_now());
        AmsError err = backend->load_filament(0);
        REQUIRE_FALSE(err.success());
        CHECK(err.user_msg == "Can't move filament while the print is paused");
        CHECK(backend->dispatched.empty());
    }
    SECTION("paused + not fully homed: the buried _G28 would fire, so refuse") {
        set_print_state(helix::PrintJobState::PAUSED);
        set_homed_axes("xy");
        AmsError err = backend->call_refuse_load_if_printing();
        REQUIRE_FALSE(err.success());
        CHECK(err.user_msg == "Can't move filament while the print is paused");
    }
}
#endif // HELIX_HAS_IFS

TEST_CASE_METHOD(PausedGateFixture,
                 "PAUSED allows toolhead-motion ops when the backend never homes",
                 "[ams][safety][paused]") {
    set_print_state(helix::PrintJobState::PAUSED);

    SECTION("AFC — the reported BoxTurtle unload") {
        // A paused job is homed, so ensure_homed_then() adds no G28.
        auto backend = make<helix::AmsBackendAfc>();
        CHECK(backend->check_preconditions(/*requires_toolhead_motion=*/true).success());
        CHECK(backend->call_refuse_if_printing().success());
    }

    SECTION("Happy Hare") {
        auto backend = make<helix::AmsBackendHappyHare>();
        CHECK(backend->check_preconditions(true).success());
    }

    SECTION("QIDI, via its direct refuse_if_printing() call site") {
        auto backend = make<helix::AmsBackendQidi>();
        CHECK(backend->call_refuse_if_printing().success());
    }
}

// WonderMaker ZR: LOAD_FILAMENT and UNLOAD_FILAMENT fetch a docked head, a tool change inside the
// op, so a paused job refuses them. The swap itself (T<n>) homes nothing and stays open.

namespace {

helix::PrinterDiscovery zr_with_mounting_load() {
    nlohmann::json objects = nlohmann::json::array(
        {"custom_hall", "save_variables", "extruder", "extruder1", "gcode_macro T0",
         "gcode_macro T1", "gcode_macro PARK_CURRENT_TOOL", "gcode_macro LOAD_FILAMENT",
         "gcode_macro UNLOAD_FILAMENT", "gcode_macro _ZR_LOAD_UNLOAD_MOUNTS_TOOL"});
    for (int i = 0; i < 2; ++i) {
        objects.push_back("filament_switch_sensor docked" + std::to_string(i));
        objects.push_back("filament_switch_sensor filament" + std::to_string(i));
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

} // namespace

TEST_CASE_METHOD(PausedGateFixture,
                 "a paused ZR swaps heads but refuses its head-mounting load and unload",
                 "[ams][safety][paused][toolchanger][wondermaker_zr]") {
    auto backend = make<helix::AmsBackendToolChanger>();
    backend->set_discovered_tools({"T0", "T1"});
    const auto hw = zr_with_mounting_load();
    backend->set_tool_commands(helix::toolchanger_addon::resolve_tool_commands(hw));
    backend->set_tool_sensor(helix::toolchanger_addon::resolve_tool_sensor(hw));
    backend->set_tool_feed(helix::toolchanger_addon::resolve_tool_feed(hw));
    REQUIRE(backend->filament_ops_mount_head());
    set_homed_axes("xyz"); // a paused job is homed
    set_print_state(helix::PrintJobState::PAUSED);
    mock_client.clear_gcode_script_history();
    // Every send path: the double's own capture and what reached Moonraker.
    auto sent = [&] {
        std::vector<std::string> all = backend->dispatched;
        const auto& wire = mock_client.gcode_script_history();
        all.insert(all.end(), wire.begin(), wire.end());
        return all;
    };

    SECTION("the swap is sent") {
        REQUIRE(backend->change_tool(1).success());
        CHECK(sent() == std::vector<std::string>{"T1"});
    }

    SECTION("load and unload are refused and send nothing") {
        for (const AmsError& err : {backend->load_filament(1), backend->load_filament_measured(1),
                                    backend->unload_filament(1)}) {
            REQUIRE_FALSE(err.success());
            CHECK(err.user_msg == "Can't move filament while the print is paused");
        }
        CHECK(sent().empty());
    }

    SECTION("a printing job refuses the swap") {
        set_print_state(helix::PrintJobState::PRINTING);
        CHECK_FALSE(backend->change_tool(1).success());
        CHECK(sent().empty());
    }
}

// Every U1 op drives the toolhead, and some UI paths reach the backend with no grayed button, so
// the refusal lives in the backend and must send nothing.

TEST_CASE_METHOD(PausedGateFixture, "Snapmaker refuses toolhead-motion filament ops while PRINTING",
                 "[ams][snapmaker][safety][paused]") {
    set_print_state(helix::PrintJobState::PRINTING);
    auto backend = make<helix::AmsBackendSnapmaker>();

    auto expect_refused = [&](AmsError err) {
        REQUIRE_FALSE(err.success());
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK(err.user_msg == "Cannot run filament operation while printing");
        // Snapmaker can do these paused, so the copy names pausing as the way out.
        CHECK(err.suggestion.find("Pause the print") != std::string::npos);
        CHECK(backend->dispatched.empty());
    };

    SECTION("load_filament") {
        expect_refused(backend->load_filament(2));
    }

    SECTION("unload_filament with an explicit slot") {
        expect_refused(backend->unload_filament(2));
    }

    SECTION("unload_filament with an unknown current slot — the INNER_FILAMENT_UNLOAD fallback") {
        // current_slot defaults to -1, which skips AUTO_FEEDING.
        expect_refused(backend->unload_filament(-1));
    }

    SECTION("change_tool") {
        expect_refused(backend->change_tool(1));
    }

    SECTION("select_slot — on the U1 a slot select IS a physical tool change") {
        expect_refused(backend->select_slot(1));
    }
}

TEST_CASE_METHOD(PausedGateFixture, "Snapmaker still allows filament ops while PAUSED",
                 "[ams][snapmaker][safety][paused]") {
    set_print_state(helix::PrintJobState::PAUSED);
    auto backend = make<helix::AmsBackendSnapmaker>();

    SECTION("load_filament") {
        REQUIRE(backend->load_filament(2).success());
        REQUIRE(backend->dispatched.size() == 1);
        CHECK(backend->dispatched[0] == "AUTO_FEEDING EXTRUDER=2 LOAD=1");
    }

    SECTION("unload_filament") {
        REQUIRE(backend->unload_filament(2).success());
        REQUIRE(backend->dispatched.size() == 1);
        CHECK(backend->dispatched[0] == "AUTO_FEEDING EXTRUDER=2 UNLOAD=1");
    }

    SECTION("unload_filament falls back to INNER_FILAMENT_UNLOAD") {
        REQUIRE(backend->unload_filament(-1).success());
        REQUIRE(backend->dispatched.size() == 1);
        CHECK(backend->dispatched[0] == "INNER_FILAMENT_UNLOAD");
    }

    SECTION("change_tool") {
        REQUIRE(backend->change_tool(1).success());
        REQUIRE(backend->dispatched.size() == 1);
        CHECK(backend->dispatched[0] == "T1");
    }

    SECTION("select_slot") {
        REQUIRE(backend->select_slot(3).success());
        REQUIRE(backend->dispatched.size() == 1);
        CHECK(backend->dispatched[0] == "T3");
    }
}

TEST_CASE_METHOD(PausedGateFixture, "inactive print states allow motion ops on every backend",
                 "[ams][safety][paused]") {
    auto afc = make<helix::AmsBackendAfc>();
    auto snap = make<helix::AmsBackendSnapmaker>();
#if HELIX_HAS_IFS
    auto ad5x = make<helix::AmsBackendAd5xIfs>();
#endif

    for (helix::PrintJobState s : {helix::PrintJobState::STANDBY, helix::PrintJobState::COMPLETE,
                                   helix::PrintJobState::CANCELLED, helix::PrintJobState::ERROR}) {
        set_print_state(s);
        CAPTURE(static_cast<int>(s));
        CHECK(afc->check_preconditions(/*requires_toolhead_motion=*/true).success());
#if HELIX_HAS_IFS
        CHECK(ad5x->check_preconditions(true).success());
#endif
        snap->dispatched.clear();
        CHECK(snap->load_filament(0).success());
        CHECK(snap->unload_filament(0).success());
        CHECK(snap->change_tool(0).success());
        CHECK(snap->select_slot(0).success());
        CHECK(snap->dispatched.size() == 4);
    }
}

// A host-side pre-print block (the K2's forced bed mesh) homes and probes while print_stats still
// reads standby, or the previous job's end state. Only the live phase tells it from idle.
TEST_CASE_METHOD(PausedGateFixture, "PREPARING refuses toolhead-motion ops until it is abandoned",
                 "[ams][safety][preparing]") {
    set_print_state(helix::PrintJobState::STANDBY);
    set_preprint_phase(helix::PrintStartPhase::BED_MESH);

    auto afc = make<helix::AmsBackendAfc>();
    CHECK_FALSE(afc->check_preconditions(/*requires_toolhead_motion=*/true).success());
    CHECK_FALSE(make<helix::AmsBackendSnapmaker>()->check_preconditions(true).success());
#if HELIX_HAS_IFS
    CHECK_FALSE(make<helix::AmsBackendAd5xIfs>()->check_preconditions(true).success());
#endif
    // Cold lane ops move no toolhead, and blocking them would strand filament.
    CHECK(afc->check_preconditions(/*requires_toolhead_motion=*/false).success());

    set_preprint_phase(helix::PrintStartPhase::IDLE);
    CHECK(afc->check_preconditions(true).success());

    set_print_state(helix::PrintJobState::COMPLETE);
    set_preprint_phase(helix::PrintStartPhase::HOMING);
    CHECK_FALSE(afc->check_preconditions(true).success());
}

// AFC's cmd_LANE_UNLOAD opens with `if is_printing(): ...; return`, and the G-code is still acked
// as success. is_printing() is `print_stats.state == "printing"`, so PAUSED reaches the firmware.
namespace helix {

/// Befriended in ams_backend_afc.h, for the private initialize_slots().
class AfcEjectPrintGateHelper : public AmsBackendAfc {
  public:
    AfcEjectPrintGateHelper(MoonrakerAPI* api, helix::MoonrakerClient* client)
        : AmsBackendAfc(api, client) {
        running_.store(true);
        AfcTestAccess::initialize_slots(*this, std::vector<std::string>{"lane1", "lane2"});
    }

    void dispatch_lane_unload(const std::string& lane_name) override {
        dispatched.push_back(lane_name);
        on_lane_unload_done();
    }

    std::vector<std::string> dispatched;
};
} // namespace helix

TEST_CASE_METHOD(PausedGateFixture, "AFC eject is refused while PRINTING, allowed while PAUSED",
                 "[ams][afc][eject][paused]") {
    helix::AfcEjectPrintGateHelper backend(api.get(), &mock_client);

    SECTION("PRINTING refuses, and dispatches nothing") {
        set_print_state(helix::PrintJobState::PRINTING);

        AmsError err = backend.eject_lane(0);

        REQUIRE_FALSE(err.success());
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK(err.user_msg == "Cannot run filament operation while printing");
        CHECK(backend.dispatched.empty());
    }

    SECTION("PAUSED still ejects — clearing a strand mid-pause is the point") {
        set_print_state(helix::PrintJobState::PAUSED);

        REQUIRE(backend.eject_lane(0).success());
        REQUIRE(backend.dispatched.size() == 1);
        CHECK(backend.dispatched[0] == "lane1");
    }

    SECTION("STANDBY ejects") {
        set_print_state(helix::PrintJobState::STANDBY);

        REQUIRE(backend.eject_lane(0).success());
        CHECK(backend.dispatched.size() == 1);
    }
}

TEST_CASE_METHOD(PausedGateFixture,
                 "AFC toolhead calibration is refused while a print holds the printer",
                 "[ams][afc][device_actions][paused]") {
    helix::AfcEjectPrintGateHelper backend(api.get(), &mock_client);
    const nlohmann::json help = {
        {"jsonrpc", "2.0"},
        {"result", {{"AFC_TOOLHEAD_CALIBRATION", "Open the toolhead variable calibration menu"}}}};
    REQUIRE(helix::AfcTestAccess::apply_gcode_help_response(backend, help));
    const auto actions = backend.get_device_actions();
    const auto it = std::find_if(actions.begin(), actions.end(),
                                 [](const auto& a) { return a.id == "toolhead_calibration"; });
    REQUIRE(it != actions.end());
    CHECK(it->moves_machine);

    auto sent_calibration = [&] {
        const auto& sent = mock_client.gcode_script_history();
        return std::any_of(sent.begin(), sent.end(), [](const std::string& g) {
            return g.find("AFC_TOOLHEAD_CALIBRATION") != std::string::npos;
        });
    };
    mock_client.clear_gcode_script_history();

    for (auto s : {helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED}) {
        set_print_state(s);
        const AmsError err = backend.execute_device_action("toolhead_calibration");
        CHECK(err.user_msg == "Printer is busy with a print");
        CHECK_FALSE(sent_calibration());
    }

    set_print_state(helix::PrintJobState::STANDBY);
    REQUIRE(backend.execute_device_action("toolhead_calibration").success());
    CHECK(sent_calibration());
}

TEST_CASE_METHOD(PausedGateFixture, "park_active_tool is refused while paused or printing",
                 "[ams][safety][paused][park]") {
    auto backend = make<helix::AmsBackendSnapmaker>();
    backend->subscribe();
    helix::test::fire_status(
        mock_client, nlohmann::json{{"toolhead", nlohmann::json{{"extruder", "extruder1"}}}});
    REQUIRE(backend->get_current_tool() == 1);

    SECTION("paused: refused although the backend allows other ops while paused") {
        set_print_state(helix::PrintJobState::PAUSED);
        CHECK(backend->change_tool(2).success());
        backend->dispatched.clear();

        CHECK_FALSE(backend->park_active_tool().success());
        CHECK(backend->dispatched.empty());
    }
    SECTION("printing: refused") {
        set_print_state(helix::PrintJobState::PRINTING);
        CHECK_FALSE(backend->park_active_tool().success());
        CHECK(backend->dispatched.empty());
    }
    SECTION("standby: parks") {
        set_print_state(helix::PrintJobState::STANDBY);
        REQUIRE(backend->park_active_tool().success());
        REQUIRE(backend->dispatched.size() == 1);
        CHECK(backend->dispatched[0] == "PARK_EXTRUDER");
    }
}
