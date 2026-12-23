// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_select_history.h"

#include "print_file_data.h"
#include "print_history_data.h"

#include <optional>

#include "../catch_amalgamated.hpp"

using ::PrintHistoryStats;
using helix::ui::PrintSelectHistoryIntegration;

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
