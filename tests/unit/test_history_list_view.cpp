// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_history_list_view.h"
#include "ui_nav_manager.h"
#include "ui_overlay_timelapse_videos.h"
#include "ui_panel_history_list.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/history_list_panel_test_access.h"
#include "../ui_test_utils.h"
#include "core/data_root_resolver.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_format.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "locale_formats.h"
#include "lvgl.h"
#include "moonraker_types.h"
#include "print_history_data.h"
#include "region_defaults.h"
#include "thumbnail_cache.h"
#include "timelapse_state.h"
#include "translation_loader.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::display_format::format_modified_date;

// Container-replacement coverage for the #1396 fix as it applies to
// HistoryListView. The mechanism and the reasoning are the twin of
// test_spoolman_list_view.cpp's hot-reload cases; they exist per class because
// the pool members are per class — a fix that lands in one view and not
// another reverts green here.

static std::vector<PrintHistoryJob> make_test_jobs(int count) {
    std::vector<PrintHistoryJob> jobs;
    jobs.reserve(count);
    for (int i = 0; i < count; i++) {
        PrintHistoryJob job;
        job.job_id = "job-" + std::to_string(i);
        job.filename = "part_" + std::to_string(i) + ".gcode";
        job.status = PrintJobStatus::COMPLETED;
        job.print_duration = 600.0 + i;
        job.exists = true;
        jobs.push_back(job);
    }
    return jobs;
}

static lv_obj_t* make_scroll_container(lv_obj_t* screen) {
    lv_obj_t* container = lv_obj_create(screen);
    lv_obj_set_size(container, 400, 600);
    lv_obj_set_scrollable(container, true);
    lv_obj_set_flex_flow(container, LV_FLEX_FLOW_COLUMN);
    return container;
}

TEST_CASE_METHOD(LVGLUITestFixture, "HistoryListView - container deletion drops the cached pool",
                 "[history_list_view][ui_integration][hot-reload]") {
    HistoryListView view;
    lv_obj_t* container_a = make_scroll_container(test_screen());
    view.setup(container_a, nullptr, [](size_t) {});

    view.populate(make_test_jobs(10));
    process_lvgl(50);
    REQUIRE(view.is_initialized() == true);
    REQUIRE(lv_obj_get_child_count(container_a) > 0); // rows + spacers

    // PanelBase::rebuild() deletes the tree while the owning panel survives.
    lv_obj_delete(container_a);

    REQUIRE(view.is_initialized() == false);
    REQUIRE(view.container() == nullptr);

    lv_obj_t* container_b = make_scroll_container(test_screen());
    view.setup(container_b, nullptr, [](size_t) {});
    view.populate(make_test_jobs(10));
    process_lvgl(50);
    REQUIRE(view.is_initialized() == true);
    REQUIRE(lv_obj_get_child_count(container_b) > 0);
}

namespace {

// LVGL has no pack-unregister API, so the language goes back to the identity
// locale, whose lookups return the tag itself.
struct ScopedGerman {
    ScopedGerman() {
        helix::ui::ensure_translation_loaded("de");
        lv_translation_set_language("de");
    }
    ~ScopedGerman() {
        lv_translation_set_language(helix::ui::kIdentityLocale);
    }
    ScopedGerman(const ScopedGerman&) = delete;
    ScopedGerman& operator=(const ScopedGerman&) = delete;
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "History rows and detail follow the UI language and settings",
                 "[history_list_view][history][translation][filament_chip]") {
    auto& display = helix::DisplaySettingsManager::instance();
    struct Restore {
        helix::TimeFormat time = helix::DisplaySettingsManager::instance().get_time_format();
        std::optional<helix::DateFormat> order = helix::saved_date_format();
        ~Restore() {
            helix::locale::locale_set_language("en");
            helix::DisplaySettingsManager::instance().set_time_format(time);
            helix::set_saved_date_format(order);
        }
    } restore;
    helix::set_saved_date_format(std::nullopt);
    helix::locale::locale_set_language("en");
    display.set_time_format(helix::TimeFormat::HOUR_12);
    std::vector<PrintHistoryJob> jobs = make_test_jobs(3);
    jobs[0].start_time = 1733063400.0;
    const std::string english_12h = format_modified_date(1733063400);

    ScopedGerman german;
    REQUIRE(std::string(lv_tr("Completed")) != "Completed"); // the pack loaded
    REQUIRE(std::string(lv_tr("Failed")) != "Failed");
    REQUIRE(std::string(lv_tr("Unknown")) != "Unknown");
    helix::locale::locale_set_language("de");
    display.set_time_format(helix::TimeFormat::HOUR_24);

    auto row_text = [](lv_obj_t* container, const char* name) {
        lv_obj_t* label = lv_obj_find_by_name(container, name);
        REQUIRE(label != nullptr);
        return std::string(lv_label_get_text(label));
    };
    HistoryListView view;
    lv_obj_t* container = make_scroll_container(test_screen());
    view.setup(container, nullptr, [](size_t) {});
    view.populate(jobs);
    process_lvgl(50);

    // Jobs are parsed off the main thread and carry no date text: the row
    // formats start_time in the settings live when it is drawn.
    CHECK(row_text(container, "row_date") == format_modified_date(1733063400));
    CHECK(row_text(container, "row_date") != english_12h);
    CHECK(row_text(container, "row_status") == lv_tr("Completed"));
    // The test jobs carry no filament type.
    CHECK(row_text(container, "row_filament") == lv_tr("Unknown"));

    // Per-tool types as a slicer writes them: a repeat, an empty tool, a trailing ';'.
    PrintHistoryJob job = jobs.front();
    job.status = PrintJobStatus::ERROR;
    job.filament_type = "ABS;ABS;;PETG;";
    HistoryListView tools_view;
    lv_obj_t* tools = make_scroll_container(test_screen());
    tools_view.setup(tools, nullptr, [](size_t) {});
    tools_view.populate({job});
    process_lvgl(50);
    CHECK(row_text(tools, "row_filament") == "ABS, PETG");

    HistoryListPanel panel;
    panel.init_subjects();
    auto subject_text = [](const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return std::string(lv_subject_get_string(subject));
    };
    HistoryListPanelTestAccess::update_detail_subjects(panel, job);
    CHECK(subject_text("history_detail_status") == lv_tr("Failed"));
    CHECK(subject_text("history_detail_filament_type") == "ABS, PETG");

    // Only separators: no material is named.
    job.filament_type = ";;";
    HistoryListPanelTestAccess::update_detail_subjects(panel, job);
    CHECK(subject_text("history_detail_filament_type") == lv_tr("Unknown"));
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "HistoryListPanel - the detail start and end split into date and time",
                 "[history]") {
    HistoryListPanel panel;
    panel.init_subjects();

    const time_t start = 1740700200;
    const time_t end = start + 4 * 3600;
    PrintHistoryJob job;
    job.filename = "benchy.gcode";
    job.status = PrintJobStatus::COMPLETED;
    job.start_time = static_cast<double>(start);
    job.end_time = static_cast<double>(end);
    helix::ui::HistoryListPanelTestAccess::update_detail_subjects(panel, job);

    auto subject_text = [](const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return std::string(lv_subject_get_string(subject));
    };
    // The two halves together read as the one-line modified date.
    CHECK(subject_text("history_detail_start_date") + " " +
              subject_text("history_detail_start_time") ==
          format_modified_date(start));
    CHECK(subject_text("history_detail_end_date") + " " + subject_text("history_detail_end_time") ==
          format_modified_date(end));

    // Moonraker leaves end_time 0 on a job still running.
    job.end_time = 0;
    helix::ui::HistoryListPanelTestAccess::update_detail_subjects(panel, job);
    CHECK(subject_text("history_detail_end_date") == "-");
    CHECK(subject_text("history_detail_end_time").empty());
}

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "HistoryListPanel - the detail thumbnail is the covering size, from the gcodes root",
    "[history][subdir]") {
    const bool in_subdir = GENERATE(false, true);
    PrintHistoryJob job;
    job.filename = in_subdir ? "sub/dir/DetailThumbProbe.gcode" : "DetailThumbProbe.gcode";
    job.status = PrintJobStatus::COMPLETED;
    // The smallest thumbnail covering the image box as laid out is fetched,
    // not the largest and not the icon.
    job.thumbnails = {{".thumbs/DetailThumbProbe-32x32.png", 32, 32},
                      {".thumbs/DetailThumbProbe-2000x2000.png", 2000, 2000},
                      {".thumbs/DetailThumbProbe.png", 600, 600}};
    const std::string key =
        in_subdir ? "sub/dir/.thumbs/DetailThumbProbe.png" : ".thumbs/DetailThumbProbe.png";

    // A cached PNG under exactly one key: the overlay shows it only when it
    // asks for that key.
    auto& cache = get_thumbnail_cache();
    std::filesystem::remove(cache.get_cache_path(".thumbs/DetailThumbProbe.png"));
    std::filesystem::remove(cache.get_cache_path("sub/dir/.thumbs/DetailThumbProbe.png"));
    const std::string planted = cache.get_cache_path(key);
    std::filesystem::copy_file(helix::asset_path("assets/images/folder.png"), planted,
                               std::filesystem::copy_options::overwrite_existing);
    const std::string expected = cache.get_if_cached(key);
    REQUIRE_FALSE(expected.empty());

    {
        HistoryListPanel panel;
        panel.init_subjects();
        // Then reopened on a job with no preview: the fallback replaces the last image.
        for (const bool with_thumbnail : {true, false}) {
            if (!with_thumbnail) {
                job.thumbnails.clear();
            }
            helix::ui::HistoryListPanelTestAccess::show_detail_overlay(panel, test_screen(), job);
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(10);
            helix::ui::UpdateQueue::instance().drain();

            lv_obj_t* image = lv_obj_find_by_name(test_screen(), "thumbnail_image");
            lv_obj_t* fallback = lv_obj_find_by_name(test_screen(), "thumbnail_fallback");
            REQUIRE((image && fallback));
            CHECK(lv_obj_is_hidden(image) != with_thumbnail);
            CHECK(lv_obj_is_hidden(fallback) == with_thumbnail);
            if (with_thumbnail) {
                const void* src = lv_image_get_src(image);
                REQUIRE(src != nullptr);
                REQUIRE(std::string(static_cast<const char*>(src)) == expected);
            }

            NavigationManager::instance().go_back();
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(10);
        }
    }
    std::filesystem::remove(planted);
}

using helix::count_trend_buckets;

// Moonraker leaves end_time null, parsed as 0, on interrupted and in_progress
// rows; the trend chart places those by start_time (prestonbrown/helixscreen#1713).

namespace {

constexpr double kNow = 1'800'000'000.0;
constexpr double kDay = 86400.0;

PrintHistoryJob job_at(double start_time, double end_time) {
    PrintHistoryJob job;
    job.start_time = start_time;
    job.end_time = end_time;
    return job;
}

} // namespace

TEST_CASE("count_trend_buckets places one job by its end_time, else its start_time",
          "[history][dashboard][trend]") {
    const struct {
        const char* what;
        PrintHistoryJob job;
        bool all_time;
        std::vector<int> counts;
    } cases[] = {
        {"end_time 0: by start", job_at(kNow - 3600.0, 0.0), false, {0, 0, 0, 0, 0, 0, 1}},
        {"finished: by end",
         job_at(kNow - 2.5 * kDay, kNow - 1.5 * kDay),
         false,
         {0, 0, 0, 0, 0, 1, 0}},
        {"no timestamps: uncounted", job_at(0.0, 0.0), true, std::vector<int>(7, 0)},
        {"older than a fixed window: dropped", job_at(kNow - 8 * kDay, kNow - 7.5 * kDay), false,
         std::vector<int>(7, 0)},
    };
    for (const auto& c : cases) {
        INFO(c.what);
        CHECK(count_trend_buckets({c.job}, kNow, 7, kDay, c.all_time) == c.counts);
    }
}

TEST_CASE("count_trend_buckets: all time spans from the oldest job and keeps it",
          "[history][dashboard][trend]") {
    // The oldest job is an interrupted one, so only its start_time says how far
    // back the span reaches.
    const std::vector<PrintHistoryJob> jobs = {
        job_at(kNow - 120 * kDay, 0.0),
        job_at(kNow - 66 * kDay, kNow - 65 * kDay),
        job_at(kNow - 2 * kDay, kNow - kDay),
    };
    const auto counts = count_trend_buckets(jobs, kNow, 12, kDay, true);
    REQUIRE(counts == std::vector<int>{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 1});
}

// std::sort needs a strict weak ordering; a comparator that answers true for
// equal keys lets it run past the vector (prestonbrown/helixscreen#1713).

namespace {

PrintHistoryJob row(const std::string& filename, double start_time, double total_duration) {
    PrintHistoryJob job;
    job.job_id = filename + std::to_string(start_time);
    job.filename = filename;
    job.start_time = start_time;
    job.total_duration = total_duration;
    return job;
}

} // namespace

TEST_CASE("history_sort_before is a strict weak ordering", "[history][sort]") {
    const auto column =
        GENERATE(HistorySortColumn::DATE, HistorySortColumn::DURATION, HistorySortColumn::FILENAME);
    const auto direction = GENERATE(HistorySortDirection::ASC, HistorySortDirection::DESC);

    const PrintHistoryJob low = row("a.gcode", 100.0, 10.0);
    const PrintHistoryJob high = row("b.gcode", 200.0, 20.0);
    const PrintHistoryJob low_again = row("a.gcode", 100.0, 10.0);

    for (const auto* x : {&low, &high}) {
        REQUIRE_FALSE(helix::history_sort_before(*x, *x, column, direction));
    }
    REQUIRE_FALSE(helix::history_sort_before(low, low_again, column, direction));
    REQUIRE_FALSE(helix::history_sort_before(low_again, low, column, direction));

    const bool low_first = helix::history_sort_before(low, high, column, direction);
    const bool high_first = helix::history_sort_before(high, low, column, direction);
    REQUIRE(low_first != high_first);
    REQUIRE(low_first == (direction == HistorySortDirection::ASC));
}

using helix::ui::HistoryListPanelTestAccess;

namespace {

PrintHistoryJob job(const std::string& filename) {
    PrintHistoryJob j;
    j.job_id = filename;
    j.filename = filename;
    return j;
}

FileInfo video(const std::string& filename) {
    FileInfo f;
    f.filename = filename;
    f.is_dir = false;
    return f;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "History timelapse association matches a job to its video",
                 "[history][timelapse][filename]") {
    const struct {
        const char* job;
        const char* file;
        const char* expected; // empty: left unmatched
    } rows[] = {
        {"classic.gcode", "classic_20260101-120000.mp4", "timelapse/classic_20260101-120000.mp4"},
        {"benchy.3mf", "benchy_20260102-120000.mp4", "timelapse/benchy_20260102-120000.mp4"},
        {"PART.GCODE", "part_20260103-120000.mp4", "timelapse/part_20260103-120000.mp4"},
        {"sub/dir/tower.gco", "tower_20260104-120000.mp4", "timelapse/tower_20260104-120000.mp4"},
        {"bracket.g", "bracket_20260105-120000.mp4", "timelapse/bracket_20260105-120000.mp4"},
        {"lonely.3mf", "something_else_20260101.mp4", ""},
        {"benchy.3mf", "benchy_20260102-120000.jpg", ""},
    };
    for (const auto& row : rows) {
        INFO(row.job << " beside " << row.file);
        HistoryListPanel panel;
        HistoryListPanelTestAccess::set_jobs(panel, {job(row.job)});
        panel.associate_timelapse_files({video(row.file)});

        const PrintHistoryJob matched = HistoryListPanelTestAccess::jobs(panel).front();
        CHECK(matched.has_timelapse == (row.expected[0] != '\0'));
        CHECK(matched.timelapse_filename == row.expected);
    }
}

// "View Timelapse" on a history record opens the timelapse browser.
//
// A toast naming the file is a control that does nothing
// (prestonbrown/helixscreen#1373), so the button hands the file to
// the timelapse browser, which owns player detection and playback; on a host
// without a player the browser is still what opens.

namespace {

PrintHistoryJob timelapse_job() {
    PrintHistoryJob j;
    j.job_id = "id-benchy";
    j.filename = "benchy.gcode";
    j.status = PrintJobStatus::COMPLETED;
    j.has_timelapse = true;
    j.timelapse_filename = "benchy_20260907.mp4";
    return j;
}

class HistoryTimelapseFixture : public LVGLUITestFixture {
  public:
    HistoryTimelapseFixture() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);

        // Slot 0 of the navigation stack is the active main panel; an overlay
        // pushed over nothing would sit there and read as the base.
        home_widget_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(helix::PanelId::Home)] = home_widget_;
        NavigationManager::instance().set_panels(panels);

        // The browser is a real overlay: its XML, the subjects it binds, and
        // the global instance open_timelapse_video() reaches for.
        lv_xml_register_component_from_file("A:ui_xml/overlay_panel.xml");
        lv_xml_register_component_from_file("A:ui_xml/components/progress_bar.xml");
        lv_xml_register_component_from_file("A:ui_xml/timelapse_videos_overlay.xml");
        helix::TimelapseState::instance().init_subjects();
        init_global_timelapse_videos(api());
    }

    ~HistoryTimelapseFixture() override {
        while (NavigationManager::instance().has_open_overlays()) {
            NavigationManager::instance().go_back();
            settle();
        }
        // The global overlay captured this fixture's API at init; the next case
        // builds its own.
        StaticPanelRegistry::instance().destroy_all();
        helix::TimelapseState::instance().deinit_subjects();
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static bool browser_open() {
        auto names = NavigationManager::instance().overlay_stack_names();
        return std::find(names.begin(), names.end(), "timelapse_videos_overlay") != names.end();
    }

    HistoryListPanel panel;

  private:
    lv_obj_t* home_widget_ = nullptr;
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(HistoryTimelapseFixture, "View Timelapse opens the timelapse browser",
                 "[history][timelapse][overlay][1373]") {
    REQUIRE(helix::ui::timelapse_viewer_available());
    HistoryListPanelTestAccess::select_job(panel, {timelapse_job()}, 0);
    REQUIRE_FALSE(browser_open());

    HistoryListPanelTestAccess::handle_view_timelapse(panel);
    settle();

    CHECK(browser_open());
}

TEST_CASE_METHOD(HistoryTimelapseFixture, "View Timelapse without a video says so",
                 "[history][timelapse]") {
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&warnings](const std::string& message) { warnings.push_back(message); });
    PrintHistoryJob job = timelapse_job();
    job.has_timelapse = false;
    job.timelapse_filename.clear();
    HistoryListPanelTestAccess::select_job(panel, {job}, 0);

    HistoryListPanelTestAccess::handle_view_timelapse(panel);
    settle();
    helix::ui::set_test_notification_warning_hook(nullptr);

    CHECK_FALSE(browser_open());
    CHECK(warnings.size() == 1);
}
