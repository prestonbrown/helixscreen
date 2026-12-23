// SPDX-License-Identifier: GPL-3.0-or-later

#include "print_start_purge_shape.h"

#include "../catch_amalgamated.hpp"

using helix::AmsAction;
using helix::PurgeEvidence;
using helix::PurgeFlowTracker;

namespace {

struct Spot {
    double x, y, z;
};

// Two geometries per shape: a rear-right spot low over a 350 bed and a
// front-left spot higher over a 250 bed.
const Spot kSpots[] = {{290.0, 293.0, 0.5}, {4.0, 10.0, 2.0}};

enum class Motion { Blob, Chute, PurgeLine, Pulses, Probing, ZDropping };

/// Feeds 250ms samples of @p motion at @p s for @p ms; returns whether the tracker ever
/// reported a stretch.
bool run(PurgeFlowTracker& t, const Spot& s, Motion motion, int ms) {
    bool seen = false;
    for (int now = 0; now <= ms; now += 250) {
        double x = s.x, y = s.y, z = s.z;
        bool fwd = true;
        switch (motion) {
        case Motion::Blob:
            x += 0.01 * (now % 2), z += now * 0.0004;
            break;
        case Motion::Chute:
            break;
        case Motion::PurgeLine:
            x += now * 0.02;
            break;
        case Motion::Pulses:
            fwd = (now % 3000) < 2000; // 2s push, 1s stop or retract
            break;
        case Motion::Probing:
            z += (now / 500) % 2 ? 5.0 : 0.0, fwd = false;
            break;
        case Motion::ZDropping:
            z += (now / 1000) % 2 ? 1.0 : 0.0;
            break;
        }
        seen = t.note_sample(static_cast<uint64_t>(now), fwd, x, y, z) || seen;
    }
    return seen;
}

} // namespace

TEST_CASE("Purge shape: stationary sustained flow is a purge, the shapes around it are not",
          "[print][voron][purge]") {
    struct Row {
        const char* name;
        Motion motion;
        int ms;
        bool purge;
    };
    const Row rows[] = {
        {"blob: Z rising, XY still", Motion::Blob, 6000, true},
        {"chute: XYZ still", Motion::Chute, 6000, true},
        {"shorter than the sustain window", Motion::Chute,
         static_cast<int>(helix::kPurgeFlowSustainMs) - 250, false},
        {"purge line: XY moving, Z flat", Motion::PurgeLine, 6000, false},
        {"load pulses and retracts", Motion::Pulses, 12000, false},
        {"probing: Z moving, no flow", Motion::Probing, 6000, false},
        {"Z dropping under flow ends the stretch", Motion::ZDropping, 6000, false},
    };
    for (const Spot& s : kSpots) {
        for (const auto& row : rows) {
            INFO(row.name << " at " << s.x << "," << s.y << " z0=" << s.z);
            PurgeFlowTracker t;
            CHECK(run(t, s, row.motion, row.ms) == row.purge);
        }
    }
}

TEST_CASE("Purge shape: the filament system gates an inferred purge", "[print][voron][purge]") {
    struct Row {
        const char* name;
        bool ams;
        AmsAction action;
        bool loaded;
        bool flow;
        bool heaters;
        bool purge;
    };
    const Row rows[] = {
        {"no filament system: the motion stands alone", false, AmsAction::IDLE, false, true, true,
         true},
        {"no filament system, heaters not at target", false, AmsAction::IDLE, false, true, false,
         false},
        {"a load still pushing to the nozzle", true, AmsAction::LOADING, false, true, true, false},
        {"a purge inside a load, once loaded", true, AmsAction::LOADING, true, true, true, true},
        {"unloading", true, AmsAction::UNLOADING, true, true, true, false},
        {"selecting", true, AmsAction::SELECTING, true, true, true, false},
        {"cutting", true, AmsAction::CUTTING, true, true, true, false},
        {"forming a tip", true, AmsAction::FORMING_TIP, true, true, true, false},
        {"idle and loaded", true, AmsAction::IDLE, true, true, true, true},
        {"no filament loaded", true, AmsAction::IDLE, false, true, true, false},
        {"a declared purge needs no motion", true, AmsAction::PURGING, false, false, false, true},
        {"no flow", false, AmsAction::IDLE, false, false, true, false},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PurgeEvidence e;
        e.ams_present = row.ams;
        e.action = row.action;
        e.filament_loaded = row.loaded;
        e.stationary_flow = row.flow;
        e.heaters_at_target = row.heaters;
        CHECK(helix::is_purge(e) == row.purge);
    }
}
