// SPDX-License-Identifier: GPL-3.0-or-later
// VoiceSlot is the handoff between the sequencer thread and a PCM backend's
// audio thread; these tests drive both sides concurrently.

#include "note_event.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <thread>

#include "../catch_amalgamated.hpp"

namespace {

// Every field carries k, so a snapshot mixing two publishes is detectable.
NoteEvent note_with_value(float k) {
    NoteEvent e;
    e.freq_hz = k;
    e.sweep_end_freq = k;
    e.velocity = k;
    e.duration_ms = k;
    e.duty_cycle = k;
    e.attack_ms = k;
    e.decay_ms = k;
    e.sustain_level = k;
    e.release_ms = k;
    e.lfo_rate = k;
    e.lfo_depth = k;
    e.filter_cutoff = k;
    e.filter_sweep_to = k;
    return e;
}

bool is_consistent(const NoteEvent& e) {
    float k = e.freq_hz;
    return e.sweep_end_freq == k && e.velocity == k && e.duration_ms == k && e.duty_cycle == k &&
           e.attack_ms == k && e.decay_ms == k && e.sustain_level == k && e.release_ms == k &&
           e.lfo_rate == k && e.lfo_depth == k && e.filter_cutoff == k && e.filter_sweep_to == k;
}

} // namespace

TEST_CASE("VoiceSlot: a published note starts on the next pending check", "[sound][voice_slot]") {
    VoiceSlot slot;
    REQUIRE_FALSE(slot.start_pending_note(44100.0f));

    NoteEvent e = note_with_value(440.0f);
    e.filter_type = 1;
    slot.publish(e);
    REQUIRE(slot.start_pending_note(44100.0f));
    CHECK(slot.active.freq_hz == 440.0f);
    CHECK(slot.filter.active);
    CHECK_FALSE(slot.start_pending_note(44100.0f));
}

TEST_CASE("VoiceSlot: audio thread never snapshots a half-written note", "[sound][voice_slot]") {
    VoiceSlot slot;
    std::atomic<bool> done{false};
    std::atomic<int> torn{0};
    std::atomic<int> started{0};

    std::thread audio([&] {
        while (!done.load(std::memory_order_acquire)) {
            if (slot.start_pending_note(44100.0f)) {
                started.fetch_add(1, std::memory_order_relaxed);
                if (!is_consistent(slot.active))
                    torn.fetch_add(1, std::memory_order_relaxed);
            }
        }
    });

    // Keep publishing until the audio thread has taken many notes mid-stream,
    // however late a loaded scheduler first runs it. The deadline only bounds
    // a slot that never hands a note over.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (int64_t i = 1; i <= 200000 || (started.load(std::memory_order_relaxed) < 100 &&
                                        std::chrono::steady_clock::now() < deadline);
         ++i)
        slot.publish(note_with_value(static_cast<float>(i % 1000000 + 1)));
    done.store(true, std::memory_order_release);
    audio.join();

    CHECK(started.load() > 0);
    CHECK(torn.load() == 0);
}

TEST_CASE("VoiceSlot: a noise note is aperiodic broadband output within its amplitude",
          "[sound][voice_slot]") {
    VoiceSlot slot;
    NoteEvent e;
    e.wave = Waveform::NOISE;
    e.freq_hz = 1000; // ignored by noise; a sine/square at 1000 Hz crosses zero ~88 times here
    e.velocity = 0.5f;
    e.duration_ms = 50;
    e.attack_ms = 0;
    e.decay_ms = 0;
    e.sustain_level = 1.0f;
    e.release_ms = 0;
    slot.event = e;
    slot.reset_for_new_note();

    constexpr int kN = 1920; // 40 ms at 48 kHz
    float peak = 0, sum = 0;
    int crossings = 0;
    float prev = slot.render_sample(48000.0f);
    for (int i = 1; i < kN; ++i) {
        const float s = slot.render_sample(48000.0f);
        peak = std::max(peak, std::abs(s));
        sum += s;
        if ((s > 0) != (prev > 0))
            ++crossings;
        prev = s;
    }
    CHECK(peak <= 0.5f);
    CHECK(peak > 0.4f);
    CHECK(std::abs(sum / kN) < 0.05f);
    CHECK(crossings > 400); // white noise flips sign about every other sample
}

TEST_CASE("VoiceSlot: a lowpass note filters its output", "[sound][voice_slot]") {
    auto rms_of = [](uint8_t filter_type) {
        VoiceSlot slot;
        NoteEvent e;
        e.wave = Waveform::SQUARE;
        e.freq_hz = 6000;
        e.velocity = 0.5f;
        e.duration_ms = 50;
        e.attack_ms = 0;
        e.decay_ms = 0;
        e.sustain_level = 1.0f;
        e.release_ms = 0;
        e.filter_type = filter_type;
        e.filter_cutoff = 300;
        slot.publish(e);
        slot.start_pending_note(48000.0f);
        float sum_sq = 0;
        for (int i = 0; i < 1920; ++i) {
            const float s = slot.render_sample(48000.0f);
            sum_sq += s * s;
        }
        return std::sqrt(sum_sq / 1920);
    };
    const float dry = rms_of(0);
    const float lowpassed = rms_of(1);
    CHECK(dry == Catch::Approx(0.5f).margin(0.01f));
    CHECK(lowpassed < dry * 0.1f); // 6 kHz is over four octaves above a 300 Hz cutoff
}

TEST_CASE("VoiceSlot: a retuned voice drops the last note's filter", "[sound][voice_slot]") {
    VoiceSlot slot;
    NoteEvent filtered;
    filtered.filter_type = 1;
    filtered.filter_cutoff = 300;
    slot.publish(filtered);
    REQUIRE(slot.start_pending_note(48000.0f));
    REQUIRE(slot.filter.active);

    slot.retune(440.0f, 0.5f, 0.5f);
    REQUIRE(slot.start_pending_note(48000.0f));
    CHECK(slot.active.freq_hz == 440.0f);
    CHECK(slot.active.filter_type == 0);
    CHECK_FALSE(slot.filter.active);
}

TEST_CASE("VoiceSlot: a note started directly (no audio thread) filters at the render rate",
          "[sound][voice_slot]") {
    // JzPwm renders offline: it sets `event` and calls reset_for_new_note() itself,
    // so the filter only learns its sample rate from render_sample().
    VoiceSlot slot;
    NoteEvent e;
    e.wave = Waveform::SQUARE;
    e.freq_hz = 6000;
    e.velocity = 0.5f;
    e.duration_ms = 50;
    e.attack_ms = 0;
    e.decay_ms = 0;
    e.sustain_level = 1.0f;
    e.release_ms = 0;
    e.filter_type = 1;
    e.filter_cutoff = 300;
    slot.event = e;
    slot.reset_for_new_note();

    float sum_sq = 0;
    for (int i = 0; i < 1920; ++i) {
        const float s = slot.render_sample(48000.0f);
        sum_sq += s * s;
    }
    const float rms = std::sqrt(sum_sq / 1920);
    CHECK(std::isfinite(rms));
    CHECK(rms < 0.05f); // a dry 0.5 square reads 0.5
}
