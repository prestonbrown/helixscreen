// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/thread_wakes.h"
#include "../ui_test_utils.h"
#include "audio_settings_manager.h"
#include "note_event.h"
#include "settings_manager.h"
#include "sound_sequencer.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>

#include "../catch_amalgamated.hpp"

using namespace helix;
using Catch::Approx;

// ============================================================================
// MockBackend: records all set_tone() and silence() calls with timestamps
// ============================================================================

// Anonymous namespace gives this MockBackend internal linkage. Without it, the
// linker would merge this definition with the differently-laid-out MockBackend
// in test_sound_polyphony.cpp (an ODR violation): the virtual set_tone()
// dispatched through SoundSequencer would run the wrong class's body and write
// floats over this object's std::mutex, deadlocking get_tones() forever.
namespace {

class MockBackend : public SoundBackend {
  public:
    struct ToneEvent {
        float freq_hz;
        float amplitude;
        float duty_cycle;
        std::chrono::steady_clock::time_point timestamp;
    };

    struct SilenceEvent {
        std::chrono::steady_clock::time_point timestamp;
    };

    mutable std::mutex mutex;
    std::vector<ToneEvent> tone_events;
    std::vector<SilenceEvent> silence_events;
    bool amp_support = true;

    // Sequencer tick interval to report (drives its sleep): set above 1.0 to
    // emulate a floor-limited backend like PWM (20) or M300 (50).
    float min_tick_ms_value = 1.0f;

    float min_tick_ms() const override {
        return min_tick_ms_value;
    }

    void set_tone(float freq_hz, float amplitude, float duty_cycle) override {
        std::lock_guard<std::mutex> lock(mutex);
        tone_events.push_back({freq_hz, amplitude, duty_cycle, std::chrono::steady_clock::now()});
    }

    void silence() override {
        std::lock_guard<std::mutex> lock(mutex);
        silence_events.push_back({std::chrono::steady_clock::now()});
    }

    bool supports_amplitude() const override {
        return amp_support;
    }

    // Helpers for tests
    size_t tone_count() const {
        std::lock_guard<std::mutex> lock(mutex);
        return tone_events.size();
    }

    size_t silence_count() const {
        std::lock_guard<std::mutex> lock(mutex);
        return silence_events.size();
    }

    std::vector<ToneEvent> get_tones() const {
        std::lock_guard<std::mutex> lock(mutex);
        return tone_events;
    }

    std::vector<SilenceEvent> get_silences() const {
        std::lock_guard<std::mutex> lock(mutex);
        return silence_events;
    }

    void clear() {
        std::lock_guard<std::mutex> lock(mutex);
        tone_events.clear();
        silence_events.clear();
    }

    // --- device park/wake accounting ---
    // The sequencer is the only thing that opens and closes the audio device.
    // Counting the calls is how a test can tell "parked at idle" apart from
    // "held open forever", which is otherwise invisible without real hardware.
    std::atomic<int> suspend_calls{0};
    std::atomic<int> resume_calls{0};

    void suspend() override {
        suspend_calls.fetch_add(1);
    }

    void resume() override {
        resume_calls.fetch_add(1);
    }
};

/// A note-event backend (the SDL/ALSA/PCM-pipe shape) that records every note
/// published on voice 0. `waveforms` picks speaker or buzzer output class.
class NoteRecordingBackend : public SoundBackend {
  public:
    explicit NoteRecordingBackend(bool waveforms) : waveforms_(waveforms) {}

    void set_tone(float, float, float) override {}
    void silence() override {}
    bool supports_waveforms() const override {
        return waveforms_;
    }
    bool supports_note_events() const override {
        return true;
    }
    void publish_note(int slot, const NoteEvent& event) override {
        if (slot != 0 || event.velocity <= 0)
            return;
        std::lock_guard<std::mutex> lock(mutex_);
        notes_.push_back(event);
    }
    std::vector<NoteEvent> notes() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return notes_;
    }

  private:
    bool waveforms_;
    mutable std::mutex mutex_;
    std::vector<NoteEvent> notes_;
};

} // namespace

// ============================================================================
// Helpers
// ============================================================================

static SoundDefinition make_tone(float freq, float dur_ms, float vel = 0.8f) {
    SoundStep step;
    step.freq_hz = freq;
    step.duration_ms = dur_ms;
    step.velocity = vel;
    step.wave = Waveform::SQUARE;
    step.envelope = {0, 0, 1.0f, 0}; // flat envelope (all times 0)
    step.is_pause = false;

    SoundDefinition def;
    def.name = "test_tone";
    def.steps.push_back(step);
    def.repeat = 1;
    return def;
}

static SoundDefinition make_multi_step(std::vector<std::pair<float, float>> freq_dur_pairs) {
    SoundDefinition def;
    def.name = "test_multi";
    def.repeat = 1;
    for (auto& [freq, dur] : freq_dur_pairs) {
        SoundStep step;
        step.freq_hz = freq;
        step.duration_ms = dur;
        step.velocity = 0.8f;
        step.wave = Waveform::SQUARE;
        step.envelope = {0, 0, 1.0f, 0};
        step.is_pause = false;
        def.steps.push_back(step);
    }
    return def;
}

// Wait for playback to finish with timeout.
// First waits for playing to start, then waits for it to end.
/// The sequencer scales every amplitude by AudioSettingsManager's volume, which
/// reads a subject that only exists after init_subjects(). Setting the volume
/// before then leaves it at 0, so every amplitude this file measures reads 0.
static void set_full_volume() {
    lv_init_safe();
    SettingsManager::instance().init_subjects();
    AudioSettingsManager::instance().set_volume(100);
}

/// Waits until the sequencer has played everything queued. The deadline only
/// bounds a hang; a loaded machine can take seconds to schedule the thread.
static bool wait_until_done(SoundSequencer& seq, int timeout_ms = 30000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!seq.is_idle()) {
        if (std::chrono::steady_clock::now() > deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
}

// ============================================================================
// 1. Single tone step: correct freq sent to backend, silenced after duration
// ============================================================================

/// A started sequencer over a recording backend, shut down after the case.
struct StartedSequencer {
    std::shared_ptr<MockBackend> backend = std::make_shared<MockBackend>();
    SoundSequencer seq{backend};
    StartedSequencer() {
        seq.start();
    }
    ~StartedSequencer() {
        seq.shutdown();
    }
};

struct FullVolume {
    FullVolume() {
        set_full_volume();
    }
};

/// The same at full volume, set before the sequencer starts, for the cases that
/// measure amplitude.
struct LoudSequencer : FullVolume, StartedSequencer {};

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: single tone step plays correct freq",
                 "[sound][sequencer][slow]") {
    auto sound = make_tone(1000.0f, 100.0f);
    seq.play(sound);

    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() > 0);

    // Pacing guard: a 100ms tone ticked at the backend's ~1ms min interval
    // yields ~100-200 events. A runaway spin (sleep computed as ~0) would flood
    // the backend with orders of magnitude more. Bound generously so slow CI
    // runners pass, but tight enough to catch a real pacing regression.
    CHECK(tones.size() < 5000);

    // All tone events should be at ~1000 Hz
    for (auto& t : tones) {
        CHECK(t.freq_hz == Approx(1000.0f).margin(1.0f));
    }

    // Should have been silenced after completion
    CHECK(backend->silence_count() > 0);
}

// ============================================================================
// 2. Multi-step sequence: steps play in order
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: multi-step sequence plays in order",
                 "[sound][sequencer][slow]") {
    // Use longer durations so we get enough events per step
    auto sound = make_multi_step({{500.0f, 80.0f}, {1000.0f, 80.0f}, {1500.0f, 80.0f}});
    seq.play(sound);

    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() > 3);

    // Find the frequency sequence: should see 500, then 1000, then 1500
    bool saw_500 = false;
    bool saw_1000_after_500 = false;
    bool saw_1500_after_1000 = false;

    for (auto& t : tones) {
        float f = t.freq_hz;
        if (!saw_500 && f == Approx(500.0f).margin(2.0f)) {
            saw_500 = true;
        } else if (saw_500 && !saw_1000_after_500 && f == Approx(1000.0f).margin(2.0f)) {
            saw_1000_after_500 = true;
        } else if (saw_1000_after_500 && !saw_1500_after_1000 &&
                   f == Approx(1500.0f).margin(2.0f)) {
            saw_1500_after_1000 = true;
        }
    }

    CHECK(saw_500);
    CHECK(saw_1000_after_500);
    CHECK(saw_1500_after_1000);
}

// ============================================================================
// 3. Pause step: silence() called, correct duration gap
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: pause step produces silence",
                 "[sound][sequencer][slow]") {
    // tone -> pause -> tone
    SoundDefinition def;
    def.name = "pause_test";
    def.repeat = 1;

    SoundStep tone1;
    tone1.freq_hz = 1000;
    tone1.duration_ms = 80;
    tone1.velocity = 0.8f;
    tone1.envelope = {0, 0, 1.0f, 0};
    def.steps.push_back(tone1);

    SoundStep pause;
    pause.is_pause = true;
    pause.duration_ms = 80;
    pause.freq_hz = 0;
    // Pause needs envelope times to make total_ms work (env_min=0, dur=80)
    pause.envelope = {0, 0, 0, 0};
    def.steps.push_back(pause);

    SoundStep tone2;
    tone2.freq_hz = 2000;
    tone2.duration_ms = 80;
    tone2.velocity = 0.8f;
    tone2.envelope = {0, 0, 1.0f, 0};
    def.steps.push_back(tone2);

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    // During the pause, silence() should have been called
    CHECK(backend->silence_count() > 0);

    // Should see tone events for both 1000 Hz and 2000 Hz
    auto tones = backend->get_tones();
    bool has_1000 = false, has_2000 = false;
    for (auto& t : tones) {
        if (t.freq_hz == Approx(1000.0f).margin(2.0f))
            has_1000 = true;
        if (t.freq_hz == Approx(2000.0f).margin(2.0f))
            has_2000 = true;
    }
    CHECK(has_1000);
    CHECK(has_2000);
}

// ============================================================================
// 3b. Audible floor: steps shorter than min_tick_ms are stretched to the tick
// ============================================================================

// The sequencer can only advance a step on a tick, and it sleeps the
// backend's min_tick_ms() between ticks — so every step sounds for at least
// one full tick interval. That quantization IS the audible floor the PWM
// backend leans on (its min_tick_ms is the floor): without it, a sub-floor
// tone+rest pair would be a click, not a beep. This pins the mechanism with
// mock floors, so a refactor that decouples step advancement from the tick
// interval goes red here before the piezo regresses on hardware.
TEST_CASE("SoundSequencer: sub-floor steps are stretched to the min_tick_ms interval",
          "[sound][sequencer][slow]") {
    auto run_sub_floor_pair = [](float floor_ms) {
        auto backend = std::make_shared<MockBackend>();
        backend->min_tick_ms_value = floor_ms;
        SoundSequencer seq(backend);
        seq.start();

        // 10 ms tone + 10 ms rest: both steps below every floor used here.
        SoundDefinition def;
        def.name = "sub_floor";
        def.repeat = 1;

        SoundStep tone;
        tone.freq_hz = 1000;
        tone.duration_ms = 10;
        tone.velocity = 0.8f;
        tone.envelope = {0, 0, 1.0f, 0};
        def.steps.push_back(tone);

        SoundStep rest;
        rest.is_pause = true;
        rest.duration_ms = 10;
        rest.freq_hz = 0;
        rest.envelope = {0, 0, 0, 0};
        def.steps.push_back(rest);

        seq.play(def);
        REQUIRE(wait_until_done(seq));
        seq.shutdown();

        auto tones = backend->get_tones();
        auto silences = backend->get_silences();
        REQUIRE(tones.size() > 0);
        REQUIRE(silences.size() > 0);

        // The tone rings from its first set_tone until the first silence
        // (the rest step's advance_step). With steps advancing only on
        // ticks, that span is at least one tick interval, minus scheduling
        // slack for the wake lateness a loaded runner adds.
        auto span_ms = std::chrono::duration_cast<std::chrono::milliseconds>(silences[0].timestamp -
                                                                             tones[0].timestamp)
                           .count();
        return static_cast<float>(span_ms);
    };

    // The PWM floor: a 10 ms tone rings for ~a full 20 ms tick.
    float span_at_20 = run_sub_floor_pair(20.0f);
    CHECK(span_at_20 >= 15.0f);

    // Control: raising the floor must stretch the same tone further — this
    // is what fails if step advancement stops tracking the tick interval.
    float span_at_50 = run_sub_floor_pair(50.0f);
    CHECK(span_at_50 >= 45.0f);
}

// ============================================================================
// 4. ADSR attack: amplitude ramps from 0 to ~1.0 during attack phase
// ============================================================================

TEST_CASE_METHOD(LoudSequencer, "SoundSequencer: ADSR attack ramps amplitude up",
                 "[sound][sequencer][slow]") {
    SoundStep step;
    step.freq_hz = 1000;
    // Longer duration and attack — CI runners can be slow to deliver the
    // first sequencer tick. With a 200ms attack on an overloaded runner the
    // first captured tone can already be past the attack phase. A 600ms
    // attack plus 1200ms total duration leaves plenty of headroom while still
    // keeping the test comfortably under 2s.
    step.duration_ms = 1200;
    step.velocity = 1.0f;
    step.wave = Waveform::SQUARE;
    step.envelope = {600, 0, 1.0f, 0}; // 600ms attack, sustain=1

    SoundDefinition def;
    def.name = "adsr_attack";
    def.steps.push_back(step);
    def.repeat = 1;

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() >= 5);

    // Envelope must ramp UP during the attack phase: any tone captured well
    // before attack end (<300ms, half the attack window) should be measurably
    // quieter than any tone captured after sustain begins. Comparing against
    // the FIRST tone alone is flaky because thread-startup latency can push
    // tones[0] past the attack phase on slow CI runners; comparing samples
    // across the whole attack-to-sustain arc is the real invariant.
    auto start_time = tones[0].timestamp;
    auto elapsed_ms = [&](const MockBackend::ToneEvent& t) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp - start_time)
            .count();
    };

    float min_attack_amp = 2.0f; // impossibly high sentinel
    for (const auto& t : tones) {
        if (elapsed_ms(t) < 300) {
            min_attack_amp = std::min(min_attack_amp, t.amplitude);
        }
    }

    // Events well past the attack phase (>800ms) should be at full amplitude.
    bool found_full = false;
    float max_sustain_amp = 0.0f;
    for (const auto& t : tones) {
        if (elapsed_ms(t) > 800) {
            max_sustain_amp = std::max(max_sustain_amp, t.amplitude);
            if (t.amplitude > 0.8f) {
                found_full = true;
            }
        }
    }
    CHECK(found_full);
    CHECK(max_sustain_amp > 0.8f);

    // The envelope *must* be ramping: the quietest attack-window sample must
    // be lower than the loudest sustain-window sample. This works even if the
    // very first tick lands halfway through attack.
    if (min_attack_amp <= 1.0f) {
        CHECK(min_attack_amp < max_sustain_amp);
    }
}

// ============================================================================
// 5. ADSR decay: amplitude drops from 1.0 toward sustain level
// ============================================================================

TEST_CASE_METHOD(LoudSequencer, "SoundSequencer: ADSR decay drops amplitude toward sustain",
                 "[sound][sequencer][slow]") {
    SoundStep step;
    step.freq_hz = 1000;
    step.duration_ms = 600;
    step.velocity = 1.0f;
    step.wave = Waveform::SQUARE;
    // Quick attack, long decay to low sustain
    step.envelope = {10, 300, 0.2f, 10};

    SoundDefinition def;
    def.name = "adsr_decay";
    def.steps.push_back(step);
    def.repeat = 1;

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() >= 5);

    // Find events in the decay phase and sustain phase
    auto start_time = tones[0].timestamp;
    bool found_decay = false;
    bool found_sustain = false;

    for (auto& t : tones) {
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp - start_time).count();

        // In the middle of decay (50-200ms): amplitude should be between
        // sustain(0.2) and peak(1.0)
        if (elapsed > 50 && elapsed < 200 && t.amplitude > 0.25f && t.amplitude < 0.95f) {
            found_decay = true;
        }
        // In sustain phase (>350ms): amplitude should be near 0.2
        if (elapsed > 400 && elapsed < 550 && t.amplitude < 0.4f) {
            found_sustain = true;
        }
    }

    CHECK(found_decay);
    CHECK(found_sustain);
}

// ============================================================================
// 6. ADSR sustain: amplitude holds at sustain level
// ============================================================================

TEST_CASE_METHOD(LoudSequencer, "SoundSequencer: ADSR sustain holds amplitude",
                 "[sound][sequencer][slow]") {
    SoundStep step;
    step.freq_hz = 1000;
    step.duration_ms = 500;
    step.velocity = 1.0f;
    step.wave = Waveform::SQUARE;
    // Quick attack+decay, then sustain at 0.6 for most of duration
    step.envelope = {10, 20, 0.6f, 10};

    SoundDefinition def;
    def.name = "adsr_sustain";
    def.steps.push_back(step);
    def.repeat = 1;

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() >= 5);

    // Events in the sustain phase (50ms to 450ms) should be near 0.6
    auto start_time = tones[0].timestamp;
    int sustain_samples = 0;
    int near_sustain = 0;

    for (auto& t : tones) {
        auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp - start_time).count();

        if (elapsed > 60 && elapsed < 440) {
            sustain_samples++;
            if (t.amplitude > 0.4f && t.amplitude < 0.8f) {
                near_sustain++;
            }
        }
    }

    REQUIRE(sustain_samples > 0);
    float ratio = static_cast<float>(near_sustain) / sustain_samples;
    CHECK(ratio > 0.7f);
}

// ============================================================================
// 7. ADSR release: amplitude fades to 0 at end of step
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: ADSR release fades amplitude to zero",
                 "[sound][sequencer][slow]") {
    SoundStep step;
    step.freq_hz = 1000;
    step.duration_ms = 400;
    step.velocity = 1.0f;
    step.wave = Waveform::SQUARE;
    // Short attack, sustain 0.8, long release (200ms)
    step.envelope = {10, 0, 0.8f, 200};

    SoundDefinition def;
    def.name = "adsr_release";
    def.steps.push_back(step);
    def.repeat = 1;

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() >= 5);

    // The last quarter of events should show generally decreasing amplitude
    // since the release phase occupies the last 200ms of a 400ms step.
    size_t release_start_idx = tones.size() / 2; // roughly where release begins
    int decreases = 0;
    int comparisons = 0;

    for (size_t i = release_start_idx + 1; i < tones.size(); i++) {
        comparisons++;
        if (tones[i].amplitude < tones[i - 1].amplitude + 0.01f) {
            decreases++;
        }
    }

    // Most samples in release phase should show non-increasing amplitude
    REQUIRE(comparisons > 0);
    float dec_ratio = static_cast<float>(decreases) / comparisons;
    CHECK(dec_ratio > 0.7f);

    // Last events should have low amplitude (near end of release)
    CHECK(tones.back().amplitude < 0.5f);
}

// ============================================================================
// 8. LFO on frequency: freq oscillates around base frequency
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: LFO modulates frequency",
                 "[sound][sequencer][slow]") {
    SoundStep step;
    step.freq_hz = 1000;
    step.duration_ms = 500; // long enough for several LFO cycles
    step.velocity = 0.8f;
    step.wave = Waveform::SQUARE;
    step.envelope = {0, 0, 1.0f, 0};
    // LFO on freq: 5 Hz rate, +-200 Hz depth
    step.lfo = {"freq", 5.0f, 200.0f};

    SoundDefinition def;
    def.name = "lfo_freq";
    def.steps.push_back(step);
    def.repeat = 1;

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() >= 5);

    float min_freq = 999999, max_freq = 0;
    for (auto& t : tones) {
        min_freq = std::min(min_freq, t.freq_hz);
        max_freq = std::max(max_freq, t.freq_hz);
    }

    // Freq should oscillate: some below 1000, some above 1000
    CHECK(min_freq < 950.0f);
    CHECK(max_freq > 1050.0f);
    // Should stay within the LFO depth range
    CHECK(min_freq > 700.0f);
    CHECK(max_freq < 1300.0f);
}

// ============================================================================
// 9. LFO on amplitude: amplitude modulates
// ============================================================================

TEST_CASE_METHOD(LoudSequencer, "SoundSequencer: LFO modulates amplitude",
                 "[sound][sequencer][slow]") {
    SoundStep step;
    step.freq_hz = 1000;
    step.duration_ms = 500;
    step.velocity = 0.8f;
    step.wave = Waveform::SQUARE;
    step.envelope = {0, 0, 1.0f, 0};
    // LFO on amplitude: 5 Hz rate, 0.4 depth
    step.lfo = {"amplitude", 5.0f, 0.4f};

    SoundDefinition def;
    def.name = "lfo_amp";
    def.steps.push_back(step);
    def.repeat = 1;

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() >= 5);

    float min_amp = 999, max_amp = 0;
    for (auto& t : tones) {
        min_amp = std::min(min_amp, t.amplitude);
        max_amp = std::max(max_amp, t.amplitude);
    }

    // Amplitude should vary: base is 0.8, LFO depth 0.4
    // Range: 0.8 - 0.4 = 0.4 to 0.8 + 0.4 = 1.0 (clamped)
    CHECK(min_amp < 0.7f);
    CHECK(max_amp > 0.6f);
}

// ============================================================================
// 10. Sweep on frequency: freq interpolates from start to end
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: sweep interpolates frequency",
                 "[sound][sequencer][slow]") {
    SoundStep step;
    step.freq_hz = 500;
    step.duration_ms = 300;
    step.velocity = 0.8f;
    step.wave = Waveform::SQUARE;
    step.envelope = {0, 0, 1.0f, 0};
    step.sweep = {"freq", 2000.0f}; // sweep from 500 to 2000

    SoundDefinition def;
    def.name = "sweep_freq";
    def.steps.push_back(step);
    def.repeat = 1;

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() >= 3);

    // First events should be near 500 Hz
    CHECK(tones[0].freq_hz < 900.0f);
    // Last events should be near 2000 Hz
    CHECK(tones.back().freq_hz > 1200.0f);

    // Should be generally increasing
    int increases = 0;
    for (size_t i = 1; i < tones.size(); i++) {
        if (tones[i].freq_hz >= tones[i - 1].freq_hz - 1.0f)
            increases++;
    }
    float increase_ratio = static_cast<float>(increases) / (tones.size() - 1);
    CHECK(increase_ratio > 0.8f);
}

// ============================================================================
// 11. Priority: EVENT sound replaces UI sound
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: EVENT priority replaces UI sound",
                 "[sound][sequencer][slow]") {
    // Play a long UI sound
    auto ui_sound = make_tone(500.0f, 1000.0f);
    seq.play(ui_sound, SoundPriority::UI);

    // The sequencer picks the request up on its own thread; wait for it.
    REQUIRE(UITest::wait_until([&] { return seq.is_playing(); }));

    // Interrupt with EVENT priority
    auto event_sound = make_tone(2000.0f, 100.0f);
    seq.play(event_sound, SoundPriority::EVENT);

    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();

    // Should see 2000 Hz events (the EVENT sound played)
    bool saw_event_freq = false;
    for (auto& t : tones) {
        if (t.freq_hz == Approx(2000.0f).margin(2.0f)) {
            saw_event_freq = true;
            break;
        }
    }
    CHECK(saw_event_freq);
}

// ============================================================================
// 12. Priority: UI sound does NOT replace EVENT sound
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: UI priority does NOT replace EVENT sound",
                 "[sound][sequencer][slow]") {
    // Play a long EVENT sound
    auto event_sound = make_tone(2000.0f, 300.0f);
    seq.play(event_sound, SoundPriority::EVENT);

    // The EVENT sound must be established before the UI sound is offered,
    // otherwise both are queued together and no priority decision is exercised.
    REQUIRE(UITest::wait_until([&] { return seq.is_playing(); }));

    // Try to play UI sound - should be dropped
    backend->clear();
    auto ui_sound = make_tone(500.0f, 100.0f);
    seq.play(ui_sound, SoundPriority::UI);

    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();

    // All events after the clear should still be 2000 Hz (the UI sound was dropped)
    for (auto& t : tones) {
        CHECK(t.freq_hz == Approx(2000.0f).margin(2.0f));
    }
}

// ============================================================================
// 13. Priority: ALARM replaces everything
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: ALARM replaces EVENT sound",
                 "[sound][sequencer][slow]") {
    // Play a long EVENT sound
    auto event_sound = make_tone(2000.0f, 1000.0f);
    seq.play(event_sound, SoundPriority::EVENT);

    REQUIRE(UITest::wait_until([&] { return seq.is_playing(); }));

    // Interrupt with ALARM
    auto alarm = make_tone(3000.0f, 100.0f);
    seq.play(alarm, SoundPriority::ALARM);

    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();

    // Should see 3000 Hz events
    bool saw_alarm = false;
    for (auto& t : tones) {
        if (t.freq_hz == Approx(3000.0f).margin(2.0f)) {
            saw_alarm = true;
            break;
        }
    }
    CHECK(saw_alarm);
}

// ============================================================================
// 14. Repeat: sequence plays N times
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: repeat plays sequence N times",
                 "[sound][sequencer][slow]") {
    auto sound = make_tone(1000.0f, 80.0f);
    sound.repeat = 3;

    seq.play(sound);
    REQUIRE(wait_until_done(seq));

    auto silences = backend->get_silences();

    // With 3 repeats: silence between repeat 1->2, 2->3, and final end_playback
    // Plus step boundary silences = at least 3
    CHECK(silences.size() >= 3);

    // Total playback should be ~3x a single repeat
    auto tones = backend->get_tones();
    CHECK(tones.size() > 5);
}

// ============================================================================
// 15. stop(): playback halts, backend silenced
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: stop halts playback and silences",
                 "[sound][sequencer][slow]") {
    auto sound = make_tone(1000.0f, 2000.0f); // 2 second sound
    seq.play(sound);

    REQUIRE(UITest::wait_until([&] { return seq.is_playing(); }));

    seq.stop();

    // stop() only raises a flag; the sequencer thread halts on its next pass.
    CHECK(UITest::wait_until([&] { return !seq.is_playing(); }));

    // Backend should have been silenced
    CHECK(backend->silence_count() > 0);
}

// ============================================================================
// 16. is_playing(): true during playback, false after
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: is_playing reflects playback state",
                 "[sound][sequencer][slow]") {
    CHECK_FALSE(seq.is_playing());

    auto sound = make_tone(1000.0f, 200.0f);
    seq.play(sound);

    CHECK(UITest::wait_until([&] { return seq.is_playing(); }));

    REQUIRE(wait_until_done(seq));
    CHECK_FALSE(seq.is_playing());
}

// ============================================================================
// 17. play() is non-blocking (returns immediately)
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: play is non-blocking",
                 "[sound][sequencer][slow]") {
    auto sound = make_tone(1000.0f, 1000.0f);

    auto start = std::chrono::steady_clock::now();
    seq.play(sound);
    auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                       std::chrono::steady_clock::now() - start)
                       .count();

    // play() should return in well under 10ms
    CHECK(elapsed < 10);

    seq.stop();
}

// ============================================================================
// 18. Rapid play() calls: last one wins for same priority
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: rapid play calls - last wins",
                 "[sound][sequencer][slow]") {
    // Fire off several play calls rapidly (all UI priority)
    seq.play(make_tone(500.0f, 300.0f));
    seq.play(make_tone(1000.0f, 300.0f));
    seq.play(make_tone(1500.0f, 300.0f));
    seq.play(make_tone(2000.0f, 200.0f)); // this one should end up playing

    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() > 0);

    // The 2000 Hz sound should have been played (last queued, same priority)
    bool saw_2000 = false;
    for (auto& t : tones) {
        if (t.freq_hz == Approx(2000.0f).margin(2.0f)) {
            saw_2000 = true;
            break;
        }
    }
    CHECK(saw_2000);
}

// ============================================================================
// 19. Empty sequence: no crash, no playback
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: empty sequence does not crash",
                 "[sound][sequencer][slow]") {
    // The loop parks the device before its first tick, so a suspend proves the
    // sequencer thread is running and will see whatever is queued next.
    REQUIRE(UITest::wait_until([&] { return backend->suspend_calls.load() >= 1; }));

    SoundDefinition empty;
    empty.name = "empty";
    empty.repeat = 1;
    // No steps

    seq.play(empty);

    // An empty definition produces no backend traffic and leaves no state to
    // observe, so there is no barrier to wait on and this window is
    // best-effort. It rests on the wait above: the loop is already running and
    // play() signals its condition variable, so a sequencer that mishandled an
    // empty step list would reach the backend well inside this window.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    CHECK_FALSE(seq.is_playing());
    CHECK(backend->tone_count() == 0);
}

// ============================================================================
// 20. Zero-duration step: skipped gracefully
// ============================================================================

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: zero-duration step is skipped",
                 "[sound][sequencer][slow]") {
    SoundDefinition def;
    def.name = "zero_dur";
    def.repeat = 1;

    SoundStep zero_step;
    zero_step.freq_hz = 500;
    zero_step.duration_ms = 0;
    zero_step.velocity = 0.8f;
    zero_step.envelope = {0, 0, 1.0f, 0};
    def.steps.push_back(zero_step);

    SoundStep normal_step;
    normal_step.freq_hz = 1000;
    normal_step.duration_ms = 100;
    normal_step.velocity = 0.8f;
    normal_step.envelope = {0, 0, 1.0f, 0};
    def.steps.push_back(normal_step);

    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    bool saw_1000 = false;
    for (auto& t : tones) {
        if (t.freq_hz == Approx(1000.0f).margin(2.0f)) {
            saw_1000 = true;
            break;
        }
    }
    CHECK(saw_1000);
}

// ============================================================================
// Device park lifecycle
// ============================================================================
//
// The backend opens the audio device in initialize(); the sequencer owns when it
// is parked. A printer with sounds turned off never plays anything, so if the
// first park only happened after a sound finished, the device would stay open
// for the whole process lifetime — ALSA writing silence every period, Android
// holding an AudioTrack (the #1253 spam).

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: parks the device before any sound plays",
                 "[sound][sequencer][device_park]") {
    // The loop must park without ever being asked to play.
    REQUIRE(UITest::wait_until([&] { return backend->suspend_calls.load() >= 1; }));

    // The park is the barrier for this one: it has happened, and no sound has
    // been requested, so a resume here would be the device being held open.
    CHECK(backend->resume_calls.load() == 0);
}

#ifdef __linux__
TEST_CASE("SoundSequencer: an idle sequencer sleeps until it is asked for something",
          "[sound][sequencer][device_park]") {
    auto backend = std::make_shared<MockBackend>();
    SoundSequencer seq(backend);
    const auto fresh = helix::test::threads_started_by([&] { seq.start(); });
    REQUIRE(fresh.size() == 1);
    REQUIRE(UITest::wait_until([&] { return backend->suspend_calls.load() >= 1; }));

    const long start = helix::test::thread_voluntary_switches(fresh[0]);
    REQUIRE(start >= 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    // Each switch is a wake: a polling wait shows tens here, a blocking one none.
    CHECK(helix::test::thread_voluntary_switches(fresh[0]) - start <= 2);

    seq.play(make_tone(1000.0f, 20.0f));
    CHECK(wait_until_done(seq));
    seq.shutdown();
}
#endif

TEST_CASE_METHOD(StartedSequencer,
                 "SoundSequencer: wakes the device to play and parks it again after",
                 "[sound][sequencer][device_park][slow]") {
    REQUIRE(UITest::wait_until([&] { return backend->suspend_calls.load() >= 1; }));

    const int suspends_before = backend->suspend_calls.load();

    auto sound = make_tone(1000.0f, 60.0f);
    seq.play(sound);
    REQUIRE(wait_until_done(seq));

    // Woke to play...
    CHECK(backend->resume_calls.load() >= 1);
    CHECK(backend->tone_count() > 0);

    // ...and parked again once the queue drained.
    CHECK(UITest::wait_until([&] { return backend->suspend_calls.load() > suspends_before; }));
}

// ============================================================================
// External tick handover
// ============================================================================
//
// SoundManager frees the TrackerPlayer the tick callback points at as soon as
// set_external_tick(nullptr) returns, so the call must not return while the
// sequencer thread is still inside the old callback.

TEST_CASE_METHOD(StartedSequencer,
                 "SoundSequencer: clearing the external tick waits out a tick in flight",
                 "[sound][sequencer][threading]") {
    std::atomic<bool> in_tick{false};
    std::atomic<bool> release{false};
    std::atomic<bool> tick_done{false};
    seq.set_external_tick([&](float) {
        if (tick_done.load()) {
            return true;
        }
        in_tick.store(true);
        while (!release.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        tick_done.store(true);
        return true;
    });
    REQUIRE(UITest::wait_until([&] { return in_tick.load(); }));

    std::atomic<bool> cleared{false};
    std::atomic<bool> done_when_cleared{false};
    std::thread clearer([&] {
        seq.set_external_tick(nullptr);
        done_when_cleared.store(tick_done.load());
        cleared.store(true);
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(cleared.load());

    release.store(true);
    clearer.join();
    CHECK(done_when_cleared.load());
}

TEST_CASE_METHOD(StartedSequencer,
                 "SoundSequencer: setting the external tick from inside it is refused",
                 "[sound][sequencer][threading]") {
    std::atomic<int> ticks{0};
    std::atomic<bool> inner_call_returned{false};
    seq.set_external_tick([&](float) {
        if (ticks.fetch_add(1) == 0) {
            seq.set_external_tick(nullptr);
            inner_call_returned.store(true);
        }
        return true;
    });

    REQUIRE(UITest::wait_until([&] { return inner_call_returned.load(); }, 2000));
    // The refused call left the callback installed: it keeps ticking.
    const int after_inner = ticks.load();
    CHECK(UITest::wait_until([&] { return ticks.load() > after_inner; }, 2000));

    seq.set_external_tick(nullptr);
}

TEST_CASE("SoundSequencer: an external tick that finishes is dropped and the device parks",
          "[sound][sequencer][device_park]") {
    auto backend = std::make_shared<MockBackend>();
    SoundSequencer seq(backend);
    seq.start();
    REQUIRE(UITest::wait_until([&] { return backend->suspend_calls.load() >= 1; }));
    const int parked = backend->suspend_calls.load();

    // A song that ends on its own after three ticks.
    std::atomic<int> ticks{0};
    seq.set_external_tick([&](float) { return ticks.fetch_add(1) + 1 < 3; });
    REQUIRE(UITest::wait_until([&] { return ticks.load() >= 3; }));
    CHECK(UITest::wait_until([&] { return backend->suspend_calls.load() > parked; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK(ticks.load() == 3);
    seq.shutdown();
}

// ============================================================================
// Per-play shaping: output class, noise fallback, exp decay
// ============================================================================

static SoundDefinition make_tap_with_outputs() {
    SoundDefinition def;
    def.name = "tap";
    SoundStep tick;
    tick.freq_hz = 3000;
    tick.duration_ms = 20;
    tick.velocity = 0.8f;
    tick.wave = Waveform::NOISE;
    tick.envelope = {0, 10, 0, 0, true};
    def.steps.push_back(tick);
    SoundStep body = tick;
    body.freq_hz = 150;
    body.wave = Waveform::SINE;
    body.output = helix::audio::StepOutput::SPEAKER;
    def.steps.push_back(body);
    return def;
}

TEST_CASE_METHOD(FullVolume, "SoundSequencer: each play is shaped for the backend's output class",
                 "[sound][sequencer][slow]") {
    auto speaker = std::make_shared<NoteRecordingBackend>(true);
    auto buzzer = std::make_shared<NoteRecordingBackend>(false);
    for (auto& backend : {speaker, buzzer}) {
        SoundSequencer seq{backend};
        seq.start();
        seq.play(make_tap_with_outputs());
        REQUIRE(wait_until_done(seq));
        seq.shutdown();
    }

    auto on_speaker = speaker->notes();
    REQUIRE(on_speaker.size() == 2);
    CHECK(on_speaker[0].wave == Waveform::NOISE);
    CHECK(on_speaker[0].exp_decay);
    CHECK(on_speaker[1].freq_hz == Catch::Approx(150.0f));

    auto on_buzzer = buzzer->notes();
    REQUIRE(on_buzzer.size() == 1);
    CHECK(on_buzzer[0].wave == Waveform::SQUARE);
}

TEST_CASE_METHOD(LoudSequencer, "SoundSequencer: exp decay on a tick backend falls fast",
                 "[sound][sequencer][slow]") {
    SoundStep step;
    step.freq_hz = 1000;
    step.duration_ms = 1200;
    step.velocity = 1.0f;
    step.wave = Waveform::SQUARE;
    step.envelope = {0, 600, 0.0f, 0, true}; // 600 ms exponential decay to silence

    SoundDefinition def;
    def.name = "exp_decay";
    def.steps.push_back(step);
    seq.play(def);
    REQUIRE(wait_until_done(seq));

    auto tones = backend->get_tones();
    REQUIRE(tones.size() >= 5);
    const auto start = tones[0].timestamp;
    float max_mid = 0;
    int mid_count = 0;
    for (const auto& t : tones) {
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(t.timestamp - start).count();
        if (ms >= 250 && ms <= 350) {
            max_mid = std::max(max_mid, t.amplitude);
            ++mid_count;
        }
    }
    REQUIRE(mid_count > 0);
    // At least 250 ms into the decay: linear would still be above 0.5, the
    // exponential curve is already under 0.12 (a late first tick only lowers it).
    CHECK(max_mid < 0.2f);
}
