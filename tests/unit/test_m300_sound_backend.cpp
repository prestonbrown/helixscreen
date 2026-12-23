// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "m300_sound_backend.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// An M300 backend recording every gcode it sends, with a printer that is
/// busy while `busy` is set.
struct M300Fixture {
    std::vector<std::string> commands;
    bool busy = false;
    M300SoundBackend backend{[this](const std::string& cmd) {
                                 commands.push_back(cmd);
                                 return 0;
                             },
                             [this] { return busy; }};
};

} // namespace

TEST_CASE_METHOD(M300Fixture, "M300 backend sends one tone as M300 S<freq> P<min tick>",
                 "[sound][m300]") {
    REQUIRE(backend.min_tick_ms() == 50.0f);
    struct Row {
        float freq;
        float amplitude;
        float duty;
        const char* gcode; ///< nullptr: nothing is sent
    };
    // clang-format off
    const Row rows[] = {
        {440.0f, 1.0f, 0.5f, "M300 S440 P50"},
        {523.25f, 1.0f, 0.5f, "M300 S523 P50"},   // the frequency truncates to an integer
        {50.0f, 1.0f, 0.5f, "M300 S100 P50"},     // clamped to 100..10000
        {15000.0f, 1.0f, 0.5f, "M300 S10000 P50"},
        {100.0f, 1.0f, 0.5f, "M300 S100 P50"},
        {10000.0f, 1.0f, 0.5f, "M300 S10000 P50"},
        {440.0f, 1.0f, 0.1f, "M300 S440 P50"},    // the duty cycle changes nothing
        {440.0f, 0.02f, 0.5f, "M300 S440 P50"},   // just above the amplitude threshold
        {440.0f, 0.01f, 0.5f, nullptr},           // at it: silence, which is a no-op from silent
    };
    // clang-format on
    for (const Row& r : rows) {
        CAPTURE(r.freq, r.amplitude, r.duty);
        commands.clear();
        M300SoundBackend fresh([this](const std::string& cmd) {
            commands.push_back(cmd);
            return 0;
        });
        fresh.set_tone(r.freq, r.amplitude, r.duty);
        if (r.gcode == nullptr) {
            CHECK(commands.empty());
        } else {
            REQUIRE(commands.size() == 1);
            CHECK(commands[0] == r.gcode);
        }
    }
}

TEST_CASE_METHOD(M300Fixture, "M300 backend sends a tone or a silence only when it changes",
                 "[sound][m300]") {
    struct Note {
        float freq; ///< 0: silence()
        float amplitude;
    };
    struct Row {
        const char* name;
        std::vector<Note> notes;
        std::vector<std::string> sent;
    };
    const std::vector<std::string> a_stop_a_stop{"M300 S440 P50", "M300 S0 P1", "M300 S440 P50",
                                                 "M300 S0 P1"};
    const Row rows[] = {
        {"one frequency is one tone, whatever its amplitude",
         {{440, 1.0f}, {440, 1.0f}, {440, 0.8f}},
         {"M300 S440 P50"}},
        {"another frequency in between sends the first again",
         {{440, 1.0f}, {880, 1.0f}, {440, 1.0f}},
         {"M300 S440 P50", "M300 S880 P50", "M300 S440 P50"}},
        {"a silence in between sends it again; silences are not repeated",
         {{440, 1.0f}, {0, 0}, {0, 0}, {440, 1.0f}, {0, 0}},
         a_stop_a_stop},
        {"silence from silent", {{0, 0}}, {}},
        {"an amplitude under the threshold is a silence",
         {{440, 1.0f}, {880, 0.005f}, {440, 1.0f}, {880, 0.0f}},
         a_stop_a_stop},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        commands.clear();
        backend.silence();
        commands.clear();
        for (const Note& n : row.notes) {
            n.freq == 0 ? backend.silence() : backend.set_tone(n.freq, n.amplitude, 0.5f);
        }
        CHECK(commands == row.sent);
    }
}

TEST_CASE_METHOD(M300Fixture, "M300 backend sends nothing while the printer is busy",
                 "[sound][m300]") {
    backend.set_tone(800.0f, 0.8f, 0.5f);
    REQUIRE(commands.size() == 1);
    busy = true;
    backend.set_tone(1200.0f, 0.8f, 0.5f);
    // An M300 S0 would still wait in Klipper's queue behind the print's moves.
    backend.silence();
    CHECK(commands.size() == 1);

    // The first note after the queue frees plays, rather than being taken for a repeat.
    busy = false;
    backend.set_tone(800.0f, 0.8f, 0.5f);
    REQUIRE(commands.size() == 2);
    CHECK(commands[1].rfind("M300 S800", 0) == 0);
}
