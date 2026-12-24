// SPDX-License-Identifier: GPL-3.0-or-later
#include "../test_fixtures.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/log_capture.h"
#include "../test_helpers/unique_temp_dir.h"
#include "core/update_queue.h"
#include "k2_stock_detection_source.h"
#include "printer_state.h"
#include "settings_manager.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <optional>

#include "../catch_amalgamated.hpp"

using helix::detection::DetectionEvent;
using helix::detection::DetectionKind;
using helix::detection::K2StockDetectionSource;
using json = nlohmann::json;

TEST_CASE("run_detection_with_deadline bounds the child", "[detection][k2][slow]") {
    SECTION("a child that outlives the deadline is killed, no result") {
        helix::TextLogCapture capture;
        std::string out;
        const int rc = helix::detection::run_detection_with_deadline({"/bin/sleep", "30"}, out, 1);
        CHECK(rc == -1);
        CHECK(out.empty());
        CHECK(capture.contains("killed"));
    }
    SECTION("a well-behaved child: exit code and captured stdout") {
        std::string out;
        const int rc =
            helix::detection::run_detection_with_deadline({"/bin/echo", "prob: 0.9"}, out, 20);
        CHECK(rc == 0);
        CHECK(out.find("prob: 0.9") != std::string::npos);
    }
}

TEST_CASE("max_spaghetti_probability parses /usr/bin/detection stdout", "[detection][k2]") {
    SECTION("positive: duplicated detection lines yield the max prob") {
        // Verbatim from a K2 Plus run on a real spaghetti photo (#1378).
        const char* out = "label: 1 prob: 0.903177 x:151.378 y:302.575 w:744.139 h:569.242\n"
                          "label: 1 prob: 0.903177 x:151.378 y:302.575 w:744.139 h:569.242\n";
        const auto p = helix::detection::max_spaghetti_probability(out);
        REQUIRE(p.has_value());
        REQUIRE(*p == Catch::Approx(0.903177f).epsilon(0.001));
    }
    SECTION("positive: two different boxes, highest wins") {
        const auto p = helix::detection::max_spaghetti_probability(
            "label: 1 prob: 0.710000 x:1 y:2 w:3 h:4\n"
            "label: 1 prob: 0.830000 x:5 y:6 w:7 h:8\n");
        REQUIRE(p.has_value());
        REQUIRE(*p == Catch::Approx(0.83f).epsilon(0.001));
    }
    SECTION("negative: zero detections print nothing") {
        REQUIRE_FALSE(helix::detection::max_spaghetti_probability("").has_value());
    }
    SECTION("garbage: ai_engine's format and junk are not detection lines") {
        REQUIRE_FALSE(
            helix::detection::max_spaghetti_probability("num 1 re_label 1 re_prob 0.9\nnum 1\n")
                .has_value());
        REQUIRE_FALSE(
            helix::detection::max_spaghetti_probability("label: 1 prob: abc x:1 y:2 w:3 h:4\n")
                .has_value());
        REQUIRE_FALSE(helix::detection::max_spaghetti_probability("random stdout\n").has_value());
    }
}

namespace {

/// Drive one poll round synchronously: poll_tick (gates + submit), the
/// injected submitter runs the work inline, then the deferred handle_result is
/// drained out of the UpdateQueue onto the main thread.
struct PollHarness {
    K2StockDetectionSource src;
    int fetch_calls = 0;
    bool fetch_ok = true;
    std::string runner_stdout; // empty + exit 0 models "no detections"
    int runner_exit = 0;
    std::vector<DetectionEvent> events;

    explicit PollHarness(helix::PrinterState* state, const std::string& config_path = {})
        : src(state) {
        src.set_fetcher([this](const std::string&, const std::string&) {
            ++fetch_calls;
            return fetch_ok;
        });
        src.set_runner([this](const std::vector<std::string>&, std::string& out) {
            out = runner_stdout;
            return runner_exit;
        });
        src.set_submitter([](helix::SharedCallback<void()> work) { work(); });
        src.set_callback([this](const DetectionEvent& e) { events.push_back(e); });
        if (!config_path.empty())
            src.set_config_path_for_test(config_path);
        // start() probes the real config, so force capability after it.
        src.start();
        src.set_capable_for_test(true);
    }

    void poll() {
        src.poll_tick();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

void set_print_state(helix::PrinterState& state, const char* s) {
    state.update_from_status(json{{"print_stats", {{"state", s}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "K2StockSource polls only an active job with detection on",
                 "[detection][k2]") {
    // SettingsManager subjects start uninitialized in the unit suite (an uninitialized subject
    // reads as the true fallback and ignores setters), so rebuild them from Config.
    ConfigTestAccess::data(*Config::get_instance()).erase("detection");
    SettingsManager::instance().deinit_subjects();
    SettingsManager::instance().init_subjects();

    PollHarness h(&state());
    set_print_state(state(), "standby");
    h.poll();
    CHECK(h.fetch_calls == 0);
    CHECK(h.events.empty());
    set_print_state(state(), "paused");
    h.poll();
    CHECK(h.fetch_calls == 1);
    set_print_state(state(), "printing");
    SettingsManager::instance().set_detection_enabled(false);
    h.poll();
    CHECK(h.fetch_calls == 1);
    SettingsManager::instance().set_detection_enabled(true);
    h.poll();
    CHECK(h.fetch_calls == 2);
}

TEST_CASE_METHOD(XMLTestFixture, "K2StockSource thresholds and edge triggering",
                 "[detection][k2]") {
    const char* const spaghetti = "label: 1 prob: 0.900000 x:1 y:2 w:3 h:4\n";
    set_print_state(state(), "printing");

    {
        PollHarness h(&state());
        h.runner_stdout = "label: 1 prob: 0.700000 x:1 y:2 w:3 h:4\n"; // below threshold
        h.poll();
        CHECK(h.fetch_calls == 1);
        CHECK(h.events.empty());

        h.runner_stdout = "label: 1 prob: 0.780000 x:1 y:2 w:3 h:4\n"; // pastaTruth 77.5
        h.poll();
        REQUIRE(h.events.size() == 1);
        const auto& e = h.events.front();
        CHECK(e.kind == DetectionKind::Spaghetti);
        CHECK(e.source_id == "k2_stock");
        CHECK(e.attributable);
        CHECK_FALSE(e.already_paused);
        CHECK_FALSE(h.src.self_pauses());
        REQUIRE(e.confidence.has_value());
        CHECK(*e.confidence == Catch::Approx(0.78f).epsilon(0.001));
        CHECK(e.message.find("78%") != std::string::npos);

        h.poll(); // still spaghetti: no second alert
        CHECK(h.events.size() == 1);
        h.runner_stdout.clear(); // gone, which re-arms
        h.poll();
        h.runner_stdout = spaghetti;
        h.poll();
        CHECK(h.events.size() == 2);

        set_print_state(state(), "standby"); // a new print re-arms too
        set_print_state(state(), "printing");
        h.poll();
        CHECK(h.events.size() == 3);
        set_print_state(state(), "paused"); // the pause a detection's response produced
        h.poll();
        CHECK(h.events.size() == 3);
        set_print_state(state(), "printing"); // resume with the spaghetti still there
        h.poll();
        CHECK(h.events.size() == 4);
    }
    {
        PollHarness h(&state()); // a failed tool or snapshot never latches busy
        h.runner_exit = 1;
        h.poll();
        h.runner_exit = 0;
        h.fetch_ok = false;
        h.poll();
        h.fetch_ok = true;
        h.poll();
        CHECK(h.fetch_calls == 3);
        CHECK(h.events.empty());
    }
    {
        PollHarness h(&state()); // paused by the user before anything fired (#1378)
        h.runner_stdout = spaghetti;
        set_print_state(state(), "paused");
        h.poll();
        REQUIRE(h.events.size() == 1);
        CHECK(h.events.front().already_paused);
    }
    {
        PollHarness h(&state()); // a round that outlives its job does not fire
        h.runner_stdout = spaghetti;
        set_print_state(state(), "printing");
        h.src.poll_tick(); // the round runs; its result is deferred
        set_print_state(state(), "standby");
        CHECK(h.events.empty());
        h.runner_stdout.clear();
        set_print_state(state(), "printing");
        h.poll();
        CHECK(h.fetch_calls == 2);
    }
}

TEST_CASE_METHOD(XMLTestFixture, "K2StockSource reports the printer's ai_control preference",
                 "[detection][k2]") {
    helix::test::ScopedTempDir dir("helix_k2_aicontrol_test");
    const std::string kAiJson = dir.file("ai_control.json");
    struct Row {
        std::optional<int> ai_switch;
        std::optional<int> pause_print;
        bool enabled;
        std::optional<bool> pause; ///< nullopt: not asserted
    };
    const Row rows[] = {
        {0, std::nullopt, false, std::nullopt},
        {std::nullopt, 0, true, false},
        {1, 1, true, true},
    };
    for (const Row& row : rows) {
        nlohmann::json ai{{"pastaTime", 25}, {"pastaTruth", 77}};
        if (row.ai_switch)
            ai["switch"] = *row.ai_switch;
        if (row.pause_print)
            ai["pausePrint"] = *row.pause_print;
        CAPTURE(ai.dump());
        // Closed before the source is built: start() reads the file once, in the constructor.
        std::ofstream(kAiJson) << json{{"ai_control", ai}}.dump();
        PollHarness h(&state(), kAiJson);
        const auto pref = h.src.printer_preference();
        REQUIRE(pref.has_value());
        CHECK(pref->enabled == row.enabled);
        if (row.pause)
            CHECK(pref->pause == *row.pause);
    }
}
