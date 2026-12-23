// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#include "../../include/pause_cause.h"

#include "../catch_amalgamated.hpp"

using helix::classify_pause;
using helix::PauseCause;
using helix::PauseSignals;
using helix::TerminalMatcher;

TEST_CASE("classify_pause: only a matching terminal signal is Terminal", "[pause][classify]") {
    struct Row {
        const char* name;
        std::string message;
        int id;
        int code;
        bool sd_active;
        bool runout;
        std::vector<TerminalMatcher> matchers;
        PauseCause expected;
    };
    const std::vector<TerminalMatcher> dirty = {{"dirty", -1, true}};
    const std::vector<TerminalMatcher> code1 = {{"", -1, false, 1}};
    const std::vector<TerminalMatcher> id_code = {{"", 532, false, 1}};
    const auto terminal = PauseCause::Terminal;
    const auto recoverable = PauseCause::Recoverable;
    const Row rows[] = {
        {"no matchers", "Dirty bed detected", -1, -1, false, false, {}, recoverable},
        {"message, any case", "DIRTY BED", -1, -1, false, false, dirty, terminal},
        {"SD still active", "Dirty bed", -1, -1, true, false, dirty, recoverable},
        {"exception id", "", 999, -1, true, false, {{"", 999, false}}, terminal},
        {"code alone", "", -1, 1, true, false, code1, terminal},
        {"code mismatch", "", 7, 2, true, false, code1, recoverable},
        {"id and code", "", 532, 1, true, false, id_code, terminal},
        {"id without code", "", 532, 2, true, false, id_code, recoverable},
        {"code without id", "", 523, 1, true, false, id_code, recoverable},
        {"runout", "", 523, -1, true, true, dirty, recoverable},
        {"match beats runout", "Dirty bed detected", -1, -1, false, true, dirty, terminal},
        {"no signal", "", -1, -1, true, false, {}, PauseCause::Unknown},
        {"empty matcher", "some reason", -1, -1, true, false, {TerminalMatcher{}}, recoverable},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        PauseSignals s;
        s.message = row.message;
        s.exception_id = row.id;
        s.exception_code = row.code;
        s.sdcard_active = row.sd_active;
        s.runout_tripped = row.runout;
        CHECK(classify_pause(s, row.matchers) == row.expected);
    }
}
