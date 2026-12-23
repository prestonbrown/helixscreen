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

// MockBackend: records all set_tone() and silence() calls with timestamps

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

/// A square tone with a flat envelope.
static SoundStep tone_step(float freq, float dur_ms, float vel = 0.8f) {
    SoundStep step;
    step.freq_hz = freq;
    step.duration_ms = dur_ms;
    step.velocity = vel;
    step.wave = Waveform::SQUARE;
    step.envelope = {0, 0, 1.0f, 0};
    return step;
}

static SoundStep pause_step(float dur_ms) {
    SoundStep step = tone_step(0, dur_ms, 0);
    step.is_pause = true;
    step.envelope = {0, 0, 0, 0};
    return step;
}

static SoundDefinition make_sound(std::vector<SoundStep> steps) {
    SoundDefinition def;
    def.name = "test_sound";
    def.steps = std::move(steps);
    def.repeat = 1;
    return def;
}

static SoundDefinition make_tone(float freq, float dur_ms) {
    return make_sound({tone_step(freq, dur_ms)});
}

/// Whether any recorded tone was at @p freq.
static bool heard(const std::vector<MockBackend::ToneEvent>& tones, float freq) {
    return std::any_of(tones.begin(), tones.end(), [freq](const MockBackend::ToneEvent& t) {
        return t.freq_hz == Approx(freq).margin(2.0f);
    });
}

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

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: plays tones and pauses in order",
                 "[sound][sequencer][slow]") {
    seq.play(make_sound({tone_step(1000, 80), pause_step(80), tone_step(2000, 80)}));
    REQUIRE(wait_until_done(seq));

    const auto tones = backend->get_tones();
    // Pacing: ~1 ms ticks give a few hundred events; a spin gives orders more.
    CHECK(tones.size() < 5000);
    std::vector<float> order;
    for (const auto& t : tones) {
        if (order.empty() || order.back() != t.freq_hz) {
            order.push_back(t.freq_hz);
        }
    }
    CHECK(order == std::vector<float>{1000.0f, 2000.0f});
    CHECK(backend->silence_count() > 0);
}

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
        seq.play(make_sound({tone_step(1000, 10), pause_step(10)}));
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

TEST_CASE_METHOD(LoudSequencer, "SoundSequencer: LFO and sweep move a step while it plays",
                 "[sound][sequencer][slow]") {
    const auto play = [this](const SoundStep& step) {
        backend->clear();
        seq.play(make_sound({step}));
        REQUIRE(wait_until_done(seq));
        const auto tones = backend->get_tones();
        REQUIRE(tones.size() >= 3);
        return tones;
    };
    const auto by_freq = [](const auto& a, const auto& b) { return a.freq_hz < b.freq_hz; };
    const auto by_amp = [](const auto& a, const auto& b) { return a.amplitude < b.amplitude; };

    SoundStep wobble = tone_step(1000, 500);
    wobble.lfo = {"freq", 5.0f, 200.0f};
    auto tones = play(wobble);
    auto [low, high] = std::minmax_element(tones.begin(), tones.end(), by_freq);
    CHECK(low->freq_hz < 950.0f);
    CHECK(low->freq_hz > 700.0f);
    CHECK(high->freq_hz > 1050.0f);
    CHECK(high->freq_hz < 1300.0f);

    SoundStep tremolo = tone_step(1000, 500);
    tremolo.lfo = {"amplitude", 5.0f, 0.4f}; // 0.8 +- 0.4, clamped to 1
    tones = play(tremolo);
    auto [quiet, loud] = std::minmax_element(tones.begin(), tones.end(), by_amp);
    CHECK(quiet->amplitude < 0.7f);
    CHECK(loud->amplitude > 0.6f);

    SoundStep sweep = tone_step(500, 300);
    sweep.sweep = {"freq", 2000.0f};
    tones = play(sweep);
    CHECK(tones.front().freq_hz < 900.0f);
    CHECK(tones.back().freq_hz > 1200.0f);
}

TEST_CASE("SoundSequencer: a sound replaces one of lower priority only",
          "[sound][sequencer][slow]") {
    struct Row {
        SoundPriority playing;
        SoundPriority offered;
        bool replaces;
    };
    const Row rows[] = {
        {SoundPriority::UI, SoundPriority::EVENT, true},
        {SoundPriority::EVENT, SoundPriority::UI, false},
        {SoundPriority::EVENT, SoundPriority::ALARM, true},
    };
    for (const Row& r : rows) {
        CAPTURE(static_cast<int>(r.playing), static_cast<int>(r.offered));
        StartedSequencer s;
        s.seq.play(make_tone(500.0f, 300.0f), r.playing);
        // The sequencer picks the request up on its own thread. Offered before that,
        // both would queue together and no priority decision would be exercised.
        REQUIRE(UITest::wait_until([&] { return s.seq.is_playing(); }));
        s.backend->clear();
        s.seq.play(make_tone(2000.0f, 100.0f), r.offered);
        REQUIRE(wait_until_done(s.seq));
        CHECK(heard(s.backend->get_tones(), 2000.0f) == r.replaces);
    }
}

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: repeat plays sequence N times",
                 "[sound][sequencer][slow]") {
    auto sound = make_tone(1000.0f, 80.0f);
    sound.repeat = 3;

    seq.play(sound);
    REQUIRE(wait_until_done(seq));

    // Three 80 ms passes: tones span well past one.
    const auto tones = backend->get_tones();
    REQUIRE(tones.size() > 1);
    CHECK(tones.back().timestamp - tones.front().timestamp > std::chrono::milliseconds(180));
}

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

TEST_CASE_METHOD(StartedSequencer, "SoundSequencer: rapid play calls - last wins",
                 "[sound][sequencer][slow]") {
    // Fire off several play calls rapidly (all UI priority)
    seq.play(make_tone(500.0f, 300.0f));
    seq.play(make_tone(1000.0f, 300.0f));
    seq.play(make_tone(1500.0f, 300.0f));
    seq.play(make_tone(2000.0f, 200.0f)); // this one should end up playing

    REQUIRE(wait_until_done(seq));

    CHECK(heard(backend->get_tones(), 2000.0f));
}

TEST_CASE_METHOD(StartedSequencer,
                 "SoundSequencer: an empty sound and a zero-length step are skipped",
                 "[sound][sequencer][slow]") {
    // A suspend proves the sequencer thread is running and will see what is queued.
    REQUIRE(UITest::wait_until([&] { return backend->suspend_calls.load() >= 1; }));

    seq.play(make_sound({}));
    // No traffic and no state to wait on, so this window is best-effort.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    CHECK_FALSE(seq.is_playing());
    CHECK(backend->tone_count() == 0);

    seq.play(make_sound({tone_step(500, 0), tone_step(1000, 100)}));
    REQUIRE(wait_until_done(seq));
    CHECK(heard(backend->get_tones(), 1000.0f));
}

// Device park lifecycle
//
// The backend opens the audio device in initialize(); the sequencer owns when it
// is parked. A printer with sounds turned off never plays anything, so if the
// first park only happened after a sound finished, the device would stay open
// for the whole process lifetime — ALSA writing silence every period, Android
// holding an AudioTrack (the #1253 spam).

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
    // Parked, and nothing asked for yet: a resume here holds the device open.
    CHECK(backend->resume_calls.load() == 0);

    auto sound = make_tone(1000.0f, 60.0f);
    seq.play(sound);
    REQUIRE(wait_until_done(seq));

    // Woke to play...
    CHECK(backend->resume_calls.load() >= 1);
    CHECK(backend->tone_count() > 0);

    // ...and parked again once the queue drained.
    CHECK(UITest::wait_until([&] { return backend->suspend_calls.load() > suspends_before; }));
}

// External tick handover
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

// Per-play shaping: output class, noise fallback, exp decay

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
    SoundStep step = tone_step(1000, 1200, 1.0f);
    step.envelope = {0, 600, 0.0f, 0, true}; // 600 ms exponential decay to silence
    seq.play(make_sound({step}));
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
