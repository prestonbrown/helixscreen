// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "sound_theme.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using Catch::Approx;
using helix::audio::shape_for_playback;
using helix::audio::StepOutput;

static const char* kCompleteThemeJson = R"({
    "name": "complete-theme",
    "description": "Full-featured test theme",
    "version": 2,
    "defaults": {
        "wave": "triangle",
        "vel": 0.7,
        "env": { "a": 10, "d": 50, "s": 0.5, "r": 100 }
    },
    "sounds": {
        "button_tap": {
            "description": "Crisp click",
            "steps": [
                { "freq": 4000, "dur": 6, "wave": "square", "vel": 0.9,
                  "env": { "a": 1, "d": 5, "s": 0, "r": 1 } }
            ]
        },
        "toggle_on": {
            "description": "Two-tone confirm",
            "steps": [
                { "freq": 1200, "dur": 30 },
                { "freq": 1800, "dur": 40 }
            ]
        },
        "print_complete": {
            "description": "Triumphant arpeggio",
            "bpm": 140,
            "steps": [
                { "note": "C5", "dur": "8n", "wave": "square", "vel": 0.8 },
                { "note": "E5", "dur": "8n" },
                { "note": "G5", "dur": "8n" },
                { "note": "C6", "dur": "4n", "vel": 1.0 }
            ]
        },
        "error_alert": {
            "description": "Pulsing alert",
            "steps": [
                { "freq": 2400, "dur": 150, "wave": "saw",
                  "lfo": { "target": "amplitude", "rate": 8, "depth": 0.5 },
                  "env": { "a": 2, "d": 20, "s": 0.9, "r": 30 } },
                { "pause": 80 },
                { "freq": 2400, "dur": 150 }
            ],
            "repeat": 3
        },
        "nav_forward": {
            "description": "Ascending chirp with filter sweep",
            "steps": [
                { "freq": 600, "dur": 50, "wave": "saw",
                  "sweep": { "target": "freq", "end": 2400 },
                  "filter": { "type": "lowpass", "cutoff": 800, "sweep_to": 4000 } }
            ]
        }
    }
})";

TEST_CASE("SoundTheme: a complete theme parses every field", "[sound][theme]") {
    auto theme = SoundThemeParser::load_from_string(kCompleteThemeJson);
    REQUIRE(theme.has_value());

    CHECK(theme->name == "complete-theme");
    CHECK(theme->description == "Full-featured test theme");
    CHECK(theme->version == 2);
    CHECK(theme->sounds.size() == 5);
    CHECK(theme->default_wave == Waveform::TRIANGLE);
    CHECK(theme->default_velocity == Approx(0.7f));
    CHECK(theme->default_envelope.attack_ms == Approx(10));
    CHECK(theme->default_envelope.decay_ms == Approx(50));
    CHECK(theme->default_envelope.sustain_level == Approx(0.5f));
    CHECK(theme->default_envelope.release_ms == Approx(100));

    // A step's own wave, velocity and envelope win.
    const auto& tap = theme->sounds.at("button_tap");
    CHECK(tap.description == "Crisp click");
    CHECK(tap.repeat == 1);
    REQUIRE(tap.steps.size() == 1);
    CHECK(tap.steps[0].freq_hz == Approx(4000));
    CHECK(tap.steps[0].duration_ms == Approx(6));
    CHECK(tap.steps[0].wave == Waveform::SQUARE);
    CHECK(tap.steps[0].velocity == Approx(0.9f));
    CHECK(tap.steps[0].envelope.attack_ms == Approx(1));
    CHECK(tap.steps[0].envelope.decay_ms == Approx(5));
    CHECK(tap.steps[0].envelope.sustain_level == Approx(0));
    CHECK(tap.steps[0].envelope.release_ms == Approx(1));

    // A step that sets none takes the theme's defaults.
    const auto& toggle = theme->sounds.at("toggle_on");
    REQUIRE(toggle.steps.size() == 2);
    CHECK(toggle.steps[0].freq_hz == Approx(1200));
    CHECK(toggle.steps[1].freq_hz == Approx(1800));
    CHECK(toggle.steps[0].wave == Waveform::TRIANGLE);
    CHECK(toggle.steps[0].velocity == Approx(0.7f));
    CHECK(toggle.steps[0].envelope.attack_ms == Approx(10));
    CHECK(toggle.steps[0].envelope.release_ms == Approx(100));

    // Notes and musical durations at the sound's own BPM (8n at 140 = 214.29 ms).
    const auto& done = theme->sounds.at("print_complete");
    CHECK(done.bpm == Approx(140));
    REQUIRE(done.steps.size() == 4);
    CHECK(done.steps[0].freq_hz == Approx(523.25f).epsilon(0.01));
    CHECK(done.steps[3].freq_hz == Approx(1046.50f).epsilon(0.01));
    CHECK(done.steps[0].duration_ms == Approx(214.29f).epsilon(0.1));
    CHECK(done.steps[3].duration_ms == Approx(428.57f).epsilon(0.1));

    const auto& alert = theme->sounds.at("error_alert");
    CHECK(alert.repeat == 3);
    REQUIRE(alert.steps.size() == 3);
    CHECK(alert.steps[0].lfo.target == "amplitude");
    CHECK(alert.steps[0].lfo.rate == Approx(8));
    CHECK(alert.steps[0].lfo.depth == Approx(0.5f));
    CHECK(alert.steps[1].is_pause);
    CHECK(alert.steps[1].duration_ms == Approx(80));
    CHECK(alert.steps[1].freq_hz == Approx(0));

    const auto& nav = theme->sounds.at("nav_forward").steps.at(0);
    CHECK(nav.sweep.target == "freq");
    CHECK(nav.sweep.end_value == Approx(2400));
    CHECK(nav.filter.type == "lowpass");
    CHECK(nav.filter.cutoff == Approx(800));
    CHECK(nav.filter.sweep_to == Approx(4000));
}

TEST_CASE("SoundTheme: note_to_freq reads a note name, 0 for a bad one", "[sound][theme]") {
    const std::pair<const char*, float> rows[] = {
        {"A4", 440.0f},   {"C4", 261.63f},  {"C5", 523.25f}, {"C#4", 277.18f}, {"Db4", 277.18f},
        {"F#4", 369.99f}, {"Bb4", 466.16f}, {"A0", 27.5f},   {"A8", 7040.0f},  {"", 0.0f},
        {"X4", 0.0f},     {"H4", 0.0f},     {"C", 0.0f},     {"C9", 0.0f},
    };
    for (const auto& [note, hz] : rows) {
        CAPTURE(note);
        CHECK(SoundThemeParser::note_to_freq(note) == Approx(hz).epsilon(0.01));
    }
}

TEST_CASE("SoundTheme: musical_duration_to_ms reads a duration, 0 for a bad one",
          "[sound][theme]") {
    struct Row {
        const char* text;
        float bpm;
        float ms;
    };
    const Row rows[] = {
        {"1n", 120, 2000.0f}, {"2n", 120, 1000.0f}, {"4n", 120, 500.0f},  {"8n", 120, 250.0f},
        {"16n", 120, 125.0f}, {"4n.", 120, 750.0f}, {"8t", 120, 166.67f}, {"", 120, 0.0f},
        {"xyz", 120, 0.0f},   {"4n", 0, 0.0f},
    };
    for (const Row& r : rows) {
        CAPTURE(r.text, r.bpm);
        CHECK(SoundThemeParser::musical_duration_to_ms(r.text, r.bpm) ==
              Approx(r.ms).epsilon(0.01));
    }
}

TEST_CASE("SoundTheme: a text that is no theme is refused, an empty one accepted",
          "[sound][theme]") {
    for (const char* text : {"not json at all", "{broken", "", "null", "42",
                             R"({"name": "no-sounds", "version": 1})"}) {
        CAPTURE(text);
        CHECK_FALSE(SoundThemeParser::load_from_string(text).has_value());
    }
    const auto empty =
        SoundThemeParser::load_from_string(R"({"name": "test-theme", "sounds": {}})");
    REQUIRE(empty.has_value());
    CHECK(empty->name == "test-theme");
    CHECK(empty->sounds.empty());
}

TEST_CASE("SoundTheme: a step's out-of-range values are clamped", "[sound][theme]") {
    auto theme = SoundThemeParser::load_from_string(R"({
        "sounds": {
            "low": { "steps": [{ "freq": 5, "dur": 0.1, "vel": -0.5, "wave": "wobble" }] },
            "high": { "steps": [{ "freq": 50000, "dur": 99999, "vel": 2.0 }] }
        }
    })");
    REQUIRE(theme.has_value());
    const auto& low = theme->sounds.at("low").steps.at(0);
    const auto& high = theme->sounds.at("high").steps.at(0);
    CHECK(low.freq_hz == Approx(20));
    CHECK(high.freq_hz == Approx(20000));
    CHECK(low.duration_ms == Approx(1));
    CHECK(high.duration_ms == Approx(30000));
    CHECK(low.velocity == Approx(0.0f));
    CHECK(high.velocity == Approx(1.0f));
    CHECK(low.wave == Waveform::SQUARE); // unknown wave
}

TEST_CASE("SoundTheme: theme without defaults section uses struct defaults", "[sound][theme]") {
    auto theme = SoundThemeParser::load_from_string(
        R"({"sounds": {"beep": {"steps": [{ "freq": 1000, "dur": 100 }]}}})");
    REQUIRE(theme.has_value());
    CHECK(theme->sounds.at("beep").steps.at(0).velocity == Approx(0.8f));
}

TEST_CASE("SoundTheme: load_from_file with nonexistent file returns nullopt", "[sound][theme]") {
    CHECK_FALSE(SoundThemeParser::load_from_file("/nonexistent/path/theme.json").has_value());
}

// Tactile sounds: noise, exponential decay, synth-only steps, humanize

static const char* kTactileThemeJson = R"({
    "name": "tactile",
    "sounds": {
        "button_tap": {
            "humanize": { "pitch": 0.04, "vel": 0.12 },
            "steps": [
                { "freq": 3000, "dur": 6, "wave": "square", "output": "buzzer" },
                { "freq": 4000, "dur": 4, "wave": "noise", "vel": 0.4,
                  "env": { "a": 0.3, "d": 3.5, "s": 0, "r": 0, "curve": "exp" } },
                { "freq": 180, "dur": 22, "wave": "sine", "vel": 0.9, "output": "speaker",
                  "sweep": { "target": "freq", "end": 95 },
                  "filter": { "type": "lowpass", "cutoff": 1800 } },
                { "pause": 10 }
            ]
        }
    }
})";

TEST_CASE("SoundTheme: parses noise, exp decay, step output and humanize", "[sound][theme]") {
    auto theme = SoundThemeParser::load_from_string(kTactileThemeJson);
    REQUIRE(theme.has_value());
    const auto& tap = theme->sounds.at("button_tap");
    REQUIRE(tap.steps.size() == 4);

    CHECK(tap.steps[0].output == StepOutput::BUZZER);
    CHECK(tap.steps[1].wave == Waveform::NOISE);
    CHECK(tap.steps[1].envelope.exp_decay);
    CHECK(tap.steps[1].output == StepOutput::ANY);
    CHECK_FALSE(tap.steps[2].envelope.exp_decay);
    CHECK(tap.steps[2].output == StepOutput::SPEAKER);
    CHECK(tap.humanize.pitch == Approx(0.04f));
    CHECK(tap.humanize.vel == Approx(0.12f));
}

TEST_CASE("shape_for_playback: each output keeps its own steps; a buzzer plays noise as square",
          "[sound][theme]") {
    auto tap = SoundThemeParser::load_from_string(kTactileThemeJson)->sounds.at("button_tap");

    auto buzzer = shape_for_playback(tap, false, 1.0f, -1.0f); // humanize is speaker-only
    REQUIRE(buzzer.steps.size() == 3);
    CHECK(buzzer.steps[0].freq_hz == Approx(3000.0f));
    CHECK(buzzer.steps[0].velocity == Approx(0.8f));
    CHECK(buzzer.steps[1].wave == Waveform::SQUARE);
    CHECK(buzzer.steps[1].freq_hz == Approx(4000.0f));
    CHECK(buzzer.steps[2].is_pause);

    auto speaker = shape_for_playback(tap, true, 0.0f, 0.0f);
    REQUIRE(speaker.steps.size() == 3);
    CHECK(speaker.steps[0].wave == Waveform::NOISE);
    CHECK(speaker.steps[1].wave == Waveform::SINE);
    CHECK(speaker.steps[2].is_pause);
}

TEST_CASE("shape_for_playback: humanize scales pitch, sweep, filter and velocity by the draws",
          "[sound][theme]") {
    auto tap = SoundThemeParser::load_from_string(kTactileThemeJson)->sounds.at("button_tap");

    // Full-range draws: pitch +4%, velocity -12%.
    auto played = shape_for_playback(tap, true, 1.0f, -1.0f);
    const auto& body = played.steps[1];
    CHECK(played.steps[2].is_pause);

    // A noise step written without a freq stays unpitched.
    auto unpitched = tap;
    unpitched.steps[1].freq_hz = 0;
    CHECK(shape_for_playback(unpitched, true, 1.0f, 0.0f).steps[0].freq_hz == 0.0f);
    CHECK(body.freq_hz == Approx(180.0f * 1.04f));
    CHECK(body.sweep.end_value == Approx(95.0f * 1.04f));
    CHECK(body.filter.cutoff == Approx(1800.0f * 1.04f));
    CHECK(body.velocity == Approx(0.9f * 0.88f));
    CHECK(played.steps[0].velocity == Approx(0.4f * 0.88f));

    // A sound without humanize plays exactly as written whatever the draws.
    tap.humanize = {};
    auto plain = shape_for_playback(tap, true, 1.0f, 1.0f);
    CHECK(plain.steps[1].freq_hz == Approx(180.0f));
    CHECK(plain.steps[1].velocity == Approx(0.9f));
}

TEST_CASE("Shipped default theme: a soft tap on speakers, the plain click on buzzers",
          "[sound][theme]") {
    auto theme = SoundThemeParser::load_from_file("assets/config/sounds/default.json");
    REQUIRE(theme.has_value());
    const auto& tap = theme->sounds.at("button_tap");

    auto speaker = shape_for_playback(tap, true, 0.0f, 0.0f);
    REQUIRE_FALSE(speaker.steps.empty());
    CHECK(speaker.steps[0].wave == Waveform::NOISE);
    CHECK(tap.humanize.pitch > 0.0f);

    auto buzzer = shape_for_playback(tap, false, 0.0f, 0.0f);
    REQUIRE(buzzer.steps.size() == 1);
    CHECK(buzzer.steps[0].wave == Waveform::SQUARE);
    CHECK(buzzer.steps[0].freq_hz == Approx(4000.0f));
}

TEST_CASE("SoundTheme: every value a theme file sets is held to a playable range",
          "[sound][theme]") {
    // A theme can arrive from a browser (Web Setup), so no field may make a sound
    // endless or the parse large.
    const nlohmann::json wild = {
        {"freq", 440},
        {"dur", 10},
        {"env", {{"a", 1e9}, {"d", -5}, {"s", 7}, {"r", 1e9}}},
        {"lfo", {{"target", "freq"}, {"rate", 1e6}, {"depth", 1e9}}},
        {"filter", {{"type", "lowpass"}, {"cutoff", 1e9}, {"sweep_to", 1e9}}},
        {"sweep", {{"target", "freq"}, {"end", 1e9}}}};
    nlohmann::json long_steps = nlohmann::json::array();
    for (size_t i = 0; i < SoundThemeParser::kMaxSoundSteps + 5; ++i) {
        long_steps.push_back(wild);
    }
    nlohmann::json sounds = nlohmann::json::object();
    sounds["a_long"] = {{"steps", long_steps}, {"repeat", 100000}, {"bpm", 1e6}};
    for (size_t i = 0; i < SoundThemeParser::kMaxThemeSounds + 5; ++i) {
        sounds["s" + std::to_string(i)] = {{"steps", {{{"freq", 440}, {"dur", 10}}}}};
    }
    const auto theme = SoundThemeParser::load_from_string(
        nlohmann::json{{"name", "big"}, {"sounds", sounds}}.dump());
    REQUIRE(theme);
    CHECK(theme->sounds.size() == SoundThemeParser::kMaxThemeSounds);
    REQUIRE(theme->sounds.count("a_long") == 1); // keys parse in order; it comes first
    const SoundDefinition& def = theme->sounds.at("a_long");
    CHECK(def.steps.size() == SoundThemeParser::kMaxSoundSteps);
    CHECK(def.repeat == SoundThemeParser::kMaxSoundRepeat);
    CHECK(def.bpm == 400.0f);
    const SoundStep& st = def.steps.front();
    CHECK(st.envelope.attack_ms == 10000.0f);
    CHECK(st.envelope.decay_ms == 0.0f);
    CHECK(st.envelope.sustain_level == 1.0f);
    CHECK(st.envelope.release_ms == 10000.0f);
    CHECK(st.lfo.rate == SoundThemeParser::kMaxLfoRateHz);
    CHECK(st.lfo.depth == SoundThemeParser::kMaxLfoDepth);
    CHECK(st.filter.cutoff == 20000.0f);
    CHECK(st.filter.sweep_to == 20000.0f);
    CHECK(st.sweep.end_value == 20000.0f);
}

TEST_CASE("SoundTheme: one play of a sound, repeats included, is held to kMaxSoundMs",
          "[sound][theme]") {
    nlohmann::json steps = nlohmann::json::array();
    for (int i = 0; i < 20; ++i) {
        steps.push_back({{"freq", 440}, {"dur", 3000}}); // 60 s in all
    }
    const auto theme = SoundThemeParser::load_from_string(nlohmann::json{
        {"sounds",
         {{"long", {{"steps", steps}}},
          {"looped", {{"steps", {{{"freq", 440}, {"dur", 4000}}}}, {"repeat", 16}}}}}}
                                                              .dump());
    REQUIRE(theme);
    const SoundDefinition& longs = theme->sounds.at("long");
    float total = 0;
    for (const auto& st : longs.steps) {
        total += st.duration_ms;
    }
    CHECK(total <= SoundThemeParser::kMaxSoundMs);
    CHECK(longs.steps.size() == 10);
    // 4 s a pass: seven passes fit in 30 s.
    CHECK(theme->sounds.at("looped").repeat == 7);
}

TEST_CASE("SoundTheme: an amplitude or duty LFO swings at most full scale", "[sound][theme]") {
    // The sequencer adds an amplitude LFO before the volume scales the sound, so a
    // deeper one would play loud at any volume.
    const auto lfo_step = [](const char* target, double depth) {
        return nlohmann::json{{"freq", 440},
                              {"dur", 100},
                              {"lfo", {{"target", target}, {"rate", 5}, {"depth", depth}}}};
    };
    const auto theme = SoundThemeParser::load_from_string(nlohmann::json{
        {"sounds",
         {{"s",
           {{"steps", {lfo_step("amplitude", 50), lfo_step("duty", 3), lfo_step("freq", 400)}}}}}}}
                                                              .dump());
    REQUIRE(theme);
    const auto& steps = theme->sounds.at("s").steps;
    REQUIRE(steps.size() == 3);
    CHECK(steps[0].lfo.depth == 1.0f);
    CHECK(steps[1].lfo.depth == 1.0f);
    CHECK(steps[2].lfo.depth == 400.0f); // a pitch swing in Hz keeps its depth
}
