// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/live_thread_count.h"
#include "../test_helpers/pwm_sound_backend_test_access.h"
#include "../test_helpers/render_source_probe.h"
#include "../test_helpers/scoped_env.h"
#include "pwm_sound_backend.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sched.h>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using Catch::Approx;

// Temp directory sysfs mock

/// Read the first line of a sysfs mock file.
static std::string read_sysfs_file(const std::string& path) {
    std::ifstream f(path);
    std::string content;
    std::getline(f, content);
    return content;
}

/// A temp directory standing in for /sys/class/pwm, removed on destruction. With
/// @p channel >= 0 the channel is exported: <base>/pwmchip<chip>/pwm<channel>/
/// {period,duty_cycle,enable}. With -1 only <base>/pwmchip<chip>/{export,npwm} exist, and
/// with chip -1 the root is empty.
struct MockSysfs {
    std::string base;
    std::string pwm; ///< the channel directory

    explicit MockSysfs(int chip = 0, int channel = 6) {
        std::string tmpl = "/tmp/pwm_test_XXXXXX";
        char* dir = mkdtemp(tmpl.data());
        REQUIRE(dir != nullptr);
        base = dir;
        if (chip < 0) {
            return;
        }
        const std::string chip_dir = base + "/pwmchip" + std::to_string(chip);
        pwm = chip_dir + "/pwm" + std::to_string(channel);
        const std::string leaf = channel < 0 ? chip_dir : pwm;
        REQUIRE(system(("mkdir -p " + leaf).c_str()) == 0);
        if (channel < 0) {
            std::ofstream(chip_dir + "/export") << "0";
            std::ofstream(chip_dir + "/npwm") << "16";
        } else {
            std::ofstream(pwm + "/period") << "0";
            std::ofstream(pwm + "/duty_cycle") << "0";
            std::ofstream(pwm + "/enable") << "0";
        }
    }

    ~MockSysfs() {
        std::error_code ec;
        std::filesystem::remove_all(base, ec);
    }

    std::string read(const char* file) const {
        return read_sysfs_file(pwm + "/" + file);
    }
};

// Audible floor: min_tick_ms default + HELIX_PWM_MIN_NOTE_MS override

TEST_CASE("min note floor defaults to 20 ms and HELIX_PWM_MIN_NOTE_MS clamps to 10-100",
          "[sound][pwm]") {
    helix::ScopedEnv guard("HELIX_PWM_MIN_NOTE_MS", nullptr);
    MockSysfs sysfs;
    CHECK(PWMSoundBackend(sysfs.base, 0, 6).min_tick_ms() == Approx(20.0f)); // before initialize

    struct Row {
        const char* env;
        float floor_ms;
    };
    const Row rows[] = {
        {nullptr, 20.0f}, {"45", 45.0f},           {"5", 10.0f}, {"500", 100.0f}, {"0", 20.0f},
        {"-3", 20.0f},    {"not-a-number", 20.0f},
    };
    for (const auto& row : rows) {
        CAPTURE(row.env);
        helix::ScopedEnv env("HELIX_PWM_MIN_NOTE_MS", row.env);
        PWMSoundBackend backend(sysfs.base, 0, 6);
        REQUIRE(backend.initialize());
        CHECK(backend.min_tick_ms() == Approx(row.floor_ms));
    }
}

// Channel auto-export on initialize()

TEST_CASE("initialize exports a missing channel only when auto-export is on", "[sound][pwm]") {
    // A plain-file mock never materializes pwm6, so initialize() fails in every row and the
    // export file shows whether the channel was asked for.
    struct Row {
        const char* name;
        int chip; ///< -1: no pwmchip at all
        bool auto_export;
        const char* exported; ///< the export file, seeded with "0"
    };
    const Row rows[] = {
        {"channel missing", 0, true, "6"},
        {"auto-export off", 0, false, "0"},
        {"no pwmchip", -1, true, ""},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MockSysfs sysfs(row.chip, -1);
        if (row.chip >= 0) {
            std::ofstream(sysfs.base + "/pwmchip0/export") << "0";
        }
        PWMSoundBackend backend(sysfs.base, 0, 6);
        backend.set_auto_export(row.auto_export);
        CHECK_FALSE(backend.initialize());
        CHECK(read_sysfs_file(sysfs.base + "/pwmchip0/export") == row.exported);
    }
}

// set_tone() writes correct sysfs values

TEST_CASE("every way of going silent leaves the channel disabled", "[sound][pwm]") {
    struct Row {
        const char* name;
        void (*silence)(PWMSoundBackend&);
    };
    const Row rows[] = {
        {"shutdown", [](PWMSoundBackend& b) { b.shutdown(); }},
        {"zero amplitude", [](PWMSoundBackend& b) { b.set_tone(440.0f, 0.0f, 0.5f); }},
        {"zero frequency", [](PWMSoundBackend& b) { b.set_tone(0.0f, 1.0f, 0.5f); }},
        {"silence", [](PWMSoundBackend& b) { b.silence(); }},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        MockSysfs sysfs;
        PWMSoundBackend backend(sysfs.base, 0, 6);
        REQUIRE(backend.initialize());
        backend.set_tone(440.0f, 1.0f, 0.5f);
        REQUIRE(backend.is_enabled());

        row.silence(backend);
        CHECK_FALSE(backend.is_enabled());
        CHECK(sysfs.read("enable") == "0");
    }
}

// Tone-mode only (PC-speaker mode)

TEST_CASE("set_tone skips a repeat of the sounding tone, not the first after silence",
          "[sound][pwm]") {
    MockSysfs sysfs;
    PWMSoundBackend backend(sysfs.base, 0, 6);
    REQUIRE(backend.initialize());
    auto writes = [&backend]() { return PWMSoundBackendTestAccess::tone_writes(backend); };

    backend.set_tone(440.0f, 0.8f, 0.5f);
    const uint64_t first = writes();
    REQUIRE(first >= 1);
    // The sequencer repeats a held note every tick.
    backend.set_tone(440.0f, 0.8f, 0.5f);
    CHECK(writes() == first);
    // A changed frequency (in band, unlike 880 which 440 shifts to) or amplitude writes.
    backend.set_tone(1000.0f, 0.8f, 0.5f);
    CHECK(writes() == first + 1);
    backend.set_tone(1000.0f, 0.4f, 0.5f);
    CHECK(writes() == first + 2);

    backend.silence();
    backend.set_tone(1000.0f, 0.4f, 0.5f);
    CHECK(writes() == first + 3);
    CHECK(sysfs.read("enable") == "1");
}

// Piezo-band octave shift

TEST_CASE("set_tone shifts out-of-band notes into the piezo band", "[sound][pwm]") {
    MockSysfs sysfs;
    PWMSoundBackend backend(sysfs.base, 0, 6);
    REQUIRE(backend.initialize());

    // 110 Hz is near-inaudible on the piezo; it emits at 880 Hz
    backend.set_tone(110.0f, 1.0f, 0.5f);
    REQUIRE(sysfs.read("period") == std::to_string(PWMSoundBackend::freq_to_period_ns(880.0f)));

    // 3 kHz is past the transducer's response; it emits at 1500 Hz
    backend.set_tone(3000.0f, 1.0f, 0.5f);
    REQUIRE(sysfs.read("period") == std::to_string(PWMSoundBackend::freq_to_period_ns(1500.0f)));

    // In-band passes through unchanged
    backend.set_tone(1000.0f, 1.0f, 0.5f);
    REQUIRE(sysfs.read("period") == "1000000");
}

// PCM render loop (virtual clock)

namespace {

/// Virtual monotonic clock. wait_until() jumps `now` to the deadline instead
/// of sleeping, so a whole park/resume cycle runs in milliseconds of real
/// time. arm_jump() schedules a one-shot forward jump that fires inside the
/// next read() — the catch-up test uses it to simulate a scheduling stall.
/// wait_until() also records every deadline it receives; the pacing test
/// asserts on them after the render thread is joined.
class VirtualClock {
  public:
    /// Virtual time starts here — far from machine-uptime-scale CLOCK_MONOTONIC
    /// values, so a schedule base wrongly derived from the real clock is
    /// trivially distinguishable.
    static constexpr int64_t kStartNs = 1000000000LL;

    int64_t read() {
        if (jump_armed_.exchange(false)) {
            now_ += jump_ns_;
        }
        return now_;
    }

    void wait_until(int64_t deadline) {
        if (deadline > now_) {
            now_ = deadline;
        }
        deadlines_.push_back(deadline);
        deadline_count_.fetch_add(1, std::memory_order_release);
    }

  private:
    // now_/deadlines_ are only touched from the render thread (both seams run
    // there); the test thread only arms the jump and reads the counters.
    int64_t now_ = kStartNs;
    int64_t jump_ns_ = 0;
    std::atomic<bool> jump_armed_{false};
    std::vector<int64_t> deadlines_;
    std::atomic<int64_t> deadline_count_{0};
};

/// Mock sysfs + initialized backend with the virtual clock and a shrunken
/// park threshold installed BEFORE the render thread starts.
///
/// Any shared state a source lambda captures by reference must be declared
/// BEFORE the harness: the destructor clears the render source (joining the
/// render thread) and runs before those locals die.
struct PwmVirtualRun {
    MockSysfs sysfs;
    std::unique_ptr<PWMSoundBackend> backend;
    VirtualClock clock;

    explicit PwmVirtualRun(int park_threshold) {
        backend = std::make_unique<PWMSoundBackend>(sysfs.base, 0, 6);
        REQUIRE(backend->initialize());
        PWMSoundBackendTestAccess::set_park_silent_buffers(*backend, park_threshold);
        PWMSoundBackendTestAccess::set_now_fn(*backend, [this] { return clock.read(); });
        PWMSoundBackendTestAccess::set_wait_until_fn(
            *backend, [this](int64_t deadline) { clock.wait_until(deadline); });
    }

    ~PwmVirtualRun() {
        backend->clear_render_source();
    }
};

/// Poll pred() every 1 ms of real time until true or timeout. The render thread runs at
/// SCHED_IDLE, so a loaded runner starves it first: the generous default is paid only then.
bool wait_for(const std::function<bool()>& pred, int timeout_ms = 15000) {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

} // namespace

// The source captures a tracker its owner destroys as soon as
// clear_render_source() returns (prestonbrown/helixscreen#2010). The probe
// is declared first, so it outlives the backend and whatever still runs the
// source.
TEST_CASE("PWMSoundBackend::clear_render_source waits out a render call in flight",
          "[sound][pwm][2161]") {
    helix::test::RenderSourceProbe probe;
    PwmVirtualRun run(2);
    run.backend->set_render_source(probe.source());

    // A finished call behind it and one in flight.
    REQUIRE(probe.wait_for_call_in_flight());

    run.backend->clear_render_source();
    CHECK(probe.captured_gone());
    CHECK_FALSE(probe.in_call());
    CHECK(probe.no_call_after(probe.calls()));
}

TEST_CASE("parked loop resumes on non-silent buffer", "[sound][pwm]") {
    std::atomic<bool> silent{true}; // declared before run: outlives the join
    PwmVirtualRun run(2);
    run.backend->set_render_source([&silent](float* buf, size_t frames, int) {
        float v = silent.load() ? 0.0f : 0.5f;
        for (size_t i = 0; i < frames; i++) {
            buf[i] = v;
        }
    });

    REQUIRE(wait_for([&] { return PWMSoundBackendTestAccess::parked(*run.backend); }));
    // Park drops both duty and enable: the channel is off, not held at a mid-scale duty.
    REQUIRE(run.sysfs.read("enable") == "0");
    REQUIRE(run.sysfs.read("duty_cycle") == "0");

    silent.store(false);
    REQUIRE(wait_for([&] { return !PWMSoundBackendTestAccess::parked(*run.backend); }));

    // Resume re-enables the channel and duty writes continue.
    REQUIRE(run.sysfs.read("enable") == "1");
    uint64_t w1 = PWMSoundBackendTestAccess::duty_writes(*run.backend);
    REQUIRE(wait_for([&] { return PWMSoundBackendTestAccess::duty_writes(*run.backend) > w1; }));
}

TEST_CASE("a render source that fills nothing parks - stale buffer content is not audio",
          "[sound][pwm]") {
    std::atomic<int> full_buffers{0};
    PwmVirtualRun run(2);
    run.backend->set_render_source([&full_buffers](float* buf, size_t frames, int) {
        if (frames != static_cast<size_t>(PWMSoundBackend::kPcmRenderBufferFrames)) {
            return; // probe calls: write nothing
        }
        // First buffer: real audio. Every later buffer: return without
        // touching the buffer — only the loop's pre-clear makes those silent;
        // without it the stale non-zero content would play (and never park).
        if (full_buffers.fetch_add(1) == 0) {
            for (size_t i = 0; i < frames; i++) {
                buf[i] = 0.5f;
            }
        }
    });

    REQUIRE(wait_for([&] { return PWMSoundBackendTestAccess::parked(*run.backend); }));
}

TEST_CASE("clear_render_source joins the render thread even while parked", "[sound][pwm]") {
    // stop_render_thread() unconditionally joins render_thread_, so once
    // clear_render_source() returns the render thread has already run to
    // completion - join() only returns after that. A freshly joined pthread's
    // entry under /proc/<pid>/task can still be visible for a brief window
    // after join() returns (kernel task teardown trails the join wakeup), so
    // this settles on the thread count rather than asserting it drops the
    // instant clear_render_source() does.
    const int before = helix::test::live_thread_count();
    REQUIRE(before >= 0);

    std::atomic<int> full_buffers{0};
    PwmVirtualRun run(2);
    run.backend->set_render_source([&full_buffers](float* buf, size_t frames, int) {
        if (frames != static_cast<size_t>(PWMSoundBackend::kPcmRenderBufferFrames)) {
            return;
        }
        if (full_buffers.fetch_add(1) == 0) {
            for (size_t i = 0; i < frames; i++) {
                buf[i] = 0.5f;
            }
        }
    });

    // Parked: the render loop polls through the same virtual-clock
    // wait_until() this test drives, which returns instantly instead of
    // sleeping, so any stop-latency regression shows up immediately rather
    // than hiding behind a real sleep interval.
    REQUIRE(wait_for([&] { return PWMSoundBackendTestAccess::parked(*run.backend); }));
    run.backend->clear_render_source();

    // The tid lingers in /proc/<pid>/task after join() returns: kernel task
    // teardown trails the join wakeup. This asserts the thread exits, not how
    // quickly, and a sharded run oversubscribes every core and stretches that
    // tail well past any fixed budget worth hardcoding.
    REQUIRE(wait_for([&] { return helix::test::live_thread_count() == before; }));
}

// SCHED_IDLE is a Linux scheduling policy. On a host that has no such policy
// there is no behavior here to assert.
#ifdef SCHED_IDLE
TEST_CASE("render thread applies SCHED_IDLE", "[sound][pwm]") {
    PwmVirtualRun run(8);
    run.backend->set_render_source([](float* buf, size_t frames, int) {
        for (size_t i = 0; i < frames; i++) {
            buf[i] = 0.25f;
        }
    });

    REQUIRE(wait_for([&] { return PWMSoundBackendTestAccess::duty_writes(*run.backend) > 0; }));

    // CHECK, not REQUIRE: an unprivileged sandbox may refuse SCHED_IDLE; the
    // loop logs that and continues at SCHED_OTHER (policy stays -1).
    CHECK(PWMSoundBackendTestAccess::applied_sched_policy(*run.backend) == SCHED_IDLE);
}
#endif // SCHED_IDLE

// PCM render loop (real clock) — [slow], excluded from make test-run

TEST_CASE("render loop paces near 8 kHz with real clock", "[sound][pwm][slow]") {
    MockSysfs sysfs;
    PWMSoundBackend backend(sysfs.base, 0, 6);
    REQUIRE(backend.initialize());

    // Times a fixed number of writes rather than counting writes in a fixed
    // window: the thread is SCHED_IDLE, so a loaded host legitimately starves
    // it, and load can only make these writes slower. A loop that stops
    // pacing bursts them in a few ms; an over-sleep of orders of magnitude
    // (a unit error in the deadline) misses wait_for's timeout.
    constexpr uint64_t kWrites = 800; // 100 ms of audio at 8 kHz
    const auto start = std::chrono::steady_clock::now();
    backend.set_render_source([](float* buf, size_t frames, int sr) {
        for (size_t i = 0; i < frames; i++) {
            buf[i] = 0.4f * std::sin(2.0f * 3.14159265f * 440.0f * static_cast<float>(i) /
                                     static_cast<float>(sr));
        }
    });

    REQUIRE(wait_for([&] { return PWMSoundBackendTestAccess::duty_writes(backend) >= kWrites; }));
    const auto elapsed = std::chrono::steady_clock::now() - start;
    backend.clear_render_source();

    REQUIRE(elapsed >= std::chrono::milliseconds(50));
}

TEST_CASE("clear_render_source joins promptly while parked", "[sound][pwm][slow]") {
    MockSysfs sysfs;
    PWMSoundBackend backend(sysfs.base, 0, 6);
    REQUIRE(backend.initialize());
    PWMSoundBackendTestAccess::set_park_silent_buffers(backend, 2);

    backend.set_render_source(
        [](float* buf, size_t frames, int) { std::memset(buf, 0, frames * sizeof(float)); });

    // Real clock: 2 silent buffers of 64 ms each before the park lands.
    REQUIRE(wait_for([&] { return PWMSoundBackendTestAccess::parked(backend); }, 5000));

    auto t0 = std::chrono::steady_clock::now();
    backend.clear_render_source();
    auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    // Parked polls sleep 10 ms per cycle; the join must not wait out a buffer.
    REQUIRE(elapsed_ms < 250);
}

// Channel never left sounding

TEST_CASE("set_tone keeps a quiet tone audible", "[sound][pwm]") {
    // Master volume arrives squared in the amplitude (a 25% slider is 0.06),
    // so the backend must not gate small amplitudes itself.
    MockSysfs sysfs;

    PWMSoundBackend backend(sysfs.base, 0, 6);
    REQUIRE(backend.initialize());

    backend.set_tone(587.0f, 0.06f, 0.5f);
    REQUIRE(sysfs.read("enable") == "1");
}

TEST_CASE("silence_signal_safe disables the live channel until shutdown", "[sound][pwm]") {
    MockSysfs sysfs;

    PWMSoundBackend backend(sysfs.base, 0, 6);
    REQUIRE(backend.initialize());
    backend.set_tone(587.0f, 0.5f, 0.5f);
    REQUIRE(sysfs.read("enable") == "1");

    PWMSoundBackend::silence_signal_safe();
    REQUIRE(sysfs.read("enable") == "0");

    backend.set_tone(880.0f, 0.5f, 0.5f);
    backend.shutdown();
    std::ofstream(sysfs.pwm + "/enable") << "1";
    PWMSoundBackend::silence_signal_safe(); // no backend: touches nothing
    REQUIRE(sysfs.read("enable") == "1");
}

// Named buzzer channel: setting, with the env var as an override

TEST_CASE("resolve_channel takes the env override, then the setting, skipping malformed values",
          "[sound][pwm]") {
    struct Row {
        const char* setting;
        const char* env;
        bool ok;
        int chip; ///< -1: a rejected value writes neither output
        int channel;
    };
    const Row rows[] = {
        {"0:1", nullptr, true, 0, 1},     {"2:3", "", true, 2, 3},
        {"0:1", "1:0", true, 1, 0},       {"0:0", "0:0x", true, 0, 0},
        {"0", nullptr, false, -1, -1},    {"0:", nullptr, false, -1, -1},
        {":0", nullptr, false, -1, -1},   {"a:b", nullptr, false, -1, -1},
        {"-1:0", nullptr, false, -1, -1}, {"0:0:1", nullptr, false, -1, -1},
        {"", nullptr, false, -1, -1},
    };
    for (const auto& row : rows) {
        CAPTURE(row.setting, row.env);
        int chip = -1;
        int channel = -1;
        CHECK(PWMSoundBackend::resolve_channel(row.setting, row.env, chip, channel) == row.ok);
        CHECK(chip == row.chip);
        CHECK(channel == row.channel);
    }
}

// open_named_channel: the named-buzzer step of SoundManager::create_backend

TEST_CASE("open_named_channel opens only a configured channel whose sysfs node exists",
          "[sound][pwm]") {
    // A real 0:6 sits under the root, so an unconfigured row is refused for that reason alone.
    MockSysfs sysfs;
    std::ofstream(sysfs.base + "/pwmchip0/export") << "42";

    struct Row {
        const char* setting;
        const char* env;
        bool opens;
    };
    const Row rows[] = {
        {"0:6", nullptr, true},      {"", nullptr, false},    {"", "", false},
        {"garbage", nullptr, false}, {"1:2", nullptr, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.setting, row.env);
        auto pwm = PWMSoundBackend::open_named_channel(row.setting, row.env, sysfs.base);
        REQUIRE((pwm != nullptr) == row.opens);
        if (pwm) {
            CHECK(pwm->channel_path() == sysfs.pwm);
            // A channel named for HelixScreen alone: a Klipper M300 never displaces it.
            CHECK_FALSE(pwm->owns_sysfs_pwm_channel());
        }
    }
    CHECK(read_sysfs_file(sysfs.base + "/pwmchip0/export") == "42");
}
