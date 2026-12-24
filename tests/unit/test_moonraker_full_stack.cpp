// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/moonraker_api.h"
#include "../../include/moonraker_api_mock.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../mocks/mock_printer_state.h"
#include "../test_helpers/printer_state_test_access.h"
#include "core/update_queue.h"
#include "printer_discovery.h"

#include <algorithm>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

/// Mock client, mock API and PrinterState sharing one MockPrinterState
class FullStackTestFixture : public LVGLTestFixture {
  public:
    FullStackTestFixture()
        : client_(MoonrakerClientMock::PrinterType::VORON_24,
                  1000.0) // 1000x speedup for fast tests
    {
        shared_state_ = std::make_shared<MockPrinterState>();

        client_.set_mock_state(shared_state_);

        printer_state_.init_subjects(false);
        // execute_gcode() halted gate would otherwise reject all G-code: subjects
        // initialize to SHUTDOWN until production code observes a real state update.
        printer_state_.set_klippy_state_sync(helix::KlippyState::READY);

        api_ = std::make_unique<MoonrakerAPIMock>(client_, printer_state_);
        api_->set_mock_state(shared_state_);

        // Connect mock client (required for discovery)
        client_.connect("ws://mock/websocket", []() {}, []() {});

        // Run discovery, then hand the hardware to the API as Application does
        client_.discover_printer(
            [this]() { helix::writable_hardware(*api_) = client_.hardware(); });
    }

    ~FullStackTestFixture() {
        // Drain while printer_state_ is still alive — discover_printer() in the
        // ctor leaves PrinterCapabilitiesState's deferred setters queued (#1166).
        // Draining runs the configfile sensor pass, whose manager publish() queues
        // one more refresh; drain_until_empty() runs that follow-up pass too.
        helix::ui::UpdateQueue::instance().drain_until_empty();

        client_.stop_temperature_simulation();
        client_.disconnect();
        api_.reset();
    }

  protected:
    std::shared_ptr<MockPrinterState> shared_state_;
    MoonrakerClientMock client_;
    PrinterState printer_state_;
    std::unique_ptr<MoonrakerAPIMock> api_;
};

TEST_CASE_METHOD(FullStackTestFixture, "Full stack: Bed mesh access through API",
                 "[connection][integration][bedmesh]") {
    // MoonrakerAPI's constructor points the client's bed-mesh callback at
    // MoonrakerAdvancedAPI::update_bed_mesh(), so pushing a `bed_mesh` status object
    // through the client is the path a live printer's subscription takes.
    // The object is a Snapmaker U1's after a restart (#2440): a loaded 13x13 mesh beside
    // the flat placeholder its config stores, and a `progress` key of its own.
    std::vector<std::vector<double>> probed(13, std::vector<double>(13, 0.0));
    probed[0][0] = -0.330833;
    probed[7][12] = 0.190833;
    const json placeholder = std::vector<std::vector<double>>(5, std::vector<double>(5, 12.0));
    const json bed_mesh_status = {
        {"profile_name", "default"},
        {"probed_matrix", probed},
        {"mesh_matrix", std::vector<std::vector<double>>(37, std::vector<double>(37, 0.0))},
        {"mesh_min", json::array({3.0, 3.0})},
        {"mesh_max", json::array({267.0, 267.0})},
        {"profiles", {{"default", {{"points", placeholder}}}, {"adaptive", json::object()}}},
        {"progress", {{"current_point", nullptr}, {"probe_state", "idle"}}},
    };

    // The initial status of connect() carries a mesh already
    REQUIRE(api_->advanced().has_bed_mesh());

    client_.parse_bed_mesh(bed_mesh_status);

    const BedMeshProfile* mesh = api_->advanced().get_active_bed_mesh();
    REQUIRE(mesh != nullptr);
    REQUIRE(mesh->name == "default");
    REQUIRE(mesh->y_count == 13);
    REQUIRE(mesh->x_count == 13);
    REQUIRE(mesh->probed_matrix[7][12] == Catch::Approx(0.190833f));
    REQUIRE(mesh->mesh_min[0] == Catch::Approx(3.0f));
    REQUIRE(mesh->mesh_max[1] == Catch::Approx(267.0f));
    // The profile list reads the loaded mesh, not the placeholder.
    REQUIRE(api_->advanced().get_bed_mesh_profile("default") == mesh);

    std::vector<std::string> profiles = api_->advanced().get_bed_mesh_profiles();
    std::sort(profiles.begin(), profiles.end());
    REQUIRE(profiles == std::vector<std::string>{"adaptive", "default"});
}

TEST_CASE_METHOD(FullStackTestFixture, "Full stack: bed mesh matrices skip non-numeric cells",
                 "[connection][integration][bedmesh]") {
    // Rows that are not arrays, cells that are not numbers and rows left empty are
    // dropped from both the active matrix and each stored profile's matrix.
    const json status = {
        {"probed_matrix", json::array({json::array({0.5, nullptr, 0.25}), "junk",
                                       json::array({"a", nullptr}), json::array({1.0})})},
        {"profiles",
         {{"stored",
           {{"points", json::array({json::array({0.1, "x", 0.2}), 7, json::array()})},
            {"mesh_params",
             {{"min_x", 1.0},
              {"min_y", 2.0},
              {"max_x", 3.0},
              {"max_y", 4.0},
              {"x_count", 2},
              {"y_count", 1}}}}},
          {"empty", {{"points", json::array({json::array({"n"})})}}},
          {"notobject", 5}}},
    };

    api_->advanced().update_bed_mesh(status);

    const BedMeshProfile* active = api_->advanced().get_active_bed_mesh();
    REQUIRE(active != nullptr);
    REQUIRE(active->probed_matrix.size() == 2);
    REQUIRE(active->probed_matrix[0] == std::vector<float>{0.5f, 0.25f});
    REQUIRE(active->probed_matrix[1] == std::vector<float>{1.0f});
    REQUIRE(active->y_count == 2);
    REQUIRE(active->x_count == 2);

    auto names = api_->advanced().get_bed_mesh_profiles();
    std::sort(names.begin(), names.end());
    REQUIRE(names == std::vector<std::string>{"empty", "notobject", "stored"});

    const BedMeshProfile* stored = api_->advanced().get_bed_mesh_profile("stored");
    REQUIRE(stored != nullptr);
    REQUIRE(stored->probed_matrix.size() == 1);
    REQUIRE(stored->probed_matrix[0] == std::vector<float>{0.1f, 0.2f});
    REQUIRE(stored->mesh_min[0] == Catch::Approx(1.0f));
    REQUIRE(stored->mesh_max[1] == Catch::Approx(4.0f));
    REQUIRE(stored->x_count == 2);
    REQUIRE(stored->y_count == 1);
    REQUIRE(api_->advanced().get_bed_mesh_profile("empty") == nullptr);
    REQUIRE(api_->advanced().get_bed_mesh_profile("notobject") == nullptr);
}
