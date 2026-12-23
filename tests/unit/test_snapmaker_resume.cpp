// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../include/pause_cause.h"
#include "../../include/snapmaker_resume.h"

#include "../catch_amalgamated.hpp"

using helix::classify_pause;
using helix::PauseCause;
using helix::PauseSignals;
using helix::snapmaker_terminal_matchers;

// Exception 532 is the defect_detection family: code 1 dirty bed, 2 noodle, 3 residue,
// 4 dirty nozzle. The firmware PAUSEs for all four, so only the hardware-verified
// dirty-bed code (#991) is Terminal. Runout also deactivates virtual_sdcard, so the
// matchers must not key on sdcard state.
TEST_CASE("snapmaker_terminal_matchers classify a pause", "[pause][snapmaker]") {
    struct Row {
        int id;
        int code;
        const char* message;
        bool sdcard_active;
        bool runout;
        PauseCause cause;
    };
    const Row rows[] = {
        {532, 1, "detected dirty bed", true, false, PauseCause::Terminal},
        {532, 2, "detected noodle", false, false, PauseCause::Recoverable},
        {532, 3, "detected residue", false, false, PauseCause::Recoverable},
        {532, 4, "detected dirty nozzle", false, false, PauseCause::Recoverable},
        {-1, -1, "detected dirty bed", true, false, PauseCause::Terminal}, // message only
        {523, -1, "e1_filament runout", false, true, PauseCause::Recoverable},
        {-1, -1, "", true, false, PauseCause::Unknown}, // user pause
    };
    for (const Row& r : rows) {
        CAPTURE(r.id, r.code, r.message);
        PauseSignals s;
        s.exception_id = r.id;
        s.exception_code = r.code;
        s.message = r.message;
        s.sdcard_active = r.sdcard_active;
        s.runout_tripped = r.runout;
        CHECK(classify_pause(s, snapmaker_terminal_matchers()) == r.cause);
    }
}
