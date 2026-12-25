// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "../lvgl_test_fixture.h"
#include "../test_helpers/render_source_probe.h"
#include "audio_settings_manager.h"
#include "config.h"
#include "core/update_queue.h"
#include "discovery_wiring.h"
#include "printer_state.h"
#include "render_source_slot.h"
#include "sound_backend.h"
#include "sound_manager.h"
#include "sound_synthesis.h"
#include "sound_theme.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using Catch::Approx;
using helix::audio::shape_for_playback;
using namespace helix;
using nlohmann::json;
using namespace helix::audio;
using helix::audio::RenderSourceSlot;
using helix::test::RenderSourceProbe;
using helix::test::within_one_call;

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

TEST_CASE("SoundTheme: theme without defaults section uses struct defaults", "[sound][theme]") {
    auto theme = SoundThemeParser::load_from_string(
        R"({"sounds": {"beep": {"steps": [{ "freq": 1000, "dur": 100 }]}}})");
    REQUIRE(theme.has_value());
    CHECK(theme->sounds.at("beep").steps.at(0).velocity == Approx(0.8f));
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
    for (const auto& file : std::filesystem::directory_iterator("assets/config/sounds")) {
        CAPTURE(file.path().string());
        const auto shipped = SoundThemeParser::load_from_file(file.path().string());
        REQUIRE(shipped.has_value());
        CHECK_FALSE(shipped->sounds.empty());
    }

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

// The M300 gate is fed by the print job state, and a preset's sound default reaches
// the live audio settings without a restart.

namespace {

class PrintGateFixture : public LVGLTestFixture {
  public:
    PrintGateFixture() {
        state_.init_subjects(false);
        SoundManager::instance().set_printer_busy(false);
    }
    ~PrintGateFixture() override {
        SoundManager::instance().set_printer_busy(false);
        helix::ui::UpdateQueue::instance().drain();
        state_.deinit_subjects();
    }

  protected:
    void print_stats(const char* state) {
        state_.update_from_status(json{{"print_stats", {{"state", state}}}});
    }

  private:
    PrinterState state_;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "A preset's sound default reaches the live setting",
                 "[sound][preset]") {
    auto& audio = AudioSettingsManager::instance();
    audio.init_subjects();
    Config* config = Config::get_instance();
    REQUIRE(config != nullptr);
    audio.set_sounds_enabled(true);
    REQUIRE(audio.get_sounds_enabled());

    config->set<bool>("/sounds_enabled", false);
    reload_settings_after_preset();
    CHECK_FALSE(audio.get_sounds_enabled());

    audio.set_sounds_enabled(true);
}

static constexpr int kSampleRate = 44100;

static float compute_rms(const float* buffer, int num_samples) {
    float sum_sq = 0;
    for (int i = 0; i < num_samples; i++) {
        sum_sq += buffer[i] * buffer[i];
    }
    return std::sqrt(sum_sq / num_samples);
}

// Phase continuity

TEST_CASE("filter_type_from_string reads a name, unknown ones as lowpass", "[sound][synthesis]") {
    const std::pair<const char*, FilterType> rows[] = {
        {"lowpass", FilterType::LOWPASS},
        {"highpass", FilterType::HIGHPASS},
        {"", FilterType::NONE},
        {"unknown_type", FilterType::LOWPASS},
    };
    for (const auto& [name, type] : rows) {
        CAPTURE(name);
        CHECK(filter_type_from_string(name) == type);
    }
}

TEST_CASE("a filter removes most of a tone on the far side of its cutoff", "[sound][synthesis]") {
    for (const auto& [type, freq] :
         {std::pair{FilterType::LOWPASS, 8000.0f}, {FilterType::HIGHPASS, 100.0f}}) {
        CAPTURE(freq);
        std::vector<float> buffer(4410); // 100 ms
        float phase = 0;
        generate_samples(buffer.data(), 4410, kSampleRate, Waveform::SINE, freq, 1.0f, 0.5f, phase);
        const float before = compute_rms(buffer.data(), 4410);

        BiquadFilter filter{};
        compute_biquad_coeffs(filter, type, 1000.0f, kSampleRate);
        apply_filter(filter, buffer.data(), 4410);

        // Under 10% of the energy remains.
        const float after = compute_rms(buffer.data(), 4410);
        CHECK(after * after < before * before * 0.1f);
    }
}

TEST_CASE("adsr_level: exponential release falls from sustain to silence", "[sound][synthesis]") {
    // sustain 0.5 held, release over the last 10ms of a 30ms note
    const float lin_mid = adsr_level(0, 0, 0.5f, 10, false, 25.0f, 30.0f);
    const float exp_mid = adsr_level(0, 0, 0.5f, 10, true, 25.0f, 30.0f);
    CHECK(lin_mid == Approx(0.25f));
    CHECK(exp_mid < 0.1f);
    CHECK(adsr_level(0, 0, 0.5f, 10, true, 30.0f, 30.0f) == Approx(0.0f).margin(1e-4f));
}

// The render source slot the sound backends share (include/render_source_slot.h):
// what clear() promises the owner (prestonbrown/helixscreen#2010), and that it
// keeps the promise without holding a lock across a call
// (prestonbrown/helixscreen#2161). Each backend's own cases pin that it uses
// the slot.

namespace {

constexpr int kRate = 44100;

/// Calls the slot back to back on its own thread: the shape of a render loop
/// on a device that never blocks.
class TightLoop {
  public:
    explicit TightLoop(RenderSourceSlot& slot) : thread_([this, &slot] { run(slot); }) {}
    ~TightLoop() {
        stop();
    }
    TightLoop(const TightLoop&) = delete;
    TightLoop& operator=(const TightLoop&) = delete;
    void stop() {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
    }

  private:
    void run(RenderSourceSlot& slot) {
        float buf[64];
        while (!stop_.load()) {
            slot.call(buf, 64, kRate);
        }
    }

    // Declared before the thread: members are initialized in this order, and
    // the thread reads stop_ from its first instruction.
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

} // namespace

TEST_CASE("RenderSourceSlot: clear() returns within one call under a loop that never blocks",
          "[sound][render_source_slot][2161]") {
    RenderSourceProbe probe;
    RenderSourceSlot slot;
    slot.set(probe.source());
    TightLoop loop(slot);

    // A finished call behind it and one in flight: the clear has one whole
    // call in front of it and a measured length to compare with.
    REQUIRE(probe.wait_for_call_in_flight());

    const int calls_before = probe.calls();
    const auto clear_started = std::chrono::steady_clock::now();
    slot.clear();
    const auto clear_wait = std::chrono::steady_clock::now() - clear_started;
    CHECK(probe.cleared_within_one_call(clear_wait, calls_before));

    // The owner frees what the source captured the moment clear() returns.
    CHECK(probe.captured_gone());
    CHECK_FALSE(probe.in_call());
    const int calls_at_clear = probe.calls();
    CHECK(probe.no_call_after(calls_at_clear));

    // Nothing runs once the slot is cleared, though the loop keeps asking.
    float buf[4] = {};
    CHECK_FALSE(slot.call(buf, 4, kRate));
    CHECK(slot.empty());
}

// A thread can sit inside a call on one slot and clear another. Only a call
// on the slot being cleared is its own.
TEST_CASE(
    "RenderSourceSlot: a clear() of one slot from inside another slot's call waits out that slot's "
    "call",
    "[sound][render_source_slot]") {
    RenderSourceProbe probe;
    RenderSourceSlot cleared;
    RenderSourceSlot outer;
    cleared.set(probe.source());
    TightLoop loop(cleared);

    std::chrono::nanoseconds clear_wait{};
    int calls_before = 0;
    float buf[64] = {};
    outer.set([&](float*, size_t, int) {
        calls_before = probe.calls();
        const auto started = std::chrono::steady_clock::now();
        cleared.clear();
        clear_wait = std::chrono::steady_clock::now() - started;
    });
    REQUIRE(probe.wait_for_call_in_flight());

    // Inside this call on the other slot, the slot the loop drives is cleared.
    CHECK(outer.call(buf, 64, kRate));

    CHECK(probe.cleared_within_one_call(clear_wait, calls_before));
    CHECK(probe.captured_gone());
    CHECK_FALSE(probe.in_call());
}

// Two callers on one slot. A clear() asked from inside one caller's call
// cannot wait for that call, which ends only once the clear returns, and
// waits for the other's.
TEST_CASE("RenderSourceSlot: a clear() from inside a call waits out another caller's call",
          "[sound][render_source_slot]") {
    RenderSourceSlot slot;
    const auto clearer = std::this_thread::get_id();
    // The other caller's call ends only once the clear has been asked for and
    // has had time to start waiting, so the clear has that call in front of
    // it whatever the scheduling.
    std::atomic<bool> other_in_call{false};
    std::atomic<bool> clear_asked{false};
    std::atomic<bool> captured_gone{false};
    std::chrono::nanoseconds clear_wait{};
    bool other_in_call_when_clear_returned = true;
    bool captured_gone_inside_the_call = true;
    // The capture lives in the source only: the slot's copy, and the copy
    // each call runs on.
    slot.set([&slot, clearer, &other_in_call, &clear_asked, &captured_gone, &clear_wait,
              &other_in_call_when_clear_returned, &captured_gone_inside_the_call,
              captured = std::make_shared<RenderSourceProbe::Captured>(captured_gone)](
                 float*, size_t, int) {
        if (std::this_thread::get_id() != clearer) {
            other_in_call = true;
            const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (!clear_asked.load() && std::chrono::steady_clock::now() < give_up) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            other_in_call = false;
            return;
        }
        const auto started = std::chrono::steady_clock::now();
        clear_asked = true;
        slot.clear();
        clear_wait = std::chrono::steady_clock::now() - started;
        // Read while this call still holds its copy of the source.
        other_in_call_when_clear_returned = other_in_call.load();
        captured_gone_inside_the_call = captured_gone.load();
    });
    TightLoop loop(slot);
    const auto in_call_by = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!other_in_call.load() && std::chrono::steady_clock::now() < in_call_by) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    REQUIRE(other_in_call.load());

    float buf[64] = {};
    CHECK(slot.call(buf, 64, kRate));

    // The other caller's call was waited out, and this call's own copy of the
    // source lived until the call returned.
    CHECK(within_one_call(clear_wait, std::chrono::milliseconds(20)));
    CHECK_FALSE(other_in_call_when_clear_returned);
    CHECK_FALSE(captured_gone_inside_the_call);
    const auto gone_by = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!captured_gone.load() && std::chrono::steady_clock::now() < gone_by) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(captured_gone.load());
}
