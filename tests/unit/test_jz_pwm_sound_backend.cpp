// SPDX-License-Identifier: GPL-3.0-or-later

#include "jz_pwm_sound_backend.h"
#include "note_event.h"
#include "test_helpers/sample_checks.h"
#include "test_helpers/scoped_board.h"

#include <cmath>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::jz_phrase_clip;
using helix::jz_pwm_render_phrase;
using helix::jz_pwm_render_step;
using helix::jz_pwm_voices_to_events;
using helix::jz_voice_should_flush;
using helix::JzPhraseRow;
using helix::JzPwmRenderParams;
using helix::JzPwmSoundBackend;
using helix::JzPwmVoiceKnobs;

// jz_pwm_render_step - the pure duty-encoding renderer

static NoteEvent plain_note(float freq, float ms, float velocity = 0.8f) {
    NoteEvent e;
    e.freq_hz = freq;
    e.duration_ms = ms;
    e.velocity = velocity;
    e.wave = Waveform::TRIANGLE;
    e.attack_ms = 0;
    e.decay_ms = 0;
    e.sustain_level = 1.0f;
    e.release_ms = 0;
    return e;
}

/// Upper 16 bits of a word = inactive counts, lower 16 = active counts.
static long active_of(uint32_t w) {
    return w & 0xffff;
}
static long inactive_of(uint32_t w) {
    return w >> 16;
}

static JzPhraseRow row(float f0, float f1, float f2, float f3, float ms) {
    JzPhraseRow r;
    r.freq[0] = f0;
    r.freq[1] = f1;
    r.freq[2] = f2;
    r.freq[3] = f3;
    for (int v = 0; v < 4; ++v)
        r.amp[v] = (r.freq[v] > 0) ? 0.8f : 0.0f;
    r.ms = ms;
    return r;
}

TEST_CASE("render: the word count follows the note length within the floor and caps",
          "[sound][jz]") {
    const JzPwmRenderParams p;
    const auto aligned = [&p](double ms) {
        const auto words = static_cast<size_t>(ms * p.carrier_hz / 1000.0);
        return words - words % p.word_align;
    };
    struct Row {
        float freq, ms, velocity;
        size_t words;
    };
    const Row rows[] = {
        {1000, 500, 0.8f, 16384},                // 500 ms at 32768 Hz
        {4000, 6, 0.8f, aligned(p.min_note_ms)}, // the 6 ms button tick, out to the floor
        {1000, 60000, 0.8f, static_cast<size_t>(p.max_note_ms * p.carrier_hz / 1000.0)},
        {1000, 100, 0.0f, 0}, // silent voice
        {0, 100, 0.8f, 0},    // no frequency
    };
    for (const Row& r : rows) {
        CAPTURE(r.freq, r.ms, r.velocity);
        NoteEvent e = plain_note(r.freq, r.ms, r.velocity);
        const auto words = jz_pwm_render_step(&e, 1, p);
        CHECK(words.size() == r.words);
        if (r.ms == 6) {
            REQUIRE(words.size() == r.words);
            CHECK(words[0] == words[aligned(6)]); // repeated, not a stretched envelope
        }
    }

    // A phrase counts its rows' total time, up to the driver's 65536-word buffer.
    const JzPwmVoiceKnobs k;
    const std::vector<JzPhraseRow> phrase(20, row(440, 0, 0, 0, 500));
    CHECK(jz_pwm_render_phrase(phrase.data(), 2, p, k).size() == 32768);
    CHECK(jz_pwm_render_phrase(phrase.data(), 20, p, k).size() == 65536);

    // Knobs out of range clamp.
    JzPwmSoundBackend backend;
    JzPwmVoiceKnobs wild;
    wild.octave_shift = 99;
    wild.swing = 5.0f;
    backend.set_voice_knobs(wild);
    CHECK(backend.voice_knobs().octave_shift == 5);
    CHECK(backend.voice_knobs().swing == 0.5f);
}

TEST_CASE("render: every word is a whole period, normalized, with a soft start", "[sound][jz]") {
    JzPwmRenderParams p;
    const long period = static_cast<long>(p.clock_hz / p.carrier_hz);
    const long target = static_cast<long>(period * p.duty_swing);
    const auto peak_of = [period](const std::vector<uint32_t>& words) {
        long peak = 0;
        for (uint32_t w : words)
            peak = std::max(peak, std::abs(active_of(w) - period / 2));
        return peak;
    };

    NoteEvent loud = plain_note(880, 50, 1.0f); // clamps hard
    const auto words = jz_pwm_render_step(&loud, 1, p);
    REQUIRE_FALSE(words.empty());
    helix::test::SampleChecks samples;
    size_t index = 0;
    for (uint32_t w : words) {
        SAMPLE_REQUIRE(samples, active_of(w) >= 1, index);
        SAMPLE_REQUIRE(samples, active_of(w) <= period - 1, index);
        SAMPLE_REQUIRE(samples, active_of(w) + inactive_of(w) == period, index);
        index++;
    }
    samples.done(3 * words.size());

    // A whisper is peak-normalized to full swing; swing_scale halves the target.
    NoteEvent quiet = plain_note(1000, 100, 0.15f);
    const long full_peak = peak_of(jz_pwm_render_step(&quiet, 1, p));
    CHECK(full_peak >= target - 1);
    p.swing_scale = 0.5;
    CHECK(std::abs(peak_of(jz_pwm_render_step(&quiet, 1, p)) - full_peak / 2) <= 2);
    p.swing_scale = 1.0;

    // The attack starts at center duty and has swung away by mid-attack.
    NoteEvent soft = plain_note(1000, 200);
    soft.attack_ms = 30;
    const auto attack = jz_pwm_render_step(&soft, 1, p);
    const long first = std::abs(active_of(attack[0]) - period / 2);
    CHECK(first <= 1);
    CHECK(std::abs(active_of(attack[500]) - period / 2) > first + 50);
}

TEST_CASE("voices_to_events: sounding voices become sustained events, shifted and capped",
          "[sound][jz]") {
    float freq[4] = {440, 0, 656, 880};
    float amp[4] = {0.8f, 0.5f, 0.6f, 0.0f};
    auto events = jz_pwm_voices_to_events(freq, amp, 4, 150.0f, 2.0f, 10.0f, Waveform::TRIANGLE, 0);
    REQUIRE(events.size() == 2); // slot 1 has no frequency, slot 3 no amplitude
    CHECK(events[0].freq_hz == 440.0f);
    CHECK(events[0].velocity == 0.8f);
    CHECK(events[0].sustain_level == 1.0f);
    CHECK(events[0].attack_ms == 2.0f);
    CHECK(events[0].release_ms == 10.0f);
    CHECK(events[0].wave == Waveform::TRIANGLE);
    CHECK(events[1].freq_hz == 656.0f);
    CHECK(events[1].duration_ms == 150.0f);

    float silent[4] = {0, 0, 0, 0};
    CHECK(jz_pwm_voices_to_events(silent, silent, 4, 150.0f, 2.0f, 10.0f, Waveform::TRIANGLE, 0)
              .empty());

    // A 110 Hz bass is inaudible on the piezo: the octave shift lifts it, and the 4 kHz
    // ceiling holds whatever the shift.
    float wide_freq[2] = {110.0f, 3000.0f};
    float wide_amp[2] = {0.8f, 0.8f};
    auto up =
        jz_pwm_voices_to_events(wide_freq, wide_amp, 2, 150.0f, 2.0f, 10.0f, Waveform::SQUARE, 2);
    CHECK(up[0].freq_hz == Catch::Approx(440.0f));
    CHECK(up[1].freq_hz <= 4000.0f);
    auto down = jz_pwm_voices_to_events(wide_freq, wide_amp, 2, 150.0f, 2.0f, 10.0f,
                                        Waveform::TRIANGLE, -1);
    CHECK(down[0].freq_hz == Catch::Approx(55.0f));
}

// jz_pwm_render_phrase - multi-row phrase buffer

/// Count duty transitions across the 50% center: a proxy for toggle rate.
static long center_crossings(const std::vector<uint32_t>& words) {
    const long period = 11749, half = period / 2;
    long prev = (long)(words[0] & 0xffff) - half, count = 0;
    for (uint32_t w : words) {
        long dev = (long)(w & 0xffff) - half;
        if ((dev >= 0) != (prev >= 0))
            count++;
        prev = dev;
    }
    return count;
}

TEST_CASE("render_phrase: note change mid-phrase raises the toggle rate", "[sound][jz]") {
    JzPwmRenderParams p;
    JzPwmVoiceKnobs k;
    JzPhraseRow rows[2] = {row(440, 0, 0, 0, 500), row(880, 0, 0, 0, 500)};

    auto words = jz_pwm_render_phrase(rows, 2, p, k);
    REQUIRE(words.size() == 32768);
    auto lo = center_crossings(std::vector<uint32_t>(words.begin(), words.begin() + 16384));
    auto hi = center_crossings(std::vector<uint32_t>(words.begin() + 16384, words.end()));
    // octave up = twice the duty oscillation rate in the second half
    REQUIRE(hi > lo * 3 / 2);
}

TEST_CASE("render_phrase: phrase-level envelope, not per row", "[sound][jz]") {
    JzPwmRenderParams p;
    JzPwmVoiceKnobs k;
    k.attack_ms = 50;
    JzPhraseRow rows[2] = {row(440, 0, 0, 0, 400), row(440, 0, 0, 0, 400)};

    auto words = jz_pwm_render_phrase(rows, 2, p, k);
    const long period = 11749, half = period / 2;
    const long target = (long)(period * k.swing * 0.8f); // amp 0.8 scales it
    long first = std::abs((long)(words[0] & 0xffff) - half);
    // window straddling row 2's start (word 13107 = 400 ms): a per-row
    // envelope would re-attack there and stay near center for 50 ms
    long window_max = 0;
    for (size_t i = 13107; i < 13107 + 200; ++i)
        window_max = std::max(window_max, std::abs((long)(words[i] & 0xffff) - half));
    REQUIRE(first <= 2);
    // sample-phase rarely lands exactly on the wave peak: allow 2%
    REQUIRE(window_max >= target * 98 / 100);
}

TEST_CASE("phrase_clip: truncates to budget on a row boundary", "[sound][jz]") {
    JzPhraseRow rows[3] = {row(440, 0, 0, 0, 500), row(440, 0, 0, 0, 500), row(880, 0, 0, 0, 500)};
    int kept = jz_phrase_clip(rows, 3, 1200.0f);
    REQUIRE(kept == 3);
    REQUIRE(rows[2].ms == 200.0f);

    kept = jz_phrase_clip(rows, 3, 700.0f);
    REQUIRE(kept == 2);
    REQUIRE(rows[1].ms == 200.0f);
}

// jz_voice_should_flush - the burst-start gate

TEST_CASE("should_flush: never mid-burst, never early, never when clean", "[sound][jz]") {
    // mid-burst: last call microseconds ago, slots hold a half-updated mix
    REQUIRE_FALSE(jz_voice_should_flush(true, 500, 0.01, 120, 4));
    // burst start, but the previous flush was only 40 ms ago
    REQUIRE_FALSE(jz_voice_should_flush(true, 40, 20, 120, 4));
    // nothing changed since the last render
    REQUIRE_FALSE(jz_voice_should_flush(false, 500, 20, 120, 4));
    // burst start, dirty, interval met: the one legal render moment
    REQUIRE(jz_voice_should_flush(true, 500, 20, 120, 4));
    // first-ever burst after a long idle gap also qualifies
    REQUIRE(jz_voice_should_flush(true, 500, 3000, 120, 4));
}

// JzPwmSoundBackend - behavior without hardware

TEST_CASE("the jz_pwm piezo is a FlashForge MIPS fact", "[sound][jz]") {
    using helix::board::Board;
    // The K1 carries /dev/jz_pwm for other channels, so the board decides, not the device.
    for (Board b : {Board::Ad5x, Board::Creator5, Board::Creator5Pro}) {
        helix::test::ScopedBoard board(b);
        INFO("board: " << helix::board::info(b).key);
        CHECK(JzPwmSoundBackend::board_admits_piezo());
    }
    for (Board b :
         {Board::Generic, Board::Ad5m, Board::K1, Board::K2, Board::Cc1, Board::SnapmakerU1}) {
        helix::test::ScopedBoard board(b);
        INFO("board: " << helix::board::info(b).key);
        CHECK_FALSE(JzPwmSoundBackend::board_admits_piezo());
        CHECK_FALSE(JzPwmSoundBackend::available());
    }
}
