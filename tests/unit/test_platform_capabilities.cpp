// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/platform_capabilities.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE("RAM detection: MemTotal in MB, 0 when there is none", "[platform][meminfo]") {
    struct Row {
        const char* meminfo;
        size_t expected_mb;
    };
    const Row rows[] = {
        {"MemTotal:        3884136 kB\nMemFree:          142532 kB\nCached:  2624748 kB\n", 3793},
        {"MemFree:          142532 kB\nMemAvailable:    2847284 kB\n", 0},
        {"garbage data without proper format", 0},
        {"", 0},
    };
    for (const auto& row : rows) {
        CAPTURE(row.meminfo);
        CHECK(parse_meminfo_total_mb(row.meminfo) == row.expected_mb);
    }
}

TEST_CASE("parse_meminfo_kb matches a key only at the start of a line",
          "[platform][meminfo][edge]") {
    const std::string meminfo = "SwapCached:        77 kB\nCached:          2624748 kB\n";
    REQUIRE(parse_meminfo_kb(meminfo, "Cached") == 2624748);
    REQUIRE(parse_meminfo_kb(meminfo, "Swap") == 0);
    REQUIRE(parse_meminfo_kb("MemAvailable:\t8192 kB", "MemAvailable") == 8192);
}

TEST_CASE("CPU detection: core count and the first BogoMIPS", "[platform][cpuinfo]") {
    struct Row {
        const char* cpuinfo;
        int cores;
        float bogomips;
    };
    const Row rows[] = {
        {"processor\t: 0\nBogoMIPS\t: 270.00\n\nprocessor\t: 1\nBogoMIPS\t: 270.00\n\n"
         "processor\t: 2\nBogoMIPS\t: 270.00\n\nprocessor\t: 3\nBogoMIPS\t: 270.00\n",
         4, 270.0f},
        // x86 spells the key in lowercase
        {"processor\t: 0\nvendor_id\t: GenuineIntel\nbogomips\t: 3999.93\n", 1, 3999.93f},
        {"processor\t: 0\nmodel name\t: Unknown ARM\n\nprocessor\t: 1\nmodel name\t: Unknown ARM\n",
         2, 0.0f},
        {"", 0, 0.0f},
    };
    for (const auto& row : rows) {
        CAPTURE(row.cpuinfo);
        const auto info = parse_cpuinfo(row.cpuinfo);
        CHECK(info.core_count == row.cores);
        CHECK(info.bogomips == Catch::Approx(row.bogomips));
    }
}

// One cpuinfo block per core, each naming its implementer and part.
static std::string arm_cpuinfo(std::initializer_list<std::pair<const char*, const char*>> list) {
    std::string s;
    int n = 0;
    for (const auto& [implementer, part] : list) {
        s += "processor\t: " + std::to_string(n++) + "\nCPU implementer\t: " + implementer +
             "\nCPU part\t: " + part + "\n\n";
    }
    return s;
}

TEST_CASE("CPU detection: only an all in-order Arm core set counts as efficiency cores",
          "[platform][cpuinfo]") {
    const auto cores = [](std::initializer_list<std::pair<const char*, const char*>> list) {
        return parse_cpuinfo(arm_cpuinfo(list)).efficiency_cores_only;
    };
    CHECK(cores({{"0x41", "0xd03"}, {"0x41", "0xd03"}, {"0x41", "0xd03"}, {"0x41", "0xd03"}}));
    CHECK(cores({{"0x41", "0xd05"}, {"0x41", "0xd05"}}));
    // Big and little cores together (four A55 and four A76), an A72, another implementer.
    CHECK_FALSE(cores({{"0x41", "0xd05"},
                       {"0x41", "0xd05"},
                       {"0x41", "0xd05"},
                       {"0x41", "0xd05"},
                       {"0x41", "0xd0b"},
                       {"0x41", "0xd0b"},
                       {"0x41", "0xd0b"},
                       {"0x41", "0xd0b"}}));
    CHECK_FALSE(cores({{"0x41", "0xd08"}}));
    CHECK_FALSE(cores({{"0x51", "0xd03"}}));
    CHECK_FALSE(parse_cpuinfo("processor\t: 0\nmodel name\t: x86\nbogomips\t: 4800.00\n")
                    .efficiency_cores_only);
}

TEST_CASE("CPU detection: mixed cores name their fast cores when the parts tell them apart",
          "[platform][cpuinfo]") {
    // MT8183: four A53 (cpu0-3) and four A73 (cpu4-7).
    const CpuInfo mt8183 = parse_cpuinfo(arm_cpuinfo({{"0x41", "0xd03"},
                                                      {"0x41", "0xd03"},
                                                      {"0x41", "0xd03"},
                                                      {"0x41", "0xd03"},
                                                      {"0x41", "0xd09"},
                                                      {"0x41", "0xd09"},
                                                      {"0x41", "0xd09"},
                                                      {"0x41", "0xd09"}}));
    CHECK(mt8183.mixed_cores);
    CHECK(mt8183.fast_cpus == std::vector<int>{4, 5, 6, 7});
    // One design throughout: not mixed, nothing to pick.
    const CpuInfo pi4 = parse_cpuinfo(arm_cpuinfo({{"0x41", "0xd08"}, {"0x41", "0xd08"}}));
    CHECK_FALSE(pi4.mixed_cores);
    CHECK(pi4.fast_cpus.empty());
    // Mixed, but neither kind is a known efficiency design (an A78 and an X1), or a core is
    // another implementer's: mixed with no fast cores named.
    const CpuInfo unranked = parse_cpuinfo(arm_cpuinfo({{"0x41", "0xd41"}, {"0x41", "0xd44"}}));
    CHECK(unranked.mixed_cores);
    CHECK(unranked.fast_cpus.empty());
    const CpuInfo kryo = parse_cpuinfo(arm_cpuinfo({{"0x51", "0x801"}, {"0x41", "0xd03"}}));
    CHECK(kryo.mixed_cores);
    CHECK(kryo.fast_cpus.empty());
    CHECK_FALSE(parse_cpuinfo("processor\t: 0\nmodel name\t: x86\n\nprocessor\t: 1\nmodel "
                              "name\t: x86\n")
                    .mixed_cores);
}

TEST_CASE("Tier classification: RAM and cores pick the tier and animations", "[platform][tier]") {
    struct Row {
        size_t ram_mb;
        int cores;
        PlatformTier tier;
    };
    const Row rows[] = {
        {511, 4, PlatformTier::EMBEDDED},  {512, 4, PlatformTier::BASIC},
        {767, 4, PlatformTier::BASIC},     {768, 4, PlatformTier::STANDARD},
        {856, 4, PlatformTier::STANDARD},  // what a 1GB Pi 3B reports
        {4096, 0, PlatformTier::EMBEDDED}, // cpuinfo parse failure
        {4096, 1, PlatformTier::EMBEDDED}, {4096, 3, PlatformTier::BASIC},
        {4096, 4, PlatformTier::STANDARD},
    };
    for (const auto& row : rows) {
        CAPTURE(row.ram_mb, row.cores);
        const auto caps = PlatformCapabilities::from_metrics(row.ram_mb, row.cores, 1000.0f);
        CHECK(caps.tier == row.tier);
        CHECK(caps.supports_animations == (row.tier == PlatformTier::STANDARD));
    }
}

TEST_CASE("detect_from carries the efficiency-core flag from cpuinfo", "[platform][cpuinfo]") {
    const auto caps = PlatformCapabilities::detect_from(
        "",
        arm_cpuinfo({{"0x41", "0xd03"}, {"0x41", "0xd03"}, {"0x41", "0xd03"}, {"0x41", "0xd03"}}));
    CHECK(caps.efficiency_cores_only);
    CHECK(caps.cpu_cores == 4);
}
