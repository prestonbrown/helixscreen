// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// compute_mesh_stats, and BedMeshState publishing the active mesh with no panel.

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/subject_notifications.h"
#include "app_globals.h"
#include "bed_mesh_state.h"
#include "bed_mesh_stats.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "printer_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using nlohmann::json;

namespace {

BedMeshProfile make_profile(std::vector<std::vector<float>> matrix, const char* name = "default") {
    BedMeshProfile p;
    p.name = name;
    p.probed_matrix = std::move(matrix);
    p.y_count = static_cast<int>(p.probed_matrix.size());
    p.x_count = p.probed_matrix.empty() ? 0 : static_cast<int>(p.probed_matrix[0].size());
    p.mesh_min[0] = 10.0f;
    p.mesh_min[1] = 20.0f;
    p.mesh_max[0] = 110.0f;
    p.mesh_max[1] = 220.0f;
    return p;
}

} // namespace

TEST_CASE("compute_mesh_stats: the mean of the probed points", "[bed_mesh][mesh_stats]") {
    const auto p = make_profile({{0.00f, 0.10f, 0.30f}, {-0.10f, 0.05f, 0.15f}});
    CHECK(compute_mesh_stats(p).mean_z == Catch::Approx(0.5f / 6.0f));
}

TEST_CASE("mean_normalized_matrix centers the matrix on zero", "[bed_mesh][mesh_stats]") {
    const auto p = make_profile({{0.0f, 0.2f}, {0.4f, 0.6f}});
    const auto n = mean_normalized_matrix(p, compute_mesh_stats(p));
    REQUIRE(n.size() == 2);
    CHECK(n[0][0] == Catch::Approx(-0.3f));
    CHECK(n[1][1] == Catch::Approx(0.3f));
}

namespace {

struct BedMeshStateFixture : public LVGLUITestFixture {
    BedMeshStateFixture()
        : mock(MoonrakerClientMock::PrinterType::VORON_24), mock_api(mock, state()) {
        BedMeshState::instance().deinit_subjects();
        BedMeshState::instance().init_subjects();
    }
    ~BedMeshStateFixture() override {
        BedMeshState::instance().deinit_subjects();
        mock.stop_temperature_simulation();
        mock.disconnect();
    }

    void drain() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    static std::string text(const char* name) {
        return lv_subject_get_string(lv_xml_get_subject(nullptr, name));
    }
    static int number(const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    }

    MoonrakerClientMock mock;
    MoonrakerAPI mock_api;
};

json mesh_frame(const json& matrix, const char* profile) {
    return {{"bed_mesh",
             {{"profile_name", profile},
              {"probed_matrix", matrix},
              {"mesh_min", {10.0, 20.0}},
              {"mesh_max", {110.0, 220.0}},
              {"profiles", {{"default", json::object()}, {"cold", json::object()}}}}}};
}

} // namespace

TEST_CASE_METHOD(BedMeshStateFixture, "BedMeshState publishes a mesh frame with no panel",
                 "[bed_mesh][mesh_stats]") {
    BedMeshState::instance().attach(&mock_api);
    CHECK(number("bed_mesh_available") == 0);
    const int version = number("bed_mesh_version");
    SubjectNotifications dimensions(lv_xml_get_subject(nullptr, "bed_mesh_dimensions"));

    mock.dispatch_status_update(mesh_frame(
        json::array({json::array({0.0, 0.1, 0.3}), json::array({-0.1, 0.05, 0.15})}), "adaptive"));
    drain();

    CHECK(number("bed_mesh_available") == 1);
    CHECK(text("bed_mesh_profile_name") == "adaptive");
    CHECK(text("bed_mesh_dimensions") == "3x2 points");
    CHECK(dimensions.count == 1);
    CHECK(text("bed_mesh_variance") == "0.400 mm");
    CHECK(text("bed_mesh_max_value") == "0.300 mm");
    CHECK(text("bed_mesh_min_value") == "-0.100 mm");
    CHECK(text("bed_mesh_max_coord") == "[110, 20]");
    CHECK(text("bed_mesh_min_coord") == "[10, 220]");
    CHECK(number("bed_mesh_profile_count") == 2);
    CHECK(number("bed_mesh_version") > version);
    CHECK(BedMeshState::instance().stats().range == Catch::Approx(0.4f));
}

TEST_CASE_METHOD(BedMeshStateFixture, "BedMeshState reads Klipper's [[]] as no mesh",
                 "[bed_mesh][mesh_stats]") {
    BedMeshState::instance().attach(&mock_api);
    mock.dispatch_status_update(mesh_frame(json::array({json::array({0.0, 0.2})}), "default"));
    drain();
    REQUIRE(number("bed_mesh_available") == 1);

    mock.dispatch_status_update(mesh_frame(json::array({json::array()}), "default"));
    drain();

    CHECK(number("bed_mesh_available") == 0);
    CHECK(text("bed_mesh_max_value") == "--");
    CHECK(text("bed_mesh_variance").empty());
    CHECK_FALSE(BedMeshState::instance().stats().loaded);
}

TEST_CASE_METHOD(BedMeshStateFixture, "BedMeshState stops following once detached",
                 "[bed_mesh][mesh_stats]") {
    BedMeshState::instance().attach(&mock_api);
    BedMeshState::instance().detach();
    mock.dispatch_status_update(mesh_frame(json::array({json::array({0.0, 0.2})}), "default"));
    drain();
    CHECK(number("bed_mesh_available") == 0);
}
