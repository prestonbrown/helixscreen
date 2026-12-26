// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_context_menu.h"
#include "ui_ams_detail.h"
#include "ui_ams_slot.h"
#include "ui_spool_canvas.h"
#include "ui_update_queue.h"

#include "../fake_moonraker_client.h"
#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_slot_override_store_test_access.h"
#include "../test_helpers/force_bypass_controls_guard.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_cfs.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "config.h"
#include "filament_catalog.h"
#include "filament_database.h"
#include "filament_mapper.h"
#include "filament_op_dispatch.h"
#include "filament_slot_override.h"
#include "filament_slot_override_store.h"
#include "lane_resolver.h"
#include "lane_translation.h"
#include "macro_param_cache.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "preflight_validator.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "test_helpers/backend_user_edit.h"
#include "test_helpers/cfs_test_access.h"
#include "test_helpers/gcode_recording_api.h"
#include "test_helpers/print_state_test_drivers.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/seeded_override.h"
#include "ui/ams_drawing_utils.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <type_traits>
#include <unistd.h>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::printer;
using namespace helix;

using json = nlohmann::json;

namespace {

/// The backend's action with @p id. get_device_actions() builds a fresh vector
/// on every call, so the action comes back by value: a pointer into that vector
/// dangles as soon as the call's full-expression ends.
std::optional<DeviceAction> find_action(AmsBackendCfs& b, const char* id) {
    for (auto& a : b.get_device_actions()) {
        if (a.id == id) {
            return a;
        }
    }
    return std::nullopt;
}

} // namespace

// CfsTestAccess (friend shim for AmsBackendCfs) now lives in
// tests/test_helpers/cfs_test_access.h so test_ams_home_confirmation.cpp can
// share it instead of duplicating the class.

namespace {
// Per-test tmp cache dir — same idiom as test_ams_backend_snapmaker.cpp /
// test_ams_backend_ace.cpp.
struct CfsTmpCacheDir {
    std::filesystem::path path;
    explicit CfsTmpCacheDir(const std::string& suffix) {
        path = std::filesystem::temp_directory_path() /
               ("cfs_cache_" + suffix + "_" + std::to_string(::getpid()));
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~CfsTmpCacheDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Capturing backend subclass — records execute_gcode / dispatch_action_script
// without a live Moonraker connection. Defined here (above the TEST_CASEs that
// use it) so both the #968 selection/material tests and the later remap tests
// can share it.
class CfsRemapHelper : public AmsBackendCfs {
  public:
    CfsRemapHelper() : AmsBackendCfs(nullptr, nullptr) {}

    // Capture gcode instead of dispatching to a real Moonraker connection.
    AmsError execute_gcode(const std::string& gcode) override {
        captured.push_back(gcode);
        return AmsErrorHelper::success();
    }

    // The completion form (the Endless Spool switch) captures into the same list.
    // `reject` answers as Klipper does when a command raises: after the send.
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool /*silent*/) override {
        captured.push_back(gcode);
        if (reject) {
            if (on_error) {
                MoonrakerError err;
                err.type = MoonrakerErrorType::JSON_RPC_ERROR;
                err.message = "Unknown command";
                on_error(err);
            }
        } else if (on_complete) {
            on_complete();
        }
        return AmsErrorHelper::success();
    }

    bool reject = false;

    // Expose protected firmware-writeback helper for direct test calls.
    // push_slot_identity_to_firmware is protected (called from apply_user_edit
    // but not part of the public IAmsBackend surface).
    AmsError push(int slot, const std::string& material, const std::string& brand,
                  const std::string& catalog_id, uint32_t color_rgb) {
        SlotInfo info;
        info.material = material;
        info.brand = brand;
        info.catalog_id = catalog_id;
        info.color_rgb = color_rgb;
        return push_slot_identity_to_firmware(slot, info);
    }
    AmsError push_info(int slot, const SlotInfo& info) {
        return push_slot_identity_to_firmware(slot, info);
    }

    // Capture the assembled load/swap/unload script that change_tool /
    // load_filament / unload_filament hand to dispatch_action_script. Returns
    // success without touching a live Moonraker connection, so the WITH/WITHOUT-
    // material selection (#968 Phase 2) is observable from tests.
    AmsError dispatch_action_script(std::string gcode) override {
        dispatched.push_back(gcode);
        return AmsErrorHelper::success();
    }

    // Expose the protected started flag so change_tool's check_preconditions()
    // passes without a live subscription.
    void mark_running() {
        running_ = true;
    }

    std::vector<std::string> captured;
    std::vector<std::string> dispatched;
};

// K1-dialect variant of CfsRemapHelper. The macro_variant_ is normally latched
// in the ctor from PrinterDetector; this subclass forces K1 so change_tool
// selection tests exercise the BOX_* (not CR_BOX_*) builders.
class CfsK1RemapHelper : public CfsRemapHelper {
  public:
    CfsK1RemapHelper() {
        CfsTestAccess::set_macro_variant_k1(*this);
    }
};

// CfsRemapHelper's gcode capture plus a REAL PrinterState wired behind a mock
// api, so tests can drive the print lifecycle the insert-probe gate reads. The
// plain helper passes a null api, where the lifecycle reads as unknown and
// never holds the machine (mirroring the production null-api path).
// api_ is patched after the base ctor because PrinterState must outlive the
// backend and a base-class init list has nowhere to declare it.
class CfsLifecycleHelper : public CfsRemapHelper {
  public:
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;

    CfsLifecycleHelper() {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        api_ = api.get();
    }
};

// The calibration flows ack through the on_complete overloads (a macro's
// completion is their terminal signal), so the capture helper must intercept
// those too, firing on_complete inline where the real path defers it to the
// main thread. CfsLiveAckBackend below covers that queue hop.
class CfsCalibHelper : public CfsLifecycleHelper {
  public:
    CfsCalibHelper() {
        CfsTestAccess::set_macro_variant_k1(*this);
        lv_subject_copy_string(state.motion_state().get_homed_axes_subject(), "xyz");
    }

    // Keep the 1-arg capture visible beside these overrides.
    using CfsRemapHelper::execute_gcode;

    AmsError execute_gcode(const std::string& gcode,
                           helix::SharedCallback<void()> on_complete) override {
        captured.push_back(gcode);
        if (hold.count(gcode)) {
            held.push_back(std::move(on_complete));
            return AmsErrorHelper::success();
        }
        if (on_complete) {
            on_complete();
        }
        return AmsErrorHelper::success();
    }

    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool) override {
        captured.push_back(gcode);
        if (fail.count(gcode)) {
            MoonrakerError err;
            err.type = MoonrakerErrorType::JSON_RPC_ERROR;
            err.message = "Macro error: " + gcode;
            if (on_error) {
                on_error(err);
            }
            return AmsErrorHelper::success();
        }
        if (hold.count(gcode)) {
            held.push_back(std::move(on_complete));
            return AmsErrorHelper::success();
        }
        if (on_complete) {
            on_complete();
        }
        return AmsErrorHelper::success();
    }

    /// Commands whose on_complete is captured unfired, so a test can advance
    /// the world (set a cancel flag, start a second flow) before releasing it.
    std::set<std::string> hold;
    /// Commands that answer on_error instead of on_complete, modelling the
    /// macro failing after the RPC acked.
    std::set<std::string> fail;
    std::vector<helix::SharedCallback<void()>> held;

    void release_held() {
        auto pending = std::move(held);
        held.clear();
        for (auto& cb : pending) {
            if (cb) {
                cb();
            }
        }
    }
};

// The failure legs hop through the queue, and the live backend needs one pass
// per answer; drain_all() repeats until the queue is empty.
void drain_calib_queue() {
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
}
} // namespace

// =============================================================================
// CFS bypass / external spool
// =============================================================================
//
// Two dialect answers, one per axis from FILAMENT_MANAGEMENT.md § CFS:
//  - Fork (community Kalico box.py): the firmware registers T<external_slot>
//    for the holder and BOX_UNLOAD's external branch ejects it, so bypass is
//    commanded with real gcode.
//  - Stock (K1 BOX_* / K2 CR_BOX_*): no Klipper-side command loads from the
//    holder (Creality's own UI drives the box over RS-485), so enabling is a
//    declaration confirmed by the toolhead filament sensor.

// Wrap a box object in the notify_status_update envelope. Defined with the
// status-parsing fixtures further down; forward-declared so the bypass tests
// above them can share it.
static json make_cfs_notification(const json& box_obj);
namespace {
json make_flat_fork_box();
} // namespace

TEST_CASE("CFS bypass: fork dialect commands the attended load", "[ams][cfs][bypass]") {
    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::set_flat_fork(backend, /*external_index=*/4);

    SECTION("enable dispatches T<external>") {
        auto err = backend.enable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        REQUIRE(backend.dispatched[0] == "T4");
    }

    SECTION("no external entry in the payload means no bypass") {
        CfsTestAccess::set_flat_fork(backend, /*external_index=*/-1);
        auto err = backend.enable_bypass();
        REQUIRE(err.result == AmsResult::NOT_SUPPORTED);
        REQUIRE(backend.dispatched.empty());
    }

    SECTION("disable while engaged dispatches BOX_UNLOAD") {
        // Engaged = firmware named the external entry in loaded_slot.
        CfsTestAccess::handle_status(backend, make_cfs_notification(json::parse(
                                                  R"({"api_version": 1, "loaded_slot": 4, "slots": [
                 {"index": 0, "external": false, "present": true},
                 {"index": 1, "external": false, "present": true},
                 {"index": 2, "external": false, "present": true},
                 {"index": 3, "external": false, "present": true},
                 {"index": 4, "external": true,  "present": true}]})")));
        REQUIRE(backend.is_bypass_active());

        auto err = backend.disable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        REQUIRE(backend.dispatched[0] == "BOX_UNLOAD");
    }

    SECTION("disable when not engaged is a no-op success") {
        auto err = backend.disable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.empty());
    }
}

TEST_CASE("CFS bypass: stock dialect declaration + sensor derivation", "[ams][cfs][bypass]") {
    CfsRemapHelper backend;
    backend.mark_running();
    // Stock dialect is the default schema; a full box frame is what flips
    // supports_bypass on.
    CfsTestAccess::handle_status(backend, make_cfs_notification(json::parse(
                                              R"({"state": "connect", "filament": 0, "enable": 1,
            "filament_useup": 0,
            "map": {"T1A": "T1A"},
            "T1": {"state": "connect", "filament": "None",
                   "vender": ["none"], "remain_len": ["-1"],
                   "color_value": ["-1"], "material_type": ["-1"]}})")));

    SECTION("first full box frame flips supports_bypass") {
        auto info = backend.get_system_info();
        REQUIRE(info.supports_bypass);
        CHECK_FALSE(backend.can_cancel_operation()); // its Cancel queues behind the load script
    }

    SECTION("enable stands the CFS down and declares; sensor feed confirms; "
            "sensor clear retracts") {
        auto err = backend.enable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        // No motion script exists for stock — but the box's print feed is
        // stood down so it cannot drive bay filament into the tube the
        // external spool occupies.
        REQUIRE(backend.captured == std::vector<std::string>{"BOX_ENABLE_CFS_PRINT ENABLE=0"});
        REQUIRE(backend.dispatched.empty());
        REQUIRE(backend.is_bypass_active()); // declaration half

        // Toolhead sensor sees hand-fed filament with no active lane.
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
        CfsTestAccess::handle_status(backend, json{{"params", json::array({json::object(), 0})}});
        REQUIRE(backend.get_system_info().current_slot == -2);

        // Filament pulled back out: sentinel clears. The declaration itself
        // persists until the user toggles bypass off — is_bypass_active()
        // keeps reporting the declared half, matching the sidebar toggle.
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/false);
        CfsTestAccess::handle_status(backend, json{{"params", json::array({json::object(), 0})}});
        REQUIRE(backend.get_system_info().current_slot == -1);
        REQUIRE(backend.is_bypass_active());
    }

    SECTION("sensor never saw filament: no derivation") {
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/false, /*detected=*/false);
        CfsTestAccess::handle_status(backend, json{{"params", json::array({json::object(), 0})}});
        REQUIRE(backend.get_system_info().current_slot == -1);
    }

    SECTION("disable re-arms the CFS and clears the declaration") {
        backend.enable_bypass();

        // Refused, the box is still stood down, so bypass stays on and the
        // next disable sends it again.
        backend.reject = true;
        REQUIRE(backend.disable_bypass().success());
        CHECK(backend.is_bypass_active());
        backend.reject = false;
        backend.captured.clear();

        auto err = backend.disable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.captured == std::vector<std::string>{"BOX_ENABLE_CFS_PRINT ENABLE=1"});
        REQUIRE_FALSE(backend.is_bypass_active());

        // Re-enable works after a disable.
        REQUIRE(backend.enable_bypass().result == AmsResult::SUCCESS);
    }

    SECTION("disable when fully off is a no-op — no spurious re-arm send") {
        auto err = backend.disable_bypass();
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.captured.empty());
        REQUIRE(backend.dispatched.empty());
    }

    SECTION("the box re-arming itself does NOT drop the declaration") {
        // This section used to assert the opposite, on the premise that enable=1
        // meant "someone re-enabled the CFS through Creality's own screen". That
        // premise is false and the frame below is why: it is the literal frame a
        // K2 Plus sent after re-arming with no host involved — no
        // BOX_ENABLE_CFS_PRINT in klippy.log, no disable_bypass() in ours (the
        // only thing that sends ENABLE=1), and the prints in that window were
        // plain Moonraker start_print calls from a third-party client.
        //
        // Because partial frames omit `enable`, the old rule only bit on the
        // first full frame after a restart — so bypass survived all session and
        // died on relaunch, while the external spool was still feeding the
        // nozzle and Unload greyed out.
        backend.enable_bypass();
        REQUIRE(backend.is_bypass_active());

        CfsTestAccess::handle_status(
            backend, make_cfs_notification(json::parse(
                         R"({"state":"connect","filament":0,"auto_refill":0,"enable":1,
                "map":{"T1A":"T1A"},
                "T1":{"state":"connect","filament":"None","vender":["none"],
                      "remain_len":["-1"],"color_value":["-1"],
                      "material_type":["-1"]}})")));
        REQUIRE(backend.is_bypass_active());
    }

    SECTION("bay filament at the toolhead blocks enable") {
        CfsTestAccess::set_loaded_state(backend, /*filament_loaded=*/true,
                                        /*current_slot=*/2);
        auto err = backend.enable_bypass();
        REQUIRE(err.result == AmsResult::WRONG_STATE);
        REQUIRE(backend.dispatched.empty());
    }
}

// Auto-refill sends ack through the on_complete overload, which the plain
// capture helper does not intercept. Completion fires inline where the real
// client fires it from the WebSocket thread; `reject` withholds it, as a
// command Klipper refuses (unregistered on the flat fork, NOT_READY, a box
// error) answers on_error instead.
class CfsAutoRefillHelper : public CfsRemapHelper {
  public:
    using CfsRemapHelper::execute_gcode;

    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool /*silent*/) override {
        captured.push_back(gcode);
        if (reject) {
            if (on_error) {
                on_error(MoonrakerError{});
            }
        } else if (on_complete) {
            on_complete();
        }
        return AmsErrorHelper::success();
    }

    bool reject = false;
};

TEST_CASE("CFS reports an unload after print only where the firmware does one",
          "[ams][cfs][unload_after_print]") {
    CfsRemapHelper backend;
    auto fork_box = [](bool unload) {
        json box = make_flat_fork_box();
        box["unload_after_print_enabled"] = unload;
        return make_cfs_notification(box);
    };

    SECTION("stock firmware states no option and always unloads") {
        CfsTestAccess::handle_status(
            backend, make_cfs_notification(json::parse(R"({"state":"connect","filament":0,
            "auto_refill":0,"enable":1,"map":{"T1A":"T1A"},
            "T1":{"state":"connect","filament":"None","vender":["none"],"remain_len":["-1"],
                  "color_value":["-1"],"material_type":["-1"]}})")));
        CHECK(backend.auto_unloads_after_print());
    }
    SECTION("fork firmware with the option off leaves the filament in") {
        CfsTestAccess::handle_status(backend, fork_box(false));
        CHECK_FALSE(backend.auto_unloads_after_print());
    }
    SECTION("fork firmware with the option on unloads") {
        CfsTestAccess::handle_status(backend, fork_box(true));
        CHECK(backend.auto_unloads_after_print());
    }
}

TEST_CASE("CFS Endless Spool switch sends an explicit ENABLE", "[ams][cfs]") {
    // BOX_ENABLE_AUTO_REFILL is a setter, not a toggle: the handler reads
    // ENABLE via gcmd.get_int, and Creality's own master-server sends
    // ENABLE=1/0 explicitly on both families.
    CfsAutoRefillHelper backend;
    backend.mark_running();
    backend.captured.clear();

    SECTION("switching on while the box reports off sends ENABLE=1") {
        CfsTestAccess::set_loaded_state(backend, false, -1);
        {
            // Seed endless_spool_enabled=false via a box frame (auto_refill=0).
            CfsTestAccess::handle_status(
                backend, make_cfs_notification(json::parse(
                             R"({"state":"connect","filament":0,"auto_refill":0,"enable":1,
                    "map":{"T1A":"T1A"},
                    "T1":{"state":"connect","filament":"None","vender":["none"],
                          "remain_len":["-1"],"color_value":["-1"],
                          "material_type":["-1"]}})")));
        }
        backend.captured.clear();
        auto err = backend.set_endless_spool_enabled(true);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.captured == std::vector<std::string>{"BOX_ENABLE_AUTO_REFILL ENABLE=1"});
        drain_calib_queue();
    }

    SECTION("switching off while the box reports on sends ENABLE=0") {
        CfsTestAccess::handle_status(
            backend, make_cfs_notification(json::parse(
                         R"({"state":"connect","filament":0,"auto_refill":1,"enable":1,
                "map":{"T1A":"T1A"},
                "T1":{"state":"connect","filament":"None","vender":["none"],
                      "remain_len":["-1"],"color_value":["-1"],
                      "material_type":["-1"]}})")));
        backend.captured.clear();
        auto err = backend.set_endless_spool_enabled(false);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(backend.captured == std::vector<std::string>{"BOX_ENABLE_AUTO_REFILL ENABLE=0"});
        drain_calib_queue();
    }
}

TEST_CASE("CFS actions name their guided flows", "[ams][cfs][calib]") {
    CfsK1RemapHelper backend;

    const auto cutter = find_action(backend, "calibrate_cutter");
    REQUIRE(cutter.has_value());
    CHECK(cutter->guided_flow == "cfs_cutter");

    const auto chute = find_action(backend, "calibrate_purge_chute");
    REQUIRE(chute.has_value());
    CHECK(chute->guided_flow == "cfs_purge_chute");

    // An ordinary action runs straight through the backend.
    const auto rfid = find_action(backend, "refresh_rfid");
    REQUIRE(rfid.has_value());
    CHECK(rfid->guided_flow.empty());
}

TEST_CASE("CFS calibration section and actions are K1-stock only (#1282)", "[ams][cfs][calib]") {
    SECTION("K1 dialect exposes both calibration actions in one section") {
        CfsK1RemapHelper backend;
        const auto sections = backend.get_device_sections();
        REQUIRE(std::any_of(sections.begin(), sections.end(),
                            [](const auto& s) { return s.id == "calibration"; }));

        const auto cutter = find_action(backend, "calibrate_cutter");
        REQUIRE(cutter.has_value());
        CHECK(cutter->type == helix::printer::ActionType::BUTTON);
        CHECK(cutter->section == "calibration");
        CHECK(cutter->enabled);
        CHECK(cutter->disable_reason.empty());

        const auto chute = find_action(backend, "calibrate_purge_chute");
        REQUIRE(chute.has_value());
        CHECK(chute->section == "calibration");
        CHECK(chute->enabled);
    }

    SECTION("K2 dialect has no calibration surface (MOTOR_CHECK_CUT_POS world)") {
        CfsRemapHelper backend;
        CfsTestAccess::set_macro_variant_k2(backend);
        for (const auto& s : backend.get_device_sections()) {
            CHECK(s.id != "calibration");
        }
        CHECK_FALSE(find_action(backend, "calibrate_cutter").has_value());
        CHECK_FALSE(find_action(backend, "calibrate_purge_chute").has_value());
    }

    SECTION("Kalico Fork has no calibration surface") {
        CfsRemapHelper backend;
        CfsTestAccess::set_macro_variant_fork(backend);
        for (const auto& s : backend.get_device_sections()) {
            CHECK(s.id != "calibration");
        }
        CHECK_FALSE(find_action(backend, "calibrate_cutter").has_value());
        CHECK_FALSE(find_action(backend, "calibrate_purge_chute").has_value());
    }
}

TEST_CASE("CFS cutter calibration sends BOX_FIND_CUT_POS through the long-send path (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    bool got_result = false;
    std::string result_line;
    auto err = backend.calibrate_cutter([&](bool ok, const std::string& line) {
        got_result = ok;
        result_line = line;
    });
    REQUIRE(err.success());
    // The macro takes no parameters; the completion callback overload is what
    // carries the long (~60s) runtime without an RPC timeout failing it.
    REQUIRE(backend.captured == std::vector<std::string>{"BOX_FIND_CUT_POS"});
    drain_calib_queue();
    CHECK(got_result);
}

TEST_CASE("CFS calibration actions move the machine and lock while one runs", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    for (const char* id : {"calibrate_cutter", "calibrate_purge_chute", "nozzle_clean"}) {
        INFO(id);
        const auto a = find_action(backend, id);
        REQUIRE(a.has_value());
        CHECK(a->moves_machine);
        CHECK(a->enabled);
    }

    backend.hold = {"BOX_FIND_CUT_POS"};
    REQUIRE(backend.calibrate_cutter(nullptr).success());
    for (const char* id : {"calibrate_cutter", "calibrate_purge_chute"}) {
        INFO(id);
        const auto a = find_action(backend, id);
        REQUIRE(a.has_value());
        CHECK_FALSE(a->enabled);
        CHECK(a->disable_reason == "Calibration in progress");
    }

    backend.release_held();
    drain_calib_queue();
    CHECK(find_action(backend, "calibrate_cutter")->enabled);
}

TEST_CASE("CFS chute calibration homes, prepares, then reports ready (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    bool ready = false;
    REQUIRE(backend.start_chute_calibration([&] { ready = true; }).success());
    drain_calib_queue();
    CHECK(backend.captured ==
          std::vector<std::string>({"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO",
                                    "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_PREPARE"}));
    CHECK(ready);
}

TEST_CASE("CFS chute jog sends the stock screen's exact script form (#1282)", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    REQUIRE(backend.jog_chute_y(-10.0f).success());
    REQUIRE(backend.jog_chute_y(0.5f).success());
    // Verbatim stock form: state save/restore around a relative move, M400 so
    // the RPC ack means the move finished.
    const std::string jog_down = "SAVE_GCODE_STATE NAME=myMoveState\n G91\n G0 Y-10.000 F3000\n"
                                 " M400\n RESTORE_GCODE_STATE NAME=myMoveState";
    REQUIRE(backend.captured[0] == jog_down);
    REQUIRE(backend.captured[1].find("G0 Y0.500 F3000") != std::string::npos);
}

TEST_CASE("CFS chute save reads the live position then re-parks (#1282)", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    bool saved = false;
    REQUIRE(backend.save_chute_position([&] { saved = true; }).success());
    drain_calib_queue();
    CHECK(backend.captured ==
          std::vector<std::string>({"BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS",
                                    "BOX_CUSTOM_COMMAND CMD=Y_SAFE"}));
    CHECK(saved);
}

TEST_CASE("CFS chute calibration cancelled during the home stops before PREPARE (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    backend.hold = {"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"};
    auto cancel = std::make_shared<std::atomic<bool>>(false);
    bool ready = false;
    REQUIRE(backend.start_chute_calibration([&] { ready = true; }, nullptr, cancel).success());
    REQUIRE(backend.captured == std::vector<std::string>{"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"});

    cancel->store(true); // the user leaves while the home is still running
    backend.release_held();
    drain_calib_queue();

    // The home cannot be aborted, but nothing downstream may go out: no
    // PREPARE, so the box is never left in adjust mode at the chute.
    CHECK(backend.captured == std::vector<std::string>{"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"});
    CHECK_FALSE(ready);
}

TEST_CASE("CFS chute start failure reports the firmware message and never parks (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    backend.fail = {"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"};
    bool ready = false;
    std::string failed_msg;
    REQUIRE(
        backend
            .start_chute_calibration([&] { ready = true; },
                                     [&](const MoonrakerError& err) { failed_msg = err.message; })
            .success());
    drain_calib_queue();
    // PREPARE never ran, so there is nothing to unwind: no further command.
    CHECK(backend.captured == std::vector<std::string>{"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"});
    CHECK_FALSE(ready);
    CHECK_FALSE(failed_msg.empty());
}

TEST_CASE("CFS chute save failure re-parks and reports the firmware message (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    backend.fail = {"BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS"};
    bool saved = false;
    std::string failed_msg;
    bool position_saved = true;
    REQUIRE(backend
                .save_chute_position([&] { saved = true; },
                                     [&](const MoonrakerError& err, bool was_saved) {
                                         failed_msg = err.message;
                                         position_saved = was_saved;
                                     })
                .success());
    drain_calib_queue();
    // The save only ever runs after PREPARE, so a failure always re-parks.
    CHECK(backend.captured ==
          std::vector<std::string>({"BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS",
                                    "BOX_CUSTOM_COMMAND CMD=Y_SAFE"}));
    CHECK_FALSE(saved);
    CHECK_FALSE(failed_msg.empty());
    CHECK_FALSE(position_saved);
}

TEST_CASE("CFS chute park failure after a good save reports the position as saved (#2007)",
          "[ams][cfs][calib][2007]") {
    CfsCalibHelper backend;
    backend.fail = {"BOX_CUSTOM_COMMAND CMD=Y_SAFE"};
    bool saved = false;
    bool failed = false;
    bool position_saved = false;
    MoonrakerErrorType type = MoonrakerErrorType::NONE;
    REQUIRE(backend
                .save_chute_position([&] { saved = true; },
                                     [&](const MoonrakerError& err, bool was_saved) {
                                         failed = true;
                                         position_saved = was_saved;
                                         type = err.type;
                                     })
                .success());
    drain_calib_queue();
    REQUIRE(failed);
    CHECK(position_saved);
    CHECK(type == MoonrakerErrorType::JSON_RPC_ERROR);
    CHECK_FALSE(saved);
    // The park itself failed, so no second park goes out after it.
    CHECK(backend.captured ==
          std::vector<std::string>({"BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS",
                                    "BOX_CUSTOM_COMMAND CMD=Y_SAFE"}));
}

// A K1 CFS against a real MoonrakerAPI over the mock client, with
// no execute_gcode override: each answer reaches the flow through the base
// class's own single defer. A step that adds a second hop costs a queue pass.
class CfsLiveAckBackend : public AmsBackendCfs {
  public:
    MockPrinter printer;

    CfsLiveAckBackend() : AmsBackendCfs(nullptr, nullptr) {
        api_ = &printer.api;
        CfsTestAccess::set_macro_variant_k1(*this);
        lv_subject_copy_string(printer.state.motion_state().get_homed_axes_subject(), "xyz");
        running_ = true;
    }
    ~CfsLiveAckBackend() override {
        drain_calib_queue();
    }
    void set_client_for_test(helix::IMoonrakerClient* client) {
        client_ = client;
    }
};

TEST_CASE("CFS calibration steps complete in the queue pass after each answer",
          "[ams][cfs][calib][threading][1761]") {
    using helix::ui::UpdateQueueTestAccess;
    CfsLiveAckBackend backend;

    SECTION("cutter calibration: one answer, one pass") {
        bool got_result = false;
        REQUIRE(backend.calibrate_cutter([&](bool ok, const std::string&) { got_result = ok; })
                    .success());
        CHECK(UpdateQueueTestAccess::passes_until([&] { return got_result; }) == 1);
    }
    SECTION("chute calibration: home then prepare, one pass each") {
        bool ready = false;
        REQUIRE(backend.start_chute_calibration([&] { ready = true; }).success());
        CHECK(UpdateQueueTestAccess::passes_until([&] { return ready; }) == 2);
    }
    SECTION("chute save: save then re-park, one pass each") {
        bool saved = false;
        REQUIRE(backend.save_chute_position([&] { saved = true; }).success());
        CHECK(UpdateQueueTestAccess::passes_until([&] { return saved; }) == 2);
    }
}

TEST_CASE("CFS chute park failure keeps the pair the save wrote (#2007)",
          "[ams][cfs][calib][2007]") {
    CfsLiveAckBackend backend;
    backend.set_client_for_test(&backend.printer.client);
    backend.printer.client.force_next_gcode_error(MoonrakerErrorType::JSON_RPC_ERROR,
                                                  "Must home axis first", "CMD=Y_SAFE");
    bool position_saved = false;
    REQUIRE(backend
                .save_chute_position(nullptr, [&](const MoonrakerError&,
                                                  bool was_saved) { position_saved = was_saved; })
                .success());
    backend.printer.client.dispatch_gcode_response("cmd_save_extrude_pos x=152.50 y=219.50");
    drain_calib_queue();
    REQUIRE(position_saved);
    double x = 0.0, y = 0.0;
    REQUIRE(backend.last_chute_saved_position(x, y));
    CHECK(x == Catch::Approx(152.5));
    CHECK(y == Catch::Approx(219.5));
}

TEST_CASE("CFS Endless Spool switch records the box's answer in the queue pass after it",
          "[ams][cfs][threading][1847]") {
    CfsLiveAckBackend backend;
    CfsTestAccess::handle_status(backend,
                                 make_cfs_notification(json::parse(
                                     R"({"state":"connect","filament":0,"auto_refill":0,"enable":1,
            "map":{"T1A":"T1A"},
            "T1":{"state":"connect","filament":"None","vender":["none"],
                  "remain_len":["-1"],"color_value":["-1"],
                  "material_type":["-1"]}})")));
    drain_calib_queue();
    REQUIRE_FALSE(backend.get_system_info().endless_spool_enabled);

    REQUIRE(backend.set_endless_spool_enabled(true).success());
    CHECK(helix::ui::UpdateQueueTestAccess::passes_until(
              [&] { return backend.get_system_info().endless_spool_enabled; }) == 1);
}

TEST_CASE("CFS refuses a second calibration while one is in flight (#1282)", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    backend.hold = {"BOX_FIND_CUT_POS"};
    bool got_result = false;
    REQUIRE(
        backend.calibrate_cutter([&](bool, const std::string&) { got_result = true; }).success());
    REQUIRE(backend.captured == std::vector<std::string>{"BOX_FIND_CUT_POS"});

    SECTION("a second cutter start is refused as busy") {
        const auto second = backend.calibrate_cutter();
        CHECK_FALSE(second.success());
        CHECK(backend.captured == std::vector<std::string>{"BOX_FIND_CUT_POS"});
    }
    SECTION("a chute start while the cutter runs is refused as busy") {
        const auto second = backend.start_chute_calibration([] {});
        CHECK_FALSE(second.success());
        CHECK(backend.captured == std::vector<std::string>{"BOX_FIND_CUT_POS"});
    }

    backend.release_held();
    drain_calib_queue();
    CHECK(got_result);
}

TEST_CASE("CFS chute cancel path re-parks with Y_SAFE (#1282)", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    REQUIRE(backend.exit_chute_calibration().success());
    REQUIRE(backend.captured == std::vector<std::string>{"BOX_CUSTOM_COMMAND CMD=Y_SAFE"});
}

TEST_CASE("CFS chute flow sends no move once a print holds the machine", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    const std::string kHome = "BOX_CUSTOM_COMMAND CMD=XYZ_ZERO";
    const std::string kPrepare = "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_PREPARE";
    const std::string kSave = "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS";
    auto print_starts = [&] {
        helix::test::set_wire_state(backend.state, helix::PrintJobState::PRINTING);
        helix::ui::UpdateQueue::instance().drain();
    };
    bool ready = false;
    std::string failure;

    SECTION("a jog") {
        print_starts();
        CHECK_FALSE(backend.jog_chute_y(1.0f).success());
        CHECK(backend.captured.empty());
    }
    SECTION("the exit re-park") {
        print_starts();
        CHECK_FALSE(backend.exit_chute_calibration().success());
        CHECK(backend.captured.empty());
    }
    SECTION("a save") {
        print_starts();
        CHECK_FALSE(backend.save_chute_position().success());
        CHECK(backend.captured.empty());
    }
    SECTION("prepare after a home the print arrived during") {
        backend.hold = {kHome};
        REQUIRE(backend
                    .start_chute_calibration([&] { ready = true; },
                                             [&](const MoonrakerError& e) { failure = e.message; })
                    .success());
        print_starts();
        backend.release_held();
        drain_calib_queue();
        CHECK(backend.captured == std::vector<std::string>{kHome});
        CHECK_FALSE(ready);
        CHECK_FALSE(failure.empty());
    }
    SECTION("ready and the re-park after a prepare the print arrived during") {
        backend.hold = {kPrepare};
        REQUIRE(backend
                    .start_chute_calibration([&] { ready = true; },
                                             [&](const MoonrakerError& e) { failure = e.message; })
                    .success());
        print_starts();
        backend.release_held();
        drain_calib_queue();
        CHECK(backend.captured == std::vector<std::string>{kHome, kPrepare});
        CHECK_FALSE(ready);
        CHECK_FALSE(failure.empty());
    }
    SECTION("the park after a save the print arrived during") {
        backend.hold = {kSave};
        bool saved = false;
        REQUIRE(backend.save_chute_position([&] { saved = true; }).success());
        print_starts();
        backend.release_held();
        drain_calib_queue();
        CHECK(backend.captured == std::vector<std::string>{kSave});
        CHECK(saved);
    }
}

TEST_CASE("CFS manual purge runs over the purge chute", "[ams][cfs][purge_chute]") {
    const std::string chute = "SAVE_GCODE_STATE NAME=helix_cfs_purge\n"
                              "BOX_SAVE_FAN\n"
                              "BOX_GO_TO_EXTRUDE_POS\n"
                              "M83\n"
                              "G1 E50 F600\n"
                              "M400\n"
                              "BOX_RESTORE_FAN\n"
                              "BOX_MOVE_TO_SAFE_POS\n"
                              "RESTORE_GCODE_STATE NAME=helix_cfs_purge";
    CHECK(AmsBackendCfs::chute_purge_gcode(50, 600) == chute);

    CfsCalibHelper backend;
    const AmsBackend& base = backend;
    SECTION("no chute position configured: nothing, the caller extrudes in place") {
        CHECK(base.manual_purge_gcode(50, 600).empty());
    }
    SECTION("chute configured and homed, on both stock dialects") {
        CfsTestAccess::set_chute_extrude_pos(backend, true);
        CHECK(base.manual_purge_gcode(50, 600) == chute);
        CfsTestAccess::set_macro_variant_k2(backend);
        CHECK(base.manual_purge_gcode(50, 600) == chute);
    }
    SECTION("an unhomed X or Y keeps the in-place extrude") {
        CfsTestAccess::set_chute_extrude_pos(backend, true);
        for (const char* axes : {"", "z", "xz", "yz"}) {
            lv_subject_copy_string(backend.state.motion_state().get_homed_axes_subject(), axes);
            CHECK(base.manual_purge_gcode(50, 600).empty());
        }
        lv_subject_copy_string(backend.state.motion_state().get_homed_axes_subject(), "xy");
        CHECK(base.manual_purge_gcode(50, 600) == chute);
    }
    SECTION("the Fork has no stock chute envelope") {
        CfsTestAccess::set_chute_extrude_pos(backend, true);
        CfsTestAccess::set_macro_variant_fork(backend);
        CHECK(base.manual_purge_gcode(50, 600).empty());
    }
}

TEST_CASE("CFS chute save refuses a toolhead that lost its homing", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    for (const char* axes : {"", "z", "xz", "yz"}) {
        lv_subject_copy_string(backend.state.motion_state().get_homed_axes_subject(), axes);
        CHECK_FALSE(backend.save_chute_position().success());
        CHECK(backend.captured.empty());
    }
    lv_subject_copy_string(backend.state.motion_state().get_homed_axes_subject(), "xy");
    CHECK(backend.save_chute_position().success());
    CHECK_FALSE(backend.captured.empty());
}

TEST_CASE("CFS chute save reports a park that fails after the save", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    backend.fail = {"BOX_CUSTOM_COMMAND CMD=Y_SAFE"};
    bool saved = false;
    std::string failure;
    REQUIRE(backend
                .save_chute_position([&] { saved = true; },
                                     [&](const MoonrakerError& e, bool) { failure = e.message; })
                .success());
    drain_calib_queue();
    CHECK_FALSE(saved);
    CHECK(failure.find("Y_SAFE") != std::string::npos);
    // The failed park is reported once, not retried.
    CHECK(backend.captured.size() == 2);
}

TEST_CASE("CFS chute failure after the caller left is not reported to it", "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    backend.fail = {"BOX_CUSTOM_COMMAND CMD=XYZ_ZERO"};
    auto cancel = std::make_shared<std::atomic<bool>>(true);
    bool failed = false;
    REQUIRE(backend
                .start_chute_calibration(
                    nullptr, [&](const MoonrakerError&) { failed = true; }, cancel)
                .success());
    drain_calib_queue();
    CHECK_FALSE(failed);
}

TEST_CASE("CFS chute save line parses both firmware echo forms (#1282)", "[ams][cfs][calib]") {
    double x = 0.0, y = 0.0;
    REQUIRE(AmsBackendCfs::parse_chute_save_line("cmd_save_extrude_pos x=184.50 y=304.00", x, y));
    CHECK(x == Catch::Approx(184.5));
    CHECK(y == Catch::Approx(304.0));

    REQUIRE(AmsBackendCfs::parse_chute_save_line(
        "SAVE_BOX_CFG ok: extrude_pos_x=184.5,extrude_pos_y=304.0", x, y));
    CHECK(x == Catch::Approx(184.5));
    CHECK(y == Catch::Approx(304.0));

    CHECK_FALSE(AmsBackendCfs::parse_chute_save_line("SAVE_BOX_CFG ok: cut_pos_y=223.5", x, y));
    CHECK_FALSE(AmsBackendCfs::parse_chute_save_line("", x, y));
}

TEST_CASE("CFS cutter found line parses axis and value (#1282)", "[ams][cfs][calib]") {
    char axis = '\0';
    double value = 0.0;
    REQUIRE(AmsBackendCfs::parse_cut_found_line("Found cut position y: 304.0", axis, value));
    CHECK(axis == 'y');
    CHECK(value == Catch::Approx(304.0));

    CHECK_FALSE(
        AmsBackendCfs::parse_cut_found_line("SAVE_BOX_CFG ok: cut_pos_y=223.5", axis, value));
    CHECK_FALSE(AmsBackendCfs::parse_cut_found_line("", axis, value));
}

TEST_CASE("CFS calibration refuses while a print owns the machine (#1282)", "[ams][cfs][calib]") {
    CfsCalibHelper backend;

    helix::test::set_wire_state(backend.state, helix::PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(!backend.calibrate_cutter(nullptr).success());
    CHECK(!backend.start_chute_calibration(nullptr).success());
    CHECK(backend.captured.empty());

    // A pause blocks too: both flows home the toolhead by design, which a
    // paused print cannot tolerate.
    helix::test::set_wire_state(backend.state, helix::PrintJobState::PAUSED);
    helix::ui::UpdateQueue::instance().drain();
    backend.captured.clear();
    CHECK(!backend.calibrate_cutter(nullptr).success());
    CHECK(!backend.start_chute_calibration(nullptr).success());
    CHECK(backend.captured.empty());

    helix::test::set_wire_state(backend.state, helix::PrintJobState::STANDBY);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(backend.calibrate_cutter(nullptr).success());
    REQUIRE(backend.captured.size() == 1);
    CHECK(backend.captured[0] == "BOX_FIND_CUT_POS");
    // Flush the completion defer before the backend goes out of scope.
    drain_calib_queue();
}

TEST_CASE("CFS calibration is refused while a print owns the machine (#1282)",
          "[ams][cfs][calib]") {
    CfsCalibHelper backend;
    // The UI greys them through moves_machine; the backend refuses whatever gets past.
    for (const char* id : {"calibrate_cutter", "calibrate_purge_chute"}) {
        const auto a = find_action(backend, id);
        REQUIRE(a.has_value());
        CHECK(a->moves_machine);
    }

    for (auto state : {helix::PrintJobState::PRINTING, helix::PrintJobState::PAUSED}) {
        helix::test::set_wire_state(backend.state, state);
        helix::ui::UpdateQueue::instance().drain();
        const AmsError refused = backend.calibrate_cutter(nullptr);
        CHECK(refused.user_msg == "Printer is busy with a print");
        CHECK(backend.start_chute_calibration(nullptr).user_msg == "Printer is busy with a print");
        CHECK(backend.captured.empty());
    }
    helix::test::set_wire_state(backend.state, helix::PrintJobState::STANDBY);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE("CFS type enum", "[ams][cfs]") {
    SECTION("CFS is a valid AmsType") {
        auto t = AmsType::CFS;
        REQUIRE(t != AmsType::NONE);
    }

    SECTION("CFS is a filament system, not a tool changer") {
        REQUIRE(is_filament_system(AmsType::CFS));
        REQUIRE_FALSE(is_tool_changer(AmsType::CFS));
    }

    SECTION("ams_type_to_string returns CFS") {
        REQUIRE(std::string(ams_type_to_string(AmsType::CFS)) == "CFS");
    }

    SECTION("ams_type_from_string parses CFS variants") {
        REQUIRE(ams_type_from_string("cfs") == AmsType::CFS);
        REQUIRE(ams_type_from_string("CFS") == AmsType::CFS);
    }
}

TEST_CASE("CFS data model extensions", "[ams][cfs]") {
    SECTION("EnvironmentData defaults") {
        EnvironmentData env;
        REQUIRE(env.temperature_c == 0.0f);
        REQUIRE(env.humidity_pct == 0.0f);
    }

    SECTION("AmsUnit environment is optional") {
        AmsUnit unit;
        REQUIRE_FALSE(unit.environment.has_value());
        unit.environment = EnvironmentData{27.0f, 48.0f};
        REQUIRE(unit.environment->temperature_c == 27.0f);
        REQUIRE(unit.environment->humidity_pct == 48.0f);
    }

    SECTION("SlotInfo remaining length defaults to zero") {
        SlotInfo slot;
        REQUIRE(slot.remaining_length_m == 0.0f);
    }

    SECTION("SlotInfo environment is optional") {
        SlotInfo slot;
        REQUIRE_FALSE(slot.environment.has_value());
    }

    SECTION("AmsAlert fields") {
        AmsAlert alert;
        alert.message = "Nozzle clog detected";
        alert.hint = "Run a cold pull";
        alert.error_code = "CFS-845";
        alert.level = AmsAlertLevel::SYSTEM;
        REQUIRE(alert.level == AmsAlertLevel::SYSTEM);
        REQUIRE(alert.error_code == "CFS-845");
    }

    SECTION("AmsSystemInfo has alerts vector") {
        AmsSystemInfo info;
        REQUIRE(info.alerts.empty());
        info.alerts.push_back(AmsAlert{.message = "test",
                                       .hint = "fix it",
                                       .error_code = "CFS-831",
                                       .level = AmsAlertLevel::SYSTEM});
        REQUIRE(info.alerts.size() == 1);
    }
}

using helix::printer::CfsMaterialDb;

TEST_CASE("CFS names each lane by its box number and bay letter", "[ams][cfs][lane_name]") {
    const helix::printer::AmsBackendCfs backend(nullptr, nullptr);
    CHECK(backend.lane_name(0) == "1A");
    CHECK(backend.lane_name(3) == "1D");
    CHECK(backend.lane_name(5) == "2B");
    CHECK(backend.lane_name(15) == "4D");
    // No bay: the bypass sentinel and indexes past the fourth box have no name,
    // so the caller falls back to the numbered label.
    CHECK(backend.lane_name(-2).empty());
    CHECK(backend.lane_name(16).empty());
}

TEST_CASE("CFS material database", "[ams][cfs]") {
    // Material resolution now goes through FilamentCatalog's transient
    // "cfs"-coded slice (Task 5, filament-catalog merge) rather than the
    // retired CfsMaterialDb::instance()/lookup() material table.
    const auto catalog = FilamentCatalog::load_codes("cfs");

    SECTION("known material lookup") {
        const auto* info = catalog.resolve_code("cfs", "01001");
        REQUIRE(info != nullptr);
        REQUIRE(info->brand == "Creality");
        REQUIRE(info->name == "Hyper PLA");
        REQUIRE(info->type == "PLA");
        REQUIRE(info->nozzle_min == 190);
        REQUIRE(info->nozzle_max == 240);
    }

    SECTION("unknown material returns nullptr") {
        const auto* info = catalog.resolve_code("cfs", "99999");
        REQUIRE(info == nullptr);
    }

    SECTION("code stripping: 101001 to 01001 (K2, Creality prefix)") {
        auto id = CfsMaterialDb::strip_code("101001");
        REQUIRE(id == "01001");
    }

    SECTION("code stripping: K1 Generic prefix (#968)") {
        // K1C reporter tn_data.json: 000001 = PLA, 000003 = PETG — the
        // catalog ids are 00001 / 00003, so the leading '0' is the same
        // brand-prefix digit the K2 carries as '1'.
        REQUIRE(CfsMaterialDb::strip_code("000001") == "00001");
        REQUIRE(CfsMaterialDb::strip_code("000003") == "00003");
        REQUIRE(FilamentCatalog::load_codes("cfs").resolve_code("cfs", "00003") != nullptr);
    }

    SECTION("short code returned as-is") {
        auto id = CfsMaterialDb::strip_code("01001");
        REQUIRE(id == "01001");
    }

    SECTION("sentinel -1 returns empty") {
        auto id = CfsMaterialDb::strip_code("-1");
        REQUIRE(id.empty());
    }
}

TEST_CASE("CFS color parsing", "[ams][cfs]") {
    SECTION("parse 0RRGGBB format") {
        REQUIRE(CfsMaterialDb::parse_color("0C12E1F") == 0xC12E1F);
        REQUIRE(CfsMaterialDb::parse_color("0FFFFFF") == 0xFFFFFF);
        REQUIRE(CfsMaterialDb::parse_color("0000000") == 0x000000);
    }

    SECTION("sentinel values return default") {
        REQUIRE(CfsMaterialDb::parse_color("-1") == 0x808080);
        REQUIRE(CfsMaterialDb::parse_color("None") == 0x808080);
    }
}

TEST_CASE("CFS error decoding", "[ams][cfs]") {
    SECTION("known error code decodes to message and hint") {
        auto alert = CfsErrorDecoder::decode("key845", 0, -1);
        REQUIRE(alert.has_value());
        REQUIRE(alert->message == "Nozzle clog detected");
        REQUIRE_FALSE(alert->hint.empty());
        REQUIRE(alert->level == AmsAlertLevel::SYSTEM);
        REQUIRE(alert->error_code == "CFS-845");
    }

    SECTION("slot-level error includes slot index") {
        auto alert = CfsErrorDecoder::decode("key843", 0, 2);
        REQUIRE(alert.has_value());
        REQUIRE(alert->level == AmsAlertLevel::SLOT);
        REQUIRE(alert->slot_index == 2);
    }

    SECTION("unit-level error includes unit index") {
        auto alert = CfsErrorDecoder::decode("key853", 1, -1);
        REQUIRE(alert.has_value());
        REQUIRE(alert->level == AmsAlertLevel::UNIT);
        REQUIRE(alert->unit_index == 1);
    }

    SECTION("unknown error code returns nullopt") {
        auto alert = CfsErrorDecoder::decode("key999", 0, -1);
        REQUIRE_FALSE(alert.has_value());
    }
}

TEST_CASE("CFS error message+values decoding", "[ams][cfs]") {
    using nlohmann::json;

    SECTION("key849 splices unit/slot locator into message") {
        // Real telemetry shape observed 2026-05-05.
        json values = json::array({1, "B"});
        auto out = CfsErrorDecoder::lookup_message_with_values("key849", values);
        REQUIRE(out.has_value());
        REQUIRE(out->first.find("Retract failed") != std::string::npos);
        REQUIRE(out->first.find("unit 1 slot B") != std::string::npos);
        // Hint passes through unchanged.
        REQUIRE(out->second.find("Manually pull") != std::string::npos);
    }

    SECTION("key851 (slot retract didn't reach) also gets unit/slot locator") {
        json values = json::array({2, "C"});
        auto out = CfsErrorDecoder::lookup_message_with_values("key851", values);
        REQUIRE(out.has_value());
        REQUIRE(out->first.find("unit 2 slot C") != std::string::npos);
    }

    SECTION("key840 (unit-level) gets unit-only locator") {
        json values = json::array({3});
        auto out = CfsErrorDecoder::lookup_message_with_values("key840", values);
        REQUIRE(out.has_value());
        REQUIRE(out->first.find("on unit 3") != std::string::npos);
    }

    SECTION("key832/key833 decode the generic retract and feed jams") {
        json values = json::array({1, "A"});
        auto retract = CfsErrorDecoder::lookup_message_with_values("key832", values);
        REQUIRE(retract.has_value());
        REQUIRE(retract->first.find("Retract failed") != std::string::npos);
        auto feed = CfsErrorDecoder::lookup_message_with_values("key833", values);
        REQUIRE(feed.has_value());
        REQUIRE(feed->first.find("Feed failed") != std::string::npos);
    }

    SECTION("key838 points at the CFS hub rather than the hotend") {
        json values = json::array({1, "A"});
        auto out = CfsErrorDecoder::lookup_message_with_values("key838", values);
        REQUIRE(out.has_value());
        REQUIRE(out->first.find("CFS hub") != std::string::npos);
        REQUIRE(out->second.find("hotend") == std::string::npos);
    }

    SECTION("key111 (cold extruder) surfaces pre-heat guidance") {
        json values = json::array();
        auto out = CfsErrorDecoder::lookup_message_with_values("key111", values);
        REQUIRE(out.has_value());
        REQUIRE(out->first.find("Pre-heat") != std::string::npos);
        REQUIRE(out->second.find("220") != std::string::npos);
        REQUIRE(out->second.find("PETG") != std::string::npos);
    }

    SECTION("key298 (system, no formatter) returns message untouched") {
        json values = json::array();
        auto out = CfsErrorDecoder::lookup_message_with_values("key298", values);
        REQUIRE(out.has_value());
        // No "unit" or "slot" appended.
        REQUIRE(out->first.find("unit") == std::string::npos);
        REQUIRE(out->first.find("slot") == std::string::npos);
    }

    SECTION("malformed values fall back to no locator (no regression)") {
        // Wrong shape — array but slot not a string.
        json values = json::array({1, 2});
        auto out = CfsErrorDecoder::lookup_message_with_values("key849", values);
        REQUIRE(out.has_value());
        REQUIRE(out->first.find("unit") == std::string::npos);
    }

    SECTION("unknown code returns nullopt") {
        json values = json::array({1, "A"});
        auto out = CfsErrorDecoder::lookup_message_with_values("key999", values);
        REQUIRE_FALSE(out.has_value());
    }

    SECTION("key843 prefers the firmware's own msg when present") {
        // key843's causes vary (a busy box, an unreadable tag) and the
        // firmware's msg names which one fired (#1387). The table text would
        // assert one cause for all of them.
        json values = json::array({1, "B"});
        auto out = CfsErrorDecoder::lookup_message_with_values("key843", values,
                                                               "read rfid failed, box is busy");
        REQUIRE(out.has_value());
        CHECK(out->first.find("box is busy") != std::string::npos);
        CHECK(out->first.find("Can't read filament RFID tag") == std::string::npos);
        // The unit/slot locator is still spliced onto the firmware's wording.
        CHECK(out->first.find("unit 1 slot B") != std::string::npos);
    }

    SECTION("key843 without a firmware msg keeps the table text") {
        json values = json::array({1, "B"});
        auto out = CfsErrorDecoder::lookup_message_with_values("key843", values);
        REQUIRE(out.has_value());
        CHECK(out->first.find("Can't read filament RFID tag") != std::string::npos);
    }

    SECTION("non-preferring codes ignore the firmware msg") {
        // key849's table text is right for every cause; the firmware wording
        // ("retrude error...") must not displace it.
        json values = json::array({1, "B"});
        auto out = CfsErrorDecoder::lookup_message_with_values("key849", values, "retrude error");
        REQUIRE(out.has_value());
        CHECK(out->first.find("Retract failed") != std::string::npos);
    }
}

TEST_CASE("CFS slot addressing", "[ams][cfs]") {
    SECTION("global index to TNN name") {
        REQUIRE(CfsMaterialDb::slot_to_tnn(0) == "T1A");
        REQUIRE(CfsMaterialDb::slot_to_tnn(1) == "T1B");
        REQUIRE(CfsMaterialDb::slot_to_tnn(3) == "T1D");
        REQUIRE(CfsMaterialDb::slot_to_tnn(4) == "T2A");
        REQUIRE(CfsMaterialDb::slot_to_tnn(7) == "T2D");
        REQUIRE(CfsMaterialDb::slot_to_tnn(15) == "T4D");
    }

    SECTION("TNN name to global index") {
        REQUIRE(CfsMaterialDb::tnn_to_slot("T1A") == 0);
        REQUIRE(CfsMaterialDb::tnn_to_slot("T1D") == 3);
        REQUIRE(CfsMaterialDb::tnn_to_slot("T2A") == 4);
        REQUIRE(CfsMaterialDb::tnn_to_slot("T4D") == 15);
    }

    SECTION("invalid TNN returns -1") {
        REQUIRE(CfsMaterialDb::tnn_to_slot("invalid") == -1);
        REQUIRE(CfsMaterialDb::tnn_to_slot("T5A") == -1);
    }
}

// =============================================================================
// CFS backend status parsing tests
// =============================================================================

static nlohmann::json make_cfs_status_json() {
    return nlohmann::json::parse(R"({
        "box": {
            "state": "connect",
            "filament": 1,
            "auto_refill": 1,
            "enable": 1,
            "filament_useup": 1,
            "same_material": [
                ["101001", "0000000", ["T1A"], "PLA"],
                ["101001", "0FFFFFF", ["T1B"], "PLA"]
            ],
            "map": {"T1A": "T1A", "T1B": "T1B", "T1C": "T1C", "T1D": "T1D"},
            "T1": {
                "state": "connect",
                "filament": "None",
                "temperature": "27",
                "dry_and_humidity": "48",
                "filament_detected": "None",
                "measuring_wheel": "None",
                "version": "1.1.3",
                "sn": "10000882925L125DBZC",
                "mode": "0",
                "vender": ["unknown", "unknown", "unknown", "unknown"],
                "remain_len": ["35", "57", "52", "52"],
                "color_value": ["0000000", "0FFFFFF", "00A2989", "0C12E1F"],
                "material_type": ["101001", "101001", "101001", "101001"],
                "uuid": [19, 103],
                "change_color_num": ["-1", "-1", "-1", "-1"]
            },
            "T2": {
                "state": "None",
                "filament": "None",
                "temperature": "None",
                "dry_and_humidity": "None",
                "filament_detected": "None",
                "measuring_wheel": "None",
                "version": "-1",
                "sn": "-1",
                "mode": "-1",
                "vender": ["-1", "-1", "-1", "-1"],
                "remain_len": ["-1", "-1", "-1", "-1"],
                "color_value": ["-1", "-1", "-1", "-1"],
                "material_type": ["-1", "-1", "-1", "-1"],
                "uuid": "None",
                "change_color_num": ["-1", "-1", "-1", "-1"]
            }
        }
    })");
}

// Wrap a box object in the notify_status_update envelope the backend expects.
// {"params": [{ "box": {...} }, timestamp]}
static json make_cfs_notification(const json& box_obj) {
    return json{{"params", json::array({json{{"box", box_obj}}, 0})}};
}

// Build a single-unit T1 box object with configurable per-slot material_type
// and color_value arrays. Other fields are held constant across tests so we
// can focus assertions on the RFID fingerprint path. `material_type[i]` and
// `color_value[i]` form the fingerprint for slot i.
static json make_single_unit_box(const std::vector<std::string>& material_types,
                                 const std::vector<std::string>& color_values) {
    json box = json::parse(R"({
        "state": "connect",
        "filament": 0,
        "auto_refill": 1,
        "enable": 1,
        "filament_useup": 1,
        "map": {"T1A": "T1A", "T1B": "T1B", "T1C": "T1C", "T1D": "T1D"},
        "T1": {
            "state": "connect",
            "filament": "None",
            "temperature": "27",
            "dry_and_humidity": "48",
            "version": "1.1.3",
            "sn": "SERIAL",
            "change_color_num": ["-1", "-1", "-1", "-1"]
        }
    })");
    box["T1"]["material_type"] = material_types;
    box["T1"]["color_value"] = color_values;

    // Presence on real hardware comes from `vender` OR a positive `remain_len`,
    // NOT from color/material (which stay latched after a spool is removed).
    // Synthesize realistic per-slot vender AND remain_len that match the
    // occupancy each test expresses through its material/color arrays: a spool
    // with any non-sentinel material OR color reports vender "unknown" (present,
    // RFID vendor unresolved) and a real length; an all-sentinel slot reports
    // vender "none" and remain_len "-1" (empty bay).
    auto is_sentinel = [](const std::string& v) {
        return v.empty() || v == "-1" || v == "None" || v == "unknown";
    };
    json vender = json::array();
    json remain_len = json::array();
    for (size_t i = 0; i < 4; ++i) {
        const bool mat_present = i < material_types.size() && !is_sentinel(material_types[i]);
        const bool col_present = i < color_values.size() && !is_sentinel(color_values[i]);
        const bool present = mat_present || col_present;
        vender.push_back(present ? "unknown" : "none");
        remain_len.push_back(present ? "52" : "-1");
    }
    box["T1"]["vender"] = vender;
    box["T1"]["remain_len"] = remain_len;
    return box;
}

// A box with `unit_count` connected units (four empty bays each). The bound
// every entry point validates against is the attached unit count, so a test
// that names a bay places the boundary with this builder: total_slots is
// 4 * unit_count and every index past it is absent hardware.
static json make_multi_unit_box(int unit_count) {
    json box = json{{"state", "connect"}, {"filament", 0},       {"auto_refill", 1},
                    {"enable", 1},        {"filament_useup", 1}, {"map", json::object()}};
    for (int u = 1; u <= unit_count; ++u) {
        box["T" + std::to_string(u)] =
            json{{"state", "connect"},
                 {"filament", "None"},
                 {"temperature", "27"},
                 {"dry_and_humidity", "48"},
                 {"version", "1.1.3"},
                 {"sn", "SERIAL"},
                 {"vender", json::array({"none", "none", "none", "none"})},
                 {"remain_len", json::array({"-1", "-1", "-1", "-1"})},
                 {"color_value", json::array({"-1", "-1", "-1", "-1"})},
                 {"material_type", json::array({"-1", "-1", "-1", "-1"})},
                 {"change_color_num", json::array({"-1", "-1", "-1", "-1"})}};
    }
    return box;
}

using helix::printer::AmsBackendCfs;

TEST_CASE("CFS backend status parsing", "[ams][cfs]") {
    auto status = make_cfs_status_json();
    auto info = AmsBackendCfs::parse_box_status(status["box"]);

    SECTION("system-level fields") {
        REQUIRE(info.type == AmsType::CFS);
        // box.auto_refill=1 -> the ENABLE bit, which caps.enabled derives from.
        REQUIRE(info.endless_spool_enabled == true);
    }

    SECTION("connected unit created, disconnected skipped") {
        REQUIRE(info.units.size() == 1);
        REQUIRE(info.units[0].name == "T1");
        REQUIRE(info.units[0].slot_count == 4);
        REQUIRE(info.total_slots == 4);
    }

    SECTION("unit environment data") {
        REQUIRE(info.units[0].environment.has_value());
        REQUIRE(info.units[0].environment->temperature_c == 27.0f);
        REQUIRE(info.units[0].environment->humidity_pct == 48.0f);
    }

    SECTION("unit hardware info") {
        REQUIRE(info.units[0].firmware_version == "1.1.3");
        REQUIRE(info.units[0].serial_number == "10000882925L125DBZC");
    }

    SECTION("slot colors parsed") {
        REQUIRE(info.units[0].slots[0].color_rgb == 0x000000);
        REQUIRE(info.units[0].slots[1].color_rgb == 0xFFFFFF);
        REQUIRE(info.units[0].slots[2].color_rgb == 0x0A2989);
        REQUIRE(info.units[0].slots[3].color_rgb == 0xC12E1F);
    }

    SECTION("slot materials resolved from database") {
        // material_type[0] == "101001" -> strip_code -> "01001", which
        // resolves in assets/filaments.json to Creality "Hyper PLA"
        // (type=PLA, nozzle_min=190, nozzle_max=240). Parity test for the
        // CfsMaterialDb -> FilamentCatalog decode-path migration (Task 5).
        REQUIRE(info.units[0].slots[0].material == "PLA");
        REQUIRE(info.units[0].slots[0].brand == "Creality");
        REQUIRE(info.units[0].slots[0].nozzle_temp_min > 0);
        REQUIRE(info.units[0].slots[0].nozzle_temp_max >= info.units[0].slots[0].nozzle_temp_min);
        REQUIRE(info.units[0].slots[0].nozzle_temp_min == 190);
        REQUIRE(info.units[0].slots[0].nozzle_temp_max == 240);
    }

    SECTION("slot remaining length") {
        REQUIRE(info.units[0].slots[0].remaining_length_m == 35.0f);
        REQUIRE(info.units[0].slots[1].remaining_length_m == 57.0f);
    }

    SECTION("slot status derived correctly") {
        REQUIRE(info.units[0].slots[0].status == SlotStatus::AVAILABLE);
    }

    SECTION("topology is HUB") {
        REQUIRE(info.units[0].topology == PathTopology::HUB);
    }
}

// Presence regression (prestonbrown/helixscreen#1077). Covers the three cases
// CFS presence has to get right, all in one fixture:
//   A = tagged spool present  (vender set, RFID vendor unresolved → "unknown")
//   B = UNTAGGED spool present (vender sentinel, but a real remain_len)
//   C = genuinely empty bay    (vender sentinel, no length, but color/material
//                               still LATCHED from the last spool)
//   D = empty bay, zero length (remain_len "0" must not count as present)
// color_value/material_type latch after removal, so they must NOT drive
// presence (that faked the ghost slots); vender OR a positive remain_len does.
TEST_CASE("CFS presence: vender + remain_len combined signal (#1077)", "[ams][cfs]") {
    json box = json::parse(R"({
        "state": "connect", "filament": 1, "auto_refill": 1, "enable": 1, "filament_useup": 0,
        "map": {"T1A": "T1A", "T1B": "T1B", "T1C": "T1C", "T1D": "T1D"},
        "T1": {
            "state": "connect", "filament": "None", "temperature": "27", "dry_and_humidity": "40",
            "version": "1.1.3", "sn": "SERIAL", "mode": "0",
            "vender": ["unknown", "none", "none", "none"],
            "remain_len": ["-1", "42", "-1", "0"],
            "color_value": ["0FFFFFF", "0FF0000", "0C12E1F", "00A2989"],
            "material_type": ["unknown", "-1", "101001", "101001"],
            "change_color_num": ["-1", "-1", "-1", "-1"]
        }
    })");
    auto info = AmsBackendCfs::parse_box_status(box);
    REQUIRE(info.units.size() == 1);
    const auto& slots = info.units[0].slots;

    SECTION("tagged spool present (A)") {
        REQUIRE(slots[0].status == SlotStatus::AVAILABLE);
    }

    SECTION("untagged spool with remaining length is present, not empty (B)") {
        // The key case: vender is a sentinel ("none") but remain_len is real, so
        // an untagged 3rd-party spool must NOT parse EMPTY.
        REQUIRE(slots[1].status == SlotStatus::AVAILABLE);
        REQUIRE(slots[1].remaining_length_m == 42.0f);
    }

    SECTION("genuinely empty bay is EMPTY despite latched color/material (C, D)") {
        REQUIRE(slots[2].status == SlotStatus::EMPTY); // vender none, remain -1
        REQUIRE(slots[3].status == SlotStatus::EMPTY); // vender none, remain "0"
    }

    SECTION("empty bay scrubs latched color/material so no ghost renders (C)") {
        // Slot 2 carries a fully-latched color (0xC12E1F) and a resolvable
        // Creality material code (101001) — both cleared once the bay reads
        // empty (scrubbed color resolves to the 0x808080 sentinel).
        REQUIRE(slots[2].color_rgb == CfsMaterialDb::parse_color("-1"));
        REQUIRE(slots[2].material.empty());
        REQUIRE(slots[2].brand.empty());
    }

    SECTION("present bay with unresolved RFID vendor defaults brand to Creality (A)") {
        // Slot 0: vender "unknown" (tag present, vendor unresolved) + unmapped
        // material code. CFS RFID tags are Creality-only → brand resolves to
        // Creality rather than staying blank.
        REQUIRE(slots[0].brand == "Creality");
    }
}

// A tagged bay's `vender` is the tag's whole 40-character record. With a
// material code the catalog does not know, the record's supplier field is
// what names the brand, and a record is never a brand itself.
TEST_CASE("CFS brand fallback reads the tag record's supplier, never the record", "[ams][cfs]") {
    json box = make_multi_unit_box(1);
    box["T1"]["vender"] =
        json::array({"BB5250276A21999990FFFFFF0165000001000000",
                     "BB5251234A21999990FFFFFF0165000001000000", "Sunlu", "none"});
    box["T1"]["material_type"] = json::array({"199999", "199999", "199999", "-1"});
    box["T1"]["color_value"] = json::array({"0FFFFFF", "0FFFFFF", "0FFFFFF", "-1"});
    auto info = AmsBackendCfs::parse_box_status(box);
    REQUIRE(info.units.size() == 1);
    const auto& slots = info.units[0].slots;

    SECTION("Creality supplier code reads as Creality") {
        REQUIRE(slots[0].status == SlotStatus::AVAILABLE);
        REQUIRE(slots[0].brand == "Creality");
    }

    SECTION("another supplier's record names no brand") {
        REQUIRE(slots[1].status == SlotStatus::AVAILABLE);
        REQUIRE(slots[1].brand.empty());
    }

    SECTION("a vendor name the box reports is the brand") {
        REQUIRE(slots[2].brand == "Sunlu");
    }
}

TEST_CASE("CFS tag record names a Spoolman spool through its serial", "[ams][cfs][tag_link]") {
    // The two known stock reads, a white and an orange Hyper PLA from two
    // printers (CREALITY_CFS_K2_INTERNALS.md § "RFID tags").
    SECTION("stock Creality records carry the factory serial and name no spool") {
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("BB5250276A21010010FFFFFF0165000001000000"));
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("3C5250276A21010010C12E1F0165000001000000"));
    }
    SECTION("a CFTag serial is a zero-padded decimal spool id") {
        CHECK(AmsBackendCfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165000042000000") ==
              42);
        CHECK(AmsBackendCfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165999999000000") ==
              999999);
        CHECK(AmsBackendCfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165000002000000") ==
              2);
    }
    SECTION("another supplier's record names no spool, whatever its serial says") {
        // Supplier 1234 in chars 6-9: the serial field of a record that is not
        // Creality's layout is not a spool id, and reading it as one would link
        // the lane to whichever Spoolman spool happens to carry that number.
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("BB5251234A21010010FFFFFF0165000042000000"));
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("04A1B2C3D4E5F6A7B8C9D0E1F2A3123456789ABC"));
    }
    SECTION("an all-zero serial names no spool") {
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165000000000000"));
    }
    SECTION("a serial that is not all digits names no spool") {
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF016500004A000000"));
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF0165 00042000000"));
    }
    SECTION("anything but a 40-character record names no spool") {
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF016500004200000"));
        CHECK_FALSE(
            AmsBackendCfs::tag_record_spoolman_id("AB1240276A21010010FFFFFF01650000420000000"));
        CHECK_FALSE(AmsBackendCfs::tag_record_spoolman_id("unknown"));
        CHECK_FALSE(AmsBackendCfs::tag_record_spoolman_id("none"));
        CHECK_FALSE(AmsBackendCfs::tag_record_spoolman_id("-1"));
        CHECK_FALSE(AmsBackendCfs::tag_record_spoolman_id(""));
    }
}

TEST_CASE("CFS tag reading carries the Spoolman spool its record names", "[ams][cfs][tag_link]") {
    CfsRemapHelper backend;
    backend.mark_running();
    json box = make_multi_unit_box(1);
    box["T1"]["vender"] = json::array({"AB1240276A21010010FFFFFF0165000042000000",
                                       "BB5250276A21010010FFFFFF0165000001000000", "none", "none"});
    box["T1"]["material_type"] = json::array({"101001", "101001", "-1", "-1"});
    box["T1"]["color_value"] = json::array({"0FFFFFF", "0FFFFFF", "-1", "-1"});
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));

    CHECK(backend.tags_name_spoolman_spools());
    const auto tagged = backend.tag_reading(0);
    REQUIRE(tagged);
    CHECK(tagged->spoolman_id == 42);
    const auto stock = backend.tag_reading(1);
    REQUIRE(stock);
    CHECK_FALSE(stock->spoolman_id);

    SECTION("a record naming no spool takes the id away") {
        box["T1"]["vender"][0] = "BB5250276A21010010FFFFFF0165000001000000";
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        const auto after = backend.tag_reading(0);
        REQUIRE(after);
        CHECK_FALSE(after->spoolman_id);
    }
}

// The fork's slots[] states what the box holds, set by _BOX_SLOT_SET or read
// off a tag, and says nothing about which: none of it is badged as a tag read.
TEST_CASE("CFS fork: slot data is not a tag reading", "[ams][cfs][fork][tag_link]") {
    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));
    REQUIRE(backend.get_slot_info(0).material == "PLA");
    CHECK_FALSE(backend.tag_reading(0));
    CHECK_FALSE(backend.tag_reading(2));
}

// The fork's box.py registers NOZZLE_CLEAN and no error-clear, error-resume
// or tag re-read command (Jacob10383/k2-plus-custom-firmware extras/box.py).
TEST_CASE("CFS fork: buttons send only commands the fork registers", "[ams][cfs][fork]") {
    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));
    backend.captured.clear();

    SECTION("Reset sends no stock error clear") {
        REQUIRE(backend.reset().success());
        CHECK(backend.captured.empty());
    }
    SECTION("Recover resumes through RESUME") {
        REQUIRE(backend.recover().success());
        CHECK(backend.captured == std::vector<std::string>{"RESUME"});
    }
    SECTION("Clean Nozzle sends the fork's NOZZLE_CLEAN") {
        REQUIRE(find_action(backend, "nozzle_clean").has_value());
        REQUIRE(backend.execute_device_action("nozzle_clean", {}).success());
        CHECK(backend.captured == std::vector<std::string>{"NOZZLE_CLEAN"});
    }
    SECTION("Refresh RFID is not offered") {
        CHECK_FALSE(find_action(backend, "refresh_rfid").has_value());
    }
}

TEST_CASE("CFS disconnected unit handling", "[ams][cfs]") {
    auto status = make_cfs_status_json();
    auto info = AmsBackendCfs::parse_box_status(status["box"]);

    SECTION("T2 is disconnected — not in units list") {
        for (const auto& unit : info.units) {
            REQUIRE(unit.name != "T2");
        }
    }
}

// Every CFS box feeds the printer's one extruder, so the overview draws one
// toolhead and routes each box on the bus into it; an absent box routes nowhere.
TEST_CASE("CFS boxes converge on one toolhead in the system path layout",
          "[ams][cfs][tool_layout][ams_draw]") {
    auto [boxes, gap] = GENERATE(std::pair{1, 0}, std::pair{2, 0}, std::pair{4, 0}, std::pair{2, 1},
                                 std::pair{4, 2}, std::pair{4, 3});
    INFO(boxes << " boxes, absent address " << gap);
    json box = make_multi_unit_box(boxes);
    if (gap > 0) {
        box["T" + std::to_string(gap)]["state"] = "None";
    }
    const auto info = AmsBackendCfs::parse_box_status(box);
    const auto layout = ams_draw::compute_system_tool_layout(info, nullptr);

    CHECK(layout.total_physical_tools == 1);
    REQUIRE(layout.units.size() == info.units.size());
    int routed = 0;
    for (size_t u = 0; u < info.units.size(); ++u) {
        INFO("unit " << u);
        CHECK(layout.units[u].tool_count == (info.units[u].absent ? 0 : 1));
        if (!info.units[u].absent) {
            CHECK(layout.units[u].first_physical_tool == 0);
            ++routed;
        }
    }
    CHECK(routed == boxes - (gap > 0 ? 1 : 0));
    // The active-route highlight resolves every bay's tool to that toolhead.
    for (const auto& unit : info.units) {
        for (const auto& slot : unit.slots) {
            if (slot.mapped_tool >= 0) {
                CHECK(layout.virtual_to_physical.at(slot.mapped_tool) == 0);
            }
        }
    }
}

// Cards run in box-address order, so a box off the bus keeps its physical place.
TEST_CASE("CFS overview cards stay in address order around an absent box",
          "[ams][cfs][tool_layout][ams_draw]") {
    json box = make_multi_unit_box(4);
    box["T2"]["state"] = "None";
    const auto info = AmsBackendCfs::parse_box_status(box);
    const auto order = ams_draw::compute_system_tool_layout(info, nullptr).display_order;

    REQUIRE(order.size() == 4);
    std::vector<int> addresses;
    for (int i : order) {
        addresses.push_back(info.units[static_cast<size_t>(i)].unit_index + 1);
    }
    CHECK(addresses == std::vector<int>{1, 2, 3, 4});
    CHECK(info.units[static_cast<size_t>(order[1])].absent);
}

TEST_CASE("CFS GCode helpers", "[ams][cfs]") {
    // The CR_BOX_* primitives don't park the toolhead — without wrapping,
    // CR_BOX_FLUSH extrudes onto the build plate instead of into the K2's
    // waste port. These assertions enforce the SAVE_GCODE_STATE +
    // BOX_GO_TO_EXTRUDE_POS / BOX_MOVE_TO_SAFE_POS envelope that mirrors
    // the K2 stock screen's LOAD_MATERIAL macro chain.
    SECTION("load gcode uses CR_BOX commands with TNN, wrapped in park envelope") {
        const std::string expected_a = "SAVE_GCODE_STATE NAME=helix_cfs_load\n"
                                       "BOX_SAVE_FAN\n"
                                       "BOX_GO_TO_EXTRUDE_POS\n"
                                       "BOX_MODE_WAIT\n"
                                       "CR_BOX_PRE_OPT\nCR_BOX_EXTRUDE TNN=T1A\n"
                                       "CR_BOX_WASTE\nCR_BOX_FLUSH TNN=T1A\nCR_BOX_END_OPT\n"
                                       "BOX_NOZZLE_CLEAN\n"
                                       "BOX_RESTORE_FAN\n"
                                       "BOX_MOVE_TO_SAFE_POS\n"
                                       "RESTORE_GCODE_STATE NAME=helix_cfs_load";
        REQUIRE(AmsBackendCfs::load_gcode(0) == expected_a);

        REQUIRE(AmsBackendCfs::load_gcode(1).find("TNN=T1B") != std::string::npos);
        REQUIRE(AmsBackendCfs::load_gcode(1).find("BOX_GO_TO_EXTRUDE_POS") != std::string::npos);
        REQUIRE(AmsBackendCfs::load_gcode(1).find("BOX_MOVE_TO_SAFE_POS") != std::string::npos);
        // Envelope: mode-wait + fan save/restore around the op.
        // No BOX_SET_TEMP — we deliberately don't lower a hotter pre-set
        // extruder target (e.g. PETG @ 240°C); cold extruders surface a
        // friendly key111 modal instead.
        REQUIRE(AmsBackendCfs::load_gcode(1).find("BOX_SET_TEMP") == std::string::npos);
        REQUIRE(AmsBackendCfs::load_gcode(1).find("BOX_MODE_WAIT") != std::string::npos);
        REQUIRE(AmsBackendCfs::load_gcode(1).find("BOX_SAVE_FAN") != std::string::npos);
        REQUIRE(AmsBackendCfs::load_gcode(1).find("BOX_RESTORE_FAN") != std::string::npos);
        // Load ends with fresh filament in the nozzle — wipe before parking.
        REQUIRE(AmsBackendCfs::load_gcode(1).find("BOX_NOZZLE_CLEAN") != std::string::npos);

        REQUIRE(AmsBackendCfs::load_gcode(4).find("TNN=T2A") != std::string::npos);
    }

    SECTION("unload gcode uses CR_BOX commands inside park envelope") {
        const std::string g = AmsBackendCfs::unload_gcode();
        REQUIRE(g.find("SAVE_GCODE_STATE NAME=helix_cfs_load") != std::string::npos);
        REQUIRE(g.find("BOX_SAVE_FAN") != std::string::npos);
        REQUIRE(g.find("BOX_GO_TO_EXTRUDE_POS") != std::string::npos);
        REQUIRE(g.find("BOX_SET_TEMP") == std::string::npos);
        REQUIRE(g.find("CR_BOX_PRE_OPT\nBOX_CUT_MATERIAL\nBOX_MODE_WAIT\n"
                       "CR_BOX_RETRUDE\nCR_BOX_END_OPT") != std::string::npos);
        REQUIRE(g.find("BOX_RESTORE_FAN") != std::string::npos);
        REQUIRE(g.find("BOX_MOVE_TO_SAFE_POS") != std::string::npos);
        REQUIRE(g.find("RESTORE_GCODE_STATE NAME=helix_cfs_load") != std::string::npos);
        // Unload ends with retrude — nozzle is empty; no wipe needed.
        REQUIRE(g.find("BOX_NOZZLE_CLEAN") == std::string::npos);
    }

    SECTION("swap gcode combines unload and load inside park envelope") {
        for (int idx : {0, 1, 3}) {
            const std::string g = AmsBackendCfs::swap_gcode(idx);
            REQUIRE(g.find("BOX_GO_TO_EXTRUDE_POS") != std::string::npos);
            REQUIRE(g.find("BOX_SET_TEMP") == std::string::npos);
            REQUIRE(g.find("CR_BOX_PRE_OPT\nBOX_CUT_MATERIAL\nBOX_MODE_WAIT\nCR_BOX_RETRUDE\n"
                           "BOX_MODE_WAIT\nCR_BOX_EXTRUDE TNN=") != std::string::npos);
            REQUIRE(g.find("BOX_MOVE_TO_SAFE_POS") != std::string::npos);
            // Swap ends with flush of the new slot — wipe before parking.
            REQUIRE(g.find("BOX_NOZZLE_CLEAN") != std::string::npos);
        }
        // Invalid index
        REQUIRE(AmsBackendCfs::swap_gcode(-1).empty());
        REQUIRE(AmsBackendCfs::swap_gcode(16).empty());
    }

    SECTION("reset gcode") {
        REQUIRE(AmsBackendCfs::reset_gcode() == "BOX_ERROR_CLEAR");
    }

    SECTION("recover gcode") {
        using V = helix::printer::CfsMacroVariant;
        // K2 keeps the box-specific resume.
        REQUIRE(AmsBackendCfs::recover_gcode(V::K2) == "BOX_ERROR_RESUME_PROCESS");

        // K1 must NOT emit it: the K1 box extension registers no
        // cmd_error_resume_process (symbol-grepped from box_wrapper .so in
        // CR4CU220812S11 v2.3.5.34), so it returns "Unknown command" and the
        // box is never resumed. #1278.
        REQUIRE(AmsBackendCfs::recover_gcode(V::K1) != "BOX_ERROR_RESUME_PROCESS");
        REQUIRE(AmsBackendCfs::recover_gcode(V::K1) == "RESUME");

        // BOX_TNN_RETRY_PROCESS exists on K1 but is NOT a substitute — it
        // retries a specific tool change and needs TNN/LAST_TNN context.
        REQUIRE(AmsBackendCfs::recover_gcode(V::K1) != "BOX_TNN_RETRY_PROCESS");
    }
}

TEST_CASE("CFS K1 macro variant (#968)", "[ams][cfs]") {
    // K1 official CFS upgrade firmware uses plain BOX_* macros — no CR_ prefix,
    // no fan-save/mode-wait helpers. Reporter's K1C gcode/help shows
    // BOX_GO_TO_EXTRUDE_POS and BOX_MOVE_TO_SAFE_POS succeed but every
    // CR_BOX_* command returns key61 "Unknown command".
    using V = helix::printer::CfsMacroVariant;

    SECTION("K1 load gcode mirrors BOX_LOAD_MATERIAL_WITHOUT_MATERIAL (#968)") {
        // Fresh load, nozzle empty. Feed steps follow the firmware
        // BOX_LOAD_MATERIAL_WITHOUT_MATERIAL chain, with explicit TNN= on the
        // two commands that take it, and ADD the missing BOX_EXTRUDER_EXTRUDE
        // (root cause of "no auto-extrude after load"). BOX_MATERIAL_FLUSH is
        // bare: it takes LEN/VELOCITY/TEMP only, never TNN. Homing is handled
        // upstream by dispatch_action_script.
        const std::string expected_a = "SAVE_GCODE_STATE NAME=helix_cfs_load\n"
                                       "BOX_SAVE_FAN\n"
                                       "BOX_ERROR_CLEAR\n"
                                       "BOX_CHECK_MATERIAL\n"
                                       "BOX_GO_TO_EXTRUDE_POS\n"
                                       "BOX_EXTRUDE_MATERIAL TNN=T1A\n"
                                       "BOX_EXTRUDER_EXTRUDE TNN=T1A\n"
                                       "BOX_MATERIAL_FLUSH\n"
                                       "BOX_RESTORE_FAN\n"
                                       "BOX_MOVE_TO_SAFE_POS\n"
                                       "RESTORE_GCODE_STATE NAME=helix_cfs_load";
        REQUIRE(AmsBackendCfs::load_gcode(0, V::K1) == expected_a);

        // No CR_BOX_* primitives on K1.
        const std::string g = AmsBackendCfs::load_gcode(1, V::K1);
        REQUIRE(g.find("CR_BOX_") == std::string::npos);
        REQUIRE(g.find("TNN=T1B") != std::string::npos);

        // The fix: BOX_EXTRUDER_EXTRUDE must appear between EXTRUDE and FLUSH.
        const auto pos_extrude = g.find("BOX_EXTRUDE_MATERIAL TNN=T1B");
        const auto pos_extruder = g.find("BOX_EXTRUDER_EXTRUDE TNN=T1B");
        const auto pos_flush = g.find("BOX_MATERIAL_FLUSH\n");
        REQUIRE(pos_extrude != std::string::npos);
        REQUIRE(pos_extruder != std::string::npos);
        REQUIRE(pos_flush != std::string::npos);
        REQUIRE(pos_extrude < pos_extruder);
        REQUIRE(pos_extruder < pos_flush);

        // K1 firmware lacks mode-wait — must not be emitted. Fan-save DOES
        // exist here and is required; see the envelope guard section (#1278).
        REQUIRE(g.find("BOX_SAVE_FAN") != std::string::npos);
        REQUIRE(g.find("BOX_RESTORE_FAN") != std::string::npos);
        REQUIRE(g.find("BOX_MODE_WAIT") == std::string::npos);

        // Fresh load mirror must NOT cut (nozzle is empty).
        REQUIRE(g.find("BOX_CUT_MATERIAL") == std::string::npos);
        REQUIRE(g.find("BOX_RETRUDE_MATERIAL") == std::string::npos);

        // Envelope helpers that K1 DOES support.
        REQUIRE(g.find("BOX_GO_TO_EXTRUDE_POS") != std::string::npos);
        REQUIRE(g.find("BOX_MOVE_TO_SAFE_POS") != std::string::npos);

        // BOX_MATERIAL_FLUSH ends with a nozzle clean of its own, so a
        // trailing BOX_NOZZLE_CLEAN wipes a nozzle that was just wiped.
        // The firmware's WITHOUT_MATERIAL chain ends at the flush for the
        // same reason. The flush assertion keeps this from passing against
        // an empty or truncated script.
        REQUIRE(g.find("BOX_MATERIAL_FLUSH") != std::string::npos);
        REQUIRE(g.find("BOX_NOZZLE_CLEAN") == std::string::npos);

        // A swap still wipes: there the clean precedes the new feed and
        // clears the OLD material after the cut, which no flush has run
        // for. Dropping it from the fresh load must not reach that path.
        REQUIRE(AmsBackendCfs::swap_gcode(1, V::K1).find("BOX_NOZZLE_CLEAN") != std::string::npos);
    }

    SECTION("K1 load TNN covers full unit/slot range") {
        // K1 firmware (per K1-Max box.cfg) uses the same TNN encoding as K2.
        // Spot-check first slot of each unit + last slot to lock in the
        // CfsMaterialDb::slot_to_tnn translation under the K1 path.
        struct Case {
            int idx;
            const char* tnn;
        };
        for (const auto& c : {Case{0, "T1A"}, Case{1, "T1B"}, Case{3, "T1D"}, Case{4, "T2A"},
                              Case{8, "T3A"}, Case{12, "T4A"}, Case{15, "T4D"}}) {
            const std::string g = AmsBackendCfs::load_gcode(c.idx, V::K1);
            const std::string needle = std::string("TNN=") + c.tnn;
            INFO("idx=" << c.idx << " expected " << needle);
            REQUIRE(g.find(needle) != std::string::npos);
        }
        // Out-of-range stays empty (same contract as K2).
        REQUIRE(AmsBackendCfs::load_gcode(-1, V::K1).empty());
        REQUIRE(AmsBackendCfs::load_gcode(16, V::K1).empty());
    }

    SECTION("K1 unload gcode mirrors BOX_QUIT_MATERIAL (#968)") {
        // Mirrors the firmware BOX_QUIT_MATERIAL step list:
        // ERROR_CLEAR → CHECK_MATERIAL → CUT → RETRUDE → safe park.
        const std::string expected = "SAVE_GCODE_STATE NAME=helix_cfs_load\n"
                                     "BOX_SAVE_FAN\n"
                                     "BOX_ERROR_CLEAR\n"
                                     "BOX_CHECK_MATERIAL\n"
                                     "BOX_CUT_MATERIAL\n"
                                     "BOX_RETRUDE_MATERIAL\n"
                                     "BOX_RESTORE_FAN\n"
                                     "BOX_MOVE_TO_SAFE_POS\n"
                                     "RESTORE_GCODE_STATE NAME=helix_cfs_load";
        REQUIRE(AmsBackendCfs::unload_gcode(V::K1) == expected);
        // Sanity: no K2-only macros leaked in.
        const std::string g = AmsBackendCfs::unload_gcode(V::K1);
        REQUIRE(g.find("CR_BOX_") == std::string::npos);
        REQUIRE(g.find("BOX_MODE_WAIT") == std::string::npos);
        // BOX_SAVE_FAN is NOT K2-only — it exists on K1 too (symbol-verified in
        // CR4CU220812S11_ota_img_V2.3.5.34) and the envelope now emits it.
        REQUIRE(g.find("BOX_SAVE_FAN") != std::string::npos);
        // Cut + retrude present.
        REQUIRE(g.find("BOX_CUT_MATERIAL") != std::string::npos);
        REQUIRE(g.find("BOX_RETRUDE_MATERIAL") != std::string::npos);
        // Nozzle empty post-cut → no wipe.
        REQUIRE(g.find("BOX_NOZZLE_CLEAN") == std::string::npos);
    }

    SECTION("K1 swap gcode mirrors BOX_LOAD_MATERIAL_WITH_MATERIAL for slot 5 (T2B) (#968)") {
        // Nozzle loaded: cut old, retract, position, clean, then load new slot
        // with the missing BOX_EXTRUDER_EXTRUDE between EXTRUDE and FLUSH.
        // BOX_MATERIAL_FLUSH is bare — it has no TNN parameter.
        const std::string expected = "SAVE_GCODE_STATE NAME=helix_cfs_load\n"
                                     "BOX_SAVE_FAN\n"
                                     "BOX_ERROR_CLEAR\n"
                                     "BOX_CHECK_MATERIAL\n"
                                     "BOX_CUT_MATERIAL\n"
                                     "BOX_RETRUDE_MATERIAL\n"
                                     "BOX_GO_TO_EXTRUDE_POS\n"
                                     "BOX_NOZZLE_CLEAN\n"
                                     "BOX_EXTRUDE_MATERIAL TNN=T2B\n"
                                     "BOX_EXTRUDER_EXTRUDE TNN=T2B\n"
                                     "BOX_MATERIAL_FLUSH\n"
                                     "BOX_RESTORE_FAN\n"
                                     "BOX_MOVE_TO_SAFE_POS\n"
                                     "RESTORE_GCODE_STATE NAME=helix_cfs_load";
        REQUIRE(AmsBackendCfs::swap_gcode(5, V::K1) == expected);
        REQUIRE(expected.find("CR_BOX_") == std::string::npos);
    }

    SECTION("K1 swap spot checks across slot range") {
        for (int idx : {0, 1, 3, 5, 11, 15}) {
            const std::string g = AmsBackendCfs::swap_gcode(idx, V::K1);
            REQUIRE(g.find("CR_BOX_") == std::string::npos);
            REQUIRE(g.find("BOX_CUT_MATERIAL") != std::string::npos);
            REQUIRE(g.find("BOX_RETRUDE_MATERIAL") != std::string::npos);
            REQUIRE(g.find("BOX_EXTRUDE_MATERIAL TNN=") != std::string::npos);
            REQUIRE(g.find("BOX_EXTRUDER_EXTRUDE TNN=") != std::string::npos);
            REQUIRE(g.find("BOX_MATERIAL_FLUSH\n") != std::string::npos);
            // The missing extrude primitive must sit between EXTRUDE and FLUSH.
            REQUIRE(g.find("BOX_EXTRUDE_MATERIAL TNN=") < g.find("BOX_EXTRUDER_EXTRUDE TNN="));
            REQUIRE(g.find("BOX_EXTRUDER_EXTRUDE TNN=") < g.find("BOX_MATERIAL_FLUSH\n"));
            // Swap ends with flush of new slot — wipe before parking.
            REQUIRE(g.find("BOX_NOZZLE_CLEAN") != std::string::npos);
            REQUIRE(g.find("BOX_MOVE_TO_SAFE_POS") != std::string::npos);
        }
        REQUIRE(AmsBackendCfs::swap_gcode(-1, V::K1).empty());
        REQUIRE(AmsBackendCfs::swap_gcode(16, V::K1).empty());
    }

    SECTION("K1 envelope omits all K2-only helpers across all three operations") {
        // Regression guard. BOX_MODE_WAIT and the CR_BOX_* primitives are
        // genuinely absent from K1 and re-introducing them means key61 (#968).
        //
        // BOX_SAVE_FAN / BOX_RESTORE_FAN are NOT in that set, though this guard
        // once asserted they were. They are C-extension commands registered from
        // box_wrapper.cpython-38-mipsel-linux-gnu.so, never [gcode_macro]s, so
        // the box.cfg dump they were "verified absent" in could not have listed
        // them either way. Symbol grep of the extension in
        // CR4CU220812S11_ota_img_V2.3.5.34 shows cmd_save_fan / cmd_restore_fan
        // present. Omitting them left part-cooling blowing across the nozzle
        // through every K1 load, cut and flush (#1278).
        for (const std::string& g :
             {AmsBackendCfs::load_gcode(0, V::K1), AmsBackendCfs::unload_gcode(V::K1),
              AmsBackendCfs::swap_gcode(0, V::K1)}) {
            REQUIRE(g.find("BOX_SAVE_FAN") != std::string::npos);
            REQUIRE(g.find("BOX_RESTORE_FAN") != std::string::npos);
            // Suppress before the body runs, restore after it — never the
            // reverse, or the op runs with the fan on and ends with it off.
            REQUIRE(g.find("BOX_SAVE_FAN") < g.find("BOX_RESTORE_FAN"));
            // The restore must precede the park so a raise mid-park still
            // leaves the fan correct.
            REQUIRE(g.find("BOX_RESTORE_FAN") < g.find("BOX_MOVE_TO_SAFE_POS"));
            REQUIRE(g.find("BOX_MODE_WAIT") == std::string::npos);
            REQUIRE(g.find("CR_BOX_") == std::string::npos);
            // Save/restore + park are common to all three K1 operations.
            REQUIRE(g.find("BOX_MOVE_TO_SAFE_POS") != std::string::npos);
            REQUIRE(g.find("SAVE_GCODE_STATE NAME=helix_cfs_load") != std::string::npos);
            REQUIRE(g.find("RESTORE_GCODE_STATE NAME=helix_cfs_load") != std::string::npos);
        }
        // BOX_GO_TO_EXTRUDE_POS positions the toolhead over the waste port
        // before feeding fresh filament — load + swap need it, unload does NOT
        // (the BOX_QUIT_MATERIAL mirror only cuts + retracts, then parks).
        REQUIRE(AmsBackendCfs::load_gcode(0, V::K1).find("BOX_GO_TO_EXTRUDE_POS") !=
                std::string::npos);
        REQUIRE(AmsBackendCfs::swap_gcode(0, V::K1).find("BOX_GO_TO_EXTRUDE_POS") !=
                std::string::npos);
        REQUIRE(AmsBackendCfs::unload_gcode(V::K1).find("BOX_GO_TO_EXTRUDE_POS") ==
                std::string::npos);
    }

    SECTION("K1 BOX_MATERIAL_FLUSH is emitted bare — it has no TNN parameter (#968)") {
        // Genuine K1 CFS firmware (Creality OTA V2.3.5.34, board CR4CU220812S11):
        // the shipped box.cfg — byte-identical across all 11 per-model configs —
        // documents the parameter forms as
        //     BOX_EXTRUDE_MATERIAL TNN=T1A
        //     BOX_EXTRUDER_EXTRUDE TNN=T1A
        //     BOX_MATERIAL_FLUSH LEN=100 VELOCITY=360 TEMP=220
        //     BOX_RETRUDE_MATERIAL_WITH_TNN TNN=T1A
        // TNN is on three commands and deliberately not on the flush, and every
        // shipped BOX_LOAD_MATERIAL_* macro invokes the flush bare. Disassembly
        // of box_wrapper...so agrees: cmd_material_flush reads only LEN /
        // VELOCITY / TEMP and never touches TNN or the Tnn_map lookup.
        //
        // Sending TNN= is inert rather than fatal (Klipper's GCodeCommand
        // ignores unread parameters), which is exactly why it needs pinning —
        // nothing at runtime would ever complain if it came back.
        //
        // Extract each emitted flush line and require it to be exactly bare.
        auto flush_lines = [](const std::string& g) {
            std::vector<std::string> out;
            const std::string needle = "BOX_MATERIAL_FLUSH";
            for (size_t p = g.find(needle); p != std::string::npos; p = g.find(needle, p + 1)) {
                const size_t end = g.find('\n', p);
                out.push_back(g.substr(p, end == std::string::npos ? std::string::npos : end - p));
            }
            return out;
        };

        // Load and swap both flush; unload does not (nozzle is empty post-cut).
        for (int idx : {0, 1, 5, 15}) {
            for (const std::string& g :
                 {AmsBackendCfs::load_gcode(idx, V::K1), AmsBackendCfs::swap_gcode(idx, V::K1)}) {
                const auto lines = flush_lines(g);
                INFO("idx=" << idx << " gcode:\n" << g);
                REQUIRE(lines.size() == 1);
                REQUIRE(lines[0] == "BOX_MATERIAL_FLUSH");
            }
        }
        // Unload emits no flush at all.
        REQUIRE(flush_lines(AmsBackendCfs::unload_gcode(V::K1)).empty());

        // No K1 builder may put TNN on the flush, and none may reach for the
        // TNN-aware BOX_MATERIAL_CHANGE_FLUSH — it exists in this firmware but
        // no shipped macro uses it, so adopting it would be a behavior change.
        for (const std::string& g :
             {AmsBackendCfs::load_gcode(0, V::K1), AmsBackendCfs::unload_gcode(V::K1),
              AmsBackendCfs::swap_gcode(0, V::K1)}) {
            REQUIRE(g.find("BOX_MATERIAL_FLUSH TNN=") == std::string::npos);
            REQUIRE(g.find("BOX_MATERIAL_CHANGE_FLUSH") == std::string::npos);
        }

        // The commands that genuinely DO take TNN must keep it — this guard
        // must not be "fixed" by stripping TNN everywhere.
        const std::string load = AmsBackendCfs::load_gcode(5, V::K1);
        REQUIRE(load.find("BOX_EXTRUDE_MATERIAL TNN=T2B") != std::string::npos);
        REQUIRE(load.find("BOX_EXTRUDER_EXTRUDE TNN=T2B") != std::string::npos);
    }

    SECTION("K2 default preserved when variant omitted") {
        // Existing call sites without variant arg must still emit K2 macros.
        REQUIRE(AmsBackendCfs::load_gcode(0).find("CR_BOX_EXTRUDE") != std::string::npos);
        REQUIRE(AmsBackendCfs::unload_gcode().find("CR_BOX_RETRUDE") != std::string::npos);
        REQUIRE(AmsBackendCfs::swap_gcode(0).find("CR_BOX_EXTRUDE") != std::string::npos);
    }
}

// =============================================================================
// #968 Phase 2 — WITH/WITHOUT-material selection keys on filament-at-nozzle,
// NOT a preloaded (cassette) slot. K1 CFS reports a preloaded slot index with
// the nozzle still EMPTY; cutting in that state is the reporter's "hallucinated
// cut on empty nozzle" bug.
// =============================================================================
TEST_CASE("CFS change_tool selects load-vs-swap from filament_loaded (#968)", "[ams][cfs][k1]") {
    CfsK1RemapHelper backend;
    backend.mark_running();
    // change_tool's slot bound is the attached unit count, so the box must
    // have reported its lanes before a tool can name one.
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_multi_unit_box(1)));

    SECTION("nozzle EMPTY but slot preloaded → fresh load (no cut)") {
        // The exact K1 CFS state from the report: current_slot >= 0 (a cassette
        // is staged) but filament_loaded == false (nothing at the nozzle yet).
        CfsTestAccess::set_loaded_state(backend, /*filament_loaded=*/false,
                                        /*current_slot=*/2);
        REQUIRE(backend.change_tool(0).result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        const std::string& g = backend.dispatched[0];
        // Fresh load mirror — NO cut/retract.
        REQUIRE(g.find("BOX_CUT_MATERIAL") == std::string::npos);
        REQUIRE(g.find("BOX_RETRUDE_MATERIAL") == std::string::npos);
        // Load primitives present, including the EXTRUDER_EXTRUDE fix.
        REQUIRE(g.find("BOX_EXTRUDE_MATERIAL TNN=T1A") != std::string::npos);
        REQUIRE(g.find("BOX_EXTRUDER_EXTRUDE TNN=T1A") != std::string::npos);
    }

    SECTION("filament physically at nozzle → swap (cut first)") {
        CfsTestAccess::set_loaded_state(backend, /*filament_loaded=*/true,
                                        /*current_slot=*/2);
        REQUIRE(backend.change_tool(0).result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        const std::string& g = backend.dispatched[0];
        // Swap mirror — cut + retract the old filament before loading new.
        REQUIRE(g.find("BOX_CUT_MATERIAL") != std::string::npos);
        REQUIRE(g.find("BOX_RETRUDE_MATERIAL") != std::string::npos);
        REQUIRE(g.find("BOX_EXTRUDE_MATERIAL TNN=T1A") != std::string::npos);
        REQUIRE(g.find("BOX_EXTRUDER_EXTRUDE TNN=T1A") != std::string::npos);
    }
}

// =============================================================================
// push_slot_identity_to_firmware (#968 material-type writeback)
// =============================================================================
//
// The push writes color_value always, and material_type as the code
// material_code_locked() finds: a code this box reported, else the catalog's
// generic code in the 0-prefix form. A branded code the box never reported is
// never synthesized: its prefix digit is the box's own.
//
// K1 codes below (000001 = Generic PLA, 000003 = Generic PETG) come from the
// #968 reporter's real tn_data.json / box dumps.
TEST_CASE("CFS push_slot_identity_to_firmware writes color + material code",
          "[ams][cfs][firmware_writeback][968]") {
    CfsRemapHelper helper;

    SECTION("no code reported: the generic catalog code, then the same-material refresh") {
        CfsTestAccess::handle_status(helper, make_cfs_notification(make_multi_unit_box(1)));
        REQUIRE(helper.push(0, "PETG", "Generic", "", 0xFF0000).success());
        // The follow-up BOX_UPDATE_SAME_MATERIAL_LIST mirrors Creality's own
        // master-server, which refreshes the auto-refill equivalence groups
        // after every BOX_MODIFY_TN_DATA write (group membership requires
        // exact color equality).
        REQUIRE(helper.captured ==
                std::vector<std::string>{
                    "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=material_type DATA=000003\n"
                    "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=color_value DATA=0FF0000",
                    "BOX_UPDATE_SAME_MATERIAL_LIST"});
    }

    SECTION("a branded product the box never reported falls back to the generic code") {
        CfsTestAccess::handle_status(
            helper, make_cfs_notification(
                        make_single_unit_box({"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"})));
        REQUIRE(helper.push(1, "PLA", "Creality", "creality-hyper-pla", 0x00FF00).success());
        REQUIRE(helper.captured.size() == 2);
        CAPTURE(helper.captured[0]);
        CHECK(helper.captured[0].find("PART=material_type DATA=000001") != std::string::npos);
    }

    SECTION("K1: brand|type observed on another slot → material + color written") {
        // Slot 1 carries the PETG spool (K1 code 000003); the user edits
        // slot 0. The observed vocabulary is system-wide, not per-slot.
        CfsTestAccess::handle_status(
            helper, make_cfs_notification(make_single_unit_box({"-1", "000003", "-1", "-1"},
                                                               {"-1", "01B04AE", "-1", "-1"})));
        helper.push(0, "PETG", "Generic", "", 0xFF0000);
        REQUIRE(helper.captured.size() == 2);
        REQUIRE(helper.captured[0] ==
                "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=material_type DATA=000003\n"
                "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=color_value DATA=0FF0000");
        REQUIRE(helper.captured[1] == "BOX_UPDATE_SAME_MATERIAL_LIST");
    }

    SECTION("a branded code the box reported is replayed in its full form") {
        CfsTestAccess::handle_status(
            helper, make_cfs_notification(make_single_unit_box({"101001", "-1", "-1", "-1"},
                                                               {"0FF0000", "-1", "-1", "-1"})));
        helper.push(1, "PLA", "Creality", "creality-hyper-pla", 0x00FF00);
        REQUIRE(helper.captured[0].find("PART=material_type DATA=101001") != std::string::npos);
    }

    SECTION("catalog product pick resolves through its own cfs code id") {
        CfsTestAccess::handle_status(
            helper, make_cfs_notification(make_single_unit_box({"-1", "-1", "000003", "-1"},
                                                               {"-1", "-1", "0000000", "-1"})));
        helper.push(0, "PETG", "Generic", "generic-petg", 0xFF0000);
        REQUIRE(helper.captured.size() == 2);
        REQUIRE(helper.captured[0].find("PART=material_type DATA=000003") != std::string::npos);
        REQUIRE(helper.captured[1] == "BOX_UPDATE_SAME_MATERIAL_LIST");
    }

    SECTION("a material with no code is not written; the record holds it") {
        CfsTestAccess::handle_status(
            helper, make_cfs_notification(make_single_unit_box({"000003", "-1", "-1", "-1"},
                                                               {"01B04AE", "-1", "-1", "-1"})));
        helper.push(2, "Unobtanium", "ACME", "", 0xFF0000);
        REQUIRE(helper.captured.size() == 2);
        REQUIRE(helper.captured[0] ==
                "BOX_MODIFY_TN_DATA ADDR=1 NUM=C PART=color_value DATA=0FF0000");
    }

    SECTION("an emptied material and colour write the box's own unset value") {
        CfsTestAccess::handle_status(helper, make_cfs_notification(make_multi_unit_box(1)));
        helper.push(0, "", "", "", helix::kAmsDefaultSlotColor);
        REQUIRE(helper.captured[0] == "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=material_type DATA=-1\n"
                                      "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=color_value DATA=-1");
    }

    SECTION("invalid slot index refuses the write (must not crash klippy)") {
        CHECK_FALSE(helper.push(99, "PETG", "Generic", "", 0xFF0000).success());
        REQUIRE(helper.captured.empty());
    }
}

TEST_CASE("CFS backend ctor latches macro variant from PrinterDetector (#968)", "[ams][cfs]") {
    // The constructor reads PrinterDetector::is_creality_k1() once and caches
    // the result. Verify both routes resolve correctly.
    auto* config = Config::get_instance();
    const std::string type_path = config->df() + "type";
    const std::string saved = config->get<std::string>(type_path, "");

    SECTION("K1C printer type → K1 dialect") {
        config->set<std::string>(type_path, "Creality K1C");
        AmsBackendCfs backend(nullptr, nullptr);
        REQUIRE(CfsTestAccess::macro_variant(backend) == helix::printer::CfsMacroVariant::K1);
    }

    SECTION("K1 Max printer type → K1 dialect") {
        config->set<std::string>(type_path, "Creality K1 Max");
        AmsBackendCfs backend(nullptr, nullptr);
        REQUIRE(CfsTestAccess::macro_variant(backend) == helix::printer::CfsMacroVariant::K1);
    }

    SECTION("K2 Plus printer type → K2 dialect") {
        config->set<std::string>(type_path, "Creality K2 Plus");
        AmsBackendCfs backend(nullptr, nullptr);
        REQUIRE(CfsTestAccess::macro_variant(backend) == helix::printer::CfsMacroVariant::K2);
    }

    SECTION("Unset printer type → K2 dialect (safe default)") {
        config->set<std::string>(type_path, "");
        AmsBackendCfs backend(nullptr, nullptr);
        REQUIRE(CfsTestAccess::macro_variant(backend) == helix::printer::CfsMacroVariant::K2);
    }

    // Restore prior config so we don't bleed into adjacent tests.
    config->set<std::string>(type_path, saved);
}

TEST_CASE("PrinterDiscovery enables CFS for K1 box object (#968 gate)", "[ams][cfs][discovery]") {
    // Before 6ebe7417b: K1 + `box` → no CFS, warn log.
    // After the #968 fix flip: K1 + `box` → CFS enabled, K1 dialect chosen
    // downstream by AmsBackendCfs ctor.
    auto* config = Config::get_instance();
    const std::string type_path = config->df() + "type";
    const std::string saved = config->get<std::string>(type_path, "");

    SECTION("K1C + box object enables CFS") {
        config->set<std::string>(type_path, "Creality K1C");
        helix::PrinterDiscovery discovery;
        nlohmann::json objects = {"configfile", "box", "extruder", "heater_bed"};
        discovery.parse_objects(objects);
        REQUIRE(discovery.has_mmu());
        REQUIRE(discovery.get_mmu_type() == AmsType::CFS);
    }

    SECTION("K2 Plus + box object enables CFS (regression check)") {
        config->set<std::string>(type_path, "Creality K2 Plus");
        helix::PrinterDiscovery discovery;
        nlohmann::json objects = {"configfile", "box", "extruder", "heater_bed"};
        discovery.parse_objects(objects);
        REQUIRE(discovery.has_mmu());
        REQUIRE(discovery.get_mmu_type() == AmsType::CFS);
    }

    SECTION("No box object → no CFS regardless of printer type") {
        config->set<std::string>(type_path, "Creality K1C");
        helix::PrinterDiscovery discovery;
        nlohmann::json objects = {"configfile", "extruder", "heater_bed"};
        discovery.parse_objects(objects);
        REQUIRE_FALSE(discovery.has_mmu());
    }

    config->set<std::string>(type_path, saved);
}

TEST_CASE("Material comfort ranges", "[filament]") {
    auto range = filament::get_comfort_range("PLA");
    REQUIRE(range.has_value());
    REQUIRE(range->max_humidity_good == Catch::Approx(50.0f));
    REQUIRE(range->max_humidity_warn == Catch::Approx(65.0f));

    auto petg = filament::get_comfort_range("PETG");
    REQUIRE(petg.has_value());
    REQUIRE(petg->max_humidity_good == Catch::Approx(40.0f));

    REQUIRE_FALSE(filament::get_comfort_range("UNKNOWN_MATERIAL").has_value());
}

TEST_CASE("CFS backend has environment sensors", "[ams][cfs]") {
    // CFS units have built-in temperature and humidity sensors; every other
    // backend inherits AmsBackend's default of false, and ui_ams_detail.cpp
    // gates the whole environment card on this returning true.
    //
    // (The old body was REQUIRE(true) with a comment claiming a compile-time
    // check. AmsBackendCfs is perfectly constructible with a null API - the
    // rest of this file does it all over - so just ask the object.)
    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(nullptr, nullptr);
    AmsBackendCfs& backend = *backend_reg;

    static_assert(
        std::is_same_v<decltype(std::declval<const AmsBackendCfs&>().has_environment_sensors()),
                       bool>,
        "ui_ams_detail.cpp branches on a bool from has_environment_sensors()");

    REQUIRE(backend.has_environment_sensors());
}

// =============================================================================
// CFS active slot inference from box status
// =============================================================================

TEST_CASE("CFS parse_box_status infers active slot from tool map", "[ams][cfs]") {
    auto status = make_cfs_status_json();

    SECTION("box.filament is NOT treated as a loaded flag; tool map still parsed") {
        auto info = AmsBackendCfs::parse_box_status(status["box"]);
        // box.filament = 1 is a stale active-lane SELECTION index, not a
        // "filament loaded" truth. parse_box_status must NOT infer loaded-ness
        // from it — the toolhead sensor is the sole authority (Fix 1).
        REQUIRE(info.filament_loaded == false);
        REQUIRE(info.tool_to_slot_map.size() >= 1);
        REQUIRE(info.tool_to_slot_map[0] == 0); // T1A = slot 0
    }

    SECTION("box.filament = 0 also yields filament_loaded == false") {
        status["box"]["filament"] = 0;
        auto info = AmsBackendCfs::parse_box_status(status["box"]);
        REQUIRE(info.filament_loaded == false);
    }

    SECTION("tool map preserved across multiple slots") {
        auto info = AmsBackendCfs::parse_box_status(status["box"]);
        // Map: T1A→T1A(0), T1B→T1B(1), T1C→T1C(2), T1D→T1D(3)
        REQUIRE(info.tool_to_slot_map.size() == 4);
        REQUIRE(info.tool_to_slot_map[0] == 0);
        REQUIRE(info.tool_to_slot_map[1] == 1);
        REQUIRE(info.tool_to_slot_map[2] == 2);
        REQUIRE(info.tool_to_slot_map[3] == 3);
    }

    SECTION("active slot B → current_slot=1 and current_tool mirrors current_slot") {
        // CFS slots map 1:1 to tools; the print-status color dot reads
        // current_tool to label "T<n>". A hardcoded current_tool=0 would
        // mislabel the loaded slot.
        status["box"]["T1"]["filament"] = "B";
        auto info = AmsBackendCfs::parse_box_status(status["box"]);
        REQUIRE(info.current_slot == 1);
        REQUIRE(info.current_tool == info.current_slot);
    }

    SECTION("active slot D → current_tool follows current_slot (slot 3)") {
        status["box"]["T1"]["filament"] = "D";
        auto info = AmsBackendCfs::parse_box_status(status["box"]);
        REQUIRE(info.current_slot == 3);
        REQUIRE(info.current_tool == 3);
    }
}

// =============================================================================
// CFS BOX_MODIFY_TN tool remap (set_tool_mapping)
// =============================================================================

TEST_CASE("CFS set_tool_mapping emits BOX_MODIFY_TN with TNN keys/values", "[ams][cfs][remap]") {
    CfsRemapHelper helper;
    // The whole TNN alphabet is addressable, so this box reports all four
    // units: 16 bays, and index 16 past the last one.
    CfsTestAccess::handle_status(helper, make_cfs_notification(make_multi_unit_box(4)));

    SECTION("Identity within unit 1: T1A → T1A") {
        auto err = helper.set_tool_mapping(0, 0);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(helper.captured.size() == 1);
        REQUIRE(helper.captured[0] == "BOX_MODIFY_TN T1A=T1A");
    }

    SECTION("Cross-unit remap: tool 0 (T1A) → slot 5 (T2B)") {
        auto err = helper.set_tool_mapping(0, 5);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(helper.captured == std::vector<std::string>{"BOX_MODIFY_TN T1A=T2B"});
    }

    SECTION("Last slot: tool 15 (T4D) → slot 0 (T1A)") {
        auto err = helper.set_tool_mapping(15, 0);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(helper.captured == std::vector<std::string>{"BOX_MODIFY_TN T4D=T1A"});
    }

    SECTION("Tool number out of range rejected, no gcode sent") {
        auto err = helper.set_tool_mapping(16, 0);
        REQUIRE(err.result == AmsResult::INVALID_TOOL);
        REQUIRE(helper.captured.empty());

        err = helper.set_tool_mapping(-1, 0);
        REQUIRE(err.result == AmsResult::INVALID_TOOL);
        REQUIRE(helper.captured.empty());
    }

    SECTION("Slot index out of range rejected, no gcode sent") {
        auto err = helper.set_tool_mapping(0, 16);
        REQUIRE(err.result != AmsResult::SUCCESS);
        REQUIRE(helper.captured.empty());

        err = helper.set_tool_mapping(0, -1);
        REQUIRE(err.result != AmsResult::SUCCESS);
        REQUIRE(helper.captured.empty());
    }

    SECTION("Multiple calls send gcode in order") {
        REQUIRE(helper.set_tool_mapping(0, 1).result == AmsResult::SUCCESS);
        REQUIRE(helper.set_tool_mapping(2, 7).result == AmsResult::SUCCESS);
        REQUIRE(helper.captured ==
                std::vector<std::string>{"BOX_MODIFY_TN T1A=T1B", "BOX_MODIFY_TN T1C=T2D"});
    }
}

// =============================================================================
// CFS refresh_rfid → BOX_INFO_REFRESH RFID probe (prestonbrown/helixscreen#1077)
// =============================================================================
//
// Inserting a spool does not auto-read its RFID tag; the box reports sentinel
// vender/color/material until BOX_INFO_REFRESH scans it. The "Refresh RFID"
// device action probes every connected unit: ADDR = 1-based unit index, NUM=15
// (0b1111) = all four slots. Verified on K2 Plus.
TEST_CASE("CFS refresh_rfid probes each connected unit via BOX_INFO_REFRESH",
          "[ams][cfs][refresh]") {
    // Neutralize on_started() — its printer.objects.query needs a live client.
    struct Helper : CfsRemapHelper {
        void on_started() override {}
    };
    Helper h;

    SECTION("single connected unit → ADDR=1 NUM=15") {
        CfsTestAccess::set_connected_units(h, 1);
        auto err = h.execute_device_action("refresh_rfid", std::any{});
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(h.captured == std::vector<std::string>{"BOX_INFO_REFRESH ADDR=1 NUM=15"});
    }

    SECTION("two connected units → one probe each, ADDR follows unit index") {
        CfsTestAccess::set_connected_units(h, 2);
        auto err = h.execute_device_action("refresh_rfid", std::any{});
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(h.captured == std::vector<std::string>{"BOX_INFO_REFRESH ADDR=1 NUM=15",
                                                       "BOX_INFO_REFRESH ADDR=2 NUM=15"});
    }

    SECTION("no connected units → no gcode emitted") {
        CfsTestAccess::set_connected_units(h, 0);
        auto err = h.execute_device_action("refresh_rfid", std::any{});
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE(h.captured.empty());
    }
}

// =============================================================================
// CFS BOX_MODIFY_TN_DATA color firmware-writeback (push_slot_identity_to_firmware)
// =============================================================================
//
// Format reverse-engineered from K2's master-server binary
// (`strings /usr/bin/master-server | grep BOX_MODIFY_TN_DATA`):
//   BOX_MODIFY_TN_DATA ADDR=<1..4> NUM=<A|B|C|D> PART=color_value DATA=0RRGGBB
//
// Validated round-trip on K2 Plus 2026-05-10 — see
// .claude/scratchpad/research/k2-box-firmware-writeback.md.
//
// CRITICAL: invalid args trigger box_wrapper TypeError → klippy invoke_shutdown.
// These tests cover the validation guards in push_slot_identity_to_firmware that
// prevent any out-of-range slot index or zero-color sentinel from reaching the
// firmware as a malformed gcode.

TEST_CASE("CFS push_slot_identity_to_firmware emits BOX_MODIFY_TN_DATA",
          "[ams][cfs][firmware_writeback]") {
    CfsRemapHelper helper;
    // The ADDR/NUM arithmetic spans the whole TNN alphabet, so this box
    // reports all four units and every index below is an attached bay.
    CfsTestAccess::handle_status(helper, make_cfs_notification(make_multi_unit_box(4)));

    SECTION("Slot 0 (T1A) red 0xFF0000 → ADDR=1 NUM=A DATA=0FF0000") {
        helper.push(0, "Unobtanium", "", "", 0xFF0000);
        REQUIRE(helper.captured ==
                std::vector<std::string>{
                    "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=color_value DATA=0FF0000",
                    "BOX_UPDATE_SAME_MATERIAL_LIST"});
    }

    SECTION("Slot 5 (T2B) green 0x00FF00 → ADDR=2 NUM=B DATA=000FF00") {
        helper.push(5, "Unobtanium", "", "", 0x00FF00);
        REQUIRE(helper.captured ==
                std::vector<std::string>{
                    "BOX_MODIFY_TN_DATA ADDR=2 NUM=B PART=color_value DATA=000FF00",
                    "BOX_UPDATE_SAME_MATERIAL_LIST"});
    }

    SECTION("Slot 15 (T4D) white 0xFFFFFF → ADDR=4 NUM=D DATA=0FFFFFF") {
        helper.push(15, "Unobtanium", "", "", 0xFFFFFF);
        REQUIRE(helper.captured ==
                std::vector<std::string>{
                    "BOX_MODIFY_TN_DATA ADDR=4 NUM=D PART=color_value DATA=0FFFFFF",
                    "BOX_UPDATE_SAME_MATERIAL_LIST"});
    }

    SECTION("Color masks high bits — alpha byte from caller is ignored") {
        // If a caller passes 0xAA112233, the alpha byte is dropped. The
        // firmware's leading nibble is always our own '0'.
        helper.push(0, "Unobtanium", "", "", 0xAA112233);
        REQUIRE(helper.captured ==
                std::vector<std::string>{
                    "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=color_value DATA=0112233",
                    "BOX_UPDATE_SAME_MATERIAL_LIST"});
    }
}

TEST_CASE("CFS push_slot_identity_to_firmware skips invalid inputs (must NOT crash klippy)",
          "[ams][cfs][firmware_writeback]") {
    CfsRemapHelper helper;

    SECTION("color_rgb == 0 (pure black) is a valid color and DOES dispatch") {
        // Pure black is a legitimate user choice and a real firmware-detected
        // color (K2 reports loaded black PLA as 0x000000). The push helper
        // must NOT skip it — that's the bug fixed by the color_set boolean.
        // Caller (apply_user_edit) is responsible for not invoking when color
        // wasn't actually set (color_set=false on the override).
        CfsTestAccess::handle_status(helper, make_cfs_notification(make_multi_unit_box(1)));
        helper.push(0, "Unobtanium", "", "", 0);
        REQUIRE(helper.captured ==
                std::vector<std::string>{
                    "BOX_MODIFY_TN_DATA ADDR=1 NUM=A PART=color_value DATA=0000000",
                    "BOX_UPDATE_SAME_MATERIAL_LIST"});
    }

    SECTION("Negative slot index is skipped") {
        CHECK_FALSE(helper.push(-1, "", "", "", 0xFF0000).success());
        REQUIRE(helper.captured.empty());
    }

    SECTION("slot_index >= 16 is skipped") {
        helper.push(16, "", "", "", 0xFF0000);
        REQUIRE(helper.captured.empty());
        helper.push(99, "", "", "", 0xFF0000);
        REQUIRE(helper.captured.empty());
    }
}

TEST_CASE("CFS set_tool_mapping updates local tool_to_slot_map", "[ams][cfs][remap]") {
    // Print start snapshots get_tool_mapping() (AmsState::pending_tool_map_restore())
    // before sending remaps and replays it on print end to restore the prior
    // configuration. If get_tool_mapping() returned an empty vector after a
    // successful set_tool_mapping, the restore path would be a no-op.
    CfsRemapHelper helper;
    auto status = make_cfs_status_json();
    json notification = {{"method", "notify_status_update"}, {"params", json::array({status, 0})}};
    CfsTestAccess::handle_status(helper, notification);

    auto baseline = helper.get_tool_mapping();
    REQUIRE_FALSE(baseline.empty()); // box.map populated by handle_status

    SECTION("a remap onto a connected lane moves BOTH directions") {
        // This payload connects T1 only — T2 reports state "None" — so the box
        // has four lanes, 0..3, and lane 3 is one of them.
        REQUIRE(helper.set_tool_mapping(1, 3).result == AmsResult::SUCCESS);

        auto after = helper.get_tool_mapping();
        REQUIRE(after.size() == baseline.size());
        REQUIRE(after[1] == 3);

        // The reverse direction has to follow, or the AMS panel badges one lane
        // while the filament panel's Load/Unload buttons act on another.
        auto info = helper.get_system_info();
        const auto* lane3 = info.get_slot_global(3);
        REQUIRE(lane3 != nullptr);
        CHECK(lane3->mapped_tool == 1);

        // Both losing sides give up their claim: lane 1 no longer answers to
        // T1, and T3 no longer resolves to the lane T1 just took.
        const auto* lane1 = info.get_slot_global(1);
        REQUIRE(lane1 != nullptr);
        CHECK(lane1->mapped_tool == -1);
        CHECK(after[3] == -1);
    }

    SECTION("a remap onto a lane the box has not reported is refused") {
        // Slot 5 lives in unit T2, which this payload reports as state "None"
        // — not connected. Sending BOX_MODIFY_TN anyway would leave firmware's
        // routing table pointing at a bay that cannot feed, so the remap is
        // refused outright and neither direction of the local map moves.
        // (#1623)
        REQUIRE(helper.set_tool_mapping(1, 5).result == AmsResult::INVALID_SLOT);
        REQUIRE(helper.captured.empty());

        auto after = helper.get_tool_mapping();
        CHECK(after == baseline);

        // The invariant, stated directly: every forward entry names a lane that
        // exists and claims that tool back.
        auto info = helper.get_system_info();
        for (int t = 0; t < static_cast<int>(after.size()); ++t) {
            int slot = after[static_cast<size_t>(t)];
            if (slot < 0) {
                continue;
            }
            INFO("T" << t << " resolves to slot " << slot);
            const auto* lane = info.get_slot_global(slot);
            REQUIRE(lane != nullptr);
            CHECK(lane->mapped_tool == t);
        }
    }
}

// =============================================================================
// Slot-index bounds (prestonbrown/helixscreen#1623)
// =============================================================================
//
// total_slots is the attached unit count (four bays per unit), so a one-unit
// box has bays 0-3 and index 7 names a bay on hardware that is not attached.
// Every entry point must answer that index with the same bound: the attached
// count. The bypass sentinel is exempt everywhere — it is a target, not a bay.
TEST_CASE("CFS slot bounds agree across entry points (#1623)", "[ams][cfs][slot-bounds][1623]") {
    CfsRemapHelper helper;
    helper.mark_running();

    CfsTestAccess::handle_status(helper, make_cfs_notification(make_single_unit_box(
                                             {"101001", "101001", "101001", "101001"},
                                             {"0000000", "0FFFFFF", "00A2989", "0C12E1F"})));
    REQUIRE(helper.get_system_info().total_slots == 4);

    SECTION("set_tool_mapping refuses a slot on an unattached unit") {
        auto err = helper.set_tool_mapping(0, 7);
        REQUIRE(err.result == AmsResult::INVALID_SLOT);
        REQUIRE(helper.captured.empty());
    }

    SECTION("a remap's tool number is bounded by the alphabet, not the attached count") {
        auto err = helper.set_tool_mapping(7, 1);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE_FALSE(helper.captured.empty());
    }

    SECTION("load_filament refuses a slot on an unattached unit") {
        auto err = helper.load_filament(7);
        REQUIRE(err.result == AmsResult::INVALID_SLOT);
        REQUIRE(helper.dispatched.empty());
    }

    SECTION("change_tool's bound is the TNN alphabet, not the attached count") {
        // `tool` is a routing key over firmware's T0-T15 table, not a bay
        // index: plan_load() feeds a lane's mapped_tool here verbatim, and
        // that key can sit high while fewer units are attached. Which bay the
        // key resolves to is the table's business; encodability is the only
        // question this bound answers.
        auto err = helper.change_tool(7);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE_FALSE(helper.dispatched.empty());
    }

    SECTION("push_slot_identity_to_firmware skips an unattached bay") {
        helper.push(7, "PLA", "Generic", "", 0xFF0000);
        REQUIRE(helper.captured.empty());
    }

    SECTION("every refusal quotes the attached count, not the family maximum") {
        auto mapping_err = helper.set_tool_mapping(0, 7);
        REQUIRE(mapping_err.result == AmsResult::INVALID_SLOT);

        SlotInfo edit;
        edit.material = "PLA";
        edit.color_rgb = 0xFF5500;
        auto edit_err = helix::test::apply_edit(helper, 7, edit);
        REQUIRE(edit_err.result == AmsResult::INVALID_SLOT);

        // set_slot_info has always quoted the attached count; a mismatch here
        // is one of the entry points still spelling the bound as 16 or 15.
        REQUIRE(mapping_err.technical_msg == edit_err.technical_msg);
        REQUIRE(mapping_err.technical_msg.find("(0-3)") != std::string::npos);
    }

    SECTION("an attached bay still passes: set_tool_mapping and load_filament") {
        REQUIRE(helper.set_tool_mapping(0, 3).result == AmsResult::SUCCESS);
        REQUIRE(helper.load_filament(3).result == AmsResult::SUCCESS);
    }

    SECTION("an attached bay still passes: change_tool") {
        // Its own section: a dispatched load marks the backend busy, so the
        // two ops cannot share a run.
        REQUIRE(helper.change_tool(3).result == AmsResult::SUCCESS);
    }
}

// A backend that has parsed no box frame: total_slots is 0, which means the
// box size is UNKNOWN, not that the box has no bays. The print-start mapping
// restore fires on klippy READY, unordered against the first box frame, and
// its recovery record is deleted when a send is refused - so the pre-frame
// window must stay permissive, bounded only by the TNN alphabet.
TEST_CASE("CFS slot bounds before the first box frame (#1623)", "[ams][cfs][slot-bounds][1623]") {
    CfsRemapHelper helper;
    helper.mark_running();
    REQUIRE(helper.get_system_info().total_slots == 0);

    SECTION("a remap before the first box frame is not refused") {
        auto err = helper.set_tool_mapping(0, 2);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE_FALSE(helper.captured.empty());
    }

    SECTION("a load before the first box frame dispatches") {
        auto err = helper.load_filament(2);
        REQUIRE(err.result == AmsResult::SUCCESS);
        REQUIRE_FALSE(helper.dispatched.empty());
    }

    SECTION("an identity write before the first box frame still leaves the app") {
        helper.push(2, "PLA", "Generic", "", 0xFF0000);
        REQUIRE_FALSE(helper.captured.empty());
    }

    SECTION("a slot past the TNN alphabet is refused even unparsed") {
        auto err = helper.set_tool_mapping(0, 16);
        REQUIRE(err.result == AmsResult::INVALID_SLOT);
    }
}

TEST_CASE("CFS declares a persistent remap route and owns its table", "[ams][cfs][remap]") {
    CfsRemapHelper helper;
    REQUIRE(helper.owns_tool_mapping_table());
    REQUIRE(helix::printer::can_remap(helper));
    REQUIRE(helix::printer::remap_is_persistent(helper.get_remap_strategy()));
}

// =============================================================================
// CFS filament segment logic
// =============================================================================

TEST_CASE("CFS segment returns HUB for available slots", "[ams][cfs]") {
    auto status = make_cfs_status_json();
    auto info = AmsBackendCfs::parse_box_status(status["box"]);

    SECTION("available slots have HUB segment") {
        // All slots with filament (remain_len > 0) should be AVAILABLE
        REQUIRE(info.units[0].slots[0].status == SlotStatus::AVAILABLE);
        // get_slot_filament_segment returns HUB for AVAILABLE slots (tested via backend)
        // We can only test parse_box_status here since backend needs API
    }

    SECTION("empty slots have EMPTY status") {
        // Presence tracks `vender` + `remain_len`, not color: clear both signals
        // for the bay. The latched color_value stays populated, proving it is
        // not consulted.
        status["box"]["T1"]["vender"][0] = "none";
        status["box"]["T1"]["remain_len"][0] = "-1";
        auto info2 = AmsBackendCfs::parse_box_status(status["box"]);
        REQUIRE(info2.units[0].slots[0].status == SlotStatus::EMPTY);
    }
}

// =============================================================================
// CFS action state in operations
// =============================================================================

TEST_CASE("CFS GCode generation for all operations", "[ams][cfs]") {
    SECTION("load gcode uses TNN for multi-unit addressing") {
        // Unit 1 slots
        REQUIRE(AmsBackendCfs::load_gcode(0).find("TNN=T1A") != std::string::npos);
        REQUIRE(AmsBackendCfs::load_gcode(3).find("TNN=T1D") != std::string::npos);
        // Unit 4 last slot
        REQUIRE(AmsBackendCfs::load_gcode(15).find("TNN=T4D") != std::string::npos);
    }

    SECTION("load gcode rejects out of range") {
        REQUIRE(AmsBackendCfs::load_gcode(-1).empty());
        REQUIRE(AmsBackendCfs::load_gcode(16).empty());
    }
}

TEST_CASE("CFS has no per-slot prep sensors", "[ams][cfs]") {
    // CFS tracks slot inventory via material database (RFID/software), not
    // per-gate optical sensors. slot_has_prep_sensor must return false so the
    // filament path canvas draws continuous lines without sensor dot gaps.
    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(nullptr, nullptr);
    AmsBackendCfs& backend = *backend_reg;

    SECTION("all slots report no prep sensor") {
        for (int i = 0; i < 16; i++) {
            REQUIRE_FALSE(backend.slot_has_prep_sensor(i));
        }
    }
}

// ============================================================================
// Task 14: filament slot override integration
// ============================================================================

TEST_CASE("CFS apply_user_edit writes to store", "[ams][cfs][filament_slot_override]") {
    CfsTmpCacheDir tmp("task14_persist_true");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    // Prime the backend with 4 slots so apply_user_edit's index check passes.
    json box = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                    {"0000000", "0FFFFFF", "00A2989", "0C12E1F"});
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));

    SlotInfo edit;
    edit.brand = "Polymaker";
    edit.spool_name = "PolyLite PLA Orange";
    edit.spoolman_id = 42;
    edit.remaining_weight_g = 850.0f;
    edit.material = "PLA";
    edit.color_rgb = 0xFF5500;

    auto err = helix::test::apply_edit(backend, 0, edit);
    REQUIRE(err.success());
    // Klipper's answer to the box write lands through the update queue.
    helix::ui::UpdateQueue::instance().drain();

    // In-memory map carries the override.
    auto staged = CfsTestAccess::get_override(backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->brand == "Polymaker");
    CHECK(staged->spoolman_id == 42);
    CHECK(staged->color_rgb == 0xFF5500u);

    // Moonraker DB received the AFC-shaped record via save_async.
    auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(!stored.is_null());
    CHECK(stored["vendor_name"] == "Polymaker");
    CHECK(stored["spool_id"] == 42);
    CHECK(stored["material"] == "PLA");
    CHECK(stored["color"] == "#FF5500");

    // Legacy namespace NOT touched — CFS no longer writes there.
    CHECK(mock_printer.client.mock_db_get("helix-screen", "cfs_slot_overrides").is_null());
}

TEST_CASE("CFS clear_slot_override drops the whole Spoolman link",
          "[ams][cfs][filament_slot_override][1625]") {
    CfsTmpCacheDir tmp("clear_spoolman_link");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    // A box parse populates the slots a clear walks.
    json box = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                    {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"});
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));
    REQUIRE(CfsTestAccess::seed_live_spoolman_link(backend, 0, 42, 77, 3));
    REQUIRE(backend.get_slot_info(0).spoolman_filament_id == 77);
    const SlotInfo before = backend.get_slot_info(0);
    REQUIRE_FALSE(before.brand.empty());

    backend.clear_slot_override(0);

    // All three handles die together: a slot cleared of its override must not
    // keep naming a Spoolman record, and a surviving filament handle would.
    // The kept brand is pinned by the hardware-event clear test above.
    auto info = backend.get_slot_info(0);
    CHECK(info.spoolman_id == 0);
    CHECK(info.spoolman_vendor_id == 0);
    CHECK(info.spoolman_filament_id == 0);
    CHECK(info.spool_name.empty());
    // The RFID material database supplies these, so the clear keeps them.
    CHECK(info.brand == before.brand);
}

TEST_CASE("CFS first RFID observation does NOT clear override",
          "[ams][cfs][filament_slot_override]") {
    // Even when the override was saved against a different (now-stale)
    // fingerprint, the very first observation is a BASELINE and must never
    // fire a clear. Matches Snapmaker semantics.
    CfsTmpCacheDir tmp("task14_first_uid_baseline");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    json{{"vendor", "Polymaker"}, {"spool_id", 42}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    ovr.color_rgb = 0xFF5500;
    CfsTestAccess::seed_override(backend, 0, ovr);

    // Firmware reports a fingerprint on the FIRST observation — no prior
    // baseline, so this must NOT trigger a clear. Override survives.
    json box = make_single_unit_box({"999001", "101001", "101001", "101001"},
                                    {"0123456", "0FFFFFF", "00A2989", "0C12E1F"});
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));

    auto staged = CfsTestAccess::get_override(backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->brand == "Polymaker");
    CHECK(staged->spoolman_id == 42);
    CHECK(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // Second parse of the SAME fingerprint stays the baseline — no clear.
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));

    CHECK(CfsTestAccess::get_override(backend, 0).has_value());
    CHECK(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
}

TEST_CASE("CFS empty RFID fingerprint does not update baseline or clear",
          "[ams][cfs][filament_slot_override]") {
    // Sentinel material_type "-1" / color_value "-1" = no tag / reader
    // disabled / unreadable. Must not update the baseline and must not clear.
    // This is the contract that keeps transient tag-read failures from
    // masking a genuine hardware swap on the next good read.
    CfsTmpCacheDir tmp("task14_empty_uid_noop");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    json{{"vendor", "Polymaker"}, {"spool_id", 42}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    CfsTestAccess::seed_override(backend, 0, ovr);

    // First parse: valid fingerprint — baseline established.
    json box1 = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                     {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"});
    CfsTestAccess::handle_status(backend, make_cfs_notification(box1));
    REQUIRE(CfsTestAccess::last_rfid_uid(backend, 0) == "101001|0FF5500");

    // Second parse: slot 0 has SENTINEL material_type and color — empty
    // fingerprint. Must NOT update baseline and must NOT clear the override.
    json box2 = make_single_unit_box({"-1", "101001", "101001", "101001"},
                                     {"-1", "0FFFFFF", "00A2989", "0C12E1F"});
    CfsTestAccess::handle_status(backend, make_cfs_notification(box2));
    CHECK(CfsTestAccess::last_rfid_uid(backend, 0) == "101001|0FF5500"); // unchanged
    CHECK(CfsTestAccess::get_override(backend, 0).has_value());
    CHECK(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // Third parse: same original fingerprint — matches baseline, no clear.
    // Proves the sentinel-UID pass didn't corrupt state.
    CfsTestAccess::handle_status(backend, make_cfs_notification(box1));
    CHECK(CfsTestAccess::get_override(backend, 0).has_value());
    CHECK(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
}

// =============================================================================
// Presence/loaded-truth fixes. The firmware `box` object's RFID-derived fields
// (color_value/material_type) latch stale data and read sentinels for untagged
// 3rd-party spools, and box.filament is a SELECTION index — not a loaded flag.
// =============================================================================

// Fix 2: a latched/untagged color_value == "unknown" (with no remaining length)
// must NOT be treated as a present spool. A real hex color still reads AVAILABLE.
TEST_CASE("CFS parse: color_value 'unknown' is EMPTY, real hex is AVAILABLE", "[ams][cfs]") {
    // Slot 0: untagged spool — RFID reports sentinel "unknown" / "-1" with no
    // remaining length. Slot 1: a genuine hex color with remaining length.
    json box =
        make_single_unit_box({"-1", "101001", "-1", "-1"}, {"unknown", "0FFFFFF", "-1", "-1"});
    box["T1"]["remain_len"] = json::array({"-1", "57", "-1", "-1"});

    auto info = AmsBackendCfs::parse_box_status(box);
    REQUIRE(info.units.size() == 1);

    SECTION("'unknown' color → EMPTY") {
        REQUIRE(info.units[0].slots[0].status == SlotStatus::EMPTY);
    }
    SECTION("real hex color + length → AVAILABLE") {
        REQUIRE(info.units[0].slots[1].status == SlotStatus::AVAILABLE);
    }
}

// Fix 1: box.filament is a stale active-lane SELECTION pointer, NOT a loaded
// flag. With box.filament=1 but T1.filament="None" and no toolhead sensor, the
// system must report current_slot == -1 and filament_loaded == false.
TEST_CASE("CFS: box.filament selection index does not fake a loaded slot", "[ams][cfs]") {
    CfsTmpCacheDir tmp("presence_box_filament");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    // box.filament = 1 (a lane is "selected"), but no lane is active
    // (T1.filament = "None") and there is no toolhead sensor in this update.
    json box = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                    {"0000000", "0FFFFFF", "00A2989", "0C12E1F"});
    box["filament"] = 1;
    box["T1"]["filament"] = "None";
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));

    auto sys = backend.get_system_info();
    REQUIRE(sys.current_slot == -1);
    REQUIRE(sys.filament_loaded == false);
}

// Fix 1c regression guard: a partial top-level-only box update (e.g.
// box:{filament:N} when a lane is selected during a tool change) carries no
// per-unit lane data, so it must NOT clear a still-valid active slot. The clear
// is gated on has_unit_data.
TEST_CASE("CFS: partial box.filament update does not clear active slot", "[ams][cfs]") {
    CfsTmpCacheDir tmp("presence_partial_no_clobber");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    // 1) Full update with lane A active → current_slot = 0.
    json full = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                     {"0000000", "0FFFFFF", "00A2989", "0C12E1F"});
    full["T1"]["filament"] = "A";
    CfsTestAccess::handle_status(backend, make_cfs_notification(full));
    REQUIRE(backend.get_system_info().current_slot == 0);

    // 2) Partial top-level-only update (selection index changes, no T-unit
    //    data). Must leave the active slot untouched.
    json partial = json::object();
    partial["filament"] = 2;
    CfsTestAccess::handle_status(backend, make_cfs_notification(partial));

    REQUIRE(backend.get_system_info().current_slot == 0);
}

// Fix 1 regression guard: the toolhead sensor is the SOLE writer of
// filament_loaded. A sensor update sets it true; a SUBSEQUENT box-only update
// (carrying box.filament but no sensor param) must NOT clobber it back to false.
TEST_CASE("CFS: box-only update does not clobber sensor-derived filament_loaded", "[ams][cfs]") {
    CfsTmpCacheDir tmp("presence_sensor_authority");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    // 1) Toolhead sensor trips: filament present at the nozzle.
    json sensor_update =
        json{{"params", json::array({json{{"filament_switch_sensor filament_sensor",
                                           {{"filament_detected", true}}}},
                                     0})}};
    CfsTestAccess::handle_status(backend, sensor_update);
    REQUIRE(backend.get_system_info().filament_loaded == true);

    // 2) A box-only update (no sensor param) arrives. box.filament is present
    //    but is a selection index, not a loaded flag — it must NOT reset
    //    filament_loaded.
    json box = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                    {"0000000", "0FFFFFF", "00A2989", "0C12E1F"});
    box["filament"] = 0;
    box["T1"]["filament"] = "None";
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));

    REQUIRE(backend.get_system_info().filament_loaded == true);
}

// An override says what the user ASSIGNED to a bay, never whether a spool is
// physically in it. A bay firmware reports empty stays EMPTY, keeping its
// identity so ui_ams_slot.cpp can render the "assigned, not present" ghost.
// =============================================================================
// Self-wipe guard: firmware echoing back our own BOX_MODIFY_TN_DATA color push
// must not read as a physical spool swap.
//
// apply_user_edit() both stages the user's override AND rewrites
// firmware's color_value so the stock LCD agrees. color_value is half of the
// RFID fingerprint check_hardware_event_clear watches, so without a guard the
// echo of our own write cleared the override the user had just created — the
// user's material silently vanished on the next restart. Because lane_data IS
// the override store, that also fed OrcaSlicer stale filament info.
// =============================================================================

namespace {

// Box builder with explicit control over `vender` and `remain_len`. The shared
// make_single_unit_box() synthesizes those from material/color presence, which
// is exactly the coupling these tests need to break: a REMOVED tagged spool has
// sentinel vender alongside latched material/color/remain_len.
//
// filament_useup_value / active_filament drive the runout-episode inputs:
// the latch (top-level box field) and the feeding lane (T1.filament letter).
// filament_useup_value defaults to 0 so the fixture is an idle box (the old
// hardcoded 1 described a runout state, wrong for an idle-box default; the
// #1387 gate tests and the #1390 runout-episode tests pass it explicitly).
json make_unit_box_explicit(const std::vector<std::string>& material_types,
                            const std::vector<std::string>& color_values,
                            const std::vector<std::string>& venders,
                            const std::vector<std::string>& remain_lens,
                            int filament_useup_value = 0,
                            const std::string& active_filament = "None") {
    json box = json::parse(R"({
        "state": "connect",
        "filament": 0,
        "auto_refill": 1,
        "enable": 1,
        "filament_useup": 0,
        "map": {"T1A": "T1A", "T1B": "T1B", "T1C": "T1C", "T1D": "T1D"},
        "T1": {
            "state": "connect",
            "filament": "None",
            "temperature": "27",
            "dry_and_humidity": "48",
            "version": "1.1.3",
            "sn": "SERIAL",
            "change_color_num": ["-1", "-1", "-1", "-1"]
        }
    })");
    box["T1"]["material_type"] = material_types;
    box["T1"]["color_value"] = color_values;
    box["T1"]["vender"] = venders;
    box["T1"]["remain_len"] = remain_lens;
    box["filament_useup"] = filament_useup_value;
    box["T1"]["filament"] = active_filament;
    return box;
}

// Flat-schema (community Kalico box.py) frame with bay 0 carrying the identity
// a swap test varies and the other bays identity-less. api_version 1 makes it
// the identified Fork dialect, so identity writebacks are reachable; only the
// fields these tests exercise are spelled out.
json make_flat_box(const std::string& material, const std::string& brand, const std::string& name,
                   const std::string& color) {
    json box;
    box["api_version"] = 1;
    box["driver_ready"] = true;
    box["loaded_slot"] = -1;
    box["slots"] = json::array({json{{"index", 0},
                                     {"external", false},
                                     {"present", true},
                                     {"material", material},
                                     {"brand", brand},
                                     {"name", name},
                                     {"color", color}},
                                json{{"index", 1}, {"external", false}, {"present", false}},
                                json{{"index", 2}, {"external", false}, {"present", false}},
                                json{{"index", 3}, {"external", false}, {"present", false}}});
    return box;
}

// Backend + store + tmp cache wired together — every override test repeats this.
// Flat-schema rig backend whose every gcode dispatch fails: an edit the box
// never receives.
class SyncCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    using AmsBackendCfs::execute_gcode;
    // Klipper's answer, given at once: the send itself is the 1-arg form,
    // which the mock API runs.
    AmsError execute_gcode(const std::string& gcode, helix::SharedCallback<void()> on_complete,
                           helix::SharedCallback<void(const MoonrakerError&)> on_error,
                           bool /*silent*/) override {
        AmsError err = execute_gcode(gcode);
        if (err.success()) {
            if (on_complete) {
                on_complete();
            }
        } else if (on_error) {
            MoonrakerError failed;
            failed.message = err.technical_msg;
            on_error(failed);
        }
        return err;
    }
};

class FlatFailDispatchCfs : public SyncCfs {
  public:
    FlatFailDispatchCfs(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
        : SyncCfs(api, client) {}

    using SyncCfs::execute_gcode;
    AmsError execute_gcode(const std::string&) override {
        return AmsErrorHelper::not_supported("fixture dispatch failure");
    }
};

template <typename BackendT = SyncCfs> struct CfsOverrideRig {
    CfsTmpCacheDir tmp;
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::VORON_24};
    helix::PrinterState state;
    std::unique_ptr<MoonrakerAPIMock> api;
    // Registered, because lane_id() answers kInvalidLaneId for a backend
    // AmsState does not know, and every lane funnel drops a record addressed
    // to that. Declared after api_ so it is torn down first: clear_backends()
    // destroys the backend, which still holds the api pointer.
    std::optional<helix::test::RegisteredBackend<BackendT>> registration;
    BackendT* backend = nullptr;

    explicit CfsOverrideRig(const std::string& name) : tmp(name) {
        state.init_subjects(false);
        api = std::make_unique<MoonrakerAPIMock>(client, state);
        registration.emplace(api.get(), nullptr);
        backend = &**registration;
        auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(api.get(), "cfs");
        CfsTestAccess::inject_override_store(*backend, std::move(store));
    }

    void poll(const json& box) {
        CfsTestAccess::handle_status(*backend, make_cfs_notification(box));
    }

    /// The lane-record read that follows a save: each staged record is read
    /// back as the lane's Record, which echoes what the box holds no field for.
    void record_lands() {
        for (int slot = 0; slot < 4; ++slot) {
            if (const auto ovr = CfsTestAccess::get_override(*backend, slot)) {
                helix::test::file_override_as_lane_records(*backend, slot, *ovr);
            }
        }
    }
};

} // namespace

TEST_CASE("CFS a box write Klipper rejects saves nothing and reports the edit",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    CfsTestAccess::handle_status(
        b, make_cfs_notification(
               make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"})));
    b.reject = true;

    SlotInfo edit = b.get_slot_info(0);
    edit.color_rgb = 0x00FF00;
    edit.brand = "Sunlu";
    (void)b.commit_user_edit(0, b.get_slot_info(0), edit);

    // The record, if the box's own reading was mirrored into one, carries
    // none of the rejected edit.
    const auto record = CfsTestAccess::get_override(b, 0);
    CHECK((!record.has_value() || (record->brand != "Sunlu" && record->color_rgb != 0x00FF00u)));
    CHECK_FALSE(helix::ams::lane_sources(reg.lane(0)).pending.has_value());
    CHECK(b.get_slot_info(0).color_rgb == 0xFF5500u);
}

TEST_CASE("CFS a linked lane's moved material waits on the box and reports a rejection",
          "[ams][cfs][filament_slot_override][firmware_writeback][box_wins]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    CfsTestAccess::handle_status(
        b, make_cfs_notification(
               make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"})));

    SlotInfo original = b.get_slot_info(0);
    original.spoolman_id = 149;
    SlotInfo edit = original;
    edit.material = "ASA";
    const std::uint64_t since = helix::ams::pending_filings(reg.lane(0));

    SECTION("in flight, the lane holds the edit as pending") {
        (void)b.commit_user_edit(0, original, edit);
        const auto pending = helix::ams::lane_sources(reg.lane(0)).pending;
        REQUIRE(pending.has_value());
        CHECK(pending->material == "ASA");
    }
    SECTION("a rejected write settles as failed") {
        b.reject = true;
        (void)b.commit_user_edit(0, original, edit);
        std::optional<helix::ams::PendingOutcome> heard;
        helix::ams::await_pending(
            reg.lane(0), since,
            [&heard](helix::ams::PendingOutcome outcome, const std::string&) { heard = outcome; });
        REQUIRE(heard.has_value());
        CHECK(*heard == helix::ams::PendingOutcome::Failed);
    }
}

TEST_CASE("CFS refuses a box write while a print holds the printer",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    struct PrintingCfs : CfsRemapHelper {
        [[nodiscard]] bool print_holds_printer() const override {
            return true;
        }
    };
    helix::test::RegisteredBackend<PrintingCfs> reg;
    PrintingCfs& b = *reg;
    CfsTestAccess::handle_status(
        b, make_cfs_notification(
               make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"})));

    SlotInfo edit = b.get_slot_info(0);
    edit.color_rgb = 0x00FF00;
    const auto err = b.commit_user_edit(0, b.get_slot_info(0), edit);
    CHECK_FALSE(err.success());
    CHECK_FALSE(err.user_msg.empty());
    CHECK(b.captured.empty());
}

TEST_CASE("CFS Clear Spool writes the box's clear once",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    const auto clear_as_the_menu_does = [&b] {
        SlotInfo cleared = b.get_slot_info(0);
        cleared.material.clear();
        cleared.color_rgb = kAmsDefaultSlotColor;
        cleared.brand.clear();
        REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), cleared).success());
        static_cast<helix::AmsBackend&>(b).clear_slot_override(0);
    };
    const auto count = [&b](const std::string& needle) {
        return std::count_if(b.captured.begin(), b.captured.end(), [&needle](const auto& g) {
            return g.find(needle) != std::string::npos;
        });
    };

    SECTION("stock, with a tag seated: material, colour and remaining length") {
        CfsTestAccess::handle_status(
            b, make_cfs_notification(make_single_unit_box({"101001", "-1", "-1", "-1"},
                                                          {"0FF5500", "-1", "-1", "-1"})));
        clear_as_the_menu_does();
        CHECK(count("PART=material_type DATA=-1") == 1);
        CHECK(count("PART=color_value DATA=-1") == 1);
        CHECK(count("PART=remain_len DATA=-1") == 1);
    }
    SECTION("Fork") {
        CfsTestAccess::handle_status(b, make_cfs_notification(make_flat_fork_box()));
        clear_as_the_menu_does();
        CHECK(count("_BOX_SLOT_CLEAR SLOT=0") == 1);
    }
}

TEST_CASE("CFS Fork: an edit naming no colour keeps the colour the box holds",
          "[ams][cfs][fork][firmware_writeback]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    CfsTestAccess::handle_status(
        b, make_cfs_notification(make_flat_box("PLA", "Polymaker", "PolyLite", "#1A1A1A")));

    SlotInfo edit = b.get_slot_info(0);
    edit.material = "PETG";
    edit.color_rgb = kAmsDefaultSlotColor;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    REQUIRE(b.captured.size() == 1);
    CHECK(b.captured[0].find("COLOR=\"#1A1A1A\"") != std::string::npos);
    CHECK(b.captured[0].find("808080") == std::string::npos);
}

TEST_CASE("CFS a material the box has no code for shows from the lane record",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    const json box = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                          {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"});
    CfsTestAccess::handle_status(b, make_cfs_notification(box));

    SlotInfo edit = b.get_slot_info(0);
    edit.material = "Unobtanium";
    edit.brand = "ACME";
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    for (const auto& gcode : b.captured) {
        CHECK(gcode.find("PART=material_type") == std::string::npos);
    }

    // The record lands, and the box still carries the previous label's code.
    const auto record = CfsTestAccess::get_override(b, 0);
    REQUIRE(record.has_value());
    helix::test::file_override_as_lane_records(b, 0, *record);
    CfsTestAccess::handle_status(b, make_cfs_notification(box));
    CHECK(b.get_slot_info(0).material == "Unobtanium");
    CHECK(b.get_slot_info(0).brand == "ACME");
}

TEST_CASE("CFS a generic code leaves the lane record's brand standing",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    CfsTestAccess::handle_status(b, make_cfs_notification(make_single_unit_box(
                                        {"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"})));

    SlotInfo edit = b.get_slot_info(0);
    edit.material = "PLA";
    edit.brand = "Sunlu";
    edit.color_rgb = 0x00FF00;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    REQUIRE(b.captured[0].find("PART=material_type DATA=000001") != std::string::npos);

    const auto record = CfsTestAccess::get_override(b, 0);
    REQUIRE(record.has_value());
    helix::test::file_override_as_lane_records(b, 0, *record);
    // The box restates the generic code it was given, which names no brand.
    CfsTestAccess::handle_status(
        b, make_cfs_notification(
               make_single_unit_box({"000001", "-1", "-1", "-1"}, {"000FF00", "-1", "-1", "-1"})));
    CHECK(b.get_slot_info(0).material == "PLA");
    CHECK(b.get_slot_info(0).brand == "Sunlu");
    CHECK_FALSE(helix::ams::lane_sources(reg.lane(0)).pending.has_value());
}

TEST_CASE("CFS a user's brand outranks a guess from an unreadable tag",
          "[ams][cfs][filament_slot_override][firmware_writeback][2048]") {
    // A third-party spool's tag the box cannot decode: no material code, and a
    // vender entry that names no vendor. The brand the parse guesses from it is
    // no reading of the spool, so the user's own brand must stand over it.
    std::string vender;
    SECTION("vender reads unknown") {
        vender = "unknown";
    }
    SECTION("vender reads a raw tag UID") {
        vender = "04A1B2C3";
    }

    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    json box = make_single_unit_box({"-1", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"});
    box["T1"]["vender"][0] = vender;
    CfsTestAccess::handle_status(b, make_cfs_notification(box));
    REQUIRE(b.get_slot_info(0).status != SlotStatus::EMPTY);

    SlotInfo edit = b.get_slot_info(0);
    edit.material = "";
    edit.brand = "Anycubic";
    edit.color_rgb = 0xFF0000;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());

    const auto record = CfsTestAccess::get_override(b, 0);
    REQUIRE(record.has_value());
    helix::test::file_override_as_lane_records(b, 0, *record);
    // The box restates the colour it was given and still has no code.
    box["T1"]["color_value"][0] = "0FF0000";
    CfsTestAccess::handle_status(b, make_cfs_notification(box));
    CHECK(b.get_slot_info(0).brand == "Anycubic");
    CHECK(b.get_slot_info(0).color_rgb == 0xFF0000u);
}

TEST_CASE("CFS bypass declaration lives in Moonraker beside the lane records",
          "[ams][cfs][bypass][filament_slot_override]") {
    CfsOverrideRig rig("cfs_bypass_declared_key");
    CfsTestAccess::mark_running(*rig.backend);
    rig.poll(make_single_unit_box({"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"}));
    rig.backend->refresh_lane_records();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(rig.backend->is_bypass_active());
    // A missing key is written once as false, so later polls find it: Moonraker
    // logs each get of a missing key as a request error.
    REQUIRE(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == false);

    SECTION("enable writes the key and disable writes it false") {
        REQUIRE(rig.backend->enable_bypass().success());
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == true);
        // Nothing of the declaration's lands among the lane records.
        CHECK(rig.client.mock_db_get("lane_data", "helix_bypass_declared").is_null());
        REQUIRE(rig.backend->disable_bypass().success());
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == false);
    }

    SECTION("another client's declaration is picked up by the poll") {
        rig.client.mock_db_set("helix-screen", "cfs_bypass_declared", true);
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(rig.backend->is_bypass_active());

        // And its withdrawal, which a build that deletes the key makes too.
        rig.client.mock_db()["helix-screen"].erase("cfs_bypass_declared");
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(rig.backend->is_bypass_active());
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == false);
    }

    SECTION("a seed that fails is tried again by the next poll") {
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        rig.client.mock_db()["helix-screen"].erase("cfs_bypass_declared");
        rig.client.fail_next("server.database.post_item");
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared").is_null());
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == false);
    }

    SECTION("a missing key never overwrites this client's pending declaration") {
        // A read of the seeded key first, so a missing one would be seeded again.
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        rig.client.mock_db()["helix-screen"].erase("cfs_bypass_declared");
        rig.client.defer_next("server.database.post_item");
        REQUIRE(rig.backend->enable_bypass().success());
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        // Nothing written over the declaration still on its way.
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared").is_null());
        rig.client.fire_deferred("server.database.post_item");
        CHECK(rig.client.mock_db_get("helix-screen", "cfs_bypass_declared") == true);
        CHECK(rig.backend->is_bypass_active());
    }

    SECTION("a read older than our own write does not flip the toggle back") {
        REQUIRE(rig.backend->enable_bypass().success());
        CHECK_FALSE(CfsTestAccess::adopt_bypass_declaration(*rig.backend, false));
        CHECK(rig.backend->is_bypass_active());

        // The read that returns the write confirms it; after that a read
        // without the key is another client's withdrawal.
        CfsTestAccess::adopt_bypass_declaration(*rig.backend, true);
        CfsTestAccess::adopt_bypass_declaration(*rig.backend, false);
        CHECK_FALSE(rig.backend->is_bypass_active());
    }

    SECTION("a read issued after this client's write was acked adopts what the key holds") {
        REQUIRE(rig.backend->enable_bypass().success());
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(rig.backend->is_bypass_active());
        // Another screen's write lands after ours: the key now says false.
        rig.client.mock_db_set("helix-screen", "cfs_bypass_declared", false);
        rig.backend->refresh_lane_records();
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(rig.backend->is_bypass_active());
    }

    SECTION("a write that fails leaves the next read in charge") {
        rig.client.fail_next("server.database.post_item");
        REQUIRE(rig.backend->enable_bypass().success());
        helix::ui::UpdateQueue::instance().drain();
        CfsTestAccess::adopt_bypass_declaration(*rig.backend, false);
        CHECK_FALSE(rig.backend->is_bypass_active());
    }
}

TEST_CASE("CFS two color edits in one poll window both survive their echoes",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    CfsOverrideRig rig("cfs_double_color_edit");

    json box_before = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                           {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"});
    rig.poll(box_before);
    REQUIRE(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "101001|0FF5500");

    // The user retunes the colour twice before firmware has echoed either
    // write. Both pushes are in flight at once, so both echoes must be
    // expected simultaneously: the first echo landing after the second push
    // is still OUR write coming home, not a swap.
    SlotInfo edit1;
    edit1.material = "ASA-CF";
    edit1.color_rgb = 0x1A1A1A;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit1);

    SlotInfo edit2;
    edit2.material = "ASA-CF";
    edit2.color_rgb = 0x2B2B2B;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit2);

    auto staged = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->color_rgb == 0x2B2B2Bu);

    // Polls before either echo: firmware still reports the OLD colour.
    rig.poll(box_before);
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

    // First write lands: the generic ASA-CF code and colour 01A1A1A. The
    // second is still in flight, then its record lands.
    rig.poll(make_single_unit_box({"000033", "101001", "101001", "101001"},
                                  {"01A1A1A", "0FFFFFF", "00A2989", "0C12E1F"}));
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    rig.record_lands();

    // Second write lands: colour 02B2B2B, the value the user last chose.
    rig.poll(make_single_unit_box({"000033", "101001", "101001", "101001"},
                                  {"02B2B2B", "0FFFFFF", "00A2989", "0C12E1F"}));
    auto settled = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(settled.has_value());
    CHECK(settled->color_rgb == 0x2B2B2Bu);
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "000033|02B2B2B");

    // With the edit settled, a genuine swap is detected normally.
    rig.poll(make_single_unit_box({"102001", "101001", "101001", "101001"},
                                  {"000FF00", "0FFFFFF", "00A2989", "0C12E1F"}));
    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
}

TEST_CASE("CFS a first edit's echo after the second edit's record is no swap",
          "[ams][cfs][filament_slot_override][firmware_writeback]") {
    CfsOverrideRig rig("cfs_quick_edits");
    json box_before = make_single_unit_box({"101001", "101001", "101001", "101001"},
                                           {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"});
    rig.poll(box_before);

    SlotInfo edit1 = rig.backend->get_slot_info(0);
    edit1.color_rgb = 0x1A1A1A;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit1);
    SlotInfo edit2 = rig.backend->get_slot_info(0);
    edit2.color_rgb = 0x2B2B2B;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit2);

    // The second edit's record lands first and ends its Pending; then the box
    // restates the first edit, then the second.
    rig.record_lands();
    REQUIRE_FALSE(helix::ams::lane_sources(rig.backend->lane_id(0)).pending.has_value());
    rig.poll(make_single_unit_box({"101001", "101001", "101001", "101001"},
                                  {"01A1A1A", "0FFFFFF", "00A2989", "0C12E1F"}));
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    rig.poll(make_single_unit_box({"101001", "101001", "101001", "101001"},
                                  {"02B2B2B", "0FFFFFF", "00A2989", "0C12E1F"}));
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    CHECK(rig.backend->get_slot_info(0).color_rgb == 0x2B2B2Bu);

    // The box restated the last write, so a change from here is a swap.
    rig.poll(make_single_unit_box({"102001", "101001", "101001", "101001"},
                                  {"000FF00", "0FFFFFF", "00A2989", "0C12E1F"}));
    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
}

TEST_CASE("CFS flat-schema fingerprint change clears override (hardware swap detected)",
          "[ams][cfs][flat][filament_slot_override]") {
    CfsOverrideRig rig("cfs_flat_swap_clears");

    // Seed override AND the corresponding DB record so the swap's clear deletes
    // something observable, matching the stock-schema test above.
    rig.client.mock_db_set(
        "lane_data", "lane1",
        json{{"vendor", "Polymaker"}, {"spool_id", 42}, {"material", "PLA"}, {"color", "#FF5500"}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spool_name = "PolyLite Orange";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    CfsTestAccess::seed_override(*rig.backend, 0, ovr);

    // First flat frame establishes the baseline from bay 0's identity. No clear.
    json box1 = make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500");
    rig.poll(box1);

    // Pins what the flat feed builds a fingerprint from: material and
    // colour, the fields the insert rule compares.
    REQUIRE(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|FF5500");
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    REQUIRE(!rig.client.mock_db_get("lane_data", "lane1").is_null());

    // Same identity again: the same spool re-observed, the override stands.
    rig.poll(box1);
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

    // A different identity is a different physical spool.
    json box2 = make_flat_box("PETG", "Bambu", "Basic Green", "#00FF00");
    rig.poll(box2);

    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PETG|00FF00");
    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    CHECK(rig.client.mock_db_get("lane_data", "lane1").is_null());
}

TEST_CASE("CFS flat-schema bay with no identity is not a fingerprint signal",
          "[ams][cfs][flat][filament_slot_override]") {
    CfsOverrideRig rig("cfs_flat_identity_less_noop");

    rig.client.mock_db_set("lane_data", "lane1", json{{"vendor", "Polymaker"}, {"spool_id", 42}});

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    CfsTestAccess::seed_override(*rig.backend, 0, ovr);

    json box1 = make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500");
    rig.poll(box1);
    REQUIRE(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|FF5500");

    // Bay 0 occupied but carrying no identity ("None" is this module's spelling
    // of absent): an empty fingerprint, which must not touch the baseline or
    // clear: the contract the stock schema's sentinels hold. A frame that
    // could not read the tag must not mask the swap the next good read reports.
    json unreadable = make_flat_box("None", "None", "None", "None");
    rig.poll(unreadable);
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|FF5500");
    CHECK(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    CHECK(!rig.client.mock_db_get("lane_data", "lane1").is_null());

    // The next good read matches the baseline: no clear, no corrupted state.
    rig.poll(box1);
    CHECK(CfsTestAccess::get_override(*rig.backend, 0).has_value());
}

TEST_CASE("CFS flat-schema identity writeback echo does not self-wipe the override",
          "[ams][cfs][flat][filament_slot_override][firmware_writeback]") {
    CfsOverrideRig rig("cfs_flat_echo_survives");

    // Fork dialect baseline from the tag's own identity.
    json box_before = make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500");
    rig.poll(box_before);
    REQUIRE(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|FF5500");

    // User assigns a new identity. The fork branch pushes _BOX_SLOT_SET, whose
    // values box.py echoes back in a later status frame.
    SlotInfo edit;
    edit.material = "asa-cf";
    edit.brand = "Polymaker";
    edit.spool_name = "PolyLite ASA";
    edit.color_rgb = 0x1A1A1A;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit);

    // The record carries the material as the module stores it, uppercased.
    auto staged = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(staged.has_value());
    REQUIRE(staged->material == "ASA-CF");
    rig.record_lands();

    // Polls before the echo lands read the OLD identity: unchanged, no clear.
    rig.poll(box_before);
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

    // The echo reports exactly what we pushed: material uppercased by
    // slot_set_gcode, color in the #RRGGBB form it wrote.
    json box_echo = make_flat_box("ASA-CF", "Polymaker", "PolyLite ASA", "#1A1A1A");
    rig.poll(box_echo);

    auto after_echo = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(after_echo.has_value());
    CHECK(after_echo->material == "ASA-CF");
    CHECK(rig.backend->get_slot_info(0).material == "ASA-CF");
    CHECK(after_echo->color_rgb == 0x1A1A1Au);
    // The baseline advanced to the echoed fingerprint, so a later genuine swap
    // is still measured against firmware truth.
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "ASA-CF|1A1A1A");

    // A genuine swap after the echo still clears the override.
    rig.poll(make_flat_box("PETG", "Bambu", "Basic Green", "#00FF00"));
    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
}

TEST_CASE("CFS flat-schema an edit the box never received is refused and saves nothing",
          "[ams][cfs][flat][filament_slot_override]") {
    CfsOverrideRig<FlatFailDispatchCfs> rig("cfs_flat_dispatch_fails");

    json box_before = make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500");
    rig.poll(box_before);

    SlotInfo edit;
    edit.material = "asa-cf";
    edit.brand = "Polymaker";
    edit.spool_name = "PolyLite ASA";
    edit.color_rgb = 0x1A1A1A;
    const auto err = rig.backend->commit_user_edit(0, rig.backend->get_slot_info(0), edit);

    CHECK_FALSE(err.success());
    // The record, if the box's own reading was mirrored into one, still
    // carries the box's identity.
    const auto record = CfsTestAccess::get_override(*rig.backend, 0);
    CHECK((!record.has_value() || record->material == "PLA"));
    CHECK_FALSE(helix::ams::lane_sources(rig.backend->lane_id(0)).pending.has_value());
    CHECK(rig.backend->get_slot_info(0).material == "PLA");
}

TEST_CASE("CFS flat-schema two edits in one poll window both survive their echoes",
          "[ams][cfs][flat][filament_slot_override][firmware_writeback]") {
    CfsOverrideRig rig("cfs_flat_double_edit");

    json box_before = make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500");
    rig.poll(box_before);
    REQUIRE(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|FF5500");

    // Two identity writes dispatched before firmware has echoed either: the
    // first write's echo is still OUR value coming home when it lands after
    // the second push, and must not read as a swap that wipes the edit.
    SlotInfo edit1;
    edit1.material = "asa-cf";
    edit1.brand = "Polymaker";
    edit1.spool_name = "PolyLite ASA";
    edit1.color_rgb = 0x1A1A1A;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit1);

    SlotInfo edit2;
    edit2.material = "petg";
    edit2.brand = "Bambu";
    edit2.spool_name = "Basic Green";
    edit2.color_rgb = 0x2B2B2B;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit2);

    auto staged = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(staged.has_value());
    CHECK(staged->material == "PETG");

    // Firmware still reporting the pre-edit identity: Unchanged.
    rig.poll(box_before);
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

    // First write's echo (material uppercased by _BOX_SLOT_SET).
    rig.poll(make_flat_box("ASA-CF", "Polymaker", "PolyLite ASA", "#1A1A1A"));
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    rig.record_lands();

    // Second write's echo: the identity the user last chose.
    rig.poll(make_flat_box("PETG", "Bambu", "Basic Green", "#2B2B2B"));
    auto settled = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(settled.has_value());
    CHECK(settled->material == "PETG");
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PETG|2B2B2B");

    // The edit settled: a genuine swap clears normally.
    rig.poll(make_flat_box("ABS", "Prusa", "Prusa Orange", "#FF8800"));
    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
}

TEST_CASE("CFS writes no lane record before the first read of them lands",
          "[ams][cfs][filament_slot_override]") {
    MockPrinter mock_printer;
    helix::ams::FilamentSlotOverride saved;
    saved.brand = "Polymaker";
    saved.spoolman_id = 42;
    saved.material = "PLA";
    saved.color_rgb = 0xFF5500;
    saved.color_set = true;
    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    helix::ams::to_lane_data_record(0, saved));

    helix::test::RegisteredBackend<AmsBackendCfs> backend(&mock_printer.api, nullptr);
    CfsTestAccess::call_on_started_unread(*backend);
    // A box frame beats the read: the bay is loaded and states a colour.
    CfsTestAccess::handle_status(
        *backend, make_cfs_notification(make_single_unit_box({"101001", "-1", "-1", "-1"},
                                                             {"0FF5500", "-1", "-1", "-1"})));

    const auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(!stored.is_null());
    CHECK(stored.value("spool_id", 0) == 42);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE("CFS restart compares against the fingerprint the record carried",
          "[ams][cfs][flat][filament_slot_override]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    json box_f1 = make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500");
    json box_f2 = make_flat_box("PETG", "Bambu", "Basic Green", "#00FF00");

    // A record as a session running older code left it: a user override with
    // no fingerprint. Session 1 boots on it, observes the bay, and the
    // observation must persist into the record: two backends over one mock
    // DB stand in for two app lifetimes.
    helix::ams::FilamentSlotOverride saved;
    saved.brand = "Polymaker";
    saved.spoolman_id = 42;
    saved.material = "PLA";
    saved.color_rgb = 0xFF5500;
    saved.color_set = true;
    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    helix::ams::to_lane_data_record(0, saved));
    {
        helix::test::RegisteredBackend<AmsBackendCfs> session1(&api, nullptr);
        CfsTestAccess::call_on_started(*session1);
        // The record on the wire loaded as this session's override.
        REQUIRE(CfsTestAccess::get_override(*session1, 0).has_value());
        CfsTestAccess::handle_status(*session1, make_cfs_notification(box_f1));
        // The write it made re-reads the records through the update queue.
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
        auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
        REQUIRE(!stored.is_null());
        REQUIRE(stored.contains("helix_fingerprint"));
        CHECK(stored.at("helix_fingerprint") == "PLA|FF5500");
    }

    SECTION("a swap made while the app was down clears the override") {
        helix::test::RegisteredBackend<AmsBackendCfs> session2(&api, nullptr);
        CfsTestAccess::call_on_started(*session2);
        // The loaded record's fingerprint is the baseline, so the first frame
        // after restart is a comparison, not a first observation.
        REQUIRE(CfsTestAccess::get_override(*session2, 0).has_value());
        CfsTestAccess::handle_status(*session2, make_cfs_notification(box_f2));
        // The write it made re-reads the records through the update queue.
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
        CHECK(CfsTestAccess::last_rfid_uid(*session2, 0) == "PETG|00FF00");
        CHECK_FALSE(CfsTestAccess::get_override(*session2, 0).has_value());
        CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    }

    SECTION("the same spool across a restart keeps the override") {
        helix::test::RegisteredBackend<AmsBackendCfs> session2(&api, nullptr);
        CfsTestAccess::call_on_started(*session2);
        CfsTestAccess::handle_status(*session2, make_cfs_notification(box_f1));
        // The write it made re-reads the records through the update queue.
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
        auto ovr = CfsTestAccess::get_override(*session2, 0);
        REQUIRE(ovr.has_value());
        CHECK(ovr->brand == "Polymaker");
        CHECK(!mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    }

    SECTION("a record without a stored fingerprint stays a first-observation baseline") {
        // The shape every record written before the field existed has.
        mock_printer.client.mock_db_set("lane_data", "lane1",
                                        helix::ams::to_lane_data_record(0, saved));
        helix::test::RegisteredBackend<AmsBackendCfs> session2(&api, nullptr);
        CfsTestAccess::call_on_started(*session2);
        CfsTestAccess::handle_status(*session2, make_cfs_notification(box_f2));
        // The write it made re-reads the records through the update queue.
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
        // Baseline, not Changed: the identity differs from the record's data,
        // but with no stored fingerprint there is nothing to compare against.
        auto ovr = CfsTestAccess::get_override(*session2, 0);
        REQUIRE(ovr.has_value());
        CHECK(ovr->brand == "Polymaker");
        // The baseline observation itself heals the fingerprint in, so the
        // NEXT restart compares against this spool.
        auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
        REQUIRE(!stored.is_null());
        REQUIRE(stored.contains("helix_fingerprint"));
        CHECK(stored.at("helix_fingerprint") == "PETG|00FF00");
    }
    // The last session's poll reads (records and the bypass key) answer
    // through the queue after its backend is gone; settle them here.
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
}

TEST_CASE("CFS fingerprint shape names its schema only when unambiguous",
          "[ams][cfs][filament_slot_override]") {
    using helix::printer::CfsSchema;
    // Stock colour_value is "0RRGGBB"; a stock material_type is a numeric code.
    CHECK(AmsBackendCfs::fingerprint_schema("101001|0FF5500") == CfsSchema::Stock);
    CHECK(AmsBackendCfs::fingerprint_schema("unknown|01A1A1A") == CfsSchema::Stock);
    CHECK(AmsBackendCfs::fingerprint_schema("|0FF5500") == CfsSchema::Stock);
    CHECK(AmsBackendCfs::fingerprint_schema("101001|") == CfsSchema::Stock);
    // Six hex digits of colour are flat's spelling whatever the material.
    CHECK(AmsBackendCfs::fingerprint_schema("101001|FF0000") == CfsSchema::Flat);
    CHECK(AmsBackendCfs::fingerprint_schema("123|FF0000") == CfsSchema::Flat);
    // The flat composite carries six hex digits of colour.
    CHECK(AmsBackendCfs::fingerprint_schema("PLA|FF5500") == CfsSchema::Flat);
    CHECK(AmsBackendCfs::fingerprint_schema("|FF5500") == CfsSchema::Flat);
    // Readings both schemas can produce name neither.
    CHECK_FALSE(AmsBackendCfs::fingerprint_schema("PLA|").has_value());
    CHECK_FALSE(AmsBackendCfs::fingerprint_schema("unknown|").has_value());
    CHECK_FALSE(AmsBackendCfs::fingerprint_schema("").has_value());
    CHECK_FALSE(AmsBackendCfs::fingerprint_schema("PLA").has_value());
    CHECK_FALSE(AmsBackendCfs::fingerprint_schema("PLA|eSUN|Black PLA|111111").has_value());
}

TEST_CASE("CFS stock to flat schema switch keeps overrides and still detects swaps",
          "[ams][cfs][flat][filament_slot_override]") {
    CfsOverrideRig rig("cfs_schema_switch_stock_to_flat");

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    CfsTestAccess::seed_override(*rig.backend, 0, ovr);

    rig.poll(make_single_unit_box({"101001", "101001", "101001", "101001"},
                                  {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"}));
    REQUIRE(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "101001|0FF5500");
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

    // The box comes back speaking the flat schema about the same spool. A
    // stock baseline says nothing about a flat reading, so this is a first
    // observation, not a swap.
    json same_spool = make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500");
    rig.poll(same_spool);
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|FF5500");
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    CHECK(CfsTestAccess::get_override(*rig.backend, 0)->brand == "Polymaker");

    // A real material change under the new schema still clears it.
    rig.poll(make_flat_box("PETG", "Bambu", "Basic Green", "#00FF00"));
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PETG|00FF00");
    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
}

TEST_CASE("CFS flat to stock schema switch keeps overrides and still detects swaps",
          "[ams][cfs][flat][filament_slot_override]") {
    CfsOverrideRig rig("cfs_schema_switch_flat_to_stock");

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    CfsTestAccess::seed_override(*rig.backend, 0, ovr);

    rig.poll(make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500"));
    REQUIRE(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|FF5500");
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

    // A T<n> frame returns the box to the stock schema.
    rig.poll(make_single_unit_box({"101001", "101001", "101001", "101001"},
                                  {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"}));
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "101001|0FF5500");
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    CHECK(CfsTestAccess::get_override(*rig.backend, 0)->brand == "Polymaker");

    rig.poll(make_single_unit_box({"102001", "101001", "101001", "101001"},
                                  {"000FF00", "0FFFFFF", "00A2989", "0C12E1F"}));
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "102001|000FF00");
    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
}

TEST_CASE("CFS colour change across a schema switch is a swap",
          "[ams][cfs][flat][filament_slot_override]") {
    CfsOverrideRig rig("cfs_schema_switch_colour_swap");

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    ovr.material = "PLA";
    ovr.color_rgb = 0xFF5500;
    CfsTestAccess::seed_override(*rig.backend, 0, ovr);

    SECTION("stock to flat") {
        rig.poll(make_single_unit_box({"101001", "101001", "101001", "101001"},
                                      {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"}));
        REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

        // The spool was swapped while the firmware changed: the flat reading
        // is a different colour, which no schema change explains.
        rig.poll(make_flat_box("PLA", "Polymaker", "PolyLite Green", "#00FF00"));
        CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|00FF00");
        CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    }

    SECTION("flat to stock") {
        rig.poll(make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500"));
        REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

        rig.poll(make_single_unit_box({"101001", "101001", "101001", "101001"},
                                      {"000FF00", "0FFFFFF", "00A2989", "0C12E1F"}));
        CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "101001|000FF00");
        CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    }
}

TEST_CASE("CFS reading either schema could spell compares against a cross-schema baseline",
          "[ams][cfs][flat][filament_slot_override]") {
    CfsOverrideRig rig("cfs_schema_switch_ambiguous_reading");

    helix::ams::FilamentSlotOverride ovr;
    ovr.brand = "Polymaker";
    ovr.spoolman_id = 42;
    CfsTestAccess::seed_override(*rig.backend, 0, ovr);

    rig.poll(make_flat_box("PLA", "Polymaker", "PolyLite Orange", "#FF5500"));
    REQUIRE(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "PLA|FF5500");
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 0).has_value());

    // A stock frame reading "unknown|" for the bay: no colour to compare, and
    // a shape that does not name the stock schema, so it is not grounds to
    // drop the baseline. It compares as a different spool.
    rig.poll(make_single_unit_box({"unknown", "101001", "101001", "101001"},
                                  {"-1", "0FFFFFF", "00A2989", "0C12E1F"}));
    CHECK(CfsTestAccess::last_rfid_uid(*rig.backend, 0) == "unknown|");
    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
}

TEST_CASE("CFS persisted fingerprint from the other schema is no baseline after restart",
          "[ams][cfs][flat][filament_slot_override]") {
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    // A record a stock session persisted, loaded by a session whose box now
    // speaks the flat schema.
    helix::ams::FilamentSlotOverride saved;
    saved.brand = "Polymaker";
    saved.spoolman_id = 42;
    saved.material = "PLA";
    saved.color_rgb = 0xFF5500;
    saved.color_set = true;
    saved.fingerprint = "101001|0FF5500";
    mock_printer.client.mock_db_set("lane_data", "lane1",
                                    helix::ams::to_lane_data_record(0, saved));

    helix::test::RegisteredBackend<AmsBackendCfs> session(&api, nullptr);
    CfsTestAccess::call_on_started(*session);
    REQUIRE(CfsTestAccess::get_override(*session, 0).has_value());
    REQUIRE(CfsTestAccess::last_rfid_uid(*session, 0) == "101001|0FF5500");

    CfsTestAccess::handle_status(*session, make_cfs_notification(make_flat_box(
                                               "PLA", "Polymaker", "PolyLite Orange", "#FF5500")));

    // The write it made re-reads the records through the update queue.

    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    REQUIRE(CfsTestAccess::get_override(*session, 0).has_value());
    CHECK(CfsTestAccess::get_override(*session, 0)->brand == "Polymaker");

    // The record now carries the flat fingerprint, so the next restart
    // compares like with like.
    auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(!stored.is_null());
    REQUIRE(stored.contains("helix_fingerprint"));
    CHECK(stored.at("helix_fingerprint") == "PLA|FF5500");

    CfsTestAccess::handle_status(
        *session, make_cfs_notification(make_flat_box("PETG", "Bambu", "Basic Green", "#00FF00")));

    // The write it made re-reads the records through the update queue.

    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK_FALSE(CfsTestAccess::get_override(*session, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());
    // The last session's poll reads (records and the bypass key) answer
    // through the queue after its backend is gone; settle them here.
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
}
// =============================================================================
// Presence: `remain_len` LATCHES after a tagged spool is pulled, so it cannot
// be an unconditional presence signal. It exists only to cover UNTAGGED spools,
// which report no RFID payload at all — see parse_box_status.
// =============================================================================

TEST_CASE("CFS parse: tagged spool removal reads EMPTY despite latched remain_len",
          "[ams][cfs][presence]") {
    // Live K2 T1 slot 4 (index 3), physically empty: vender correctly reads the
    // "none" sentinel while remain_len/color_value/material_type all stay
    // latched at the removed spool's values.
    json box = make_unit_box_explicit(
        /*material_types=*/{"unknown", "unknown", "101001", "101001"},
        /*color_values=*/{"0FFFFFF", "01A1A1A", "01A1A1A", "0C12E1F"},
        /*venders=*/{"unknown", "unknown", "unknown", "none"},
        /*remain_lens=*/{"100", "0", "46", "50"});

    auto info = AmsBackendCfs::parse_box_status(box);
    REQUIRE(info.units.size() == 1);

    SECTION("removed tagged bay is EMPTY, not pinned AVAILABLE by latched length") {
        CHECK(info.units[0].slots[3].status == SlotStatus::EMPTY);
        // Latched display fields are scrubbed so the empty bay renders blank.
        CHECK(info.units[0].slots[3].material.empty());
        CHECK(info.units[0].slots[3].remaining_length_m == 0.0f);
    }
    SECTION("seated bays are unaffected") {
        CHECK(info.units[0].slots[0].status == SlotStatus::AVAILABLE);
        CHECK(info.units[0].slots[1].status == SlotStatus::AVAILABLE);
        CHECK(info.units[0].slots[2].status == SlotStatus::AVAILABLE);
    }
    SECTION("a seated bay reporting remain_len 0 stays AVAILABLE on its vender") {
        // Slot 1 is spooled out but still physically seated — vender says so.
        CHECK(info.units[0].slots[1].status == SlotStatus::AVAILABLE);
    }
}

TEST_CASE("CFS parse: untagged spool with remaining length stays PRESENT", "[ams][cfs][presence]") {
    // Regression guard for 65b3a1b8d. An untagged 3rd-party spool has no RFID
    // vendor and no RFID payload, but the measuring wheel reports real length.
    // Keying presence on `vender` alone — or dropping remain_len outright —
    // would wrongly parse these EMPTY.
    SECTION("hard sentinels (-1) in material/color") {
        json box =
            make_unit_box_explicit({"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"},
                                   {"none", "none", "none", "none"}, {"46", "-1", "-1", "-1"});
        auto info = AmsBackendCfs::parse_box_status(box);
        REQUIRE(info.units.size() == 1);
        CHECK(info.units[0].slots[0].status == SlotStatus::AVAILABLE);
        CHECK(info.units[0].slots[1].status == SlotStatus::EMPTY);
    }

    SECTION("'unknown' in material/color is also a no-payload sentinel") {
        json box = make_unit_box_explicit(
            {"unknown", "unknown", "-1", "-1"}, {"unknown", "unknown", "-1", "-1"},
            {"none", "none", "none", "none"}, {"46", "0", "-1", "-1"});
        auto info = AmsBackendCfs::parse_box_status(box);
        REQUIRE(info.units.size() == 1);
        CHECK(info.units[0].slots[0].status == SlotStatus::AVAILABLE);
        CHECK(info.units[0].slots[1].status == SlotStatus::EMPTY);
    }

    SECTION("a genuinely empty never-tagged bay is EMPTY") {
        json box =
            make_unit_box_explicit({"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"},
                                   {"none", "none", "none", "none"}, {"-1", "-1", "-1", "-1"});
        auto info = AmsBackendCfs::parse_box_status(box);
        REQUIRE(info.units.size() == 1);
        CHECK(info.units[0].slots[0].status == SlotStatus::EMPTY);
    }
}

TEST_CASE("CFS clears the stale lane_data record when a tagged spool is removed",
          "[ams][cfs][presence][filament_slot_override]") {
    CfsOverrideRig rig("cfs_removal_clears");

    // Slot 3 seated with a tagged spool. The auto-mirror publishes firmware
    // truth to lane4 so OrcaSlicer can see it.
    json box_seated = make_unit_box_explicit(
        {"unknown", "unknown", "101001", "101001"}, {"0FFFFFF", "01A1A1A", "01A1A1A", "0C12E1F"},
        {"unknown", "unknown", "unknown", "unknown"}, {"100", "0", "46", "50"});
    rig.poll(box_seated);

    REQUIRE(rig.backend->get_slot_info(3).status == SlotStatus::AVAILABLE);
    auto seated_record = rig.client.mock_db_get("lane_data", "lane4");
    REQUIRE(!seated_record.is_null());

    // Spool pulled. `vender` drops to the sentinel; everything else latches.
    // The RFID fingerprint is therefore UNCHANGED — check_hardware_event_clear
    // can never fire here, which is exactly why removal needs its own path.
    json box_removed = make_unit_box_explicit(
        {"unknown", "unknown", "101001", "101001"}, {"0FFFFFF", "01A1A1A", "01A1A1A", "0C12E1F"},
        {"unknown", "unknown", "unknown", "none"}, {"100", "0", "46", "50"});
    rig.poll(box_removed);

    SECTION("slot reads EMPTY and is not promoted back by the stale override") {
        CHECK(rig.backend->get_slot_info(3).status == SlotStatus::EMPTY);
    }
    SECTION("the auto-mirrored override is erased") {
        CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 3).has_value());
    }
    SECTION("the lane_data record is deleted, and stays deleted across polls") {
        CHECK(rig.client.mock_db_get("lane_data", "lane4").is_null());
        for (int i = 0; i < 3; ++i) {
            rig.poll(box_removed);
            CHECK(rig.client.mock_db_get("lane_data", "lane4").is_null());
            CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 3).has_value());
        }
    }
    SECTION("neighbouring seated slots keep their records") {
        CHECK_FALSE(rig.client.mock_db_get("lane_data", "lane3").is_null());
    }
}

// =============================================================================
// Runout vs the remembered Spoolman link (#1390).
//
// filament_runout (box.filament_useup) is box-wide and STICKY: set by "spool
// used up", cleared only by a successful extrude. clear_stale_override_on_
// removal_locked deliberately retains any override carrying identity, so an
// override's Spoolman id survived the exhausted spool being pulled - and was
// re-asserted onto whatever fresh spool the user loaded next. The lane that
// ran out must be captured at the runout edge (current_slot is gone by the
// time the bay reads EMPTY) and exactly that lane's id drops, once.
// =============================================================================

namespace {

// Seat all four bays, bay D (global slot 3 / lane 4) feeding, no runout.
json make_runout_seated_box(int useup, const std::string& active) {
    return make_unit_box_explicit(
        /*material_types=*/{"unknown", "unknown", "101001", "101001"},
        /*color_values=*/{"0FFFFFF", "01A1A1A", "01A1A1A", "0C12E1F"},
        /*venders=*/{"unknown", "unknown", "unknown", "unknown"},
        /*remain_lens=*/{"100", "0", "46", "50"}, useup, active);
}

// Bay D emptied: vender drops to the sentinel, RFID payload stays latched (so
// no fingerprint change ever fires check_hardware_event_clear - the removal
// path these tests exercise is exactly the one that must NOT clear identity).
json make_runout_removed_box(int useup, const std::string& active) {
    json box = make_runout_seated_box(useup, active);
    box["T1"]["vender"] = json::array({"unknown", "unknown", "unknown", "none"});
    return box;
}

// Link bay D's lane to Spoolman spool 137 the way the application does: the
// user states the binding, and the server states what spool 137 is. Binding
// and identity are separate statements - a commit that changes spoolman_id
// declares the binding alone, because the brand, colour and material that ride
// in with a link are the server's word and not a value anyone chose.
void link_lane_four_to_spool_137(AmsBackendCfs& backend) {
    SlotInfo edit = backend.get_slot_info(3);
    edit.material = "ASA-CF";
    edit.brand = "Elegoo";
    edit.spool_name = "Black ASA";
    edit.color_rgb = 0x1A1A1A;
    edit.spoolman_id = 137;
    edit.spoolman_filament_id = 99;
    edit.spoolman_vendor_id = 21;
    helix::test::edit_slot_as_user(backend, 3, edit);

    SpoolInfo spool;
    spool.id = 137;
    spool.filament_id = 99;
    spool.vendor_id = 21;
    spool.vendor = "Elegoo";
    spool.filament_name = "Black ASA";
    spool.material = "ASA-CF";
    spool.color_hex = "1A1A1A";
    helix::test::spool_states(backend, 3, spool);
}

} // namespace

TEST_CASE("CFS repoll re-lands a linked spool's filament definition id on the lane",
          "[ams][cfs][filament_slot_override][1632]") {
    CfsOverrideRig rig("cfs_filament_id_repaint");

    rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));
    link_lane_four_to_spool_137(*rig.backend);
    REQUIRE(rig.backend->get_slot_info(3).spoolman_filament_id == 99);

    // Every poll replaces the parsed units wholesale, wiping every
    // firmware-sourced field off the live slot. The convergence repaint must
    // put the linked spool's filament definition id back beside its spool id.
    for (int i = 0; i < 2; ++i) {
        rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));
        const auto info = rig.backend->get_slot_info(3);
        CHECK(info.spoolman_id == 137);
        CHECK(info.spoolman_filament_id == 99);
    }
}

TEST_CASE("CFS empty bay without a runout edge keeps the Spoolman link",
          "[ams][cfs][filament_slot_override][1390]") {
    CfsOverrideRig rig("cfs_no_edge_keeps_link");

    // The transient-unreadable-tag protection from clear_stale_override_on_
    // removal_locked must keep working: an EMPTY poll alone, with no captured
    // runout episode, never strips a link.
    SECTION("no runout observed at all (latch 0 throughout)") {
        rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));
        link_lane_four_to_spool_137(*rig.backend);

        for (int i = 0; i < 2; ++i) {
            rig.poll(make_runout_removed_box(/*useup=*/0, /*active=*/"None"));
            CHECK(CfsTestAccess::get_override(*rig.backend, 3)->spoolman_id == 137);
        }
    }

    SECTION("sticky latch with no observed edge (first sighting already 1)") {
        // App started while the latch was already tripped, or the rise was
        // never observed: there is no 0 -> 1 transition, so no episode.
        rig.poll(make_runout_seated_box(/*useup=*/1, /*active=*/"D"));
        link_lane_four_to_spool_137(*rig.backend);
        rig.poll(make_runout_removed_box(/*useup=*/1, /*active=*/"None"));

        CHECK(CfsTestAccess::get_override(*rig.backend, 3)->spoolman_id == 137);
    }
}

TEST_CASE("CFS runout on one lane does not strip another lane's link",
          "[ams][cfs][filament_slot_override][1390]") {
    CfsOverrideRig rig("cfs_wrong_lane_keeps_link");

    // Lane 2 (bay B) is the feeding lane this print.
    rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"B"));

    // Lane 4 (bay D) idles with its own link.
    link_lane_four_to_spool_137(*rig.backend);

    // Lane 2 runs out; the edge captures slot 1 (bay B), not slot 3 (bay D).
    rig.poll(make_runout_seated_box(/*useup=*/1, /*active=*/"B"));

    // The user empties lane 4 for an unrelated reason while lane 2's episode
    // is armed: lane 4's link must survive.
    rig.poll(make_runout_removed_box(/*useup=*/1, /*active=*/"B"));

    auto ovr = CfsTestAccess::get_override(*rig.backend, 3);
    REQUIRE(ovr.has_value());
    CHECK(ovr->spoolman_id == 137);
    CHECK(ovr->spoolman_vendor_id == 21);
    CHECK(rig.backend->get_slot_info(3).spoolman_id == 137);
    CHECK(rig.client.mock_db_get("lane_data", "lane4").value("spool_id", 0) == 137);
}

TEST_CASE("CFS runout strip fires once per episode", "[ams][cfs][filament_slot_override][1390]") {
    CfsOverrideRig rig("cfs_runout_strip_one_shot");

    // Full episode: edge while lane 4 feeds, bay D then reads EMPTY.
    rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));
    link_lane_four_to_spool_137(*rig.backend);
    rig.poll(make_runout_seated_box(/*useup=*/1, /*active=*/"D"));
    rig.poll(make_runout_removed_box(/*useup=*/1, /*active=*/"None"));
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 3)->spoolman_id == 0);

    // The user links the fresh spool by hand while the sticky latch is still
    // tripped. A later transient EMPTY read of the same bay must not strip
    // the new link: the episode was consumed by the first strip.
    link_lane_four_to_spool_137(*rig.backend);
    REQUIRE(CfsTestAccess::get_override(*rig.backend, 3)->spoolman_id == 137);

    for (int i = 0; i < 2; ++i) {
        rig.poll(make_runout_removed_box(/*useup=*/1, /*active=*/"None"));
        CHECK(CfsTestAccess::get_override(*rig.backend, 3)->spoolman_id == 137);
    }

    // The latch finally clears (fresh spool feeding) and the bay goes empty
    // again - a deliberate unload, not a runout: still no strip.
    rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));
    rig.poll(make_runout_removed_box(/*useup=*/0, /*active=*/"None"));
    CHECK(CfsTestAccess::get_override(*rig.backend, 3)->spoolman_id == 137);
}

TEST_CASE("CFS: a labeled untagged spool stays AVAILABLE while it is seated",
          "[ams][cfs][presence][filament_slot_override]") {
    // The other half of the ghost rule. A user-labeled spool must render solid
    // while it is physically in the bay and ghost only once pulled, so presence
    // has to come from a live signal rather than from the assignment.
    //
    // `vender` is that signal: on CFS 1.1.3 it reports occupancy for ANY seated
    // spool, tagged or not. Verified on a K2 Plus carrying only third-party
    // filament — both occupied bays read vender "unknown" with no Creality RFID
    // in the machine, while both empty bays read "none".
    //
    // material_type here is the code our own identity push wrote (#968), not one
    // read off a tag. That suppresses the untagged remain_len fallback, which is
    // exactly the case the removed override->AVAILABLE promotion used to cover.
    CfsOverrideRig rig("cfs_labeled_untagged_seated");

    json box_seated =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
    rig.poll(box_seated);

    SlotInfo edit;
    edit.material = "ASA-GF";
    edit.brand = "Ambrosia";
    edit.spool_name = "Black ASA-GF";
    edit.color_rgb = 0x000000;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit);
    rig.poll(box_seated);

    SECTION("seated + labeled renders solid, not ghosted") {
        CHECK(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);
        CHECK(rig.backend->get_slot_info(0).material == "ASA-GF");
    }

    SECTION("pulling it ghosts the lane: EMPTY status, identity intact") {
        json box_pulled =
            make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                                   {"none", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
        rig.poll(box_pulled);
        CHECK(rig.backend->get_slot_info(0).status == SlotStatus::EMPTY);
        auto ovr = CfsTestAccess::get_override(*rig.backend, 0);
        REQUIRE(ovr.has_value());
        CHECK(ovr->material == "ASA-GF");
    }
}

TEST_CASE("CFS: labeling an untagged bay does not blank it on vender-sentinel firmware",
          "[ams][cfs][presence][filament_slot_override]") {
    // The sibling of "a labeled untagged spool stays AVAILABLE while it is
    // seated", for the firmware that case does NOT cover.
    //
    // There, `vender` reports occupancy for any seated spool, so presence never
    // consults the untagged remain_len fallback. On firmware where `vender`
    // stays sentinel for an untagged spool — the #1077 population the fallback
    // was written for — that fallback is the ONLY thing keeping the bay
    // visible, and labeling used to switch it off: the label is written to
    // `material_type` (#968), firmware echoes it back, and a non-sentinel
    // material_type reads as tag payload. Naming your spool made it vanish.
    CfsOverrideRig rig("cfs_label_untagged_vender_sentinel");

    // Untagged 3rd-party spool in bay A: no vendor, no RFID payload, real
    // length off the measuring wheel. `same_material` supplies a code the
    // firmware itself reported, which is the only vocabulary the identity push
    // is allowed to write back.
    auto box_with_group = [](const std::vector<std::string>& materials) {
        json box =
            make_unit_box_explicit(materials, {"-1", "-1", "-1", "-1"},
                                   {"none", "none", "none", "none"}, {"46", "-1", "-1", "-1"});
        box["same_material"] =
            json::array({json::array({"101001", "0FF0000", json::array({"T1A"}), "ASA-GF"})});
        return box;
    };

    const json box_before = box_with_group({"-1", "-1", "-1", "-1"});
    rig.poll(box_before);

    // Precondition: the fallback is what makes this bay visible at all.
    REQUIRE(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);

    SlotInfo edit;
    edit.material = "ASA-GF";
    edit.spool_name = "Black ASA-GF";
    edit.color_rgb = 0x000000;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit);

    // Firmware now echoes our own code back on every frame, byte-identical to
    // a tag read. Nothing about the physical bay changed.
    const json box_after = box_with_group({"101001", "-1", "-1", "-1"});
    rig.poll(box_after);

    SECTION("the seated spool is still present after being named") {
        CHECK(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);
    }

    SECTION("it stays present across repeated polls of the echo") {
        for (int i = 0; i < 3; ++i) {
            rig.poll(box_after);
            CHECK(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);
        }
    }

    SECTION("the bay still empties when the spool is actually pulled") {
        // remain_len is the only live signal on this firmware, so it is what
        // has to fall. The discount must not pin the bay AVAILABLE.
        json box_pulled = box_with_group({"101001", "-1", "-1", "-1"});
        box_pulled["T1"]["remain_len"] = std::vector<std::string>{"-1", "-1", "-1", "-1"};
        rig.poll(box_pulled);
        CHECK(rig.backend->get_slot_info(0).status == SlotStatus::EMPTY);
    }

    SECTION("neighbouring untouched bays are unaffected") {
        CHECK(rig.backend->get_slot_info(1).status == SlotStatus::EMPTY);
        CHECK(rig.backend->get_slot_info(2).status == SlotStatus::EMPTY);
    }
}

TEST_CASE("CFS: relabeling a TAGGED bay still suppresses the untagged fallback",
          "[ams][cfs][presence][filament_slot_override]") {
    // The guard that keeps the discount above from re-opening the ghost bug.
    //
    // A bay already reporting a real material code is genuinely tagged. Its
    // remain_len LATCHES after the spool is pulled, so the untagged fallback
    // must stay suppressed there — otherwise a removed spool reads AVAILABLE
    // forever. The push therefore records a code as "ours" only when the bay's
    // PRE-push reading was a sentinel, which a tagged bay's never is.
    CfsOverrideRig rig("cfs_relabel_tagged_bay");

    const json box_seated =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
    rig.poll(box_seated);
    REQUIRE(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);

    SlotInfo edit;
    edit.material = "ASA-CF";
    edit.color_name = "Dark Gray";
    edit.color_rgb = 0x1A1A1A;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit);
    rig.poll(box_seated);

    SECTION("still AVAILABLE while seated") {
        CHECK(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);
    }

    SECTION("pulling it reads EMPTY, not a latched-length ghost") {
        json box_pulled =
            make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                                   {"none", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
        rig.poll(box_pulled);
        CHECK(rig.backend->get_slot_info(0).status == SlotStatus::EMPTY);
    }
}

// =============================================================================
// An empty bay means the spool is gone. A stored record that carries no lock
// and no identity is cleared with it, whatever weights the user entered: the
// removal check does not read weights, so a weights-only edit is not a reason
// to keep the record.
// =============================================================================

namespace {

// Bay A holds an untagged spool on firmware whose `vender` stays sentinel, so
// remain_len is its only presence signal. Firmware states no brand, colour or
// material for the bay, and an editor opened on it carries none of them back.
json make_unbranded_bay_box(const std::string& bay_a_remain_len) {
    return make_unit_box_explicit({"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"},
                                  {"none", "none", "none", "none"},
                                  {bay_a_remain_len, "-1", "-1", "-1"});
}

constexpr float kEditedRemainingG = 750.0f;

} // namespace

TEST_CASE("CFS probes RFID on a bay insert, without feeding filament",
          "[ams][cfs][presence][probe_on_insert]") {
    // Firmware reports occupancy the instant a spool goes in but does not read
    // its tag. Verified on a K2 Plus: a genuine Creality RFID spool inserted
    // into an empty bay sat at vender "unknown" / material_type "unknown" /
    // remain_len -1 indefinitely, so a stale override kept painting the lane
    // until BOX_GET_RFID was sent by hand.
    CfsRemapHelper backend;
    // An insert the reader cannot name queues the same-spool notice; drain
    // each poll so the queue empties with the test.
    auto poll = [&backend](const json& box) {
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        helix::ui::UpdateQueue::instance().drain();
    };

    // Bay A seated, B/C/D empty.
    const json empty_bcd =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});

    SECTION("first sighting seeds occupancy without probing") {
        poll(empty_bcd);
        CHECK(backend.captured.empty());
    }

    SECTION("steady state does not probe") {
        poll(empty_bcd);
        poll(empty_bcd);
        CHECK(backend.captured.empty());
    }

    SECTION("empty -> occupied with no tag probes that bay only") {
        poll(empty_bcd);
        backend.captured.clear();
        // Spool into bay B: occupancy appears, tag does not.
        const json b_in = make_unit_box_explicit(
            {"101001", "unknown", "-1", "-1"}, {"0FFFFFF", "0000000", "-1", "-1"},
            {"unknown", "unknown", "none", "none"}, {"100", "-1", "-1", "-1"});
        poll(b_in);
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0] == "BOX_INFO_REFRESH ADDR=1 NUM=2");
    }

    SECTION("sends the full refresh — every step of it is load bearing") {
        poll(empty_bcd);
        backend.captured.clear();
        const json b_in = make_unit_box_explicit(
            {"101001", "unknown", "-1", "-1"}, {"0FFFFFF", "0000000", "-1", "-1"},
            {"unknown", "unknown", "none", "none"}, {"100", "-1", "-1", "-1"});
        poll(b_in);
        REQUIRE(backend.captured.size() == 1);
        // BOX_GET_RFID on its own is inert: measured on a K2 Plus, the tag only
        // resolves once BOX_SET_PRE_LOADING has run, and remain_len reports the
        // "never measured" default of 100 until the same motion happens.
        CHECK(backend.captured[0].find("BOX_INFO_REFRESH") != std::string::npos);
    }

    SECTION("a latched material_type does NOT suppress the probe") {
        // Regression: bay C on the K2 rig reported material_type 101001 latched
        // from a spool pulled days earlier. Treating a non-sentinel code as
        // "firmware already knows this bay" skipped the probe on exactly the
        // bays carrying stale identity — the case this feature exists for.
        poll(empty_bcd);
        backend.captured.clear();
        const json c_in_latched = make_unit_box_explicit(
            {"101001", "-1", "101001", "-1"}, {"0FFFFFF", "-1", "0000000", "-1"},
            {"unknown", "none", "unknown", "none"}, {"100", "-1", "-1", "-1"});
        poll(c_in_latched);
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0] == "BOX_INFO_REFRESH ADDR=1 NUM=4");
    }

    SECTION("two bays inserted together share one command pair") {
        poll(empty_bcd);
        backend.captured.clear();
        const json bc_in = make_unit_box_explicit(
            {"101001", "unknown", "unknown", "-1"}, {"0FFFFFF", "0000000", "0000000", "-1"},
            {"unknown", "unknown", "unknown", "none"}, {"100", "-1", "-1", "-1"});
        poll(bc_in);
        REQUIRE(backend.captured.size() == 1);
        // B = 0b0010, C = 0b0100 -> NUM=6
        CHECK(backend.captured[0] == "BOX_INFO_REFRESH ADDR=1 NUM=6");
    }

    SECTION("removal re-arms the probe for the next insert") {
        poll(empty_bcd);
        const json b_in = make_unit_box_explicit(
            {"101001", "unknown", "-1", "-1"}, {"0FFFFFF", "0000000", "-1", "-1"},
            {"unknown", "unknown", "none", "none"}, {"100", "-1", "-1", "-1"});
        poll(b_in);
        poll(empty_bcd); // pulled back out
        backend.captured.clear();
        poll(b_in); // and back in
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0] == "BOX_INFO_REFRESH ADDR=1 NUM=2");
    }
}

TEST_CASE("CFS defers the insert probe while the box latched runout",
          "[ams][cfs][presence][probe_on_insert][1387]") {
    // The #1387 shape: the box is mid-operation (runout pause, filament_useup
    // latched at 1) when the user seats a fresh spool. Probing a busy box makes
    // it answer busy, firmware raises key843, and the failed probe pins the
    // bay's remain_len at 255. The probe must wait for an idle poll and fire
    // exactly once when it comes.
    CfsRemapHelper backend;
    // An insert the reader cannot name queues the same-spool notice; drain
    // each poll so the queue empties with the test.
    auto poll = [&backend](const json& box) {
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        helix::ui::UpdateQueue::instance().drain();
    };

    const json empty_bcd =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
    poll(empty_bcd); // seeds bay_occupied_ without probing
    backend.captured.clear();

    // Spool into bay B on the same frame the box reports runout.
    json busy = make_unit_box_explicit(
        {"101001", "unknown", "-1", "-1"}, {"0FFFFFF", "0000000", "-1", "-1"},
        {"unknown", "unknown", "none", "none"}, {"100", "-1", "-1", "-1"});
    busy["filament_useup"] = 1;
    poll(busy);
    CHECK(backend.captured.empty()); // deferred, not dropped

    // The reload lands: useup clears, and exactly one deferred re-attempt
    // fires on that poll.
    json idle = busy;
    idle["filament_useup"] = 0;
    poll(idle);
    REQUIRE(backend.captured.size() == 1);
    CHECK(backend.captured[0] == "BOX_INFO_REFRESH ADDR=1 NUM=2");

    // And only once: a further idle poll must not re-probe.
    backend.captured.clear();
    poll(idle);
    CHECK(backend.captured.empty());
}

TEST_CASE("CFS drops a deferred insert probe when the bay empties first",
          "[ams][cfs][presence][probe_on_insert][1387]") {
    // A spool inserted into a busy box defers its probe; if the user pulls it
    // back out before the box goes idle, there is nothing left to probe and
    // the deferred mask must not fire.
    CfsRemapHelper backend;
    // An insert the reader cannot name queues the same-spool notice; drain
    // each poll so the queue empties with the test.
    auto poll = [&backend](const json& box) {
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        helix::ui::UpdateQueue::instance().drain();
    };

    const json empty_bcd =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
    poll(empty_bcd); // seeds bay_occupied_ without probing
    backend.captured.clear();

    json busy = make_unit_box_explicit(
        {"101001", "unknown", "-1", "-1"}, {"0FFFFFF", "0000000", "-1", "-1"},
        {"unknown", "unknown", "none", "none"}, {"100", "-1", "-1", "-1"});
    busy["filament_useup"] = 1;
    poll(busy);
    CHECK(backend.captured.empty()); // deferred

    // Bay B emptied again while the deferral was pending; the idle poll must
    // release nothing.
    json idle_and_empty =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
    idle_and_empty["filament_useup"] = 0;
    poll(idle_and_empty);
    CHECK(backend.captured.empty());

    // The deferred set is consumed: re-seating the spool starts a fresh edge
    // and probes normally on the idle box.
    json reseat = busy;
    reseat["filament_useup"] = 0;
    poll(reseat);
    REQUIRE(backend.captured.size() == 1);
    CHECK(backend.captured[0] == "BOX_INFO_REFRESH ADDR=1 NUM=2");
}

TEST_CASE("CFS defers the insert probe while a print holds the machine",
          "[ams][cfs][presence][probe_on_insert][1387]") {
    // The other busy signal from #1387: the job owns the toolhead. A runout
    // pause leaves CFS's own system_info_.action IDLE (it is only synthesized
    // around OUR dispatched scripts), so the pause has to be read from the
    // print lifecycle.
    CfsLifecycleHelper backend;
    auto poll = [&backend](const json& box) {
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
    };

    const json empty_bcd =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
    poll(empty_bcd); // seeds bay_occupied_ without probing
    backend.captured.clear();

    // publish_lifecycle_state() runs synchronously inside update_from_status,
    // so the subject the gate reads is current without draining the queue. The
    // drain is only hygiene: update_from_status queues unrelated work (the
    // filament-sensor manager) that must not leak past this test.
    helix::test::set_wire_state(backend.state, helix::PrintJobState::PAUSED);
    helix::ui::UpdateQueue::instance().drain();

    const json b_in = make_unit_box_explicit(
        {"101001", "unknown", "-1", "-1"}, {"0FFFFFF", "0000000", "-1", "-1"},
        {"unknown", "unknown", "none", "none"}, {"100", "-1", "-1", "-1"});
    poll(b_in);
    CHECK(backend.captured.empty()); // deferred while the print holds the machine

    // Job ends: the deferred probe fires once on the next poll. This poll has
    // NO new insert edge (bay_occupied_ already latched), so the dispatch can
    // only come from the deferred set.
    helix::test::set_wire_state(backend.state, helix::PrintJobState::STANDBY);
    helix::ui::UpdateQueue::instance().drain();
    poll(b_in);
    REQUIRE(backend.captured.size() == 1);
    CHECK(backend.captured[0] == "BOX_INFO_REFRESH ADDR=1 NUM=2");
}

// ============================================================================
// #1250 — CFS runout surface (auto-refill give-up messages)
//
// The K2's runout path always pauses first (pause_on_runout on
// [filament_switch_sensor filament_sensor]) and then runs
// BOX_CHECK_MATERIAL_REFILL, which either swaps and resumes or gives up with a
// respond_info line. Those give-up lines are the only runout signal HelixScreen
// gets, and they arrive as `// `-prefixed responses, not `!!`.
//
// See docs/devel/printer-research/CREALITY_CFS_K2_INTERNALS.md § "Runout and auto-refill".
// ============================================================================

namespace {
// Box payload with the runout latch (filament_useup) in a chosen state, so the
// weak-hint fallback tier has real backend state to corroborate against.
json make_runout_box(int filament_useup) {
    json box = json::parse(R"({
        "state": "connect",
        "filament": 1,
        "auto_refill": 1,
        "enable": 1,
        "map": {"T1A": "T1A", "T1B": "T1B", "T1C": "T1C", "T1D": "T1D"},
        "T1": {
            "state": "connect",
            "filament": "None",
            "temperature": "27",
            "dry_and_humidity": "35",
            "version": "1.1.3",
            "sn": "SERIAL",
            "mode": "0",
            "vender": ["unknown", "unknown", "unknown", "unknown"],
            "remain_len": ["100", "0", "46", "50"],
            "color_value": ["0FFFFFF", "01A1A1A", "01A1A1A", "01A1A1A"],
            "material_type": ["101001", "101001", "101001", "101001"],
            "change_color_num": ["0", "0", "-1", "-1"]
        }
    })");
    box["filament_useup"] = filament_useup;
    return box;
}

helix::ClassifyContext paused_ctx() {
    helix::ClassifyContext ctx;
    ctx.is_paused = true;
    return ctx;
}
} // namespace

TEST_CASE("CFS runout: 'no identical supplies' raises one runout fault", "[ams][cfs][1250]") {
    CfsRemapHelper backend;

    auto ev = backend.classify_error("// no identical supplies", paused_ctx());
    REQUIRE(ev.has_value());
    // The runout fault the hook raises is what the trait claims.
    CHECK(backend.traits().raises_runout_fault);
    CHECK(backend.traits().raises_runout_fault_during_job);
    CHECK(ev->source == helix::ErrorSource::CFS);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(ev->sticky);
    // Titled, so modal_title_for() does not relabel it "Filament System Error".
    CHECK(ev->title == std::string("Filament runout"));
    // The user is told the CFS found nothing to switch to, not just "error".
    CHECK(ev->detail.find("no matching spool") != std::string::npos);
    // Raw firmware wording is preserved for cross-channel dedup, `//` stripped.
    CHECK(ev->raw_detail == "no identical supplies");

    // Exactly the two vetted actions, in order.
    REQUIRE(ev->recovery_actions.size() == 2);
    CHECK(ev->recovery_actions[0].gcode == "RESUME");
    CHECK(ev->recovery_actions[0].style == "primary");
    // Resuming extrudes on the next move — a cold nozzle fails the same way the
    // print did.
    CHECK(ev->recovery_actions[0].needs_hot_nozzle);
    // NOT BOX_ERROR_RESUME_PROCESS: that only drives the box half and leaves the
    // job paused (it is reached FROM RESUME via RESUME_EXTERNAL_PROCESS).
    CHECK(ev->recovery_actions[0].gcode != AmsBackendCfs::recover_gcode());

    CHECK(ev->recovery_actions[1].gcode == AmsBackendCfs::reset_gcode());
    CHECK(ev->recovery_actions[1].gcode == "BOX_ERROR_CLEAR");
    // State only — must stay tappable on a cold nozzle.
    CHECK_FALSE(ev->recovery_actions[1].needs_hot_nozzle);
}

TEST_CASE("CFS runout: 'disable material automatic refill' raises one runout fault",
          "[ams][cfs][1250]") {
    CfsRemapHelper backend;

    auto ev = backend.classify_error("// disable material automatic refill", paused_ctx());
    REQUIRE(ev.has_value());
    CHECK(ev->source == helix::ErrorSource::CFS);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(ev->title == std::string("Filament runout"));
    // This branch must say WHY nothing happened — auto-refill is switched off.
    CHECK(ev->detail.find("Auto-Refill is off") != std::string::npos);
    CHECK(ev->raw_detail == "disable material automatic refill");
    REQUIRE(ev->recovery_actions.size() == 2);
    CHECK(ev->recovery_actions[0].gcode == "RESUME");
    CHECK(ev->recovery_actions[1].gcode == "BOX_ERROR_CLEAR");
}

// ---------------------------------------------------------------------------
// Post-operation phase verification (#968)
//
// The BOX_* primitives record and queue failures instead of raising at the
// failing command, so a load that never fed filament still drains the script
// and reports success at every RPC layer. These pin the rule that reads the
// one independent physical witness we have: the toolhead filament switch.
// ---------------------------------------------------------------------------

TEST_CASE("CFS phase verify: load that never reached the nozzle is caught", "[ams][cfs][968]") {
    using V = AmsBackendCfs::PhaseVerdict;

    // The #968 failure: script drained clean, nozzle still empty.
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::LOADING, /*sensor_ever_read=*/true,
                                              /*filament_at_end=*/false) ==
          V::LoadDidNotReachNozzle);
    // Filament present at the end is the success case.
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::LOADING, true, true) == V::Ok);
}

TEST_CASE("CFS phase verify: unload that left filament behind is caught", "[ams][cfs][968]") {
    using V = AmsBackendCfs::PhaseVerdict;

    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::UNLOADING, true, /*filament_at_end=*/
                                              true) == V::UnloadLeftFilament);
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::UNLOADING, true, false) == V::Ok);
}

TEST_CASE("CFS phase verify: a bypass unload is not judged by the toolhead switch",
          "[ams][cfs][bypass]") {
    using V = AmsBackendCfs::PhaseVerdict;

    // A bay unload reels filament back down its lane, so filament still at the
    // switch means the cut or retract failed. A bypass unload has no lane: both
    // QUIT_MATERIAL and our fallback pull ~10 mm to clear the melt zone and
    // stop, leaving the user to pull the rest. Judging it by the bay rule marked
    // every bypass unload failed and disarmed the manual-pull prompt with it.
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::UNLOADING, /*sensor_ever_read=*/true,
                                              /*filament_at_end=*/true,
                                              /*bypass_unload=*/true) == V::Ok);
    // The bay rule is untouched: same inputs, bypass off, still a failure.
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::UNLOADING, true, true,
                                              /*bypass_unload=*/false) == V::UnloadLeftFilament);
    // The exemption is scoped to unload. A bypass flag must not launder a load
    // that never reached the nozzle.
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::LOADING, true, /*filament_at_end=*/false,
                                              /*bypass_unload=*/true) == V::LoadDidNotReachNozzle);
}

TEST_CASE("CFS bypass load gcode: LOAD_MATERIAL when the printer defines it",
          "[ams][cfs][bypass]") {
    using V = helix::printer::CfsMacroVariant;

    // Creality's own external-spool load, the mirror of QUIT_MATERIAL. Unlike
    // the unload it needs no tail of ours: its FILAMENT_RACK_FLUSH already
    // drives the feed, gated on the toolhead switch the user fed to.
    CHECK(AmsBackendCfs::bypass_load_gcode(V::K2, /*has_load_material=*/true) == "LOAD_MATERIAL");
    CHECK(AmsBackendCfs::bypass_load_gcode(V::K1, true) == "LOAD_MATERIAL");
}

TEST_CASE("CFS bypass load gcode: fallback feeds the same path the unload backs out",
          "[ams][cfs][bypass]") {
    using V = helix::printer::CfsMacroVariant;

    const std::string load = AmsBackendCfs::bypass_load_gcode(V::K2, /*has_load_material=*/false);
    const std::string unload = AmsBackendCfs::bypass_unload_gcode(V::K2, false);

    // Same distance and rate, opposite sign — the load pushes back down exactly
    // the path the unload backs out of.
    REQUIRE(load.find("G0 E80 F600") != std::string::npos);
    REQUIRE(load.find("G0 E-") == std::string::npos);
    REQUIRE(unload.find("G0 E-80 F600") != std::string::npos);

    // Positioning and state bracketing, same as the unload.
    REQUIRE(load.find("BOX_GO_TO_EXTRUDE_POS") != std::string::npos);
    REQUIRE(load.find("BOX_MOVE_TO_SAFE_POS") != std::string::npos);
    REQUIRE(load.find("SAVE_GCODE_STATE") != std::string::npos);
    REQUIRE(load.find("RESTORE_GCODE_STATE") != std::string::npos);

    // A load must not cut. The unload's cut primitive has no business here.
    REQUIRE(load.find("CR_BOX_CUT") == std::string::npos);
    REQUIRE(load.find("BOX_CUT_MATERIAL") == std::string::npos);
}

TEST_CASE("CFS load routes the bypass sentinel instead of refusing it", "[ams][cfs][bypass]") {
    helix::MacroParamCache::instance().clear(); // no LOAD_MATERIAL — exercise the fallback

    SECTION("stock K2: -2 dispatches a load instead of invalid_slot") {
        CfsRemapHelper backend;
        backend.mark_running();

        // The regression: slot_to_tnn(-2) has no answer, so this refused
        // outright and an external spool could never be loaded from the app —
        // which also left no way to reach the state the bypass UNLOAD needs.
        REQUIRE(backend.load_filament(helix::ui::kExternalSpoolSlot).result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        CHECK(backend.dispatched[0].find("G0 E80 F600") != std::string::npos);
    }

    SECTION("stock K2: a real bay still gets the bay script") {
        CfsRemapHelper backend;
        backend.mark_running();
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_multi_unit_box(1)));

        REQUIRE(backend.load_filament(0).result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        CHECK(backend.dispatched[0].find("CR_BOX_EXTRUDE") != std::string::npos);
    }

    SECTION("Fork keeps its own T<external> attended load") {
        CfsRemapHelper backend;
        backend.mark_running();
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));

        // Fork resolves the external bay through its own T command, so the
        // sentinel must NOT be diverted into our stock-dialect script.
        REQUIRE(backend.load_filament(3).result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        CHECK(backend.dispatched[0] == "T3");
    }
}

TEST_CASE("CFS bypass unload gcode: QUIT_MATERIAL when the printer defines it",
          "[ams][cfs][bypass]") {
    using V = helix::printer::CfsMacroVariant;

    // Creality's own external-spool unload owns the heat, the cut and the park.
    const std::string k2 = AmsBackendCfs::bypass_unload_gcode(V::K2, /*has_quit_material=*/true);
    REQUIRE(k2.rfind("QUIT_MATERIAL", 0) == 0);
    CHECK(AmsBackendCfs::bypass_unload_gcode(V::K1, true) == k2);

    // But QUIT_MATERIAL does not finish the pull. Its built-in retract is [box]
    // tn_retrude = -10 against tn_extrude = 140: the extruder only breaks the
    // grip and the box's feeder reels the rest back down the tube. A bypass
    // spool has no feeder. Measured on a K2 Plus 2026-08-18 — QUIT_MATERIAL
    // alone moved E by -13.99 mm, and another 50 mm by hand freed it.
    CHECK(k2.find("G0 E-80 F600") != std::string::npos);
    CHECK(k2.find("G91") != std::string::npos);
    CHECK(k2.find("G90") != std::string::npos);
}

TEST_CASE("CFS bypass unload gcode: fallback cuts and retracts with the extruder",
          "[ams][cfs][bypass]") {
    using V = helix::printer::CfsMacroVariant;

    const std::string k2 = AmsBackendCfs::bypass_unload_gcode(V::K2, /*has_quit_material=*/false);
    const std::string k1 = AmsBackendCfs::bypass_unload_gcode(V::K1, false);

    for (const std::string& g : {k2, k1}) {
        // The retract is the whole point: the box primitive is TNN-keyed and
        // no-ops under bypass, so the extruder has to do it.
        REQUIRE(g.find("G91") != std::string::npos);
        REQUIRE(g.find("G0 E-80 F600") != std::string::npos);
        REQUIRE(g.find("G90") != std::string::npos);
        REQUIRE(g.find("CR_BOX_RETRUDE") == std::string::npos);
        REQUIRE(g.find("BOX_RETRUDE_MATERIAL") == std::string::npos);

        // No bay handshake: a stood-down box cannot answer any of these.
        REQUIRE(g.find("BOX_MODE_WAIT") == std::string::npos);
        REQUIRE(g.find("CR_BOX_PRE_OPT") == std::string::npos);
        REQUIRE(g.find("CR_BOX_END_OPT") == std::string::npos);
        REQUIRE(g.find("BOX_CHECK_MATERIAL") == std::string::npos);

        // Positioning and state bracketing still happen.
        REQUIRE(g.find("BOX_GO_TO_EXTRUDE_POS") != std::string::npos);
        REQUIRE(g.find("BOX_MOVE_TO_SAFE_POS") != std::string::npos);
        REQUIRE(g.find("SAVE_GCODE_STATE") != std::string::npos);
        REQUIRE(g.find("RESTORE_GCODE_STATE") != std::string::npos);
    }

    // Both dialects cut with the firmware's positioned cut, the one their own
    // unload already emits.
    REQUIRE(k2.find("BOX_CUT_MATERIAL") != std::string::npos);
    REQUIRE(k1.find("BOX_CUT_MATERIAL") != std::string::npos);
    REQUIRE(k1.find("CR_BOX_CUT") == std::string::npos);
}

namespace {
// True when any line of the script starts with the command token `cmd`, so
// "BOX_CUT_MATERIAL" never satisfies a search for a bare cutter command.
bool script_has_command(const std::string& script, const std::string& cmd) {
    std::istringstream lines(script);
    for (std::string line; std::getline(lines, line);) {
        const std::string token = line.substr(0, line.find_first_of(" \t"));
        if (token == cmd) {
            return true;
        }
    }
    return false;
}
} // namespace

TEST_CASE("CFS K2 scripts never strike with the bare cutter primitive", "[ams][cfs][bypass]") {
    using V = helix::printer::CfsMacroVariant;

    // CR_BOX_CUT (and M8200 C, its slicer-facing alias) rams the cutter from
    // wherever the toolhead stands; BOX_GO_TO_EXTRUDE_POS leaves it at the purge
    // chute, not at [box] pre_cut_pos. Every K2 cut goes through BOX_CUT_MATERIAL.
    std::vector<std::string> scripts = {AmsBackendCfs::unload_gcode(V::K2),
                                        AmsBackendCfs::bypass_unload_gcode(V::K2, false)};
    for (int idx : {0, 1, 5, 15}) {
        scripts.push_back(AmsBackendCfs::swap_gcode(idx, V::K2));
    }
    for (const std::string& g : scripts) {
        INFO(g);
        REQUIRE(script_has_command(g, "BOX_CUT_MATERIAL"));
        REQUIRE_FALSE(script_has_command(g, "CR_BOX_CUT"));
        REQUIRE(g.find("M8200 C") == std::string::npos);
    }
}

TEST_CASE("CFS unload routes the bypass sentinel away from the bay script", "[ams][cfs][bypass]") {
    helix::MacroParamCache::instance().clear(); // no QUIT_MATERIAL — exercise the fallback

    SECTION("stock K2: -2 gets the bypass script, a real bay still gets the bay script") {
        CfsRemapHelper backend;
        backend.mark_running();
        CfsTestAccess::set_loaded_state(backend, /*filament_loaded=*/true, /*current_slot=*/-2);

        REQUIRE(backend.unload_filament(helix::ui::kExternalSpoolSlot).result ==
                AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        // The regression: CR_BOX_RETRUDE is keyed on a TNN and silently no-ops
        // with the box stood down, so the cut ran and nothing came out.
        CHECK(backend.dispatched[0].find("CR_BOX_RETRUDE") == std::string::npos);
        CHECK(backend.dispatched[0].find("G0 E-80 F600") != std::string::npos);
        CHECK(CfsTestAccess::phase_bypass_unload(backend));
    }

    SECTION("stock K2: a real bay keeps the box retract") {
        CfsRemapHelper backend;
        backend.mark_running();
        CfsTestAccess::set_loaded_state(backend, true, /*current_slot=*/0);

        REQUIRE(backend.unload_filament(0).result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        CHECK(backend.dispatched[0].find("CR_BOX_RETRUDE") != std::string::npos);
        CHECK_FALSE(CfsTestAccess::phase_bypass_unload(backend));
    }

    SECTION("Fork keeps BOX_UNLOAD — its own external branch handles the holder") {
        CfsRemapHelper backend;
        backend.mark_running();
        CfsTestAccess::set_macro_variant_fork(backend);
        CfsTestAccess::set_loaded_state(backend, true, -2);

        REQUIRE(backend.unload_filament(helix::ui::kExternalSpoolSlot).result ==
                AmsResult::SUCCESS);
        REQUIRE(backend.dispatched.size() == 1);
        CHECK(backend.dispatched[0] == "BOX_UNLOAD");
        CHECK_FALSE(CfsTestAccess::phase_bypass_unload(backend));
    }
}

TEST_CASE("CFS unload of a used-up spool still runs and its failure says to pull by hand",
          "[ams][cfs][runout]") {
    using V = helix::printer::CfsMacroVariant;
    using Verdict = AmsBackendCfs::PhaseVerdict;
    helix::MacroParamCache::instance().clear();
    const std::string generic = AmsBackendCfs::phase_verdict_message(Verdict::UnloadLeftFilament);
    const std::string by_hand =
        AmsBackendCfs::phase_verdict_message(Verdict::UnloadLeftFilament, /*spool_used_up=*/true);
    REQUIRE(by_hand != generic);

    for (V variant : {V::K2, V::K1}) {
        const std::string name = variant == V::K1 ? "K1" : "K2";
        CfsRemapHelper backend;
        backend.mark_running();
        if (variant == V::K1) {
            CfsTestAccess::set_macro_variant_k1(backend);
        }
        CfsTestAccess::set_loaded_state(backend, /*filament_loaded=*/true, /*current_slot=*/0);
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);

        SECTION("a used-up spool still sends the unload script, " + name) {
            // filament_useup can be stale (it survives until a successful
            // extrude), so it never stops an unload.
            CfsTestAccess::set_filament_runout(backend, true);
            REQUIRE(backend.unload_filament(0).result == AmsResult::SUCCESS);
            REQUIRE(backend.dispatched.size() == 1);
            CHECK(backend.dispatched[0] == AmsBackendCfs::unload_gcode(variant));

            // The retract could not reach the strand: the switch still reads
            // filament, and the fault says to remove it by hand.
            CfsTestAccess::complete_action(backend);
            const AmsSystemInfo info = backend.get_system_info();
            CHECK(info.action == AmsAction::ERROR);
            CHECK(info.operation_detail == by_hand);

            // Pulling it out by hand resolves the fault like any other.
            CfsTestAccess::handle_status(
                backend,
                json{{"params", json::array({json{{"filament_switch_sensor filament_sensor",
                                                   {{"filament_detected", false}}}},
                                             0})}});
            CHECK(backend.get_system_info().action == AmsAction::IDLE);
        }

        SECTION("a failed unload without a used-up spool keeps the generic message, " + name) {
            REQUIRE(backend.unload_filament(0).result == AmsResult::SUCCESS);
            REQUIRE(backend.dispatched.size() == 1);
            CHECK(backend.dispatched[0] == AmsBackendCfs::unload_gcode(variant));
            CfsTestAccess::complete_action(backend);
            const AmsSystemInfo info = backend.get_system_info();
            CHECK(info.action == AmsAction::ERROR);
            CHECK(info.operation_detail == generic);
        }

        SECTION("a used-up spool whose unload cleared the switch raises nothing, " + name) {
            CfsTestAccess::set_filament_runout(backend, true);
            REQUIRE(backend.unload_filament(0).result == AmsResult::SUCCESS);
            CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/false);
            CfsTestAccess::complete_action(backend);
            CHECK(backend.get_system_info().action != AmsAction::ERROR);
        }
    }
}

TEST_CASE("CFS bypass unload completes instead of erroring with filament still detected",
          "[ams][cfs][bypass]") {
    helix::MacroParamCache::instance().clear();

    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::set_loaded_state(backend, /*filament_loaded=*/true, /*current_slot=*/-2);
    REQUIRE(backend.unload_filament(helix::ui::kExternalSpoolSlot).result == AmsResult::SUCCESS);

    // The end state a bypass unload actually leaves: tip clear of the melt zone,
    // filament still across the toolhead switch, waiting on the user's hand.
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
    CfsTestAccess::complete_action(backend);

    // ERROR here is what killed the manual-pull prompt on the K2: op_failed()
    // runs disarm_manual_pull_prompt().
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
    CHECK(backend.get_system_info().operation_detail.empty());
}

TEST_CASE("CFS action completion publishes the settled action without another status frame",
          "[ams][cfs][action_emit]") {
    // AmsState syncs the action subject (which ends the Filament panel's
    // operation guard) only on a backend event. A completion that settles
    // system_info_ silently leaves the UI on the old action until some later
    // status push.
    helix::MacroParamCache::instance().clear();
    CfsRemapHelper backend;
    backend.mark_running();
    std::vector<std::string> events;
    backend.set_event_callback(
        [&events](const std::string& name, const std::string&) { events.push_back(name); });

    CfsTestAccess::set_loaded_state(backend, /*filament_loaded=*/false, /*current_slot=*/-1);
    REQUIRE(backend.load_filament(0).result == AmsResult::SUCCESS);
    REQUIRE(backend.get_system_info().action == AmsAction::LOADING);

    SECTION("success settles to IDLE and says so") {
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
        events.clear();
        CfsTestAccess::complete_action(backend);
        REQUIRE(backend.get_system_info().action == AmsAction::IDLE);
        CHECK(std::count(events.begin(), events.end(),
                         std::string(AmsBackend::EVENT_STATE_CHANGED)) == 1);
    }

    SECTION("a failed phase check settles to ERROR and says so") {
        CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/false);
        events.clear();
        CfsTestAccess::complete_action(backend);
        REQUIRE(backend.get_system_info().action == AmsAction::ERROR);
        CHECK(std::count(events.begin(), events.end(),
                         std::string(AmsBackend::EVENT_STATE_CHANGED)) == 1);
    }

    SECTION("a rejected script settles to IDLE and says so") {
        MoonrakerError err;
        err.type = MoonrakerErrorType::JSON_RPC_ERROR;
        err.message = "key849";
        events.clear();
        CfsTestAccess::abort_action(backend, err);
        REQUIRE(backend.get_system_info().action == AmsAction::IDLE);
        CHECK(std::count(events.begin(), events.end(),
                         std::string(AmsBackend::EVENT_STATE_CHANGED)) == 1);
    }

    SECTION("a completion with nothing in flight stays quiet") {
        CfsTestAccess::complete_action(backend);
        events.clear();
        CfsTestAccess::complete_action(backend);
        CHECK(events.empty());
    }
}

TEST_CASE("CFS phase verify: stays silent without a sensor reading", "[ams][cfs][968]") {
    using V = AmsBackendCfs::PhaseVerdict;

    // Klipper publishes filament_detected as null until the switch takes its
    // first reading, and a printer without the switch never publishes at all.
    // last_filament_detected_ is then a DEFAULT, not an observation. Concluding
    // "load failed" from it would put a modal on every successful load on such
    // a machine — strictly worse than saying nothing.
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::LOADING, /*sensor_ever_read=*/false,
                                              false) == V::Unverifiable);
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::UNLOADING, false, true) ==
          V::Unverifiable);
    // Even when the default happens to look like success, refuse to claim it.
    CHECK(AmsBackendCfs::verify_phase_outcome(AmsAction::LOADING, false, true) == V::Unverifiable);
}

TEST_CASE("CFS phase verify: only load and unload are judged", "[ams][cfs][968]") {
    using V = AmsBackendCfs::PhaseVerdict;

    // The synthesized sub-phases (CUTTING/PURGING) and every non-material
    // action must never produce a verdict — they are not operations with a
    // filament end-state contract, and judging them would fire on the
    // synthesized action rather than the user's actual intent.
    for (AmsAction op : {AmsAction::IDLE, AmsAction::CUTTING, AmsAction::PURGING,
                         AmsAction::SELECTING, AmsAction::RESETTING, AmsAction::HEATING}) {
        CHECK(AmsBackendCfs::verify_phase_outcome(op, true, false) == V::Ok);
        CHECK(AmsBackendCfs::verify_phase_outcome(op, true, true) == V::Ok);
    }
}

TEST_CASE("CFS phase verify: failure verdicts carry actionable wording", "[ams][cfs][968]") {
    using V = AmsBackendCfs::PhaseVerdict;

    const std::string load_msg = AmsBackendCfs::phase_verdict_message(V::LoadDidNotReachNozzle);
    const std::string unload_msg = AmsBackendCfs::phase_verdict_message(V::UnloadLeftFilament);

    REQUIRE_FALSE(load_msg.empty());
    REQUIRE_FALSE(unload_msg.empty());
    // The two must not read the same — they need opposite user responses.
    CHECK(load_msg != unload_msg);
    // Non-failures say nothing, so a caller can treat empty as "no fault".
    CHECK(AmsBackendCfs::phase_verdict_message(V::Ok).empty());
    CHECK(AmsBackendCfs::phase_verdict_message(V::Unverifiable).empty());
}

TEST_CASE("CFS phase verify: a failed load raises a fault through current_error",
          "[ams][cfs][968]") {
    CfsRemapHelper backend;

    // No error while nothing has gone wrong.
    CHECK_FALSE(backend.current_error().has_value());

    // Drive the real completion path: intent latched at dispatch, sensor says
    // the nozzle is still empty when the script drains.
    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/false);
    CfsTestAccess::complete_action(backend);

    auto ev = backend.current_error();
    REQUIRE(ev.has_value());
    CHECK(ev->source == helix::ErrorSource::CFS);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    // Must name the real problem rather than a generic failure.
    CHECK(ev->detail.find("did not reach") != std::string::npos);
    // NOT the runout action set. "Resume" is meaningless here — a manual load
    // that failed has no paused job to restart, and offering it would send
    // RESUME to an idle printer.
    for (const auto& a : ev->recovery_actions) {
        CHECK(a.gcode != "RESUME");
    }
    // Clearing the latched box error is the one safe lever, and it must stay
    // tappable on a cold nozzle since it moves no filament.
    REQUIRE(ev->recovery_actions.size() == 1);
    CHECK(ev->recovery_actions[0].gcode == AmsBackendCfs::reset_gcode());
    CHECK_FALSE(ev->recovery_actions[0].needs_hot_nozzle);
}

TEST_CASE("CFS phase verify: a raised fault survives later status frames", "[ams][cfs][968]") {
    CfsRemapHelper backend;

    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CfsTestAccess::set_filament_sensor(backend, true, false);
    CfsTestAccess::complete_action(backend);
    REQUIRE(backend.current_error().has_value());

    // The box keeps streaming after the failure. Phase synthesis runs off those
    // frames and used to be free to overwrite `action` with LOADING/CUTTING —
    // which would erase the fault and dismiss the modal the user is reading.
    nlohmann::json n = {
        {"params", nlohmann::json::array(
                       {{{"filament_switch_sensor filament_sensor", {{"filament_detected", false}}},
                         {"extruder", {{"temperature", 210.0}, {"target", 220.0}}}}})}};
    CfsTestAccess::handle_status(backend, n);

    CHECK(backend.get_system_info().action == AmsAction::ERROR);
    CHECK(backend.current_error().has_value());
}

TEST_CASE("CFS clear_fault sends nothing, so a Reset mid-print cannot cancel it",
          "[ams][cfs][clear_fault]") {
    // The same backend state sends CANCEL_PRINT through cancel(), so a
    // clear_fault() that fell back to it would be caught here.
    CfsRemapHelper canceller;
    CfsTestAccess::mark_running(canceller);
    REQUIRE(canceller.cancel().success());
    REQUIRE(canceller.captured == std::vector<std::string>{"CANCEL_PRINT"});

    CfsRemapHelper backend;
    CfsTestAccess::mark_running(backend);
    CHECK(backend.clear_fault(0).success());
    CHECK(backend.clear_fault(-1).success());
    CHECK(backend.captured.empty());
}

TEST_CASE("CFS clear_fault retires a phase fault without a command", "[ams][cfs][clear_fault]") {
    CfsRemapHelper backend;
    CfsTestAccess::mark_running(backend);
    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CfsTestAccess::set_filament_sensor(backend, true, false);
    CfsTestAccess::complete_action(backend);
    REQUIRE(backend.get_system_info().action == AmsAction::ERROR);
    REQUIRE(backend.current_error().has_value());
    backend.captured.clear();

    CHECK(backend.clear_fault(0).success());
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.captured.empty());

    // The cleared verdict does not come back on the next status frame.
    CfsTestAccess::handle_status(
        backend, {{"params", nlohmann::json::array({{{"filament_switch_sensor filament_sensor",
                                                      {{"filament_detected", false}}}}})}});
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
    CHECK_FALSE(backend.current_error().has_value());
}

TEST_CASE("CFS phase verify: starting a new operation clears the fault", "[ams][cfs][968]") {
    CfsRemapHelper backend;

    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CfsTestAccess::set_filament_sensor(backend, true, false);
    CfsTestAccess::complete_action(backend);
    REQUIRE(backend.current_error().has_value());

    // A retry must not inherit the previous failure — otherwise the modal can
    // never be dismissed by doing the obvious thing.
    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.get_system_info().action == AmsAction::LOADING);
}

namespace {
nlohmann::json toolhead_sensor_frame(bool detected) {
    return {{"params", nlohmann::json::array({{{"filament_switch_sensor filament_sensor",
                                                {{"filament_detected", detected}}}}})}};
}
} // namespace

TEST_CASE("CFS phase verify: clearing the toolhead by hand retires an unload fault",
          "[ams][cfs][968]") {
    CfsRemapHelper backend;

    CfsTestAccess::force_phase_intent(backend, AmsAction::UNLOADING);
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
    CfsTestAccess::complete_action(backend);
    REQUIRE(backend.get_system_info().action == AmsAction::ERROR);
    REQUIRE(backend.current_error().has_value());

    // Still blocked: the condition the fault names has not changed.
    CfsTestAccess::handle_status(backend, toolhead_sensor_frame(true));
    REQUIRE(backend.current_error().has_value());

    // The user pulls the stub out and the switch reads empty: the fault named
    // exactly this condition, so it no longer holds.
    CfsTestAccess::handle_status(backend, toolhead_sensor_frame(false));
    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
}

TEST_CASE("CFS phase verify: filament arriving retires a load fault", "[ams][cfs][968]") {
    CfsRemapHelper backend;

    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CfsTestAccess::set_filament_sensor(backend, true, false);
    CfsTestAccess::complete_action(backend);
    REQUIRE(backend.current_error().has_value());

    CfsTestAccess::handle_status(backend, toolhead_sensor_frame(true));
    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
}

TEST_CASE("CFS phase verify: only the matching sensor edge retires a fault", "[ams][cfs][968]") {
    using V = AmsBackendCfs::PhaseVerdict;
    CHECK(AmsBackendCfs::phase_fault_resolved(V::UnloadLeftFilament, /*filament_detected=*/false));
    CHECK_FALSE(AmsBackendCfs::phase_fault_resolved(V::UnloadLeftFilament, true));
    CHECK(AmsBackendCfs::phase_fault_resolved(V::LoadDidNotReachNozzle, true));
    CHECK_FALSE(AmsBackendCfs::phase_fault_resolved(V::LoadDidNotReachNozzle, false));
    CHECK_FALSE(AmsBackendCfs::phase_fault_resolved(V::Ok, false));
    CHECK_FALSE(AmsBackendCfs::phase_fault_resolved(V::Unverifiable, true));
}

TEST_CASE("CFS box runout notice: a fresh mid-job runout with a fed toolhead",
          "[ams][cfs][runout]") {
    using B = AmsBackendCfs;
    CHECK(B::box_runout_needs_notice(0, 1, /*job_running=*/true, /*toolhead=*/true));

    // The latch reads 1 on an idle machine and on the first frame after
    // connect; neither is a runout that just happened.
    CHECK_FALSE(B::box_runout_needs_notice(-1, 1, true, true));
    CHECK_FALSE(B::box_runout_needs_notice(1, 1, true, true));
    // Reload, not runout.
    CHECK_FALSE(B::box_runout_needs_notice(1, 0, true, true));
    // No job: nothing is consuming the tube.
    CHECK_FALSE(B::box_runout_needs_notice(0, 1, false, true));
    // Toolhead already empty: the firmware's own runout fault covers it.
    CHECK_FALSE(B::box_runout_needs_notice(0, 1, true, false));
}

TEST_CASE("CFS phase verify: a good load completes to IDLE with no fault", "[ams][cfs][968]") {
    CfsRemapHelper backend;

    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
    CfsTestAccess::complete_action(backend);

    CHECK_FALSE(backend.current_error().has_value());
    CHECK(backend.get_system_info().action == AmsAction::IDLE);
}

TEST_CASE("CFS runout: terse 'no auto refill' wording is recognized", "[ams][cfs][968]") {
    CfsRemapHelper backend;

    // Fourth give-up literal, read out of the 2.3.5.34 box_wrapper extension.
    // It shares nothing with the long-form "disable material automatic refill":
    // "auto refill" != "automatic refill", and there is no "disab". Before this
    // it could only ever reach the weak tier, and only with the box latch set.
    auto ev = backend.classify_error("// no auto refill", paused_ctx());
    REQUIRE(ev.has_value());
    CHECK(ev->title == std::string("Filament runout"));
    CHECK(ev->detail.find("Auto-Refill is off") != std::string::npos);
    CHECK(ev->raw_detail == "no auto refill");
    REQUIRE(ev->recovery_actions.size() == 2);
}

TEST_CASE("CFS runout: 'no tray with ingredients found' raises one runout fault",
          "[ams][cfs][968]") {
    CfsRemapHelper backend;

    // The third give-up path, documented in the K1 wrapper RE notes
    // (docs/devel/printer-research/CREALITY_CFS_K1_INTERNALS.md): a same_material group DOES exist
    // for the exhausted slot, but none of its members currently has material
    // sensor presence. Distinct cause from "no identical supplies", which means
    // no compatible group exists at all.
    auto ev = backend.classify_error("// no tray with ingredients found", paused_ctx());
    REQUIRE(ev.has_value());
    CHECK(ev->source == helix::ErrorSource::CFS);
    CHECK(ev->severity == helix::ErrorSeverity::CRITICAL);
    CHECK(ev->sticky);
    CHECK(ev->title == std::string("Filament runout"));
    // Must name the actual situation: the matching slots are empty, so the fix
    // is loading one of them — not "buy matching filament".
    CHECK(ev->detail.find("empty") != std::string::npos);
    // Must NOT be misreported as the no-compatible-material branch.
    CHECK(ev->detail.find("no matching spool") == std::string::npos);
    CHECK(ev->raw_detail == "no tray with ingredients found");

    REQUIRE(ev->recovery_actions.size() == 2);
    CHECK(ev->recovery_actions[0].gcode == "RESUME");
    CHECK(ev->recovery_actions[1].gcode == AmsBackendCfs::reset_gcode());
}

TEST_CASE("CFS runout: 'no tray' branch does not need the box latch", "[ams][cfs][968]") {
    CfsRemapHelper backend;

    // Distinguishes this from the weak-hint tier: that one requires
    // system_info_.filament_runout to be set. This wording is specific enough
    // to stand on its own, exactly like the other two strong matches, so a
    // fresh backend with no box frame parsed yet must still classify it.
    auto ev = backend.classify_error("// No tray with ingredients found!", paused_ctx());
    REQUIRE(ev.has_value());
    CHECK(ev->detail.find("empty") != std::string::npos);
}

TEST_CASE("CFS runout: matcher survives the sentence being reworded", "[ams][cfs][1250]") {
    CfsRemapHelper backend;

    // Fragment match, not whole-sentence: these are untranslated literals from
    // one firmware build and the surrounding words are the least durable part.
    SECTION("no-match branch, alternate phrasing") {
        auto ev =
            backend.classify_error("// There are no identical supplies available!", paused_ctx());
        REQUIRE(ev.has_value());
        CHECK(ev->detail.find("no matching spool") != std::string::npos);
    }
    SECTION("refill-off branch, alternate phrasing") {
        auto ev = backend.classify_error("// Material automatic refill is disabled", paused_ctx());
        REQUIRE(ev.has_value());
        CHECK(ev->detail.find("Auto-Refill is off") != std::string::npos);
    }
    SECTION("bare line with no // prefix still matches") {
        auto ev = backend.classify_error("no identical supplies", paused_ctx());
        REQUIRE(ev.has_value());
        CHECK(ev->raw_detail == "no identical supplies");
    }
}

TEST_CASE("CFS runout: weak-hint fallback needs the box latch AND a pause", "[ams][cfs][1250]") {
    CfsRemapHelper backend;

    // Wording neither matcher recognizes, but the line is about refilling.
    const std::string line = "// material refill aborted";

    SECTION("latch clear: not enough evidence, defer to the generic classifier") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));
        CHECK_FALSE(backend.classify_error(line, paused_ctx()).has_value());
    }

    SECTION("latch set + paused: fires, surfacing the firmware's own words") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(1)));
        auto ev = backend.classify_error(line, paused_ctx());
        REQUIRE(ev.has_value());
        // Weaker evidence, so it must NOT claim which give-up path ran.
        CHECK(ev->detail == "material refill aborted");
        CHECK(ev->recovery_actions.size() == 2);
    }

    SECTION("latch set but not paused: still nothing") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(1)));
        helix::ClassifyContext idle_ctx;
        idle_ctx.is_paused = false;
        CHECK_FALSE(backend.classify_error(line, idle_ctx).has_value());
    }
}

TEST_CASE("CFS runout: an unpaused give-up line is not a runout", "[ams][cfs][1250]") {
    CfsRemapHelper backend;
    helix::ClassifyContext idle_ctx; // is_paused = false

    // The firmware pauses BEFORE running BOX_CHECK_MATERIAL_REFILL, so an
    // unpaused occurrence is a human echoing the words or poking the macro.
    CHECK_FALSE(backend.classify_error("// no identical supplies", idle_ctx).has_value());
    CHECK_FALSE(
        backend.classify_error("// disable material automatic refill", idle_ctx).has_value());
}

TEST_CASE("CFS runout: `!!` lines stay with the generic key8xx classifier", "[ams][cfs][1250]") {
    CfsRemapHelper backend;
    // The box latch is set, so nothing but the `!!` gate can be refusing these.
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(1)));

    // key840 keeps its existing generic decode + hardcoded "Reset CFS" action.
    // Claiming it here would double-surface (a backend modal AND the generic one)
    // or silently replace the coded decode.
    CHECK_FALSE(
        backend.classify_error(R"(!! {"code":"key840","values":[]})", paused_ctx()).has_value());

    // Even a `!!` that happens to carry the give-up wording is refused — the
    // inverted gate is unconditional, so the two channels cannot both claim it.
    CHECK_FALSE(backend.classify_error("!! no identical supplies", paused_ctx()).has_value());
    CHECK_FALSE(backend.classify_error("!! material refill aborted", paused_ctx()).has_value());
}

TEST_CASE("CFS runout: ordinary console chatter is ignored", "[ams][cfs][1250]") {
    CfsRemapHelper backend;
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(1)));

    // A paused print with the latch set is the state most likely to produce a
    // false positive, so that is the state these are checked in.
    for (const char* line : {"ok", "// echo: busy", "// Klipper state: Ready",
                             "// probe at 10.000,10.000 is z=0.100", ""}) {
        CAPTURE(line);
        CHECK_FALSE(backend.classify_error(line, paused_ctx()).has_value());
    }
}

// ============================================================================
// Endless spool capabilities
// ============================================================================
//
// CFS had no capability test at all, and its old answer was
// {supported=true, editable=false, description="Auto-refill enabled"|"disabled"} —
// so auto-refill on and off were indistinguishable to any UI, and the only place
// the real state lived was an untranslated English string.

TEST_CASE("CFS endless spool: auto-refill on and off are distinguishable",
          "[ams][cfs][endless_spool][1391]") {
    SECTION("auto_refill=1 with a two-lane same_material group reads as available and ON") {
        CfsRemapHelper backend;
        json box = make_runout_box(0);
        // make_runout_box colors: T1A=0FFFFFF, T1B/T1C/T1D=01A1A1A, all
        // material 101001. T1B+T1C form one real pairing; the live-K2 shape
        // from CREALITY_CFS_K2_INTERNALS.md § "Top-Level Fields".
        box["same_material"] =
            json::array({json::array({"101001", "01A1A1A", json::array({"T1B", "T1C"}), "PLA"}),
                         json::array({"101001", "0FFFFFF", json::array({"T1A"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1D"}), "PLA"})});
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));

        auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.availability == EndlessSpoolAvailability::Available);
        CHECK(caps.enabled == EndlessSpoolEnabled::On);
        CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
        CHECK(caps.restriction == EndlessSpoolRestriction::FirmwareManaged);
        CHECK_FALSE(caps.editable());
    }

    SECTION("auto_refill=1 with same_material present but no pairing reads as ON WITHOUT "
            "BACKUP") {
        // The honest negative (#1391): the setting is on, but the firmware's
        // own grouping says every group is a singleton, so a runout would stop
        // the print anyway. Advertising plain On here is the false promise the
        // issue exists to remove.
        CfsRemapHelper backend;
        json box = make_runout_box(0);
        box["same_material"] =
            json::array({json::array({"101001", "0FFFFFF", json::array({"T1A"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1B"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1C"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1D"}), "PLA"})});
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));

        auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.availability == EndlessSpoolAvailability::Available);
        CHECK(caps.enabled == EndlessSpoolEnabled::OnWithoutBackup);
        // Still firmware-managed: the honest state changes WHAT WE SAY, not
        // what we claim to control.
        CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
        CHECK(caps.restriction == EndlessSpoolRestriction::FirmwareManaged);
    }

    SECTION("auto_refill=1 with no same_material key stays ON (no data is not a negative)") {
        // The flat dialect never sends same_material, and a stock delta frame
        // may omit it; "we did not read the grouping" must not be reported as
        // "nothing groups". Only a parsed list with no pairing justifies the
        // degraded answer.
        CfsRemapHelper backend;
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));

        auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.availability == EndlessSpoolAvailability::Available);
        CHECK(caps.enabled == EndlessSpoolEnabled::On);
        CHECK(caps.restriction == EndlessSpoolRestriction::FirmwareManaged);
    }

    SECTION("same_material lane lists parse into per-slot group ordinals") {
        CfsRemapHelper backend;
        json box = make_runout_box(0);
        box["same_material"] =
            json::array({json::array({"101001", "01A1A1A", json::array({"T1B", "T1C"}), "PLA"}),
                         json::array({"101001", "0FFFFFF", json::array({"T1A"}), "PLA"})});
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));

        const auto info = backend.get_system_info();
        CHECK(info.endless_spool_groups_reported);
        // TNN address space: one entry per addressable bay T1A..T4D.
        REQUIRE(info.endless_spool_group_ids.size() == 16);
        CHECK(info.endless_spool_group_ids[0] == 1); // T1A: singleton group
        CHECK(info.endless_spool_group_ids[1] == 0); // T1B: paired with T1C
        CHECK(info.endless_spool_group_ids[2] == 0);
        CHECK(info.endless_spool_group_ids[3] == -1); // T1D: not grouped
        for (int i = 4; i < 16; ++i) {
            CHECK(info.endless_spool_group_ids[i] == -1); // unaddressed bays
        }
    }

    SECTION("no same_material key leaves the grouping data empty and unreported") {
        CfsRemapHelper backend;
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));

        const auto info = backend.get_system_info();
        CHECK_FALSE(info.endless_spool_groups_reported);
        CHECK(info.endless_spool_group_ids.empty());
    }

    SECTION("a stock delta frame without same_material retains the known grouping") {
        // A stock delta carries a changed T1 subtree but omits same_material
        // (the field rides full frames). The honest warning must survive that
        // frame rather than reverting to plain On until the firmware next
        // re-sends the list - the same presence-gating rule filament_runout
        // already follows.
        CfsRemapHelper backend;
        json grouped = make_runout_box(0);
        grouped["same_material"] =
            json::array({json::array({"101001", "0FFFFFF", json::array({"T1A"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1B"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1C"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1D"}), "PLA"})});
        CfsTestAccess::handle_status(backend, make_cfs_notification(grouped));
        REQUIRE(backend.get_endless_spool_capabilities().enabled ==
                EndlessSpoolEnabled::OnWithoutBackup);

        // Delta: units present, no same_material key at all.
        json delta = make_runout_box(0);
        delta["T1"]["remain_len"] = std::vector<std::string>{"40", "0", "46", "50"};
        CfsTestAccess::handle_status(backend, make_cfs_notification(delta));

        CHECK(backend.get_endless_spool_capabilities().enabled ==
              EndlessSpoolEnabled::OnWithoutBackup);
        const auto info = backend.get_system_info();
        CHECK(info.endless_spool_groups_reported);
        CHECK(info.endless_spool_group_ids.size() == 16);
    }

    SECTION("a flat frame drops stock-era grouping (schema transition, not a delta)") {
        // The flat dialect never sends same_material, so the presence gate
        // alone would keep answering from the stock frame's grouping forever
        // after a mid-session firmware swap. A schema change is a real
        // transition: the grouping is cleared, and the capability falls back
        // to the plain On answer (unknown, not a negative).
        CfsRemapHelper backend;
        json grouped = make_runout_box(0);
        grouped["same_material"] =
            json::array({json::array({"101001", "0FFFFFF", json::array({"T1A"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1B"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1C"}), "PLA"}),
                         json::array({"101001", "01A1A1A", json::array({"T1D"}), "PLA"})});
        CfsTestAccess::handle_status(backend, make_cfs_notification(grouped));
        REQUIRE(backend.get_endless_spool_capabilities().enabled ==
                EndlessSpoolEnabled::OnWithoutBackup);

        json flat = json::parse(R"({
            "driver_ready": true, "api_version": 1, "state": "IDLE",
            "runout": null, "runout_swap_enabled": true,
            "slots": [
                {"index": 0, "present": true, "loaded": false,
                 "material": "PLA", "color": "#111111"},
                {"index": 1, "present": true, "loaded": false,
                 "material": "PC", "color": "#F2F2F2"},
                {"index": 2, "present": true, "loaded": false,
                 "material": "PLA", "color": "#111111"},
                {"index": 3, "present": false, "loaded": false,
                 "material": "", "color": ""}
            ]
        })");
        CfsTestAccess::handle_status(backend, make_cfs_notification(flat));

        CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
        const auto info = backend.get_system_info();
        CHECK_FALSE(info.endless_spool_groups_reported);
        CHECK(info.endless_spool_group_ids.empty());
    }

    SECTION("auto_refill=0 reads as available and OFF") {
        CfsRemapHelper backend;
        json box = make_runout_box(0);
        box["auto_refill"] = 0;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));

        auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.availability == EndlessSpoolAvailability::Available);
        CHECK(caps.enabled == EndlessSpoolEnabled::Off);
        CHECK(caps.restriction == EndlessSpoolRestriction::FirmwareManaged);
    }

    SECTION("no per-slot relation is reported, so the UI has no dropdown to draw") {
        // The old shape (available + an empty per-slot config) made the context
        // menu render a backup dropdown that could only ever read "None", with no
        // way to tell that apart from "no backup configured".
        CfsRemapHelper backend;
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));

        CHECK(backend.get_endless_spool_config().empty());
        CHECK(endless_spool_backup_for(backend.get_endless_spool_config(), 0) == -1);
    }

    SECTION("writes are refused with the firmware-managed reason") {
        CfsRemapHelper backend;
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));

        auto result = backend.set_endless_spool_backup(0, 1);
        CHECK_FALSE(result.success());
        CHECK(result.result == AmsResult::NOT_SUPPORTED);
        CHECK(result.user_msg ==
              endless_spool_restriction_text(EndlessSpoolRestriction::FirmwareManaged));

        CHECK_FALSE(backend.reset_endless_spool().success());
    }
}

TEST_CASE("CFS endless spool: nothing is claimed before the first box frame",
          "[ams][cfs][endless_spool]") {
    // endless_spool_enabled starts false because a bool has to start somewhere,
    // not because the firmware said so. Answering Off from it puts "will not
    // switch spools on runout" on screen with no data behind it, and the frame
    // that lands a couple of seconds later then contradicts it — the line
    // appears and vanishes. Unknown says we do not know, NotReady says why.
    CfsRemapHelper backend;

    auto caps = backend.get_endless_spool_capabilities();
    CHECK(caps.enabled == EndlessSpoolEnabled::Unknown);
    CHECK(caps.restriction == EndlessSpoolRestriction::NotReady);
    CHECK(caps.editability == EndlessSpoolEditability::ReadOnly);
    CHECK_FALSE(caps.editable());

    // The first real frame answers for real.
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));
    auto answered = backend.get_endless_spool_capabilities();
    CHECK(answered.enabled == EndlessSpoolEnabled::On);
    CHECK(answered.restriction == EndlessSpoolRestriction::FirmwareManaged);
}

namespace {
// The boot sequence a K2 publishes: the first full frame names every unit
// disconnected (they have not answered the RS-485 poll yet), and the unit that
// comes up arrives later as a delta carrying only its own subtree. The
// top-level fields ride the first frame and are never resent while unchanged.
json make_boot_box_all_units_down(const json& full) {
    json box = full;
    box["T1"]["state"] = "None";
    return box;
}

json make_unit_up_delta(const json& full) {
    return json{{"T1", full["T1"]}};
}
} // namespace

TEST_CASE("CFS endless spool: the boot frame's auto_refill survives units coming up later",
          "[ams][cfs][endless_spool]") {
    CfsRemapHelper backend;

    SECTION("auto_refill=1 reads On once the unit connects") {
        const json full = make_runout_box(0);
        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_boot_box_all_units_down(full)));
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_unit_up_delta(full)));

        CHECK(backend.get_system_info().endless_spool_enabled);
        CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
    }

    SECTION("auto_refill=0 reads Off once the unit connects") {
        json full = make_runout_box(0);
        full["auto_refill"] = 0;
        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_boot_box_all_units_down(full)));
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_unit_up_delta(full)));

        CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::Off);
    }

    SECTION("with no frame ever carrying auto_refill, a connected unit is still Unknown") {
        json full = make_runout_box(0);
        full.erase("auto_refill");
        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_boot_box_all_units_down(full)));
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_unit_up_delta(full)));

        const auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.enabled == EndlessSpoolEnabled::Unknown);
        CHECK(caps.restriction == EndlessSpoolRestriction::NotReady);
    }

    SECTION("a later delta that omits auto_refill keeps the value") {
        const json full = make_runout_box(0);
        CfsTestAccess::handle_status(backend, make_cfs_notification(full));
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_unit_up_delta(full)));

        CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
    }
}

TEST_CASE("CFS endless spool: boot-frame grouping and tool map survive units coming up later",
          "[ams][cfs][endless_spool]") {
    CfsRemapHelper backend;
    json full = make_runout_box(0);
    // Every group a singleton, so the grouping is what turns On into
    // OnWithoutBackup.
    full["same_material"] =
        json::array({json::array({"101001", "0FFFFFF", json::array({"T1A"}), "PLA"}),
                     json::array({"101001", "01A1A1A", json::array({"T1B"}), "PLA"})});
    full["map"]["T1A"] = "T1B";

    CfsTestAccess::handle_status(backend,
                                 make_cfs_notification(make_boot_box_all_units_down(full)));
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_unit_up_delta(full)));

    CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::OnWithoutBackup);
    const auto map = backend.get_tool_mapping();
    REQUIRE_FALSE(map.empty());
    CHECK(map[0] == 1);
}

TEST_CASE("CFS Endless Spool switch follows the box-reported state", "[ams][cfs][endless_spool]") {
    CfsRemapHelper backend;

    SECTION("before any frame the switch is not offered") {
        CHECK_FALSE(backend.get_endless_spool_capabilities().switchable);
        CHECK_FALSE(backend.set_endless_spool_enabled(true).success());
    }

    SECTION("auto_refill=1 reports on, switchable") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));
        const auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.switchable);
        CHECK(caps.enabled == EndlessSpoolEnabled::On);
    }

    SECTION("auto_refill=0 reports off, switchable") {
        json box = make_runout_box(0);
        box["auto_refill"] = 0;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        const auto caps = backend.get_endless_spool_capabilities();
        CHECK(caps.switchable);
        CHECK(caps.enabled == EndlessSpoolEnabled::Off);
    }

    SECTION("the old per-backend toggle action is gone") {
        CHECK_FALSE(find_action(backend, "toggle_auto_refill").has_value());
    }
}

TEST_CASE("CFS Endless Spool switch sends the switch's value", "[ams][cfs][endless_spool]") {
    CfsAutoRefillHelper backend;
    backend.mark_running();

    SECTION("switch on while the box reports on sends ENABLE=1") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));
        backend.captured.clear();
        REQUIRE(backend.set_endless_spool_enabled(true).success());
        CHECK(backend.captured == std::vector<std::string>{"BOX_ENABLE_AUTO_REFILL ENABLE=1"});
        drain_calib_queue();
    }

    SECTION("switch off while the box reports off sends ENABLE=0") {
        json box = make_runout_box(0);
        box["auto_refill"] = 0;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        backend.captured.clear();
        REQUIRE(backend.set_endless_spool_enabled(false).success());
        CHECK(backend.captured == std::vector<std::string>{"BOX_ENABLE_AUTO_REFILL ENABLE=0"});
        drain_calib_queue();
    }
}

TEST_CASE("CFS Endless Spool switch: the sent state is what the status and switch show",
          "[ams][cfs][endless_spool]") {
    // The box resends auto_refill only when it changes, so nothing else will
    // tell the status line about a send.
    CfsAutoRefillHelper backend;
    backend.mark_running();
    const json full = make_runout_box(0);
    CfsTestAccess::handle_status(backend, make_cfs_notification(full));
    REQUIRE(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);

    REQUIRE(backend.set_endless_spool_enabled(false).success());
    drain_calib_queue();
    CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::Off);

    // A unit delta afterwards must not resurrect the pre-send value.
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_unit_up_delta(full)));
    CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::Off);

    // The box's own report still wins over the optimistic value.
    CfsTestAccess::handle_status(backend, make_cfs_notification(json{{"auto_refill", 1}}));
    CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
}

TEST_CASE("CFS Endless Spool switch: a send Klipper does not complete changes nothing",
          "[ams][cfs][endless_spool]") {
    CfsAutoRefillHelper backend;
    backend.mark_running();
    backend.reject = true;
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));
    REQUIRE(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);

    REQUIRE(backend.set_endless_spool_enabled(false).success());
    drain_calib_queue();
    REQUIRE(backend.captured.back() == "BOX_ENABLE_AUTO_REFILL ENABLE=0");

    CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
}

TEST_CASE("CFS Endless Spool switch speaks the box module's dialect",
          "[ams][cfs][flat][endless_spool]") {
    CfsAutoRefillHelper backend;
    backend.mark_running();

    SECTION("the identified fork sends its runout-swap setter") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));
        backend.captured.clear();
        REQUIRE(backend.set_endless_spool_enabled(false).success());
        CHECK(backend.captured == std::vector<std::string>{"_BOX_SET_RUNOUT_SWAP ENABLE=0"});
        drain_calib_queue();
        CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::Off);
    }

    SECTION("an unidentified flat module is refused and sent nothing") {
        json box = make_flat_fork_box();
        box.erase("api_version");
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        backend.captured.clear();
        CHECK_FALSE(backend.get_endless_spool_capabilities().switchable);
        CHECK_FALSE(backend.set_endless_spool_enabled(true).success());
        CHECK(backend.captured.empty());
    }
}

TEST_CASE("CFS endless spool: a backend restart forgets the enable bit",
          "[ams][cfs][endless_spool]") {
    CfsRemapHelper backend;
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));
    REQUIRE(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);

    CfsTestAccess::call_on_started(backend);
    CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::Unknown);
}

// ===========================================================================
// Bypass declaration lifetime — what actually means "the CFS took the feed back"
// ===========================================================================
//
// Field evidence, K2 Plus 2026-08-18. Bypass was declared (BOX_ENABLE_CFS_PRINT
// ENABLE=0) at 23:13 and restored cleanly across a restart at 00:34 with the box
// still reporting enable=0. By the next restart `enable` had returned to 1 with
// no host command in between: no BOX_ENABLE_CFS_PRINT anywhere in klippy.log, no
// disable_bypass() in ours, and the prints in that window were plain Moonraker
// start_print calls from Fluidd, which runs nothing vendor-specific. The box
// re-arms itself.
//
// Dropping the declaration on `enable` alone therefore threw bypass away on the
// first full frame after every restart (partial frames omit the field, so it only
// ever bit at startup) while the external spool was still feeding the nozzle.

TEST_CASE("CFS drops the bypass declaration once a bay is actually loaded", "[ams][cfs][bypass]") {
    // The real drift case the guard exists for: the CFS is feeding again, so the
    // declaration is stale and must not permit a later re-derivation.
    CfsRemapHelper cfs;
    CfsTestAccess::set_bypass_declared(cfs, true);

    json box = make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
    box["enable"] = 1;
    box["T1"]["filament"] = "A"; // bay 1 slot A is the active lane
    CfsTestAccess::handle_status(cfs, make_cfs_notification(box));

    CHECK_FALSE(CfsTestAccess::bypass_declared(cfs));
}

TEST_CASE("CFS drops the bypass declaration for a loaded bay even while stood down",
          "[ams][cfs][bypass]") {
    // enable=0 with a bay loaded: the box is not participating in prints but a
    // lane is threaded and named active. Gating the drop on enable==1 as well
    // would leave the declaration latched with the CFS holding the path.
    CfsRemapHelper cfs;
    CfsTestAccess::set_bypass_declared(cfs, true);

    json box = make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
    box["enable"] = 0;
    box["T1"]["filament"] = "A";
    CfsTestAccess::handle_status(cfs, make_cfs_notification(box));

    CHECK_FALSE(CfsTestAccess::bypass_declared(cfs));
}

namespace {

/// A stock `box` frame with nothing on the bus, as a K2 without a CFS sends it:
/// every address reports "None" and the box itself reports "disconnect".
json make_empty_bus_box() {
    json box = json::parse(R"({"state": "disconnect", "filament": 0, "enable": 1,
                               "auto_refill": 0, "filament_useup": 1, "map": {}})");
    for (const char* unit : {"T1", "T2", "T3", "T4"}) {
        box[unit] = {{"state", "None"},
                     {"filament", "None"},
                     {"version", "-1"},
                     {"vender", {"-1", "-1", "-1", "-1"}},
                     {"remain_len", {"-1", "-1", "-1", "-1"}},
                     {"color_value", {"-1", "-1", "-1", "-1"}},
                     {"material_type", {"-1", "-1", "-1", "-1"}}};
    }
    return box;
}

} // namespace

TEST_CASE("CFS with no unit on the bus feeds only the external spool", "[ams][cfs][bypass][1904]") {
    CfsRemapHelper cfs;
    cfs.mark_running();

    SECTION("before any box frame it claims nothing") {
        CHECK_FALSE(cfs.get_system_info().external_spool_only);
        CHECK_FALSE(cfs.is_bypass_active());
    }

    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().units.empty());

    SECTION("an empty bus is external-spool-only, bypass with no declaration") {
        const auto info = cfs.get_system_info();
        CHECK(info.external_spool_only);
        CHECK_FALSE(CfsTestAccess::bypass_declared(cfs));
        CHECK(cfs.is_bypass_active());
        CHECK_FALSE(cfs.requires_slot_selection_for_load());
        // Nothing to switch between: the toggle has no other side.
        CHECK_FALSE(info.supports_bypass);
    }

    SECTION("the toolhead sensor decides whether the spool is loaded") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        CfsTestAccess::handle_status(cfs, json{{"params", json::array({json::object(), 0})}});
        CHECK(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/false);
        CfsTestAccess::handle_status(cfs, json{{"params", json::array({json::object(), 0})}});
        CHECK(cfs.get_system_info().current_slot == -1);
    }

    SECTION("unload of the loaded spool runs the external-spool script") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        CfsTestAccess::handle_status(cfs, json{{"params", json::array({json::object(), 0})}});
        REQUIRE(cfs.unload_filament(helix::ui::kExternalSpoolSlot).result == AmsResult::SUCCESS);
        REQUIRE(cfs.dispatched.size() == 1);
        CHECK(cfs.dispatched[0] ==
              AmsBackendCfs::bypass_unload_gcode(CfsTestAccess::macro_variant(cfs),
                                                 /*has_quit_material=*/false));
    }

    SECTION("a unit coming online ends it, loaded spool included") {
        CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
        CfsTestAccess::handle_status(cfs, json{{"params", json::array({json::object(), 0})}});
        REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

        json box =
            make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
        CfsTestAccess::handle_status(cfs, make_cfs_notification(box));
        const auto info = cfs.get_system_info();
        CHECK_FALSE(info.external_spool_only);
        CHECK_FALSE(cfs.is_bypass_active());
        CHECK(info.supports_bypass);
        CHECK(info.current_slot != helix::ui::kExternalSpoolSlot);
    }
}

TEST_CASE("CFS boot frame with no unit answered yet is not an empty bus",
          "[ams][cfs][bypass][1904][1933]") {
    // A K2 with a CFS boots with its first full frame naming every address
    // "None" (the units have not answered the RS-485 poll), while the box
    // reports itself connected. The unit arrives later as a delta.
    CfsRemapHelper cfs;
    cfs.mark_running();
    CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);

    json boot = make_empty_bus_box();
    boot["state"] = "connect";
    CfsTestAccess::handle_status(cfs, make_cfs_notification(boot));
    REQUIRE(cfs.get_system_info().units.empty());

    auto check_never_single_spool = [&] {
        const auto info = cfs.get_system_info();
        CHECK_FALSE(info.external_spool_only);
        CHECK(info.presents_filament_system());
        CHECK_FALSE(cfs.is_bypass_active());
        CHECK(info.current_slot != helix::ui::kExternalSpoolSlot);
    };
    check_never_single_spool();

    // A frame carrying only the toolhead sensor re-derives the loaded path.
    CfsTestAccess::handle_status(cfs, json{{"params", json::array({json::object(), 0})}});
    check_never_single_spool();

    SECTION("the unit answering keeps it a filament system") {
        json full =
            make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
        CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"T1", full["T1"]}}));
        REQUIRE_FALSE(cfs.get_system_info().units.empty());
        check_never_single_spool();
    }

    SECTION("a box state without a value decides nothing") {
        json bare = make_empty_bus_box();
        bare.erase("state");
        CfsRemapHelper fresh;
        CfsTestAccess::handle_status(fresh, make_cfs_notification(bare));
        CHECK_FALSE(fresh.get_system_info().external_spool_only);
    }

    SECTION("the box reporting disconnect settles it as an empty bus") {
        CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"state", "disconnect"}}));
        CHECK(cfs.get_system_info().external_spool_only);
        CHECK(cfs.is_bypass_active());

        // And back: the box reconnecting with no unit yet is undecided again.
        CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"state", "connect"}}));
        CHECK_FALSE(cfs.get_system_info().external_spool_only);
    }
}

namespace {

/// configfile.settings naming one CFS at address 1, as a K2 Plus saves it.
json registered_unit_settings() {
    return json::parse(R"({"auto_addr": {"mb_addr_table_uniids":
        [[19, 103, 59, 72, 36, 34, 176, 3, 54, 53, 52, 52], [0], [0], [0]]}})");
}

json no_unit_settings() {
    return json::parse(R"({"auto_addr": {"mb_addr_table_uniids": [[0], [0], [0], [0]]}})");
}

/// T1 as a K2 Plus reports it once bus discovery reaches the unit.
json k2_plus_t1_connected() {
    return json::parse(R"({"state": "connect", "filament": "None", "filament_detected": "None",
        "mode": "0", "version": "1.1.3", "sn": "10000882925L125DBZC",
        "uuid": [19, 103, 59, 72, 36, 34, 176, 3, 54, 53, 52, 52],
        "vender": ["unknown", "unknown", "unknown", "unknown"],
        "remain_len": ["100", "100", "100", "100"],
        "color_value": ["0FFFFFF", "0C12E1F", "0101820", "0000000"],
        "material_type": ["101001", "101001", "101001", "101001"],
        "change_color_num": ["2", "1", "0", "0"]})");
}

/// The box a K2 Plus with its CFS attached publishes from Klipper startup: the
/// box state "None" and every address "None".
json k2_plus_startup_box() {
    json box = make_empty_bus_box();
    box["state"] = "None";
    return box;
}

/// A K2 that is never single-spool: no external_spool_only, no bypass, and the
/// toolhead filament claimed by no external spool.
void check_not_single_spool(const AmsBackendCfs& cfs) {
    const auto info = cfs.get_system_info();
    CHECK_FALSE(info.external_spool_only);
    CHECK(info.presents_filament_system());
    CHECK_FALSE(cfs.is_bypass_active());
    CHECK(info.current_slot != helix::ui::kExternalSpoolSlot);
}

/// The toolhead sensor reads filament, so a premature verdict would engage -2.
void feed_toolhead_filament(AmsBackendCfs& cfs) {
    CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
    CfsTestAccess::handle_status(cfs, json{{"params", json::array({json::object(), 0})}});
}

} // namespace

TEST_CASE("CFS with a registered unit waits out the boot-time empty bus",
          "[ams][cfs][bypass][1904][1933]") {
    // The measured K2 Plus cold boot: box "None" at Klipper startup and ready,
    // "disconnect" about 7 s after ready, T1 answering at about 38 s, then the
    // box "connect".
    CfsRemapHelper cfs;
    cfs.mark_running();
    CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());

    CfsTestAccess::handle_status(cfs, make_cfs_notification(k2_plus_startup_box()));
    feed_toolhead_filament(cfs);
    check_not_single_spool(cfs);

    CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"state", "disconnect"}}));
    feed_toolhead_filament(cfs);
    check_not_single_spool(cfs);

    CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"T1", k2_plus_t1_connected()}}));
    REQUIRE_FALSE(cfs.get_system_info().units.empty());
    check_not_single_spool(cfs);

    CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"state", "connect"}}));
    check_not_single_spool(cfs);

    SECTION("the settle time passing after the unit answered changes nothing") {
        CfsTestAccess::expire_unit_settle(cfs);
        check_not_single_spool(cfs);
    }
}

TEST_CASE("CFS with no registered unit is single-spool when the box reports disconnect",
          "[ams][cfs][bypass][1904][1933]") {
    CfsRemapHelper cfs;
    cfs.mark_running();

    SECTION("an empty address table") {
        CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    }
    SECTION("no address table at all") {
        CfsTestAccess::answer_unit_registration(cfs, json::object());
    }

    CfsTestAccess::handle_status(cfs, make_cfs_notification(k2_plus_startup_box()));
    CHECK_FALSE(cfs.get_system_info().external_spool_only);

    CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"state", "disconnect"}}));
    feed_toolhead_filament(cfs);
    const auto info = cfs.get_system_info();
    CHECK(info.external_spool_only);
    CHECK_FALSE(info.supports_bypass);
    CHECK(cfs.is_bypass_active());
    CHECK(info.current_slot == helix::ui::kExternalSpoolSlot);
}

TEST_CASE("CFS with a registered unit that never answers is single-spool after the settle time",
          "[ams][cfs][bypass][1904][1933]") {
    // A CFS unplugged since printer.cfg last saved it still leaves its entry.
    CfsRemapHelper cfs;
    cfs.mark_running();
    CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
    CfsTestAccess::handle_status(cfs, make_cfs_notification(k2_plus_startup_box()));
    CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"state", "disconnect"}}));
    feed_toolhead_filament(cfs);
    check_not_single_spool(cfs);

    CfsTestAccess::expire_unit_settle(cfs);
    const auto info = cfs.get_system_info();
    CHECK(info.external_spool_only);
    CHECK_FALSE(info.supports_bypass);
    CHECK(cfs.is_bypass_active());
    CHECK(info.current_slot == helix::ui::kExternalSpoolSlot);

    SECTION("a unit answering late still ends it") {
        CfsTestAccess::handle_status(cfs,
                                     make_cfs_notification(json{{"T1", k2_plus_t1_connected()}}));
        check_not_single_spool(cfs);
        CHECK(cfs.get_system_info().supports_bypass);
    }
}

TEST_CASE("CFS decides nothing on an empty bus until printer.cfg has answered",
          "[ams][cfs][bypass][1904][1933]") {
    CfsRemapHelper cfs;
    cfs.mark_running();
    CfsTestAccess::await_unit_registration(cfs);
    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    feed_toolhead_filament(cfs);
    check_not_single_spool(cfs);

    SECTION("an answer of no unit settles it at once") {
        CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
        CHECK(cfs.get_system_info().external_spool_only);
        CHECK(cfs.is_bypass_active());
    }
    SECTION("an answer naming a unit keeps waiting") {
        CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
        check_not_single_spool(cfs);
    }
    SECTION("no answer at all still ends at the settle time") {
        CfsTestAccess::expire_unit_settle(cfs);
        CHECK(cfs.get_system_info().external_spool_only);
    }
}

namespace {

/// A CFS backend on a client that records its queries and answers none, so a
/// test decides when the configfile answer lands.
struct UnansweredClientCfs : AmsBackendCfs {
    explicit UnansweredClientCfs(helix::IMoonrakerClient* c) : AmsBackendCfs(nullptr, c) {}
    AmsError execute_gcode(const std::string& gcode) override {
        captured.push_back(gcode);
        return AmsErrorHelper::success();
    }
    void mark_running() {
        running_ = true;
    }
    std::vector<std::string> captured;
};

long configfile_queries(const helix::test::FakeMoonrakerClient& client) {
    return std::count_if(client.rpc_calls.begin(), client.rpc_calls.end(), [](const auto& c) {
        return c.params.contains("objects") && c.params["objects"].contains("configfile");
    });
}

} // namespace

TEST_CASE("CFS with no registered unit stays single-spool across Refresh RFID",
          "[ams][cfs][bypass][1904][1933]") {
    // The action re-queries the box; that is not a new session, so it may not
    // reopen the settle window or fetch the configfile again.
    helix::test::FakeMoonrakerClient client;
    UnansweredClientCfs cfs(&client);

    CfsTestAccess::call_on_started(cfs);
    REQUIRE(configfile_queries(client) == 1);
    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().external_spool_only);

    REQUIRE(cfs.execute_device_action("refresh_rfid", std::any{}).result == AmsResult::SUCCESS);
    // The re-query's answer arrives as a full box frame.
    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    CHECK(cfs.get_system_info().external_spool_only);
    CHECK(configfile_queries(client) == 1);
}

TEST_CASE("CFS with no registered unit stays single-spool across a Klipper restart",
          "[ams][cfs][bypass][1904][1933]") {
    helix::test::FakeMoonrakerClient client;
    UnansweredClientCfs cfs(&client);
    cfs.mark_running();
    CfsTestAccess::call_on_started(cfs);
    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    feed_toolhead_filament(cfs);
    REQUIRE(cfs.get_system_info().external_spool_only);
    REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

    auto check_single_spool = [&cfs] {
        const auto info = cfs.get_system_info();
        CHECK(info.external_spool_only);
        CHECK_FALSE(info.supports_bypass);
        CHECK(info.current_slot == helix::ui::kExternalSpoolSlot);
    };

    // The configfile is asked again, and the frames of a Klipper start arrive
    // before it answers: the box "None", then "disconnect".
    cfs.on_klipper_restarted();
    CHECK(configfile_queries(client) == 2);
    CfsTestAccess::handle_status(cfs, make_cfs_notification(k2_plus_startup_box()));
    feed_toolhead_filament(cfs);
    check_single_spool();
    CfsTestAccess::handle_status(cfs, make_cfs_notification(json{{"state", "disconnect"}}));
    check_single_spool();

    CfsTestAccess::answer_unit_registration(cfs, no_unit_settings());
    check_single_spool();
}

TEST_CASE("CFS with a registered unit gets a new settle window on a Klipper restart",
          "[ams][cfs][bypass][1904][1933]") {
    helix::test::FakeMoonrakerClient client;
    UnansweredClientCfs cfs(&client);
    cfs.mark_running();
    CfsTestAccess::call_on_started(cfs);
    CfsTestAccess::answer_unit_registration(cfs, registered_unit_settings());
    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    CfsTestAccess::expire_unit_settle(cfs);
    REQUIRE(cfs.get_system_info().external_spool_only);

    // A SAVE_CONFIG restart may come with the unit plugged back in.
    cfs.on_klipper_restarted();
    CHECK(configfile_queries(client) == 2);
    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    CHECK_FALSE(cfs.get_system_info().external_spool_only);

    SECTION("the unit answering ends the wait") {
        CfsTestAccess::handle_status(cfs,
                                     make_cfs_notification(json{{"T1", k2_plus_t1_connected()}}));
        check_not_single_spool(cfs);
    }
    SECTION("the new window running out ends it single-spool again") {
        CfsTestAccess::expire_unit_settle(cfs);
        CHECK(cfs.get_system_info().external_spool_only);
    }
}

TEST_CASE("CFS keeps a unit it has seen when a later frame drops it", "[ams][cfs][bypass][1904]") {
    CfsRemapHelper cfs;
    json box = make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
    CfsTestAccess::handle_status(cfs, make_cfs_notification(box));
    REQUIRE_FALSE(cfs.get_system_info().units.empty());

    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    CHECK_FALSE(cfs.get_system_info().external_spool_only);
    CHECK_FALSE(cfs.is_bypass_active());
}

TEST_CASE("CFS flat schema is never external-spool-only", "[ams][cfs][bypass][1904]") {
    CfsRemapHelper cfs;
    json box = make_flat_fork_box();
    box["slots"] = json::array();
    CfsTestAccess::handle_status(cfs, make_cfs_notification(box));
    REQUIRE(CfsTestAccess::schema(cfs) == CfsSchema::Flat);
    CHECK_FALSE(cfs.get_system_info().external_spool_only);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CFS bypass setters refuse an empty bus, forced controls included",
                 "[ams][cfs][bypass][1904]") {
    helix::test::ForceBypassControlsGuard force;
    REQUIRE(SettingsManager::instance().get_ams_force_bypass_controls());
    CfsRemapHelper cfs;
    cfs.mark_running();
    CfsTestAccess::handle_status(cfs, make_cfs_notification(make_empty_bus_box()));
    REQUIRE(cfs.get_system_info().external_spool_only);
    CfsTestAccess::set_filament_sensor(cfs, /*seen=*/true, /*detected=*/true);
    CfsTestAccess::handle_status(cfs, json{{"params", json::array({json::object(), 0})}});
    REQUIRE(cfs.get_system_info().current_slot == helix::ui::kExternalSpoolSlot);

    CHECK(cfs.enable_bypass().result == AmsResult::NOT_SUPPORTED);
    CHECK(cfs.disable_bypass().result == AmsResult::NOT_SUPPORTED);
    CHECK(cfs.captured.empty());
    CHECK_FALSE(CfsTestAccess::bypass_declared(cfs));
}

TEST_CASE("CFS with a unit on the bus is not external-spool-only", "[ams][cfs][bypass][1904]") {
    CfsRemapHelper cfs;
    json box = make_single_unit_box({"101001", "-1", "-1", "-1"}, {"01A1A1A", "-1", "-1", "-1"});
    // A box stood down by the bypass declaration still has its unit.
    box["enable"] = 0;
    CfsTestAccess::handle_status(cfs, make_cfs_notification(box));
    CHECK_FALSE(cfs.get_system_info().external_spool_only);
    CHECK_FALSE(cfs.is_bypass_active());
}

// ===========================================================================
// Flat schema (community box.py fork): what a delta may and may not overwrite
// ===========================================================================
//
// Moonraker subscribes `box: null`, so these frames are deltas — a frame that
// changed one bay carries neither the gate reading nor the endless-spool
// enable bit. Neither may be reconstructed from a parser default: both parsers
// default them to "no filament / off", which is a claim, not an absence.

namespace {

// A healthy fork box, verbatim in shape from a live K2 Plus: four occupied
// bays, slot 0 loaded and feeding, and the runout-swap chain published because
// runout_swap_enabled is on and a lane is loaded. Note there is no
// filament_useup key on this fork at all — filament_detected is the gate.
json make_flat_fork_box() {
    return json::parse(R"({
        "api_version": 1, "data_ready": true, "driver_ready": true,
        "filament_detected": true, "filament_sensor_error": null,
        "humidity_pct": 34, "loaded_mask": 1, "loaded_slot": 0,
        "runout": {"chain": [1], "loaded_slot": 0},
        "runout_swap_enabled": true, "slot_filament_mask": 15,
        "state": "PRINT", "state_code": 2, "status": "OK", "status_code": 0,
        "temp_c": 23, "tracking_active": true, "unload_after_print_enabled": false,
        "slots": [
            {"index": 0, "external": false, "present": true, "loaded": true,
             "material": "PLA", "color": "#111111", "brand": "eSUN", "name": "Black PLA"},
            {"index": 1, "external": false, "present": true, "loaded": false,
             "material": "PLA", "color": "#F2F2F2", "brand": "eSUN", "name": "White PLA"},
            {"index": 2, "external": false, "present": true, "loaded": false,
             "material": "PETG", "color": "#0A2989", "brand": "Jayo", "name": "Blue PETG"},
            {"index": 3, "external": false, "present": true, "loaded": false,
             "material": "ABS", "color": "#C12E1F", "brand": "Jayo", "name": "Red ABS"}
        ]
    })");
}

} // namespace

TEST_CASE("CFS flat: a loaded bay's path stops short of the nozzle once the switch reads empty",
          "[ams][cfs][flat][path]") {
    CfsRemapHelper backend;
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));
    REQUIRE(backend.get_slot_info(0).status == SlotStatus::LOADED);
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/true);
    CHECK(backend.get_slot_filament_segment(0) == PathSegment::NOZZLE);

    // A switch that has not reported leaves the box's word.
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/false, /*detected=*/false);
    CHECK(backend.get_slot_filament_segment(0) == PathSegment::NOZZLE);

    // Explicitly empty while the box still names the bay.
    CfsTestAccess::set_filament_sensor(backend, /*seen=*/true, /*detected=*/false);
    CHECK(backend.get_slot_filament_segment(0) == PathSegment::OUTPUT);
}

TEST_CASE("CFS flat: the runout-swap plan is not a runout event", "[ams][cfs][flat][1390]") {
    // The plan rides every frame once a lane is loaded and swapping is on, so
    // treating it as an event arms an episode against the lane that just
    // loaded successfully. That episode then strips the lane's remembered
    // Spoolman link the first time the bay reads empty — silent, permanent
    // data loss for a fork user who also runs Spoolman.
    CfsRemapHelper backend;

    // Mid-load: gate already fed, nothing loaded yet, so no chain is published.
    json loading = make_flat_fork_box();
    loading["runout"] = nullptr;
    loading["loaded_slot"] = -1;
    loading["loaded_mask"] = 0;
    loading["slots"][0]["loaded"] = false;
    CfsTestAccess::handle_status(backend, make_cfs_notification(loading));
    REQUIRE_FALSE(backend.get_system_info().filament_runout);

    // Bay 0 remembers a Spoolman link. Seeded directly: the strip reads the
    // override, and nothing about this case depends on how it got there.
    helix::ams::FilamentSlotOverride ovr;
    ovr.material = "PLA";
    ovr.brand = "eSUN";
    ovr.spool_name = "Black PLA";
    ovr.spoolman_id = 137;
    ovr.spoolman_vendor_id = 21;
    CfsTestAccess::seed_override(backend, 0, ovr);

    // Load completes: bay 0 feeding, gate reading true, chain published.
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));
    CHECK_FALSE(backend.get_system_info().filament_runout);

    // The user pulls bay 0's spool later. With an episode armed against that
    // lane, this is the poll that drops its Spoolman link for good.
    json pulled = make_flat_fork_box();
    pulled["slots"][0]["present"] = false;
    pulled["slots"][0]["loaded"] = false;
    pulled["loaded_slot"] = -1;
    pulled["loaded_mask"] = 0;
    CfsTestAccess::handle_status(backend, make_cfs_notification(pulled));

    REQUIRE(backend.get_slot_info(0).status == SlotStatus::EMPTY);
    auto after = CfsTestAccess::get_override(backend, 0);
    REQUIRE(after.has_value());
    CHECK(after->spoolman_id == 137);
    CHECK(after->spoolman_vendor_id == 21);
}

TEST_CASE("CFS flat: a gate reading the frame did not publish leaves the latch",
          "[ams][cfs][flat]") {
    SECTION("a null reading does not invent a runout on a healthy box") {
        // Klipper publishes a sensor field as null until its first read; the
        // sibling filament_sensor_error ships that way on a healthy box. Null
        // is "no reading", which is not the same answer as false.
        CfsRemapHelper backend;
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));
        REQUIRE_FALSE(backend.get_system_info().filament_runout);

        json unread = make_flat_fork_box();
        unread["filament_detected"] = nullptr;
        REQUIRE_NOTHROW(CfsTestAccess::handle_status(backend, make_cfs_notification(unread)));
        CHECK_FALSE(backend.get_system_info().filament_runout);
    }

    SECTION("a null reading does not clear a latched runout") {
        CfsRemapHelper backend;
        json empty_gate = make_flat_fork_box();
        empty_gate["filament_detected"] = false;
        empty_gate["runout"] = nullptr;
        CfsTestAccess::handle_status(backend, make_cfs_notification(empty_gate));
        REQUIRE(backend.get_system_info().filament_runout);

        json unread = make_flat_fork_box();
        unread["filament_detected"] = nullptr;
        unread["runout"] = nullptr;
        CfsTestAccess::handle_status(backend, make_cfs_notification(unread));
        CHECK(backend.get_system_info().filament_runout);
    }

    SECTION("a delta that omits the key entirely leaves the latch") {
        CfsRemapHelper backend;
        json empty_gate = make_flat_fork_box();
        empty_gate["filament_detected"] = false;
        empty_gate["runout"] = nullptr;
        CfsTestAccess::handle_status(backend, make_cfs_notification(empty_gate));
        REQUIRE(backend.get_system_info().filament_runout);

        json delta = make_flat_fork_box();
        delta.erase("filament_detected");
        delta["runout"] = nullptr;
        CfsTestAccess::handle_status(backend, make_cfs_notification(delta));
        CHECK(backend.get_system_info().filament_runout);
    }
}

TEST_CASE("CFS flat: a slot delta does not clear the endless-spool enable bit",
          "[ams][cfs][flat][endless_spool]") {
    CfsRemapHelper backend;

    CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));
    REQUIRE(backend.get_system_info().endless_spool_enabled);
    REQUIRE(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);

    // What Moonraker actually pushes when one bay changes: the slots array and
    // nothing else. runout_swap_enabled did not change, so it is not resent —
    // and a flat frame always carries slots, so this branch always runs.
    json delta = make_flat_fork_box();
    delta.erase("runout_swap_enabled");
    delta["slots"][2]["present"] = false;
    CfsTestAccess::handle_status(backend, make_cfs_notification(delta));

    CHECK(backend.get_system_info().endless_spool_enabled);
    CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
}

// The fork's `runout` object is box.py's swap plan: `loaded_slot` and `chain`,
// the other present slots with identical material and colour in slot order.
// A runout swaps to chain[0], so that edge is the per-slot relation the AMS
// context menu's backup row reads (#1464).
TEST_CASE("CFS flat: runout.chain is the loaded slot's backup edge",
          "[ams][cfs][flat][endless_spool][1464]") {
    CfsRemapHelper backend;
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));

    SECTION("the chain head backs the loaded slot, and the row has a relation to show") {
        const auto caps = backend.get_endless_spool_capabilities();
        const auto cfg = backend.get_endless_spool_config();
        // decide_show_backup_row's inputs: a read-only backend shows the row
        // only when it is available AND reports a relation.
        CHECK(caps.available());
        CHECK_FALSE(cfg.empty());
        CHECK(caps.enabled == EndlessSpoolEnabled::On);
        CHECK(endless_spool_backup_for(cfg, 0) == 1);
        CHECK(endless_spool_backup_for(cfg, 1) == -1);
        CHECK(endless_spool_backup_for(cfg, 2) == -1);
    }

    SECTION("a delta that omits runout keeps the parsed chain") {
        json delta = make_flat_fork_box();
        delta.erase("runout");
        delta["slots"][3]["present"] = false;
        CfsTestAccess::handle_status(backend, make_cfs_notification(delta));
        CHECK(endless_spool_backup_for(backend.get_endless_spool_config(), 0) == 1);
    }

    SECTION("runout null (nothing loaded) clears the relation, not a negative") {
        json idle = make_flat_fork_box();
        idle["runout"] = nullptr;
        idle["loaded_slot"] = -1;
        CfsTestAccess::handle_status(backend, make_cfs_notification(idle));
        CHECK(backend.get_endless_spool_config().empty());
        CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
    }

    SECTION("an empty chain means the loaded spool has no backup") {
        json lonely = make_flat_fork_box();
        lonely["runout"] = json{{"chain", json::array()}, {"loaded_slot", 0}};
        CfsTestAccess::handle_status(backend, make_cfs_notification(lonely));
        CHECK(backend.get_endless_spool_config().empty());
        CHECK(backend.get_endless_spool_capabilities().enabled ==
              EndlessSpoolEnabled::OnWithoutBackup);
    }

    SECTION("only the chain head is a backup; the tail is not a succession") {
        json multi = make_flat_fork_box();
        multi["runout"] = json{{"chain", json::array({0, 3})}, {"loaded_slot", 2}};
        CfsTestAccess::handle_status(backend, make_cfs_notification(multi));
        const auto cfg = backend.get_endless_spool_config();
        CHECK(endless_spool_backup_for(cfg, 2) == 0);
        CHECK(endless_spool_backup_for(cfg, 0) == -1);
        CHECK(endless_spool_backup_for(cfg, 3) == -1);
    }

    SECTION("swap disabled: the plan is published but no backup is claimed") {
        json off = make_flat_fork_box();
        off["runout_swap_enabled"] = false;
        CfsTestAccess::handle_status(backend, make_cfs_notification(off));
        CHECK(backend.get_endless_spool_config().empty());
    }

    SECTION("a chain head that names no other bay states nothing, not a negative") {
        // Only an empty chain is the firmware saying "no backup". A head we
        // cannot map is no statement at all: no relation, and plain On.
        for (const json& chain : {json::array({9}), json::array({0}), json::array({"1"})}) {
            json bad = make_flat_fork_box();
            bad["runout"] = json{{"chain", chain}, {"loaded_slot", 0}};
            REQUIRE_NOTHROW(CfsTestAccess::handle_status(backend, make_cfs_notification(bad)));
            CHECK(backend.get_endless_spool_config().empty());
            CHECK(backend.get_endless_spool_capabilities().enabled == EndlessSpoolEnabled::On);
        }
    }

    SECTION("a stock frame drops the fork-era chain") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));
        CHECK(backend.get_endless_spool_config().empty());
    }
}

namespace {

// The fork numbers slots globally, (box address - 1) * 4 + local. With boxes 2
// and 3 on the bus, slots[].index runs 4..11 (external holder 12), and those
// are our bays' global indices too; box 1's range 0..3 is reserved, absent.
json make_gapped_fork_box() {
    json box = make_flat_fork_box();
    json slots = json::array();
    for (int i = 4; i < 12; ++i) {
        slots.push_back({{"index", i},
                         {"external", false},
                         {"present", true},
                         {"loaded", i == 6},
                         {"material", "PLA"},
                         {"color", i == 9 ? "#111111" : "#F2F2F2"}});
    }
    slots.push_back({{"index", 12},
                     {"external", true},
                     {"present", true},
                     {"loaded", false},
                     {"material", ""},
                     {"color", ""}});
    box["slots"] = slots;
    box["loaded_slot"] = 6;
    box["runout"] = json{{"chain", json::array({8, 10})}, {"loaded_slot", 6}};
    return box;
}

} // namespace

TEST_CASE("CFS flat: payload slot indices are the bays across a box gap",
          "[ams][cfs][flat][endless_spool][1464]") {
    const json box = make_gapped_fork_box();
    CfsRemapHelper backend;
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));

    CHECK(backend.get_system_info().current_slot == 6);
    const auto cfg = backend.get_endless_spool_config();
    CHECK(endless_spool_backup_for(cfg, 6) == 8);
    CHECK(endless_spool_backup_for(cfg, 2) == -1);

    SECTION("the external entry still reads as bypass") {
        json bypass = box;
        bypass["loaded_slot"] = 12;
        bypass["runout"] = nullptr;
        CfsTestAccess::handle_status(backend, make_cfs_notification(bypass));
        CHECK(backend.get_system_info().current_slot == -2);
    }
}

// Commands go the other way: box.py registers T<n> and takes SLOT= in its own
// global numbering, which is the bay's own index, so bay 6 is sent as 6.
TEST_CASE("CFS fork: commands name the firmware slot, not the bay position",
          "[ams][cfs][fork][1464]") {
    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_gapped_fork_box()));

    SECTION("load") {
        REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched == std::vector<std::string>{"T7"});
    }

    SECTION("tool change with a spool loaded swaps through T<n>") {
        REQUIRE(backend.change_tool(8).result == AmsResult::SUCCESS);
        REQUIRE(backend.dispatched == std::vector<std::string>{"T8"});
    }

    SECTION("slot identity write") {
        backend.push(6, "PETG", "eSUN", "", 0x0A2989);
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0].rfind("_BOX_SLOT_SET SLOT=6 ", 0) == 0);
    }

    SECTION("slot clear") {
        backend.push(6, "", "", "", kAmsDefaultSlotColor);
        CHECK(backend.captured == std::vector<std::string>{"_BOX_SLOT_CLEAR SLOT=6"});
    }

    // The box's NAME is the product the bay holds, the same field it reports
    // back as the product, so a catalog pick writes the product's name.
    SECTION("slot identity write names the product") {
        SlotInfo info;
        info.material = "PLA";
        info.brand = "Creality";
        info.color_rgb = 0xD74242;
        info.product_name = "Hyper PLA";
        REQUIRE(backend.push_info(6, info).success());
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0].find(R"( NAME="Hyper PLA" )") != std::string::npos);
    }
    SECTION("with no product the spool's own name is written") {
        SlotInfo info;
        info.material = "PLA";
        info.brand = "Creality";
        info.color_rgb = 0xD74242;
        info.spool_name = "Shelf 3 red";
        REQUIRE(backend.push_info(6, info).success());
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0].find(R"( NAME="Shelf 3 red" )") != std::string::npos);
    }
    // box.py uppercases MATERIAL with Unicode rules the readback match cannot
    // follow past ASCII; BRAND and NAME are stored as sent.
    SECTION("a non-ASCII material is refused with nothing sent") {
        SlotInfo info;
        info.material = "pla-\xC3\xBC"; // "pla-ü"
        info.color_rgb = 0xD74242;
        const auto err = backend.push_info(6, info);
        CHECK_FALSE(err.success());
        CHECK_FALSE(err.user_msg.empty());
        CHECK(backend.captured.empty());
    }
    SECTION("a UTF-8 brand and name go out quoted as written") {
        SlotInfo info;
        info.material = "PLA+";
        info.brand = "Sunlu \xE9\xAB\x98\xE9\x80\x9F"; // "Sunlu 高速"
        info.spool_name = "PolyTerra\xE2\x84\xA2 50%"; // "PolyTerra™ 50%"
        info.color_rgb = 0xD74242;
        REQUIRE(backend.push_info(6, info).success());
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0].find(" BRAND=\"Sunlu \xE9\xAB\x98\xE9\x80\x9F\" ") !=
              std::string::npos);
        CHECK(backend.captured[0].find(" NAME=\"PolyTerra\xE2\x84\xA2 50%\" ") !=
              std::string::npos);
    }
    // Klipper cuts the line at ';' whatever the quoting, and older releases at
    // '#' and '*' too.
    for (const char* material : {"PLA #2", "PLA;M112", "PLA*3"}) {
        DYNAMIC_SECTION("a material Klipper would cut short is refused: " << material) {
            SlotInfo info;
            info.material = material;
            info.color_rgb = 0xD74242;
            const auto err = backend.push_info(6, info);
            CHECK_FALSE(err.success());
            CHECK_FALSE(err.user_msg.empty());
            CHECK(backend.captured.empty());
        }
    }
    SECTION("a brand or name Klipper would cut short goes out empty") {
        SlotInfo info;
        info.material = "PLA";
        info.brand = "Red #1";
        info.spool_name = "Ocean; Blue";
        info.color_rgb = 0xD74242;
        REQUIRE(backend.push_info(6, info).success());
        REQUIRE(backend.captured.size() == 1);
        CHECK(backend.captured[0].find(" BRAND=\"\" NAME=\"\" ") != std::string::npos);
    }
}

namespace {

/// A Fork frame with four bays on each box address in @p addresses.
json make_fork_box_on(const std::vector<int>& addresses) {
    json box = make_flat_fork_box();
    json slots = json::array();
    for (const int address : addresses) {
        for (int local = 0; local < 4; ++local) {
            slots.push_back({{"index", (address - 1) * 4 + local},
                             {"external", false},
                             {"present", true},
                             {"loaded", false},
                             {"material", "PLA"},
                             {"color", "#111111"}});
        }
    }
    box["slots"] = slots;
    box["loaded_slot"] = -1;
    box["runout"] = nullptr;
    return box;
}

/// A revision 2 Fork frame whose boxes[] lists @p online per address.
json fork_frame_with_links(const std::vector<std::pair<int, bool>>& online) {
    std::vector<int> addresses;
    json boxes = json::array();
    for (const auto& [address, up] : online) {
        addresses.push_back(address);
        boxes.push_back({{"address", address}, {"online", up}, {"temp_c", up ? json(24) : json()}});
    }
    json box = make_fork_box_on(addresses);
    box["api_revision"] = 2;
    box["boxes"] = boxes;
    return box;
}

/// The Communication Test's box query, answered by the test.
const helix::test::FakeMoonrakerClient::RpcCall*
comm_test_query(helix::test::FakeMoonrakerClient& client) {
    const helix::test::FakeMoonrakerClient::RpcCall* found = nullptr;
    for (const auto& call : client.rpc_calls) {
        if (call.method == "printer.objects.query" && call.params.contains("objects") &&
            call.params["objects"].contains("box") && call.params["objects"].size() == 1) {
            found = &call;
        }
    }
    return found;
}

} // namespace

TEST_CASE("CFS comm test verdict reads each box's link", "[ams][cfs][fork][comm_test]") {
    json box = fork_frame_with_links({{1, true}, {2, true}});

    SECTION("every box answering passes") {
        const AmsError v = AmsBackendCfs::comm_test_verdict(box);
        CHECK(v.result == AmsResult::SUCCESS);
        CHECK(v.user_msg == "Communication test passed");
    }
    SECTION("a box not answering fails and is named") {
        box["boxes"][1]["online"] = false;
        const AmsError v = AmsBackendCfs::comm_test_verdict(box);
        CHECK(v.result == AmsResult::NOT_CONNECTED);
        CHECK(v.user_msg == "Communication test failed");
        CHECK(v.suggestion.find("CFS Unit 2") != std::string::npos);
        CHECK(v.suggestion.find("CFS Unit 1") == std::string::npos);
    }
    SECTION("no box found on the bus fails") {
        box["boxes"] = json::array();
        CHECK(AmsBackendCfs::comm_test_verdict(box).result == AmsResult::NOT_CONNECTED);
    }
    SECTION("no status to judge by is not a pass") {
        for (const char* flag : {"data_ready", "driver_ready"}) {
            CAPTURE(flag);
            json unready = box;
            unready[flag] = false;
            CHECK(AmsBackendCfs::comm_test_verdict(unready).result == AmsResult::WRONG_STATE);
        }
        json no_boxes = box;
        no_boxes.erase("boxes");
        CHECK(AmsBackendCfs::comm_test_verdict(no_boxes).result == AmsResult::WRONG_STATE);
    }
}

TEST_CASE("CFS comm test is offered only where the firmware reports each box's link",
          "[ams][cfs][fork][comm_test]") {
    SECTION("Fork with boxes[]") {
        CfsRemapHelper fork;
        CfsTestAccess::handle_status(fork,
                                     make_cfs_notification(fork_frame_with_links({{1, true}})));
        CHECK(find_action(fork, "comm_test").has_value());
    }
    SECTION("Fork before boxes[]") {
        CfsRemapHelper fork;
        CfsTestAccess::handle_status(fork, make_cfs_notification(make_flat_fork_box()));
        CHECK_FALSE(find_action(fork, "comm_test").has_value());
    }
    SECTION("Fork at the revision, with no unit list") {
        CfsRemapHelper fork;
        auto frame = fork_frame_with_links({{1, true}});
        frame.erase("boxes");
        CfsTestAccess::handle_status(fork, make_cfs_notification(frame));
        CHECK_FALSE(find_action(fork, "comm_test").has_value());
    }
    SECTION("stock firmware") {
        CfsRemapHelper stock;
        CHECK(find_action(stock, "refresh_rfid").has_value());
        CHECK_FALSE(find_action(stock, "comm_test").has_value());
    }
}

TEST_CASE("CFS maintenance row promises only what its page offers", "[ams][cfs][fork][comm_test]") {
    const auto maintenance = [](AmsBackendCfs& b) {
        const auto sections = b.get_device_sections();
        REQUIRE_FALSE(sections.empty());
        REQUIRE(sections.front().id == "maintenance");
        return sections.front().description;
    };
    SECTION("stock: Refresh RFID and Clean Nozzle") {
        CfsRemapHelper stock;
        CHECK(maintenance(stock) == "RFID and nozzle care");
    }
    SECTION("Fork with box links: Clean Nozzle and the link test, no RFID") {
        CfsRemapHelper fork;
        CfsTestAccess::handle_status(fork,
                                     make_cfs_notification(fork_frame_with_links({{1, true}})));
        CHECK(maintenance(fork) == "Nozzle and link care");
    }
    SECTION("Fork before box links: Clean Nozzle alone") {
        CfsRemapHelper fork;
        CfsTestAccess::handle_status(fork, make_cfs_notification(make_flat_fork_box()));
        CHECK(maintenance(fork) == "Nozzle care");
    }
}

TEST_CASE("CFS comm test reports the printer's answer", "[ams][cfs][fork][comm_test]") {
    helix::test::FakeMoonrakerClient client;
    UnansweredClientCfs fork(&client);
    fork.mark_running();
    CfsTestAccess::handle_status(
        fork, make_cfs_notification(fork_frame_with_links({{1, true}, {2, true}})));

    std::optional<AmsError> answer;
    REQUIRE(fork.run_device_action("comm_test", {}, [&answer](const AmsError& r) { answer = r; })
                .success());
    const auto* query = comm_test_query(client);
    REQUIRE(query != nullptr);
    // Nothing is reported before the printer answers.
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    REQUIRE_FALSE(answer.has_value());

    SECTION("a fresh reading with a box gone quiet fails, though the last frame said online") {
        json reply = fork_frame_with_links({{1, true}, {2, false}});
        query->success_cb(json{{"result", {{"status", {{"box", reply}}}}}});
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
        REQUIRE(answer.has_value());
        CHECK(answer->result == AmsResult::NOT_CONNECTED);
    }
    SECTION("every box answering passes") {
        json reply = fork_frame_with_links({{1, true}, {2, true}});
        query->success_cb(json{{"result", {{"status", {{"box", reply}}}}}});
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
        REQUIRE(answer.has_value());
        CHECK(answer->result == AmsResult::SUCCESS);
    }
    SECTION("no answer is its own result") {
        MoonrakerError err;
        err.type = MoonrakerErrorType::TIMEOUT;
        err.message = "timed out";
        query->error_cb(err);
        helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
        REQUIRE(answer.has_value());
        CHECK(answer->result == AmsResult::TIMEOUT);
        CHECK(answer->user_msg == "No answer from the CFS");
    }
}

// Firmware with print mapping registers BOX_SELECT_SLOT, which always names a
// slot. T<n> names the file's tool during a mapped print, so a manual load sent
// as T<n> mid-print would feed whatever slot that tool maps to.
TEST_CASE("CFS fork: manual loads select the slot when the firmware has print mapping",
          "[ams][cfs][fork][select_slot]") {
    CfsRemapHelper backend;
    backend.mark_running();
    json box = make_gapped_fork_box();

    SECTION("revision 2") {
        box["api_revision"] = 2;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));

        SECTION("load") {
            REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
            CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=7"});
        }
        SECTION("swap") {
            REQUIRE(backend.change_tool(8).result == AmsResult::SUCCESS);
            CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=8"});
        }
        SECTION("external spool") {
            box["loaded_slot"] = -1;
            box["runout"] = nullptr;
            CfsTestAccess::handle_status(backend, make_cfs_notification(box));
            REQUIRE(backend.enable_bypass().result == AmsResult::SUCCESS);
            CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=12"});
        }
    }

    SECTION("revision 1 with print_mapping_version 1") {
        box["print_mapping_version"] = 1;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=7"});
    }

    SECTION("revision 1 without print mapping keeps T<n>") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"T7"});
    }

    SECTION("revision 1 without print mapping keeps T<external>") {
        box["loaded_slot"] = -1;
        box["runout"] = nullptr;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        REQUIRE(backend.enable_bypass().result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"T12"});
    }

    SECTION("a delta without the version fields keeps the capability") {
        box["api_revision"] = 2;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CfsTestAccess::handle_status(backend, make_cfs_notification(json{{"temp_c", 25}}));
        REQUIRE(backend.load_filament(7).result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"BOX_SELECT_SLOT SLOT=7"});
    }

    SECTION("stock dialect is unchanged") {
        CHECK(AmsBackendCfs::load_gcode(7, CfsMacroVariant::K2).find("BOX_SELECT_SLOT") ==
              std::string::npos);
        CHECK(AmsBackendCfs::swap_gcode(7, CfsMacroVariant::K1).find("BOX_SELECT_SLOT") ==
              std::string::npos);
    }
}

// BOX_PRINT_MAP sets the tool->slot map for the next print only, so the Fork
// remap is a pre-print send. Its MAP= is BOX_PRINT_START's: file tool, then
// global slot, which is our bay index.
TEST_CASE("CFS fork: print mapping goes out as BOX_PRINT_MAP before the print",
          "[ams][cfs][fork][print_map]") {
    CfsRemapHelper backend;
    backend.mark_running();
    json box = make_gapped_fork_box();

    SECTION("revision 4 sends the map") {
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));

        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::PrePrintSend);
        CHECK(backend.requires_preprint_send());
        CHECK(helix::printer::can_remap(backend));
        CHECK_FALSE(helix::printer::remap_is_persistent(backend.get_remap_strategy()));

        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 5}, {1, 6}}) ==
              "BOX_PRINT_MAP MAP=0:5,1:6");

        // The format, apart from which slots this box set can feed.
        CHECK(AmsBackendCfs::print_map_gcode({0, 1}, {{0, 5}, {1, 2}}) ==
              "BOX_PRINT_MAP MAP=0:5,1:2");
        // A used tool the user left alone is still named, at its own slot, so
        // the map says what the whole print means.
        CHECK(AmsBackendCfs::print_map_gcode({0, 1, 2}, {{0, 5}}) ==
              "BOX_PRINT_MAP MAP=0:5,1:1,2:2");
        // Tool order is the file's, not the remap's insertion order.
        CHECK(AmsBackendCfs::print_map_gcode({}, {{3, 9}, {1, 6}}) == "BOX_PRINT_MAP MAP=1:6,3:9");
    }

    SECTION("no remap still sends the identity map for the file's tools") {
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(AmsBackendCfs::print_map_gcode({0, 1}, {}) == "BOX_PRINT_MAP MAP=0:0,1:1");
        CHECK(backend.build_preprint_gcode({0, 1}, {}) == "BOX_PRINT_MAP MAP=0:0,1:1");
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 0}, {1, 1}}) ==
              "BOX_PRINT_MAP MAP=0:0,1:1");
    }

    SECTION("a start with nothing to map clears any pending map") {
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(AmsBackendCfs::print_map_gcode({}, {}).empty());
        CHECK(backend.build_preprint_gcode({}, {}) == "BOX_PRINT_MAP MAP=");
        CHECK(backend.build_preprint_gcode({}, {{2, 2}}) == "BOX_PRINT_MAP MAP=");
    }

    SECTION("the map names only the file's tools") {
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, 2}, {3, 1}}) == "BOX_PRINT_MAP MAP=0:2");
        // A tool the file does not use cannot refuse the print either: slot 1
        // sits in a box this chain does not have.
        CHECK(backend.check_preprint_remap({0}, {{0, 9}, {3, 1}}).success());
        CHECK(backend.build_preprint_gcode({0}, {{0, 9}, {3, 1}}) == "BOX_PRINT_MAP MAP=0:9");
    }

    SECTION("an unremapped start after a remapped one overwrites the pending map") {
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        REQUIRE(backend.build_preprint_gcode({0, 1}, {{0, 9}, {1, 10}}) ==
                "BOX_PRINT_MAP MAP=0:9,1:10");
        CHECK(backend.build_preprint_gcode({0, 1}, {}) == "BOX_PRINT_MAP MAP=0:0,1:1");
    }

    SECTION("a remap to a slot that cannot feed sends only the clear and says why") {
        box["api_revision"] = 4;
        box["boxes"] = json::array(
            {json{{"address", 2}, {"online", false}}, json{{"address", 3}, {"online", true}}});
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));

        // Box 2 (slots 4-7) is not answering.
        auto err = backend.check_preprint_remap({0}, {{0, 5}});
        CHECK(err.result == AmsResult::WRONG_STATE);
        CHECK(err.slot_index == 5);
        CHECK(err.user_msg.find("Disconnected") != std::string::npos);
        CHECK(backend.build_preprint_gcode({0}, {{0, 5}}) == "BOX_PRINT_MAP MAP=");

        // Box 1 (slots 0-3) is not on the bus at all.
        err = backend.check_preprint_remap({0}, {{0, 1}});
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(err.slot_index == 1);
        CHECK(backend.build_preprint_gcode({0}, {{0, 1}}) == "BOX_PRINT_MAP MAP=");

        // One bad target refuses the whole map, not just its own entry.
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 9}, {1, 5}}) == "BOX_PRINT_MAP MAP=");

        // Box 3 answers.
        CHECK(backend.check_preprint_remap({0}, {{0, 9}}).success());
        CHECK(backend.build_preprint_gcode({0}, {{0, 9}}) == "BOX_PRINT_MAP MAP=0:9");
    }

    SECTION("the pre-print send is not a BOX_MODIFY_TN table write") {
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(backend.can_set_tool_mapping(0, 5).result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.set_tool_mapping(0, 5).result == AmsResult::NOT_SUPPORTED);
        CHECK(backend.captured.empty());
    }

    SECTION("revision 3 is not trusted with BOX_PRINT_MAP") {
        box["api_revision"] = 3;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::None);
        CHECK_FALSE(backend.requires_preprint_send());
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 5}, {1, 6}}).empty());
        CHECK(backend.build_preprint_gcode({}, {}).empty());
    }

    SECTION("revision 2 has no BOX_PRINT_MAP: no remap, no pre-print send") {
        box["api_revision"] = 2;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::None);
        CHECK_FALSE(backend.requires_preprint_send());
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 5}, {1, 2}}).empty());
        CHECK(backend.build_preprint_gcode({0, 1}, {}).empty());
        CHECK(backend.build_preprint_gcode({}, {}).empty());
    }

    SECTION("revision 1 has none either") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::None);
        CHECK_FALSE(backend.requires_preprint_send());
    }

    SECTION("a box that turns stock drops it") {
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        REQUIRE(backend.requires_preprint_send());
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_cfs_status_json()["box"]));
        CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
        CHECK_FALSE(backend.requires_preprint_send());
    }
}

TEST_CASE("CFS stock keeps its native remap and no pre-print send", "[ams][cfs][print_map]") {
    CfsRemapHelper backend;
    CHECK(backend.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
    CHECK_FALSE(backend.requires_preprint_send());
    CHECK(backend.build_preprint_gcode({0, 1}, {{0, 5}, {1, 2}}).empty());
    CHECK(backend.build_preprint_gcode({0, 1}, {}).empty());
}

// A bay in a box missing from the chain is refused, not sent: box.py registers
// no T<n> for a slot it has not found.
TEST_CASE("CFS fork: a bay no box reported is refused", "[ams][cfs][fork][1464]") {
    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_gapped_fork_box()));

    SECTION("load") {
        const auto err = backend.load_filament(2);
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(backend.dispatched.empty());
    }

    SECTION("tool change") {
        const auto err = backend.change_tool(1);
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(err.technical_msg == "Slot 1 not known to the box firmware");
        CHECK(backend.dispatched.empty());
    }

    SECTION("slot clear") {
        helix::AmsBackend& base = backend;
        base.clear_slot_override(2);
        CHECK(backend.captured.empty());
    }
}

// box.py registers no BOX_MODIFY_TN, so a remap on Fork would error and move
// nothing. The UI asks can_remap() before offering the pick.
TEST_CASE("CFS fork: tool remapping is not offered", "[ams][cfs][fork][1464]") {
    CfsRemapHelper stock;
    CfsTestAccess::handle_status(stock, make_cfs_notification(make_multi_unit_box(1)));
    CHECK(helix::printer::can_remap(stock));

    CfsRemapHelper fork;
    fork.mark_running();
    CfsTestAccess::handle_status(fork, make_cfs_notification(make_flat_fork_box()));
    CHECK_FALSE(helix::printer::can_remap(fork));
    CHECK(fork.set_tool_mapping(0, 1).result == AmsResult::NOT_SUPPORTED);
    CHECK(fork.captured.empty());
}

namespace {

// A fork box with the given box addresses on the bus. box.py numbers slots
// (address - 1) * 4 + local, so each bay is named by where it physically is;
// every bay gets its own colour, name and Spoolman id so state that lands on
// the wrong bay is visible.
json make_fork_box_with_boxes(const std::vector<int>& addresses, int loaded_slot = -1) {
    json box = make_flat_fork_box();
    json slots = json::array();
    int highest = -1;
    for (int address : addresses) {
        for (int local = 0; local < 4; ++local) {
            const int index = (address - 1) * 4 + local;
            highest = std::max(highest, index);
            slots.push_back({{"index", index},
                             {"external", false},
                             {"present", true},
                             {"loaded", index == loaded_slot},
                             {"material", "PLA"},
                             {"color", fmt::format("#{:06X}", 0x101010 * (index + 1))},
                             {"name", fmt::format("Box {} {}", address, char('A' + local))},
                             {"spoolman_id", 100 + index}});
        }
    }
    slots.push_back({{"index", highest + 1},
                     {"external", true},
                     {"present", false},
                     {"loaded", false},
                     {"material", ""},
                     {"color", ""}});
    box["slots"] = slots;
    box["loaded_slot"] = loaded_slot;
    box["runout"] = nullptr;
    return box;
}

} // namespace

// box.py loads an unmapped T<n> from slot n, so a print reaches the external
// spool only through the map. The firmware numbers that slot past the last bay
// and reports it as the `index` of its `external: true` entry.
TEST_CASE("CFS fork: the print map sends the external spool as the slot the box reports",
          "[ams][cfs][fork][print_map][2295]") {
    constexpr int kExternal = helix::ui::kExternalSpoolSlot;

    SECTION("the format") {
        CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, kExternal}}, 4) == "BOX_PRINT_MAP MAP=0:4");
        CHECK(AmsBackendCfs::print_map_gcode({0, 1}, {{1, kExternal}}, 8) ==
              "BOX_PRINT_MAP MAP=0:0,1:8");
        CHECK(AmsBackendCfs::print_map_gcode({}, {{2, kExternal}}, 4) == "BOX_PRINT_MAP MAP=2:4");
        // No external slot reported: the entry cannot be sent.
        CHECK(AmsBackendCfs::print_map_gcode({0}, {{0, kExternal}}) == "BOX_PRINT_MAP MAP=0:0");
    }

    CfsRemapHelper backend;
    backend.mark_running();

    SECTION("one box: the external spool is slot 4") {
        json box = make_fork_box_with_boxes({1});
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(backend.print_map_reaches_external_spool());
        CHECK(backend.check_preprint_remap({0}, {{0, kExternal}}).success());
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}) == "BOX_PRINT_MAP MAP=0:4");
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, kExternal}, {1, 2}}) ==
              "BOX_PRINT_MAP MAP=0:4,1:2");
    }

    SECTION("two boxes: the external spool is slot 8") {
        json box = make_fork_box_with_boxes({1, 2});
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(backend.print_map_reaches_external_spool());
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}) == "BOX_PRINT_MAP MAP=0:8");
    }

    SECTION("no external entry: the external spool is refused, not sent as a bay") {
        json box = make_flat_fork_box();
        box["api_revision"] = 4;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        REQUIRE(backend.requires_preprint_send());
        CHECK_FALSE(backend.print_map_reaches_external_spool());
        const auto err = backend.check_preprint_remap({0}, {{0, kExternal}});
        CHECK(err.result == AmsResult::INVALID_SLOT);
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}) == "BOX_PRINT_MAP MAP=");
        // Everything else goes out as before.
        CHECK(backend.build_preprint_gcode({0, 1}, {{0, 2}}) == "BOX_PRINT_MAP MAP=0:2,1:1");
    }

    SECTION("revision 3 has no print map to carry it") {
        json box = make_fork_box_with_boxes({1});
        box["api_revision"] = 3;
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK_FALSE(backend.print_map_reaches_external_spool());
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}).empty());
    }

    SECTION("a stock box has none") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_cfs_status_json()["box"]));
        CHECK_FALSE(backend.print_map_reaches_external_spool());
        CHECK(backend.build_preprint_gcode({0}, {{0, kExternal}}).empty());
    }
}

// Per-bay state is keyed by the firmware slot, so a box leaving the chain does
// not hand its bays' state to the box behind it, and a box coming back finds
// its own (#1464).
TEST_CASE("CFS fork: per-bay state stays on its physical slot when a box drops",
          "[ams][cfs][fork][1464]") {
    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::handle_status(backend,
                                 make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));

    SECTION("a Spoolman-linked override survives its box dropping out") {
        helix::ams::FilamentSlotOverride box2a;
        box2a.spool_name = "Box 2 A spool";
        box2a.spoolman_id = 104;
        CfsTestAccess::seed_override(backend, 4, box2a);
        helix::ams::FilamentSlotOverride box3a;
        box3a.spool_name = "Box 3 A spool";
        box3a.spoolman_id = 108;
        CfsTestAccess::seed_override(backend, 8, box3a);

        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_fork_box_with_boxes({1, 3})));
        REQUIRE(CfsTestAccess::get_override(backend, 4).has_value());
        CHECK(CfsTestAccess::get_override(backend, 4)->spool_name == "Box 2 A spool");
        REQUIRE(CfsTestAccess::get_override(backend, 8).has_value());
        CHECK(CfsTestAccess::get_override(backend, 8)->spool_name == "Box 3 A spool");

        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
        REQUIRE(CfsTestAccess::get_override(backend, 4).has_value());
        CHECK(CfsTestAccess::get_override(backend, 4)->spool_name == "Box 2 A spool");
        CHECK(CfsTestAccess::get_override(backend, 8)->spool_name == "Box 3 A spool");
    }

    SECTION("an unlinked override is not read as a spool swap") {
        helix::ams::FilamentSlotOverride box2a;
        box2a.spool_name = "Box 2 A spool";
        CfsTestAccess::seed_override(backend, 4, box2a);

        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_fork_box_with_boxes({1, 3})));
        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
        REQUIRE(CfsTestAccess::get_override(backend, 4).has_value());
        CHECK(CfsTestAccess::get_override(backend, 4)->spool_name == "Box 2 A spool");
    }

    SECTION("bays report the firmware's slot numbers and its tools") {
        CfsTestAccess::handle_status(
            backend, make_cfs_notification(make_fork_box_with_boxes({1, 3}, /*loaded_slot=*/9)));
        const auto info = backend.get_system_info();
        CHECK(info.current_slot == 9);
        CHECK(info.current_tool == 9);
        for (int bay : {0, 3, 8, 11}) {
            INFO("bay " << bay);
            CHECK(backend.get_slot_info(bay).color_rgb == 0x101010u * (bay + 1));
            CHECK(backend.get_slot_info(bay).mapped_tool == bay);
        }
        REQUIRE(info.tool_to_slot_map.size() > 8);
        CHECK(info.tool_to_slot_map[8] == 8);
    }

    SECTION("a bay in the gap is refused, not sent") {
        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_fork_box_with_boxes({1, 3})));
        CHECK(backend.load_filament(5).result == AmsResult::INVALID_SLOT);
        CHECK(backend.dispatched.empty());
        REQUIRE(backend.load_filament(9).result == AmsResult::SUCCESS);
        CHECK(backend.dispatched == std::vector<std::string>{"T9"});
    }
}

// The RFID fingerprint of each bay is read under the firmware's slot number, so
// a box leaving the head of the chain does not hand the next box's tags to its
// bays, where they would read as a spool swap and clear its overrides (#1464).
TEST_CASE("CFS fork: RFID fingerprints stay on their bays when a box drops",
          "[ams][cfs][fork][1464]") {
    auto run = [](const std::vector<int>& full, const std::vector<int>& dropped) {
        CfsRemapHelper backend;
        backend.mark_running();
        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_fork_box_with_boxes(full)));
        for (int bay = 4; bay < 8; ++bay) {
            helix::ams::FilamentSlotOverride kept;
            kept.spool_name = "Box 2 bay " + std::to_string(bay);
            CfsTestAccess::seed_override(backend, bay, kept);
        }
        std::map<int, std::optional<std::string>> baselines;
        for (int bay = 0; bay < 4 * full.back(); ++bay) {
            baselines[bay] = CfsTestAccess::last_rfid_uid(backend, bay);
        }
        REQUIRE(baselines[8].has_value());

        for (const auto& boxes : {dropped, full}) {
            CfsTestAccess::handle_status(backend,
                                         make_cfs_notification(make_fork_box_with_boxes(boxes)));
            for (int bay = 4; bay < 8; ++bay) {
                INFO("bay " << bay);
                REQUIRE(CfsTestAccess::get_override(backend, bay).has_value());
                CHECK(CfsTestAccess::get_override(backend, bay)->spool_name ==
                      "Box 2 bay " + std::to_string(bay));
            }
            for (const auto& [bay, uid] : baselines) {
                INFO("bay " << bay);
                CHECK(CfsTestAccess::last_rfid_uid(backend, bay) == uid);
            }
        }
    };

    SECTION("{1,2,3} -> {2,3} -> {1,2,3}") {
        run({1, 2, 3}, {2, 3});
    }
    SECTION("{1,2,3,4} -> {1,3,4} -> {1,2,3,4}") {
        run({1, 2, 3, 4}, {1, 3, 4});
    }
}

// The lane store is keyed by the same index, so what the box last said about a
// bay stays on that bay's lane while its box is gone, and the shared views
// built from it neither show nor offer the missing box's bays as real ones.
TEST_CASE("CFS fork: lane records stay on their bays when a box drops",
          "[ams][cfs][fork][lane][1464]") {
    helix::test::RegisteredBackend<CfsRemapHelper> backend;
    CfsTestAccess::handle_status(*backend,
                                 make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
    CfsTestAccess::handle_status(*backend, make_cfs_notification(make_fork_box_with_boxes({1, 3})));

    const auto box2a = helix::ams::lane_sources(backend.lane(4));
    REQUIRE(box2a.firmware.has_value());
    CHECK(box2a.firmware->product_name == std::optional<std::string>("Box 2 A"));
    CHECK(box2a.firmware->spoolman_id == std::optional<int>(104));
    const auto box3a = helix::ams::lane_sources(backend.lane(8));
    REQUIRE(box3a.firmware.has_value());
    CHECK(box3a.firmware->product_name == std::optional<std::string>("Box 3 A"));

    SECTION("the missing box's bays are not offered as lanes") {
        const auto slots = helix::AmsState::instance().collect_available_slots();
        CHECK(slots.size() == 8);
        for (const auto& slot : slots) {
            INFO("slot " << slot.slot_index);
            CHECK((slot.slot_index < 4 || slot.slot_index >= 8));
        }
    }

    SECTION("counts shown to the user are the bays that exist") {
        const auto info = backend->get_system_info();
        CHECK(info.total_slots == 12);
        CHECK(info.present_slot_count() == 8);
        CHECK(info.slot_absent(5));
        CHECK_FALSE(info.slot_exists(5));
        CHECK(info.slot_exists(9));
    }
}

// A placeholder's bays belong to a box that is not there: nothing reaches them
// and nothing counts them (#1464).
TEST_CASE("CFS: an absent box's bays refuse every operation", "[ams][cfs][1464]") {
    SECTION("fork {1,3}: load, edit and identity write are refused") {
        CfsRemapHelper backend;
        backend.mark_running();
        CfsTestAccess::handle_status(backend,
                                     make_cfs_notification(make_fork_box_with_boxes({1, 3})));

        CHECK(backend.load_filament(5).result == AmsResult::INVALID_SLOT);
        CHECK(backend.change_tool(5).result == AmsResult::INVALID_SLOT);
        CHECK(backend.dispatched.empty());

        SlotInfo edit;
        edit.material = "PETG";
        edit.color_rgb = 0x0A2989;
        CHECK(helix::test::apply_edit(backend, 5, edit).result == AmsResult::INVALID_SLOT);
        CHECK_FALSE(CfsTestAccess::get_override(backend, 5).has_value());

        backend.push(5, "PETG", "eSUN", "", 0x0A2989);
        CHECK(backend.captured.empty());

        const auto info = backend.get_system_info();
        CHECK(info.present_slot_count() == 8);
        CHECK(backend.get_slot_info(5).status == SlotStatus::EMPTY);
        CHECK(backend.get_slot_info(5).mapped_tool == -1);
    }

    SECTION("stock T1+T3: tool assignment and RFID never touch T2's bays") {
        json box = make_multi_unit_box(3);
        box["T2"] = json{{"state", "None"}};
        CfsRemapHelper backend;
        backend.mark_running();
        helix::ams::FilamentSlotOverride kept;
        kept.spool_name = "T2A spool";
        CfsTestAccess::seed_override(backend, 4, kept);
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));

        CHECK(backend.set_tool_mapping(0, 5).result == AmsResult::INVALID_SLOT);
        CHECK(backend.captured.empty());
        CHECK_FALSE(CfsTestAccess::last_rfid_uid(backend, 5).has_value());
        REQUIRE(CfsTestAccess::get_override(backend, 4).has_value());
        CHECK(CfsTestAccess::get_override(backend, 4)->spool_name == "T2A spool");
    }
}

// A stock box frame is a delta: the units it omits are unchanged, not gone.
// Only a frame reporting a unit disconnected takes it off the bus (#1464).
TEST_CASE("CFS stock: a delta frame naming one unit leaves the others as they were",
          "[ams][cfs][1464]") {
    CfsRemapHelper backend;
    backend.mark_running();
    json full = make_multi_unit_box(3);
    full["T1"]["vender"] = json::array({"Creality", "none", "none", "none"});
    full["T1"]["remain_len"] = json::array({"300", "-1", "-1", "-1"});
    full["T1"]["color_value"] = json::array({"0FF5500", "-1", "-1", "-1"});
    CfsTestAccess::handle_status(backend, make_cfs_notification(full));
    REQUIRE(backend.get_system_info().units.size() == 3);

    json delta = json::object();
    delta["T3"] = full["T3"];
    delta["T3"]["filament"] = "B";
    CfsTestAccess::handle_status(backend, make_cfs_notification(delta));

    const auto info = backend.get_system_info();
    REQUIRE(info.units.size() == 3);
    for (const auto& unit : info.units) {
        INFO("unit " << unit.unit_index);
        CHECK_FALSE(unit.absent);
    }
    CHECK(info.present_slot_count() == 12);
    CHECK(backend.get_slot_info(0).color_rgb == 0xFF5500u);
    CHECK(info.current_slot == 9);

    SECTION("a frame reporting a unit disconnected does take it off") {
        json gone = json::object();
        gone["T2"] = json{{"state", "None"}};
        CfsTestAccess::handle_status(backend, make_cfs_notification(gone));
        CHECK(backend.get_system_info().slot_absent(5));
        CHECK(backend.get_slot_info(0).color_rgb == 0xFF5500u);
    }
}

// The merged stock state is a picture of one session: a restart starts over,
// so a unit its first frame omits does not come back from before (#1464).
TEST_CASE("CFS stock: a restart does not resurrect a unit from the previous session",
          "[ams][cfs][1464]") {
    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_multi_unit_box(3)));
    REQUIRE(backend.get_system_info().units.size() == 3);

    CfsTestAccess::call_on_started(backend);
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_multi_unit_box(1)));
    CHECK(backend.get_system_info().units.size() == 1);
    CHECK(backend.get_system_info().total_slots == 4);
}

// A stock tool whose bay sits in a box off the bus is refused, and so is
// clearing that bay's spool (#1464).
TEST_CASE("CFS stock: tool change and Clear Spool refuse an absent bay", "[ams][cfs][1464]") {
    json box = make_multi_unit_box(3);
    box["T2"] = json{{"state", "None"}};
    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));

    CHECK(backend.change_tool(5).result == AmsResult::INVALID_SLOT);
    CHECK(backend.dispatched.empty());

    helix::ams::FilamentSlotOverride kept;
    kept.spool_name = "T2B spool";
    CfsTestAccess::seed_override(backend, 5, kept);
    helix::AmsBackend& base = backend;
    base.clear_slot_override(5);
    REQUIRE(CfsTestAccess::get_override(backend, 5).has_value());
    CHECK(CfsTestAccess::get_override(backend, 5)->spool_name == "T2B spool");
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
    auto owned = std::make_unique<CfsRemapHelper>();
    CfsRemapHelper* backend = owned.get();
    ams.set_backend(std::move(owned));
    json box = make_multi_unit_box(3);
    box["T2"] = json{{"state", "None"}};
    CfsTestAccess::handle_status(*backend, make_cfs_notification(box));

    lv_obj_t* area = lv_obj_create(test_screen());
    lv_obj_set_size(area, 800, 200);
    AmsDetailWidgets w;
    w.slot_grid = lv_obj_create(area);
    lv_obj_t* slots[16] = {};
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
    CfsTestAccess::handle_status(*backend, make_cfs_notification(back));
    helix::ui::ams_detail_sync_slot_states(slots, result.slot_count);
    check_disabled(false);

    CfsTestAccess::handle_status(*backend, make_cfs_notification(box));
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
    helix::test::RegisteredBackend<CfsRemapHelper> backend;
    json box = make_multi_unit_box(3);
    box["T2"] = json{{"state", "None"}};
    CfsTestAccess::handle_status(*backend, make_cfs_notification(box));

    helix::ui::SlotMenuHost host;
    host.parent_screen = test_screen();
    helix::ui::AmsContextMenu menu;
    helix::ui::open_slot_context_menu(menu, host, 5, test_screen(), {0, 0});
    CHECK_FALSE(menu.is_visible());
    helix::ui::open_slot_context_menu(menu, host, 8, test_screen(), {0, 0});
    CHECK(menu.is_visible());
    menu.hide();
}

// The last box dropping leaves no placeholder: its bays fall outside the span,
// and what was kept for them waits there unchanged until it returns.
TEST_CASE("CFS fork: a trailing box dropping leaves its state untouched",
          "[ams][cfs][fork][lane][1464]") {
    helix::test::RegisteredBackend<CfsRemapHelper> backend;
    backend->mark_running();
    CfsTestAccess::handle_status(*backend,
                                 make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
    helix::ams::FilamentSlotOverride box3a;
    box3a.spool_name = "Box 3 A spool";
    box3a.spoolman_id = 108;
    CfsTestAccess::seed_override(*backend, 8, box3a);
    const auto baseline = CfsTestAccess::last_rfid_uid(*backend, 8);

    CfsTestAccess::handle_status(*backend, make_cfs_notification(make_fork_box_with_boxes({1, 2})));
    CHECK(backend->get_system_info().total_slots == 8);
    CHECK(backend->get_system_info().present_slot_count() == 8);
    CHECK(backend->load_filament(8).result == AmsResult::INVALID_SLOT);
    REQUIRE(CfsTestAccess::get_override(*backend, 8).has_value());
    CHECK(CfsTestAccess::get_override(*backend, 8)->spool_name == "Box 3 A spool");
    CHECK(CfsTestAccess::last_rfid_uid(*backend, 8) == baseline);
    const auto lane = helix::ams::lane_sources(backend.lane(8));
    REQUIRE(lane.firmware.has_value());
    CHECK(lane.firmware->product_name == std::optional<std::string>("Box 3 A"));

    CfsTestAccess::handle_status(*backend,
                                 make_cfs_notification(make_fork_box_with_boxes({1, 2, 3})));
    REQUIRE(CfsTestAccess::get_override(*backend, 8).has_value());
    CHECK(CfsTestAccess::get_override(*backend, 8)->spool_name == "Box 3 A spool");
}

// Stock numbers bays by box address too: with T2 off the bus, T3's bays are
// global 8-11 and must stay reachable (#1464).
TEST_CASE("CFS stock: a unit behind a disconnected one is still addressable", "[ams][cfs][1464]") {
    json box = make_multi_unit_box(3);
    box["T2"] = json{{"state", "None"}};
    box["T3"]["filament"] = "B";

    const auto info = AmsBackendCfs::parse_box_status(box);
    REQUIRE(info.get_slot_global(8) != nullptr);
    CHECK(info.current_slot == 9);
    CHECK(info.total_slots >= 12);

    CfsRemapHelper backend;
    backend.mark_running();
    CfsTestAccess::handle_status(backend, make_cfs_notification(box));
    CHECK(backend.load_filament(5).result == AmsResult::INVALID_SLOT);
    CHECK(backend.dispatched.empty());
    REQUIRE(backend.load_filament(11).result == AmsResult::SUCCESS);
    REQUIRE(backend.dispatched.size() == 1);
    CHECK(backend.dispatched[0].find("TNN=T3D") != std::string::npos);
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

    auto owned = std::make_unique<CfsRemapHelper>();
    CfsRemapHelper* backend = owned.get();
    ams.set_backend(std::move(owned));

    json box = make_multi_unit_box(3);
    box["T2"] = json{{"state", "None"}};
    box["T3"]["vender"] = json::array({"Creality", "Creality", "none", "none"});
    box["T3"]["remain_len"] = json::array({"300", "300", "-1", "-1"});
    box["T3"]["color_value"] = json::array({"0FFFFFF", "0FF5500", "-1", "-1"});
    CfsTestAccess::handle_status(*backend, make_cfs_notification(box));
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

// ============================================================================
// Pre-dispatch failure does not fire the envelope unwind
// ============================================================================

namespace {

using helix::test::GcodeRecordingApi;

/// CFS backend that reports the toolhead unhomed so ensure_homed_then() sends
/// its G28, and that skips the confirmation prompt the UI would normally raise.
class UnhomedCfsBackend : public AmsBackendCfs {
  public:
    UnhomedCfsBackend(IMoonrakerAPI* api, helix::IMoonrakerClient* client)
        : AmsBackendCfs(api, client) {}

    bool toolhead_homed() const override {
        return false;
    }
};

} // namespace

TEST_CASE("CFS: a failed pre-op G28 does not send the envelope unwind", "[ams][cfs][homing]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::CREALITY_K1};
    helix::PrinterState state;
    GcodeRecordingApi api{client, state};
    api.fail = {"G28"}; // Klipper's homing failure

    UnhomedCfsBackend backend{&api, &client};

    CfsTestAccess::dispatch_action_script(backend, "CR_BOX_LOAD TNN=0");
    // token.defer() can queue from inside a drain, so drain until quiet or the
    // callback is left behind and the isolation-leak gate names this test.
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());

    // The G28 went out and failed, so the payload never shipped.
    REQUIRE(api.contains("G28"));
    REQUIRE_FALSE(api.contains("CR_BOX_LOAD"));

    // Nothing was saved, so nothing may be restored. Sending the restore anyway
    // draws a Klipper rejection that surfaces as a second error toast beside the
    // homing failure the user actually needs to read.
    CHECK_FALSE(api.contains("RESTORE_GCODE_STATE"));
    CHECK_FALSE(api.contains("BOX_RESTORE_FAN"));
}

TEST_CASE("CFS: a script outlasting its answer holds the operation until it ends",
          "[ams][cfs][homing]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::CREALITY_K1};
    helix::PrinterState state;
    GcodeRecordingApi api{client, state};
    api.time_out = {"CR_BOX_LOAD TNN=0"};
    api.hold_acks = true;

    UnhomedCfsBackend backend{&api, &client};
    CfsTestAccess::force_phase_intent(backend, AmsAction::LOADING);
    CfsTestAccess::dispatch_action_script(backend, "CR_BOX_LOAD TNN=0");
    api.ack_held(); // G28
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());

    // Klipper may still be feeding: nothing is over and nothing is restored.
    REQUIRE(api.sent.back() == "M400");
    CHECK(backend.get_current_action() == AmsAction::LOADING);
    CHECK_FALSE(api.contains("RESTORE_GCODE_STATE"));

    api.ack_held(); // the M400 behind the script
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK(backend.get_current_action() == AmsAction::IDLE);
    CHECK(api.contains("BOX_RESTORE_FAN"));
    CHECK(api.contains("RESTORE_GCODE_STATE"));
}

TEST_CASE("CFS: a failed payload still sends the envelope unwind", "[ams][cfs][homing]") {
    MoonrakerClientMock client{MoonrakerClientMock::PrinterType::CREALITY_K1};
    helix::PrinterState state;
    GcodeRecordingApi api{client, state};
    // G28 succeeds; the body is what fails

    UnhomedCfsBackend backend{&api, &client};

    // The mock acks the payload, so drive the failure through the same callback
    // Klipper's rejection would reach.
    CfsTestAccess::dispatch_action_script(backend, "CR_BOX_LOAD TNN=0");
    // token.defer() can queue from inside a drain, so drain until quiet or the
    // callback is left behind and the isolation-leak gate names this test.
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());

    REQUIRE(api.contains("G28"));
    REQUIRE(api.contains("CR_BOX_LOAD"));
}

// ============================================================================
// Own-write echo suppression (prestonbrown/helixscreen#1633) and the insert
// rule (prestonbrown/helixscreen#1710)
// ============================================================================

TEST_CASE("CFS untagged insert offers Clear (#1710)", "[ams][cfs][1710]") {
    // A stock bay whose tag was read keeps the arrays latched to that spool,
    // so an insert's first frame restates the PULLED spool and says nothing
    // about the new one. The edge opens a wait for the RFID probe's answer;
    // three frames of silence are No evidence under the slot spec's insert
    // rule: keep everything and ask the user whether it is the same spool.
    CfsTmpCacheDir tmp("cfs_insert_notice");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
    auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
    CfsTestAccess::inject_override_store(backend, std::move(store));

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::reset_insert_offers_for_test();
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });

    // Boot with a tagged PETG spool seated: the first occupancy observation is
    // the session's baseline, never an insert edge.
    CfsTestAccess::handle_status(
        backend, make_cfs_notification(make_single_unit_box({"100003", "-1", "-1", "-1"},
                                                            {"0FF5500", "-1", "-1", "-1"})));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.empty());

    // The lane carries a user assignment for the spool; that is what the
    // notice asks about. Made through the edit path so it declares its colour,
    // which is what lets it survive the bay reading EMPTY below.
    SlotInfo edit = backend.get_slot_info(0);
    edit.color_rgb = 0x7EC8E3;
    helix::test::edit_slot_as_user(backend, 0, edit);

    // Pulling the spool is not an insert. The tag's material and colour stay
    // latched in the arrays; only the occupancy fields drop.
    json pulled = make_single_unit_box({"100003", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"});
    pulled["T1"]["vender"][0] = "none";
    pulled["T1"]["remain_len"][0] = "-1";
    CfsTestAccess::handle_status(backend, make_cfs_notification(pulled));
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.empty());

    // A spool goes in that the reader cannot name: the frame restates the
    // latched material and colour and reports the bay occupied again. The box
    // is idle so the probe runs and genuinely says nothing.
    json inserted =
        make_single_unit_box({"100003", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"});
    inserted["filament_useup"] = 0;

    SECTION("the edge frame is never judged, silence then asks") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());

        // Two more frames still restating the latched spool stay quiet...
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());

        // ...the third is the probe's wait spent: the reader never said
        // anything about the inserted spool.
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(toasts.size() == 1);
        CHECK(toasts[0].first == ToastSeverity::INFO);

        // The wait is spent; restating occupancy is not a new edge.
        toasts.clear();
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());
    }

    SECTION("the probe's answer decides") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(CfsTestAccess::get_override(backend, 0).has_value());
        CHECK(toasts.empty());

        // The probe reads a tag: a different spool's PLA and white. The frame
        // states something other than the latched spool, so it is judged.
        json answer =
            make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"});
        CfsTestAccess::handle_status(backend, make_cfs_notification(answer));
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(CfsTestAccess::get_override(backend, 0).has_value());
        CHECK(toasts.empty());
    }

    SECTION("the bay emptying ends the wait silently") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());

        json gone = json(inserted);
        gone["T1"]["vender"][0] = "none";
        gone["T1"]["remain_len"][0] = "-1";
        CfsTestAccess::handle_status(backend, make_cfs_notification(gone));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());

        // A re-insert opens a fresh wait rather than resuming a spent one.
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());
    }

    helix::ui::set_test_toast_hook(nullptr);
}

namespace {

// Shared rig for the stock-schema insert-rule cases: a registered backend
// with an override store, one tagged PETG spool seated and given a user
// assignment, then pulled, so each case drives its own re-insert.
struct CfsInsertRuleRig {
    CfsInsertRuleRig() : client(MoonrakerClientMock::PrinterType::VORON_24), api(client, state) {
        state.init_subjects(false);

        auto store = std::make_unique<helix::ams::FilamentSlotOverrideStore>(&api, "cfs");
        CfsTestAccess::inject_override_store(backend, std::move(store));

        helix::ui::reset_insert_offers_for_test();
        helix::ui::set_test_toast_hook([this](ToastSeverity severity, const std::string& msg,
                                              uint32_t) { toasts.emplace_back(severity, msg); });

        // Boot with a tagged PETG spool seated and the box idle: the first
        // occupancy observation is the session's baseline, never an edge.
        json seated =
            make_single_unit_box({"100003", "-1", "-1", "-1"}, {"0FF5500", "-1", "-1", "-1"});
        seated["filament_useup"] = 0;
        CfsTestAccess::handle_status(backend, make_cfs_notification(seated));
        drain();
        REQUIRE(toasts.empty());

        // The lane carries a user assignment for the spool; that is what the
        // notice asks about.
        SlotInfo edit = backend.get_slot_info(0);
        edit.color_rgb = 0x7EC8E3;
        helix::test::edit_slot_as_user(backend, 0, edit);

        // Pulling the spool is not an insert: the tag's material and colour
        // stay latched, only the occupancy fields drop.
        json pulled = json(seated);
        pulled["T1"]["vender"][0] = "none";
        pulled["T1"]["remain_len"][0] = "-1";
        CfsTestAccess::handle_status(backend, make_cfs_notification(pulled));
        drain();
        REQUIRE(toasts.empty());

        // The frames every insert scenario starts from: the latched PETG
        // reading, an idle box, and the bay reporting occupied again.
        reinserted = json(seated);
        reinserted["filament_useup"] = 0;
    }

    ~CfsInsertRuleRig() {
        helix::ui::set_test_toast_hook(nullptr);
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    CfsTmpCacheDir tmp{"cfs_insert_rule"};
    MoonrakerClientMock client;
    helix::PrinterState state;
    MoonrakerAPIMock api;
    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg{&api, nullptr};
    AmsBackendCfs& backend = *backend_reg;
    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    json reinserted;
};

} // namespace

TEST_CASE("CFS a re-read identical tag stays silent (#1710)", "[ams][cfs][1710]") {
    // The stock arrays latch the pulled spool's colour and material, and a
    // re-inserted tagged spool re-reads IDENTICAL values, so the probe's
    // answer never states anything different from the latch. What separates
    // a completed read from the latch is `vender`: "unknown" while the seated
    // tag is unread, a real vendor name once the probe has read it. A
    // completed read restating the before-insert evidence is the same spool:
    // keep everything and say nothing.
    CfsInsertRuleRig rig;
    auto& backend = rig.backend;

    // The same spool goes back in: the edge frame restates the latched values
    // with the tag still unread.
    CfsTestAccess::handle_status(backend, make_cfs_notification(rig.reinserted));
    rig.drain();
    CHECK(rig.toasts.empty());

    // The probe completes on later frames: vender resolves to the tag's
    // vendor while material and colour repeat the latched pair exactly.
    json reread = json(rig.reinserted);
    reread["T1"]["vender"][0] = "Creality";
    for (int i = 0; i < 4; ++i) {
        CfsTestAccess::handle_status(backend, make_cfs_notification(reread));
        rig.drain();
        CHECK(rig.toasts.empty());
    }
    CHECK(CfsTestAccess::get_override(backend, 0).has_value());
}

TEST_CASE("CFS a deferred probe holds the insert verdict until it runs (#1710)",
          "[ams][cfs][1710]") {
    // Mid-operation the box answers an RFID refresh with busy, so the insert
    // probe parks in deferred_probes_ until an idle poll. The pending
    // insert's quiet countdown must not expire while the probe still owes
    // its answer: the verdict waits, and the released probe's answer decides.
    CfsInsertRuleRig rig;
    auto& backend = rig.backend;

    // The insert lands while the box reports its runout latch: the probe is
    // deferred on the very frame that opens the pending insert.
    json busy = json(rig.reinserted);
    busy["filament_useup"] = 1;
    CfsTestAccess::handle_status(backend, make_cfs_notification(busy));
    rig.drain();
    CHECK(rig.toasts.empty());

    // Busy frame after busy frame restates the latched spool. The countdown
    // holds rather than expiring into a notice the probe has not weighed in
    // on yet.
    for (int i = 0; i < 6; ++i) {
        CfsTestAccess::handle_status(backend, make_cfs_notification(busy));
        rig.drain();
        CHECK(rig.toasts.empty());
    }
    REQUIRE(CfsTestAccess::get_override(backend, 0).has_value());

    // The box goes idle: the deferred probe dispatches on this poll.
    json idle = json(busy);
    idle["filament_useup"] = 0;
    CfsTestAccess::handle_status(backend, make_cfs_notification(idle));
    rig.drain();
    CHECK(rig.toasts.empty());

    // The probe's answer lands on a later frame: a different spool's PLA and
    // white, so the held verdict clears what described the pulled one.
    json answer = make_single_unit_box({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"});
    answer["filament_useup"] = 0;
    CfsTestAccess::handle_status(backend, make_cfs_notification(answer));
    rig.drain();
    CHECK_FALSE(CfsTestAccess::get_override(backend, 0).has_value());
    CHECK(rig.toasts.empty());
}

TEST_CASE("CFS flat insert edge verdicts (#1710)", "[ams][cfs][1710]") {
    // The fork reports each seated spool's identity fresh in every frame, so
    // the edge itself is the reading, minus the fields that restate our own
    // pushed label. Registered, not bare: lane_id() names a position only once
    // AmsState has stamped the backend index, and an unregistered backend's
    // edit files its declaration on no lane at all.
    helix::test::RegisteredBackend<CfsRemapHelper> backend_reg;
    CfsRemapHelper& backend = *backend_reg;

    std::vector<std::pair<ToastSeverity, std::string>> toasts;
    helix::ui::reset_insert_offers_for_test();
    helix::ui::set_test_toast_hook([&](ToastSeverity severity, const std::string& msg, uint32_t) {
        toasts.emplace_back(severity, msg);
    });

    CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));

    // A user assignment for the seated spool, made the way the application
    // makes one: a colour the frame did not report, declared through the edit
    // path so it survives the bay reading EMPTY below.
    SlotInfo edit = backend.get_slot_info(0);
    edit.color_rgb = 0x7EC8E3;
    helix::test::edit_slot_as_user(backend, 0, edit);

    json pulled = make_flat_fork_box();
    pulled["slots"][0]["present"] = false;
    pulled["slots"][0]["loaded"] = false;
    pulled["slots"][0]["material"] = "None";
    pulled["slots"][0]["brand"] = "None";
    pulled["slots"][0]["name"] = "None";
    pulled["slots"][0]["color"] = "None";
    pulled["loaded_slot"] = -1;
    pulled["loaded_mask"] = 0;
    pulled["runout"] = nullptr;
    CfsTestAccess::handle_status(backend, make_cfs_notification(pulled));
    // A deliberate user assignment survives an empty bay, so the assignment
    // the verdicts below act on is still standing at the edge.
    REQUIRE(CfsTestAccess::get_override(backend, 0).has_value());
    helix::ui::UpdateQueue::instance().drain();
    CHECK(toasts.empty());

    SECTION("a different spool drops what described the old one") {
        json inserted = make_flat_fork_box();
        inserted["slots"][0]["material"] = "PETG";
        inserted["slots"][0]["color"] = "#0A2989";
        inserted["slots"][0]["brand"] = "Jayo";
        inserted["slots"][0]["name"] = "Blue PETG";
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        CHECK_FALSE(CfsTestAccess::get_override(backend, 0).has_value());
        // The changed fingerprint clears through the hardware-event path as
        // well; the assertion pins the end state the spec names.
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());
    }

    SECTION("a colour-only swap still drops the assignment") {
        // Same material, different colour: the least swap there is. The edit
        // declared only its colour, so the label discounts nothing the frame
        // states here and the colour difference alone is a different spool.
        // The changed fingerprint clears through the hardware-event path as
        // well; the assertions pin the end state, silently, the spec names.
        json inserted = make_flat_fork_box();
        inserted["slots"][0]["color"] = "#0A2989";
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        CHECK_FALSE(CfsTestAccess::get_override(backend, 0).has_value());
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());
    }

    SECTION("the same spool keeps everything silently") {
        // Slot 2 carries no user label, so its re-inserted identity is read
        // whole: both fields read and equal is the same spool, which drops
        // nothing and asks nothing. Slot 0 stays out throughout so its own
        // pending label cannot add a second verdict here.
        json pulled2 = json(pulled);
        pulled2["slots"][2]["present"] = false;
        pulled2["slots"][2]["material"] = "None";
        pulled2["slots"][2]["brand"] = "None";
        pulled2["slots"][2]["name"] = "None";
        pulled2["slots"][2]["color"] = "None";
        CfsTestAccess::handle_status(backend, make_cfs_notification(pulled2));
        REQUIRE(backend.get_slot_info(2).material.empty());

        // The same spool goes back in: the fork states its identity fresh.
        CfsTestAccess::handle_status(backend, make_cfs_notification(pulled));
        REQUIRE(backend.get_slot_info(2).material == "PETG");
        CHECK(backend.get_slot_info(2).color_rgb == 0x0A2989u);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(toasts.empty());
    }

    SECTION("no evidence asks instead of clearing") {
        json inserted = make_flat_fork_box();
        inserted["slots"][0]["material"] = "None";
        inserted["slots"][0]["brand"] = "None";
        inserted["slots"][0]["name"] = "None";
        inserted["slots"][0]["color"] = "None";
        CfsTestAccess::handle_status(backend, make_cfs_notification(inserted));
        CHECK(CfsTestAccess::get_override(backend, 0).has_value());
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(toasts.size() == 1);
        CHECK(toasts[0].first == ToastSeverity::INFO);
    }

    helix::ui::set_test_toast_hook(nullptr);
}

TEST_CASE("CFS flat fingerprint upgrade folds stored composites (#1710)", "[ams][cfs][1710]") {
    // The fold itself: only the legacy four-field shape moves, and anything
    // else - the current shape, the stock composite, a value no build of ours
    // wrote - passes through untouched.
    CHECK(AmsBackendCfs::normalize_legacy_flat_fingerprint("PLA|eSUN|Black PLA|111111") ==
          "PLA|111111");
    CHECK(AmsBackendCfs::normalize_legacy_flat_fingerprint("PLA|") == "PLA|");
    CHECK(AmsBackendCfs::normalize_legacy_flat_fingerprint("PLA|111111") == "PLA|111111");
    CHECK(AmsBackendCfs::normalize_legacy_flat_fingerprint("101001|0FF5500") == "101001|0FF5500");
    CHECK(AmsBackendCfs::normalize_legacy_flat_fingerprint("").empty());
    CHECK(AmsBackendCfs::normalize_legacy_flat_fingerprint("a|b|c|d|e") == "a|b|c|d|e");

    // The upgrade itself: a fork override persisted by a build whose
    // fingerprint counted brand and the product line, with the box reporting
    // the same spool under a different brand and product line, must not read
    // as a swap at the first poll.
    MockPrinter mock_printer;
    auto& api = mock_printer.api;
    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;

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
    CfsTestAccess::handle_status(backend, make_cfs_notification(same_spool));
    // The write it made re-reads the records through the update queue.
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK(CfsTestAccess::get_override(backend, 0).has_value());

    // A colour change is a different spool under the two-field composite.
    json swapped = json(same_spool);
    swapped["slots"][0]["color"] = "#0A2989";
    CfsTestAccess::handle_status(backend, make_cfs_notification(swapped));
    // The write it made re-reads the records through the update queue.
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
    CHECK_FALSE(CfsTestAccess::get_override(backend, 0).has_value());
    // The last session's poll reads (records and the bypass key) answer
    // through the queue after its backend is gone; settle them here.
    helix::ui::UpdateQueueTestAccess::drain_all(helix::ui::UpdateQueue::instance());
}

TEST_CASE("CFS clear_slot_override writes nothing to the box", "[ams][cfs][fork]") {
    // The lane half of Clear Spool: the box's own clear goes out with the
    // cleared edit before it ("Clear Spool writes the box's clear once").
    CfsRemapHelper backend;
    CfsTestAccess::handle_status(backend, make_cfs_notification(make_single_unit_box(
                                              {"101001", "101001", "101001", "101001"},
                                              {"0FF5500", "0FFFFFF", "00A2989", "0C12E1F"})));
    helix::AmsBackend& base = backend;
    base.clear_slot_override(2);
    CHECK(backend.captured.empty());

    CfsTestAccess::handle_status(backend, make_cfs_notification(make_flat_fork_box()));
    base.clear_slot_override(2);
    CHECK(backend.captured.empty());
}

TEST_CASE("CFS tool-table remap is the routing an unremapped print runs with",
          "[ams][cfs][remap][routing]") {
    // The box routes T1B to bay T1D (and T1D to T1B). A print using tool 1 must
    // seed bay 3, so print start sends no BOX_MODIFY_TN undoing it.
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& helper = *reg;
    auto status = make_cfs_status_json();
    status["box"]["map"] = {{"T1A", "T1A"}, {"T1B", "T1D"}, {"T1C", "T1C"}, {"T1D", "T1B"}};
    json notification = {{"method", "notify_status_update"}, {"params", json::array({status, 0})}};
    CfsTestAccess::handle_status(helper, notification);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(helper.get_remap_strategy() == AmsBackend::RemapStrategy::Native);
    const auto live = helper.get_tool_mapping();
    REQUIRE(live.size() == 4);
    REQUIRE(live[1] == 3);
    CHECK(helper.firmware_default_routing().head(1) == 3);
    CHECK(helper.firmware_default_routing().head(3) == 1);

    GcodeToolInfo t1{};
    t1.tool_index = 1;
    t1.color_rgb = 0x808080;
    t1.color_known = false;
    auto& ams = AmsState::instance();
    const auto seed = ams.seed_tool_mappings({t1}, ams.collect_available_slots(), false);
    REQUIRE(seed.size() == 1);
    CHECK(seed[0].mapped_slot == live[1]);
}

TEST_CASE("CFS routing ignores our own unconfirmed tool-table write",
          "[ams][cfs][remap][routing]") {
    // BOX_MODIFY_TN updates the local table the moment it is sent. Until a box
    // frame carries a map, that table is our intent, not what the printer routes
    // by, so an unremapped print must not be seeded from it.
    CfsRemapHelper helper;
    auto status = make_cfs_status_json();
    status["box"].erase("map");
    json notification = {{"method", "notify_status_update"}, {"params", json::array({status, 0})}};
    CfsTestAccess::handle_status(helper, notification);
    REQUIRE(helper.firmware_tool_mapping_generation() == 0);

    REQUIRE(helper.set_tool_mapping(1, 3).result == AmsResult::SUCCESS);
    REQUIRE(helper.get_tool_mapping().size() > 1);
    REQUIRE(helper.get_tool_mapping()[1] == 3);

    CHECK(helper.firmware_default_routing().head(1) == 1);

    SECTION("a box frame that reports the map makes it the routing") {
        status["box"]["map"] = {{"T1A", "T1A"}, {"T1B", "T1D"}, {"T1C", "T1C"}, {"T1D", "T1B"}};
        json frame = {{"method", "notify_status_update"}, {"params", json::array({status, 0})}};
        CfsTestAccess::handle_status(helper, frame);
        REQUIRE(helper.firmware_tool_mapping_generation() > 0);
        CHECK(helper.firmware_default_routing().head(1) == 3);
    }
}

TEST_CASE("the K1-family CFS upgrade costs 5 mm of printable Y", "[ams][cfs]") {
    CHECK(cfs_k1_upgrade_y_shrink_mm(true) == 5.0);
    CHECK(cfs_k1_upgrade_y_shrink_mm(false) == 0.0);
}

TEST_CASE("CFS backend reports the K1-family upgrade's printable-Y shrink (#968)", "[ams][cfs]") {
    auto* config = Config::get_instance();
    const std::string type_path = config->df() + "type";
    const std::string saved = config->get<std::string>(type_path, "");

    SECTION("K1C printer type -> 5 mm") {
        config->set<std::string>(type_path, "Creality K1C");
        AmsBackendCfs backend(nullptr, nullptr);
        CHECK(backend.printable_y_shrink_mm() == 5.0);
    }

    SECTION("K1 Max printer type -> 5 mm") {
        config->set<std::string>(type_path, "Creality K1 Max");
        AmsBackendCfs backend(nullptr, nullptr);
        CHECK(backend.printable_y_shrink_mm() == 5.0);
    }

    SECTION("K2 Plus printer type -> none") {
        config->set<std::string>(type_path, "Creality K2 Plus");
        AmsBackendCfs backend(nullptr, nullptr);
        CHECK(backend.printable_y_shrink_mm() == 0.0);
    }

    config->set<std::string>(type_path, saved);
}

TEST_CASE("CFS RFID fingerprint change clears override (hardware swap detected)",
          "[ams][cfs][filament_slot_override]") {
    CfsTmpCacheDir tmp("task14_uid_swap_clears");
    MockPrinter mock_printer;
    auto& api = mock_printer.api;

    helix::test::RegisteredBackend<AmsBackendCfs> backend_reg(&api, nullptr);
    AmsBackendCfs& backend = *backend_reg;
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
    CfsTestAccess::handle_status(backend, make_cfs_notification(box1));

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
    CfsTestAccess::handle_status(backend, make_cfs_notification(box2));

    CHECK(CfsTestAccess::last_rfid_uid(backend, 0) == "102001|000FF00");

    // The swap parse leaves nothing behind: override erased, record deleted.
    CHECK_FALSE(CfsTestAccess::get_override(backend, 0).has_value());
    CHECK(mock_printer.client.mock_db_get("lane_data", "lane1").is_null());

    // Next parse (same new spool, unchanged fingerprint) republishes firmware
    // truth for the NEW spool.
    CfsTestAccess::handle_status(backend, make_cfs_notification(box2));

    // Override now holds the auto-mirrored firmware values (no user metadata):
    // new color, no spool_name / spoolman_id / brand from the wiped override.
    auto post_swap = CfsTestAccess::get_override(backend, 0);
    REQUIRE(post_swap.has_value());
    CHECK(post_swap->color_rgb == 0x00FF00u);
    CHECK(post_swap->spool_name.empty());
    CHECK(post_swap->spoolman_id == 0);
    CHECK(post_swap->brand.empty());
    // Auto-mirror writes must NOT claim to be user edits.

    // Orca sees the new spool's color, not stale user data.
    auto stored = mock_printer.client.mock_db_get("lane_data", "lane1");
    REQUIRE(!stored.is_null());
    CHECK(stored["color"] == "#00FF00");
    CHECK_FALSE(stored.contains("spool_name"));
    CHECK(stored["spool_id"].is_null());
    CHECK(stored["vendor_name"].is_null());

    // Override-exclusive fields reset on the live slot. Firmware-populated
    // fields (brand from material DB, color_rgb) stay — CFS firmware owns
    // those and they should reflect the new spool.
    auto info = backend.get_slot_info(0);
    CHECK(info.spool_name.empty());
    CHECK(info.spoolman_id == 0);
    CHECK(info.remaining_weight_g == -1.0f);
    // color_rgb was re-parsed from firmware this pass — should reflect new
    // spool's color (0x00FF00), not the old override (0xFF5500).
    CHECK(info.color_rgb == 0x00FF00u);
}

TEST_CASE("CFS runout invalidates the exhausted lane's remembered Spoolman link",
          "[ams][cfs][filament_slot_override][1390]") {
    CfsOverrideRig rig("cfs_runout_strips_link");

    // Lane 4 feeding on a healthy spool: the latch is observed CLEAR (0).
    rig.poll(make_runout_seated_box(/*useup=*/0, /*active=*/"D"));

    link_lane_four_to_spool_137(*rig.backend);
    REQUIRE(rig.client.mock_db_get("lane_data", "lane4").value("spool_id", 0) == 137);

    // The spool runs out mid-print: latch rises 0 -> 1 while bay D is still
    // the seated, active lane. This edge is what captures the lane.
    rig.poll(make_runout_seated_box(/*useup=*/1, /*active=*/"D"));

    // The user pulls the exhausted spool. Bay D reads EMPTY.
    rig.poll(make_runout_removed_box(/*useup=*/1, /*active=*/"None"));

    auto ovr = CfsTestAccess::get_override(*rig.backend, 3);
    REQUIRE(ovr.has_value());
    SECTION("the Spoolman handle is dropped from the override") {
        CHECK(ovr->spoolman_id == 0);
        CHECK(ovr->spoolman_filament_id == 0);
        CHECK(ovr->spoolman_vendor_id == 0);
    }
    SECTION("identity survives: only the handle is gone") {
        CHECK(ovr->material == "ASA-CF");
        CHECK(ovr->brand == "Elegoo");
        CHECK(ovr->spool_name == "Black ASA");
        // Remembered, not claimed. Linking a spool carries the server's colour
        // and material in without a person choosing either, so the record keeps
        // them without outranking a machine that later states its own.
    }
    SECTION("the live slot shows the drop immediately") {
        auto info = rig.backend->get_slot_info(3);
        CHECK(info.spoolman_id == 0);
        CHECK(info.spoolman_filament_id == 0);
        CHECK(info.spoolman_vendor_id == 0);
        CHECK(info.material == "ASA-CF");
        CHECK(info.status == SlotStatus::EMPTY);
    }
    SECTION("the persisted lane_data record keeps identity, loses the id") {
        auto stored = rig.client.mock_db_get("lane_data", "lane4");
        REQUIRE(!stored.is_null());
        CHECK(stored["spool_id"].is_null());
        CHECK(stored.value("helix_spoolman_filament_id", 0) == 0);
        CHECK(stored.value("spoolman_vendor_id", 0) == 0);
        CHECK(stored["vendor_name"] == "Elegoo");
        CHECK(stored["filament_type"] == "ASA-CF");
        CHECK(stored["name"] == "Black ASA");
    }
}

TEST_CASE("CFS: a weights-only edit is cleared when its bay reads EMPTY",
          "[ams][cfs][filament_slot_override]") {
    CfsOverrideRig rig("cfs_weights_only_empty_bay");
    rig.poll(make_unbranded_bay_box("46"));
    REQUIRE(rig.backend->get_slot_info(0).status == SlotStatus::AVAILABLE);

    SlotInfo edit = rig.backend->get_slot_info(0);
    edit.remaining_weight_g = kEditedRemainingG;
    helix::test::edit_slot_as_user(*rig.backend, 0, edit);

    // The edit stored a record that declares the weight and nothing else, so
    // neither lock nor any identity field can speak for it.
    const auto staged = CfsTestAccess::get_override(*rig.backend, 0);
    REQUIRE(staged.has_value());
    REQUIRE(staged->remaining_weight_g == kEditedRemainingG);
    REQUIRE(staged->material.empty());
    REQUIRE(staged->brand.empty());
    REQUIRE(staged->spool_name.empty());
    REQUIRE(staged->spoolman_id == 0);
    REQUIRE(staged->spoolman_vendor_id == 0);
    REQUIRE(staged->catalog_id.empty());
    REQUIRE(staged->product_name.empty());

    const helix::ams::LaneSources before = helix::ams::lane_sources(rig.registration->lane(0));
    REQUIRE(before.pending.has_value());
    REQUIRE(before.pending->remaining_weight_g == kEditedRemainingG);
    REQUIRE_FALSE(before.pending->color_rgb.has_value());
    REQUIRE_FALSE(before.pending->material.has_value());
    REQUIRE_FALSE(before.pending->brand.has_value());

    rig.poll(make_unbranded_bay_box("-1"));
    REQUIRE(rig.backend->get_slot_info(0).status == SlotStatus::EMPTY);

    CHECK_FALSE(CfsTestAccess::get_override(*rig.backend, 0).has_value());
    const helix::ams::LaneSources after = helix::ams::lane_sources(rig.registration->lane(0));
    CHECK_FALSE(after.pending.has_value());
}

TEST_CASE("CFS runout backup: another loaded spool of the same group, or none",
          "[ams][cfs][endless_spool][lane_runout]") {
    CfsRemapHelper backend;
    SECTION("stock: the group's other loaded spool") {
        json box = make_runout_box(0);
        box["same_material"] =
            json::array({json::array({"101001", "01A1A1A", json::array({"T1B", "T1C"}), "PLA"}),
                         json::array({"101001", "0FFFFFF", json::array({"T1A"}), "PLA"})});
        CfsTestAccess::handle_status(backend, make_cfs_notification(box));
        CHECK(backend.runout_backup_for(1) == std::optional<int>(2));
        CHECK(backend.runout_backup_for(2) == std::optional<int>(1));
        // A singleton group, and an ungrouped slot: nothing to refill from.
        CHECK(backend.runout_backup_for(0) == std::optional<int>(-1));
        CHECK(backend.runout_backup_for(3) == std::optional<int>(-1));
    }
    SECTION("no grouping data: the box cannot say in advance") {
        CfsTestAccess::handle_status(backend, make_cfs_notification(make_runout_box(0)));
        CHECK_FALSE(backend.runout_backup_for(1).has_value());
    }
}

TEST_CASE("CFS echo lines parse by scanf's rules, all or nothing (#2165)", "[ams][cfs][calib]") {
    double x = -1.0, y = -2.0;
    SECTION("negative values, loose spacing, trailing text") {
        REQUIRE(
            AmsBackendCfs::parse_chute_save_line("cmd_save_extrude_pos x=-1.5   y= 2e1 ok", x, y));
        CHECK(x == Catch::Approx(-1.5));
        CHECK(y == Catch::Approx(20.0));
    }
    SECTION("the SAVE_BOX_CFG spelling yields both coordinates") {
        REQUIRE(AmsBackendCfs::parse_chute_save_line(
            "SAVE_BOX_CFG ok: extrude_pos_x=184.5,extrude_pos_y=-304.0", x, y));
        CHECK(x == Catch::Approx(184.5));
        CHECK(y == Catch::Approx(-304.0));
    }
    SECTION("a line missing y leaves both outputs alone") {
        CHECK_FALSE(AmsBackendCfs::parse_chute_save_line("cmd_save_extrude_pos x=184.5 y=", x, y));
        CHECK_FALSE(AmsBackendCfs::parse_chute_save_line("cmd_save_extrude_pos x=184.5", x, y));
        CHECK_FALSE(AmsBackendCfs::parse_chute_save_line(
            "SAVE_BOX_CFG ok: extrude_pos_x=184.5;extrude_pos_y=3", x, y));
        CHECK_FALSE(AmsBackendCfs::parse_chute_save_line("cmd_save_extrude_pos x=abc y=1", x, y));
        CHECK(x == -1.0);
        CHECK(y == -2.0);
    }
    SECTION("the cut line takes any single character as the axis") {
        char axis = '\0';
        double v = 0.0;
        REQUIRE(AmsBackendCfs::parse_cut_found_line("Found cut position   x:-12.5", axis, v));
        CHECK(axis == 'x');
        CHECK(v == Catch::Approx(-12.5));
        axis = '\0';
        v = 7.0;
        CHECK_FALSE(AmsBackendCfs::parse_cut_found_line("Found cut position y 304.0", axis, v));
        CHECK_FALSE(AmsBackendCfs::parse_cut_found_line("Found cut position y: ", axis, v));
        CHECK_FALSE(AmsBackendCfs::parse_cut_found_line("Found cut position ", axis, v));
        CHECK(axis == '\0');
        CHECK(v == 7.0);
    }
}

TEST_CASE("CFS a recycled grade the box has no code for goes out as its polymer's code",
          "[ams][cfs][firmware_writeback][endless_spool]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    CfsTestAccess::handle_status(b, make_cfs_notification(make_single_unit_box(
                                        {"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"})));

    // PETG's generic code: what the box's refill matching pairs on.
    const char* spellings[] = {"RePETG", "repetg", "Recycled PETG"};
    for (int slot = 0; slot < 3; ++slot) {
        INFO(spellings[slot]);
        b.captured.clear();
        SlotInfo edit = b.get_slot_info(slot);
        edit.material = spellings[slot];
        edit.brand = "Filament PM";
        edit.color_rgb = 0x333536;
        REQUIRE(b.commit_user_edit(slot, b.get_slot_info(slot), edit).success());
        REQUIRE_FALSE(b.captured.empty());
        CHECK(b.captured[0].find("PART=material_type DATA=000003") != std::string::npos);
    }
}

TEST_CASE("CFS a grade the box has no code for is never written as its base polymer",
          "[ams][cfs][firmware_writeback][endless_spool]") {
    // The box pairs spools for a runout swap by code: a silk, filled or
    // harder grade written as plain PLA or PETG would swap in for plain stock.
    struct Case {
        const char* material;
        const char* base_code;
    };
    const Case cases[] = {{"Silk PLA", "000001"},          {"PLA+", "000001"},
                          {"PLA Copper", "000001"},        {"PETG-CF15", "000003"},
                          {"PETG Carbon Fiber", "000003"}, {"RePETG-CF", "000003"}};
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    CfsTestAccess::handle_status(b, make_cfs_notification(make_single_unit_box(
                                        {"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"})));

    for (const auto& c : cases) {
        INFO(c.material);
        b.captured.clear();
        SlotInfo edit = b.get_slot_info(0);
        edit.material = c.material;
        edit.brand = "ACME";
        edit.color_rgb = 0x333536;
        REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
        REQUIRE_FALSE(b.captured.empty());
        for (const auto& gcode : b.captured) {
            CHECK(gcode.find(std::string("PART=material_type DATA=") + c.base_code) ==
                  std::string::npos);
        }
    }
}

TEST_CASE("CFS a recycled grade's lane shows its own material over the polymer code",
          "[ams][cfs][firmware_writeback][endless_spool]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    CfsTestAccess::handle_status(b, make_cfs_notification(make_single_unit_box(
                                        {"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"})));

    SlotInfo edit = b.get_slot_info(0);
    edit.material = "RePETG";
    edit.brand = "Filament PM";
    edit.color_rgb = 0x333536;
    REQUIRE(b.commit_user_edit(0, b.get_slot_info(0), edit).success());
    const auto record = CfsTestAccess::get_override(b, 0);
    REQUIRE(record.has_value());
    helix::test::file_override_as_lane_records(b, 0, *record);
    // The box restates PETG's code, which names its own product.
    CfsTestAccess::handle_status(
        b, make_cfs_notification(
               make_single_unit_box({"000003", "-1", "-1", "-1"}, {"0333536", "-1", "-1", "-1"})));
    CHECK(b.get_slot_info(0).material == "RePETG");
    CHECK(b.get_slot_info(0).brand == "Filament PM");
}

TEST_CASE("CFS says when the box holds no material for a lane that names one",
          "[ams][cfs][firmware_writeback][endless_spool]") {
    helix::test::RegisteredBackend<CfsRemapHelper> reg;
    CfsRemapHelper& b = *reg;
    const json unlabeled =
        make_single_unit_box({"-1", "-1", "-1", "-1"}, {"0333536", "0333536", "-1", "-1"});
    CfsTestAccess::handle_status(b, make_cfs_notification(unlabeled));

    auto label = [&](int slot, const char* material) {
        SlotInfo edit = b.get_slot_info(slot);
        edit.material = material;
        edit.brand = "ACME";
        edit.color_rgb = 0x333536;
        REQUIRE(b.commit_user_edit(slot, b.get_slot_info(slot), edit).success());
        const auto record = CfsTestAccess::get_override(b, slot);
        REQUIRE(record.has_value());
        helix::test::file_override_as_lane_records(b, slot, *record);
    };
    label(0, "Unobtanium");
    label(1, "RePETG");
    // The box restates only the colours: no code went out for Unobtanium, and
    // this frame has not yet caught up with RePETG's.
    CfsTestAccess::handle_status(b, make_cfs_notification(unlabeled));
    CHECK(b.firmware_lacks_slot_material(0));
    // A lane whose material has a code is not one the box lacks for good.
    CHECK_FALSE(b.firmware_lacks_slot_material(1));
    // A lane naming nothing lacks nothing.
    CHECK_FALSE(b.firmware_lacks_slot_material(2));

    // The printer's own screen labels the bay.
    CfsTestAccess::handle_status(
        b, make_cfs_notification(make_single_unit_box({"000003", "-1", "-1", "-1"},
                                                      {"0333536", "0333536", "-1", "-1"})));
    CHECK_FALSE(b.firmware_lacks_slot_material(0));
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CFS assigning a Spoolman spool after Clear Lane settles with the spool's brand "
                 "before the next box poll",
                 "[ams][cfs][firmware_writeback][brand_after_clear]") {
    CfsOverrideRig rig("cfs_brand_after_clear");
    CfsTestAccess::mark_running(*rig.backend);

    // Post-Clear-Lane state on a seated untagged/unknown-vender bay: material_type
    // and color_value are "-1" while vender reads "unknown". The parse falls back
    // to "Creality" as the firmware brand until a user record states one.
    const json cleared_box =
        make_unit_box_explicit({"-1", "-1", "-1", "-1"}, {"-1", "-1", "-1", "-1"},
                               {"unknown", "unknown", "none", "none"}, {"100", "100", "-1", "-1"});
    rig.poll(cleared_box);
    rig.backend->refresh_lane_records();
    helix::ui::UpdateQueue::instance().drain();

    // Precondition: both cleared bays hold the firmware's "Creality" fallback.
    REQUIRE(rig.backend->get_slot_info(0).brand == "Creality");
    REQUIRE(rig.backend->get_slot_info(1).brand == "Creality");

    // Assign a Spoolman spool with an uncoded/recycled material (RePETG) to slot 0
    // and a coded material (PLA) to slot 1. Once lane_data echoes (refresh_lane_records),
    // the settled SlotInfo must carry the spool's brand immediately — before any
    // subsequent box status poll arrives — because the assignment toast reads it then.
    SlotInfo spool9 = rig.backend->get_slot_info(0);
    spool9.spoolman_id = 9;
    spool9.brand = "Filament PM";
    spool9.material = "RePETG";
    spool9.spool_name = "Proof (Recycled)";
    spool9.color_rgb = 0x333536;
    REQUIRE(rig.backend->commit_user_edit(0, rig.backend->get_slot_info(0), spool9).success());

    SlotInfo spool10 = rig.backend->get_slot_info(1);
    spool10.spoolman_id = 10;
    spool10.brand = "Polymaker";
    spool10.material = "PLA";
    spool10.spool_name = "Jet Black";
    spool10.color_rgb = 0x1A1A2E;
    REQUIRE(rig.backend->commit_user_edit(1, rig.backend->get_slot_info(1), spool10).success());

    rig.backend->refresh_lane_records();
    helix::ui::UpdateQueue::instance().drain();

    const SlotInfo settled0 = rig.backend->get_slot_info(0);
    CHECK(settled0.brand == "Filament PM");
    CHECK(settled0.material == "RePETG");
    CHECK(settled0.spool_name == "Proof (Recycled)");

    const SlotInfo settled1 = rig.backend->get_slot_info(1);
    CHECK(settled1.brand == "Polymaker");
    CHECK(settled1.material == "PLA");
    CHECK(settled1.spool_name == "Jet Black");

    // A subsequent box poll (file_box_readings) agrees with reconcile_firmware_for_record.
    rig.poll(cleared_box);
    CHECK(rig.backend->get_slot_info(0).brand == "Filament PM");
    CHECK(rig.backend->get_slot_info(0).material == "RePETG");
    CHECK(rig.backend->get_slot_info(1).brand == "Polymaker");
    CHECK(rig.backend->get_slot_info(1).material == "PLA");
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "CFS relabeling a Creality-coded bay with another brand settles with the new "
                 "brand before the next box poll",
                 "[ams][cfs][firmware_writeback][brand_after_clear]") {
    CfsOverrideRig rig("cfs_brand_over_coded_bay");
    CfsTestAccess::mark_running(*rig.backend);

    // Both bays hold Creality Hyper PLA (101001).
    const json coded_box =
        make_unit_box_explicit({"101001", "101001", "-1", "-1"}, {"0FFFFFF", "0FFFFFF", "-1", "-1"},
                               {"unknown", "unknown", "none", "none"}, {"100", "100", "-1", "-1"});
    rig.poll(coded_box);
    rig.backend->refresh_lane_records();
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(rig.backend->get_slot_info(0).brand == "Creality");
    REQUIRE(rig.backend->get_slot_info(1).brand == "Creality");

    // Slot 0: record-only / recycled material (ExactOnly empty -> record stands).
    SlotInfo edit0 = rig.backend->get_slot_info(0);
    edit0.spoolman_id = 9;
    edit0.brand = "Filament PM";
    edit0.material = "RePETG";
    edit0.spool_name = "Proof (Recycled)";
    edit0.color_rgb = 0x333536;
    REQUIRE(rig.backend->commit_user_edit(0, rig.backend->get_slot_info(0), edit0).success());

    // Slot 1: generic-coded material (000001 Generic PLA).
    SlotInfo edit1 = rig.backend->get_slot_info(1);
    edit1.spoolman_id = 10;
    edit1.brand = "Polymaker";
    edit1.material = "PLA";
    edit1.spool_name = "Jet Black";
    edit1.color_rgb = 0x1A1A2E;
    REQUIRE(rig.backend->commit_user_edit(1, rig.backend->get_slot_info(1), edit1).success());

    rig.backend->refresh_lane_records();
    helix::ui::UpdateQueue::instance().drain();

    CHECK(rig.backend->get_slot_info(0).brand == "Filament PM");
    CHECK(rig.backend->get_slot_info(0).material == "RePETG");
    CHECK(rig.backend->get_slot_info(1).brand == "Polymaker");
    CHECK(rig.backend->get_slot_info(1).material == "PLA");

    // Feeding the follow-up box frame (file_box_readings path) must agree with
    // the reconcile verdict above: both callers share one yield decision.
    const json echoed_box =
        make_unit_box_explicit({"000003", "000001", "-1", "-1"}, {"0333536", "01A1A2E", "-1", "-1"},
                               {"unknown", "unknown", "none", "none"}, {"100", "100", "-1", "-1"});
    rig.poll(echoed_box);
    CHECK(rig.backend->get_slot_info(0).brand == "Filament PM");
    CHECK(rig.backend->get_slot_info(0).material == "RePETG");
    CHECK(rig.backend->get_slot_info(1).brand == "Polymaker");
    CHECK(rig.backend->get_slot_info(1).material == "PLA");
}

// ============================================================================
// #2250 — a job that ends after a box fault clears the latched box error
// ============================================================================

namespace {

json useup_frame(int useup) {
    json box =
        make_unit_box_explicit({"101001", "-1", "-1", "-1"}, {"0FFFFFF", "-1", "-1", "-1"},
                               {"unknown", "none", "none", "none"}, {"100", "-1", "-1", "-1"});
    box["filament_useup"] = useup;
    return make_cfs_notification(box);
}

long box_clears(const CfsLifecycleHelper& b) {
    return std::count(b.captured.begin(), b.captured.end(), std::string("BOX_ERROR_CLEAR"));
}

void drive_job(CfsLifecycleHelper& b, PrintJobState s) {
    helix::test::set_wire_state(b.state, s);
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE("CFS job end: only a job that ended after a box fault clears it", "[ams][cfs][2250]") {
    using B = AmsBackendCfs;
    CHECK(B::job_end_clears_box_error(PrintState::Printing, PrintState::Cancelled, true));
    CHECK(B::job_end_clears_box_error(PrintState::Paused, PrintState::Cancelled, true));
    CHECK(B::job_end_clears_box_error(PrintState::Printing, PrintState::Complete, true));
    CHECK(B::job_end_clears_box_error(PrintState::Printing, PrintState::Error, true));
    // A cancel macro that resets print_stats straight to standby still ends the job.
    CHECK(B::job_end_clears_box_error(PrintState::Paused, PrintState::Idle, true));

    CHECK_FALSE(B::job_end_clears_box_error(PrintState::Printing, PrintState::Cancelled, false));
    CHECK_FALSE(B::job_end_clears_box_error(PrintState::Printing, PrintState::Paused, true));
    CHECK_FALSE(B::job_end_clears_box_error(PrintState::Idle, PrintState::Cancelled, true));
    CHECK_FALSE(B::job_end_clears_box_error(PrintState::Complete, PrintState::Idle, true));
}

TEST_CASE("CFS job end: a key8xx `!!` line is a box fault", "[ams][cfs][2250]") {
    CHECK(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key840","msg":"box state error"})"));
    CHECK(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key899","values":[1,"B"]})"));
    // A Klipper-layer code from the same table is not the box's.
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line(R"(!! {"code":"key111","msg":"preheat"})"));
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line(R"(// {"code":"key840","msg":"echo"})"));
    CHECK_FALSE(AmsBackendCfs::is_box_fault_line("!! Move out of range: 0.000 0.000 -5.000"));
}

TEST_CASE("CFS job end: a runout during a cancelled job clears the box error once",
          "[ams][cfs][2250]") {
    HelixTestFixture fixture;
    CfsLifecycleHelper backend;
    CfsTestAccess::start_load(backend);
    drive_job(backend, PrintJobState::PRINTING);
    CfsTestAccess::handle_status(backend, useup_frame(0));
    CfsTestAccess::handle_status(backend, useup_frame(1));
    REQUIRE(box_clears(backend) == 0);

    drive_job(backend, PrintJobState::CANCELLED);
    CHECK(box_clears(backend) == 1);

    // The next job saw no fault, so its end sends nothing.
    drive_job(backend, PrintJobState::PRINTING);
    drive_job(backend, PrintJobState::COMPLETE);
    CHECK(box_clears(backend) == 1);
}

TEST_CASE("CFS job end: a job with no box fault sends no clear", "[ams][cfs][2250]") {
    HelixTestFixture fixture;
    CfsLifecycleHelper backend;
    CfsTestAccess::start_load(backend);
    drive_job(backend, PrintJobState::PRINTING);
    CfsTestAccess::handle_status(backend, useup_frame(0));
    drive_job(backend, PrintJobState::CANCELLED);
    CHECK(box_clears(backend) == 0);
}

TEST_CASE("CFS job end: a box fault code mid-print clears at completion", "[ams][cfs][2250]") {
    HelixTestFixture fixture;
    CfsLifecycleHelper backend;
    CfsTestAccess::start_load(backend);
    drive_job(backend, PrintJobState::PRINTING);
    helix::ClassifyContext ctx;
    ctx.is_printing = true;
    (void)backend.classify_error(R"(!! {"code":"key840","msg":"box state error"})", ctx);
    drive_job(backend, PrintJobState::COMPLETE);
    CHECK(box_clears(backend) == 1);
}

TEST_CASE("CFS job end: the Fork dialect has no clear to send", "[ams][cfs][2250]") {
    HelixTestFixture fixture;
    CfsLifecycleHelper backend;
    CfsTestAccess::start_load(backend);
    CfsTestAccess::set_macro_variant_fork(backend);
    drive_job(backend, PrintJobState::PRINTING);
    CfsTestAccess::handle_status(backend, useup_frame(0));
    CfsTestAccess::handle_status(backend, useup_frame(1));
    drive_job(backend, PrintJobState::CANCELLED);
    CHECK(box_clears(backend) == 0);
}
