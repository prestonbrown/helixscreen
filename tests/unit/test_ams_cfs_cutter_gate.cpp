// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The community box.py module skips the cut on an unload or a swap while its
// `[box] cut_pos_x` is unset (box_change.py _cutter_ready), and the unload then
// pulls on filament still held at the nozzle. CALIBRATE_CUT_POS refuses while
// filament is loaded, so in that state the filament comes out by hand.

#include "../test_fixtures.h"
#include "ams_backend_cfs.h"
#include "ams_state.h"
#include "calibration_history_store.h"
#include "core/update_queue.h"
#include "test_helpers/backend_harness.h"
#include "test_helpers/cfs_test_access.h"
#include "translation_loader.h"

#include <algorithm>
#include <fstream>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using json = nlohmann::json;
using namespace helix;
using namespace helix::printer;
using helix::calibration::CalibrationHistory;

namespace {

json load_fixture(const char* name) {
    const std::string src = __FILE__;
    const std::string path = src.substr(0, src.rfind("tests/unit/")) + "tests/fixtures/" + name;
    std::ifstream f(path);
    INFO("fixture missing: " << path);
    REQUIRE(f.is_open());
    json j;
    f >> j;
    return j;
}

class ScriptCfs : public AmsBackendCfs {
  public:
    using AmsBackendCfs::AmsBackendCfs;
    AmsError execute_gcode(const std::string& /*gcode*/) override {
        return AmsErrorHelper::success();
    }
    AmsError dispatch_action_script(std::string gcode) override {
        scripts.push_back(std::move(gcode));
        return AmsErrorHelper::success();
    }
    std::vector<std::string> scripts;
};

struct CutterGateFixture : public XMLTestFixture {
    CutterGateFixture() : box_settings(load_fixture("cfs_k2plus_configfile_box.json")) {
        CalibrationHistory::instance().clear();
        AmsState::instance().init_subjects(true);
        feed(json{{"box", load_fixture("cfs_fork_four_box_L8MMBCCK.json")}});
    }

    ~CutterGateFixture() override {
        CalibrationHistory::instance().clear();
        helix::ui::UpdateQueue::instance().drain();
    }

    void feed(const json& params) {
        json notification;
        notification["params"] = json::array({params, 0.0});
        backend->fire_status(notification);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Filament in slot 1 and at the toolhead sensor.
    void filament_at_toolhead(bool detected) {
        feed(json{{"box", {{"loaded_slot", detected ? 1 : -1}, {"filament_detected", detected}}},
                  {"filament_switch_sensor filament_sensor", {{"filament_detected", detected}}}});
    }

    /// The configfile query's answer, as configfile.settings.
    void answer_configfile(const json& settings) {
        auto& calls = backend->wire().fake_client().rpc_calls;
        const auto it = std::find_if(calls.rbegin(), calls.rend(), [](const auto& c) {
            return c.params.contains("objects") && c.params["objects"].contains("configfile");
        });
        REQUIRE(it != calls.rend());
        auto cb = it->success_cb;
        cb(json{{"result", {{"status", {{"configfile", {{"settings", settings}}}}}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    [[nodiscard]] json calibrated_settings() const {
        json s = box_settings;
        s["box"]["cut_pos_x"] = -7.4;
        return s;
    }

    [[nodiscard]] HeadFilamentOps ops() const {
        return backend->head_filament_ops(0);
    }

    json box_settings;
    helix::test::RegisteredWired<ScriptCfs> backend;
};

} // namespace

TEST_CASE_METHOD(CutterGateFixture,
                 "An uncalibrated cutter blocks the unload and swap that would skip the cut",
                 "[ams][cfs][cutter_gate]") {
    answer_configfile(box_settings);
    filament_at_toolhead(true);

    const HeadFilamentOps head = ops();
    CHECK(head.unload == FilamentOpSupport::Unavailable);
    CHECK(head.load == FilamentOpSupport::Unavailable);
    CHECK_FALSE(head.unload_reason.empty());
    CHECK(head.load_reason == head.unload_reason);

    const AmsError unload = backend->unload_filament(1);
    CHECK(unload.result == AmsResult::WRONG_STATE);
    CHECK(unload.user_msg == head.unload_reason);
    const AmsError swap = backend->load_filament(2);
    CHECK(swap.result == AmsResult::WRONG_STATE);
    CHECK(backend->scripts.empty());
}

TEST_CASE_METHOD(CutterGateFixture, "The cutter reason reads as one passage in a CJK locale",
                 "[ams][cfs][cutter_gate][i18n]") {
    struct RestoreLanguage {
        ~RestoreLanguage() {
            lv_translation_set_language(helix::ui::kIdentityLocale);
        }
    } restore;
    helix::ui::ensure_translation_loaded("ja");
    lv_translation_set_language("ja");
    answer_configfile(box_settings);
    filament_at_toolhead(true);

    const std::string reason = ops().unload_reason;
    INFO(reason);
    REQUIRE_FALSE(reason.empty());
    // Japanese runs its sentences together: no space after the full stop.
    CHECK(reason.find("\xe3\x80\x82 ") == std::string::npos); // 。 then a space
    CHECK(reason.find("Klipper") != std::string::npos);
}

TEST_CASE_METHOD(CutterGateFixture, "An uncalibrated cutter blocks a swap sent as a tool change",
                 "[ams][cfs][cutter_gate]") {
    SECTION("filament seated, no cut position: refused, nothing sent") {
        answer_configfile(box_settings);
        filament_at_toolhead(true);
        CHECK(backend->change_tool(2).result == AmsResult::WRONG_STATE);
        CHECK(backend->scripts.empty());
    }
    SECTION("calibrated: the swap runs") {
        answer_configfile(calibrated_settings());
        filament_at_toolhead(true);
        CHECK(backend->change_tool(2).success());
        CHECK(backend->scripts.size() == 1);
    }
    SECTION("empty head: a plain load, no cut") {
        answer_configfile(box_settings);
        filament_at_toolhead(false);
        CHECK(backend->change_tool(2).success());
        CHECK(backend->scripts.size() == 1);
    }
}

TEST_CASE_METHOD(CutterGateFixture, "An uncalibrated cutter blocks disengaging the external spool",
                 "[ams][cfs][cutter_gate][bypass]") {
    // box.py's BOX_UNLOAD frees external filament through _free_filament,
    // which skips the cut the same way.
    const json external_at_head{
        {"box", {{"loaded_slot", 16}, {"filament_detected", true}}},
        {"filament_switch_sensor filament_sensor", {{"filament_detected", true}}}};
    SECTION("no cut position: refused, nothing sent") {
        answer_configfile(box_settings);
        feed(external_at_head);
        REQUIRE(backend->is_bypass_active());
        CHECK(backend->disable_bypass().result == AmsResult::WRONG_STATE);
        CHECK(backend->scripts.empty());
    }
    SECTION("calibrated: the unload runs") {
        answer_configfile(calibrated_settings());
        feed(external_at_head);
        REQUIRE(backend->is_bypass_active());
        CHECK(backend->disable_bypass().success());
        CHECK(backend->scripts.size() == 1);
    }
}

TEST_CASE_METHOD(CutterGateFixture, "A cutter position in box.cfg lets the unload run",
                 "[ams][cfs][cutter_gate]") {
    answer_configfile(calibrated_settings());
    filament_at_toolhead(true);

    CHECK(ops().unload == FilamentOpSupport::Automatic);
    CHECK(ops().load == FilamentOpSupport::Automatic);
    CHECK(backend->unload_filament(1).success());
    CHECK(backend->scripts.size() == 1);
}

TEST_CASE_METHOD(CutterGateFixture, "A cutter calibrated this session lets the unload run",
                 "[ams][cfs][cutter_gate]") {
    answer_configfile(box_settings);
    filament_at_toolhead(true);
    REQUIRE(ops().unload == FilamentOpSupport::Unavailable);

    // configfile keeps the old answer until Klipper restarts.
    CalibrationHistory::instance().record(*backend->wire().api(), "cutter", "", json::object());
    CHECK(ops().unload == FilamentOpSupport::Automatic);
    CHECK(backend->unload_filament(1).success());

    SECTION("the record of another printer does not carry over") {
        CalibrationHistory::instance().clear();
        CHECK(ops().unload == FilamentOpSupport::Unavailable);
    }
}

TEST_CASE_METHOD(CutterGateFixture, "A cut position saved from the console lets the unload run",
                 "[ams][cfs][cutter_gate]") {
    answer_configfile(box_settings);
    filament_at_toolhead(true);
    REQUIRE(ops().unload == FilamentOpSupport::Unavailable);

    // CALIBRATE_CUT_POS run from Fluidd: configfile keeps the old answer.
    (void)backend->classify_error("// Config update without restart successful",
                                  helix::ClassifyContext{});
    CHECK(ops().unload == FilamentOpSupport::Unavailable);
    (void)backend->classify_error("// Cut calibration saved cut_pos_x=-8.7000",
                                  helix::ClassifyContext{});
    CHECK(ops().unload == FilamentOpSupport::Automatic);
}

TEST_CASE_METHOD(CutterGateFixture, "An empty toolhead loads without a cut",
                 "[ams][cfs][cutter_gate]") {
    answer_configfile(box_settings);
    filament_at_toolhead(false);

    CHECK(ops().load == FilamentOpSupport::Automatic);
    CHECK(backend->load_filament(2).success());
}

TEST_CASE_METHOD(CutterGateFixture, "No configfile answer yet blocks nothing",
                 "[ams][cfs][cutter_gate]") {
    filament_at_toolhead(true);
    CHECK(ops().unload == FilamentOpSupport::Automatic);

    // An answer with no [box] section says nothing about the cutter either.
    answer_configfile(json{{"printer", {{"kinematics", "corexy"}}}});
    CHECK(ops().unload == FilamentOpSupport::Automatic);
}
