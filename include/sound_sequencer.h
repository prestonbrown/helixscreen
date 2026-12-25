// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "sound_backend.h"
#include "sound_theme.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <queue>
#include <random>
#include <thread>

/// Core playback engine for synthesized sounds.
/// Runs a dedicated thread that ticks at ~1ms to drive the backend.
class SoundSequencer {
  public:
    explicit SoundSequencer(std::shared_ptr<SoundBackend> backend);
    ~SoundSequencer();

    /// Non-blocking: queues sound for playback from any thread. Returns the
    /// request's id, never 0.
    uint32_t play(const SoundDefinition& sound, SoundPriority priority = SoundPriority::UI);

    /// Whether request @p id is still queued or is the sound playing now.
    bool is_pending(uint32_t id) const;

    /// Cut request @p id off; any other sound plays on.
    void cancel(uint32_t id);

    /// Stop current playback immediately
    void stop();

    /// Check if currently playing
    bool is_playing() const;

    /// Nothing queued and nothing playing. Unlike is_playing(), a sound that
    /// play() has queued but the sequencer thread has not picked up yet counts.
    bool is_idle() const;

    /// Start the sequencer thread
    void start();

    /// Stop the sequencer thread (blocks until joined)
    void shutdown();

    /// Set an external tick callback. When set, the sequencer loop calls this
    /// instead of its own step logic. Used by SoundManager for TrackerPlayer.
    /// The callback returns false once it has finished (a song that ended on its
    /// own): the sequencer then drops it and parks the device when nothing else
    /// plays, instead of ticking it forever.
    /// Returns only once no call to the previous callback is in flight, so the
    /// caller may then free whatever it captured. A call from inside the
    /// callback is refused (logged and ignored) rather than deadlocking.
    void set_external_tick(std::function<bool(float dt_ms)> fn);

  private:
    /// Request pushed from play() to the sequencer thread
    struct PlayRequest {
        SoundDefinition sound;
        SoundPriority priority;
        uint32_t id;
    };

    /// Internal state for tracking playback within a single step
    struct StepState {
        float elapsed_ms = 0;     // time elapsed in current step
        float total_ms = 0;       // total duration of the step
        int step_index = 0;       // current step index in the sequence
        int repeat_remaining = 0; // repeats left after current pass
    };

    /// Sequencer thread function
    void sequencer_loop();

    /// Process one tick (~1ms) of the current sound
    void tick(float dt_ms);

    /// Advance to the next step, or finish playback
    void advance_step();

    /// ADSR envelope computation
    /// @return amplitude multiplier 0.0-1.0
    float compute_envelope(const ADSREnvelope& env, float elapsed_ms, float duration_ms) const;

    /// LFO computation
    /// @return modulation offset to apply to the target parameter
    float compute_lfo(const LFOParams& lfo, float elapsed_ms) const;

    /// Sweep interpolation
    /// @return interpolated value between start and end
    float compute_sweep(float start, float end, float progress) const;

    /// Publish a NoteEvent to the backend for per-sample rendering (PCM backends),
    /// or set initial tone parameters (non-PCM backends).
    void publish_note_for_step(const SoundStep& step);

    /// Start playing a request (called from sequencer thread)
    void begin_playback(PlayRequest&& req);

    /// End the current playback and silence the backend
    void end_playback();

    /// Apply a step's note(s) to backend voices with release fence.
    /// @param freq  Modulated frequency to use (may differ from step.freq_hz due to sweep/LFO)
    void apply_step_voices(const SoundStep& step, float freq, float amplitude, float duty);

    std::shared_ptr<SoundBackend> backend_;
    /// The sequencer thread's stack on the ESP32, where it is allocated in PSRAM.
    static constexpr std::size_t kSequencerStackBytes = 8 * 1024;
    std::thread sequencer_thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> playing_{false};

    // Tracks whether the backend device is currently resumed. Driven only from
    // the sequencer thread alongside the idle/active transition so suspend/resume
    // are called exactly once per state change (Android AudioTrack churn, #1253).
    bool device_active_ = false;

    // Queue protected by mutex + condvar for efficient wakeup
    mutable std::mutex queue_mutex_;
    std::condition_variable queue_cv_;
    std::queue<PlayRequest> request_queue_;
    // Request ids, under queue_mutex_: the last queued, dequeued, started and canceled
    uint32_t queued_id_ = 0;
    uint32_t taken_id_ = 0;
    uint32_t current_id_ = 0;
    uint32_t canceled_id_ = 0;

    // Current playback state (only accessed from sequencer thread)
    SoundDefinition current_sound_;
    /// Draws each play's humanize variation. Sequencer thread only.
    std::minstd_rand humanize_rng_{static_cast<std::minstd_rand::result_type>(
        std::chrono::steady_clock::now().time_since_epoch().count())};
    SoundPriority current_priority_ = SoundPriority::UI;
    StepState step_state_;

    // Signaled by stop() to halt current playback
    std::atomic<bool> stop_requested_{false};

    /// Guards external_tick_ and is held for the whole of each call to it.
    /// Never taken while holding queue_mutex_ except by has_external_tick().
    std::mutex external_tick_mutex_;
    std::atomic<std::thread::id> loop_thread_id_{};
    std::function<bool(float)> external_tick_;

    bool has_external_tick();
};
