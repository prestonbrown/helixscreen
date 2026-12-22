// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/toast_log.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "printer_state.h"
#include "timelapse_state.h"

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::ui;
using json = nlohmann::json;

// Helper to flush queued UI updates so subject values are readable
static void flush_queue() {
    helix::ui::UpdateQueue::instance().drain();
}

/// The TimelapseState singleton with its subjects freshly initialized.
struct FreshTimelapseState {
    TimelapseState& state = (lv_init_safe(), TimelapseState::instance());
    FreshTimelapseState() {
        state.deinit_subjects();
        state.init_subjects(false);
    }
};

TEST_CASE_METHOD(FreshTimelapseState, "TimelapseState: a render runs, succeeds, fails and resets",
                 "[timelapse_state]") {
    const auto send = [&](const json& event) {
        state.handle_timelapse_event(event);
        flush_queue();
    };
    const auto status = [&] {
        return std::string(lv_subject_get_string(state.get_render_status_subject()));
    };
    const auto progress = [&] { return lv_subject_get_int(state.get_render_progress_subject()); };
    std::string completed;
    state.set_on_render_complete([&completed](const std::string& name) { completed = name; });
    CHECK(state.get_last_rendered_filename().empty());

    send({{"action", "render"}, {"status", "running"}, {"progress", 45}});
    CHECK(progress() == 45);
    CHECK(status() == "rendering");

    send({{"action", "render"}, {"status", "success"}, {"filename", "vase.mp4"}});
    CHECK(status() == "complete");
    CHECK(progress() == 0);
    CHECK(state.get_last_rendered_filename() == "vase.mp4");
    CHECK(completed == "vase.mp4");

    send({{"action", "render"}, {"status", "error"}, {"msg", "ffmpeg failed"}});
    CHECK(status() == "error");

    send({{"action", "newframe"}, {"framefile", "f.jpg"}, {"framenum", 1}});
    send({{"action", "render"}, {"status", "running"}, {"progress", 50}});
    state.reset();
    flush_queue();
    CHECK(lv_subject_get_int(state.get_frame_count_subject()) == 0);
    CHECK(progress() == 0);
    CHECK(status() == "idle");
    CHECK(state.get_last_rendered_filename().empty());

    state.set_on_render_complete(nullptr);
    state.deinit_subjects();
}

TEST_CASE_METHOD(
    FreshTimelapseState,
    "TimelapseState: a render toasts its start once and its success, from the event's thread",
    "[timelapse_state][toast]") {
    state.reset();
    helix::test::ToastLog toasts;

    state.handle_timelapse_event({{"action", "render"}, {"status", "running"}, {"progress", 10}});
    state.handle_timelapse_event({{"action", "render"}, {"status", "running"}, {"progress", 20}});
    toasts.expect_one(ToastSeverity::INFO, "Rendering timelapse...", 3000);
    toasts.shown.clear();

    state.handle_timelapse_event({{"action", "render"}, {"status", "success"}, {"filename", "a"}});
    toasts.expect_one(ToastSeverity::SUCCESS, "Timelapse rendered successfully", 5000);

    flush_queue();
    state.deinit_subjects();
}

TEST_CASE_METHOD(FreshTimelapseState, "TimelapseState: an event it cannot read changes nothing",
                 "[timelapse_state]") {
    const std::pair<const char*, json> rows[] = {
        {"unknown action", {{"action", "unknown_action"}}},
        {"no action", json::object()},
        {"action that is not a string", {{"action", 42}}},
    };
    for (const auto& row : rows) {
        INFO(row.first);
        state.handle_timelapse_event(row.second);
        flush_queue();
        CHECK(lv_subject_get_int(state.get_frame_count_subject()) == 0);
        CHECK(lv_subject_get_int(state.get_render_progress_subject()) == 0);
        CHECK(std::string(lv_subject_get_string(state.get_render_status_subject())) == "idle");
    }
    state.deinit_subjects();
}

namespace {

struct TimelapsePrintFixture {
    TimelapsePrintFixture() {
        lv_init_safe();
        auto& ps = get_printer_state();
        ps.init_subjects(false);
        test::set_wire_state(ps, PrintJobState::STANDBY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        // Re-init so the print-state observer binds to this PrinterState's subjects.
        TimelapseState::instance().deinit_subjects();
        TimelapseState::instance().init_subjects(false);
    }
    ~TimelapsePrintFixture() {
        test::set_wire_state(get_printer_state(), PrintJobState::STANDBY);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        TimelapseState::instance().deinit_subjects();
    }

    void wire(PrintJobState s) {
        test::set_wire_state(get_printer_state(), s);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    void frames(int n) {
        for (int i = 0; i < n; ++i) {
            TimelapseState::instance().handle_timelapse_event(
                json{{"action", "newframe"}, {"framefile", "f.jpg"}});
            helix::ui::UpdateQueue::instance().drain_until_empty();
        }
    }
    int frame_count() {
        return lv_subject_get_int(TimelapseState::instance().get_frame_count_subject());
    }
    std::string capture_info() {
        return lv_subject_get_string(TimelapseState::instance().get_capture_info_subject());
    }
};

} // namespace

TEST_CASE_METHOD(TimelapsePrintFixture, "TimelapseState: a new print starts the frame count over",
                 "[timelapse_state][new_print]") {
    const auto render = [](const char* status) {
        TimelapseState::instance().handle_timelapse_event(
            json{{"action", "render"}, {"status", status}, {"filename", "v.mp4"}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
    };

    // Autorender off: no render event ever clears the previous print's frames.
    wire(PrintJobState::PRINTING);
    frames(3);
    REQUIRE(frame_count() == 3);
    REQUIRE_FALSE(capture_info().empty());
    wire(PrintJobState::COMPLETE);
    wire(PrintJobState::PRINTING);
    CHECK(frame_count() == 0);
    CHECK(capture_info().empty());

    // A failed render leaves the frames until the next print starts.
    frames(4);
    wire(PrintJobState::COMPLETE);
    render("error");
    REQUIRE(frame_count() == 4);
    wire(PrintJobState::PRINTING);
    CHECK(frame_count() == 0);
    CHECK(capture_info().empty());

    frames(2);
    REQUIRE_FALSE(capture_info().empty());
    render("success");
    CHECK(capture_info().empty());
}

TEST_CASE_METHOD(TimelapsePrintFixture,
                 "TimelapseState: joining, reconnecting and resuming keep the frames",
                 "[timelapse_state][new_print]") {
    // App start mid-print: frames arrive before the first status frame reports
    // PRINTING. Nothing has been seen to end, so this is not a new print.
    frames(2);
    const std::string info = capture_info();
    REQUIRE_FALSE(info.empty());

    wire(PrintJobState::PRINTING);
    CHECK(frame_count() == 2);
    CHECK(capture_info() == info);

    // A reconnect replays the same state.
    wire(PrintJobState::PRINTING);
    CHECK(frame_count() == 2);

    wire(PrintJobState::PAUSED);
    wire(PrintJobState::PRINTING);
    CHECK(frame_count() == 2);
    CHECK(capture_info() == info);
    frames(1);
    CHECK(frame_count() == 3);

    // The print that follows does start over.
    wire(PrintJobState::COMPLETE);
    wire(PrintJobState::PRINTING);
    CHECK(frame_count() == 0);
}

TEST_CASE("TimelapseState: subscribing while a print runs keeps its frames",
          "[timelapse_state][new_print]") {
    // Subjects re-initialised mid-print: the observer's first value is PRINTING
    // with no prior state.
    lv_init_safe();
    auto& ps = get_printer_state();
    ps.init_subjects(false);
    test::set_wire_state(ps, PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();

    auto& tl = TimelapseState::instance();
    tl.deinit_subjects();
    tl.init_subjects(false);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    tl.handle_timelapse_event(json{{"action", "newframe"}, {"framefile", "f.jpg"}});
    helix::ui::UpdateQueue::instance().drain_until_empty();

    test::set_wire_state(ps, PrintJobState::PAUSED);
    test::set_wire_state(ps, PrintJobState::PRINTING);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(tl.get_frame_count_subject()) == 1);

    test::set_wire_state(ps, PrintJobState::STANDBY);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    tl.deinit_subjects();
}
