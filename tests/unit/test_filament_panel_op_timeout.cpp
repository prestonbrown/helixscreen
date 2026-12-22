// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_filament_panel_op_timeout.cpp
 * @brief A filament op ends however the printer answers: timeout, AMS action, unknown command.
 *        A real FilamentPanel over a stub backend; the guard's real timer is fired early.
 */

#include "ui_filament_motion_glyph.h"
#include "ui_panel_filament.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/filament_panel_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "core/update_queue.h"
#include "filament_motion.h"
#include "filament_op_router.h"
#include "misc/lv_timer_private.h"
#include "tool_state.h"

#include <lvgl.h>
#include <memory>

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using helix::AmsSystemInfo;
using helix::AmsType;
using helix::PathTopology;

using helix::ToolState;
using helix::ToolTopology;
using TA = helix::ui::FilamentPanelTestAccess;

namespace {

/// AFC-shaped: load and unload succeed and then stay silent, so a stall is observable.
class StubBackend : public helix::AmsBackendMock {
  public:
    StubBackend() : helix::AmsBackendMock(4) {}

    AmsSystemInfo sys_{};
    int loaded_slot_ = -1;
    [[nodiscard]] AmsSystemInfo get_system_info() const override {
        return sys_;
    }
    [[nodiscard]] PathTopology get_topology() const override {
        return PathTopology::HUB;
    }
    [[nodiscard]] AmsType get_type() const override {
        return sys_.type;
    }
    [[nodiscard]] bool requires_slot_selection_for_load() const override {
        return true;
    }
    [[nodiscard]] bool slot_is_actively_loaded(int slot) const override {
        return slot == loaded_slot_;
    }
    [[nodiscard]] bool slot_has_filament_at_toolhead(int slot) const override {
        return slot == loaded_slot_;
    }
    void set_event_callback(EventCallback callback) override {
        events_ = callback;
        helix::AmsBackendMock::set_event_callback(std::move(callback));
    }
    /// What Happy Hare's backend does when the reply came with the action at Idle.
    void report_ignored() {
        if (events_) {
            events_(kEventOperationIgnored, "MMU_LOAD");
        }
    }
    EventCallback events_;
    int load_calls = 0;
    helix::AmsError load_filament(int) override {
        ++load_calls;
        return helix::AmsErrorHelper::success();
    }
    helix::AmsError unload_filament(int) override {
        return helix::AmsErrorHelper::success();
    }

    int restart_calls = 0;
    void on_klipper_restarted() override {
        ++restart_calls;
    }
};

AmsSystemInfo afc_sys() {
    AmsSystemInfo sys;
    sys.type = AmsType::AFC;
    sys.total_slots = 4;
    sys.current_slot = 3;
    sys.filament_loaded = true;
    sys.tool_to_slot_map = {0, 1, 2, 3};
    return sys;
}

ToolTopology identity_topo() {
    ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 0;
    topo.tool_to_slot = {0, 1, 2, 3};
    return topo;
}

struct TimeoutHarness {
    LVGLUITestFixture& fx;
    StubBackend* mock = nullptr;
    std::unique_ptr<FilamentPanel> panel;
    lv_obj_t* root = nullptr;

    explicit TimeoutHarness(LVGLUITestFixture& f) : fx(f) {
        ToolState::instance().init_subjects(true);
        helix::AmsState::instance().init_subjects(true);

        auto owned = std::make_unique<StubBackend>();
        owned->sys_ = afc_sys();
        owned->loaded_slot_ = 3; // slot 0 stays free so a Load can proceed
        mock = owned.get();
        helix::AmsState::instance().set_backend(std::move(owned));
        helix::AmsState::instance().sync_from_backend();
        ToolState::instance().set_ams_topology(identity_topo());

        panel = std::make_unique<FilamentPanel>(fx.state(), fx.api());
        panel->init_subjects();

        root = static_cast<lv_obj_t*>(lv_xml_create(fx.test_screen(), "filament_panel", nullptr));
        REQUIRE(root != nullptr);
        panel->setup(root, fx.test_screen());
        fx.process_lvgl(30);

        select_tool(0);
    }

    void select_tool(int idx) {
        TA::choose_target(idx);
    }

    /// Fire the guard's armed timer now instead of at its full budget.
    void fire_operation_timeout() {
        lv_timer_t* t = TA::operation_timer(*panel);
        REQUIRE(t != nullptr);
        lv_timer_set_period(t, 1);
        lv_timer_ready(t);
        fx.process_lvgl(20);
    }

    /// The guard's timeout fired with the update queue frozen: only the timer runs.
    void fire_operation_timeout_frozen() {
        lv_timer_t* t = TA::operation_timer(*panel);
        REQUIRE(t != nullptr);
        lv_timer_set_period(t, 1);
        lv_timer_ready(t);
        lv_timer_handler_safe();
    }
    void publish_action(AmsAction a, int settle_ms) {
        lv_subject_set_int(helix::AmsState::instance().get_ams_action_subject(),
                           static_cast<int>(a));
        fx.process_lvgl(settle_ms);
    }

    ~TimeoutHarness() {
        if (root) {
            lv_obj_delete(root);
        }
        fx.process_lvgl(10);
        panel.reset();
        helix::AmsState::instance().set_backend(nullptr);
        ToolState::instance().clear_ams_topology();
        helix::AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
    }
};

} // namespace

// AFC can no-op a Load and never move its action, so only the guard's timeout ends the op. Every
// begin() callsite, backend or raw G-code, must put its button back to idle and drop the flags
// that gate the AMS completion observer.
TEST_CASE_METHOD(LVGLUITestFixture, "#1183: a timed-out op stops its spinner and bookkeeping",
                 "[ui_integration][filament][regression][1183]") {
    const bool backend = GENERATE(true, false);
    CAPTURE(backend);
    TimeoutHarness h(*this);
    auto state = [&] {
        return backend ? TA::op_load_state(*h.panel) : TA::op_extrude_state(*h.panel);
    };
    {
        // The test API is disconnected, so a G-code op's error callback queues an op_failed at
        // once. Frozen, it stays parked and only the timer can clear the spinner.
        auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze("op-timeout-test");
        if (backend)
            TA::execute_load(*h.panel);
        else
            TA::execute_extrude(*h.panel);
        REQUIRE(TA::operation_active(*h.panel));
        REQUIRE(state() == 1);
        REQUIRE(TA::backend_op_active(*h.panel) == backend);
        if (backend)
            REQUIRE(TA::op_in_flight(*h.panel));

        h.fire_operation_timeout_frozen();

        CHECK(state() == 0);
        CHECK_FALSE(TA::operation_active(*h.panel));
        CHECK_FALSE(TA::backend_op_active(*h.panel));
        CHECK_FALSE(TA::op_in_flight(*h.panel));
    }
    process_lvgl(20); // let the thawed error callback drain before teardown
}

// One press can home, fetch a docked tool, heat, feed, wipe and change back. A
// guard shorter than the backend's own G-code limit fails an op that still runs.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "A backend op gets the backend's G-code limit, other ops the panel's",
                 "[ui_integration][filament][op_timeout_budget]") {
    TimeoutHarness h(*this);

    SECTION("backend load") {
        TA::execute_load(*h.panel);
        REQUIRE(TA::backend_op_active(*h.panel));
        REQUIRE(TA::operation_timer(*h.panel) != nullptr);
        CHECK(TA::operation_timer(*h.panel)->period ==
              helix::IMoonrakerAPI::kAmsOperationTimeoutMs);
    }

    SECTION("extrude") {
        TA::execute_extrude(*h.panel);
        REQUIRE_FALSE(TA::backend_op_active(*h.panel));
        REQUIRE(TA::operation_timer(*h.panel) != nullptr);
        CHECK(TA::operation_timer(*h.panel)->period == FilamentPanel::kOperationTimeoutMs);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "A timed-out backend op leaves the backend's action alone",
                 "[ui_integration][filament][op_timeout_expire]") {
    // A long operation (a cold-nozzle swap) can run past the panel's budget, so
    // the timeout only warns: ending the backend's operation here would
    // re-enable Load, Unload and tool changes in the middle of it.
    TimeoutHarness h(*this);

    TA::execute_load(*h.panel);
    REQUIRE(TA::backend_op_active(*h.panel));
    h.mock->sys_.action = AmsAction::LOADING;

    h.fire_operation_timeout();

    REQUIRE_FALSE(TA::operation_active(*h.panel));
    CHECK(h.mock->restart_calls == 0);
    CHECK(h.mock->get_system_info().action == AmsAction::LOADING);
}

// AFC's stuck-action backstop resolves a wedged op to ERROR and nothing else. Happy Hare answers
// ok for MMU_LOAD with its action still Idle, and the backend reports that from the reply.
TEST_CASE_METHOD(LVGLUITestFixture, "#1183: ERROR and an ignored load fail the op, IDLE succeeds",
                 "[ui_integration][filament][regression][1183][backend_ignored]") {
    struct Row {
        const char* name;
        std::optional<AmsAction> ends; ///< nullopt: the backend reports the load ignored
        int state;                     ///< 0 idle, 2 done (checkmark)
    };
    const Row row = GENERATE(values<Row>({
        {"ERROR", AmsAction::ERROR, 0},
        {"IDLE", AmsAction::IDLE, 2},
        {"ignored", std::nullopt, 0},
    }));
    CAPTURE(row.name);
    TimeoutHarness h(*this);
    TA::execute_load(*h.panel);
    REQUIRE(TA::operation_active(*h.panel));
    REQUIRE(TA::op_load_state(*h.panel) == 1);

    // 600 ms clears kMinSpinnerVisibleMs, so a success would have reached the done state.
    if (row.ends) {
        h.publish_action(AmsAction::LOADING, 10);
        h.publish_action(*row.ends, 600);
    } else {
        h.mock->report_ignored();
        process_lvgl(600);
    }

    CHECK_FALSE(TA::operation_active(*h.panel));
    CHECK(TA::op_load_state(*h.panel) == row.state);
    CHECK_FALSE(TA::backend_op_active(*h.panel));
    CHECK_FALSE(TA::op_in_flight(*h.panel));
}

TEST_CASE_METHOD(LVGLUITestFixture, "A backend load runs on through a long pre-op homing",
                 "[ui_integration][filament][backend_ignored]") {
    // An unhomed printer homes first; the load is sent about 19 s later. Nothing
    // may end the op in between, and a second tap must not dispatch again.
    TimeoutHarness h(*this);
    TA::execute_load(*h.panel);
    process_lvgl(30000);

    CHECK(TA::op_load_state(*h.panel) == 1);
    CHECK(TA::operation_active(*h.panel));
    TA::handle_load_button(*h.panel);
    CHECK(h.mock->load_calls == 1);
}

// Klipper reports an unknown command inside a macro body on a `//` line, and Moonraker still
// answers `ok`, so without this the button shows a checkmark for a macro that aborted. See
// docs/devel/FILAMENT_MANAGEMENT.md § "AFC console response contract".
TEST_CASE_METHOD(LVGLUITestFixture, "An unknown-command response fails the running filament op",
                 "[ui_integration][filament][unknown_command]") {
    TimeoutHarness h(*this);
    std::string toast;
    helix::ui::set_test_notification_error_hook([&](const std::string& m) { toast = m; });
    {
        // Frozen, the disconnected API's error callback cannot end the op by itself.
        auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze("unknown-command");
        TA::execute_extrude(*h.panel);
        REQUIRE(TA::op_extrude_state(*h.panel) == 1);

        h.panel->fail_op_on_unknown_command("STATUS_PURGING");
        CHECK(TA::op_extrude_state(*h.panel) == 0);
        CHECK_FALSE(TA::operation_active(*h.panel));
        CHECK_FALSE(TA::backend_op_active(*h.panel));
        CHECK_FALSE(TA::op_in_flight(*h.panel));
        // The missing command is the only actionable part of the message.
        CHECK(toast.find("STATUS_PURGING") != std::string::npos);
    }
    helix::ui::set_test_notification_error_hook(nullptr);

    // The thawed error callback cancels the op timer, so drain it before the macro's late ok,
    // which must not turn into a checkmark.
    process_lvgl(20);
    TA::op_succeeded_extrude(*h.panel);
    process_lvgl(700); // past kMinSpinnerVisibleMs
    CHECK(TA::op_extrude_state(*h.panel) == 0);
}

TEST_CASE_METHOD(LVGLUITestFixture, "template residue warns and leaves the running op alone",
                 "[ui_integration][filament][unknown_command]") {
    // `// Unknown command:"%}"` is a malformed tag in the macro's own template.
    // Klipper skips that line and runs the rest, so the op is still live and no
    // command is missing.
    TimeoutHarness h(*this);

    int errors = 0;
    std::string warning;
    helix::ui::set_test_notification_error_hook([&](const std::string&) { ++errors; });
    helix::ui::set_test_notification_warning_hook([&](const std::string& m) { warning = m; });

    {
        auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze("template-residue-test");

        TA::execute_extrude(*h.panel);
        REQUIRE(TA::op_extrude_state(*h.panel) == 1);

        h.panel->fail_op_on_unknown_command("%}");

        CHECK(TA::op_extrude_state(*h.panel) == 1); // still spinning
        CHECK(TA::operation_active(*h.panel));
        CHECK(errors == 0);
        CHECK(warning.find("%}") != std::string::npos);
    }

    helix::ui::set_test_notification_error_hook(nullptr);
    helix::ui::set_test_notification_warning_hook(nullptr);
    process_lvgl(20);
}

TEST_CASE_METHOD(LVGLUITestFixture, "unknown-command response with no op in flight is inert",
                 "[ui_integration][filament][unknown_command]") {
    // An unknown-command line can come from any client on the same printer. With
    // nothing running there is no operation to invalidate, so it must not toast
    // and must not leave the abort marker armed for the next operation.
    TimeoutHarness h(*this);

    int errors = 0;
    helix::ui::set_test_notification_error_hook([&](const std::string&) { ++errors; });
    h.panel->fail_op_on_unknown_command("STATUS_PURGING");
    helix::ui::set_test_notification_error_hook(nullptr);

    CHECK(errors == 0);
    CHECK(TA::op_extrude_state(*h.panel) == 0);
    CHECK(TA::op_load_state(*h.panel) == 0);
    CHECK_FALSE(TA::operation_active(*h.panel));

    // The next real operation must still be able to succeed.
    TA::execute_load(*h.panel);
    REQUIRE(TA::op_load_state(*h.panel) == 1);
    h.publish_action(AmsAction::LOADING, 10);
    h.publish_action(AmsAction::IDLE, 600);
    CHECK(TA::op_load_state(*h.panel) == 2); // done/checkmark
}

TEST_CASE_METHOD(LVGLUITestFixture, "a later operation is not eaten by a stale abort",
                 "[ui_integration][filament][unknown_command]") {
    // The abort marker exists to swallow ONE late success. If the aborted op's
    // RPC never delivers that success — it errored, or the connection dropped —
    // the marker is still armed, and the next operation of the same kind would
    // have its own success swallowed instead: no checkmark, forever.
    TimeoutHarness h(*this);

    TA::execute_load(*h.panel);
    REQUIRE(TA::op_load_state(*h.panel) == 1);
    h.panel->fail_op_on_unknown_command("STATUS_LOADING");
    REQUIRE(TA::op_load_state(*h.panel) == 0);

    // No `ok` for that first Load ever arrives. Start a fresh one and let it
    // complete normally.
    TA::execute_load(*h.panel);
    REQUIRE(TA::op_load_state(*h.panel) == 1);
    h.publish_action(AmsAction::LOADING, 10);
    h.publish_action(AmsAction::IDLE, 600);

    CHECK(TA::op_load_state(*h.panel) == 2); // done/checkmark
}

namespace {

void fire_now(lv_timer_t* t) {
    REQUIRE(t != nullptr);
    lv_timer_set_period(t, 1);
    lv_timer_ready(t);
    lv_timer_handler_safe();
}

} // namespace

// Extrude and Retract publish their move so the toolhead glyph and the AMS path can stream
// chevrons. Klipper answers the G1 once queued, so motion lasts for the later of the move's
// duration and the answer.
TEST_CASE_METHOD(LVGLUITestFixture, "Manual motion shows its direction until duration and answer",
                 "[ui_integration][filament][filament-chevrons]") {
    TimeoutHarness h(*this);
    lv_obj_t* glyph = lv_obj_find_by_name(h.root, "filament_motion_glyph");
    REQUIRE(glyph != nullptr);
    auto shows = [&](helix::FilamentMotion motion) {
        CHECK(TA::manual_motion(*h.panel) == static_cast<int>(motion));
        CHECK(helix::ui::filament_motion_glyph_motion(glyph) == motion);
    };
    shows(helix::FilamentMotion::Idle);

    for (const bool duration_first : {true, false}) {
        CAPTURE(duration_first);
        {
            auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze("motion-extrude");
            TA::execute_extrude(*h.panel);
            shows(helix::FilamentMotion::Extrude);
            if (duration_first) {
                fire_now(TA::motion_timer(*h.panel));
                CHECK(TA::motion_timer(*h.panel) == nullptr);
                shows(helix::FilamentMotion::Extrude);
                TA::manual_motion_answered(*h.panel);
            } else {
                TA::manual_motion_answered(*h.panel);
                shows(helix::FilamentMotion::Extrude);
                fire_now(TA::motion_timer(*h.panel));
            }
            shows(helix::FilamentMotion::Idle);
            h.fire_operation_timeout_frozen();
        }
        // The parked error callback runs before the next move starts.
        process_lvgl(20);
    }

    {
        auto freeze = helix::ui::UpdateQueue::instance().scoped_freeze("motion-retract");
        TA::execute_retract(*h.panel);
        shows(helix::FilamentMotion::Retract);
        // A timed-out move ends its motion with its spinner.
        h.fire_operation_timeout_frozen();
        shows(helix::FilamentMotion::Idle);
    }
    process_lvgl(20);
}
