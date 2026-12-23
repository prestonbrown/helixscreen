// SPDX-License-Identifier: GPL-3.0-or-later

//
// The plugin resume wizard against MoonrakerClientMock's server.helix.plr.* handlers, so a case
// pins what reached the plugin: which endpoints, with which confirmations.

#include "ui_button.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_plr_wizard_overlay.h"
#include "ui_utils.h"

#include "../../src/ui/print/ui_plr_prompt.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/plr_offer_controller_test_access.h"
#include "../test_helpers/plr_wizard_overlay_test_access.h"
#include "../test_helpers/scoped_env.h"
#include "app_globals.h"
#include "config.h"
#include "connection_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_awake_hold.h"
#include "first_run_tour.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix_plugin_features.h"
#include "mock/moonraker_client_mock_impl.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "plr_backend.h"
#include "plr_offer_controller.h"
#include "printer_motion_state.h"
#include "printer_network_state.h"
#include "printer_plugin_status_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "standing_print_options.h"
#include "system/usage_actions.h"
#include "test_helpers/mock_client_subclass.h"

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PlrWizardStep;
using helix::ui::get_plr_wizard_overlay;
using helix::ui::PlrWizardOverlayTestAccess;
using nlohmann::json;

namespace {

/// The mock, plus every JSON-RPC request sent through it.
struct RecordingClient : public helix::testing::MockClientSubclass {
    using MockClientSubclass::MockClientSubclass;
    using MoonrakerClientMock::send_jsonrpc;
    std::vector<std::pair<std::string, json>> sent;

    helix::RequestId send_jsonrpc(
        const std::string& method, const json& params,
        helix::SharedCallback<void(const json&)> success_cb,
        helix::SharedCallback<void(const MoonrakerError&)> error_cb, uint32_t timeout_ms = 0,
        bool silent = false,
        std::optional<helix::rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        sent.emplace_back(method, params);
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    [[nodiscard]] const json* last(const std::string& method) const {
        for (auto it = sent.rbegin(); it != sent.rend(); ++it) {
            if (it->first == method) {
                return &it->second;
            }
        }
        return nullptr;
    }

    [[nodiscard]] int count(const std::string& method) const {
        return static_cast<int>(std::count_if(sent.begin(), sent.end(),
                                              [&](const auto& s) { return s.first == method; }));
    }
};

class PlrWizardFixture : public LVGLUITestFixture {
  protected:
    helix::ScopedEnv plugin_env{"HELIX_MOCK_HELIX_PLUGIN", "1"};
    helix::ScopedEnv plr_env{"HELIX_MOCK_PLR", "generic"};
    helix::ScopedEnv tier_env{"HELIX_MOCK_PLR_TIER"};
    helix::ScopedEnv warnings_env{"HELIX_MOCK_PLR_WARNINGS"};
    helix::ScopedEnv fail_env{"HELIX_MOCK_PLR_FAIL"};
    helix::testing::ShutdownFirst<RecordingClient> client{
        MoonrakerClientMock::PrinterType::VORON_24};
    MoonrakerAPIMock api{client, get_printer_state()};

    PlrWizardFixture() {
        for (auto& p : panels_) {
            p = lv_obj_create(lv_screen_active());
        }
        NavigationManager::instance().set_panels(panels_.data());
        set_connection(helix::ConnectionState::CONNECTED);
        // The jog goes through the motion API, which refuses while Klipper is not ready.
        lv_subject_set_int(get_printer_state().network_state().get_klippy_state_subject(),
                           static_cast<int>(helix::KlippyState::READY));
    }

    ~PlrWizardFixture() override {
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }

    static void set_connection(helix::ConnectionState s) {
        lv_subject_set_int(
            get_printer_state().network_state().get_printer_connection_state_subject(),
            static_cast<int>(s));
    }

    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }

    /// Run the mock's step timers until the wizard leaves @p step.
    bool run_past(PlrWizardStep step) {
        for (int i = 0; i < 40; ++i) {
            if (wizard_step() != step) {
                return true;
            }
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(500);
        }
        return wizard_step() != step;
    }

    void open() {
        get_plr_wizard_overlay().open(&api);
        settle();
    }

    void tap_continue() {
        PlrWizardOverlayTestAccess::tap_continue(get_plr_wizard_overlay());
        settle();
    }

    void tap_resume() {
        PlrWizardOverlayTestAccess::tap_resume(get_plr_wizard_overlay());
        settle();
    }

    void tap_jog(int direction) {
        PlrWizardOverlayTestAccess::tap_jog(get_plr_wizard_overlay(), direction);
        settle();
    }

    void tap_abort() {
        PlrWizardOverlayTestAccess::tap_abort(get_plr_wizard_overlay());
        settle();
    }

    /// Open the wizard, confirm what the Checks card asks and start prepare.
    void reach_preparing() {
        open();
        set_subject("plr_ack_part", 1);
        set_subject("plr_ack_nozzle", 1); // asked at tier 1 only
        tap_continue();
        REQUIRE(wizard_step() == PlrWizardStep::Preparing);
    }

    void reach_z_step() {
        reach_preparing();
        REQUIRE(run_past(PlrWizardStep::Preparing));
        REQUIRE(wizard_step() == PlrWizardStep::ZStep);
    }

    static PlrWizardStep wizard_step() {
        return PlrWizardOverlayTestAccess::step(get_plr_wizard_overlay());
    }

    static int subject(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }

    static void set_subject(const char* name, int value) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, value);
    }

    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

} // namespace

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: tier 2 resumes through prepare and commit",
                 "[plr][wizard_overlay]") {
    open();
    REQUIRE(wizard_step() == PlrWizardStep::Checks);
    CHECK(subject("plr_wizard_tier") == 2);
    CHECK(subject("plr_need_part") == 1);
    CHECK(subject("plr_need_nozzle") == 0);
    CHECK(subject("plr_need_no_mesh") == 0);

    // Nothing moves until the part is confirmed attached.
    tap_continue();
    CHECK(wizard_step() == PlrWizardStep::Checks);
    CHECK(client.count(helix::kPlrPrepareRpc) == 0);

    set_subject("plr_ack_part", 1);
    tap_continue();
    REQUIRE(wizard_step() == PlrWizardStep::Preparing);
    REQUIRE(client.last(helix::kPlrPrepareRpc) != nullptr);
    const std::string plan_id =
        client.last(helix::kPlrPrepareRpc)->at("plan_id").get<std::string>();
    CHECK_FALSE(plan_id.empty());

    REQUIRE(run_past(PlrWizardStep::Preparing));
    REQUIRE(wizard_step() == PlrWizardStep::ZStep);
    CHECK(client.count(helix::kPlrCommitRpc) == 0);

    tap_resume();
    REQUIRE(wizard_step() == PlrWizardStep::Committing);
    const json* commit = client.last(helix::kPlrCommitRpc);
    REQUIRE(commit != nullptr);
    CHECK(commit->at("plan_id") == plan_id);
    CHECK(commit->at("z_reference") == "trusted");
    CHECK(commit->at("confirmations") == json{{"part_attached", true}, {"z_confirmed", true}});

    REQUIRE(run_past(PlrWizardStep::Committing));
    CHECK(wizard_step() == PlrWizardStep::Done);
    CHECK_FALSE(client.impl().mock_plr_interrupted());
    CHECK(client.count(helix::kPlrAbortRpc) == 0);
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: tier 1 resumes only after jogging down",
                 "[plr][wizard_overlay]") {
    helix::ScopedEnv tier{"HELIX_MOCK_PLR_TIER", "1"};
    open();
    REQUIRE(wizard_step() == PlrWizardStep::Checks);
    CHECK(subject("plr_wizard_tier") == 1);
    REQUIRE(subject("plr_need_nozzle") == 1);
    set_subject("plr_ack_part", 1);
    tap_continue();
    CHECK(wizard_step() == PlrWizardStep::Checks);
    set_subject("plr_ack_nozzle", 1);
    tap_continue();
    REQUIRE(run_past(PlrWizardStep::Preparing));
    REQUIRE(wizard_step() == PlrWizardStep::ZStep);
    CHECK(subject("plr_z_jogged") == 0);

    tap_resume();
    CHECK(wizard_step() == PlrWizardStep::ZStep);

    // Raising never reaches the part.
    tap_jog(1);
    tap_resume();
    CHECK(wizard_step() == PlrWizardStep::ZStep);
    CHECK(client.count(helix::kPlrCommitRpc) == 0);

    const size_t before = client.sent.size();
    tap_jog(-1);
    // The jog is the motion panel's relative move: one gcode script with a Z delta.
    CHECK(std::any_of(client.sent.begin() + before, client.sent.end(), [](const auto& s) {
        return s.first == "printer.gcode.script" &&
               s.second.value("script", "").find("Z-0.1") != std::string::npos;
    }));
    CHECK(subject("plr_z_jogged") == 1);
    tap_resume();
    REQUIRE(wizard_step() == PlrWizardStep::Committing);
    const json* commit = client.last(helix::kPlrCommitRpc);
    REQUIRE(commit != nullptr);
    CHECK(commit->at("z_reference") == "part_top");
    CHECK(commit->at("confirmations") ==
          json{{"part_attached", true}, {"nozzle_clear", true}, {"z_jogged", true}});
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: plan warnings ask for their confirmations",
                 "[plr][wizard_overlay]") {
    helix::ScopedEnv warnings{"HELIX_MOCK_PLR_WARNINGS", "mesh_unavailable,cold_bed,layer_start"};
    open();
    REQUIRE(wizard_step() == PlrWizardStep::Checks);
    CHECK(subject("plr_need_no_mesh") == 1);
    CHECK(subject("plr_need_cold_bed") == 1);
    CHECK(subject("plr_warn_layer_start") == 1);
    CHECK(subject("plr_need_next_layer") == 1);

    set_subject("plr_ack_part", 1);
    set_subject("plr_ack_no_mesh", 1);
    tap_continue();
    CHECK(wizard_step() == PlrWizardStep::Checks);
    set_subject("plr_ack_cold_bed", 1);
    tap_continue();
    CHECK(wizard_step() == PlrWizardStep::Checks);
    CHECK(client.count(helix::kPlrPrepareRpc) == 0);
    set_subject("plr_ack_next_layer", 1);
    tap_continue();
    CHECK(wizard_step() == PlrWizardStep::Preparing);
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: a failed RPC fails the wizard",
                 "[plr][wizard_overlay]") {
    SECTION("plan") {
        helix::ScopedEnv fail{"HELIX_MOCK_PLR_FAIL", "plan"};
        open();
        CHECK(wizard_step() == PlrWizardStep::Failed);
        CHECK(client.count(helix::kPlrPrepareRpc) == 0);
    }
    SECTION("prepare stops the sequence") {
        helix::ScopedEnv fail{"HELIX_MOCK_PLR_FAIL", "prepare"};
        open();
        set_subject("plr_ack_part", 1);
        tap_continue();
        CHECK(wizard_step() == PlrWizardStep::Failed);
        CHECK(client.count(helix::kPlrAbortRpc) == 1);
        CHECK(client.count(helix::kPlrCommitRpc) == 0);
        lv_subject_t* error = lv_xml_get_subject(nullptr, "plr_wizard_error");
        REQUIRE(error != nullptr);
        CHECK(std::string(lv_subject_get_string(error)).find("plr_klippy_error") !=
              std::string::npos);
    }
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: cancel mid-prepare aborts the plugin's sequence",
                 "[plr][wizard_overlay]") {
    reach_preparing();
    CHECK(helix::display_awake_hold().is_held());

    tap_abort();
    CHECK(wizard_step() == PlrWizardStep::Aborted);
    const json* abort = client.last(helix::kPlrAbortRpc);
    REQUIRE(abort != nullptr);
    CHECK(abort->at("plan_id") == client.last(helix::kPlrPrepareRpc)->at("plan_id"));
    // The snapshot survives a cancel, and the wizard left open holds nothing.
    CHECK(client.impl().mock_plr_interrupted());
    CHECK_FALSE(helix::display_awake_hold().is_held());
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: cancel before anything moved sends nothing",
                 "[plr][wizard_overlay]") {
    open();
    REQUIRE(wizard_step() == PlrWizardStep::Checks);
    tap_abort();
    CHECK(wizard_step() == PlrWizardStep::Aborted);
    CHECK(client.count(helix::kPlrAbortRpc) == 0);
    CHECK(client.count(helix::kPlrPrepareRpc) == 0);
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: a disconnect mid-prepare fails and never commits",
                 "[plr][wizard_overlay]") {
    reach_preparing();

    set_connection(helix::ConnectionState::DISCONNECTED);
    settle();
    CHECK(wizard_step() == PlrWizardStep::Failed);
    // The prepare reply arriving later must not move the wizard on.
    run_past(PlrWizardStep::Failed);
    CHECK(wizard_step() == PlrWizardStep::Failed);
    CHECK(client.count(helix::kPlrCommitRpc) == 0);
    set_connection(helix::ConnectionState::CONNECTED);
}

namespace {

/// Every gcode script sent from index @p from on that moves Z.
int z_moves_since(const RecordingClient& client, size_t from) {
    int n = 0;
    for (size_t i = from; i < client.sent.size(); ++i) {
        if (client.sent[i].first == "printer.gcode.script" &&
            client.sent[i].second.value("script", "").find(" Z") != std::string::npos) {
            ++n;
        }
    }
    return n;
}

std::string subject_text(const char* name) {
    lv_subject_t* s = lv_xml_get_subject(nullptr, name);
    REQUIRE(s != nullptr);
    return lv_subject_get_string(s);
}

lv_obj_t* wizard_widget(const char* name) {
    lv_obj_t* root = get_plr_wizard_overlay().get_root();
    REQUIRE(root != nullptr);
    lv_obj_t* obj = lv_obj_find_by_name(root, name);
    REQUIRE(obj != nullptr);
    return obj;
}

/// The text a wizard label or ui_button shows.
std::string widget_text(const char* name) {
    lv_obj_t* obj = wizard_widget(name);
    lv_obj_t* label = lv_obj_check_type(obj, &lv_label_class) ? obj : ui_button_get_label(obj);
    REQUIRE(label != nullptr);
    return lv_label_get_text(label);
}

} // namespace

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: the words follow what prepare moves",
                 "[plr][wizard_overlay]") {
    const char* backend = "generic";
    const char* tier = "2";
    auto kind = helix::PlrZStepKind::ConfirmLifted;
    const char* button = "Heat and Home";
    SECTION("generic lifts the nozzle and homes X and Y") {}
    SECTION("QIDI moves nothing") {
        backend = "qidi_print_state";
        kind = helix::PlrZStepKind::ConfirmInPlace;
        button = "Start Heating";
    }
    SECTION("tier 1 jogs") {
        tier = "1";
        kind = helix::PlrZStepKind::Jog;
    }
    helix::ScopedEnv backend_env{"HELIX_MOCK_PLR", backend};
    helix::ScopedEnv tier_scope{"HELIX_MOCK_PLR_TIER", tier};
    open();
    REQUIRE(wizard_step() == PlrWizardStep::Checks);
    CHECK(subject("plr_wizard_z_kind") == static_cast<int>(kind));
    CHECK(widget_text("btn_plr_continue") == button);
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: the display stays awake only while it is at work",
                 "[plr][wizard_overlay]") {
    REQUIRE_FALSE(helix::display_awake_hold().is_held());
    SECTION("closed mid-prepare, which aborts") {
        reach_preparing();
        CHECK(helix::display_awake_hold().is_held());
        NavigationManager::instance().go_back();
        settle();
        CHECK(client.count(helix::kPlrAbortRpc) == 1);
        CHECK(wizard_step() == PlrWizardStep::Aborted);
    }
    SECTION("left open on the Failed step") {
        helix::ScopedEnv fail{"HELIX_MOCK_PLR_FAIL", "plan"};
        open();
        REQUIRE(wizard_step() == PlrWizardStep::Failed);
    }
    CHECK_FALSE(helix::display_awake_hold().is_held());
}

TEST_CASE_METHOD(PlrWizardFixture,
                 "PLR wizard: once the print starts, Cancel goes and nothing aborts",
                 "[plr][wizard_overlay]") {
    reach_z_step();
    tap_resume();
    REQUIRE(wizard_step() == PlrWizardStep::Committing);
    CHECK(helix::display_awake_hold().is_held());
    CHECK_FALSE(lv_obj_is_hidden(wizard_widget("btn_plr_cancel_committing")));

    bool saw_start = false;
    for (int i = 0; i < 40 && !saw_start && wizard_step() == PlrWizardStep::Committing; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(500);
        saw_start = subject_text("plr_wizard_progress") == "Starting the print";
    }
    REQUIRE(saw_start);
    REQUIRE(wizard_step() == PlrWizardStep::Committing);
    // The running print's own sleep rules apply from here.
    CHECK_FALSE(helix::display_awake_hold().is_held());
    CHECK(lv_obj_is_hidden(wizard_widget("btn_plr_cancel_committing")));
    // A Cancel tap that slipped through would turn the heaters off under the print.
    tap_abort();
    CHECK(wizard_step() == PlrWizardStep::Committing);
    CHECK(client.count(helix::kPlrAbortRpc) == 0);

    SECTION("run to Done, still in the stack under Print Status") {
        REQUIRE(run_past(PlrWizardStep::Committing));
        REQUIRE(wizard_step() == PlrWizardStep::Done);
        CHECK(helix::ui::plr_wizard_open());
        CHECK_FALSE(helix::display_awake_hold().is_held());
    }
    SECTION("leaving") {
        NavigationManager::instance().go_back();
        settle();
        CHECK(client.count(helix::kPlrAbortRpc) == 0);
    }
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: a jog queued before Abort is never sent",
                 "[plr][wizard_overlay]") {
    helix::ScopedEnv tier{"HELIX_MOCK_PLR_TIER", "1"};
    reach_z_step();

    // The first jog stays in flight; the next taps queue behind it.
    client.defer_next("printer.gcode.script");
    PlrWizardOverlayTestAccess::tap_jog(get_plr_wizard_overlay(), -1);
    PlrWizardOverlayTestAccess::tap_jog(get_plr_wizard_overlay(), -1);
    PlrWizardOverlayTestAccess::tap_jog(get_plr_wizard_overlay(), -1);
    settle();
    tap_abort();
    REQUIRE(wizard_step() == PlrWizardStep::Aborted);

    const size_t before = client.sent.size();
    client.fire_deferred("printer.gcode.script");
    settle();
    CHECK(z_moves_since(client, before) == 0);
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: the screensaver does not abort a bed wait",
                 "[plr][wizard_overlay]") {
    reach_preparing();

    NavigationManager::instance().suspend_active();
    settle();
    CHECK(wizard_step() == PlrWizardStep::Preparing);
    // The prepare reply lands behind the screensaver, and the wake shows its step.
    REQUIRE(run_past(PlrWizardStep::Preparing));
    NavigationManager::instance().resume_active();
    settle();
    CHECK(wizard_step() == PlrWizardStep::ZStep);
    CHECK(client.count(helix::kPlrAbortRpc) == 0);
}

namespace {

/// printer_bed_moves for one case, back to the head moving on Z after it.
struct BedMovesScope {
    explicit BedMovesScope(int bed_moves) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, "printer_bed_moves");
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, bed_moves);
    }
    ~BedMovesScope() {
        if (lv_subject_t* s = lv_xml_get_subject(nullptr, "printer_bed_moves")) {
            lv_subject_set_int(s, 0);
        }
    }
};

} // namespace

TEST_CASE_METHOD(PlrWizardFixture,
                 "PLR wizard: the Z adjuster's chips pick the jog and its tape follows Z",
                 "[plr][wizard_overlay][z_adjuster]") {
    helix::ScopedEnv tier{"HELIX_MOCK_PLR_TIER", "1"};
    // The pair is named for what moves on Z; the button that brings nozzle and
    // part together sends Z- either way: Lower nozzle, or Raise bed.
    const int bed_moves = GENERATE(0, 1);
    INFO("printer_bed_moves=" << bed_moves);
    reach_z_step();
    BedMovesScope kinematics{bed_moves};

    const char* closer = bed_moves ? "btn_z_raise_bed" : "btn_z_lower_nozzle";
    const char* farther = bed_moves ? "btn_z_lower_bed" : "btn_z_raise_nozzle";
    CHECK_FALSE(lv_obj_is_hidden(wizard_widget(closer)));
    CHECK_FALSE(lv_obj_is_hidden(wizard_widget(farther)));
    CHECK(lv_obj_is_hidden(wizard_widget(bed_moves ? "btn_z_lower_nozzle" : "btn_z_raise_bed")));
    CHECK(lv_obj_is_hidden(wizard_widget(bed_moves ? "btn_z_raise_nozzle" : "btn_z_lower_bed")));

    // The tape zooms by the selected step, in microns.
    CHECK(subject("plr_jog_step") == 1);
    CHECK(subject("plr_jog_step_microns") == 100);
    CHECK(lv_obj_is_hidden(wizard_widget("zo_step_3")));
    helix::ui::send_tap(wizard_widget("zo_step_2"));
    settle();
    CHECK(subject("plr_jog_step") == 2);
    CHECK(subject("plr_jog_step_microns") == 1000);

    const auto sent_z = [&](size_t from, const char* delta) {
        for (size_t i = from; i < client.sent.size(); ++i) {
            if (client.sent[i].first == "printer.gcode.script" &&
                client.sent[i].second.value("script", "").find(delta) != std::string::npos) {
                return true;
            }
        }
        return false;
    };

    // Farther is Z+ and never counts as reaching the part.
    size_t before = client.sent.size();
    helix::ui::send_tap(wizard_widget(farther));
    settle();
    CHECK(sent_z(before, "G0 Z1"));
    CHECK(subject("plr_z_jogged") == 0);

    before = client.sent.size();
    helix::ui::send_tap(wizard_widget(closer));
    settle();
    CHECK(sent_z(before, "G0 Z-1"));
    CHECK(subject("plr_z_jogged") == 1);

    lv_subject_set_int(get_printer_state().motion_state().get_position_z_subject(), 1234);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(subject("plr_wizard_z_microns") == 12340);
}

TEST_CASE_METHOD(PlrWizardFixture,
                 "PLR wizard: the Z adjuster's jog keys refuse while the machine is held",
                 "[plr][wizard_overlay][z_adjuster][job_holds_machine]") {
    helix::ScopedEnv tier{"HELIX_MOCK_PLR_TIER", "1"};
    reach_z_step();
    lv_subject_t* blocked = get_printer_state().print_state().get_machine_motion_blocked_subject();
    const int blocked_before = lv_subject_get_int(blocked);
    constexpr const char* kPair[] = {"btn_z_raise_nozzle", "btn_z_raise_bed", "btn_z_lower_nozzle",
                                     "btn_z_lower_bed"};

    lv_subject_set_int(blocked, 1);
    for (const char* name : kPair) {
        INFO(name);
        CHECK(lv_obj_has_state(wizard_widget(name), LV_STATE_DISABLED));
    }
    lv_subject_set_int(blocked, 0);
    for (const char* name : kPair) {
        INFO(name);
        CHECK_FALSE(lv_obj_has_state(wizard_widget(name), LV_STATE_DISABLED));
    }
    lv_subject_set_int(blocked, blocked_before);
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR wizard: a background plan failure shows an error",
                 "[plr][wizard_overlay]") {
    SECTION("the plugin reports the error with plan_ready") {
        helix::ScopedEnv fail{"HELIX_MOCK_PLR_FAIL", "plan_background"};
        open();
        REQUIRE(run_past(PlrWizardStep::Offer));
        CHECK(wizard_step() == PlrWizardStep::Failed);
        CHECK(subject_text("plr_wizard_error").find("multi_material") != std::string::npos);
    }
    SECTION("the plan stays pending after plan_ready") {
        helix::ScopedEnv fail{"HELIX_MOCK_PLR_FAIL", "plan_loop"};
        open();
        REQUIRE(run_past(PlrWizardStep::Offer));
        CHECK(wizard_step() == PlrWizardStep::Failed);
        CHECK(client.count(helix::kPlrPlanRpc) == 2);
    }
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR prompt: a gcode resume counts as started on this screen",
                 "[plr][prompt][external_nozzle]") {
    helix::PlrRecoveryPlan plan;
    plan.resume_gcode = "RESUME_INTERRUPTED";
    REQUIRE(plan.resume_allowed());
    // Its job lands in history without this screen's own start call: the ledger knows it.
    CHECK_FALSE(helix::screen_start_ledger().withdraw_any());
    helix::ui::run_plr_resume(&api, plan);
    settle();
    CHECK(helix::screen_start_ledger().claim("part.gcode"));
}

TEST_CASE_METHOD(PlrWizardFixture,
                 "PLR prompt: Discard on a plugin plan clears the plugin snapshot",
                 "[plr][wizard_overlay][prompt]") {
    const helix::PlrRecoveryPlan plan =
        helix::plr_build_plan(helix::PlrBackendType::GENERIC, "part.gcode", {});
    REQUIRE(client.impl().mock_plr_interrupted());
    helix::ui::run_plr_discard(&api, plan);
    settle();
    CHECK(client.count(helix::kPlrDiscardRpc) == 1);
    CHECK_FALSE(client.impl().mock_plr_interrupted());
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR: the first-run tour waits for the resume offer and wizard",
                 "[plr][wizard_overlay][prompt][tour]") {
    auto* cfg = helix::Config::get_instance();
    cfg->set<bool>("/tour/completed", false);
    cfg->set<int>("/tour/last_seen_version", 0);
    cfg->set<bool>("/wizard_completed", true);
    lv_subject_set_int(&get_home_edit_mode_subject(), 0);
    auto& tour = helix::tour::FirstRunTour::instance();
    tour.set_printer_ready(true);
    REQUIRE_FALSE(tour.is_running());
    // The gate is open with nothing over Home, so a closed gate below is the cover's doing.
    REQUIRE(helix::tour::FirstRunTour::should_auto_start());

    const helix::PlrRecoveryPlan plan =
        helix::plr_build_plan(helix::PlrBackendType::GENERIC, "part.gcode", {});
    helix::ui::show_plr_recovery_prompt(&api, plan);
    settle();
    lv_obj_t* offer = ModalStack::instance().top_dialog();
    REQUIRE(offer != nullptr);
    CHECK_FALSE(helix::tour::FirstRunTour::should_auto_start());
    tour.maybe_start();
    settle();
    CHECK_FALSE(tour.is_running());

    // Resume: the offer closes and the wizard covers Home instead.
    Modal::hide(offer);
    helix::ui::run_plr_resume(&api, plan);
    settle();
    REQUIRE(ModalStack::instance().empty());
    REQUIRE(wizard_step() == PlrWizardStep::Checks);
    CHECK_FALSE(helix::tour::FirstRunTour::should_auto_start());
    tour.maybe_start();
    settle();
    CHECK_FALSE(tour.is_running());

    NavigationManager::instance().go_back();
    settle();
    CHECK(helix::tour::FirstRunTour::should_auto_start());
    tour.maybe_start();
    settle();
    CHECK(tour.is_running());
    tour.skip();
}

namespace {

/// The plugin's helix:plr_status push, carrying a status that offers a resume.
json offering_status_push() {
    const json status = {{"backend", "generic"},
                         {"tier", 2},
                         {"snapshot", {{"filename", "3DBenchy.gcode"}}},
                         {"offer", {{"available", true}, {"blocked_by", json::array()}}}};
    return json{
        {"jsonrpc", "2.0"}, {"method", helix::kPlrStatusNotify}, {"params", json::array({status})}};
}

/// The offer controller's view of a connected printer whose plugin has a ready
/// plr feature, on this fixture's API.
struct OfferControllerScope {
    explicit OfferControllerScope(MoonrakerAPIMock& api) {
        set_moonraker_api(&api);
        auto& plugin = get_printer_state().plugin_status_state();
        helix::PluginFeatureEntry entry;
        entry.version = helix::kPlrFeatureMinVersion;
        entry.available = true;
        entry.enabled = true;
        plugin.set_features({{helix::kPlrFeatureName, entry}});
        plugin.set_installed(true);
    }
    ~OfferControllerScope() {
        auto& plugin = get_printer_state().plugin_status_state();
        plugin.set_features({});
        plugin.set_installed(false);
        set_moonraker_api(nullptr);
    }
};

} // namespace

TEST_CASE_METHOD(PlrWizardFixture, "PLR offer: a pushed plugin status that offers shows the prompt",
                 "[plr][prompt][generic]") {
    OfferControllerScope scope{api};
    // The plugin has nothing to offer when the controller first asks.
    client.send_jsonrpc(
        helix::kPlrDiscardRpc, json::object(), [](const json&) {}, [](const MoonrakerError&) {});
    REQUIRE_FALSE(client.impl().mock_plr_interrupted());
    helix::ui::PlrOfferController controller;
    settle();
    REQUIRE(client.count(helix::kPlrStatusRpc) >= 1);
    REQUIRE_FALSE(PlrOfferControllerTestAccess::prompted(controller));

    client.dispatch_method_callback(helix::kPlrStatusNotify, offering_status_push());
    settle();
    CHECK(PlrOfferControllerTestAccess::prompted(controller));
    CHECK(ModalStack::instance().top_dialog() != nullptr);
}

TEST_CASE_METHOD(PlrWizardFixture, "PLR offer: a pushed status never prompts over the open wizard",
                 "[plr][prompt][generic]") {
    OfferControllerScope scope{api};
    open();
    REQUIRE(wizard_step() == PlrWizardStep::Checks);
    REQUIRE(helix::ui::plr_wizard_open());

    // Both the controller's own ask and the push find a resume to offer.
    helix::ui::PlrOfferController controller;
    settle();
    client.dispatch_method_callback(helix::kPlrStatusNotify, offering_status_push());
    settle();
    CHECK_FALSE(PlrOfferControllerTestAccess::prompted(controller));
    CHECK(ModalStack::instance().empty());

    // With the wizard gone the same push offers, so the wizard is what held it.
    NavigationManager::instance().go_back();
    settle();
    REQUIRE_FALSE(helix::ui::plr_wizard_open());
    client.dispatch_method_callback(helix::kPlrStatusNotify, offering_status_push());
    settle();
    CHECK(PlrOfferControllerTestAccess::prompted(controller));
}

TEST_CASE_METHOD(PlrWizardFixture,
                 "PLR offer: a wizard torn down without a dismiss no longer holds the offer",
                 "[plr][prompt][generic]") {
    OfferControllerScope scope{api};
    open();
    REQUIRE(wizard_step() == PlrWizardStep::Checks);
    REQUIRE(helix::ui::plr_wizard_open());

    // Shutdown's teardown frees the wizard without running its dismiss path.
    StaticPanelRegistry::instance().destroy_all();
    settle();
    CHECK_FALSE(helix::ui::plr_wizard_open());

    helix::ui::PlrOfferController controller;
    settle();
    client.dispatch_method_callback(helix::kPlrStatusNotify, offering_status_push());
    settle();
    CHECK(PlrOfferControllerTestAccess::prompted(controller));
}

TEST_CASE("PLR wizard: every plugin progress step has words", "[plr][wizard_overlay]") {
    using helix::ui::plr_progress_step_text;
    for (const char* step : {"bed_wait", "chamber_wait", "nozzle_in_place", "nozzle_standby",
                             "lift", "home_xy", "position", "z_reference", "restore", "heat_nozzle",
                             "purge", "move_to_resume", "start"}) {
        INFO(step);
        CHECK(plr_progress_step_text(step) != nullptr);
    }
    CHECK(plr_progress_step_text("not_a_step") == nullptr);
}
