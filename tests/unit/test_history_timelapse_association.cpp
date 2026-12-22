// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_history_timelapse_association.cpp
 * @brief A job finds its timelapse video by base name, whatever its gcode extension.
 */

#include "ui_panel_history_list.h"

#include "../test_fixtures.h"
#include "../test_helpers/history_list_panel_test_access.h"
#include "moonraker_types.h"
#include "print_history_data.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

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
