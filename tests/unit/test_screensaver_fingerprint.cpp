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
#include <iterator>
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
 * @brief Hash of a run: the canvas after start(), then after every `frames / 6`th frame
 *
 * A `Saver` is made, handed to `setup` with the run's clock, and started with `seed` at
 * 800x480. It runs `frames` frames, frame n taking frame_ms[n % N].
 */
template <typename Saver, size_t N, typename Setup>
uint64_t saver_run(uint32_t seed, int frames, const uint32_t (&frame_ms)[N], Setup setup) {
    Saver ss;
    uint32_t elapsed_ms = 0;
    setup(ss, elapsed_ms);
    ScopedResolution resolution(lv_display_get_default(), 800, 480);
    ScreensaverStopOnExit<Saver> stop_on_exit{ss};
    SaverTestAccess::set_fixed_seed(ss, seed);
    ss.start();
    REQUIRE(ss.is_active());
    uint64_t run = fold(kFnv1aOffset, canvas_hash(SaverTestAccess::canvas(ss)));
    for (int frame = 1; frame <= frames; frame++) {
        const uint32_t ms = frame_ms[static_cast<size_t>(frame) % N];
        elapsed_ms += ms;
        advance_saver(ss, ms);
        if (frame % (frames / 6) == 0) {
            run = fold(run, canvas_hash(SaverTestAccess::canvas(ss)));
        }
    }
    return run;
}

/// Setup that feeds the saver its clock, starting at `start_s`, with a print when `printing`.
auto fed(bool printing, uint32_t start_s = 0) {
    return [printing, start_s](auto& ss, uint32_t& elapsed_ms) {
        elapsed_ms = start_s * 1000;
        ss.set_input_source(
            [&elapsed_ms, printing] { return clock_input_at(elapsed_ms, printing); });
    };
}

/// Feeds a saver only when printing: with no print it reads its own source.
auto fed_when_printing(bool printing) {
    return [printing](auto& ss, uint32_t& elapsed_ms) {
        if (printing) {
            fed(true)(ss, elapsed_ms);
        }
    };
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

/// The clock savers that draw no random numbers take a start time for a seed. A 25 s offset
/// starts a run at 10:08:55, so its cards flip and its numerals fade five seconds in.
template <typename Saver> uint64_t clock_run(uint32_t start_s, bool printing) {
    ClockSaverScope app;
    return saver_run<Saver>(1, 120, kSteadyMs, fed(printing, start_s));
}

/// Nine seconds of 100 ms frames move every face's seconds hand through a tick, a sweep or a
/// sprung step.
template <AnalogStyle Face> uint64_t analog_run(uint32_t start_s, bool printing) {
    ClockSaverScope app;
    ClockFaceScope chosen(Face);
    return saver_run<AnalogClockScreensaver>(1, 90, kSteadyMs, fed(printing, start_s));
}

/// `EveryColumn` picks the water's shading path; both draw the same pixels.
template <bool EveryColumn> uint64_t aqua_run(uint32_t seed, bool printing) {
    ClockSaverScope app;
    return saver_run<AquaScreensaver>(seed, 90, kUnevenFrameMs,
                                      [printing](auto& ss, uint32_t& elapsed_ms) {
                                          helix::ui::AquaSimTestAccess::set_shade_every_column(
                                              helix::ui::SimSaverTestAccess::sim(ss), EveryColumn);
                                          fed(printing)(ss, elapsed_ms);
                                      });
}

struct Fingerprint {
    const char* name;
    uint64_t (*run)(uint32_t seed, bool printing);
    uint32_t seed;
    uint32_t other_seed;
    bool prints; ///< false for a saver that shows no print
};

const Fingerprint kRuns[] = {
    {"pipes",
     [](uint32_t s, bool p) { return saver_run<PipesScreensaver>(s, 120, kSteadyMs, fed(p)); }, 42,
     43, true},
    {"starfield",
     [](uint32_t s, bool p) {
         return saver_run<StarfieldScreensaver>(s, 150, kUnevenFrameMs, fed_when_printing(p));
     },
     5, 6, true},
    {"fireworks",
     [](uint32_t s, bool p) {
         return saver_run<FireworksScreensaver>(s, 150, kUnevenFrameMs, fed(p));
     },
     7, 8, true},
    {"hyperspace",
     [](uint32_t s, bool p) {
         return saver_run<HyperspaceScreensaver>(s, 120, kUnevenFrameMs, fed_when_printing(p));
     },
     11, 12, true},
    {"fireflies",
     [](uint32_t s, bool p) {
         return saver_run<FirefliesScreensaver>(s, 150, kUnevenFrameMs, fed(p));
     },
     13, 14, true},
    {"maze",
     [](uint32_t s, bool) {
         // The logo only: app art depends on what the test process happens to hold.
         return saver_run<MazeScreensaver>(s, 120, kUnevenFrameMs, [](auto& ss, uint32_t&) {
             ss.set_art_source([] { return MazeArtSources{}; });
         });
     },
     17, 18, false},
    {"eyes",
     [](uint32_t s, bool p) {
         ClockSaverScope app;
         return saver_run<EyesScreensaver>(s, 120, kUnevenFrameMs, fed(p));
     },
     25, 26, true},
    {"flip_clock", clock_run<FlipClockScreensaver>, 25, 85, true},
    {"nixie_clock", clock_run<NixieClockScreensaver>, 25, 85, true},
    {"aqua", aqua_run<true>, 19, 20, true},
    {"aqua", aqua_run<false>, 19, 20, true},
    {"analog_chronograph", analog_run<AnalogStyle::CHRONOGRAPH>, 25, 85, true},
    {"analog_station", analog_run<AnalogStyle::STATION>, 25, 85, true},
    {"analog_neon", analog_run<AnalogStyle::NEON>, 25, 85, true},
    {"analog_bauhaus", analog_run<AnalogStyle::BAUHAUS>, 25, 85, true},
    {"analog_orrery", analog_run<AnalogStyle::ORRERY>, 25, 85, true},
    {"highfly",
     [](uint32_t s, bool p) {
         ClockSaverScope app;
         return saver_run<HighFlyScreensaver>(s, 90, kUnevenFrameMs, fed(p));
     },
     23, 24, true},
};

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
        if (accepts(accepted, hex(value))) {
            return;
        }
        accepted += accepted.empty() ? hex(value) : " " + hex(value);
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
    for (size_t i = 0; i < std::size(kRuns); i++) {
        const Fingerprint& row = kRuns[i];
        DYNAMIC_SECTION(row.name << " " << i) {
            const uint64_t other = row.run(row.other_seed, false);
            const uint64_t run = row.run(row.seed, false);
            check_replay(row.name, run, [&row] { return row.run(row.seed, false); });
            CHECK(run != other);
            if (row.prints) {
                const uint64_t print = row.run(row.seed, true);
                check_replay(std::string(row.name) + "_print", print,
                             [&row] { return row.run(row.seed, true); });
                CHECK(run != print);
            }
        }
    }
}

#endif // HELIX_ENABLE_SCREENSAVER
