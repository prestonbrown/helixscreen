// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_value_status.cpp
 * @brief helix::status classifiers at their thresholds.
 *
 * Run with: ./build/bin/helix-tests "[value_status]"
 */

#include "value_status.h"

#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("override_status: Warn whenever the override is off 100", "[value_status]") {
    struct Row {
        int pct;
        ValueStatus expected;
    };
    const Row rows[] = {
        {100, ValueStatus::Normal}, {99, ValueStatus::Warn},  {101, ValueStatus::Warn},
        {50, ValueStatus::Warn},    {200, ValueStatus::Warn}, {0, ValueStatus::Warn},
    };
    for (const auto& r : rows) {
        INFO(r.pct);
        CHECK(status::override_status(r.pct) == r.expected);
    }
}

TEST_CASE("mesh_flatness_status: bands at 0.15 and 0.30 mm", "[value_status]") {
    struct Row {
        float range_mm;
        ValueStatus expected;
    };
    const Row rows[] = {
        {0.0f, ValueStatus::Normal}, {0.149f, ValueStatus::Normal}, {0.15f, ValueStatus::Warn},
        {0.299f, ValueStatus::Warn}, {0.30f, ValueStatus::Danger},  {1.2f, ValueStatus::Danger},
    };
    for (const auto& r : rows) {
        INFO(r.range_mm);
        CHECK(status::mesh_flatness_status(r.range_mm) == r.expected);
    }
}

TEST_CASE("maintenance_status: Warn from three quarters, Danger once due", "[value_status]") {
    CHECK(status::maintenance_status(0.0) == ValueStatus::Normal);
    CHECK(status::maintenance_status(0.7499) == ValueStatus::Normal);
    CHECK(status::maintenance_status(0.75) == ValueStatus::Warn);
    CHECK(status::maintenance_status(0.9999) == ValueStatus::Warn);
    CHECK(status::maintenance_status(1.0) == ValueStatus::Danger);
}

namespace {

using status::HealthCause;
using status::HostHealthInput;

status::HostHealthStatus judge(HostHealthInput in) {
    return status::host_health_status(in);
}

} // namespace

TEST_CASE("host_health_status: each metric warns and alarms at its own thresholds",
          "[value_status]") {
    struct Row {
        const char* name;
        // cpu %, cpu temp x10, throttle bits, busiest MCU %, retransmits rose, disk MB
        HostHealthInput in;
        ValueStatus status;
        HealthCause cause; // while not Normal
    };
    using S = ValueStatus;
    using C = HealthCause;
    std::vector<Row> rows;
    const std::pair<int, S> loads[] = {{0, S::Normal}, {69, S::Normal}, {70, S::Warn},
                                       {89, S::Warn},  {90, S::Danger}, {100, S::Danger},
                                       {-1, S::Normal}};
    for (const auto& [pct, status] : loads) {
        rows.push_back({"cpu load", {pct}, status, C::HostCpu});
        rows.push_back({"mcu load", {-1, -1, 0, pct}, status, C::McuLoad});
    }
    const std::pair<int, S> temps[] = {{0, S::Normal}, {699, S::Normal}, {700, S::Warn},
                                       {799, S::Warn}, {800, S::Danger}, {-1, S::Normal}};
    for (const auto& [c10, status] : temps) {
        rows.push_back({"cpu temperature", {-1, c10}, status, C::HostTemp});
    }
    // Bits 0-3 are "now", bits 16-19 "since boot".
    const std::pair<uint32_t, S> bits[] = {
        {0x0, S::Normal},      {0x1, S::Danger},   {0x8, S::Danger},
        {0x10, S::Normal},     {0x10000, S::Warn}, {0x80000, S::Warn},
        {0x100000, S::Normal}, {0x50000, S::Warn}, {0x50005, S::Danger}};
    for (const auto& [value, status] : bits) {
        rows.push_back({"throttle bits", {-1, -1, value}, status, C::Throttle});
    }
    rows.push_back({"retransmit rise", {-1, -1, 0, -1, true}, S::Warn, C::McuRetransmit});
    const std::pair<int, S> disks[] = {
        {0, S::Warn}, {499, S::Warn}, {500, S::Normal}, {20000, S::Normal}, {-1, S::Normal}};
    for (const auto& [mb, status] : disks) {
        rows.push_back({"disk free", {-1, -1, 0, -1, false, mb}, status, C::DiskFree});
    }

    for (const Row& row : rows) {
        CAPTURE(row.name, row.in.cpu_pct, row.in.mcu_max_load_pct, row.in.cpu_temp_c10,
                row.in.throttle_bits, row.in.disk_free_mb);
        const auto result = judge(row.in);
        CHECK(result.status == row.status);
        CHECK(result.cause == (row.status == S::Normal ? C::None : row.cause));
    }
}

TEST_CASE("host_health_status: the worst metric wins, and ties keep the earlier cause",
          "[value_status]") {
    HostHealthInput in;
    in.cpu_pct = 75;        // Warn
    in.disk_free_mb = 100;  // Warn
    in.throttle_bits = 0x2; // Danger
    auto r = judge(in);
    CHECK(r.status == ValueStatus::Danger);
    CHECK(r.cause == HealthCause::Throttle);

    in.throttle_bits = 0;
    r = judge(in);
    CHECK(r.status == ValueStatus::Warn);
    CHECK(r.cause == HealthCause::HostCpu);

    in.cpu_pct = 95;
    in.mcu_max_load_pct = 95;
    r = judge(in);
    CHECK(r.status == ValueStatus::Danger);
    CHECK(r.cause == HealthCause::HostCpu);
}
