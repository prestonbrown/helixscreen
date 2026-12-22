// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_print_select_file_sorter.h"

#include "../test_helpers/sample_checks.h"
#include "print_file_data.h"

#include "../catch_amalgamated.hpp"

using helix::ui::PrintSelectFileSorter;
using helix::ui::SortColumn;
using helix::ui::SortDirection;

/**
 * @brief Create a file entry for testing
 */
static PrintFileData make_file(const std::string& name, size_t size, time_t modified,
                               int print_time, float filament) {
    PrintFileData file;
    file.filename = name;
    file.file_size_bytes = size;
    file.modified_timestamp = modified;
    file.print_time_minutes = print_time;
    file.filament_grams = filament;
    file.is_dir = false;
    return file;
}

/**
 * @brief Create a directory entry for testing
 */
static PrintFileData make_dir(const std::string& name) {
    PrintFileData dir;
    dir.filename = name;
    dir.is_dir = true;
    dir.file_size_bytes = 0;
    dir.modified_timestamp = 0;
    dir.print_time_minutes = 0;
    dir.filament_grams = 0.0f;
    return dir;
}

TEST_CASE("[FileSorter] each column orders its values both ways", "[FileSorter]") {
    // name, size, modified, print minutes, grams: each column orders these differently.
    const std::vector<PrintFileData> unsorted = {
        make_file("b.gcode", 1000, 3000, 120, 100.0f),
        make_file("a.gcode", 3000, 2000, 240, 50.0f),
        make_file("c.gcode", 2000, 1000, 30, 10.0f),
    };
    struct Row {
        SortColumn column;
        SortDirection direction;
        std::string order;
    };
    const Row rows[] = {
        {SortColumn::FILENAME, SortDirection::ASCENDING, "abc"},
        {SortColumn::FILENAME, SortDirection::DESCENDING, "cba"},
        {SortColumn::SIZE, SortDirection::ASCENDING, "bca"},
        {SortColumn::MODIFIED, SortDirection::ASCENDING, "cab"},
        {SortColumn::PRINT_TIME, SortDirection::ASCENDING, "cba"},
        {SortColumn::FILAMENT, SortDirection::ASCENDING, "cab"},
    };
    for (const Row& row : rows) {
        CAPTURE(static_cast<int>(row.column), static_cast<int>(row.direction));
        PrintSelectFileSorter sorter;
        sorter.set_sort(row.column, row.direction);
        std::vector<PrintFileData> files = unsorted;
        sorter.apply_sort(files);
        std::string order;
        for (const auto& f : files) {
            order += f.filename[0];
        }
        CHECK(order == row.order);
    }
}

TEST_CASE("[FileSorter] '..' sorts first, then folders, then files", "[FileSorter]") {
    // Directories all have modified_timestamp 0, and the default sort is modified descending.
    const std::vector<PrintFileData> unsorted = {
        make_file("z.gcode", 100, 100, 60, 10.0f), make_dir("folder_b"), make_dir(".."),
        make_file("a.gcode", 9999, 200, 120, 20.0f), make_dir("folder_a")};
    auto check = [&](PrintSelectFileSorter& sorter) {
        std::vector<PrintFileData> files = unsorted;
        sorter.apply_sort(files);
        CHECK(files[0].filename == "..");
        CHECK(files[1].is_dir);
        CHECK(files[2].is_dir);
        CHECK_FALSE(files[3].is_dir);
        CHECK_FALSE(files[4].is_dir);
    };
    PrintSelectFileSorter untouched;
    REQUIRE(untouched.current_column() == SortColumn::MODIFIED);
    REQUIRE(untouched.current_direction() == SortDirection::DESCENDING);
    check(untouched);

    for (auto column : {SortColumn::FILENAME, SortColumn::SIZE, SortColumn::MODIFIED,
                        SortColumn::PRINT_TIME, SortColumn::FILAMENT}) {
        for (auto direction : {SortDirection::ASCENDING, SortDirection::DESCENDING}) {
            CAPTURE(static_cast<int>(column), static_cast<int>(direction));
            PrintSelectFileSorter sorter;
            sorter.set_sort(column, direction);
            check(sorter);
        }
    }
}

TEST_CASE("[FileSorter] a second tap toggles direction and a new column starts ascending",
          "[FileSorter]") {
    PrintSelectFileSorter sorter;
    for (auto expected : {SortDirection::ASCENDING, SortDirection::DESCENDING,
                          SortDirection::ASCENDING, SortDirection::DESCENDING}) {
        sorter.sort_by(SortColumn::FILENAME);
        CHECK(sorter.current_direction() == expected);
    }
    sorter.sort_by(SortColumn::SIZE);
    CHECK(sorter.current_column() == SortColumn::SIZE);
    CHECK(sorter.current_direction() == SortDirection::ASCENDING);
}

TEST_CASE("[FileSorter] Duplicate entries survive every column and direction", "[FileSorter]") {
    // Duplicate sort keys are legal input (a padded mock listing, or a server
    // that reports one file twice). A comparator that answers "a before b"
    // AND "b before a" for equal entries corrupts std::sort - 200 entries is
    // past the threshold where libstdc++ leaves quicksort partitioning for
    // insertion sort and walks off the vector.
    const auto columns = {SortColumn::FILENAME, SortColumn::SIZE, SortColumn::MODIFIED,
                          SortColumn::PRINT_TIME, SortColumn::FILAMENT};
    const auto directions = {SortDirection::ASCENDING, SortDirection::DESCENDING};

    helix::test::SampleChecks samples;
    for (auto column : columns) {
        for (auto direction : directions) {
            std::vector<PrintFileData> files;
            for (int i = 0; i < 200; i++) {
                files.push_back(make_file("same.gcode", 1000, 100, 60, 10.0f));
            }

            PrintSelectFileSorter sorter;
            sorter.set_sort(column, direction);
            sorter.apply_sort(files);

            SAMPLE_REQUIRE(samples, files.size() == 200, files.size());
            for (const auto& f : files) {
                SAMPLE_REQUIRE(samples, f.filename == "same.gcode", f.filename);
            }
        }
    }
    samples.done(columns.size() * directions.size() * (1 + 200));
}
