// SPDX-License-Identifier: GPL-3.0-or-later

#include "pcm_pipe_sound_backend.h"
#include "test_helpers/render_source_probe.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace std::chrono_literals;
using helix::audio::BurstEnd;
using helix::audio::BurstFailureLedger;

namespace {

/// A directory removed with its contents when the case ends.
class TempDir {
  public:
    TempDir() {
        char tmpl[] = "/tmp/helix_pcm_pipe_XXXXXX";
        path_ = ::mkdtemp(tmpl);
    }
    ~TempDir() {
        const std::string cmd = "rm -rf '" + path_ + "'";
        [[maybe_unused]] int rc = std::system(cmd.c_str());
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;

    [[nodiscard]] const std::string& path() const {
        return path_;
    }
    [[nodiscard]] std::string file(const std::string& name) const {
        return path_ + "/" + name;
    }

    /// Writes an executable /bin/sh script; `$D` is this directory.
    std::string script(const std::string& name, const std::string& body) const {
        const std::string p = file(name);
        std::ofstream out(p);
        out << "#!/bin/sh\nD='" << path_ << "'\n" << body << "\n";
        out.close();
        ::chmod(p.c_str(), 0755);
        return p;
    }

  private:
    std::string path_;
};

std::string read_whole_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

bool wait_until(const std::function<bool()>& pred, std::chrono::milliseconds timeout = 5000ms) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

/// Records argv (one per line) and stdin.
std::string recording_player(const TempDir& dir) {
    return dir.script("rec", "printf '%s\\n' \"$@\" > \"$D/argv\"\nexec cat > \"$D/pcm\"");
}

std::string reading_player(const TempDir& dir) {
    return dir.script("sink", "exec cat > /dev/null");
}

/// Never reads, ignores EOF, records its pid.
std::string stuck_player(const TempDir& dir) {
    return dir.script("stuck", "echo $$ > \"$D/pid\"\nexec sleep 30");
}

std::vector<int16_t> samples_of(const std::string& bytes) {
    std::vector<int16_t> out(bytes.size() / 2);
    for (size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<int16_t>(static_cast<uint8_t>(bytes[2 * i]) |
                                      (static_cast<uint8_t>(bytes[2 * i + 1]) << 8));
    }
    return out;
}

NoteEvent square_note(float freq, float duration_ms) {
    NoteEvent e;
    e.freq_hz = freq;
    e.velocity = 0.8f;
    e.duration_ms = duration_ms;
    e.wave = Waveform::SQUARE;
    e.attack_ms = 1;
    e.decay_ms = 0;
    e.sustain_level = 1.0f;
    e.release_ms = 5;
    return e;
}

bool is_parked(const PcmPipeSoundBackend& b) {
    return b.is_parked();
}

} // namespace

TEST_CASE("find_player honors an explicit override", "[sound][pcmpipe]") {
    TempDir dir;
    const std::string player = reading_player(dir);

    SECTION("an executable path is returned and candidates are not consulted") {
        REQUIRE(PcmPipeSoundBackend::find_player(player.c_str(), {}) == player);
    }
    SECTION("0, off and no disable it even with an executable candidate") {
        for (const char* off : {"0", "off", "no"})
            REQUIRE(PcmPipeSoundBackend::find_player(off, {player}).empty());
    }
    SECTION("a missing path yields nothing, not a candidate") {
        REQUIRE(PcmPipeSoundBackend::find_player(dir.file("nope").c_str(), {player}).empty());
    }
}

TEST_CASE("find_player falls back to the first executable candidate", "[sound][pcmpipe]") {
    TempDir dir;
    const std::string player = reading_player(dir);
    std::ofstream(dir.file("plain")) << "x";

    REQUIRE(PcmPipeSoundBackend::find_player(
                nullptr, {dir.file("missing"), dir.file("plain"), player}) == player);
    REQUIRE(PcmPipeSoundBackend::find_player("", {dir.file("missing")}).empty());
    REQUIRE(PcmPipeSoundBackend::find_player(nullptr, {}).empty());
}

TEST_CASE("has_playback_device needs a pcmC*D*p node", "[sound][pcmpipe]") {
    TempDir dir;
    REQUIRE_FALSE(PcmPipeSoundBackend::has_playback_device(dir.file("absent")));
    REQUIRE_FALSE(PcmPipeSoundBackend::has_playback_device(dir.path()));

    std::ofstream(dir.file("controlC0")) << "";
    std::ofstream(dir.file("pcmC0D0c")) << "";
    REQUIRE_FALSE(PcmPipeSoundBackend::has_playback_device(dir.path()));

    std::ofstream(dir.file("pcmC0D0p")) << "";
    REQUIRE(PcmPipeSoundBackend::has_playback_device(dir.path()));
}

TEST_CASE("player_args asks for raw mono S16_LE on stdin", "[sound][pcmpipe]") {
    const auto args = PcmPipeSoundBackend::player_args("/x/aplay");
    REQUIRE(args.front() == "/x/aplay");
    REQUIRE(args.back() == "-");
    auto has_pair = [&](const std::string& flag, const std::string& value) {
        for (size_t i = 0; i + 1 < args.size(); ++i)
            if (args[i] == flag && args[i + 1] == value)
                return true;
        return false;
    };
    REQUIRE(has_pair("-t", "raw"));
    REQUIRE(has_pair("-f", "S16_LE"));
    REQUIRE(has_pair("-c", "1"));
    REQUIRE(has_pair("-r", "44100"));
    REQUIRE(std::find(args.begin(), args.end(), "-q") != args.end());
}

TEST_CASE("initialize refuses a player it cannot run", "[sound][pcmpipe]") {
    TempDir dir;
    std::ofstream(dir.file("plain")) << "x";
    PcmPipeSoundBackend backend;
    REQUIRE_FALSE(backend.initialize(dir.file("plain")));
    REQUIRE_FALSE(backend.initialize(""));
    REQUIRE(backend.spawn_count() == 0);
}

TEST_CASE("a burst streams the published note to the player", "[sound][pcmpipe][slow]") {
    TempDir dir;
    PcmPipeSoundBackend backend;
    backend.set_idle_grace_ms(500);
    REQUIRE(backend.initialize(recording_player(dir)));
    REQUIRE(wait_until([&] { return is_parked(backend); }));

    backend.resume();
    backend.publish_note(0, square_note(440, 100));
    std::this_thread::sleep_for(150ms);
    backend.suspend();
    REQUIRE(wait_until([&] { return is_parked(backend); }));

    REQUIRE(backend.spawn_count() == 1);
    REQUIRE_FALSE(backend.player_disabled());
    const std::string argv = read_whole_file(dir.file("argv"));
    for (const char* want : {"-t\nraw\n", "-f\nS16_LE\n", "-c\n1\n", "-r\n44100\n"})
        REQUIRE(argv.find(want) != std::string::npos);

    const auto pcm = samples_of(read_whole_file(dir.file("pcm")));
    REQUIRE(pcm.size() >= 4410);
    int peak = 0;
    for (size_t i = 0; i < std::min<size_t>(pcm.size(), 8820); ++i)
        peak = std::max(peak, std::abs(static_cast<int>(pcm[i])));
    REQUIRE(peak > 20000);
    REQUIRE(pcm.back() == 0);
}

TEST_CASE("a resume inside the idle grace reuses the player", "[sound][pcmpipe][slow]") {
    TempDir dir;
    PcmPipeSoundBackend backend;
    backend.set_idle_grace_ms(300);
    REQUIRE(backend.initialize(reading_player(dir)));

    backend.resume();
    REQUIRE(wait_until([&] { return backend.spawn_count() == 1; }));
    backend.suspend();
    backend.resume();
    backend.suspend();
    REQUIRE(wait_until([&] { return is_parked(backend); }));
    REQUIRE(backend.spawn_count() == 1);

    backend.resume();
    REQUIRE(wait_until([&] { return backend.spawn_count() == 2; }, 3000ms));
    backend.suspend();
    REQUIRE(wait_until([&] { return is_parked(backend); }));
}

TEST_CASE("a player that keeps failing disables the backend", "[sound][pcmpipe][slow]") {
    TempDir dir;
    std::string player;
    int expected_spawns = 3;
    bool remove_binary = false;

    SECTION("exits before reading") {
        player = dir.script("fail", "exit 1");
    }
    SECTION("exits nonzero after EOF") {
        player = dir.script("late", "cat > /dev/null\nexit 3");
    }
    SECTION("binary gone after initialize") {
        player = dir.script("gone", "exit 0");
        remove_binary = true;
        expected_spawns = 0;
    }
    SECTION("ignores EOF") {
        player = stuck_player(dir);
    }

    PcmPipeSoundBackend backend;
    backend.set_idle_grace_ms(10);
    backend.set_failure_timeouts_ms(20, 20);
    REQUIRE(backend.initialize(player));
    if (remove_binary)
        ::unlink(player.c_str());

    for (int round = 0; round < 3; ++round) {
        backend.resume();
        backend.suspend();
        REQUIRE(wait_until(
            [&] { return is_parked(backend) && backend.consecutive_failures() == round + 1; }));
    }
    REQUIRE(backend.player_disabled());

    backend.resume();
    std::this_thread::sleep_for(20ms);
    REQUIRE(backend.spawn_count() == expected_spawns);
    REQUIRE(is_parked(backend));
}

TEST_CASE("a player that stops reading fails the burst without a suspend",
          "[sound][pcmpipe][slow]") {
    TempDir dir;
    PcmPipeSoundBackend backend;
    backend.set_failure_timeouts_ms(20, 20);
    REQUIRE(backend.initialize(stuck_player(dir)));

    for (int round = 0; round < 3; ++round) {
        backend.resume();
        REQUIRE(wait_until(
            [&] { return is_parked(backend) && backend.consecutive_failures() == round + 1; }));
    }
    REQUIRE(backend.player_disabled());
}

TEST_CASE("a second of clean streaming clears the failure count", "[sound][pcmpipe][slow]") {
    TempDir dir;
    const std::string player =
        dir.script("flaky", "if [ ! -e \"$D/marker\" ]; then touch \"$D/marker\"; exit 1; fi\n"
                            "exec cat > /dev/null");
    PcmPipeSoundBackend backend;
    backend.set_idle_grace_ms(1100);
    REQUIRE(backend.initialize(player));

    backend.resume();
    REQUIRE(wait_until([&] { return backend.consecutive_failures() == 1 && is_parked(backend); }));

    backend.resume();
    backend.suspend();
    REQUIRE(wait_until([&] { return is_parked(backend); }, 8000ms));
    REQUIRE(backend.consecutive_failures() == 0);
}

TEST_CASE("clear_render_source waits out a call in flight", "[sound][pcmpipe][slow][2161]") {
    TempDir dir;
    helix::test::RenderSourceProbe probe;
    PcmPipeSoundBackend backend;
    REQUIRE(backend.initialize(reading_player(dir)));

    backend.set_render_source(probe.source());
    backend.resume();
    REQUIRE(probe.wait_for_call_in_flight());

    const auto before = std::chrono::steady_clock::now();
    backend.clear_render_source();
    const auto waited = std::chrono::steady_clock::now() - before;

    REQUIRE(helix::test::within_one_call(waited, probe.last_call()));
    REQUIRE(probe.captured_gone());
    REQUIRE_FALSE(probe.in_call());
    REQUIRE(probe.no_call_after(probe.calls()));
}

#ifdef __linux__
TEST_CASE("a full pipe holds the renderer back", "[sound][pcmpipe][slow]") {
    TempDir dir;
    std::atomic<int> chunks{0};
    PcmPipeSoundBackend backend;
    backend.set_failure_timeouts_ms(2000, 50);
    REQUIRE(backend.initialize(stuck_player(dir)));
    backend.set_render_source([&chunks](float*, size_t, int) { ++chunks; });

    backend.resume();
    std::this_thread::sleep_for(400ms);

    const int limit = static_cast<int>(sysconf(_SC_PAGESIZE)) / 1024 + 2;
    REQUIRE(chunks.load() <= limit);
    backend.clear_render_source();
}
#endif

TEST_CASE("shutdown kills and reaps a player that ignores EOF", "[sound][pcmpipe][slow]") {
    TempDir dir;
    PcmPipeSoundBackend backend;
    backend.set_failure_timeouts_ms(2000, 50);
    REQUIRE(backend.initialize(stuck_player(dir)));
    backend.resume();
    REQUIRE(wait_until([&] { return !read_whole_file(dir.file("pid")).empty(); }));
    const int pid = std::atoi(read_whole_file(dir.file("pid")).c_str());
    REQUIRE(pid > 0);

    backend.shutdown();

    // A zombie would still answer signal 0.
    REQUIRE(::kill(pid, 0) == -1);
    REQUIRE(errno == ESRCH);
}

TEST_CASE("destroying the backend mid-note joins cleanly", "[sound][pcmpipe]") {
    TempDir dir;
    {
        PcmPipeSoundBackend backend;
        REQUIRE(backend.initialize(recording_player(dir)));
        backend.resume();
        backend.publish_note(0, square_note(440, 5000));
        REQUIRE(wait_until([&] { return !read_whole_file(dir.file("argv")).empty(); }));
    }
    REQUIRE(read_whole_file(dir.file("argv")).find("S16_LE") != std::string::npos);
}

TEST_CASE("a plain tone after a filtered note is unfiltered", "[sound][pcmpipe][slow]") {
    TempDir dir;
    PcmPipeSoundBackend backend;
    backend.set_idle_grace_ms(100);
    REQUIRE(backend.initialize(recording_player(dir)));

    backend.resume();
    NoteEvent filtered = square_note(6000, 100);
    filtered.filter_type = 1;
    filtered.filter_cutoff = 300;
    backend.publish_note(0, filtered);
    std::this_thread::sleep_for(40ms);
    backend.set_voice(0, 6000, 0.8f, 0.5f);
    std::this_thread::sleep_for(250ms);
    backend.suspend();
    REQUIRE(wait_until([&] { return is_parked(backend); }));

    int peak = 0;
    for (int16_t s : samples_of(read_whole_file(dir.file("pcm"))))
        peak = std::max(peak, std::abs(static_cast<int>(s)));
    REQUIRE(peak > 20000);
}

TEST_CASE("a failed wait on the player pipe ends the burst instead of spinning",
          "[sound][pcmpipe]") {
    using helix::audio::classify_pipe_wait;
    using helix::audio::PipeWait;
    CHECK(classify_pipe_wait(1, 0) == PipeWait::Retry);
    CHECK(classify_pipe_wait(0, 0) == PipeWait::TimedOut);
    CHECK(classify_pipe_wait(-1, EINTR) == PipeWait::Retry);
    CHECK(classify_pipe_wait(-1, EINVAL) == PipeWait::Failed);
    CHECK(classify_pipe_wait(-1, ENOMEM) == PipeWait::Failed);
}

TEST_CASE("BurstFailureLedger counts failures and latches the disable", "[sound][pcmpipe]") {
    BurstFailureLedger ledger;

    SECTION("every end but Clean counts") {
        for (BurstEnd end : {BurstEnd::SpawnFailed, BurstEnd::WriteFailed, BurstEnd::BadExit}) {
            BurstFailureLedger fresh;
            const auto verdict = fresh.record(end);
            REQUIRE(verdict.failed);
            REQUIRE(fresh.consecutive_failures() == 1);
            REQUIRE(verdict.stream_broke == (end != BurstEnd::BadExit));
        }
    }
    SECTION("a clean burst changes nothing") {
        ledger.record(BurstEnd::WriteFailed);
        const auto verdict = ledger.record(BurstEnd::Clean);
        REQUIRE_FALSE(verdict.failed);
        REQUIRE(ledger.consecutive_failures() == 1);
    }
    SECTION("a healthy second resets the count") {
        ledger.record(BurstEnd::BadExit);
        ledger.record(BurstEnd::BadExit);
        ledger.note_healthy();
        REQUIRE(ledger.consecutive_failures() == 0);
        ledger.record(BurstEnd::BadExit);
        REQUIRE_FALSE(ledger.disabled());
    }
    SECTION("the third failure in a row disables, once") {
        REQUIRE_FALSE(ledger.record(BurstEnd::SpawnFailed).just_disabled);
        REQUIRE_FALSE(ledger.record(BurstEnd::WriteFailed).just_disabled);
        REQUIRE_FALSE(ledger.disabled());
        REQUIRE(ledger.record(BurstEnd::BadExit).just_disabled);
        REQUIRE(ledger.disabled());
        REQUIRE_FALSE(ledger.record(BurstEnd::BadExit).just_disabled);
    }
}
