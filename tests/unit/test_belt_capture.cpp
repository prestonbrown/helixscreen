// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// BeltCaptureWriter records pluck captures in the format of tests/fixtures/belt_plucks/,
// so a capture drops straight in as a fixture.

#include "../../include/belt_capture.h"
#include "../../include/belt_tension_types.h"
#include "../test_helpers/sample_checks.h"
#include "core/file_io.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

namespace fs = std::filesystem;

namespace {

/// Two samples with binary-exact fractions (halves and quarters), so %.6f/
/// %.4f formatting has no rounding ambiguity to reason about - the point of
/// these tests is the format, not floating-point printing edge cases.
std::vector<AccelSample> two_exact_samples() {
    return {
        {0.0f, 100.5f, -50.25f, 9800.125f},
        {0.5f, 101.0f, -49.75f, 9799.875f},
    };
}

} // namespace

TEST_CASE("render_capture writes the exact three-comment-line format",
          "[belt_tension][belt_capture]") {
    CaptureVerdict v;
    v.accepted = true;
    v.reject = PluckReject::NONE;
    v.tone_db = 17.34f;
    v.twice_db = 15.06f;
    v.estimate_hz = 86.03f;
    v.median_hz = 85.5f;

    const std::string text =
        render_capture(two_exact_samples(), 3091.2f, CaptureBufferKind::RINGDOWN, v, 110.0f);

    const std::string expected =
        "# HelixScreen belt pluck capture - ring-down, 110 Hz target\n"
        "# toolhead accelerometer, the window read past the strike\n"
        "# sample_rate_hz=3091.2 verdict=ACCEPTED tone_db=17.3 twice_db=15.1 "
        "estimate_hz=86.0 median_hz=85.5\n"
        "#time,accel_x,accel_y,accel_z\n"
        "0.000000,100.5000,-50.2500,9800.1250\n"
        "0.500000,101.0000,-49.7500,9799.8750\n";

    CHECK(text == expected);
}

TEST_CASE("a real fixture survives render_capture unchanged",
          "[belt_tension][belt_capture][golden]") {
    std::ifstream in("tests/fixtures/belt_plucks/a_belt_86hz_3.csv");
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string original_text = ss.str();

    const auto original_samples = parse_accel_csv(original_text);
    REQUIRE(original_samples.size() == 1545);
    const float rate = parse_capture_sample_rate(original_text);
    CHECK(rate == Catch::Approx(3091.2f));

    CaptureVerdict v;
    v.accepted = true;

    const std::string rendered =
        render_capture(original_samples, rate, CaptureBufferKind::RINGDOWN, v, 110.0f);
    const auto round_tripped = parse_accel_csv(rendered);

    REQUIRE(round_tripped.size() == original_samples.size());
    helix::test::SampleChecks samples;
    for (size_t i = 0; i < original_samples.size(); ++i) {
        SAMPLE_CHECK(samples, round_tripped[i].time == original_samples[i].time, i);
        SAMPLE_CHECK(samples, round_tripped[i].x == original_samples[i].x, i);
        SAMPLE_CHECK(samples, round_tripped[i].y == original_samples[i].y, i);
        SAMPLE_CHECK(samples, round_tripped[i].z == original_samples[i].z, i);
    }
    samples.done(original_samples.size() * 4);
}

namespace {

/// RAII temp directory.
class TempDirFixture {
  public:
    TempDirFixture() {
        dir_ = fs::temp_directory_path() /
               ("helix_belt_capture_test_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(dir_);
    }
    ~TempDirFixture() {
        std::error_code ec;
        fs::remove_all(dir_, ec);
    }
    [[nodiscard]] const fs::path& dir() const {
        return dir_;
    }

  private:
    fs::path dir_;
};

size_t count_files(const fs::path& dir) {
    size_t n = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        (void)entry;
        ++n;
    }
    return n;
}

} // namespace

TEST_CASE("BeltCaptureWriter creates its directory and writes event, ring-down and quiet files",
          "[belt_tension][belt_capture]") {
    TempDirFixture tmp;
    const fs::path dir = tmp.dir() / "does" / "not" / "exist";
    BeltCaptureWriter writer(dir.string(), 110.0f);
    REQUIRE(writer.enabled());
    REQUIRE(fs::exists(dir));

    const auto event = two_exact_samples();
    const std::vector<AccelSample> ringdown = {{1.0f, 5.0f, 6.0f, 7.0f}};
    CaptureVerdict v;
    v.accepted = true;
    v.estimate_hz = 86.0f;
    writer.write_event(event, &ringdown, 3091.2f, v);
    writer.write_quiet(two_exact_samples(), 3200.0f);
    REQUIRE(count_files(dir) == 3);

    auto content_of = [&dir](const char* part) {
        for (const auto& entry : fs::directory_iterator(dir)) {
            if (entry.path().filename().string().find(part) != std::string::npos) {
                return helix::text_io::read_file(entry.path()).value_or("");
            }
        }
        return std::string();
    };
    const std::string event_text = content_of("_event.csv");
    const std::string ringdown_text = content_of("_ringdown.csv");
    const std::string quiet_text = content_of("quiet_0001");

    // Each file holds its own buffer and says which it is.
    const auto parsed_event = parse_accel_csv(event_text);
    const auto parsed_ringdown = parse_accel_csv(ringdown_text);
    REQUIRE(parsed_event.size() == event.size());
    REQUIRE(parsed_ringdown.size() == ringdown.size());
    CHECK(parsed_event[0].x == event[0].x);
    CHECK(parsed_ringdown[0].x == ringdown[0].x);
    CHECK(event_text.find("capture - event") != std::string::npos);
    CHECK(ringdown_text.find("ring-down") != std::string::npos);

    CHECK(parse_accel_csv(quiet_text).size() == 2);
    CHECK(quiet_text.find("verdict=") == std::string::npos);
}
