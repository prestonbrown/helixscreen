// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_HAS_PLUGINS

#include "../test_fixtures.h"
#include "../test_helpers/plugin_host_test_support.h"
#include "plugin_host.h"
#include "standalone_dryer.h"

#include "../catch_amalgamated.hpp"

using namespace helix::plugin;
using namespace helix::plugin::test;
namespace sd = helix::standalone_dryer;

namespace {

/// The process-wide registry, with its subjects up for the case.
class DemoDryerFx : public XMLTestFixture {
  public:
    DemoDryerFx() {
        sd::StandaloneDryerRegistry::instance().init_subjects();
    }
    ~DemoDryerFx() override {
        sd::StandaloneDryerRegistry::instance().remove_owner(sd::plugin_owner("demo-dryer"));
        sd::StandaloneDryerRegistry::instance().deinit_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(DemoDryerFx, "demo-dryer registers one dryer, drives it and leaves on unload",
                 "[plugin][demo_dryer]") {
    auto& registry = sd::StandaloneDryerRegistry::instance();
    REQUIRE(registry.empty());

    HostRig rig(enabled("demo-dryer", {}), size_t(64) << 20, 1, &registry);
    rig.host->load_from("examples/plugins");
    REQUIRE(rig.info("demo-dryer"));
    REQUIRE(rig.info("demo-dryer")->status == PluginStatus::Loaded);

    auto zones = registry.environment_zones();
    REQUIRE(zones.size() == 1);
    CHECK(zones[0].device_label == "Demo Dryer");
    CHECK(zones[0].source_note == "Plugin: Demo Dryer");
    CHECK(zones[0].dryer.supported);
    CHECK_FALSE(zones[0].dryer.active);
    const int handle = zones[0].unit_index;

    CHECK(registry.start_drying(55.0f, 120, -1, handle).success());
    drain();
    process_lvgl(100);
    zones = registry.environment_zones();
    REQUIRE(zones.size() == 1);
    CHECK(zones[0].dryer.active);
    CHECK(zones[0].dryer.target_temp_c == 55.0f);
    CHECK(zones[0].dryer.remaining_min == 120);

    CHECK(registry.stop_drying(handle).success());
    drain();
    process_lvgl(100);
    CHECK_FALSE(registry.environment_zones()[0].dryer.active);

    rig.host->disable("demo-dryer");
    CHECK(registry.environment_zones().empty());
}

#endif // HELIX_HAS_PLUGINS
