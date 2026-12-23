// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/history_call_counting_api.h"
#include "../test_helpers/print_history_manager_test_access.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "print_activity.h"
#include "print_history_data.h"
#include "print_history_manager.h"
#include "printer_network_state.h"
#include "printer_state.h"

#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

// Older history pages in behind the newest-first cache
//
// A load is capped (kCompleteJobLimit), so a printer with more jobs than the
// cap has history the cache cannot show. load_older() fetches the page before
// the oldest cached job; ensure_covers_since() keeps paging until a window is
// covered or the printer runs out of jobs.

namespace {

constexpr double kNow = 1'000'000'000.0;
constexpr double kHour = 3600.0;

/// `count` jobs, newest first, one an hour, the newest `first_age_hours` old.
std::vector<PrintHistoryJob> jobs_from(int first_index, int count, double first_age_hours) {
    std::vector<PrintHistoryJob> out;
    for (int i = 0; i < count; ++i) {
        PrintHistoryJob job;
        job.job_id = "job" + std::to_string(first_index + i);
        job.filename = "part" + std::to_string(first_index + i) + ".gcode";
        job.start_time = kNow - (first_age_hours + i) * kHour;
        out.push_back(job);
    }
    return out;
}

class PagingFixture {
  public:
    PagingFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24, 1000.0) {
        update_queue_init();
        printer_state_.init_subjects(false);
        client_.connect("ws://mock/websocket", []() {}, []() {});
        api_ = std::make_unique<ScriptedHistoryMoonrakerAPI>(client_, printer_state_);
        manager_ = std::make_unique<PrintHistoryManager>(api_.get(), &client_);
        pump();
        lv_subject_set_int(printer_state_.network_state().get_printer_connection_state_subject(),
                           static_cast<int>(ConnectionState::CONNECTED));
        pump();
    }

    ~PagingFixture() {
        manager_.reset();
        api_.reset();
        client_.disconnect();
        UpdateQueue::instance().drain();
        update_queue_shutdown();
    }

  protected:
    void pump() {
        for (int i = 0; i < 5; ++i) {
            UpdateQueue::instance().drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    /// A whole-history load that came back full: the limit, not the printer,
    /// ended it.
    void install_capped(int count) {
        PrintHistoryManagerTestAccess::set_loaded_jobs(*manager_, jobs_from(0, count, 0.0),
                                                       HistoryScope::COMPLETE, count);
    }

    ScriptedHistoryAPI& history() {
        return api_->scripted();
    }

    helix::PrinterState printer_state_;
    MoonrakerClientMock client_;
    std::unique_ptr<ScriptedHistoryMoonrakerAPI> api_;
    std::unique_ptr<PrintHistoryManager> manager_;
};

} // namespace

TEST_CASE_METHOD(PagingFixture, "load_older asks for the page before the oldest cached job",
                 "[history_manager][paging]") {
    install_capped(3);
    REQUIRE_FALSE(manager_->holds_every_job());

    manager_->load_older();
    REQUIRE(history().requests.size() == 1);
    CHECK(history().requests[0].limit == PrintHistoryManager::kOlderPageJobs);
    // Just past the oldest cached job, so jobs sharing its start time are kept.
    CHECK(history().requests[0].before > manager_->get_jobs().back().start_time);
    CHECK(history().requests[0].before < manager_->get_jobs().back().start_time + 1.0);

    // A short page: the printer has no more jobs than these.
    history().answer(jobs_from(3, 2, 3.0));
    pump();

    CHECK(manager_->get_jobs().size() == 5);
    CHECK(manager_->get_jobs().back().job_id == "job4");
    CHECK(manager_->holds_every_job());
    CHECK(manager_->covers_since(0.0));

    // Every job is cached, so there is nothing older to ask for.
    manager_->load_older();
    CHECK(history().requests.empty());
}

TEST_CASE_METHOD(PagingFixture, "a full older page leaves the cache short of every job",
                 "[history_manager][paging]") {
    install_capped(3);
    manager_->load_older();
    history().answer(jobs_from(3, PrintHistoryManager::kOlderPageJobs, 3.0));
    pump();

    CHECK(manager_->get_jobs().size() == 3 + PrintHistoryManager::kOlderPageJobs);
    CHECK_FALSE(manager_->holds_every_job());
}

TEST_CASE_METHOD(PagingFixture, "ensure_covers_since pages until the window is covered",
                 "[history_manager][paging]") {
    const int page = PrintHistoryManager::kOlderPageJobs;
    install_capped(3); // the last 3 hours
    const double window = kNow - (3.0 + page + 10.0) * kHour;
    REQUIRE_FALSE(manager_->covers_since(window));

    manager_->ensure_covers_since(window);
    REQUIRE(history().requests.size() == 1);
    history().answer(jobs_from(3, page, 3.0)); // still newer than the window
    pump();

    // Not covered yet, so the manager asks again on its own.
    REQUIRE(history().requests.size() == 1);
    CHECK_FALSE(manager_->covers_since(window));
    history().answer(jobs_from(3 + page, page, 3.0 + page)); // reaches past it
    pump();

    CHECK(manager_->covers_since(window));
    CHECK(history().requests.empty());
}

TEST_CASE_METHOD(PagingFixture, "paging stops at the cached-job budget and coverage stays partial",
                 "[history_manager][paging]") {
    PrintHistoryManagerTestAccess::set_job_budget(*manager_, 5);
    install_capped(3);
    const double window = kNow - 1000.0 * kHour;

    manager_->ensure_covers_since(window);
    REQUIRE(history().requests.size() == 1);
    history().answer(jobs_from(3, PrintHistoryManager::kOlderPageJobs, 3.0));
    pump();

    // Over budget now: no further page, and the window is not claimed covered.
    CHECK(history().requests.empty());
    CHECK_FALSE(manager_->covers_since(window));
    CHECK_FALSE(manager_->holds_every_job());

    manager_->load_older();
    CHECK(history().requests.empty());
}

TEST_CASE_METHOD(PagingFixture, "a reload nobody asked to cover does not page back",
                 "[history_manager][paging]") {
    install_capped(3);
    manager_->ensure_covers_since(kNow - 1000.0 * kHour);
    REQUIRE(history().requests.size() == 1);
    history().answer(jobs_from(3, PrintHistoryManager::kOlderPageJobs, 3.0));
    pump();
    REQUIRE(history().requests.size() == 1); // still paging toward the window

    // A history event replaces the cache with the newest jobs. The window that
    // wanted coverage is not asking any more, so nothing pages back.
    history().answer({}); // the in-flight page lands after the reload; dropped
    PrintHistoryManagerTestAccess::complete_fetch(*manager_, jobs_from(0, 3, 0.0),
                                                  HistoryScope::COMPLETE, 3);
    pump();
    CHECK(history().requests.empty());
}

// A whole load larger than one wire page goes out as successive pages, so no single reply
// outgrows what a weak link and a small receive window carry in one frame.
TEST_CASE_METHOD(PagingFixture, "a load larger than a wire page arrives as successive pages",
                 "[history_manager][paging][wire_page]") {
    PrintHistoryManagerTestAccess::set_wire_page_jobs(*manager_, 10);
    manager_->ensure_loaded(HistoryScope::RECENT);
    REQUIRE(history().requests.size() == 1);
    CHECK(history().requests[0].limit == 10);
    CHECK(history().requests[0].start == 0);

    history().answer(jobs_from(0, 10, 0.0));
    pump();
    CHECK_FALSE(manager_->is_loaded(HistoryScope::RECENT));
    REQUIRE(history().requests.size() == 1);
    CHECK(history().requests[0].start == 10);

    // A short page is the end of the printer's history.
    history().answer(jobs_from(10, 4, 10.0));
    pump();
    CHECK(history().requests.empty());
    CHECK(manager_->is_loaded(HistoryScope::RECENT));
    CHECK(manager_->get_jobs().size() == 14);
    CHECK(manager_->holds_every_job());

    // Full pages stop at the load's own limit: 20 + 20 + 10.
    PrintHistoryManagerTestAccess::set_wire_page_jobs(*manager_, 20);
    manager_->invalidate();
    manager_->ensure_loaded(HistoryScope::RECENT);
    int pages = 0;
    while (!history().requests.empty() && pages < 10) {
        const auto& r = history().requests[0];
        CHECK(r.limit <= 20);
        history().answer(jobs_from(r.start, r.limit, r.start));
        pump();
        ++pages;
    }
    CHECK(pages == 3);
    CHECK(manager_->get_jobs().size() == PrintHistoryManager::kRecentJobLimit);
    CHECK_FALSE(manager_->holds_every_job());
}

// History waits for discovery: a stalled history reply on a new connection must not hold
// up discovery, and every reconnect would otherwise ask for it again first.
TEST_CASE_METHOD(PagingFixture, "history waits for discovery on each connection",
                 "[history_manager][paging][discovery_gate]") {
    manager_->hold_until_discovery();
    manager_->ensure_loaded(HistoryScope::RECENT);
    CHECK(history().requests.empty());

    manager_->on_discovery_complete();
    REQUIRE(history().requests.size() == 1);
    history().answer(jobs_from(0, 3, 0.0));
    pump();
    REQUIRE(manager_->is_loaded(HistoryScope::RECENT));

    // The connection drops and comes back: nothing goes out before discovery again.
    lv_subject_set_int(printer_state_.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::DISCONNECTED));
    pump();
    lv_subject_set_int(printer_state_.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::CONNECTED));
    pump();
    manager_->ensure_loaded(HistoryScope::RECENT);
    CHECK(history().requests.empty());
    manager_->on_discovery_complete();
    CHECK(history().requests.size() == 1);
}

TEST_CASE("scale_day_bars scales to the tallest day", "[print_activity]") {
    using A = std::array<double, kActivityDays>;
    using B = std::array<int, kActivityDays>;
    CHECK(scale_day_bars(A{0, 0, 0, 0, 0, 0, 0}) == B{0, 0, 0, 0, 0, 0, 0});
    CHECK(scale_day_bars(A{1, 2, 4, 0, 0, 0, 8}) == B{13, 25, 50, 0, 0, 0, 100});
    CHECK(scale_day_bars(A{0.01, 0, 0, 0, 0, 0, 10}) == B{6, 0, 0, 0, 0, 0, 100});
}

TEST_CASE("format_print_hours", "[print_activity]") {
    CHECK(format_print_hours(0) == "0 h");
    CHECK(format_print_hours(-3) == "0 h");
    CHECK(format_print_hours(0.004) == "1 min");
    CHECK(format_print_hours(0.75) == "45 min");
    CHECK(format_print_hours(0.999) == "1 h");
    CHECK(format_print_hours(1.0) == "1 h");
    CHECK(format_print_hours(2.54) == "2.5 h");
    CHECK(format_print_hours(2.04) == "2 h");
    CHECK(format_print_hours(9.96) == "10 h");
    CHECK(format_print_hours(23.4) == "23 h");
    CHECK(format_print_hours(1204.6) == "1205 h");
}

TEST_CASE("print counts, filament lengths and the lifetime line format", "[print_activity]") {
    constexpr uint64_t k412Hours = 412 * 3600;
    const std::pair<std::string, const char*> rows[] = {
        {format_print_count(0), "0 prints"},
        {format_print_count(1), "1 print"},
        {format_print_count(128), "128 prints"},
        {format_filament_meters(0), ""},
        {format_filament_meters(-5), ""},
        {format_filament_meters(30), "0.1 m"},
        {format_filament_meters(2540), "2.5 m"},
        {format_filament_meters(2040), "2 m"},
        {format_filament_meters(9960), "10 m"},
        {format_filament_meters(412300), "412 m"},
        {format_filament_meters(12345678), "12346 m"},
        {format_lifetime_line({128, k412Hours, 412300.0}, true), "128 prints · 412 h · 412 m"},
        {format_lifetime_line({128, k412Hours, 412300.0}, false), "128 prints · 412 h"},
        {format_lifetime_line({128, k412Hours, 0.0}, true), "128 prints · 412 h"},
    };
    for (const auto& [got, want] : rows) {
        CHECK(got == want);
    }
}
