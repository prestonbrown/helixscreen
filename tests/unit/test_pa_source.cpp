// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Which source set the pressure advance now running: a label is claimed only by a K that
// equals the live one.
#include "pa_source.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using namespace helix::pa_source;

namespace {

Inputs everything_at(float live) {
    Inputs in;
    in.live_k = live;
    in.lane_k = 0.045f;
    in.lane_label = "Lane 2";
    in.filament_k = 0.04f;
    in.material_k = 0.03f;
    in.material = "PLA";
    in.config_k = 0.02f;
    return in;
}

} // namespace

TEST_CASE("the live K names the first source that holds it", "[pa_source]") {
    struct Row {
        float live, filament;
        Kind kind;
        const char* label;
    };
    for (const Row row : {
             Row{0.045f, 0.04f, Kind::Lane, "From Lane 2"},
             Row{0.04f, 0.04f, Kind::Filament, "From the filament"},
             Row{0.03f, 0.04f, Kind::Material, "From PLA"},
             Row{0.02f, 0.04f, Kind::Config, "Printer default"},
             Row{0.0333f, 0.04f, Kind::ByHand, "Set by hand"},
             // Lane and filament holding one K: the lane keeps it, as it wins the decision.
             Row{0.045f, 0.045f, Kind::Lane, "From Lane 2"},
             // A Spoolman filament K is applied ahead of the material default.
             Row{0.03f, 0.03f, Kind::Filament, "From the filament"},
             // One editor step away is not the source's.
             Row{0.0451f, 0.04f, Kind::ByHand, "Set by hand"},
             Row{0.04504f, 0.04f, Kind::Lane, "From Lane 2"},
         }) {
        CAPTURE(row.live, row.filament);
        Inputs in = everything_at(row.live);
        in.filament_k = row.filament;
        CHECK(classify(in).kind == row.kind);
        CHECK(source_label(classify(in)) == row.label);
    }

    // A source with no K never claims one.
    Inputs bare;
    bare.live_k = 0.0f;
    bare.config_k = 0.02f;
    CHECK(classify(bare).kind == Kind::ByHand);
}

TEST_CASE("what is known about the print file decides who owns the K", "[pa_source]") {
    struct Row {
        const char* name;
        bool printing;
        std::optional<bool> job_sets_pa; // nullopt: the file has not been read
        bool config_read;
        float live;
        Kind kind;
        const char* label;
    };
    const Row rows[] = {
        {"not printing", false, true, true, 0.045f, Kind::Lane, "From Lane 2"},
        {"the file sets PA", true, true, true, 0.045f, Kind::PrintFile, "From the print file"},
        {"the file does not", true, false, true, 0.045f, Kind::Lane, "From Lane 2"},
        {"unread file, a K that matches", true, std::nullopt, true, 0.045f, Kind::Lane,
         "From Lane 2"},
        {"all known, unclaimed", true, false, true, 0.0333f, Kind::ByHand, "Set by hand"},
        {"unread file, unclaimed", true, std::nullopt, true, 0.0333f, Kind::Unknown, ""},
        {"no job, so no file to know", false, std::nullopt, true, 0.0333f, Kind::ByHand,
         "Set by hand"},
        {"unread config, unclaimed", true, false, false, 0.0333f, Kind::Unknown, ""},
        {"unread config, a K that matches", true, false, false, 0.045f, Kind::Lane, "From Lane 2"},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        Inputs in = everything_at(row.live);
        in.printing = row.printing;
        in.job_sets_pa = row.job_sets_pa;
        if (!row.config_read) {
            in.config_k.reset();
        }
        CHECK(classify(in).kind == row.kind);
        CHECK(source_label(classify(in)) == row.label);
    }
}
