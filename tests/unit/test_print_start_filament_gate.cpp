// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_print_start_filament_gate.cpp
 * @brief When the start warns that the printer cannot honor a tool remap.
 *
 * Run with: ./build/bin/helix-tests "[print-start][filament-gate]"
 */

#include "ui_print_start_controller.h"

#include "../test_helpers/ad5x_ifs_test_access.h"
#include "../test_helpers/ams_backend_probes.h"
#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_snapmaker.h"
#include "test_helpers/backend_harness.h"

#include "../catch_amalgamated.hpp"

// Friend shim lives in test_helpers/ — it must be defined exactly once across
// the test binary (see the header's note on ODR).
#include "../test_helpers/print_start_controller_test_access.h"

// Real backends rather than hand-built capability values, which could assert a capability
// shape no backend has.
TEST_CASE("remap warning: only a backend with no usable route warns",
          "[print-start][filament-gate][remap]") {
    const auto warns = [](const helix::AmsBackend& backend) {
        return PrintStartControllerTestAccess::should_warn_remap_unsupported(backend);
    };
    SnapmakerProbe snapmaker; // PrePrintSend: the remap goes out in the pre-print gcode
    CHECK_FALSE(warns(snapmaker));
    AceProbe ace; // no route by any path
    CHECK(warns(ace));
    AfcProbe afc; // Native: set_tool_mapping() honors it
    CHECK_FALSE(warns(afc));

    // AD5X IFS declares Native, but until printer.ifs reports a tool_map the firmware replays
    // nothing set_tool_mapping() writes.
    helix::test::StartedBackend<Ad5xIfsProbe> ad5x;
    CHECK(warns(ad5x));
    ad5x.fire_status(helix::test::ad5x_identity_tool_map_frame());
    CHECK_FALSE(warns(ad5x));
}
