// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "sound_backend.h"
#include "voice_mixer.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <thread>
#include <vector>

namespace helix::audio {

/// How one player burst ended.
enum class BurstEnd {
    Clean,       ///< streamed to the idle grace and the player exited 0
    SpawnFailed, ///< the player could not be started
    WriteFailed, ///< the pipe broke or the player stopped reading
    BadExit,     ///< the stream was clean but the player exited nonzero or was killed
};

/// What the writer does after waiting on a full pipe.
enum class PipeWait {
    Retry,    ///< writable, or interrupted by a signal: write again
    TimedOut, ///< nothing drained in the slice: count it toward the stall limit
    Failed,   ///< poll() itself failed: the burst cannot go on
};

/// Classifies poll()'s return value @p rc, with @p err its errno when rc < 0.
[[nodiscard]] constexpr PipeWait classify_pipe_wait(int rc, int err) {
    if (rc > 0)
        return PipeWait::Retry;
    if (rc == 0)
        return PipeWait::TimedOut;
    return err == EINTR ? PipeWait::Retry : PipeWait::Failed;
}

/// The rule for when repeated player failures turn the backend off. Pure
/// bookkeeping with no threads, so the policy is testable on its own.
///
/// Every end other than Clean counts. A burst that streamed for a whole second
/// without error (note_healthy()) resets the count first, so a player that works
/// but dies later is not blamed for earlier trouble. kMaxConsecutiveFailures
/// failures in a row latch the backend disabled for the rest of the run.
class BurstFailureLedger {
  public:
    static constexpr int kMaxConsecutiveFailures = 3;

    struct Verdict {
        bool failed = false;        ///< this burst counts as a failure
        bool stream_broke = false;  ///< the stream itself failed (spawn or write)
        bool just_disabled = false; ///< this failure reached the limit
    };

    Verdict record(BurstEnd end) {
        Verdict v;
        v.failed = end != BurstEnd::Clean;
        v.stream_broke = end == BurstEnd::SpawnFailed || end == BurstEnd::WriteFailed;
        if (!v.failed)
            return v;
        const int count = failures_.fetch_add(1, std::memory_order_relaxed) + 1;
        if (count >= kMaxConsecutiveFailures && !disabled_.exchange(true))
            v.just_disabled = true;
        return v;
    }

    void note_healthy() {
        failures_.store(0, std::memory_order_relaxed);
    }

    [[nodiscard]] int consecutive_failures() const {
        return failures_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] bool disabled() const {
        return disabled_.load(std::memory_order_relaxed);
    }

  private:
    std::atomic<int> failures_{0};
    std::atomic<bool> disabled_{false};
};

} // namespace helix::audio

/// Sound through a child `aplay` fed raw PCM over a pipe.
///
/// For boards that have an ALSA playback card and a userland player but whose
/// static musl binary cannot load libasound (the Creality K1 series). Synthesis
/// is the shared helix::audio::VoiceMixer; only the sink differs. One render
/// thread streams to one child player per sound burst: the player starts on
/// resume() and ends, after an idle grace, with EOF on its stdin.
///
/// Latency budget. A note is heard roughly kLeadMs + pipe + player buffer late:
///  - the render thread paces itself to at most kLeadMs of audio ahead of the
///    wall clock,
///  - the pipe holds 4 KiB (about 46 ms) where the OS allows setting it, which
///    bounds how much rendered audio can queue unplayed,
///  - the player's own buffer adds kPlayerBufferUs.
/// A player that stops reading therefore blocks the render thread within tens of
/// milliseconds instead of letting seconds of audio pile up.
// NAMESPACE_OK: sits beside its global base and siblings
class PcmPipeSoundBackend : public SoundBackend {
  public:
    static constexpr int kSampleRate = 44100;
    static constexpr int kFramesPerChunk = 512;
    static constexpr int kLeadMs = 60;
    static constexpr int kPlayerBufferUs = 80000;
    static constexpr int kIdleGraceMs = 1500;
    static constexpr int kMaxConsecutiveFailures =
        helix::audio::BurstFailureLedger::kMaxConsecutiveFailures;
    static constexpr const char* kPlayerEnv = "HELIX_PCM_PLAYER";

    PcmPipeSoundBackend();
    ~PcmPipeSoundBackend() override;

    /// True when a player is runnable and, without an explicit HELIX_PCM_PLAYER,
    /// a playback node exists under /dev/snd.
    static bool available();

    /// The player to run: @p env_override when set (`0`, `off` or `no` disable;
    /// otherwise it must be executable), else the first executable of
    /// @p candidates. Empty when none.
    static std::string find_player(const char* env_override,
                                   const std::vector<std::string>& candidates = default_players());
    static std::vector<std::string> default_players();

    /// Whether @p snd_dir holds a playback stream node (`pcmC*D*p`).
    static bool has_playback_device(const std::string& snd_dir);

    /// The player's argv: raw S16_LE mono at kSampleRate from stdin.
    static std::vector<std::string> player_args(const std::string& player);

    /// Starts the render thread; the player itself starts on the first resume().
    /// False when @p player_path is empty or not executable.
    bool initialize(const std::string& player_path);

    /// Joins the render thread and reaps the player. Idempotent.
    void shutdown();

    // SoundBackend
    void set_tone(float freq_hz, float amplitude, float duty_cycle) override;
    void silence() override;
    void set_waveform(Waveform w) override;
    void set_filter(const std::string& type, float cutoff) override;
    void set_voice(int slot, float freq_hz, float amplitude, float duty_cycle) override;
    void set_voice_waveform(int slot, Waveform w) override;
    void silence_voice(int slot) override;
    void publish_note(int slot, const NoteEvent& event) override;
    void set_render_source(std::function<void(float*, size_t, int)> fn) override;
    void clear_render_source() override;
    void suspend() override;
    void resume() override;

    bool supports_waveforms() const override {
        return true;
    }
    bool supports_amplitude() const override {
        return true;
    }
    bool supports_filter() const override {
        return true;
    }
    bool supports_note_events() const override {
        return true;
    }
    bool supports_render_source() const override {
        return true;
    }
    float min_tick_ms() const override {
        return 1.0f;
    }
    int voice_count() const override {
        return helix::audio::VoiceMixer::kVoiceCount;
    }

    // Observability
    [[nodiscard]] bool is_parked() const {
        return parked_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool player_disabled() const {
        return ledger_.disabled();
    }
    [[nodiscard]] int spawn_count() const {
        return spawn_count_.load(std::memory_order_relaxed);
    }
    [[nodiscard]] int consecutive_failures() const {
        return ledger_.consecutive_failures();
    }

    /// Timing knobs; call before initialize().
    void set_idle_grace_ms(int ms) {
        idle_grace_ms_ = ms;
    }
    void set_failure_timeouts_ms(int write_stall_ms, int reap_timeout_ms) {
        write_stall_ms_ = write_stall_ms;
        reap_timeout_ms_ = reap_timeout_ms;
    }

  private:
    using Clock = std::chrono::steady_clock;

    void thread_main();
    void stream_burst();
    void finish_burst(helix::audio::BurstEnd stream_end);
    bool spawn_player();
    bool write_all(const uint8_t* data, size_t size);
    bool stop_player();
    bool shutting_down() const {
        return !running_.load(std::memory_order_acquire);
    }
    void acknowledge_handoff();
    bool idle_grace_elapsed();

    helix::audio::VoiceMixer mixer_{kSampleRate};
    helix::audio::BurstFailureLedger ledger_;

    std::string player_path_;
    std::thread thread_;
    std::atomic<bool> running_{false};
    std::atomic<bool> parked_{false};
    std::atomic<int> spawn_count_{0};

    int idle_grace_ms_ = kIdleGraceMs;
    int write_stall_ms_ = 2000;
    int reap_timeout_ms_ = 2000;

    // Streaming request state, under state_mutex_.
    std::mutex state_mutex_;
    std::condition_variable state_cv_;
    bool active_ = false;
    bool suspend_requested_ = false;
    Clock::time_point suspend_requested_at_{};
    uint32_t resume_seq_ = 0;

    // Resume handoff: the render thread acknowledges the newest resume_seq_.
    std::mutex ack_mutex_;
    std::condition_variable ack_cv_;
    uint32_t acked_seq_ = 0;

    // Render thread only.
    pid_t player_pid_ = -1;
    int pipe_fd_ = -1;
};
