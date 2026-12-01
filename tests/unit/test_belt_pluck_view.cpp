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

#include "ui_belt_pluck.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/sweep_preview_fakes.h"
#include "../test_helpers/widget_in_tree.h"
#include "belt_pluck_run.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"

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

struct PluckViewFixture : public LVGLUITestFixture {
    explicit PluckViewFixture(double budget_ms = 1.0e6) {
        controller.init_subjects();
        controller.set_read_budget_ms(budget_ms);
        view = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "belt_pluck_view", nullptr));
        REQUIRE(view != nullptr);
        controller.attach(view);
        auto owned = std::make_unique<fakes::ManualBatchSource>(log, session_rate());
        source = owned.get();
        REQUIRE(controller.start("/tmp/klippy_uds", "adxl345", std::move(owned)));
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

    auto a = plucks("a");
    a.insert(a.begin() + 3, "knock_4.csv");
    play(a);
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

    controller.next();
    REQUIRE(num("bp_phase") == 4);
    CHECK_FALSE(hidden("bp_compare"));
    CHECK(hidden("bp_listen"));
    CHECK(text("bp_a_hz").rfind("79.", 0) == 0);
    CHECK(text("bp_b_hz").rfind("81.", 0) == 0);
    CHECK(num("bp_verdict") == static_cast<int>(BeltVerdict::CLOSE));
    CHECK(text("bp_advice").find("belt A") != std::string::npos);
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
