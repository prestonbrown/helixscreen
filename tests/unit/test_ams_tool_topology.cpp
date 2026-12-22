// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// Which backends hand ToolState an AMS tool->slot topology. This is table ownership,
// not remap capability: the Snapmaker U1 remaps, but its tools are its extruders.

#include "../test_helpers/ad5x_ifs_test_access.h"
#include "../test_helpers/ams_backend_probes.h"
#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_remap.h"
#include "ams_tool_topology.h"
#include "test_helpers/backend_harness.h"

#include "../catch_amalgamated.hpp"

TEST_CASE("Only a table-owning backend hands ToolState a topology",
          "[ams][topology][head-identity][snapmaker][ad5x]") {
    AfcProbe afc;
    HappyHareProbe hh;
    CfsProbe cfs;
    QidiProbe qidi;
    ToolChangerProbe changer;
    SnapmakerProbe snapmaker;
    AceProbe ace;
    helix::test::StartedBackend<Ad5xIfsProbe> ad5x;
    struct Row {
        const char* name;
        helix::AmsBackend* backend;
        bool has_topology;
        std::optional<bool> tools_are_lanes;
    };
    const Row rows[] = {
        {"AFC", &afc, true, true},
        {"Happy Hare", &hh, true, {}},
        {"CFS", &cfs, true, {}},
        {"QIDI Box", &qidi, true, {}},
        {"tool changer: numbers name heads", &changer, true, false},
        {"Snapmaker", &snapmaker, false, {}},
        {"ACE: one tool, many slots", &ace, false, {}},
        {"AD5X before its tool_map arrives", &ad5x, false, {}},
        {"no backend", nullptr, false, {}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const auto topo = helix::build_ams_topology(row.backend);
        REQUIRE(topo.has_value() == row.has_topology);
        if (row.tools_are_lanes) {
            CHECK(topo->tools_are_lanes == *row.tools_are_lanes);
        }
    }
    CHECK(helix::printer::can_remap(snapmaker));

    ad5x.fire_status(helix::test::ad5x_identity_tool_map_frame());
    CHECK(helix::build_ams_topology(&ad5x).has_value());
}
