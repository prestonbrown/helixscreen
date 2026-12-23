// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_backend.h"
#include "sound_theme.h"

#include <cmath>

#include "../catch_amalgamated.hpp"

using Catch::Approx;

// Anonymous namespace gives this MockBackend internal linkage so it cannot be
// merged with the differently-laid-out MockBackend in test_sound_sequencer.cpp
// (an ODR violation that corrupted that test's std::mutex — see the note there).
namespace {

class MockBackend : public SoundBackend {
  public:
    int tone_calls = 0;
    float last_freq = 0, last_amp = 0, last_duty = 0;

    void set_tone(float f, float a, float d) override {
        tone_calls++;
        last_freq = f;
        last_amp = a;
        last_duty = d;
    }
    void silence() override {}
};

} // namespace

TEST_CASE("Chord parsing: notes, a single note, the cap of four", "[sound][polyphony]") {
    auto theme = SoundThemeParser::load_from_string(R"({
        "name": "test", "version": 1,
        "sounds": {
            "chord": { "steps": [ { "notes": ["C4", "E4", "G4"], "dur": 100 } ] },
            "mono": { "steps": [ { "note": "A4", "dur": 100 } ] },
            "five": { "steps": [ { "notes": ["C4","D4","E4","F4","G4"], "dur": 100 } ] },
            "both": { "steps": [ { "note": "A4", "notes": ["C4","E4"], "dur": 100 } ] }
        }
    })");
    REQUIRE(theme.has_value());
    const auto step = [&](const char* name) { return theme->sounds.at(name).steps.at(0); };

    REQUIRE(step("chord").chord_count == 3);
    CHECK(step("chord").chord_freqs[0] == Approx(261.63f).epsilon(0.01));
    CHECK(step("chord").chord_freqs[1] == Approx(329.63f).epsilon(0.01));
    CHECK(step("chord").chord_freqs[2] == Approx(392.00f).epsilon(0.01));
    CHECK(step("mono").chord_count == 0);
    CHECK(step("mono").freq_hz == Approx(440.0f).epsilon(0.01));
    CHECK(step("five").chord_count == 4);
    // "notes" wins over "note"; its root is the mono fallback.
    CHECK(step("both").chord_count == 2);
    CHECK(step("both").freq_hz == Approx(261.63f).epsilon(0.01));
}

TEST_CASE("A one-voice backend plays slot 0 through set_tone and drops the rest",
          "[sound][polyphony]") {
    MockBackend backend;
    CHECK(backend.voice_count() == 1);
    backend.set_voice(0, 440.0f, 0.8f, 0.5f);
    backend.set_voice(1, 880.0f, 0.1f, 0.1f);

    CHECK(backend.tone_calls == 1);
    CHECK(backend.last_freq == Approx(440.0f));
    CHECK(backend.last_amp == Approx(0.8f));
    CHECK(backend.last_duty == Approx(0.5f));
}
