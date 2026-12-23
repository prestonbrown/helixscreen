// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_start_analysis_refresh.cpp
 * @brief The PRINT_START analysis follows the printer's current config.
 *
 * A reconnect (printer switch, Moonraker restart) or a Klipper restart (the
 * usual way an edited macro takes effect) must re-read the macro, and an
 * analysis already in flight when that happens must not be the one kept.
 * The manager's observers and the analysis result both go through the
 * UpdateQueue, one batch per drain, so a case can stop with a result in flight.
 */

#include "ui_panel_print_select.h"
#include "ui_print_preparation_manager.h"

#include "../fake_moonraker_client.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/moonraker_manager_test_access.h"
#include "../test_helpers/print_select_panel_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api_mock.h"
#include "moonraker_auth.h"
#include "moonraker_client_mock.h"
#include "moonraker_manager.h"
#include "print_start_collector.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ConnectionState;
using helix::KlippyState;
using helix::PrintStartOpCategory;
using helix::PrintStartPhase;
using helix::ui::PrintPreparationManager;
using helix::ui::UpdateQueue;

namespace {

std::string print_start_cfg(const char* body) {
    return std::string("[gcode_macro PRINT_START]\ngcode:\n") + body;
}

const char* kMeshMacro = "  G28\n  BED_MESH_CALIBRATE\n";
const char* kQglMacro = "  G28\n  QUAD_GANTRY_LEVEL\n";

class AnalysisRefreshFixture : public LVGLUITestFixture {
  public:
    MoonrakerClientMock client_;
    MoonrakerAPIMock api_{client_, state()};
    PrintPreparationManager manager_;

    AnalysisRefreshFixture() {
        state().init_subjects(false);
        client_.connect("ws://mock/websocket", []() {}, []() {});
        set_connection(ConnectionState::DISCONNECTED);
        serve_macro(kMeshMacro);
        manager_.set_dependencies(&api_, &state());
    }

    ~AnalysisRefreshFixture() override {
        settle();
        client_.disconnect();
    }

    void serve_macro(const char* body) {
        api_.set_config_files({{"printer.cfg", print_start_cfg(body)}});
    }

    /// Every analysis attempt loses the connection reading an included file.
    void fail_downloads() {
        api_.set_config_files({{"printer.cfg", "[include flaky.cfg]\n"}, {"flaky.cfg", ""}});
        api_.transfers_mock().set_config_file_error(
            "flaky.cfg", MoonrakerError::connection_lost("download_file"));
    }

    void set_connection(ConnectionState s) {
        state().network_state().set_printer_connection_state_internal(static_cast<int>(s), "");
    }

    void settle() {
        UpdateQueue::instance().drain_until_empty();
    }

    bool analysis_has(PrintStartOpCategory category) const {
        const auto& analysis = manager_.get_macro_analysis();
        return analysis.has_value() && analysis->has_operation(category);
    }
};

} // namespace

TEST_CASE_METHOD(AnalysisRefreshFixture,
                 "a reconnect or Klipper restart re-reads an edited PRINT_START",
                 "[print_preparation][print_start][1233]") {
    const bool klipper_restart = GENERATE(false, true);
    CAPTURE(klipper_restart);
    state().set_klippy_state_sync(KlippyState::READY);
    set_connection(ConnectionState::CONNECTED);
    settle();
    REQUIRE(manager_.has_macro_analysis());
    REQUIRE(analysis_has(PrintStartOpCategory::BED_MESH));
    REQUIRE_FALSE(analysis_has(PrintStartOpCategory::QGL));

    serve_macro(kQglMacro);
    if (klipper_restart) {
        state().set_klippy_state_sync(KlippyState::SHUTDOWN);
        state().set_klippy_state_sync(KlippyState::READY);
    } else {
        set_connection(ConnectionState::DISCONNECTED);
        set_connection(ConnectionState::CONNECTED);
    }
    settle();

    CHECK(analysis_has(PrintStartOpCategory::QGL));
    CHECK_FALSE(analysis_has(PrintStartOpCategory::BED_MESH));
}

TEST_CASE_METHOD(AnalysisRefreshFixture,
                 "a reconnect during an analysis keeps the newer macro, not the one in flight",
                 "[print_preparation][print_start][1233]") {
    set_connection(ConnectionState::CONNECTED);
    // One batch: the observer starts the analysis, its result is still queued.
    UpdateQueue::instance().drain();
    REQUIRE(manager_.is_macro_analysis_in_progress());

    serve_macro(kQglMacro);
    set_connection(ConnectionState::DISCONNECTED);
    set_connection(ConnectionState::CONNECTED);
    settle();

    CHECK_FALSE(manager_.is_macro_analysis_in_progress());
    CHECK(analysis_has(PrintStartOpCategory::QGL));
    CHECK_FALSE(analysis_has(PrintStartOpCategory::BED_MESH));
}

TEST_CASE_METHOD(AnalysisRefreshFixture, "re-wiring dependencies reuses the analysis it has",
                 "[print_preparation][print_start][1233]") {
    set_connection(ConnectionState::CONNECTED);
    settle();
    REQUIRE(analysis_has(PrintStartOpCategory::BED_MESH));

    // The detail view re-wires on every widget-tree rebuild; that is not a
    // reconnect and must not refetch.
    serve_macro(kQglMacro);
    manager_.set_dependencies(&api_, &state());
    settle();

    CHECK(analysis_has(PrintStartOpCategory::BED_MESH));
    CHECK_FALSE(manager_.is_macro_analysis_in_progress());
}

TEST_CASE_METHOD(AnalysisRefreshFixture, "print select analyzes PRINT_START before any file opens",
                 "[print_preparation][print_start][print_select][1233]") {
    auto panel = std::make_unique<PrintSelectPanel>(state(), &api_);
    panel->init_subjects();
    auto* root =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "print_select_panel", nullptr));
    REQUIRE(root != nullptr);
    panel->setup(root, test_screen());

    set_connection(ConnectionState::CONNECTED);
    settle();

    REQUIRE_FALSE(PrintSelectPanelTestAccess::detail_view_built(*panel));
    auto* prep = PrintSelectPanelTestAccess::prep_manager(*panel);
    REQUIRE(prep != nullptr);
    CHECK(prep->has_macro_analysis());
    CHECK(prep->get_macro_analysis()->has_operation(PrintStartOpCategory::BED_MESH));

    settle();
    lv_obj_delete(root);
    settle();
    panel.reset();
    settle();
}

namespace {

/// The app's MoonrakerManager with a print start collector, installed as the
/// global the manager hands its analysis to.
struct CollectorScope {
    MoonrakerManager moonraker;

    CollectorScope() {
        helix::MoonrakerManagerTestAccess::install_client(
            moonraker, std::make_unique<helix::test::FakeMoonrakerClient>());
        moonraker.init_print_start_collector();
        set_moonraker_manager(&moonraker);
    }
    ~CollectorScope() {
        set_moonraker_manager(nullptr);
    }

    std::vector<PrintStartPhase> expected_order() {
        auto collector = moonraker.print_start_collector();
        REQUIRE(collector);
        return collector->checklist_input().expected_order;
    }
};

const std::vector<PrintStartPhase> kMeshOrder{PrintStartPhase::HOMING, PrintStartPhase::BED_MESH};

} // namespace

TEST_CASE_METHOD(AnalysisRefreshFixture,
                 "a cached analysis reaches a collector rebuilt after it ran",
                 "[print_preparation][print_start][collector]") {
    CollectorScope scope;
    set_connection(ConnectionState::CONNECTED);
    settle();
    REQUIRE(manager_.has_macro_analysis());
    REQUIRE(scope.expected_order() == kMeshOrder);

    scope.moonraker.init_print_start_collector();
    REQUIRE(scope.expected_order().empty());

    manager_.analyze_print_start_macro();
    settle();

    CHECK_FALSE(manager_.is_macro_analysis_in_progress());
    CHECK(scope.expected_order() == kMeshOrder);
}

TEST_CASE_METHOD(AnalysisRefreshFixture,
                 "an analysis that fails every attempt leaves the collector no step order",
                 "[print_preparation][print_start][collector]") {
    CollectorScope scope;
    helix::PrintStartAnalysis stale;
    stale.found = true;
    stale.operations.push_back({"QUAD_GANTRY_LEVEL", helix::OperationCategory::QGL});
    scope.moonraker.print_start_collector()->set_macro_analysis(stale);
    REQUIRE_FALSE(scope.expected_order().empty());

    // printer.cfg is listed but every download of it loses the connection.
    api_.transfers_mock().set_config_file_error("printer.cfg",
                                                MoonrakerError::connection_lost("download_file"));
    set_connection(ConnectionState::CONNECTED);
    // The retries wait out 1s and 2s timers.
    REQUIRE(advance_until(
        [this]() {
            return !manager_.is_macro_analysis_in_progress() &&
                   manager_.get_macro_analysis().has_value();
        },
        10000, 50));
    REQUIRE_FALSE(manager_.get_macro_analysis()->found);

    CHECK(scope.expected_order().empty());
}

TEST_CASE_METHOD(AnalysisRefreshFixture, "a lost connection is retried, and the retry lands",
                 "[print_preparation][print_start][retry]") {
    fail_downloads();
    int landed = 0;
    manager_.set_macro_analysis_callback([&](const helix::PrintStartAnalysis&) { ++landed; });
    set_connection(ConnectionState::CONNECTED);
    settle();
    REQUIRE(manager_.is_macro_analysis_in_progress()); // the 1s retry is waiting

    serve_macro(kMeshMacro);
    REQUIRE(advance_until([&]() { return landed > 0; }, 10000, 50));

    CHECK(landed == 1);
    CHECK_FALSE(manager_.is_macro_analysis_in_progress());
    CHECK(analysis_has(PrintStartOpCategory::BED_MESH));
}

TEST_CASE_METHOD(AnalysisRefreshFixture,
                 "a failed analysis is reported unless the login was refused, and runs again on "
                 "reconnect",
                 "[print_preparation][print_start][retry][api-key][1233]") {
    const bool refused = GENERATE(false, true);
    CAPTURE(refused);
    if (refused) {
        helix::moonraker_auth::set_credential({"printer.lan", 7125, ""});
        helix::moonraker_auth::mark_unauthorized();
        REQUIRE(helix::moonraker_auth::unauthorized());
    }
    std::vector<std::string> errors;
    helix::ui::set_test_notification_event_hook([&](const helix::ui::NotificationEvent& e) {
        if (e.severity == ToastSeverity::ERROR) {
            errors.push_back(e.message);
        }
    });

    fail_downloads();
    set_connection(ConnectionState::CONNECTED);
    const bool finished = advance_until(
        [this]() {
            return !manager_.is_macro_analysis_in_progress() &&
                   manager_.get_macro_analysis().has_value();
        },
        10000, 50);
    helix::ui::set_test_notification_event_hook(nullptr);
    helix::moonraker_auth::set_credential({});

    REQUIRE(finished);
    REQUIRE_FALSE(manager_.get_macro_analysis()->found);
    const auto& asked = api_.transfers_mock().config_downloads();
    CHECK(std::count(asked.begin(), asked.end(), "flaky.cfg") == 3);
    if (refused) {
        CHECK(errors.empty());
    } else {
        CHECK(errors == std::vector<std::string>{"Could not analyze PRINT_START macro. Some print "
                                                 "options may be unavailable."});
    }

    serve_macro(kMeshMacro);
    set_connection(ConnectionState::DISCONNECTED);
    set_connection(ConnectionState::CONNECTED);
    settle();
    CHECK(analysis_has(PrintStartOpCategory::BED_MESH));
    CHECK_FALSE(manager_.is_macro_analysis_in_progress());
}

TEST_CASE_METHOD(AnalysisRefreshFixture, "an analysis the printer refuses for good is not retried",
                 "[print_preparation][print_start][2061]") {
    MoonrakerError unauthorized;
    unauthorized.type = MoonrakerErrorType::PERMISSION_DENIED;
    unauthorized.code = 401;
    unauthorized.message = "HTTP 401: Unauthorized";
    api_.transfers_mock().set_config_file_error("printer.cfg", unauthorized);

    set_connection(ConnectionState::CONNECTED);
    settle();

    // A retry would still be waiting out its 1s timer.
    CHECK_FALSE(manager_.is_macro_analysis_in_progress());
    REQUIRE(manager_.get_macro_analysis().has_value());
    CHECK_FALSE(manager_.get_macro_analysis()->found);
    const auto& asked = api_.transfers_mock().config_downloads();
    CHECK(std::count(asked.begin(), asked.end(), "printer.cfg") == 1);
}

TEST_CASE_METHOD(AnalysisRefreshFixture, "the first layer completes an active pre-print",
                 "[print_preparation][print_start][collector]") {
    CollectorScope scope;
    auto collector = scope.moonraker.print_start_collector();
    REQUIRE(collector);
    collector->start();
    REQUIRE(collector->is_active());
    for (const int layer : {0, 1}) {
        get_printer_state().update_from_status(
            {{"print_stats", {{"state", "printing"}, {"info", {{"current_layer", layer}}}}}});
        settle();
    }
    CHECK_FALSE(collector->is_active());
}
