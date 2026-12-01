// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_belt_listen_session.cpp
 * @brief The live session: onsets in a stream, one window per pluck, read by the engine
 *
 * The real cases stream the 2026-11-30 Voron clips (tests/fixtures/belt_plucks/
 * voron_2026_11_30/) back to back, in batches the size klippy sends; each clip
 * holds 0.25 s before its onset and 0.75 s after it.
 */

#include "../../include/belt_listen_session.h"
#include "../../include/belt_tension_types.h"
#include "../../include/pluck_onsets.h"
#include "belt_test_signals.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;

namespace {

constexpr const char* kSession = "tests/fixtures/belt_plucks/voron_2026_11_30/";
/// A Voron V0 with short spans: its belts' twice-the-tone runs a little sharp.
constexpr const char* kV0Session = "tests/fixtures/belt_plucks/voron_v0_2026_12_01/";
constexpr float kTarget = 110.0f; // the Voron's own
constexpr size_t kBatch = 64;

std::vector<AccelSample> load(const std::string& name, const char* dir = kSession) {
    std::ifstream in(std::string(dir) + name);
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return parse_accel_csv(ss.str());
}

/// One sensor, one rate: taken from the longest recording.
float session_rate() {
    static const float rate = [] {
        const auto q = load("quiet.csv");
        return static_cast<float>(q.size() - 1) / (q.back().time - q.front().time);
    }();
    return rate;
}

std::vector<AccelSample> stream_of(const std::vector<std::string>& clips) {
    std::vector<AccelSample> out;
    for (const auto& c : clips) {
        const auto s = load(c);
        out.insert(out.end(), s.begin(), s.end());
    }
    return out;
}

/// Streams in batches of `batch` samples, then empty batches until no event is left.
std::vector<PluckEvent> play(BeltListenSession& session, const std::vector<AccelSample>& stream,
                             size_t batch = kBatch) {
    std::vector<PluckEvent> events;
    for (size_t i = 0; i < stream.size(); i += batch) {
        AccelBatch b;
        b.samples.assign(stream.begin() + static_cast<std::ptrdiff_t>(i),
                         stream.begin() +
                             static_cast<std::ptrdiff_t>(std::min(stream.size(), i + batch)));
        if (auto e = session.push(b)) {
            events.push_back(*e);
        }
    }
    while (auto e = session.push(AccelBatch{})) {
        events.push_back(*e);
    }
    return events;
}

BeltListenSession voron_session() {
    BeltListenSession s(kTarget, session_rate());
    REQUIRE(s.learn_background(load("quiet.csv")));
    return s;
}

/// Synthetic: hiss, then decaying belt lines from each onset.
struct Pluck {
    float at_s;
    float freq_hz;
    float twice_amplitude = 40.0f;
};
std::vector<AccelSample> synthetic(float seconds, const std::vector<Pluck>& plucks, float rate) {
    test::Hiss rng;
    auto out = test::hiss_bed(static_cast<size_t>(seconds * rate), 1.0f, rate, rng);
    for (size_t i = 0; i < out.size(); ++i) {
        const float t = static_cast<float>(i) / rate;
        for (const auto& p : plucks) {
            if (t < p.at_s) {
                continue;
            }
            const float u = t - p.at_s;
            const float w = 2.0f * static_cast<float>(M_PI) * p.freq_hz * u;
            out[i].y += 60.0f * std::exp(-u / 0.4f) * std::sin(w) +
                        p.twice_amplitude * std::exp(-u / 0.2f) * std::sin(2.0f * w);
        }
    }
    return out;
}

} // namespace

TEST_CASE("PluckOnsets finds each pluck where it starts, once", "[belt_tension][belt_listen]") {
    // Each clip's header puts its onset 0.25 s in, the weak pluck (b_pluck_6) too.
    // That label came from a simpler rule (the level crossing a tenth of its peak);
    // the steepest rise within +-kOnsetBackS lands up to 50 ms from it.
    std::vector<AccelSample> stream;
    std::vector<size_t> starts;
    for (const char* c : {"a_pluck_1.csv", "a_pluck_2.csv", "a_pluck_3.csv", "b_pluck_6.csv"}) {
        starts.push_back(stream.size());
        const auto clip = load(c);
        stream.insert(stream.end(), clip.begin(), clip.end());
    }
    PluckOnsets onsets(session_rate());
    onsets.learn_base(load("quiet.csv"));
    std::vector<uint64_t> found;
    for (size_t i = 0; i < stream.size(); i += kBatch) {
        const std::vector<AccelSample> b(
            stream.begin() + static_cast<std::ptrdiff_t>(i),
            stream.begin() + static_cast<std::ptrdiff_t>(std::min(stream.size(), i + kBatch)));
        for (const auto o : onsets.push(b)) {
            found.push_back(o);
        }
    }
    REQUIRE(found.size() == starts.size());
    for (size_t k = 0; k < found.size(); ++k) {
        const float at = static_cast<float>(found[k] - starts[k]) / session_rate();
        INFO("onset " << k << " at " << at << " s into its clip");
        CHECK(std::fabs(at - 0.25f) < 0.06f);
    }
}

TEST_CASE("BeltListenSession reads each pluck of both belts once, at its tone",
          "[belt_tension][belt_listen][slow]") {
    // A phone microphone heard belt A ring at 78 Hz; B rings about 2 Hz above it.
    struct Belt {
        const char* prefix;
        float lo_hz, hi_hz, median_hz;
    };
    const Belt belt =
        GENERATE(Belt{"a_pluck_", 78.0f, 80.0f, 79.1f}, Belt{"b_pluck_", 79.5f, 82.5f, 81.5f});
    INFO("belt " << belt.prefix);
    std::vector<std::string> clips;
    for (int i = 1; i <= 6; ++i) {
        clips.push_back(std::string(belt.prefix) + std::to_string(i) + ".csv");
    }
    // The stream runs on past the last clip, as a live one does.
    clips.push_back("quiet.csv");
    auto s = voron_session();
    const auto events = play(s, stream_of(clips));
    REQUIRE(events.size() == 6);
    for (const auto& e : events) {
        CHECK(e.accepted);
        CHECK(e.frequency_hz > belt.lo_hz);
        CHECK(e.frequency_hz < belt.hi_hz);
    }
    CHECK(s.accepted_count() == 6);
    CHECK(s.may_advance());
    CHECK(s.reading().frequency_hz == Catch::Approx(belt.median_hz).margin(0.5f));
}

TEST_CASE("BeltListenSession reads the 2026-11-30 plucks as Chordata itself does",
          "[belt_tension][belt_listen][slow]") {
    // Chordata's own engine (chordata_belts.analyse, HydrateFrequently/Chordata at
    // 70c04a0) on the same clips at the same 110 Hz target, pluck by pluck. Its fit of
    // the lines beside a toolhead line (_refine) is not ported, which moves a few
    // plucks by up to half a hertz; the readings agree within 0.2 Hz.
    struct Belt {
        const char* prefix;
        std::vector<float> chordata; ///< each pluck, 0 where Chordata left it out
        float chordata_reading;
        float other_hz;
    };
    const Belt belt =
        GENERATE(Belt{"a_pluck_", {79.68f, 78.73f, 78.57f, 78.80f, 78.92f, 79.36f}, 79.0f, 0.0f},
                 // Chordata leaves B's first pluck out: the other belt (A) ringing along.
                 Belt{"b_pluck_", {0.0f, 81.41f, 81.73f, 81.61f, 81.10f, 81.51f}, 81.47f, 79.08f});
    INFO("belt " << belt.prefix);
    std::vector<std::string> clips;
    for (int i = 1; i <= 6; ++i) {
        clips.push_back(std::string(belt.prefix) + std::to_string(i) + ".csv");
    }
    clips.push_back("quiet.csv");
    auto s = voron_session();
    s.set_other_belt(belt.other_hz);
    const auto events = play(s, stream_of(clips));
    REQUIRE(events.size() == belt.chordata.size());
    const SeriesReading r = s.reading();
    REQUIRE(r.verdict == SeriesVerdict::GOOD);
    for (size_t i = 0; i < events.size(); ++i) {
        INFO("pluck " << i + 1 << ": ours " << events[i].frequency_hz << ", Chordata "
                      << belt.chordata[i]);
        CHECK(events[i].accepted);
        if (belt.chordata[i] > 0.0f) {
            CHECK(std::fabs(events[i].frequency_hz - belt.chordata[i]) < 0.6f);
            CHECK(r.drops[i] != SeriesDrop::OTHER_BELT);
        } else {
            CHECK(r.drops[i] == SeriesDrop::OTHER_BELT);
        }
    }
    CHECK(r.frequency_hz == Catch::Approx(belt.chordata_reading).margin(0.2f));
}

TEST_CASE("BeltListenSession leaves a double knock out of belt A's reading",
          "[belt_tension][belt_listen][slow]") {
    // knock_4 is two knocks 0.3 s apart, inside the dead time: one window, and the
    // engine reads it as a clear tone. Only the series shows it is no reading of A.
    auto s = voron_session();
    const auto events =
        play(s, stream_of({"a_pluck_1.csv", "a_pluck_2.csv", "a_pluck_3.csv", "knock_4.csv",
                           "a_pluck_4.csv", "a_pluck_5.csv", "a_pluck_6.csv", "quiet.csv"}));
    REQUIRE(events.size() == 7);
    REQUIRE(events[3].accepted);
    CHECK(events[3].frequency_hz > 84.0f);
    const SeriesReading r = s.reading();
    REQUIRE(r.verdict == SeriesVerdict::GOOD);
    REQUIRE(r.drops.size() == 7);
    CHECK(r.drops[3] == SeriesDrop::APART);
    CHECK(r.frequency_hz > 78.0f);
    CHECK(r.frequency_hz < 80.0f);
}

TEST_CASE("BeltListenSession widens the knock gap for plucks that pull weakly",
          "[belt_tension][belt_listen][slow]") {
    const float rate = 3105.0f;
    BeltListenSession s(100.0f, rate);
    REQUIRE(s.learn_background(synthetic(2.0f, {}, rate)));
    std::vector<Pluck> plucks;
    for (int i = 0; i < 6; ++i) {
        plucks.push_back({1.0f + static_cast<float>(i), 88.0f, 60.0f});
    }
    const auto events = play(s, synthetic(8.0f, plucks, rate));
    REQUIRE(events.size() == 6);
    std::vector<float> gaps;
    for (const auto& e : events) {
        REQUIRE(e.accepted);
        gaps.push_back(e.tone_db - e.twice_db);
        INFO("gap " << gaps.back() << " dB");
    }
    REQUIRE(gaps.size() >= BeltListenSession::kGapMinPlucks);
    std::sort(gaps.begin(), gaps.end());
    const float median = 0.5f * (gaps[2] + gaps[3]);
    REQUIRE(median + BeltListenSession::kGapOverMedianDb > kPullGapDb);
    REQUIRE(gaps.back() <= kPullGapDb);
    CHECK(s.pull_gap_db() == Catch::Approx(median + BeltListenSession::kGapOverMedianDb));
    s.reset();
    CHECK(s.pull_gap_db() == kPullGapDb);
}

TEST_CASE("BeltListenSession refuses toolhead taps and frame knocks",
          "[belt_tension][belt_listen][slow]") {
    auto s = voron_session();
    const auto events = play(s, stream_of({"tap_1.csv", "tap_2.csv", "tap_3.csv", "tap_4.csv",
                                           "knock_1.csv", "knock_2.csv", "knock_3.csv"}));
    CHECK(events.size() == 7);
    for (const auto& e : events) {
        CHECK_FALSE(e.accepted);
        CHECK(e.reject != PluckReject::NONE);
    }
    CHECK(s.accepted_count() == 0);
    CHECK(s.rejected_count() == 7);
}

TEST_CASE("BeltListenSession hears no pluck with the fans at full",
          "[belt_tension][belt_listen][slow]") {
    auto s = voron_session();
    CHECK(play(s, load("fans_full.csv")).empty());
}

TEST_CASE("BeltListenSession refuses a pluck the next one cuts short, and reads the next",
          "[belt_tension][belt_listen]") {
    const float rate = 3105.0f;
    BeltListenSession s(100.0f, rate);
    REQUIRE(s.learn_background(synthetic(2.0f, {}, rate)));
    // 0.5 s apart: past the dead time, before the first window is complete.
    const auto events = play(s, synthetic(3.0f, {{1.0f, 88.0f}, {1.5f, 92.0f}}, rate));
    REQUIRE(events.size() == 2);
    CHECK(events[0].reject == PluckReject::CUT_SHORT);
    CHECK(events[1].accepted);
    CHECK(events[1].frequency_hz == Catch::Approx(92.0f).margin(0.3f));
}

TEST_CASE("BeltListenSession refuses a pluck the next one strikes in its last moments",
          "[belt_tension][belt_listen]") {
    // The second pluck lands 20 ms before the first window ends. The onset finder
    // reports it tens of milliseconds late, so with one sample per batch the first
    // window is complete before the second onset is known.
    const float rate = 3105.0f;
    BeltListenSession s(100.0f, rate);
    REQUIRE(s.learn_background(synthetic(2.0f, {}, rate)));
    const float second = 1.0f + BeltListenSession::kSkipS + BeltListenSession::kWindowS - 0.02f;
    const auto events = play(s, synthetic(3.0f, {{1.0f, 88.0f}, {second, 92.0f}}, rate), 1);
    REQUIRE(events.size() == 2);
    CHECK(events[0].reject == PluckReject::CUT_SHORT);
    CHECK(events[1].accepted);
}

TEST_CASE("BeltListenSession never reads a window across dropped samples",
          "[belt_tension][belt_listen]") {
    const float rate = 3105.0f;
    BeltListenSession s(100.0f, rate);
    REQUIRE(s.learn_background(synthetic(2.0f, {}, rate)));
    const auto stream = synthetic(3.0f, {{1.0f, 88.0f}}, rate);
    const auto cut = static_cast<size_t>(1.2f * rate); // inside the pluck's window
    std::vector<PluckEvent> events;
    for (size_t i = 0; i < stream.size(); i += kBatch) {
        AccelBatch b;
        b.samples.assign(stream.begin() + static_cast<std::ptrdiff_t>(i),
                         stream.begin() +
                             static_cast<std::ptrdiff_t>(std::min(stream.size(), i + kBatch)));
        b.errors = (i <= cut && cut < i + kBatch) ? 1 : 0;
        if (auto e = s.push(b)) {
            events.push_back(*e);
        }
    }
    CHECK(events.empty());
    CHECK(s.accepted_count() == 0);
}

TEST_CASE("BeltListenSession refuses a quiet recording shorter than a window",
          "[belt_tension][belt_listen]") {
    const float rate = 3105.0f;
    BeltListenSession s(100.0f, rate);
    CHECK_FALSE(s.learn_background(synthetic(0.5f, {}, rate)));
    CHECK_FALSE(s.background().valid());
}

TEST_CASE("BeltListenSession reset forgets the plucks", "[belt_tension][belt_listen][slow]") {
    auto s = voron_session();
    play(s, stream_of({"a_pluck_1.csv", "a_pluck_2.csv"}));
    REQUIRE(s.accepted_count() == 2);
    s.reset();
    CHECK(s.accepted_count() == 0);
    CHECK(s.rejected_count() == 0);
    CHECK(s.reading().verdict == SeriesVerdict::AGAIN);
}

namespace {

/// The V0 session as the app runs it: its quiet, then its three toolhead taps taught.
BeltListenSession v0_session_after_taps() {
    const auto quiet = load("quiet.csv", kV0Session);
    const float rate =
        static_cast<float>(quiet.size() - 1) / (quiet.back().time - quiet.front().time);
    BeltListenSession s(kTarget, rate);
    REQUIRE(s.learn_background(quiet));
    s.set_collecting_taps(true);
    std::vector<AccelSample> taps;
    for (const char* t : {"tap_1.csv", "tap_2.csv", "tap_3.csv"}) {
        const auto clip = load(t, kV0Session);
        taps.insert(taps.end(), clip.begin(), clip.end());
        taps.insert(taps.end(), quiet.begin(), quiet.begin() + 1500);
    }
    play(s, taps);
    REQUIRE(s.taps().size() == 3);
    s.set_toolhead(learn_toolhead(s.taps(), rate, kTarget, &s.background()));
    s.set_collecting_taps(false);
    return s;
}

} // namespace

TEST_CASE("A V0's toolhead taps teach no line at its belts' tone",
          "[belt_tension][belt_listen][slow]") {
    // A knock on the toolhead rings the belts fastened to it; on short spans their
    // twice-the-tone runs sharp (142.6-143.5 Hz for a 71.2 Hz tone), and it still
    // marks the line as a belt, not the toolhead.
    const auto quiet = load("quiet.csv", kV0Session);
    const float rate =
        static_cast<float>(quiet.size() - 1) / (quiet.back().time - quiet.front().time);
    auto s = v0_session_after_taps();
    const ToolheadPrint print = learn_toolhead(s.taps(), rate, kTarget, &s.background());
    for (const auto& line : print.lines) {
        INFO("learned " << line.freq_hz << " Hz");
        CHECK(std::fabs(line.freq_hz - 71.5f) > 3.0f);
    }
}

TEST_CASE("A V0's plucks read at the tone after its taps, never twice it",
          "[belt_tension][belt_listen][slow]") {
    auto s = v0_session_after_taps();
    const auto quiet = load("quiet.csv", kV0Session);
    // Every belt A clip Preston plucked but a_07 (a knock to the app; its own case).
    std::vector<AccelSample> stream;
    for (const char* c :
         {"a_04_too_soft.csv", "a_05_accepted.csv", "a_06_accepted.csv", "a_08_too_soft.csv",
          "a_09_accepted.csv", "a_10_accepted.csv", "a_11_accepted.csv"}) {
        const auto clip = load(c, kV0Session);
        stream.insert(stream.end(), clip.begin(), clip.end());
        stream.insert(stream.end(), quiet.begin(), quiet.begin() + 1500);
    }
    const auto events = play(s, stream);
    REQUIRE(events.size() == 7);
    for (size_t i = 0; i < events.size(); ++i) {
        INFO("pluck " << i + 1 << ": " << events[i].frequency_hz << " Hz");
        CHECK(events[i].accepted);
        CHECK(std::fabs(events[i].frequency_hz - 71.7f) < 1.0f);
    }
    CHECK(s.reading().frequency_hz == Catch::Approx(71.7f).margin(0.3f));
}

TEST_CASE("A V0's belt B and its doubtful clips never read off the tone",
          "[belt_tension][belt_listen][slow]") {
    // Belt B's clips, and a_07, which the app called a knock: each is either refused or
    // read at the belt's tone, never accepted anywhere else.
    auto s = v0_session_after_taps();
    const auto quiet = load("quiet.csv", kV0Session);
    std::vector<AccelSample> stream;
    for (const char* c : {"a_07_knock.csv", "b_12_knock.csv", "b_13_too_soft.csv",
                          "b_15_accepted.csv", "b_16_accepted.csv", "b_17_accepted.csv"}) {
        const auto clip = load(c, kV0Session);
        stream.insert(stream.end(), clip.begin(), clip.end());
        stream.insert(stream.end(), quiet.begin(), quiet.begin() + 1500);
    }
    const auto events = play(s, stream);
    REQUIRE(events.size() == 6);
    size_t accepted = 0;
    for (size_t i = 0; i < events.size(); ++i) {
        INFO("clip " << i + 1 << ": " << events[i].frequency_hz << " Hz, accepted "
                     << events[i].accepted);
        if (events[i].accepted) {
            ++accepted;
            CHECK(std::fabs(events[i].frequency_hz - 71.5f) < 1.0f);
        }
    }
    CHECK(accepted >= 4);
}
