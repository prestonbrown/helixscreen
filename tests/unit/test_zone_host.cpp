// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_zone_host.cpp
 * @brief Zone hosts: every host's zones in one list, each zone answered by its own host.
 */

#include "../lvgl_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "standalone_dryer.h"
#include "zone_host.h"

#include <algorithm>
#include <memory>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::standalone_dryer;

namespace {

DryerSpec vds_spec() {
    DryerSpec spec;
    spec.id = "vds";
    spec.name = "VDS";
    spec.limits = {45.0f, 85.0f, 60, 2880};
    spec.zones = {{"a", "Chamber A"}, {"b", "Chamber B"}};
    return spec;
}

DryerControl noop_control() {
    DryerControl c;
    c.start = [](const std::string&, float, int) { return AmsErrorHelper::success(); };
    c.stop = [](const std::string&) { return AmsErrorHelper::success(); };
    return c;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "A standalone dryer is listed with no filament system",
                 "[zone_host]") {
    auto& reg = StandaloneDryerRegistry::instance();
    AmsState::instance().set_backend(nullptr);
    REQUIRE(reg.add_dryer("t1", vds_spec(), noop_control()).empty());

    CHECK(zone_host(printer::ZoneHostKind::FilamentSystem) == nullptr);
    CHECK(zone_host(printer::ZoneHostKind::Standalone) != nullptr);

    const auto zones = all_environment_zones();
    REQUIRE(zones.size() == 2);
    CHECK(zones[0].host == printer::ZoneHostKind::Standalone);
    CHECK(zones[0].id == "sd/t1/vds/a");
    CHECK(zone_host_of(zones[0]) == &reg);
    CHECK(zone_dryer_info(zones[1]).supported);

    reg.remove_owner("t1");
    process_lvgl(1);
    CHECK_FALSE(zone_dryer_info(zones[1]).supported);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "The filament system's zones come first and are answered by its own host",
                 "[zone_host]") {
    auto& reg = StandaloneDryerRegistry::instance();
    AmsState::instance().deinit_subjects();
    auto backend = std::make_unique<AmsBackendMock>(6);
    backend->set_unit_layout({4, 2});
    backend->set_environment_mode("capped");
    REQUIRE(backend->start().success());
    AmsBackendMock* raw = backend.get();
    AmsState::instance().set_backend(std::move(backend));
    REQUIRE(reg.add_dryer("t1", vds_spec(), noop_control()).empty());

    const auto ams_zones = raw->get_environment_zones(-1);
    const auto zones = all_environment_zones();
    REQUIRE(zones.size() == ams_zones.size() + 2);
    for (size_t i = 0; i < ams_zones.size(); ++i) {
        CHECK(zones[i].host == printer::ZoneHostKind::FilamentSystem);
        CHECK(zones[i].id == ams_zones[i].id);
    }
    const auto& ams = zones.front();
    const auto& vds_a = zones[ams_zones.size()];
    const auto& vds_b = zones[ams_zones.size() + 1];
    CHECK(zone_host_of(ams) != zone_host_of(vds_a));
    CHECK(zone_host_of(ams) == zone_host(printer::ZoneHostKind::FilamentSystem));

    CHECK(same_device(vds_a, vds_b));
    CHECK_FALSE(same_device(vds_a, ams));

    // A handle that equals an AMS unit number is still another device.
    printer::EnvironmentZone collide = vds_a;
    collide.unit_index = ams.unit_index;
    CHECK_FALSE(same_device(collide, ams));

    reg.remove_owner("t1");
    process_lvgl(1);
    AmsState::instance().set_backend(nullptr);
}
