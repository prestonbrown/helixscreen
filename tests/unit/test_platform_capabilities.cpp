// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/platform_capabilities.h"

#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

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

TEST_CASE("detect_from carries the efficiency-core flag from cpuinfo", "[platform][cpuinfo]") {
    const auto caps = PlatformCapabilities::detect_from(
        "",
        arm_cpuinfo({{"0x41", "0xd03"}, {"0x41", "0xd03"}, {"0x41", "0xd03"}, {"0x41", "0xd03"}}));
    CHECK(caps.efficiency_cores_only);
    CHECK(caps.cpu_cores == 4);
}
