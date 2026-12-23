// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/core/gcode_filename.h"
#include "../../include/core/update_queue.h"
#include "../../include/json_utils.h"
#include "../../include/moonraker_api.h"
#include "../../include/moonraker_client_mock.h"
#include "../../include/moonraker_history_api.h"
#include "../../include/print_history_data.h"
#include "../../include/print_history_manager.h"
#include "../../include/print_history_parse.h"
#include "../../include/printer_state.h"
#include "../../lvgl/lvgl.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/history_call_counting_api.h"
#include "../test_helpers/print_history_manager_test_access.h"
#include "../ui_test_utils.h"
#include "printer_network_state.h"

#include <atomic>
#include <chrono>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;
// Test Fixture

class HistoryManagerTestFixture : public LVGLTestFixture {
    static bool queue_initialized;

  public:
    HistoryManagerTestFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24, 1000.0) {
        // Initialize update queue once (static guard) - CRITICAL for helix::ui::queue_update()
        if (!queue_initialized) {
            helix::ui::update_queue_init();
            queue_initialized = true;
        }

        printer_state_.init_subjects(false);
        client_.connect("ws://mock/websocket", []() {}, []() {});
        api_ = std::make_unique<helix::HistoryCallCountingMoonrakerAPI>(client_, printer_state_);
        manager_ = std::make_unique<PrintHistoryManager>(api_.get(), &client_);
    }

    ~HistoryManagerTestFixture() {
        // Destroy managed objects first
        manager_.reset();
        api_.reset();
        client_.disconnect();

        // Drain pending callbacks
        helix::ui::UpdateQueue::instance().drain();

        // Shutdown queue
        helix::ui::update_queue_shutdown();

        // Reset static flag for next test
        queue_initialized = false;
    }

  protected:
    /// Drain the update queue repeatedly, giving deferred work that itself
    /// defers (invalidate -> fetch -> success defer) room to finish.
    void pump(int rounds = 20) {
        for (int i = 0; i < rounds; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

    /// Install `jobs` as a cache that is live and not stale.
    ///
    /// Drains first: the connection-staleness observer registered when the
    /// manager was constructed is queued with the socket down, and it stales
    /// any cache it finds when it runs. Then brings the socket up, so nothing
    /// stales the cache out from under the test.
    void install_live_cache(std::vector<PrintHistoryJob> jobs,
                            HistoryScope scope = HistoryScope::COMPLETE,
                            int requested = PrintHistoryManager::kCompleteJobLimit) {
        pump(3);
        set_connected();
        pump(3);
        PrintHistoryManagerTestAccess::set_loaded_jobs(*manager_, std::move(jobs), scope,
                                                       requested);
    }

    /// Put the printer state on a live socket. The staleness watcher stales
    /// the cache whenever the socket is down, which is not the state a printer
    /// announcing a finished job is in.
    void set_connected() {
        lv_subject_set_int(printer_state_.network_state().get_printer_connection_state_subject(),
                           static_cast<int>(ConnectionState::CONNECTED));
    }

    /// Let a debounced refetch come due: advances LVGL's clock past the quiet
    /// period, runs the timer, and drains what it posts.
    void pump_debounce() {
        // wait_ms advances LVGL's tick in slices bounded by real time, so one
        // call lands short of its nominal duration. Drive the tick past the
        // quiet period instead of trusting a single wait.
        const uint32_t deadline = lv_tick_get() + PrintHistoryManager::kInvalidationDebounceMs + 20;
        while (lv_tick_get() < deadline) {
            UITest::wait_ms(50);
        }
        pump();
    }

    /// A notify_filelist_changed frame shaped like Moonraker's.
    ///
    /// `source_root` mirrors the `source_item` Moonraker attaches to a move or
    /// a copy and leaves off everything else, so nullptr is a delete's shape.
    static nlohmann::json filelist_msg(const char* action, const char* path,
                                       const char* root = "gcodes",
                                       const char* source_root = nullptr) {
        nlohmann::json payload{{"action", action},
                               {"item", {{"root", root}, {"path", path}, {"size", 1234}}}};
        if (source_root != nullptr) {
            payload["source_item"] = nlohmann::json{{"root", source_root}, {"path", path}};
        }
        return nlohmann::json{{"jsonrpc", "2.0"},
                              {"method", "notify_filelist_changed"},
                              {"params", nlohmann::json::array({payload})}};
    }

    /// A frame carrying no `item` at all - not a shape Moonraker emits, and the
    /// one the filter has to fail safe on.
    static nlohmann::json filelist_msg_without_item(const char* action) {
        return nlohmann::json{
            {"jsonrpc", "2.0"},
            {"method", "notify_filelist_changed"},
            {"params", nlohmann::json::array({nlohmann::json{{"action", action}}})}};
    }

    /// Wait for async fetch to complete
    bool wait_for_loaded(int timeout_ms = 500) {
        for (int i = 0; i < timeout_ms / 10; ++i) {
            // Drain the update queue to process callbacks scheduled via queue_update
            helix::ui::UpdateQueue::instance().drain();

            if (manager_->is_loaded(HistoryScope::RECENT)) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    }

    MoonrakerClientMock client_;
    PrinterState printer_state_;
    std::unique_ptr<helix::HistoryCallCountingMoonrakerAPI> api_;
    std::unique_ptr<PrintHistoryManager> manager_;
};
bool HistoryManagerTestFixture::queue_initialized = false;

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "filename stats count each basename and take the newest job's identity",
                 "[history_manager][history][uuid]") {
    auto job = [](const char* filename, PrintJobStatus status, double start_time, const char* uuid,
                  size_t size) {
        PrintHistoryJob j;
        j.filename = filename;
        j.status = status;
        j.start_time = start_time;
        j.uuid = uuid;
        j.size_bytes = size;
        return j;
    };
    // The newest benchy job sits in the middle of the list.
    PrintHistoryManagerTestAccess::set_loaded_jobs(
        *manager_, {job("parts/benchy.gcode", PrintJobStatus::COMPLETED, 100.0, "u1", 111),
                    job("parts/benchy.gcode", PrintJobStatus::COMPLETED, 300.0, "u3", 333),
                    job("other/benchy.gcode", PrintJobStatus::CANCELLED, 200.0, "u2", 222),
                    job("cube.gcode", PrintJobStatus::COMPLETED, 400.0, "u4", 444),
                    job("cube.gcode", PrintJobStatus::ERROR, 500.0, "u5", 555)});

    const auto& stats = manager_->get_filename_stats();
    REQUIRE(stats.size() == 2);
    const PrintHistoryStats& benchy = stats.at("benchy.gcode");
    CHECK(benchy.success_count == 2);
    CHECK(benchy.failure_count == 1);
    CHECK(benchy.last_status == PrintJobStatus::COMPLETED);
    CHECK(benchy.uuid == "u3");
    CHECK(benchy.size_bytes == 333);
    const PrintHistoryStats& cube = stats.at("cube.gcode");
    CHECK(cube.success_count == 1);
    CHECK(cube.failure_count == 1);
    CHECK(cube.last_status == PrintJobStatus::ERROR);
}

// Observer Pattern Tests

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager skips observers removed during notification",
                 "[history_manager]") {
    // notify_observers() iterates a snapshot of the observer list and must
    // re-check each raw HistoryChangedCallback* against the live set before
    // calling through it. If an observer's backing object is destroyed during
    // the same dispatch pass (e.g. a PrintStatusWidget torn down on panel
    // teardown, whose destructor calls remove_observer()), the stale snapshot
    // would dereference a freed std::function pointer.
    std::atomic<int> victim_count{0};

    // The "victim" models that torn-down widget: it is removed mid-dispatch and
    // must NOT be invoked afterward (in production its memory is already freed).
    HistoryChangedCallback victim = [&victim_count]() { victim_count++; };

    // The "remover" is registered first so it runs before the victim in the
    // snapshot iteration; when it fires it removes the victim, exactly as
    // PrintStatusWidget::detach() removes its observer during teardown.
    HistoryChangedCallback remover = [this, &victim]() { manager_->remove_observer(&victim); };

    manager_->add_observer(&remover); // dispatched first
    manager_->add_observer(&victim);  // dispatched second — must be skipped

    manager_->fetch(HistoryScope::COMPLETE);
    REQUIRE(wait_for_loaded());

    REQUIRE(victim_count.load() == 0);
    // A loaded page is counted per file at once
    CHECK_FALSE(manager_->get_filename_stats().empty());
}

// Cache Invalidation Tests

// Moonraker sends notify_history_changed only when a job is added or history is cleared, so a
// deleted or moved file is learned from notify_filelist_changed.
TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "a filelist change that can orphan a gcode job refetches history",
                 "[history_manager][filelist][slow]") {
    struct Row {
        const char* name;
        std::vector<nlohmann::json> frames;
        int refetches;
    };
    const Row rows[] = {
        {"deleted", {filelist_msg("delete_file", "old_print.gcode")}, 1},
        {"moved within gcodes", {filelist_msg("move_file", "sub/moved.gcode")}, 1},
        // Uploads and scans fire constantly, and the other roots hold no job's file.
        {"cannot orphan a job",
         {filelist_msg("create_file", "fresh.gcode"), filelist_msg("modify_file", "fresh.gcode"),
          filelist_msg("create_dir", "sub"), filelist_msg("root_update", ""),
          filelist_msg("move_file", "timelapse_0001.jpg", "timelapse", "timelapse"),
          filelist_msg("delete_file", "frame_0001.jpg", "timelapse_frames"),
          filelist_msg("move_file", "printer-backup.cfg", "config", "config")},
         0},
        {"moved out of gcodes",
         {filelist_msg("move_file", "archived.gcode", "gcodes_backup", "gcodes")},
         1},
        {"moved into gcodes",
         {filelist_msg("move_file", "restored.gcode", "gcodes", "gcodes_backup")},
         1},
        {"payload names no root", {filelist_msg_without_item("delete_file")}, 1},
    };

    manager_->fetch(HistoryScope::COMPLETE);
    REQUIRE(wait_for_loaded());
    pump();
    for (const Row& row : rows) {
        INFO(row.name);
        const int before = api_->history_list_calls();
        for (const auto& frame : row.frames) {
            client_.dispatch_method_callback("notify_filelist_changed", frame);
        }
        pump_debounce();
        CHECK(api_->history_list_calls() == before + row.refetches);
        CHECK(manager_->is_loaded(HistoryScope::RECENT));
    }
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager re-fetches when a delete lands mid-flight",
                 "[history_manager][filelist]") {
    manager_->fetch(HistoryScope::COMPLETE);
    REQUIRE(wait_for_loaded());

    std::atomic<int> notified{0};
    HistoryChangedCallback callback = [&notified]() { notified++; };
    manager_->add_observer(&callback);

    // Deleting several files in a row: the first delete's refetch is still in
    // flight (real RTT) when the second delete's notification arrives.
    PrintHistoryManagerTestAccess::set_fetching(*manager_, true);
    client_.dispatch_method_callback("notify_filelist_changed",
                                     filelist_msg("delete_file", "second.gcode"));
    pump_debounce();
    // Nothing landed yet - the request was dropped by the in-flight guard.
    REQUIRE(notified.load() == 0);

    // The in-flight response arrives, describing the printer BEFORE the second
    // delete. Dropping the request outright would leave that stale list in
    // place until some later notification happened along.
    PrintHistoryManagerTestAccess::complete_fetch(*manager_, {});
    REQUIRE(notified.load() == 1);
    REQUIRE(manager_->get_jobs().empty());

    pump();

    // The queued re-issue ran and repopulated the cache.
    REQUIRE(notified.load() >= 2);
    REQUIRE_FALSE(manager_->get_jobs().empty());
}

// fetch() means the cached list is wrong; ensure_loaded() means populate it, by whoever. Panels
// ask together at startup, and a second whole-list request costs 10 s on a small board.
TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "ensure_loaded joins the load under way and fetch always asks again",
                 "[history_manager]") {
    std::atomic<int> notified{0};
    HistoryChangedCallback callback = [&notified]() { notified++; };
    manager_->add_observer(&callback);
    auto ensure_thrice = [this]() {
        for (int i = 0; i < 3; ++i) {
            manager_->ensure_loaded(HistoryScope::COMPLETE);
        }
    };

    manager_->ensure_loaded(HistoryScope::COMPLETE);
    REQUIRE(api_->history_list_calls() == 1);
    REQUIRE_FALSE(manager_->is_loaded(HistoryScope::RECENT));
    // The mock answered inline: the response is delivered but its handler has not run.
    ensure_thrice();
    REQUIRE(api_->history_list_calls() == 1);
    pump();
    REQUIRE(notified.load() == 1);
    REQUIRE(manager_->is_loaded(HistoryScope::RECENT));
    REQUIRE_FALSE(manager_->get_jobs().empty());

    ensure_thrice();
    pump();
    CHECK(api_->history_list_calls() == 1);
    CHECK(notified.load() == 1);

    // Still on the wire: its one response serves every caller.
    manager_->invalidate();
    PrintHistoryManagerTestAccess::set_fetching(*manager_, true);
    ensure_thrice();
    PrintHistoryManagerTestAccess::complete_fetch(*manager_, {});
    pump();
    CHECK(notified.load() == 2);
    CHECK(manager_->get_jobs().empty());
    CHECK(api_->history_list_calls() == 1);

    // A delivered response describes the printer before whatever made fetch() necessary.
    manager_->invalidate();
    manager_->ensure_loaded(HistoryScope::COMPLETE);
    manager_->fetch(HistoryScope::COMPLETE);
    CHECK(api_->history_list_calls() == 3);
    pump();
    CHECK(manager_->is_loaded(HistoryScope::RECENT));
    manager_->remove_observer(&callback);
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "the newest job offered is the newest whose file still exists",
                 "[history_manager][exists]") {
    auto job = [](const char* filename, bool exists) {
        PrintHistoryJob j;
        j.filename = filename;
        j.exists = exists;
        return j;
    };
    CHECK(manager_->get_newest_existing_job() == nullptr); // nothing loaded

    PrintHistoryManagerTestAccess::set_loaded_jobs(*manager_, {job("deleted.gcode", false)});
    CHECK(manager_->get_newest_existing_job() == nullptr);

    PrintHistoryManagerTestAccess::set_loaded_jobs(
        *manager_,
        {job("deleted.gcode", false), job("survivor.gcode", true), job("older.gcode", true)});
    const PrintHistoryJob* pick = manager_->get_newest_existing_job();
    REQUIRE(pick != nullptr);
    CHECK(pick->filename == "survivor.gcode");
}

// Changes made while the socket is down are never announced, so only a real drop stales the
// cache. A Klippy restart re-announces CONNECTED without one.
TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "a dropped connection stales the cache and keeps its jobs", "[history_manager]") {
    manager_->fetch(HistoryScope::COMPLETE);
    REQUIRE(wait_for_loaded());

    for (int i = 0; i < 3; ++i) {
        set_connected();
        pump();
    }
    REQUIRE(manager_->is_loaded(HistoryScope::RECENT));

    lv_subject_set_int(printer_state_.network_state().get_printer_connection_state_subject(),
                       static_cast<int>(ConnectionState::DISCONNECTED));
    pump();
    CHECK_FALSE(manager_->is_loaded(HistoryScope::RECENT));
    CHECK_FALSE(manager_->get_jobs().empty());
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager reloads through ensure_loaded after an invalidate",
                 "[history_manager]") {
    // The delivery flag is what lets ensure_loaded() ride a response whose bytes
    // have landed but whose handler has not run. Once that handler applies the
    // response, is_loaded_ is what answers callers and the flag has to be back
    // down: left raised, the next invalidate leaves ensure_loaded() joining a
    // delivery that is never coming, and the cache never repopulates.
    manager_->ensure_loaded(HistoryScope::COMPLETE);
    pump();
    REQUIRE(manager_->is_loaded(HistoryScope::RECENT));
    REQUIRE(api_->history_list_calls() == 1);

    manager_->invalidate();
    REQUIRE_FALSE(manager_->is_loaded(HistoryScope::RECENT));

    manager_->ensure_loaded(HistoryScope::COMPLETE);
    REQUIRE(api_->history_list_calls() == 2);

    pump();
    REQUIRE(manager_->is_loaded(HistoryScope::RECENT));
    REQUIRE_FALSE(manager_->get_jobs().empty());
}

namespace {

/// `count` jobs, newest first, `spacing_s` apart.
std::vector<PrintHistoryJob> page_of_jobs(int count, double spacing_s = 1.0,
                                          double newest = 10000.0) {
    std::vector<PrintHistoryJob> page;
    for (int i = 0; i < count; ++i) {
        PrintHistoryJob job;
        job.job_id = "job" + std::to_string(i);
        job.filename = "a.gcode";
        job.status = PrintJobStatus::COMPLETED;
        job.start_time = newest - i * spacing_s;
        page.push_back(job);
    }
    return page;
}

} // namespace

// Fidelity
// The cache is populated at two fidelities: a small slice at startup, the whole
// list once a consumer that aggregates over all of history asks. A consumer
// that cannot tell the two apart renders a boot-time slice as the complete
// record, so every query names the scope it is asking about.

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "A filled RECENT page does not answer COMPLETE, and escalates",
                 "[history_manager][fidelity]") {
    // A response that filled its page leaves an unknown number of older jobs
    // behind it, which is exactly the state a whole-list consumer must not read
    // as the complete record.
    install_live_cache(page_of_jobs(PrintHistoryManager::kRecentJobLimit), HistoryScope::RECENT,
                       PrintHistoryManager::kRecentJobLimit);

    REQUIRE(manager_->is_loaded(HistoryScope::RECENT));
    REQUIRE_FALSE(manager_->is_loaded(HistoryScope::COMPLETE));

    const int before = api_->history_list_calls();
    manager_->ensure_loaded(HistoryScope::COMPLETE);
    REQUIRE(api_->history_list_calls() == before + 1);
    REQUIRE(api_->history_last_limit() == PrintHistoryManager::kCompleteJobLimit);
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "A short RECENT response holds every job, so it answers COMPLETE",
                 "[history_manager][fidelity]") {
    // Moonraker fills a page up to the limit and stops, so a response shorter
    // than its limit is the whole history. A printer with a short history must
    // not pay a second request to learn that.
    install_live_cache(page_of_jobs(3), HistoryScope::RECENT, PrintHistoryManager::kRecentJobLimit);

    REQUIRE(manager_->is_loaded(HistoryScope::COMPLETE));

    const int before = api_->history_list_calls();
    manager_->ensure_loaded(HistoryScope::COMPLETE);
    REQUIRE(api_->history_list_calls() == before);
}

TEST_CASE_METHOD(HistoryManagerTestFixture, "A COMPLETE caller does not join a narrower load",
                 "[history_manager][fidelity]") {
    // A RECENT response cannot serve a whole-list caller, so joining it would
    // leave that caller reading a slice and never asking again.
    PrintHistoryManagerTestAccess::set_fetching(*manager_, true, HistoryScope::RECENT);
    const int during = api_->history_list_calls();

    manager_->ensure_loaded(HistoryScope::COMPLETE);
    // Blocked by the in-flight guard, so it lands as a queued re-issue rather
    // than a concurrent request.
    REQUIRE(api_->history_list_calls() == during);

    PrintHistoryManagerTestAccess::complete_fetch(*manager_, {}, HistoryScope::RECENT,
                                                  PrintHistoryManager::kRecentJobLimit);
    pump();
    REQUIRE(api_->history_last_limit() == PrintHistoryManager::kCompleteJobLimit);
}

TEST_CASE_METHOD(HistoryManagerTestFixture, "A queued re-issue keeps the widest scope asked for",
                 "[history_manager][fidelity]") {
    // One slot, but it carries a scope: a narrow invalidation arriving behind a
    // whole-list request must not be what the single re-issue asks for.
    PrintHistoryManagerTestAccess::set_fetching(*manager_, true);
    manager_->fetch(HistoryScope::COMPLETE);
    manager_->fetch(HistoryScope::RECENT);

    PrintHistoryManagerTestAccess::complete_fetch(*manager_, {}, HistoryScope::RECENT,
                                                  PrintHistoryManager::kRecentJobLimit);
    pump();

    REQUIRE(api_->history_last_limit() == PrintHistoryManager::kCompleteJobLimit);
}

// Weekly coverage
// PrintStatsWidget aggregates a seven-day window on every update, so a startup
// slice that stops short of it undercounts on a busy printer.

TEST_CASE_METHOD(HistoryManagerTestFixture, "A slice reaching past the window covers it",
                 "[history_manager][coverage]") {
    const double now = 1'000'000.0;
    const double week_ago = now - 7 * 24 * 3600;

    // Spread over a month, so the oldest cached job predates the window.
    const auto page = page_of_jobs(PrintHistoryManager::kRecentJobLimit, 12 * 3600, now);
    install_live_cache(page, HistoryScope::RECENT, PrintHistoryManager::kRecentJobLimit);

    REQUIRE(manager_->covers_since(week_ago));

    const int before = api_->history_list_calls();
    manager_->ensure_covers_since(week_ago);
    REQUIRE(api_->history_list_calls() == before);
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "A busy printer's slice stops short of the window and escalates",
                 "[history_manager][coverage]") {
    const double now = 1'000'000.0;
    const double week_ago = now - 7 * 24 * 3600;

    // Every cached job is from the last three days, so jobs from days 4-7 exist
    // on the printer and are not in the cache.
    const auto page = page_of_jobs(PrintHistoryManager::kRecentJobLimit, 3600, now);
    install_live_cache(page, HistoryScope::RECENT, PrintHistoryManager::kRecentJobLimit);

    REQUIRE_FALSE(manager_->covers_since(week_ago));

    const int before = api_->history_list_calls();
    manager_->ensure_covers_since(week_ago);
    REQUIRE(api_->history_list_calls() == before + 1);
    REQUIRE(api_->history_last_limit() == PrintHistoryManager::kCompleteJobLimit);
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "A whole-history load cut off by its limit covers only what it holds",
                 "[history_manager][coverage]") {
    const double now = 1'000'000.0;
    const double week_ago = now - 7 * 24 * 3600;

    // A COMPLETE load that came back full: the limit, not the printer, ended it,
    // so jobs older than the last one cached may exist. The limit is forced to
    // 3 here; the ESP32 caps the real one at 100.
    install_live_cache(page_of_jobs(3, 3600, now), HistoryScope::COMPLETE, 3);

    REQUIRE(manager_->is_loaded(HistoryScope::COMPLETE)); // no re-fetch loop
    CHECK_FALSE(manager_->covers_since(week_ago));
    CHECK(manager_->covers_since(now - 2 * 3600));
}

TEST_CASE_METHOD(HistoryManagerTestFixture, "A cold cache is covered by loading the slice",
                 "[history_manager][coverage]") {
    REQUIRE_FALSE(manager_->covers_since(0.0));

    manager_->ensure_covers_since(1'000'000.0);
    REQUIRE(api_->history_last_limit() == PrintHistoryManager::kRecentJobLimit);
}

// Notification payload
// notify_history_changed carries the complete job it announces, including the
// `exists` flag Moonraker recomputes against the file manager. Re-pulling the
// list to learn what the notification already said costs ~714KB of JSON and
// ~3.9MB of DOM per event.

namespace {

/// A notify_history_changed frame shaped like Moonraker's.
nlohmann::json history_msg(const char* action, const nlohmann::json& job) {
    return nlohmann::json{
        {"jsonrpc", "2.0"},
        {"method", "notify_history_changed"},
        {"params", nlohmann::json::array({nlohmann::json{{"action", action}, {"job", job}}})}};
}

nlohmann::json job_payload(const char* job_id, const char* filename, const char* status,
                           double start_time, bool exists) {
    return nlohmann::json{
        {"job_id", job_id},         {"filename", filename},        {"status", status},
        {"start_time", start_time}, {"end_time", start_time + 60}, {"print_duration", 60.0},
        {"total_duration", 60.0},   {"filament_used", 1234.0},     {"exists", exists}};
}

} // namespace

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "history notifications patch the cache without a refetch",
                 "[history_manager][patch][exists]") {
    PrintHistoryJob cached;
    cached.job_id = "000001";
    cached.filename = "part.gcode";
    cached.status = PrintJobStatus::IN_PROGRESS;
    cached.start_time = 5000.0;
    cached.exists = true;
    install_live_cache({cached});
    std::atomic<int> notified{0};
    HistoryChangedCallback callback = [&notified]() { notified++; };
    manager_->add_observer(&callback);
    const int before = api_->history_list_calls();
    auto announce = [this](const char* action, const nlohmann::json& job) {
        client_.dispatch_method_callback("notify_history_changed", history_msg(action, job));
        pump();
    };

    announce("added", job_payload("000002", "new.gcode", "in_progress", 9000.0, true));
    REQUIRE(manager_->get_jobs().size() == 2);
    CHECK(manager_->get_jobs()[0].job_id == "000002"); // newest first
    CHECK(manager_->get_jobs()[1].job_id == "000001");

    announce("finished", job_payload("000001", "part.gcode", "completed", 5000.0, true));
    REQUIRE(manager_->get_jobs().size() == 2);
    CHECK(manager_->get_jobs()[1].status == PrintJobStatus::COMPLETED);

    // Moonraker recomputes `exists`, which decides whether a reprint is offered.
    announce("finished", job_payload("000002", "new.gcode", "completed", 9000.0, false));
    CHECK_FALSE(manager_->get_jobs()[0].exists);
    REQUIRE(manager_->get_newest_existing_job() != nullptr);
    CHECK(manager_->get_newest_existing_job()->job_id == "000001");

    CHECK(api_->history_list_calls() == before);
    CHECK(notified.load() >= 3);
    manager_->remove_observer(&callback);
}

TEST_CASE_METHOD(HistoryManagerTestFixture, "A patch leaves the cache's fidelity alone",
                 "[history_manager][patch][fidelity]") {
    // One more job neither completes a truncated cache nor truncates a
    // complete one, so a whole-list consumer must not start reading a slice
    // as complete just because a print finished.
    const auto page = page_of_jobs(PrintHistoryManager::kRecentJobLimit);
    install_live_cache(page, HistoryScope::RECENT, PrintHistoryManager::kRecentJobLimit);
    REQUIRE_FALSE(manager_->is_loaded(HistoryScope::COMPLETE));

    client_.dispatch_method_callback(
        "notify_history_changed",
        history_msg("finished", job_payload("000099", "new.gcode", "completed", 99999.0, true)));
    pump();

    REQUIRE(manager_->get_jobs().size() == page.size() + 1);
    REQUIRE_FALSE(manager_->is_loaded(HistoryScope::COMPLETE));
}

TEST_CASE_METHOD(HistoryManagerTestFixture, "a history notification that cannot patch refetches",
                 "[history_manager][patch]") {
    // A cold cache cannot say which jobs precede the one announced.
    REQUIRE_FALSE(manager_->is_loaded(HistoryScope::RECENT));
    int before = api_->history_list_calls();
    client_.dispatch_method_callback(
        "notify_history_changed",
        history_msg("finished", job_payload("000001", "a.gcode", "completed", 5000.0, true)));
    pump_debounce();
    CHECK(api_->history_list_calls() > before);

    install_live_cache({});
    before = api_->history_list_calls();
    client_.dispatch_method_callback(
        "notify_history_changed",
        nlohmann::json{
            {"jsonrpc", "2.0"},
            {"method", "notify_history_changed"},
            {"params", nlohmann::json::array({nlohmann::json{{"action", "finished"}}})}});
    pump_debounce();
    CHECK(api_->history_list_calls() > before);
}

// Invalidation coalescing

TEST_CASE_METHOD(HistoryManagerTestFixture, "A burst of invalidations costs one request",
                 "[history_manager][filelist][debounce]") {
    // A klippy restart fires the config-backup move_file and the restart's own
    // history event together, and deleting several files walks the same path
    // once per file.
    manager_->ensure_loaded(HistoryScope::COMPLETE);
    pump();
    const int before = api_->history_list_calls();

    client_.dispatch_method_callback("notify_filelist_changed",
                                     filelist_msg("delete_file", "a.gcode"));
    client_.dispatch_method_callback("notify_filelist_changed",
                                     filelist_msg("delete_file", "b.gcode"));
    client_.dispatch_method_callback("notify_filelist_changed",
                                     filelist_msg("move_file", "c.gcode"));

    // The cache is stale from the moment the change is known, even though the
    // request that repairs it waits out the quiet period.
    pump(2);
    REQUIRE_FALSE(manager_->is_loaded(HistoryScope::RECENT));

    pump_debounce();
    REQUIRE(api_->history_list_calls() == before + 1);
}

TEST_CASE_METHOD(HistoryManagerTestFixture, "An invalidation refetches at the loaded scope",
                 "[history_manager][filelist][fidelity]") {
    // A refetch that dropped back to the startup slice would silently truncate
    // a cache a panel had escalated to the whole list.
    const auto page = page_of_jobs(PrintHistoryManager::kRecentJobLimit);
    install_live_cache(page, HistoryScope::RECENT, PrintHistoryManager::kRecentJobLimit);
    client_.dispatch_method_callback("notify_filelist_changed",
                                     filelist_msg("delete_file", "a.gcode"));
    pump_debounce();
    CHECK(api_->history_last_limit() == PrintHistoryManager::kRecentJobLimit);

    install_live_cache(page, HistoryScope::COMPLETE, PrintHistoryManager::kCompleteJobLimit);
    client_.dispatch_method_callback("notify_filelist_changed",
                                     filelist_msg("delete_file", "b.gcode"));
    pump_debounce();
    CHECK(api_->history_last_limit() == PrintHistoryManager::kCompleteJobLimit);
}

// A job printed from a rewritten copy is presented as the original's print

namespace {
PrintHistoryJob history_job(const std::string& filename, double start_time) {
    PrintHistoryJob job;
    job.job_id = std::to_string(static_cast<int>(start_time));
    job.filename = filename;
    job.start_time = start_time;
    job.exists = false; // the rewrite's file is deleted when the print ends
    job.modified = 1.0;
    ThumbnailInfo thumb;
    thumb.relative_path = ".thumbs/.helix_temp/modified_1_benchy-300x300.png";
    thumb.width = 300;
    thumb.height = 300;
    job.thumbnails.push_back(thumb);
    return job;
}

FileMetadata original_metadata(double modified) {
    FileMetadata meta;
    meta.modified = modified;
    ThumbnailInfo thumb;
    thumb.relative_path = ".thumbs/benchy-300x300.png";
    thumb.width = 300;
    thumb.height = 300;
    meta.thumbnails.push_back(thumb);
    return meta;
}
} // namespace

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager: a rewritten job shows the original's name and thumbnail",
                 "[history_manager][reprint]") {
    auto& table = api_->metadata_table();
    table.table["parts/benchy.gcode"] = original_metadata(42.0);
    int notified = 0;
    helix::HistoryChangedCallback cb = [&notified]() { ++notified; };
    manager_->add_observer(&cb);

    install_live_cache(
        {history_job(helix::gcode::make_rewritten_gcode_path("parts/benchy.gcode"), 200.0),
         history_job("older.gcode", 100.0)});
    pump();

    const PrintHistoryJob& job = manager_->get_jobs().front();
    CHECK(job.filename == "parts/benchy.gcode");
    CHECK(job.exists);
    CHECK(job.modified == 42.0);
    // Joined against the original's directory, never the staging one.
    CHECK(helix::select_and_resolve_thumbnail(job.thumbnails, helix::gcode_dir_of(job.filename), 0,
                                              0) == "parts/.thumbs/benchy-300x300.png");
    CHECK(manager_->get_newest_existing_job() == &job);
    CHECK(manager_->get_filename_stats().count("benchy.gcode") == 1);
    CHECK(notified >= 1);
    // The plain job is left as the printer reported it, and costs no request.
    CHECK(manager_->get_jobs().back().filename == "older.gcode");
    CHECK(table.calls == 1);

    manager_->remove_observer(&cb);
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager: a rewritten job whose original is gone shows no thumbnail",
                 "[history_manager][reprint]") {
    auto& table = api_->metadata_table();
    const std::string staged = ".helix_print/full/parts/gone.gcode";

    install_live_cache({history_job(staged, 300.0), history_job(staged, 200.0)});
    pump();

    for (const auto& job : manager_->get_jobs()) {
        CHECK(job.filename == "parts/gone.gcode");
        CHECK_FALSE(job.exists);
        CHECK(job.thumbnails.empty());
    }
    CHECK(manager_->get_newest_existing_job() == nullptr);

    // One request per original, however many jobs name it or how often the
    // list is redelivered without an invalidation.
    PrintHistoryManagerTestAccess::set_loaded_jobs(*manager_, {history_job(staged, 300.0)});
    pump();
    CHECK(table.calls == 1);
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager: a notified rewritten job is the original's print too",
                 "[history_manager][reprint]") {
    api_->metadata_table().table["parts/benchy.gcode"] = original_metadata(42.0);
    install_live_cache({});

    const std::string staged = helix::gcode::make_rewritten_gcode_path("parts/benchy.gcode");
    client_.dispatch_method_callback(
        "notify_history_changed",
        history_msg("finished", job_payload("000009", staged.c_str(), "completed", 900.0, false)));
    pump();

    REQUIRE(manager_->get_jobs().size() == 1);
    const PrintHistoryJob& job = manager_->get_jobs().front();
    CHECK(job.filename == "parts/benchy.gcode");
    CHECK(job.exists);
    REQUIRE(job.thumbnails.size() == 1);
    CHECK(job.thumbnails[0].relative_path == ".thumbs/benchy-300x300.png");
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager: a direct print of the original keeps its own record",
                 "[history_manager][reprint]") {
    // The original's metadata request fails (mid-scan, timeout): only the job
    // adopted from a rewrite may take that answer.
    PrintHistoryJob direct = history_job("parts/benchy.gcode", 100.0);
    direct.exists = true;
    direct.modified = 7.0;
    install_live_cache(
        {history_job(helix::gcode::make_rewritten_gcode_path("parts/benchy.gcode"), 200.0),
         direct});
    pump();

    const PrintHistoryJob& kept = manager_->get_jobs().back();
    CHECK(kept.filename == "parts/benchy.gcode");
    CHECK(kept.exists);
    CHECK(kept.modified == 7.0);
    CHECK(kept.thumbnails.size() == 1);
    CHECK_FALSE(manager_->get_jobs().front().exists);
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager: a bare-filename rewrite is not adopted",
                 "[history_manager][reprint]") {
    auto& table = api_->metadata_table();
    // A same-named root file exists; it may not be the one that printed.
    table.table["benchy.gcode"] = original_metadata(42.0);

    install_live_cache({history_job(".helix_temp/modified_1748_benchy.gcode", 300.0),
                        history_job(".helix_print/benchy.gcode", 200.0)});
    pump();

    for (const auto& job : manager_->get_jobs()) {
        CHECK(helix::gcode::is_rewritten_gcode_path(job.filename));
        CHECK_FALSE(job.from_rewrite);
        CHECK_FALSE(job.exists);
        CHECK(job.thumbnails.empty());
    }
    CHECK(manager_->get_newest_existing_job() == nullptr);
    CHECK(table.calls == 0);
}

TEST_CASE_METHOD(HistoryManagerTestFixture,
                 "PrintHistoryManager: an answer asked for before an invalidation is dropped",
                 "[history_manager][reprint]") {
    auto& table = api_->metadata_table();
    table.hold = true;
    const std::string staged = helix::gcode::make_rewritten_gcode_path("parts/benchy.gcode");

    install_live_cache({history_job(staged, 200.0)}); // asks: original missing (held)
    manager_->invalidate();
    table.table["parts/benchy.gcode"] = original_metadata(42.0);
    PrintHistoryManagerTestAccess::set_loaded_jobs(*manager_, {history_job(staged, 200.0)});
    REQUIRE(table.calls == 2); // the cleared cache asks again

    table.release(1); // the fresh answer: found
    pump();
    CHECK(manager_->get_jobs().front().exists);
    table.release(0); // the stale one, answered from before the invalidation
    pump();
    CHECK(manager_->get_jobs().front().exists);
}

TEST_CASE_METHOD(
    HistoryManagerTestFixture,
    "PrintHistoryManager: a plate staged from an archive records the archive and plate",
    "[history_manager][reprint][three_mf]") {
    // The printer keeps no metadata for the archive; its listing still has it.
    FileInfo archive;
    archive.filename = "Door.gcode.3mf";
    archive.modified = 9.0;
    api_->metadata_table().directories["parts"] = {archive};
    const std::string staged = helix::gcode::make_extracted_plate_path("parts/Door.gcode.3mf", 9);

    install_live_cache({history_job(staged, 300.0)});
    pump();

    const PrintHistoryJob& job = manager_->get_jobs().front();
    CHECK(job.filename == "parts/Door.gcode.3mf");
    CHECK(job.archive_plate == 9);
    CHECK(job.from_rewrite);
    CHECK(job.exists);

    SECTION("gone from the listing too: missing") {
        api_->metadata_table().directories["parts"] = {};
        manager_->invalidate();
        PrintHistoryManagerTestAccess::set_loaded_jobs(*manager_, {history_job(staged, 300.0)});
        pump();
        CHECK_FALSE(manager_->get_jobs().front().exists);
    }
}
