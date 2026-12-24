// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/ui/print/ui_plr_prompt.h"
#include "../fake_moonraker_client.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "file_analysis.h"
#include "moonraker_api.h"
#include "plr_backend.h"
#include "plr_offer_controller.h"
#include "plr_plugin_rpc.h"
#include "printer_print_state.h"
#include "printer_state.h"

#include <spdlog/spdlog.h>

#include <lvgl.h>
#include <memory>
#include <optional>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::ui::plr_prompt_body;
using helix::ui::UpdateQueue;

using json = nlohmann::json;

namespace {

class PlrStateTestFixture : public LVGLTestFixture {
  public:
    PlrStateTestFixture() {
        PrinterStateTestAccess::reset(state_);
        state_.init_subjects(false);
    }

    ~PlrStateTestFixture() {
        PrinterStateTestAccess::reset(state_);
    }

  protected:
    PrinterState& state() {
        return state_;
    }

    bool pl_env_valid() {
        return state_.print_state().is_plr_snapshot_valid();
    }

    const std::string& pl_recovery_file() {
        return state_.print_state().pl_recovery_file();
    }

  private:
    PrinterState state_;
};

} // namespace

TEST_CASE_METHOD(PlrStateTestFixture, "PLR state: pl_env_valid=true + file_path parses",
                 "[plr][state]") {
    json status = {{"virtual_sdcard",
                    {{"progress", 0.0},
                     {"layer", nullptr},
                     {"layer_count", nullptr},
                     {"is_active", false},
                     {"pl_env_valid", true},
                     {"file_path", "benchy.gcode"}}}};
    state().update_from_status(status);
    REQUIRE(pl_env_valid() == true);
    REQUIRE(pl_recovery_file() == "benchy.gcode");
}

TEST_CASE_METHOD(PlrStateTestFixture,
                 "PLR state: a stated false clears, a delta without the key does not",
                 "[plr][state]") {
    // Moonraker sends deltas, so a frame that omits a key says nothing about it. power_loss is
    // Creality's capability marker: its presence counts, whatever the number.
    struct Row {
        const char* name;
        const char* first;
        const char* second;
        bool (PrinterPrintState::*read)() const;
        bool after;
    };
    const auto snapshot = &PrinterPrintState::is_plr_snapshot_valid;
    const auto capable = &PrinterPrintState::is_plr_power_loss_signal;
    const auto interrupted = &PrinterPrintState::is_plr_interrupted_flag;
    const char* qidi = R"({"save_variables":{"variables":{"was_interrupted":true}}})";
    const char* other = R"({"print_stats":{"print_duration":12.0}})";
    const Row rows[] = {
        {"snapshot consumed", R"({"virtual_sdcard":{"pl_env_valid":true}})",
         R"({"virtual_sdcard":{"pl_env_valid":false}})", snapshot, false},
        {"capability latches", R"({"print_stats":{"power_loss":0}})", other, capable, true},
        {"recovery discarded", qidi,
         R"({"save_variables":{"variables":{"was_interrupted":false}}})", interrupted, false},
        {"no save_variables", qidi, other, interrupted, true},
        {"another variable saved", qidi, R"({"save_variables":{"variables":{"bed_temp":60}}})",
         interrupted, true},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PrinterStateTestAccess::reset(state());
        state().init_subjects(false);
        state().update_from_status(json::parse(row.first));
        REQUIRE((state().print_state().*row.read)());
        state().update_from_status(json::parse(row.second));
        CHECK((state().print_state().*row.read)() == row.after);
    }
}

// PlrOfferController's PrinterState-subject observers must carry
//        PrinterState's SubjectLifetime, or their guards dereference observer
//        nodes that PrinterState::deinit_subjects() freed.
//
// PrinterState::deinit_subjects() runs lv_subject_deinit() on every subject it
// reaches (its own and every per-domain component's, print_domain_ included),
// which frees each observer node. It does not bump the ObserverGuard
// invalidation epoch (only StaticSubjectRegistry::deinit_all() is paired with
// that), so the epoch defence never trips for it. The only protection for an
// outside observer is the death token handed out by
// PrinterState::get_subjects_lifetime(). An observer created without it calls
// lv_observer_delete() on a freed node when the controller is destroyed, a
// double free of that node.

namespace {

class PlrOfferLifetimeFixture : public LVGLUITestFixture {
  public:
    PlrOfferLifetimeFixture() {
        // Publish the print-domain subject names first: the controller reads
        // pl_env_valid and printer_connection_state through PrinterState's
        // accessors, which need initialized subjects. init_subjects() is
        // idempotent on re-entry.
        auto& ps = get_printer_state();
        ps.init_subjects();

        subject_ = ps.print_state().get_plr_snapshot_valid_subject();
        REQUIRE(subject_ != nullptr);
        baseline_observers_ = lv_ll_get_len(&subject_->subs_ll);

        controller_ = std::make_unique<helix::ui::PlrOfferController>();
        // observe<int> defers its registration fire through UpdateQueue;
        // drain so the queued handler runs inside the test, not after it.
        UpdateQueue::instance().drain();
    }

    ~PlrOfferLifetimeFixture() override {
        UpdateQueue::instance().drain();
        controller_.reset();
        UpdateQueue::instance().drain();
        // deinit_subjects() in a test body withdraws the XML names and frees
        // the observers of everything watching PrinterState's subjects;
        // re-initialize so the next test sees a live PrinterState.
        get_printer_state().init_subjects();
    }

    /// Destroy the controller the way SubjectInitializer teardown does.
    void controller_release() {
        UpdateQueue::instance().drain();
        controller_.reset();
    }

  protected:
    lv_subject_t* subject_ = nullptr;
    size_t baseline_observers_ = 0;

  private:
    std::unique_ptr<helix::ui::PlrOfferController> controller_;
};

} // namespace

TEST_CASE_METHOD(
    PlrOfferLifetimeFixture,
    "PlrOfferController observers survive PrinterState deinit without touching freed nodes",
    "[observer][raii][crash_hardening][plr]") {
    // The controller must have actually attached an observer to the subject
    // this test is about to deinit, or the rest passes vacuously.
    REQUIRE(lv_ll_get_len(&subject_->subs_ll) > baseline_observers_);

    // The death signal observers rely on: flipped by deinit_subjects() while
    // every shared_ptr copy is still held.
    auto lifetime = get_printer_state().get_subjects_lifetime();
    REQUIRE(lifetime != nullptr);
    REQUIRE(*lifetime);

    // The teardown path under test: frees every observer node on
    // PrinterState's subjects WITHOUT bumping the ObserverGuard epoch.
    get_printer_state().deinit_subjects();
    CHECK_FALSE(*lifetime);
    CHECK(lv_ll_get_len(&subject_->subs_ll) == 0);

    // Destroying the controller resets its guards. With the death token the
    // reset skips lv_observer_delete(); without it this is a double free of a
    // node lv_subject_deinit() already freed.
    controller_release();

    // The subject storage lives in the PrinterState singleton, so the pointer
    // is still valid here: re-init and notify through it. No observer may be
    // left attached from the destroyed controller.
    get_printer_state().init_subjects();
    lv_subject_set_int(subject_, 1);
    UpdateQueue::instance().drain();
    CHECK(lv_ll_get_len(&subject_->subs_ll) == 0);
}

// The params the plugin-facing request builders send: the PLR actions
// (include/plr_plugin_rpc.h) and the file analysis request (include/file_analysis.h).

using json = nlohmann::json;

namespace {

struct PlrRpcFx : LVGLUITestFixture {
    helix::test::FakeMoonrakerClient client;
    MoonrakerAPI api{client, get_printer_state()};

    json params_of(const char* method) {
        const auto* call = client.last_rpc(method);
        REQUIRE(call != nullptr);
        return call->params;
    }
};

} // namespace

TEST_CASE_METHOD(PlrRpcFx, "plr_rpc: prepare, abort and the mesh include send their params",
                 "[plr][rpc]") {
    helix::plr_rpc::prepare(api, "plan-7", true, {}, {});
    CHECK(params_of(helix::kPlrPrepareRpc) ==
          json{{"plan_id", "plan-7"}, {"skip_chamber_wait", true}});

    helix::plr_rpc::prepare(api, "plan-8", false, {}, {});
    CHECK(params_of(helix::kPlrPrepareRpc) ==
          json{{"plan_id", "plan-8"}, {"skip_chamber_wait", false}});

    helix::plr_rpc::abort(api, "plan-9", {}, {});
    CHECK(params_of(helix::kPlrAbortRpc) == json{{"plan_id", "plan-9"}});

    helix::plr_rpc::mesh_include_action(api, true, {}, {});
    CHECK(params_of(helix::kPlrMeshIncludeRpc) == json{{"action", "add"}});
    helix::plr_rpc::mesh_include_action(api, false, {}, {});
    CHECK(params_of(helix::kPlrMeshIncludeRpc) == json{{"action", "remove"}});
}

TEST_CASE_METHOD(PlrRpcFx, "plr_rpc: a mesh-include reply carries the restart request and message",
                 "[plr][rpc]") {
    client.respond_to(helix::kPlrMeshIncludeRpc,
                      json{{"result",
                            {{"present", true},
                             {"changed", true},
                             {"restart_required", true},
                             {"message", "moved the include; restart Klipper"}}}});
    std::optional<helix::plr_rpc::MeshIncludeReply> got;
    helix::plr_rpc::mesh_include_action(
        api, true, [&got](const helix::plr_rpc::MeshIncludeReply& r) { got = r; }, {});
    REQUIRE(got.has_value());
    CHECK(got->present);
    CHECK(got->changed);
    CHECK(got->restart_required);
    CHECK(got->message == "moved the include; restart Klipper");

    got.reset();
    client.respond_to(helix::kPlrMeshIncludeRpc,
                      json{{"result", {{"present", true}, {"changed", true}}}});
    helix::plr_rpc::mesh_include_action(
        api, true, [&got](const helix::plr_rpc::MeshIncludeReply& r) { got = r; }, {});
    REQUIRE(got.has_value());
    CHECK_FALSE(got->restart_required);
    CHECK(got->message.empty());
}

TEST_CASE("plr_prompt_body names the file, else falls back to the generic body", "[plr][prompt]") {
    struct Row {
        const char* path;
        const char* with_file;
        const char* generic;
        const char* expected;
    };
    const Row rows[] = {
        {"gcodes/sub/Benchy.gcode", "Resume {}?", "generic", "Resume Benchy?"},
        {"3DBenchy.gco", "Resume {}?", "generic", "Resume 3DBenchy?"},
        {"", "Resume {}?", "generic body", "generic body"},
        {"part.gcode", nullptr, "generic body", "generic body"},
        {"", "Resume {}?", nullptr, ""},
        // fmt::format throws here; nothing may reach the LVGL C frame.
        {"part.gcode", "broken {", "safe fallback", "safe fallback"},
        {".gcode", "Resume {}?", "generic", "Resume .gcode?"},
    };
    for (const auto& row : rows) {
        CAPTURE(row.path, row.expected);
        CHECK(plr_prompt_body(row.path, row.with_file, row.generic) == row.expected);
    }
}
