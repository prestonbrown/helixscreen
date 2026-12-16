// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_belt_pluck_view.cpp
 * @brief Belt Tension's pluck mode on screen: what the bp_* subjects say
 *
 * The controller listens on a ManualBatchSource fed the 2026-11-30 Voron session
 * (tests/fixtures/belt_plucks/voron_2026_11_30/), so each step of the flow lands in
 * the subjects belt_pluck_view.xml draws.
 */

#include "ui_belt_path_names.h"
#include "ui_belt_pluck.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_language.h"
#include "../test_helpers/sweep_preview_fakes.h"
#include "../test_helpers/widget_in_tree.h"
#include "belt_pluck_run.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "settings_manager.h"

#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::calibration;
using helix::ui::BeltPluckController;
using helix::ui::UpdateQueue;
namespace fakes = helix::calibration::test;

namespace {

constexpr const char* kSession = "tests/fixtures/belt_plucks/voron_2026_11_30/";
constexpr size_t kBatch = 64;

std::vector<AccelSample> load(const std::string& name) {
    std::ifstream in(std::string(kSession) + name);
    REQUIRE(in.good());
    std::stringstream ss;
    ss << in.rdbuf();
    return parse_accel_csv(ss.str());
}

float session_rate() {
    static const float rate = [] {
        const auto q = load("quiet.csv");
        return static_cast<float>(q.size() - 1) / (q.back().time - q.front().time);
    }();
    return rate;
}

/// A CPU clock for the timed reads: the i-th read (the probe's first) takes read_ms[i]
/// milliseconds, 1 ms once the script runs out. Each read reads the clock twice.
struct ScriptedClock {
    std::vector<double> read_ms;
    uint64_t now_ns = 0;
    size_t calls = 0;

    uint64_t next() {
        if (calls % 2 == 1) {
            const size_t read = calls / 2;
            now_ns += static_cast<uint64_t>((read < read_ms.size() ? read_ms[read] : 1.0) * 1.0e6);
        }
        ++calls;
        return now_ns;
    }
};

struct PluckViewFixture : public LVGLUITestFixture {
    /// @param script read times for a scripted clock; empty runs on the thread's CPU time
    explicit PluckViewFixture(double budget_ms = 1.0e6, std::vector<double> script = {})
        : clock{std::move(script), 0, 0},
          controller(clock.read_ms.empty()
                         ? std::function<uint64_t()>{}
                         : std::function<uint64_t()>([this] { return clock.next(); })) {
        controller.init_subjects();
        controller.set_read_budget_ms(budget_ms);
        view = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "belt_pluck_view", nullptr));
        REQUIRE(view != nullptr);
        controller.attach(view);
        auto owned = std::make_unique<fakes::ManualBatchSource>(log, session_rate());
        source = owned.get();
        REQUIRE(controller.start("klippy_uds", "adxl345", std::move(owned)));
    }
    ~PluckViewFixture() override {
        controller.stop();
        controller.detach();
        if (view && helix::test::widget_in_tree(view)) {
            lv_obj_delete(view);
        }
        UpdateQueue::instance().drain();
        controller.deinit_subjects();
        UpdateQueue::instance().drain();
    }

    void play(const std::vector<std::string>& clips) {
        for (const auto& c : clips) {
            const auto s = load(c);
            for (size_t i = 0; i < s.size(); i += kBatch) {
                AccelBatch b;
                b.samples.assign(s.begin() + static_cast<std::ptrdiff_t>(i),
                                 s.begin() +
                                     static_cast<std::ptrdiff_t>(std::min(s.size(), i + kBatch)));
                source->push(b);
            }
        }
        UpdateQueue::instance().drain();
        process_lvgl(10);
    }

    static int num(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    }
    static std::string text(const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_string(s);
    }
    bool hidden(const char* name) const {
        lv_obj_t* obj = lv_obj_find_by_name(view, name);
        REQUIRE(obj != nullptr);
        return lv_obj_is_hidden(obj);
    }

    ScriptedClock clock;
    BeltPluckController controller;
    fakes::SourceLog log;
    fakes::ManualBatchSource* source = nullptr;
    lv_obj_t* view = nullptr;
};

std::vector<std::string> plucks(const char* belt) {
    std::vector<std::string> out;
    for (int i = 1; i <= 6; ++i) {
        out.push_back(std::string(belt) + "_pluck_" + std::to_string(i) + ".csv");
    }
    out.push_back("quiet.csv");
    return out;
}

} // namespace

TEST_CASE_METHOD(PluckViewFixture, "The pluck view follows a session from quiet to compare",
                 "[belt][pluck_view][slow]") {
    int compared = 0;
    controller.set_on_compared([&](const helix::calibration::PluckComparison&) { ++compared; });
    CHECK(num("bp_phase") == 0);
    CHECK_FALSE(hidden("bp_prepare"));
    play({"quiet.csv", "quiet.csv"});
    CHECK(num("bp_phase") == 1);
    CHECK(num("bp_quiet_pct") == 100);
    CHECK_FALSE(hidden("bp_btn_skip_taps"));

    play({"tap_1.csv", "tap_2.csv", "tap_3.csv"});
    REQUIRE(num("bp_phase") == 2);
    CHECK(num("bp_taps") == 3);
    CHECK(hidden("bp_prepare"));
    CHECK_FALSE(hidden("bp_listen"));
    CHECK(num("bp_can_next") == 0);
    CHECK_FALSE(hidden("bp_btn_show_belt"));

    auto a = plucks("a");
    a.insert(a.begin() + 3, "knock_4.csv");
    play(a);
    // Show me only helps before the belt is heard.
    CHECK(hidden("bp_btn_show_belt"));
    CHECK(text("bp_reading").rfind("79.", 0) == 0);
    CHECK(num("bp_can_next") == 1);
    CHECK(text("bp_next_text") == "Next: belt B");
    // The double knock is drawn as a left-out chip and named in the hint.
    CHECK(num("bp_chip_3_kind") == 3);
    CHECK(text("bp_listen_hint").find("left out") != std::string::npos);

    controller.next();
    REQUIRE(num("bp_phase") == 3);
    CHECK(num("bp_can_next") == 0);
    CHECK(text("bp_next_text") == "Compare");
    play(plucks("b"));
    REQUIRE(num("bp_can_next") == 1);

    CHECK(compared == 0);
    controller.next();
    REQUIRE(num("bp_phase") == 4);
    // Reaching the comparison is reported once, for the history.
    CHECK(compared == 1);
    CHECK_FALSE(hidden("bp_compare"));
    CHECK(hidden("bp_listen"));
    CHECK(text("bp_a_hz").rfind("79.", 0) == 0);
    CHECK(text("bp_b_hz").rfind("81.", 0) == 0);
    CHECK(num("bp_verdict") == static_cast<int>(BeltVerdict::CLOSE));
    CHECK(text("bp_advice").find("belt A") != std::string::npos);

    // Belt A tightened past B: Pluck A again reads it higher, and the advice follows.
    controller.repluck(PluckBelt::A);
    REQUIRE(num("bp_phase") == 2);
    CHECK(compared == 1);
    std::vector<std::string> tighter;
    for (int round = 0; round < 2; ++round) {
        for (int i = 1; i <= 3; ++i) {
            tighter.push_back("../a_belt_86hz_" + std::to_string(i) + ".csv");
            tighter.push_back("quiet.csv");
        }
    }
    play(tighter);
    REQUIRE(num("bp_can_next") == 1);
    controller.next();
    REQUIRE(num("bp_phase") == 4);
    const auto c = compare_pluck_belts(std::stof(text("bp_a_hz")), std::stof(text("bp_b_hz")));
    INFO(text("bp_a_hz") << " vs " << text("bp_b_hz"));
    REQUIRE(c.verdict == BeltVerdict::ADJUST);
    CHECK(compared == 2);
    CHECK(num("bp_verdict") == static_cast<int>(BeltVerdict::ADJUST));
    CHECK(text("bp_advice") == helix::ui::pluck_advice(c));
}

TEST_CASE_METHOD(PluckViewFixture, "The belt being plucked is titled by its saved name",
                 "[belt][pluck_view]") {
    struct LayoutGuard {
        ~LayoutGuard() {
            helix::SettingsManager::instance().set_belt_layout(static_cast<int>(BeltLayout::UNSET));
        }
    } guard;
    helix::SettingsManager::instance().set_belt_layout(
        static_cast<int>(BeltLayout::A_RIGHT_B_LEFT));
    play({"quiet.csv", "quiet.csv"});
    controller.skip_taps();
    play({"quiet.csv"});
    REQUIRE(num("bp_phase") == 2);
    const std::string title = text("bp_belt_title");
    INFO(title);
    const auto layout = BeltLayout::A_RIGHT_B_LEFT;
    CHECK(title.find(helix::ui::belt_path_name(BeltPath::PATH_A, layout).title) !=
          std::string::npos);
    CHECK(title.find(helix::ui::belt_path_name(BeltPath::PATH_B, layout).title) ==
          std::string::npos);
}

TEST_CASE_METHOD(PluckViewFixture, "While the head settles, only the settling card shows",
                 "[belt][pluck_view]") {
    lv_subject_t* phase = lv_xml_get_subject(nullptr, "bp_phase");
    REQUIRE(phase != nullptr);
    for (const auto& [value, section] : {std::pair{0, "bp_prepare"}, std::pair{2, "bp_listen"},
                                         std::pair{3, "bp_listen"}, std::pair{4, "bp_compare"}}) {
        INFO("bp_phase " << value);
        lv_subject_set_int(phase, value);
        controller.set_preparing(false);
        REQUIRE_FALSE(hidden(section));
        CHECK(hidden("bp_preparing_card"));
        controller.set_preparing(true);
        CHECK(hidden(section));
        CHECK_FALSE(hidden("bp_preparing_card"));
    }
    controller.set_preparing(false);
}

TEST_CASE("A board too slow for the pluck mode is reported and stops listening",
          "[belt][pluck_view][pluck_gate]") {
    struct Fixture : PluckViewFixture {
        Fixture() : PluckViewFixture(/*budget_ms=*/0.0001) {}
    } fx;
    double measured = 0.0;
    bool too_slow = false;
    fx.controller.set_on_measured([&](double ms, bool slow) {
        measured = ms;
        too_slow = slow;
    });
    fx.play({"quiet.csv"});
    CHECK(measured > 0.0);
    CHECK(too_slow);
    CHECK(PluckViewFixture::num("bp_quiet_pct") == 0);
}

TEST_CASE_METHOD(PluckViewFixture, "A board fast enough reports its read time and listens on",
                 "[belt][pluck_view][pluck_gate][slow]") {
    double measured = 0.0;
    bool too_slow = true;
    controller.set_on_measured([&](double ms, bool slow) {
        measured = ms;
        too_slow = slow;
    });
    play({"quiet.csv"});
    CHECK(measured > 0.0);
    CHECK_FALSE(too_slow);
    CHECK(num("bp_quiet_pct") > 0);
}

namespace {

/// A session up to belt A, its probe reads fast: quiet, then three taps.
struct BeltAFixture : PluckViewFixture {
    explicit BeltAFixture(std::vector<double> reads)
        : PluckViewFixture(/*budget_ms=*/250.0, with_fast_probe(std::move(reads))) {
        controller.set_on_measured([this](double ms, bool slow) {
            measured.push_back(ms);
            too_slow = too_slow || slow;
        });
        play({"quiet.csv", "quiet.csv", "tap_1.csv", "tap_2.csv", "tap_3.csv"});
    }
    static std::vector<double> with_fast_probe(std::vector<double> reads) {
        reads.insert(reads.begin(), BeltPluckController::kProbeReads, 5.0);
        return reads;
    }
    std::vector<double> measured;
    bool too_slow = false;
};

} // namespace

// Slow: it plays the quiet and the taps through a whole session.
TEST_CASE("Learning the background and the toolhead is never timed as a read",
          "[belt][pluck_view][pluck_gate][slow]") {
    BeltAFixture fx({});
    REQUIRE(PluckViewFixture::num("bp_phase") == 2);
    // Only the probe's reads touched the clock.
    CHECK(fx.clock.calls == 2 * BeltPluckController::kProbeReads);
    CHECK_FALSE(fx.too_slow);
}

TEST_CASE("One slow read is let pass, and a second in a row ends the session",
          "[belt][pluck_view][pluck_gate][slow]") {
    BeltAFixture fx({300.0, 300.0});
    fx.play({"a_pluck_1.csv"});
    CHECK_FALSE(fx.too_slow);
    CHECK(fx.controller.listening());
    fx.play({"a_pluck_2.csv"});
    CHECK(fx.too_slow);
    REQUIRE(fx.measured.size() == 2);
    CHECK(fx.measured.back() == Catch::Approx(300.0));
}

TEST_CASE("Slow reads apart from each other never end the session",
          "[belt][pluck_view][pluck_gate][slow]") {
    BeltAFixture fx({300.0, 1.0, 300.0, 1.0, 300.0});
    fx.play({"a_pluck_1.csv", "a_pluck_2.csv", "a_pluck_3.csv", "a_pluck_4.csv", "a_pluck_5.csv"});
    CHECK_FALSE(fx.too_slow);
    CHECK(PluckViewFixture::num("bp_can_next") == 1);
}

TEST_CASE("One slow probe read does not condemn the board", "[belt][pluck_view][pluck_gate]") {
    PluckViewFixture fx(/*budget_ms=*/250.0, {900.0, 40.0, 50.0});
    double measured = 0.0;
    bool too_slow = true;
    fx.controller.set_on_measured([&](double ms, bool slow) {
        measured = ms;
        too_slow = slow;
    });
    fx.play({"quiet.csv"});
    CHECK(measured == Catch::Approx(40.0));
    CHECK_FALSE(too_slow);
}

TEST_CASE_METHOD(PluckViewFixture, "Stopping the pluck view stops its stream",
                 "[belt][pluck_view][slow]") {
    play({"quiet.csv"});
    REQUIRE(num("bp_quiet_pct") > 0);
    controller.stop();
    source = nullptr; // the controller owned it
    CHECK(log.stopped == 1);
    CHECK_FALSE(controller.listening());
}

TEST_CASE_METHOD(PluckViewFixture, "A stream that fails reaches the pluck view's owner",
                 "[belt][pluck_view]") {
    std::string reported;
    controller.set_on_error([&](const std::string& message) { reported = message; });
    source->fail("socket closed");
    UpdateQueue::instance().drain();
    CHECK(reported.find("socket closed") != std::string::npos);
}

TEST_CASE("pluck_chip_view shows a reading for kept and left-out plucks only",
          "[belt][pluck_view]") {
    CHECK(helix::ui::pluck_chip_view({PluckChip::Kind::KEPT, 79.06f}).text == "79.1");
    CHECK(helix::ui::pluck_chip_view({PluckChip::Kind::KEPT, 79.06f}).kind == 1);
    CHECK(helix::ui::pluck_chip_view({PluckChip::Kind::OLDER, 79.0f}).kind == 2);
    CHECK(helix::ui::pluck_chip_view({PluckChip::Kind::LEFT_OUT, 86.4f}).kind == 3);
    CHECK(helix::ui::pluck_chip_view({PluckChip::Kind::KNOCK, 0.0f}).kind == 4);
    CHECK(helix::ui::pluck_chip_view({PluckChip::Kind::TOO_SOFT, 0.0f}).kind == 5);
    CHECK(helix::ui::pluck_chip_view({PluckChip::Kind::NO_TONE, 0.0f}).kind == 6);
}

// Slow: it loads every language's catalog.
TEST_CASE("Every line the pluck view writes fits its buffer in every language",
          "[belt][pluck_view][slow]") {
    // Each translated line with the buffer it goes into; 16 bytes over for its numbers.
    struct Line {
        const char* key;
        size_t bytes;
    };
    const Line lines[] = {
        {"A steady hum at {:.0f} Hz sits on the belts' note (a fan?). Turn fans off for the "
         "clearest reading.",
         BeltPluckController::kLongTextBytes},
        {"BELT A", BeltPluckController::kShortTextBytes},
        {"{} plucks agree, {} heard", BeltPluckController::kNoteTextBytes},
        {"Pluck the belt and let it ring", BeltPluckController::kNoteTextBytes},
        {"{} heard, 3 must agree", BeltPluckController::kNoteTextBytes},
        {"{:.1f} Hz left out: far from the other plucks", BeltPluckController::kNoteTextBytes},
        {"The plucks disagree. Pluck at the same spot each time.",
         BeltPluckController::kNoteTextBytes},
        {"Pluck again to firm it up", BeltPluckController::kNoteTextBytes},
        {"Next: belt B", BeltPluckController::kShortTextBytes},
        {"{:.1f} Hz apart", BeltPluckController::kShortTextBytes},
    };
    for (const char* lang :
         {"en", "de", "es", "fr", "it", "ja", "ko", "nl", "pl", "pt", "ru", "zh"}) {
        helix::ScopedLanguage scoped(lang);
        for (const auto& line : lines) {
            const std::string text = lv_tr(line.key);
            INFO(lang << ": " << text);
            CHECK(text.size() + 16 < line.bytes);
        }
    }
}

TEST_CASE("Compare's advice fits its buffer in every language", "[belt][pluck_view]") {
    using helix::calibration::compare_pluck_belts;
    const helix::calibration::PluckComparison cases[] = {
        compare_pluck_belts(70.0f, 70.5f), compare_pluck_belts(70.0f, 72.0f),
        compare_pluck_belts(72.0f, 70.0f), compare_pluck_belts(70.0f, 75.0f),
        compare_pluck_belts(75.0f, 70.0f), compare_pluck_belts(62.7f, 78.1f),
        compare_pluck_belts(78.1f, 62.7f)};
    for (const char* lang :
         {"en", "de", "es", "fr", "it", "ja", "ko", "nl", "pl", "pt", "ru", "zh"}) {
        helix::ScopedLanguage scoped(lang);
        for (const auto& c : cases) {
            const std::string advice = helix::ui::pluck_advice(c);
            INFO(lang << ": " << advice);
            CHECK(advice.size() < BeltPluckController::kLongTextBytes);
        }
    }
}

TEST_CASE("A belt's title takes its name once the belts are named", "[belt][pluck_view]") {
    using helix::calibration::BeltLayout;
    using helix::calibration::BeltPath;
    using helix::calibration::PluckBelt;
    CHECK(helix::ui::pluck_belt_title(PluckBelt::A, BeltLayout::UNSET) == "BELT A");
    CHECK(helix::ui::pluck_belt_title(PluckBelt::B, BeltLayout::UNSET) == "BELT B");
    const auto a = helix::ui::pluck_belt_title(PluckBelt::A, BeltLayout::A_RIGHT_B_LEFT);
    const auto b = helix::ui::pluck_belt_title(PluckBelt::B, BeltLayout::A_RIGHT_B_LEFT);
    CHECK(a.find(helix::ui::belt_path_name(BeltPath::PATH_A, BeltLayout::A_RIGHT_B_LEFT).title) !=
          std::string::npos);
    CHECK(b.find(helix::ui::belt_path_name(BeltPath::PATH_B, BeltLayout::A_RIGHT_B_LEFT).title) !=
          std::string::npos);
    CHECK(a != b);
}
