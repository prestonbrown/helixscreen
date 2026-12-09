// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#if HELIX_ENABLE_SCREENSAVER

#include "../lvgl_test_fixture.h"
#include "../test_helpers/aqua_sim_test_access.h"
#include "../test_helpers/screensaver_clock_scopes.h"
#include "../test_helpers/screensaver_sim_kit.h"
#include "../test_helpers/screensaver_test_access.h"
#include "asset_manager.h"
#include "display_settings_manager.h"
#include "screensaver_analog_clock.h"
#include "screensaver_aqua.h"
#include "screensaver_eyes.h"
#include "screensaver_fireflies.h"
#include "screensaver_fireworks.h"
#include "screensaver_flip_clock.h"
#include "screensaver_highfly.h"
#include "screensaver_hyperspace.h"
#include "screensaver_maze.h"
#include "screensaver_nixie_clock.h"
#include "screensaver_pipes.h"
#include "screensaver_starfield.h"
#include "theme_manager.h"

#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"

// Pixel fingerprints of every canvas saver. A fixed seed, a fixed resolution and fixed frame
// times make a run draw the same pixels every time, so any change to a single drawn pixel
// changes the hash. The recorded values live in kFingerprintFile; with
// HELIX_SCREENSAVER_FINGERPRINT_WRITE set, a test records the value it computes and fails, so
// a recording run can never pass as a comparison.

using helix::ui::AnalogClockScreensaver;
using helix::ui::AnalogStyle;
using helix::ui::AquaScreensaver;
using helix::ui::ClockInput;
using helix::ui::ClockPrintPhase;
using helix::ui::EyesScreensaver;
using helix::ui::FirefliesScreensaver;
using helix::ui::FireworksScreensaver;
using helix::ui::FlipClockScreensaver;
using helix::ui::HighFlyScreensaver;
using helix::ui::HyperspaceScreensaver;
using helix::ui::MazeArtSources;
using helix::ui::MazeScreensaver;
using helix::ui::NixieClockScreensaver;

namespace {

constexpr const char* kFingerprintFile = "tests/fixtures/screensaver/fingerprints.txt";
using helix::test::fnv1a;
using helix::test::frame_fnv1a;
using helix::test::frame_of;
using helix::test::kFnv1aOffset;
using helix::test::kUnevenFrameMs;

/// Hash of every pixel byte of the canvas, row by row, leaving out any stride padding.
uint64_t canvas_hash(lv_obj_t* canvas) {
    if (canvas == nullptr) {
        FAIL("the saver has no canvas");
    }
    return frame_fnv1a(frame_of(lv_canvas_get_draw_buf(canvas)));
}

/// Folds one frame's hash into the run's.
uint64_t fold(uint64_t run, uint64_t frame) {
    uint8_t bytes[8];
    for (int i = 0; i < 8; i++) {
        bytes[i] = static_cast<uint8_t>(frame >> (8 * i));
    }
    return fnv1a(run, bytes, sizeof(bytes));
}

constexpr uint32_t kSteadyMs[] = {100};

/// What a clock saver reads during a run: 10:08:30 when it starts, the clock moving with the
/// run, and a print with an hour and a bit left when `printing` is set.
ClockInput clock_input_at(uint32_t elapsed_ms, bool printing) {
    ClockInput in;
    in.seconds_of_day = 10 * 3600 + 8 * 60 + 30 + static_cast<int32_t>(elapsed_ms / 1000);
    in.date = {2026, 10, 16, 5};
    if (printing) {
        in.print.phase = ClockPrintPhase::PRINTING;
        in.print.remaining_s = 3723;
        in.print.progress_pct = 40;
    }
    return in;
}

/**
 * @brief Hash of a run: the canvas after start(), then after every `sample_every`th frame
 *
 * `ss` starts with `seed` at 800x480 and runs `frames` frames, frame n taking
 * frame_ms[n % frame_ms.size()]. `elapsed_ms` follows the run's clock, for input sources.
 */
template <typename Saver, size_t N>
uint64_t saver_run(Saver& ss, uint32_t seed, int frames, int sample_every,
                   const uint32_t (&frame_ms)[N], uint32_t* elapsed_ms = nullptr) {
    ScopedResolution resolution(lv_display_get_default(), 800, 480);
    ScreensaverStopOnExit<Saver> stop_on_exit{ss};
    SaverTestAccess::set_fixed_seed(ss, seed);
    ss.start();
    REQUIRE(ss.is_active());
    uint64_t run = fold(kFnv1aOffset, canvas_hash(SaverTestAccess::canvas(ss)));
    for (int frame = 1; frame <= frames; frame++) {
        const uint32_t ms = frame_ms[static_cast<size_t>(frame) % N];
        if (elapsed_ms != nullptr) {
            *elapsed_ms += ms;
        }
        advance_saver(ss, ms);
        if (frame % sample_every == 0) {
            run = fold(run, canvas_hash(SaverTestAccess::canvas(ss)));
        }
    }
    return run;
}

uint64_t pipes_run(uint32_t seed, bool printing) {
    PipesScreensaver ss;
    uint32_t elapsed_ms = 0;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, seed, 120, 20, kSteadyMs, &elapsed_ms);
}

uint64_t starfield_run(uint32_t seed, bool printing = false) {
    StarfieldScreensaver ss;
    uint32_t elapsed_ms = 0;
    if (printing) {
        ss.set_input_source([&elapsed_ms] { return clock_input_at(elapsed_ms, true); });
    }
    return saver_run(ss, seed, 150, 25, kUnevenFrameMs, &elapsed_ms);
}

uint64_t fireworks_run(uint32_t seed, bool printing) {
    FireworksScreensaver ss;
    uint32_t elapsed_ms = 0;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, seed, 150, 25, kUnevenFrameMs, &elapsed_ms);
}

uint64_t hyperspace_run(uint32_t seed, bool printing = false) {
    HyperspaceScreensaver ss;
    uint32_t elapsed_ms = 0;
    if (printing) {
        ss.set_input_source([&elapsed_ms] { return clock_input_at(elapsed_ms, true); });
    }
    return saver_run(ss, seed, 120, 20, kUnevenFrameMs, &elapsed_ms);
}

uint64_t fireflies_run(uint32_t seed, bool printing) {
    FirefliesScreensaver ss;
    uint32_t elapsed_ms = 0;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, seed, 150, 25, kUnevenFrameMs, &elapsed_ms);
}

uint64_t maze_run(uint32_t seed) {
    MazeScreensaver ss;
    // The logo only: app art depends on what the test process happens to hold.
    ss.set_art_source([] { return MazeArtSources{}; });
    return saver_run(ss, seed, 120, 20, kUnevenFrameMs);
}

/**
 * @brief Pins what a clock saver reads from the app around its run
 *
 * Clock savers draw in theme fonts and colors, and the theme stays initialized for the rest
 * of the process once any case has initialized it, so a run that initializes it itself (light
 * mode, at the fixture's 800x480, as LVGLUITestFixture does) draws the same pixels whatever
 * ran before it. The text also reads the language and the Time Format setting.
 */
struct ClockSaverScope {
    ClockSaverScope() {
        AssetManager::register_all();
        theme_manager_init(lv_display_get_default(), false);
    }
    helix::test::LanguageScope language{"en"};
    helix::test::TimeFormatScope time_format{helix::TimeFormat::HOUR_12};
};

/// The flip clock draws no random numbers, so a different start time stands in for a seed. A
/// 25 s offset starts the run at 10:08:55, so its cards flip to 10:09 five seconds in.
uint64_t flip_clock_run(uint32_t start_offset_s, bool printing) {
    ClockSaverScope app;
    FlipClockScreensaver ss;
    uint32_t elapsed_ms = start_offset_s * 1000;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, 1, 120, 20, kSteadyMs, &elapsed_ms);
}

/// Like the flip clock, a start time stands in for a seed; the 25 s offset fades a numeral in
/// five seconds into the run.
uint64_t nixie_clock_run(uint32_t start_offset_s, bool printing) {
    ClockSaverScope app;
    NixieClockScreensaver ss;
    uint32_t elapsed_ms = start_offset_s * 1000;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, 1, 120, 20, kSteadyMs, &elapsed_ms);
}

/// `every_column` picks the water's shading path; both draw the same pixels.
uint64_t aqua_run(uint32_t seed, bool printing, bool every_column) {
    ClockSaverScope app;
    AquaScreensaver ss;
    helix::ui::AquaSimTestAccess::set_shade_every_column(helix::ui::SimSaverTestAccess::sim(ss),
                                                         every_column);
    uint32_t elapsed_ms = 0;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, seed, 90, 15, kUnevenFrameMs, &elapsed_ms);
}

uint64_t highfly_run(uint32_t seed, bool printing) {
    ClockSaverScope app;
    HighFlyScreensaver ss;
    uint32_t elapsed_ms = 0;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, seed, 90, 15, kUnevenFrameMs, &elapsed_ms);
}

/// Sets the Clock Face setting for a run and puts the old value back after it.
struct ClockFaceScope {
    explicit ClockFaceScope(AnalogStyle face)
        : saved(helix::DisplaySettingsManager::instance().get_screensaver_clock_face()) {
        helix::DisplaySettingsManager::instance().set_screensaver_clock_face(
            static_cast<int>(face));
    }
    ~ClockFaceScope() {
        helix::DisplaySettingsManager::instance().set_screensaver_clock_face(saved);
    }
    ClockFaceScope(const ClockFaceScope&) = delete;
    ClockFaceScope& operator=(const ClockFaceScope&) = delete;
    int saved;
};

/// Like the flip clock, a start time stands in for a seed. Nine seconds of 100 ms frames move
/// every face's seconds hand through a tick, a sweep or a sprung step.
uint64_t analog_run(AnalogStyle face, uint32_t start_offset_s, bool printing) {
    ClockSaverScope app;
    ClockFaceScope chosen(face);
    AnalogClockScreensaver ss;
    uint32_t elapsed_ms = start_offset_s * 1000;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, 1, 90, 15, kSteadyMs, &elapsed_ms);
}

uint64_t eyes_run(uint32_t seed, bool printing = false) {
    ClockSaverScope app;
    EyesScreensaver ss;
    uint32_t elapsed_ms = 0;
    ss.set_input_source([&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    return saver_run(ss, seed, 120, 20, kUnevenFrameMs, &elapsed_ms);
}

std::string hex(uint64_t value) {
    char text[17];
    std::snprintf(text, sizeof(text), "%016" PRIx64, value);
    return text;
}

std::map<std::string, std::string> read_fingerprints() {
    std::map<std::string, std::string> values;
    std::ifstream file(kFingerprintFile);
    std::string line;
    while (std::getline(file, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::istringstream fields(line);
        std::string name;
        std::string value;
        std::string accepted;
        if (fields >> name) {
            while (fields >> value) {
                accepted += accepted.empty() ? value : " " + value;
            }
            values[name] = accepted;
        }
    }
    return values;
}

bool accepts(const std::string& accepted, const std::string& value) {
    std::istringstream tokens(accepted);
    std::string token;
    while (tokens >> token) {
        if (token == value) {
            return true;
        }
    }
    return false;
}

void write_fingerprints(const std::map<std::string, std::string>& values) {
    std::ofstream file(kFingerprintFile, std::ios::trunc);
    file << "# Canvas pixel fingerprints; tests/unit/test_screensaver_fingerprint.cpp\n";
    for (const auto& [name, value] : values) {
        file << name << ' ' << value << '\n';
    }
}

/// Fingerprints are recorded with the Linux x86-64 test builds; another compiler or target may
/// contract floating point differently and draw a pixel one step apart. A line may list one
/// value per toolchain that draws the saver differently (clang on thelio, g++ in CI's image).
#if defined(__linux__) && defined(__x86_64__)
constexpr bool kOnRecordingPlatform = true;
#else
constexpr bool kOnRecordingPlatform = false;
#endif

void check_fingerprint(const std::string& name, uint64_t value) {
    if (std::getenv("HELIX_SCREENSAVER_FINGERPRINT_WRITE") != nullptr) {
        std::map<std::string, std::string> values = read_fingerprints();
        std::string& accepted = values[name];
        if (!accepts(accepted, hex(value))) {
            accepted += accepted.empty() ? hex(value) : " " + hex(value);
        }
        write_fingerprints(values);
        FAIL("recorded " << name << " " << hex(value) << " in " << kFingerprintFile
                         << "; unset HELIX_SCREENSAVER_FINGERPRINT_WRITE to compare");
    }
    const std::map<std::string, std::string> recorded = read_fingerprints();
    INFO("fingerprint file " << kFingerprintFile << " (run helix-tests from the repo root)");
    REQUIRE(recorded.count(name) == 1);
    INFO("accepted " << recorded.at(name));
    CHECK(accepts(recorded.at(name), hex(value)));
}

/**
 * @brief `value` is the run `name` records, which proves the run replays exactly
 *
 * A recorded value was drawn by another process, so matching it is a replay. Off the
 * recording platform no value applies, and `rerun` must match `value` instead. Callers run
 * the saver with another seed first, so state one run leaks into the next changes `value`.
 */
template <typename Rerun> void check_replay(const std::string& name, uint64_t value, Rerun rerun) {
    if (kOnRecordingPlatform) {
        check_fingerprint(name, value);
    } else {
        CHECK(value == rerun());
    }
}

} // namespace

// [slow]: each canvas saver runs dozens of frames at 800x480 three or four times, Aqua on both
// shading paths: seconds in all.
TEST_CASE_METHOD(LVGLTestFixture,
                 "every canvas saver replays its recorded pixel fingerprint and a different seed "
                 "draws different pixels",
                 "[screensaver][screensaver_fingerprint][slow]") {
    SECTION("pipes") {
        const uint64_t other = pipes_run(43, false);
        const uint64_t run = pipes_run(42, false);
        const uint64_t print = pipes_run(42, true);
        check_replay("pipes", run, [] { return pipes_run(42, false); });
        check_replay("pipes_print", print, [] { return pipes_run(42, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("starfield") {
        const uint64_t other = starfield_run(6);
        const uint64_t run = starfield_run(5);
        const uint64_t print = starfield_run(5, true);
        check_replay("starfield", run, [] { return starfield_run(5); });
        check_replay("starfield_print", print, [] { return starfield_run(5, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("fireworks") {
        const uint64_t other = fireworks_run(8, false);
        const uint64_t run = fireworks_run(7, false);
        const uint64_t print = fireworks_run(7, true);
        check_replay("fireworks", run, [] { return fireworks_run(7, false); });
        check_replay("fireworks_print", print, [] { return fireworks_run(7, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("hyperspace") {
        const uint64_t other = hyperspace_run(12);
        const uint64_t run = hyperspace_run(11);
        const uint64_t print = hyperspace_run(11, true);
        check_replay("hyperspace", run, [] { return hyperspace_run(11); });
        check_replay("hyperspace_print", print, [] { return hyperspace_run(11, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("fireflies") {
        const uint64_t other = fireflies_run(14, false);
        const uint64_t run = fireflies_run(13, false);
        const uint64_t print = fireflies_run(13, true);
        check_replay("fireflies", run, [] { return fireflies_run(13, false); });
        check_replay("fireflies_print", print, [] { return fireflies_run(13, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("maze") {
        const uint64_t other = maze_run(18);
        const uint64_t run = maze_run(17);
        check_replay("maze", run, [] { return maze_run(17); });
        CHECK(run != other);
    }
    SECTION("eyes") {
        const uint64_t other = eyes_run(26);
        const uint64_t run = eyes_run(25);
        const uint64_t print = eyes_run(25, true);
        check_replay("eyes", run, [] { return eyes_run(25); });
        check_replay("eyes_print", print, [] { return eyes_run(25, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("flip clock") {
        const uint64_t other = flip_clock_run(85, false);
        const uint64_t run = flip_clock_run(25, false);
        const uint64_t print = flip_clock_run(25, true);
        check_replay("flip_clock", run, [] { return flip_clock_run(25, false); });
        check_replay("flip_clock_print", print, [] { return flip_clock_run(25, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("nixie clock") {
        const uint64_t other = nixie_clock_run(85, false);
        const uint64_t run = nixie_clock_run(25, false);
        const uint64_t print = nixie_clock_run(25, true);
        check_replay("nixie_clock", run, [] { return nixie_clock_run(25, false); });
        check_replay("nixie_clock_print", print, [] { return nixie_clock_run(25, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("aqua") {
        const bool every = GENERATE(true, false);
        CAPTURE(every);
        const uint64_t other = aqua_run(20, false, every);
        const uint64_t run = aqua_run(19, false, every);
        const uint64_t print = aqua_run(19, true, every);
        check_replay("aqua", run, [every] { return aqua_run(19, false, every); });
        check_replay("aqua_print", print, [every] { return aqua_run(19, true, every); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("analog clock") {
        const AnalogStyle face =
            GENERATE(AnalogStyle::CHRONOGRAPH, AnalogStyle::STATION, AnalogStyle::NEON,
                     AnalogStyle::BAUHAUS, AnalogStyle::ORRERY);
        constexpr const char* kFaceNames[] = {"chronograph", "station", "neon", "bauhaus",
                                              "orrery"};
        const std::string name = std::string("analog_") + kFaceNames[static_cast<int>(face)];
        CAPTURE(name);
        const uint64_t other = analog_run(face, 85, false);
        const uint64_t run = analog_run(face, 25, false);
        const uint64_t print = analog_run(face, 25, true);
        check_replay(name, run, [face] { return analog_run(face, 25, false); });
        check_replay(name + "_print", print, [face] { return analog_run(face, 25, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
    SECTION("high fly") {
        const uint64_t other = highfly_run(24, false);
        const uint64_t run = highfly_run(23, false);
        const uint64_t print = highfly_run(23, true);
        check_replay("highfly", run, [] { return highfly_run(23, false); });
        check_replay("highfly_print", print, [] { return highfly_run(23, true); });
        CHECK(run != other);
        CHECK(run != print);
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
