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
#include "ams_backend_ace.h"
#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_afc.h"
#include "ams_backend_cfs.h"
#include "ams_backend_happy_hare.h"
#include "ams_backend_mock.h"
#include "ams_backend_qidi.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_remap.h"
#include "test_helpers/backend_harness.h"

#include "../catch_amalgamated.hpp"

using helix::AmsBackend;
using helix::AmsBackendMock;
using helix::GcodeRewriteBlock;

using helix::Ad5xIfsTestAccess;

TEST_CASE("Each backend declares how a pick reaches the printer", "[ams][strategy][preprint]") {
    using RS = AmsBackend::RemapStrategy;
    AfcProbe afc;
    HappyHareProbe hh;
    CfsProbe cfs;
    ToolChangerProbe tc;
    QidiProbe qidi;
    SnapmakerProbe sm;
    AceProbe ace;
    helix::test::StartedBackend<Ad5xIfsProbe> ad5x_waiting;
    helix::test::StartedBackend<Ad5xIfsProbe> ad5x_armed;
    // AD5X IFS is not ready, and owns no table, until a frame carries its tool_map.
    ad5x_armed.fire_status(helix::test::ad5x_identity_tool_map_frame());

    struct Row {
        const char* name;
        const AmsBackend* backend;
        RS strategy;
        bool ready, can_remap, owns_table, presend;
    };
    const Row rows[] = {
        {"AFC", &afc, RS::Native, true, true, true, false},
        {"Happy Hare", &hh, RS::Native, true, true, true, false},
        {"CFS", &cfs, RS::Native, true, true, true, false},
        {"tool changer", &tc, RS::Native, true, true, true, false},
        {"Qidi", &qidi, RS::Native, true, true, true, false},
        {"AD5X before tool_map", &ad5x_waiting, RS::Native, false, false, false, false},
        {"AD5X after tool_map", &ad5x_armed, RS::Native, true, true, true, false},
        // Four independent extruders: remappable, and no tool->slot table.
        {"Snapmaker", &sm, RS::PrePrintSend, true, true, false, true},
        // ACE_CHANGE_TOOL is a family GcodeToolRemapper does not handle.
        {"ACE", &ace, RS::None, true, false, false, false},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        CHECK(r.backend->get_remap_strategy() == r.strategy);
        CHECK(r.backend->remap_ready() == r.ready);
        CHECK(helix::printer::can_remap(*r.backend) == r.can_remap);
        CHECK(r.backend->owns_tool_mapping_table() == r.owns_table);
        CHECK(r.backend->requires_preprint_send() == r.presend);
    }

    // The pre-send gate agrees with there being something to send.
    CHECK_FALSE(sm.build_preprint_gcode({0}, {}).empty());
    CHECK(afc.as<helix::IPrintRouting>() == nullptr);
    AmsBackendMock mock(4);
    CHECK_FALSE(mock.requires_preprint_send());
    CHECK(mock.build_preprint_gcode({0, 1, 2}, {{0, 1}}).empty());
}

TEST_CASE("Strategy, readiness, plugin and job decide what a remap can do",
          "[ams][strategy][block]") {
    using RS = AmsBackend::RemapStrategy;
    using GB = GcodeRewriteBlock;
    using RB = helix::printer::RemapBlock;
    struct Row {
        const char* name;
        RS strategy;
        bool ready;
        GB rewrite;
        int tools;
        bool can_remap, writes_table, persistent;
        RB block;
    };
    const Row rows[] = {
        {"no route", RS::None, true, GB::None, 4, false, false, false, RB::NoStrategy},
        {"no route outranks all", RS::None, false, GB::Probing, 0, false, false, false,
         RB::NoStrategy},
        {"native", RS::Native, true, GB::None, 4, true, true, true, RB::None},
        {"native ignores the plugin", RS::Native, true, GB::NeedsPlugin, 4, true, true, true,
         RB::None},
        {"native ignores the transport", RS::Native, true, GB::NoLocalCopies, 4, true, true, true,
         RB::None},
        {"native not up", RS::Native, false, GB::None, 4, false, false, true, RB::NotReady},
        {"pre-print send", RS::PrePrintSend, true, GB::NeedsPlugin, 4, true, false, false,
         RB::None},
        {"pre-print send not up", RS::PrePrintSend, false, GB::None, 4, false, false, false,
         RB::NotReady},
        {"rewrite", RS::GcodeRewrite, true, GB::None, 4, true, false, true, RB::None},
        {"rewrite, no plugin", RS::GcodeRewrite, true, GB::NeedsPlugin, 4, true, false, true,
         RB::NeedsPlugin},
        {"rewrite, probe in flight", RS::GcodeRewrite, true, GB::Probing, 4, true, false, true,
         RB::Probing},
        {"rewrite, no local copies", RS::GcodeRewrite, true, GB::NoLocalCopies, 4, true, false,
         true, RB::NotOnThisDevice},
        {"rewrite not up", RS::GcodeRewrite, false, GB::None, 4, false, false, true, RB::NotReady},
        // Installing the plugin would not make a toolless job mappable.
        {"no tools, no plugin", RS::GcodeRewrite, true, GB::NeedsPlugin, 0, true, false, true,
         RB::NothingToRemap},
        {"no tools, probing", RS::GcodeRewrite, true, GB::Probing, 0, true, false, true,
         RB::NothingToRemap},
        {"no tools, no copies", RS::GcodeRewrite, true, GB::NoLocalCopies, 0, true, false, true,
         RB::NothingToRemap},
        {"negative tool count", RS::GcodeRewrite, true, GB::None, -1, true, false, true,
         RB::NothingToRemap},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        AmsBackendMock backend;
        backend.set_remap_strategy(r.strategy);
        backend.set_remap_ready(r.ready);
        CHECK(helix::printer::can_remap(backend) == r.can_remap);
        CHECK(helix::printer::can_write_mapping_table(backend) == r.writes_table);
        CHECK(helix::printer::remap_is_persistent(r.strategy) == r.persistent);
        CHECK(helix::printer::remap_block(backend, r.rewrite, r.tools) == r.block);
    }
}

TEST_CASE("gcode_rewrite_block: the transport outranks the plugin", "[ams][strategy][block]") {
    using helix::gcode_rewrite_available;
    using helix::gcode_rewrite_block;
    CHECK(gcode_rewrite_block(1, true) == GcodeRewriteBlock::None);
    CHECK(gcode_rewrite_block(0, true) == GcodeRewriteBlock::NeedsPlugin);
    CHECK(gcode_rewrite_block(-1, true) == GcodeRewriteBlock::Probing);
    for (int plugin : {-1, 0, 1}) {
        CHECK(gcode_rewrite_block(plugin, false) == GcodeRewriteBlock::NoLocalCopies);
    }
    // A pending probe keeps a gated row visible; every refusal hides it.
    CHECK(gcode_rewrite_available(GcodeRewriteBlock::None) == 1);
    CHECK(gcode_rewrite_available(GcodeRewriteBlock::Probing) == -1);
    CHECK(gcode_rewrite_available(GcodeRewriteBlock::NeedsPlugin) == 0);
    CHECK(gcode_rewrite_available(GcodeRewriteBlock::NoLocalCopies) == 0);
}

TEST_CASE("Only a file rewrite reports start macro params it leaves alone", "[ams][strategy]") {
    using helix::printer::start_params_remap_leaves;
    using S = AmsBackend::RemapStrategy;
    const std::string_view line = "PRINT_START INITIAL_TOOL=0 EXTRUDER1_TEMP=0 BED_TEMP=60";

    CHECK(start_params_remap_leaves(S::GcodeRewrite, line) ==
          std::vector<std::string>{"EXTRUDER1_TEMP"});
    // No start line scanned for this file: nothing to say.
    CHECK(start_params_remap_leaves(S::GcodeRewrite, "").empty());
    // The other routes never rewrite the file, so the rewrite's blind spots are not theirs.
    CHECK(start_params_remap_leaves(S::Native, line).empty());
    CHECK(start_params_remap_leaves(S::PrePrintSend, line).empty());
    CHECK(start_params_remap_leaves(S::None, line).empty());
}

namespace {
helix::ToolMapping picked(int tool, int slot) {
    helix::ToolMapping m;
    m.tool_index = tool;
    m.mapped_slot = slot;
    return m;
}
} // namespace

TEST_CASE("gcode_rewrite_remap keeps only the tools a pick actually sends", "[ams][strategy]") {
    using helix::printer::gcode_rewrite_remap;
    CHECK(gcode_rewrite_remap({picked(0, 1), picked(1, -1), picked(-1, 2), picked(2, 2)}) ==
          std::map<int, int>{{0, 1}, {2, 2}});
    CHECK(gcode_rewrite_remap({}).empty());
}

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
