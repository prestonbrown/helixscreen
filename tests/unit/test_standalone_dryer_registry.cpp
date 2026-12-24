// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_standalone_dryer_registry.cpp
 * @brief The standalone-dryer registry: what it accepts, what it refuses at the last hop,
 *        how readings merge and how handles stay unique.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/notice_capture.h"
#include "../test_helpers/update_queue_test_access.h"
#include "ams_error.h"
#include "core/update_queue.h"
#include "standalone_dryer.h"

#include <algorithm>
#include <limits>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::standalone_dryer;

namespace {

DryerSpec vds_spec() {
    DryerSpec spec;
    spec.id = "vds";
    spec.name = "VDS";
    spec.limits = {45.0f, 85.0f, 60, 2880};
    spec.supports_keep_dry = true;
    spec.keep_dry_off_stops_cycle = true;
    spec.zones = {{"a", "Chamber A"}, {"b", "Chamber B"}};
    spec.drawing = "vds_drawing";
    return spec;
}

struct Calls {
    std::vector<std::string> starts;
    std::vector<std::string> stops;
    std::vector<std::string> keep_dry;
};

DryerControl recording_control(Calls& calls, bool with_keep_dry = true) {
    DryerControl c;
    c.start = [&calls](const std::string& zone, int temp, int minutes) {
        calls.starts.push_back(zone + ":" + std::to_string(temp) + ":" + std::to_string(minutes));
        return AmsErrorHelper::success();
    };
    c.stop = [&calls](const std::string& zone) {
        calls.stops.push_back(zone);
        return AmsErrorHelper::success();
    };
    if (with_keep_dry) {
        c.set_keep_dry = [&calls](const std::string& zone, bool on) {
            calls.keep_dry.push_back(zone + (on ? ":1" : ":0"));
            return AmsErrorHelper::success();
        };
    }
    return c;
}

class RegistryFixture : public LVGLTestFixture {
  public:
    RegistryFixture() {
        reg().init_subjects();
    }
    ~RegistryFixture() override {
        reg().remove_owner("t1");
        reg().remove_owner("t2");
        reg().deinit_subjects();
        process_lvgl(1); // the queued version bump must not outlive the test
    }
    static StandaloneDryerRegistry& reg() {
        return StandaloneDryerRegistry::instance();
    }
    /// Zone handles of dryer "vds" registered by @p owner, in zone order.
    static std::vector<int> handles() {
        std::vector<int> out;
        for (const auto& z : reg().environment_zones(-1)) {
            out.push_back(z.unit_index);
        }
        return out;
    }
};

} // namespace

TEST_CASE_METHOD(RegistryFixture, "One owner holds at most four dryers", "[standalone_dryer]") {
    Calls calls;
    for (int i = 0; i < 4; ++i) {
        DryerSpec s = vds_spec();
        s.id = "d" + std::to_string(i);
        REQUIRE(reg().add_dryer("t1", s, recording_control(calls)).empty());
    }
    DryerSpec fifth = vds_spec();
    fifth.id = "d4";
    CHECK_FALSE(reg().add_dryer("t1", fifth, recording_control(calls)).empty());
    CHECK(reg().add_dryer("t2", fifth, recording_control(calls)).empty());
}

TEST_CASE_METHOD(RegistryFixture, "Readings merge field by field", "[standalone_dryer]") {
    Calls calls;
    REQUIRE(reg().add_dryer("t1", vds_spec(), recording_control(calls)).empty());
    const int h = handles()[0];

    DryerReading r1;
    ZoneReading z1;
    z1.temperature_c = 41.5f;
    r1.zones.emplace_back("a", z1);
    REQUIRE(reg().update_dryer("t1", "vds", r1).empty());

    DryerReading r2;
    ZoneReading z2;
    z2.humidity_pct = 23.0f;
    r2.zones.emplace_back("a", z2);
    REQUIRE(reg().update_dryer("t1", "vds", r2).empty());

    auto zone = reg().environment_zones(h)[0];
    CHECK(zone.drawing == "vds_drawing");
    CHECK(zone.env.temperature_c == Catch::Approx(41.5f));
    CHECK(zone.env.humidity_pct == Catch::Approx(23.0f));
    CHECK(zone.env.has_humidity);

    DryerReading r3;
    ZoneReading z3;
    z3.temperature_c = std::numeric_limits<float>::quiet_NaN();
    r3.zones.emplace_back("a", z3);
    REQUIRE(reg().update_dryer("t1", "vds", r3).empty());
    zone = reg().environment_zones(h)[0];
    CHECK_FALSE(zone.env.has_temperature());
    CHECK(zone.env.has_humidity);
}

TEST_CASE_METHOD(RegistryFixture, "Dryer faults join each zone's own without replacing them",
                 "[standalone_dryer]") {
    Calls calls;
    REQUIRE(reg().add_dryer("t1", vds_spec(), recording_control(calls)).empty());
    const int h = handles()[0];
    const auto has = [&](HeaterFault f) {
        const auto faults = reg().get_dryer_info(h).faults;
        return std::find(faults.begin(), faults.end(), f) != faults.end();
    };

    DryerReading comm;
    comm.dryer_faults = std::vector<HeaterFault>{HeaterFault::CommsLoss};
    REQUIRE(reg().update_dryer("t1", "vds", comm).empty());

    DryerReading zone_fault;
    ZoneReading z;
    z.faults = std::vector<HeaterFault>{HeaterFault::SensorFault};
    zone_fault.zones.emplace_back("a", z);
    REQUIRE(reg().update_dryer("t1", "vds", zone_fault).empty());
    CHECK(has(HeaterFault::CommsLoss));
    CHECK(has(HeaterFault::SensorFault));
    CHECK(reg().get_dryer_info(h).start_blocked());

    // The dryer's fault reaches the other zone too.
    CHECK(reg().get_dryer_info(handles()[1]).faults ==
          std::vector<HeaterFault>{HeaterFault::CommsLoss});

    DryerReading clear;
    clear.dryer_faults = std::vector<HeaterFault>{};
    REQUIRE(reg().update_dryer("t1", "vds", clear).empty());
    CHECK_FALSE(has(HeaterFault::CommsLoss));
    CHECK(has(HeaterFault::SensorFault));
}

TEST_CASE_METHOD(RegistryFixture, "A reported limit narrows the declared one and never widens it",
                 "[standalone_dryer]") {
    Calls calls;
    REQUIRE(reg().add_dryer("t1", vds_spec(), recording_control(calls)).empty());
    const int h = handles()[0];

    DryerReading narrow;
    narrow.max_temp_c = 70.0f;
    REQUIRE(reg().update_dryer("t1", "vds", narrow).empty());
    CHECK(reg().get_dryer_info(h).clamp_temp(85.0f) == Catch::Approx(70.0f));
    CHECK_FALSE(reg().start_drying(75.0f, 480, -1, h).success());

    DryerReading wide;
    wide.max_temp_c = 100.0f;
    REQUIRE(reg().update_dryer("t1", "vds", wide).empty());
    CHECK(reg().get_dryer_info(h).clamp_temp(95.0f) == Catch::Approx(85.0f));

    // A limit below the declared minimum is dropped, not the reading that carries it.
    DryerReading impossible;
    impossible.max_temp_c = 40.0f;
    impossible.max_minutes = 10;
    ZoneReading z;
    z.temperature_c = 47.0f;
    impossible.zones.emplace_back("a", z);
    REQUIRE(reg().update_dryer("t1", "vds", impossible).empty());
    const DryerInfo info = reg().get_dryer_info(h);
    CHECK(info.max_temp_c == Catch::Approx(85.0f));
    CHECK(info.max_duration_min == 2880);
    CHECK(reg().environment_zones(h)[0].env.temperature_c == Catch::Approx(47.0f));
}

TEST_CASE_METHOD(RegistryFixture,
                 "Fractional limits and starts are offered and sent as whole degrees inside them",
                 "[standalone_dryer]") {
    Calls calls;
    DryerSpec spec = vds_spec();
    spec.limits.min_temp_c = 44.6f;
    REQUIRE(reg().add_dryer("t1", spec, recording_control(calls)).empty());
    const int h = handles()[0];
    CHECK(reg().get_dryer_info(h).min_temp_c == Catch::Approx(45.0f));

    CHECK_FALSE(reg().start_drying(std::nanf(""), 480, -1, h).success());
    CHECK_FALSE(reg().start_drying(INFINITY, 480, -1, h).success());
    CHECK_FALSE(reg().start_drying(44.0f, 480, -1, h).success());

    DryerReading narrow;
    narrow.max_temp_c = 69.5f;
    REQUIRE(reg().update_dryer("t1", "vds", narrow).empty());
    const DryerInfo info = reg().get_dryer_info(h);
    CHECK(info.max_temp_c == Catch::Approx(69.0f));
    CHECK_FALSE(reg().start_drying(69.5f, 480, -1, h).success()); // sent as 70
    CHECK_FALSE(reg().start_drying(70.0f, 480, -1, h).success());
    CHECK(calls.starts.empty());

    const float clamped = info.clamp_temp(69.5f);
    CHECK(clamped == Catch::Approx(69.0f));
    CHECK(reg().start_drying(clamped, 480, -1, h).success());
    REQUIRE(calls.starts.size() == 1);
    CHECK(calls.starts[0] == "a:69:480");
}

TEST_CASE_METHOD(RegistryFixture,
                 "A removed dryer that was drying is announced unless it comes back",
                 "[standalone_dryer]") {
    helix::test::ScopedNoticeCapture notices;
    const std::string message =
        "VDS is no longer connected. A cycle already running continues on the dryer.";
    Calls calls;

    const auto make_active = [&] {
        REQUIRE(reg().add_dryer("t1", vds_spec(), recording_control(calls)).empty());
        DryerReading r;
        ZoneReading z;
        z.active = true;
        r.zones.emplace_back("a", z);
        REQUIRE(reg().update_dryer("t1", "vds", r).empty());
    };

    SECTION("removed and registered again before the queue drains: no toast") {
        make_active();
        reg().remove_owner("t1");
        REQUIRE(reg().add_dryer("t1", vds_spec(), recording_control(calls)).empty());
        process_lvgl(20);
        CHECK(notices.count(message) == 0);
    }

    SECTION("removed and gone: one toast after the drain") {
        make_active();
        reg().remove_owner("t1");
        CHECK(notices.count(message) == 0);
        process_lvgl(20);
        CHECK(notices.count(message) == 1);
    }

    SECTION("a dropped announcement does not silence the next one") {
        make_active();
        reg().remove_owner("t1");
        // A printer switch discards what is queued.
        helix::ui::UpdateQueueTestAccess::discard_pending(helix::ui::UpdateQueue::instance());
        CHECK(notices.count(message) == 0);

        make_active();
        reg().remove_owner("t1");
        process_lvgl(20);
        CHECK(notices.count(message) == 1);
    }

    SECTION("an idle dryer leaves quietly") {
        REQUIRE(reg().add_dryer("t1", vds_spec(), recording_control(calls)).empty());
        reg().remove_dryer("t1", "vds");
        process_lvgl(20);
        CHECK(notices.count(message) == 0);
    }
}

TEST_CASE_METHOD(RegistryFixture, "Keep dry on is refused where a start is, off is not",
                 "[standalone_dryer]") {
    Calls calls;
    REQUIRE(reg().add_dryer("t1", vds_spec(), recording_control(calls)).empty());
    const int h = handles()[0];

    DryerReading fault;
    ZoneReading z;
    z.faults = std::vector<HeaterFault>{HeaterFault::SensorFault};
    fault.zones.emplace_back("a", z);
    REQUIRE(reg().update_dryer("t1", "vds", fault).empty());

    CHECK_FALSE(reg().set_keep_dry(h, true).success());
    CHECK(calls.keep_dry.empty());
    CHECK(reg().set_keep_dry(h, false).success());
    REQUIRE(calls.keep_dry.size() == 1);
    CHECK(calls.keep_dry[0] == "a:0");

    DryerReading offline;
    offline.offline = true;
    REQUIRE(reg().update_dryer("t1", "vds", offline).empty());
    CHECK_FALSE(reg().set_keep_dry(h, true).success());
    CHECK(calls.keep_dry.size() == 1);
    CHECK(reg().set_keep_dry(h, false).success());
    CHECK(calls.keep_dry.size() == 2);
}

TEST_CASE_METHOD(RegistryFixture, "A callback may remove its own dryer", "[standalone_dryer]") {
    Calls calls;
    DryerControl control = recording_control(calls);
    control.start = [](const std::string&, int, int) {
        StandaloneDryerRegistry::instance().remove_owner("t1");
        return AmsErrorHelper::success();
    };
    REQUIRE(reg().add_dryer("t1", vds_spec(), control).empty());
    const int h = handles()[0];
    CHECK(reg().start_drying(55.0f, 480, -1, h).success());
    CHECK(reg().empty());
}
