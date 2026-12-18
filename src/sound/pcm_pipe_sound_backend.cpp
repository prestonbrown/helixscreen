// SPDX-License-Identifier: GPL-3.0-or-later

#include "pcm_pipe_sound_backend.h"

#include "cloexec_pipe.h"
#include "helix_thread.h"
#include "system/child_process.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using helix::audio::BurstEnd;
using std::chrono::milliseconds;

constexpr milliseconds kHandoffTimeoutMs{200}; // resume() waits this long for the first chunk
constexpr int kWritePollSliceMs = 200;         // longest single wait for a full pipe to drain
constexpr milliseconds kReapPollMs{10};        // waitpid polling interval while reaping
constexpr int kPipeCapacityBytes = 4096;       // about 46 ms of audio
constexpr int kBytesPerFrame = 2;              // mono S16
constexpr char kDevNull[] = "/dev/null";

bool is_executable(const std::string& path) {
    return !path.empty() && ::access(path.c_str(), X_OK) == 0;
}

bool is_disabling_value(const char* value) {
    return std::strcmp(value, "0") == 0 || std::strcmp(value, "off") == 0 ||
           std::strcmp(value, "no") == 0;
}

/// Little-endian S16 is what the player is told to expect; swap on a big-endian host.
void to_little_endian(int16_t* samples, size_t count) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    for (size_t i = 0; i < count; ++i) {
        const auto u = static_cast<uint16_t>(samples[i]);
        samples[i] = static_cast<int16_t>(static_cast<uint16_t>((u << 8) | (u >> 8)));
    }
#else
    (void)samples;
    (void)count;
#endif
}

/// Dispositions and the signal mask survive exec; a player started with SIGPIPE
/// ignored or blocked never exits when the pipe closes.
class SpawnAttributes {
  public:
    SpawnAttributes(int stdin_fd) {
        posix_spawn_file_actions_init(&actions_);
        posix_spawn_file_actions_adddup2(&actions_, stdin_fd, STDIN_FILENO);
        posix_spawn_file_actions_addopen(&actions_, STDOUT_FILENO, kDevNull, O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&actions_, STDERR_FILENO, kDevNull, O_WRONLY, 0);

        sigset_t empty;
        sigemptyset(&empty);
        sigset_t defaults;
        sigemptyset(&defaults);
        for (int sig : {SIGPIPE, SIGTERM, SIGINT, SIGALRM})
            sigaddset(&defaults, sig);
        posix_spawnattr_init(&attr_);
        posix_spawnattr_setsigmask(&attr_, &empty);
        posix_spawnattr_setsigdefault(&attr_, &defaults);
        posix_spawnattr_setflags(&attr_, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    }
    ~SpawnAttributes() {
        posix_spawn_file_actions_destroy(&actions_);
        posix_spawnattr_destroy(&attr_);
    }
    SpawnAttributes(const SpawnAttributes&) = delete;
    SpawnAttributes& operator=(const SpawnAttributes&) = delete;

    const posix_spawn_file_actions_t* actions() const {
        return &actions_;
    }
    const posix_spawnattr_t* attr() const {
        return &attr_;
    }

  private:
    posix_spawn_file_actions_t actions_;
    posix_spawnattr_t attr_;
};

} // namespace

PcmPipeSoundBackend::PcmPipeSoundBackend() = default;

PcmPipeSoundBackend::~PcmPipeSoundBackend() {
    shutdown();
}

// ---------------------------------------------------------------------------
// Probing
// ---------------------------------------------------------------------------

std::vector<std::string> PcmPipeSoundBackend::default_players() {
    return {"/usr/bin/aplay", "/usr/local/bin/aplay", "/bin/aplay", "/usr/sbin/aplay"};
}

std::string PcmPipeSoundBackend::find_player(const char* env_override,
                                             const std::vector<std::string>& candidates) {
    if (env_override != nullptr && env_override[0] != '\0') {
        if (is_disabling_value(env_override))
            return {};
        return is_executable(env_override) ? std::string(env_override) : std::string();
    }
    for (const auto& candidate : candidates) {
        if (is_executable(candidate))
            return candidate;
    }
    return {};
}

bool PcmPipeSoundBackend::has_playback_device(const std::string& snd_dir) {
    DIR* dir = ::opendir(snd_dir.c_str());
    if (dir == nullptr)
        return false;
    bool found = false;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        // pcmC<card>D<dev>p is a playback stream; ...c is its capture twin.
        if (name.size() > 4 && name.compare(0, 4, "pcmC") == 0 && name.back() == 'p') {
            found = true;
            break;
        }
    }
    ::closedir(dir);
    return found;
}

std::vector<std::string> PcmPipeSoundBackend::player_args(const std::string& player) {
    return {player, "-q",
            "-t",   "raw",
            "-f",   "S16_LE",
            "-c",   "1",
            "-r",   std::to_string(kSampleRate),
            "-B",   std::to_string(kPlayerBufferUs),
            "-"};
}

bool PcmPipeSoundBackend::available() {
    const char* env = std::getenv(kPlayerEnv);
    const bool has_override = env != nullptr && env[0] != '\0';
    if (find_player(env).empty()) {
        if (has_override && !is_disabling_value(env))
            spdlog::warn("[PcmPipeSound] {}='{}' is not executable", kPlayerEnv, env);
        return false;
    }
    // An explicit override is the operator's word that it plays.
    return has_override || has_playback_device("/dev/snd");
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool PcmPipeSoundBackend::initialize(const std::string& player_path) {
    if (thread_.joinable())
        return true;
    if (!is_executable(player_path)) {
        spdlog::warn("[PcmPipeSound] Player '{}' is not executable", player_path);
        return false;
    }
    player_path_ = player_path;
    running_.store(true, std::memory_order_release);
    thread_ = helix::make_thread(&PcmPipeSoundBackend::thread_main, this);
    spdlog::info("[PcmPipeSound] Audio initialized: {} Hz mono S16 via {}", kSampleRate,
                 player_path_);
    return true;
}

void PcmPipeSoundBackend::shutdown() {
    if (!thread_.joinable())
        return;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        running_.store(false, std::memory_order_release);
    }
    state_cv_.notify_all();
    // Taking the ack lock orders the flag for a resume() about to wait.
    { std::lock_guard<std::mutex> ack_lock(ack_mutex_); }
    ack_cv_.notify_all();

    thread_.join();
    stop_player();
    spdlog::info("[PcmPipeSound] Audio shutdown");
}

// ---------------------------------------------------------------------------
// SoundBackend: voices and render source
// ---------------------------------------------------------------------------

void PcmPipeSoundBackend::set_tone(float freq_hz, float amplitude, float duty_cycle) {
    set_voice(0, freq_hz, amplitude, duty_cycle);
}

void PcmPipeSoundBackend::set_waveform(Waveform w) {
    set_voice_waveform(0, w);
}

void PcmPipeSoundBackend::set_voice(int slot, float freq_hz, float amplitude, float duty_cycle) {
    mixer_.set_voice(slot, freq_hz, amplitude, duty_cycle);
}

void PcmPipeSoundBackend::set_voice_waveform(int slot, Waveform w) {
    mixer_.set_voice_waveform(slot, w);
}

void PcmPipeSoundBackend::silence_voice(int slot) {
    mixer_.silence_voice(slot);
}

void PcmPipeSoundBackend::silence() {
    mixer_.silence_all();
}

void PcmPipeSoundBackend::publish_note(int slot, const NoteEvent& event) {
    mixer_.publish_note(slot, event);
}

void PcmPipeSoundBackend::set_render_source(std::function<void(float*, size_t, int)> fn) {
    mixer_.set_render_source(std::move(fn));
}

void PcmPipeSoundBackend::clear_render_source() {
    mixer_.clear_render_source();
}

void PcmPipeSoundBackend::set_filter(const std::string& type, float cutoff) {
    mixer_.set_filter(type, cutoff);
}

// ---------------------------------------------------------------------------
// SoundBackend: suspend / resume
// ---------------------------------------------------------------------------

void PcmPipeSoundBackend::suspend() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!active_ || suspend_requested_)
        return;
    suspend_requested_ = true;
    suspend_requested_at_ = Clock::now();
}

void PcmPipeSoundBackend::resume() {
    if (ledger_.disabled())
        return;
    uint32_t seq = 0;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        suspend_requested_ = false;
        if (active_)
            return; // the player from the last burst is still alive
        active_ = true;
        seq = ++resume_seq_;
    }
    state_cv_.notify_all();
    if (shutting_down() || !thread_.joinable())
        return;

    // The sequencer starts its step clock when resume() returns, so wait for a
    // rendered chunk (or a failed spawn): notes published before the render
    // thread runs would otherwise be overwritten unheard.
    std::unique_lock<std::mutex> lock(ack_mutex_);
    const bool handed_off = ack_cv_.wait_for(lock, kHandoffTimeoutMs,
                                             [&] { return acked_seq_ >= seq || shutting_down(); });
    if (!handed_off)
        spdlog::debug("[PcmPipeSound] resume handoff timed out");
}

void PcmPipeSoundBackend::acknowledge_handoff() {
    {
        std::lock_guard<std::mutex> state_lock(state_mutex_);
        std::lock_guard<std::mutex> lock(ack_mutex_);
        acked_seq_ = resume_seq_;
    }
    ack_cv_.notify_all();
}

// ---------------------------------------------------------------------------
// Render thread
// ---------------------------------------------------------------------------

void PcmPipeSoundBackend::thread_main() {
    // A dead player must surface as EPIPE from write(), not a process-wide signal.
    sigset_t block;
    sigemptyset(&block);
    sigaddset(&block, SIGPIPE);
    pthread_sigmask(SIG_BLOCK, &block, nullptr);

    for (;;) {
        {
            std::unique_lock<std::mutex> lock(state_mutex_);
            parked_.store(true, std::memory_order_release);
            state_cv_.wait(lock, [this] { return active_ || shutting_down(); });
            parked_.store(false, std::memory_order_release);
        }
        if (shutting_down())
            break;
        stream_burst();
    }
    stop_player();
}

bool PcmPipeSoundBackend::idle_grace_elapsed() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    if (!suspend_requested_ ||
        Clock::now() - suspend_requested_at_ < milliseconds(idle_grace_ms_)) {
        return false;
    }
    suspend_requested_ = false;
    active_ = false;
    return true;
}

void PcmPipeSoundBackend::stream_burst() {
    BurstEnd end = BurstEnd::SpawnFailed;
    if (spawn_player()) {
        end = BurstEnd::Clean;
        std::vector<float> mix(kFramesPerChunk);
        std::vector<int16_t> pcm(kFramesPerChunk);
        int64_t frames = 0;
        bool healthy = false;
        const auto start = Clock::now();

        while (!shutting_down() && !idle_grace_elapsed()) {
            mixer_.render(mix.data(), mix.size());
            helix::audio::VoiceMixer::to_s16(mix.data(), pcm.data(), pcm.size());
            to_little_endian(pcm.data(), pcm.size());
            if (!write_all(reinterpret_cast<const uint8_t*>(pcm.data()),
                           pcm.size() * kBytesPerFrame)) {
                end = BurstEnd::WriteFailed;
                break;
            }
            frames += kFramesPerChunk;
            // One second exceeds the pipe's capacity on purpose: frames still
            // queued in the pipe say nothing about whether the player works.
            if (!healthy && frames >= kSampleRate) {
                ledger_.note_healthy();
                healthy = true;
            }
            acknowledge_handoff();

            const auto due = start + std::chrono::microseconds(frames * 1000000 / kSampleRate) -
                             milliseconds(kLeadMs);
            if (due > Clock::now())
                std::this_thread::sleep_until(due);
        }
    }
    finish_burst(end);
}

void PcmPipeSoundBackend::finish_burst(BurstEnd stream_end) {
    if (shutting_down())
        return; // thread_main() reaps
    BurstEnd end = stream_end;
    const bool exited_cleanly = stop_player();
    if (end == BurstEnd::Clean && !exited_cleanly)
        end = BurstEnd::BadExit;

    const auto verdict = ledger_.record(end);
    if (verdict.just_disabled) {
        spdlog::warn("[PcmPipeSound] {} failed {} times in a row; sound disabled", player_path_,
                     ledger_.consecutive_failures());
    }
    if (verdict.stream_broke || ledger_.disabled()) {
        std::lock_guard<std::mutex> lock(state_mutex_);
        active_ = false;
        suspend_requested_ = false;
    }
    if (verdict.failed)
        acknowledge_handoff(); // a waiting resume() must not sit out its timeout
}

// ---------------------------------------------------------------------------
// Player process and pipe
// ---------------------------------------------------------------------------

bool PcmPipeSoundBackend::spawn_player() {
    int fds[2];
    if (!helix::open_cloexec_pipe(fds)) {
        spdlog::warn("[PcmPipeSound] pipe: {}", std::strerror(errno));
        return false;
    }
    const std::vector<std::string> args = player_args(player_path_);
    std::vector<char*> argv;
    for (const auto& arg : args)
        argv.push_back(const_cast<char*>(arg.c_str()));
    argv.push_back(nullptr);

    helix::ChildEnvironment env = helix::ChildEnvironment::snapshot();
    SpawnAttributes attributes(fds[0]);
    pid_t pid = -1;
    const int err = ::posix_spawn(&pid, player_path_.c_str(), attributes.actions(),
                                  attributes.attr(), argv.data(), env.envp());
    ::close(fds[0]);
    if (err != 0) {
        ::close(fds[1]);
        spdlog::warn("[PcmPipeSound] spawn {}: {}", player_path_, std::strerror(err));
        return false;
    }

    // A full pipe must be a bounded stall, not a render thread blocked in write()
    // that shutdown() cannot join.
    ::fcntl(fds[1], F_SETFL, ::fcntl(fds[1], F_GETFL) | O_NONBLOCK);
#if defined(__linux__) && defined(F_SETPIPE_SZ)
    // Best effort: a kernel that refuses keeps its default size and only costs latency.
    ::fcntl(fds[1], F_SETPIPE_SZ, kPipeCapacityBytes);
#endif
    pipe_fd_ = fds[1];
    player_pid_ = pid;
    spawn_count_.fetch_add(1, std::memory_order_relaxed);
    spdlog::debug("[PcmPipeSound] Started {} (pid {})", player_path_, static_cast<int>(pid));
    return true;
}

bool PcmPipeSoundBackend::write_all(const uint8_t* data, size_t size) {
    int stalled_ms = 0;
    while (size > 0) {
        const ssize_t written = ::write(pipe_fd_, data, size);
        if (written > 0) {
            data += written;
            size -= static_cast<size_t>(written);
            stalled_ms = 0;
            continue;
        }
        if (written < 0 && errno == EINTR)
            continue;
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (shutting_down())
                return false;
            const int slice_ms = std::min(kWritePollSliceMs, write_stall_ms_);
            pollfd pfd{pipe_fd_, POLLOUT, 0};
            const int rc = ::poll(&pfd, 1, slice_ms);
            switch (helix::audio::classify_pipe_wait(rc, errno)) {
            case helix::audio::PipeWait::Retry:
                break;
            case helix::audio::PipeWait::TimedOut:
                stalled_ms += slice_ms;
                if (stalled_ms >= write_stall_ms_) {
                    spdlog::warn("[PcmPipeSound] player stopped reading for {} ms", stalled_ms);
                    return false;
                }
                break;
            case helix::audio::PipeWait::Failed:
                spdlog::warn("[PcmPipeSound] waiting on the player pipe failed: {}",
                             std::strerror(errno));
                return false;
            }
            continue;
        }
        return false;
    }
    return true;
}

bool PcmPipeSoundBackend::stop_player() {
    if (pipe_fd_ >= 0) {
        ::close(pipe_fd_); // EOF: the player drains its buffer and exits
        pipe_fd_ = -1;
    }
    if (player_pid_ <= 0)
        return true;
    const pid_t pid = player_pid_;
    player_pid_ = -1;

    const milliseconds timeout(reap_timeout_ms_);
    helix::ChildWaitResult result = helix::wait_for_exit(pid, timeout, kReapPollMs);
    if (result.outcome == helix::ChildWaitOutcome::TimedOut) {
        spdlog::warn("[PcmPipeSound] {} did not exit after EOF; killing", player_path_);
        ::kill(pid, SIGKILL);
        result = helix::wait_for_exit(pid, timeout, kReapPollMs);
        if (result.outcome == helix::ChildWaitOutcome::TimedOut) {
            // A process stuck in the audio driver cannot die; waiting longer
            // would wedge shutdown().
            spdlog::warn("[PcmPipeSound] {} survived SIGKILL; giving up on it", player_path_);
            return false;
        }
    }
    if (result.outcome == helix::ChildWaitOutcome::WaitFailed)
        return result.wait_errno == ECHILD; // already reaped elsewhere
    return result.exit_code() == 0;
}
