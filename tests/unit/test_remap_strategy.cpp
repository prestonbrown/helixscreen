// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Pin each backend's RemapStrategy advertisement.
//
// RemapStrategy tells the preflight filament validator how a backend routes
// tool->material assignments through to the printer:
//   None         — no mapping (base / default); also used for ACE which uses
//                  ACE_CHANGE_TOOL TOOL=n rather than the Tn/SM_PRINT_* families
//                  that GcodeToolRemapper handles (remap unimplemented for ACE)
//   Native       — backend owns the T0..Tn slot mapping internally (HH, AFC,
//                  CFS, AD5X IFS, ToolChanger); helix does NOT rewrite gcode
//   GcodeRewrite — helix must rewrite T-commands in the gcode file because the
//                  backend has no internal tool-routing. Declared by ToolChanger
//                  on a changer with no ASSIGN_TOOL; ACE declares None until the
//                  ACE_CHANGE_TOOL family is handled
//   PrePrintSend: firmware pre-print send, no gcode rewrite (Snapmaker U1)
//
// The per-backend probes come from tests/test_helpers/ams_backend_probes.h.

#include "../test_helpers/ad5x_ifs_test_access.h"
#include "../test_helpers/ams_backend_probes.h"
#include "ams_backend.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_remap.h"

#include "../catch_amalgamated.hpp"

namespace {
helix::ToolMapping picked(int tool, int slot) {
    helix::ToolMapping m;
    m.tool_index = tool;
    m.mapped_slot = slot;
    return m;
}
} // namespace

TEST_CASE("The start macro note follows the picks", "[ams][strategy]") {
    using helix::printer::start_macro_note_shown;
    // Identity: the rewrite changes no tool number, so nothing is left behind.
    CHECK_FALSE(start_macro_note_shown(true, {picked(0, 0), picked(1, 1)}));
    // One tool moved.
    CHECK(start_macro_note_shown(true, {picked(0, 0), picked(1, 0)}));
    // An unmapped or auto tool is not sent, so it moves nothing.
    CHECK_FALSE(start_macro_note_shown(true, {picked(0, -1), picked(1, 1)}));
    // A move with nothing the rewrite leaves: no note.
    CHECK_FALSE(start_macro_note_shown(false, {picked(0, 1)}));
}
