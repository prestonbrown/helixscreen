// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_select_history.h"
#include "ui_print_select_path_navigator.h"

#include "../lvgl_test_fixture.h"
#include "display_settings_manager.h"
#include "lvgl.h"
#include "moonraker_types.h"
#include "print_file_data.h"
#include "print_history_data.h"
#include "print_select_button_view.h"
#include "translation_loader.h"
#include "usb_backend.h"

#include <atomic>
#include <optional>
#include <string>
#include <thread>

#include "../catch_amalgamated.hpp"

using helix::ui::compute_print_select_button_view;
using helix::ui::PrintSelectButtonInputs;
using helix::ui::PrintSelectButtonMode;
using helix::ui::PrintSelectHistoryIntegration;
using helix::ui::PrintSelectPathNavigator;

namespace {

/// Build a cached entry as it would look after a successful fetch.
PrintFileData make_cached_entry(const std::string& filename, size_t size,
                                const std::string& thumbnail_path) {
    PrintFileData f;
    f.filename = filename;
    f.file_size_bytes = size;
    f.thumbnail_path = thumbnail_path;
    f.metadata_fetched = true;
    return f;
}

} // namespace

TEST_CASE("Activation keeps a URL-only entry's state through the merge without local copies",
          "[print_select][merge][retry]") {
    std::vector<PrintFileData> previous(1);
    previous[0] = make_cached_entry("print.gcode", 1024, "");
    previous[0].original_thumbnail_url = ".thumbs/print-300x300.png";
    previous[0].modified_timestamp = 77;

    std::vector<PrintFileData> fresh(1);
    fresh[0].filename = "print.gcode";
    fresh[0].file_size_bytes = 1024;
    fresh[0].modified_timestamp = 77;

    helix::carry_forward_print_file_metadata(fresh, previous, /*retry=*/true,
                                             /*keeps_local_copies=*/false);
    CHECK(fresh[0].metadata_fetched);
    CHECK(fresh[0].original_thumbnail_url == ".thumbs/print-300x300.png");
}

namespace {

PrintFileData make_file(const std::string& name) {
    PrintFileData f;
    f.filename = name;
    f.is_dir = false;
    return f;
}

PrintFileData make_dir(const std::string& name) {
    PrintFileData f;
    f.filename = name;
    f.is_dir = true;
    return f;
}

} // namespace

// The listing arrives sorted folders first, then newest first.
TEST_CASE("the file cap drops the oldest files and never a folder", "[print_select][cap]") {
    struct Row {
        const char* name;
        std::vector<PrintFileData> files;
        size_t cap;
        std::vector<std::string> kept;
    };
    const Row rows[] = {
        {"at the limit", {make_file("a"), make_file("b")}, 2, {"a", "b"}},
        {"over it", {make_file("new"), make_file("mid"), make_file("old")}, 2, {"new", "mid"}},
        {"folders past the cap",
         {make_dir(".."), make_dir("sub"), make_file("new"), make_file("old")},
         1,
         {"..", "sub", "new"}},
        {"cap of zero", {make_dir(".."), make_file("a"), make_file("b")}, 0, {".."}},
        {"only folders", {make_dir(".."), make_dir("a")}, 0, {"..", "a"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::vector<PrintFileData> files = row.files;
        CHECK(cap_print_file_list_to_newest(files, row.cap) ==
              (row.kept.size() < row.files.size()));
        std::vector<std::string> names;
        for (const auto& f : files) {
            names.push_back(f.filename);
        }
        CHECK(names == row.kept);
    }
}

namespace {
std::vector<PrintFileData> listing(const std::vector<std::string>& names) {
    std::vector<PrintFileData> files;
    for (const auto& n : names) {
        PrintFileData f;
        f.filename = n;
        f.file_size_bytes = 1024;
        f.modified_timestamp = 1000;
        files.push_back(f);
    }
    return files;
}

std::vector<std::pair<std::string, time_t>> snapshot(const std::vector<PrintFileData>& files) {
    std::vector<std::pair<std::string, time_t>> s;
    for (const auto& f : files)
        s.emplace_back(f.filename, f.modified_timestamp);
    return s;
}
} // namespace

TEST_CASE("A name listed twice never yields a blank entry, poll after poll",
          "[print_select][merge]") {
    const std::vector<std::string> names = {"a.gcode", "b.gcode", "a.gcode", "a.gcode"};
    std::vector<PrintFileData> current = listing(names);
    for (auto& f : current) {
        f.metadata_fetched = true;
        f.thumbnail_path = "/thumbs/" + f.filename + ".bin";
    }

    for (int poll = 0; poll < 3; poll++) {
        CAPTURE(poll);
        const auto before = snapshot(current);
        std::vector<PrintFileData> fresh = listing(names);
        helix::carry_forward_print_file_metadata(fresh, current, false, true);
        current = std::move(fresh);

        for (size_t i = 0; i < names.size(); i++) {
            CAPTURE(i);
            CHECK(current[i].filename == names[i]);
        }
        // The panel's change check compares exactly this, so a repeat poll of an
        // unchanged listing must not look changed.
        CHECK(snapshot(current) == before);
        // The first of each name keeps its cache; a repeat fetches fresh.
        CHECK(current[0].thumbnail_path == "/thumbs/a.gcode.bin");
        CHECK(current[1].thumbnail_path == "/thumbs/b.gcode.bin");
        for (auto& f : current) {
            f.metadata_fetched = true;
            f.thumbnail_path = "/thumbs/" + f.filename + ".bin";
        }
    }
}

// Pure decision behind the file detail view's Print button. The panel wiring is covered in
// test_print_start_controller_no_detail.cpp.

TEST_CASE("button view: the mode and reason for each way the printer can be held",
          "[print_select][button_view][job_queue][file_check]") {
    constexpr auto kPrint = PrintSelectButtonMode::Print;
    constexpr auto kQueue = PrintSelectButtonMode::Queue;
    constexpr const char* kBusy = "Printing: start after this job";
    constexpr const char* kAdding = "Adding to queue";
    struct Row {
        const char* name;
        bool busy, queue, analyzing, checking, committed, adding;
        PrintSelectButtonMode mode;
        const char* reason; // empty: the button is usable
    };
    const Row rows[] = {
        {"idle", false, false, false, false, false, false, kPrint, ""},
        {"held, with job_queue", true, true, false, false, false, false, kQueue, ""},
        {"held, no job_queue", true, false, false, false, false, false, kPrint, kBusy},
        {"analysis ends queue mode, busy wins", true, true, true, false, false, false, kPrint,
         kBusy},
        {"analysis on an idle printer", false, false, true, false, false, false, kPrint,
         "Analyzing data..."},
        {"file check holds Print", false, false, false, true, false, false, kPrint,
         "Checking file…"},
        {"file check never holds a queue add", true, true, false, true, false, false, kQueue, ""},
        // This app's own preparing job holds nothing to queue behind.
        {"start committed, unconfirmed", false, true, false, false, true, false, kPrint, kBusy},
        {"queue add in flight", true, true, false, false, false, true, kQueue, kAdding},
        // An actionable button here would print the very file being queued.
        {"print ended mid-add", false, false, false, false, false, true, kQueue, kAdding},
        {"add in flight outranks busy", true, false, false, false, false, true, kQueue, kAdding},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        PrintSelectButtonInputs in;
        in.machine_busy = row.busy;
        in.job_queue_available = row.queue;
        in.macro_analysis_running = row.analyzing;
        in.file_check_pending = row.checking;
        in.print_start_committed = row.committed;
        in.queue_add_in_flight = row.adding;
        const auto v = compute_print_select_button_view(in);
        CHECK(v.mode == row.mode);
        const std::string reason = v.blocked_reason;
        CHECK(reason.empty() == (row.reason[0] == '\0'));
        CHECK(reason.find(row.reason) == 0);
    }
}

TEST_CASE("[PathNavigator] walks down and up the folders") {
    PrintSelectPathNavigator nav;
    auto at = [&nav](const std::string& path) {
        CHECK(nav.current_path() == path);
        CHECK(nav.is_at_root() == path.empty());
    };
    at("");
    nav.navigate_to("a");
    at("a");
    nav.navigate_to("b");
    at("a/b");
    nav.navigate_up();
    at("a");
    nav.navigate_up();
    at("");
    nav.navigate_up();
    at("");
    nav.navigate_to("a");
    nav.navigate_to("b");
    nav.reset();
    at("");
}

using ::PrintHistoryStats;

/**
 * @brief Create a file entry for testing
 */
static PrintFileData make_file(const std::string& name, size_t size = 1000,
                               const std::string& uuid = "") {
    PrintFileData file;
    file.filename = name;
    file.file_size_bytes = size;
    file.uuid = uuid;
    file.is_dir = false;
    file.history_status = FileHistoryStatus::NEVER_PRINTED;
    file.success_count = 0;
    return file;
}

/**
 * @brief Create history stats for testing
 */
static PrintHistoryStats make_stats(PrintJobStatus status, int success = 0, int failure = 0,
                                    const std::string& uuid = "", size_t size = 0) {
    PrintHistoryStats stats;
    stats.last_status = status;
    stats.success_count = success;
    stats.failure_count = failure;
    stats.uuid = uuid;
    stats.size_bytes = size;
    return stats;
}

TEST_CASE("[HistoryIntegration] each file takes its status from its stats",
          "[HistoryIntegration]") {
    struct Row {
        const char* name;
        bool is_dir;
        size_t size;
        const char* uuid;
        std::optional<PrintHistoryStats> stats;
        const char* printing;
        FileHistoryStatus expected;
        int successes;
    };
    using Job = PrintJobStatus;
    using File = FileHistoryStatus;
    const Row rows[] = {
        {"no history", false, 1000, "", std::nullopt, "", File::NEVER_PRINTED, 0},
        {"printing now beats history", false, 1000, "", make_stats(Job::COMPLETED, 5), "f.gcode",
         File::CURRENTLY_PRINTING, -1},
        {"completed", false, 1000, "", make_stats(Job::COMPLETED, 3, 1), "", File::COMPLETED, 3},
        {"failed", false, 1000, "", make_stats(Job::ERROR, 0, 2), "", File::FAILED, -1},
        {"canceled", false, 1000, "", make_stats(Job::CANCELLED, 1), "", File::CANCELLED, -1},
        {"uuid match", false, 1000, "abc123", make_stats(Job::COMPLETED, 2, 0, "abc123"), "",
         File::COMPLETED, 2},
        {"size match", false, 12345, "", make_stats(Job::COMPLETED, 1, 0, "", 12345), "",
         File::COMPLETED, 1},
        {"folders are skipped", true, 0, "", make_stats(Job::COMPLETED, 5), "", File::NEVER_PRINTED,
         0},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        std::vector<PrintFileData> files = {make_file("f.gcode", row.size, row.uuid)};
        files[0].is_dir = row.is_dir;
        std::unordered_map<std::string, PrintHistoryStats> stats_map;
        if (row.stats) {
            stats_map["f.gcode"] = *row.stats;
        }
        PrintSelectHistoryIntegration::merge_history_into_files(files, stats_map, row.printing);
        CHECK(files[0].history_status == row.expected);
        if (row.successes >= 0) {
            CHECK(files[0].success_count == row.successes);
        }
    }
    CHECK(PrintSelectHistoryIntegration::extract_basename("deep/nested/model.gcode") ==
          "model.gcode");
    CHECK(PrintSelectHistoryIntegration::extract_basename("model_v2.gcode") == "model_v2.gcode");
}

// The file provider builds entries on the WebSocket thread while the language
// and time format change on the main thread: under TSan this reports any
// setting, subject or translation state the factory reads.
TEST_CASE_METHOD(LVGLTestFixture,
                 "from_moonraker_file on a background thread races no settings change",
                 "[print_file_data][threading]") {
    auto& display = helix::DisplaySettingsManager::instance();
    const helix::TimeFormat saved_format = display.get_time_format();
    helix::ui::ensure_translation_loaded("de");
    FileInfo file;
    file.filename = "benchy.gcode";
    file.size = 1024;
    file.modified = 1733063400.0;

    std::atomic<bool> done{false};
    std::atomic<int> complete{0};
    std::thread worker([&]() {
        for (int i = 0; i < 400; ++i) {
            const PrintFileData data = PrintFileData::from_moonraker_file(file, "");
            complete += data.size_str == "1.0 KB" && data.modified_timestamp == 1733063400;
        }
        done = true;
    });
    for (int i = 0; !done; ++i) {
        lv_translation_set_language(i % 2 ? "de" : helix::ui::kIdentityLocale);
        display.set_time_format(i % 2 ? helix::TimeFormat::HOUR_24 : helix::TimeFormat::HOUR_12);
    }
    worker.join();
    lv_translation_set_language(helix::ui::kIdentityLocale);
    display.set_time_format(saved_format);
    REQUIRE(complete == 400);
}
