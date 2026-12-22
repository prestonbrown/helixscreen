// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../helix_test_fixture.h"
#include "../test_helpers/performance_state_test_access.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "moonraker_performance_source.h"
#include "performance_state.h"

#include <chrono>
#include <lvgl.h>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::perf::PerformanceState;
using helix::perf::PerformanceStateTestAccess;
using helix::ui::UpdateQueue;

namespace {

class PerfStateFixture : public HelixTestFixture {
  public:
    PerfStateFixture() {
        PerformanceState::instance().init_subjects();
    }
    ~PerfStateFixture() override {
        PerformanceState::instance().deinit_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(PerfStateFixture, "PerformanceState publishes a sample, then clears its flags",
                 "[performance]") {
    using helix::perf::PerfSample;
    auto& ps = PerformanceState::instance();
    const auto num = [](const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    };
    const auto text = [](const char* name) {
        return std::string(lv_subject_get_string(lv_xml_get_subject(nullptr, name)));
    };
    const char* flags[] = {"perf_host_cpu_pct_present", "perf_host_mem_present",
                           "perf_host_cpu_temp_present", "perf_host_disk_present"};
    CHECK(num("perf_host_disk_present") == 0);

    PerfSample s;
    s.host_cpu_pct = 37.4f;
    s.host_cpu_temp_c = 61.4f;
    s.host_mem_free_mb = 812;
    s.host_mem_pct_used = 41.0f;
    s.host_throttle_bits = 0;
    s.host_disk_total_mb = 30000;
    s.host_disk_free_mb = 18841;
    PerformanceStateTestAccess::apply_sample(ps, s);
    UpdateQueue::instance().drain();

    CHECK(num("perf_available") == 1);
    CHECK(num("perf_host_cpu_pct") == 37);
    CHECK(num("perf_host_cpu_temp_c10") == 614);
    CHECK(num("perf_host_mem_free_mb") == 812);
    CHECK(num("perf_host_mem_pct_used") == 41);
    CHECK(num("perf_host_disk_free_mb") == 18841);
    for (const char* flag : flags) {
        CAPTURE(flag);
        CHECK(num(flag) == 1);
    }
    CHECK(text("perf_host_cpu_pct_text") == "37% \xc2\xb7 61.4\xc2\xb0"
                                            "C");
    CHECK(text("perf_host_mem_free_text") == "812 MB free");
    CHECK(text("perf_host_disk_free_text") == "18.4 GB free");
    CHECK(text("perf_about_summary") == "37% CPU");

    s.host_disk_free_mb = 420;
    helix::perf::McuStat m;
    m.name = "mcu";
    m.load = 0.14f;
    s.mcus.push_back(m);
    PerformanceStateTestAccess::apply_sample(ps, s);
    UpdateQueue::instance().drain();
    CHECK(text("perf_host_disk_free_text") == "420 MB free");
    CHECK(text("perf_about_summary") == "37% CPU \xc2\xb7 14% MCU");

    PerformanceStateTestAccess::apply_sample(ps, PerfSample{});
    UpdateQueue::instance().drain();
    for (const char* flag : flags) {
        CAPTURE(flag);
        CHECK(num(flag) == 0);
    }
}

TEST_CASE_METHOD(PerfStateFixture, "PerformanceState ring buffer fills then rolls",
                 "[performance]") {
    using helix::perf::PerfSample;
    auto& ps = PerformanceState::instance();

    for (int i = 0; i < 75; ++i) {
        PerfSample s;
        s.host_cpu_pct = static_cast<float>(i);
        PerformanceStateTestAccess::apply_sample(ps, s);
    }
    UpdateQueue::instance().drain();

    auto hist = ps.read_history("host_cpu_pct");
    REQUIRE(hist.size() == 60);
    REQUIRE(hist.front() == Catch::Approx(15.0f)); // oldest kept = i=15
    REQUIRE(hist.back() == Catch::Approx(74.0f));  // newest = i=74
}

TEST_CASE_METHOD(PerfStateFixture, "PerformanceState keeps one set of subjects per MCU",
                 "[performance]") {
    using helix::perf::McuStat;
    using helix::perf::PerfSample;
    auto& ps = PerformanceState::instance();
    const auto find = [](const char* name) { return lv_xml_get_subject(nullptr, name); };

    PerfSample s;
    McuStat a;
    a.name = "mcu";
    a.load = 0.14f;
    a.retransmits = 0;
    McuStat b;
    b.name = "mcu sb";
    b.load = 0.22f;
    b.retransmits = 14;
    s.mcus = {a, b};
    PerformanceStateTestAccess::apply_sample(ps, s);
    UpdateQueue::instance().drain();

    lv_subject_t* load = find("perf_mcu_mcu_load_pct");
    lv_subject_t* sb_text = find("perf_mcu_mcu_sb_text");
    REQUIRE(load != nullptr);
    REQUIRE(sb_text != nullptr);
    CHECK(lv_subject_get_int(load) == 14);
    CHECK(lv_subject_get_int(find("perf_mcu_mcu_sb_retrans")) == 14);
    CHECK(std::string(lv_subject_get_string(find("perf_mcu_names"))) == "mcu,mcu sb");
    CHECK(std::string(lv_subject_get_string(find("perf_mcu_mcu_text"))) == "14%");
    CHECK(std::string(lv_subject_get_string(sb_text)) == "22% \xc2\xb7 14 retx");

    // A bound label redraws only on a notification, so a new reading must send one.
    int notes = 0;
    ObserverGuard guard = helix::ui::observe<const char*>(
        sb_text, &notes, [](int* n, const char*) { ++*n; }, subject_never_freed(),
        helix::ui::Dispatch::Immediate);
    notes = 0;
    s.mcus[0].load = 0.30f;
    s.mcus[1].load = 0.5f;
    PerformanceStateTestAccess::apply_sample(ps, s);
    UpdateQueue::instance().drain();
    CHECK(notes > 0);
    CHECK(find("perf_mcu_mcu_load_pct") == load);
    CHECK(lv_subject_get_int(load) == 30);
}

// The per-MCU subjects live only until deinit_subjects(), so their names must
// stop resolving with them: a lookup in between would hand out freed memory.
TEST_CASE_METHOD(PerfStateFixture, "PerformanceState deinit unregisters the per-MCU subject names",
                 "[performance]") {
    using helix::perf::McuStat;
    using helix::perf::PerfSample;
    auto& ps = PerformanceState::instance();

    PerfSample s;
    McuStat a;
    a.name = "toolhead";
    a.load = 0.50f;
    a.retransmits = 2;
    s.mcus = {a};
    PerformanceStateTestAccess::apply_sample(ps, s);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(lv_xml_get_subject(nullptr, "perf_mcu_toolhead_load_pct") != nullptr);
    REQUIRE(lv_xml_get_subject(nullptr, "perf_mcu_toolhead_retrans") != nullptr);
    REQUIRE(lv_xml_get_subject(nullptr, "perf_mcu_toolhead_present") != nullptr);
    REQUIRE(lv_xml_get_subject(nullptr, "perf_mcu_toolhead_text") != nullptr);

    ps.deinit_subjects();

    const bool gone = lv_xml_get_subject(nullptr, "perf_mcu_toolhead_load_pct") == nullptr &&
                      lv_xml_get_subject(nullptr, "perf_mcu_toolhead_retrans") == nullptr &&
                      lv_xml_get_subject(nullptr, "perf_mcu_toolhead_present") == nullptr &&
                      lv_xml_get_subject(nullptr, "perf_mcu_toolhead_text") == nullptr;
    CHECK(gone);

    // The next sample after a printer switch registers them again.
    ps.init_subjects();
    PerformanceStateTestAccess::apply_sample(ps, s);
    helix::ui::UpdateQueue::instance().drain();

    lv_subject_t* again = lv_xml_get_subject(nullptr, "perf_mcu_toolhead_load_pct");
    REQUIRE(again != nullptr);
    REQUIRE(lv_subject_get_int(again) == 50);
}

TEST_CASE("parse_disk_usage reads the get_directory disk_usage block in whole MB",
          "[performance]") {
    using helix::perf::MoonrakerPerformanceSource;
    using json = nlohmann::json;
    constexpr uint64_t kMb = 1024ULL * 1024ULL;

    const json ok = {
        {"result",
         {{"dirs", json::array()},
          {"files", json::array()},
          {"disk_usage", {{"total", 30000 * kMb}, {"used", 100 * kMb}, {"free", 18841 * kMb}}}}}};
    const auto usage = MoonrakerPerformanceSource::parse_disk_usage(ok);
    REQUIRE(usage.has_value());
    CHECK(usage->total_mb == 30000);
    CHECK(usage->free_mb == 18841);

    // A listing without the block, a malformed one, and a zero-size disk read as absent.
    CHECK_FALSE(MoonrakerPerformanceSource::parse_disk_usage(json{{"result", json::array()}}));
    CHECK_FALSE(
        MoonrakerPerformanceSource::parse_disk_usage(json{{"result", {{"dirs", json::array()}}}}));
    CHECK_FALSE(MoonrakerPerformanceSource::parse_disk_usage(
        json{{"result", {{"disk_usage", {{"total", "x"}, {"free", 1}}}}}}));
    CHECK_FALSE(MoonrakerPerformanceSource::parse_disk_usage(
        json{{"result", {{"disk_usage", {{"total", 0}, {"free", 0}}}}}}));
    CHECK_FALSE(MoonrakerPerformanceSource::parse_disk_usage(json::array()));
}
