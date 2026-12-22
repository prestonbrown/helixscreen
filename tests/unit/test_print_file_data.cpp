// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "display_settings_manager.h"
#include "lvgl.h"
#include "moonraker_types.h"
#include "print_file_data.h"
#include "translation_loader.h"
#include "usb_backend.h"

#include <atomic>
#include <thread>

#include "../catch_amalgamated.hpp"

TEST_CASE("print file factories fill the display strings and metadata state", "[print_file_data]") {
    FileInfo remote;
    remote.filename = "test_model.gcode";
    remote.size = 1024 * 1024;
    remote.modified = 1735000000.0;
    const UsbGcodeFile usb("/mnt/usb/model.gcode", "model.gcode", 512 * 1024, 1735000000);

    struct Row {
        const char* name;
        PrintFileData data;
        bool is_dir;
        const char *thumbnail, *size, *time, *filament, *height;
        bool fetched;
    };
    const Row rows[] = {
        {"printer file", PrintFileData::from_moonraker_file(remote, "A:/placeholder.bin"), false,
         "A:/placeholder.bin", "1.0 MB", "", "0.0 g", "", false},
        {"USB file", PrintFileData::from_usb_file(usb, "A:/usb.bin"), false, "A:/usb.bin",
         "512.0 KB", "--", "--", "--", false},
        {"folder", PrintFileData::make_directory("subfolder", "A:/folder.bin", false), true,
         "A:/folder.bin", "Folder", "", "", "", true},
        {"parent folder", PrintFileData::make_directory("..", "A:/folder_up.bin", true), true,
         "A:/folder_up.bin", "", "", "", "", true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        CHECK(row.data.is_dir == row.is_dir);
        CHECK(row.data.thumbnail_path == row.thumbnail);
        CHECK(row.data.size_str == row.size);
        CHECK(row.data.print_time_str == row.time);
        CHECK(row.data.filament_str == row.filament);
        CHECK(row.data.print_height_str == row.height);
        CHECK(row.data.metadata_fetched == row.fetched);
    }
    CHECK(rows[0].data.file_size_bytes == 1024 * 1024);
    CHECK(rows[0].data.modified_timestamp == 1735000000);
}

TEST_CASE("format_unfetched_print_times fills only files waiting for metadata",
          "[print_file_data]") {
    FileInfo info;
    info.filename = "benchy.gcode";
    std::vector<PrintFileData> files = {PrintFileData::from_moonraker_file(info, ""),
                                        PrintFileData::from_moonraker_file(info, ""),
                                        PrintFileData::make_directory("parts", "", false)};
    files[1].metadata_fetched = true;
    helix::format_unfetched_print_times(files);
    CHECK(files[0].print_time_str == "0 min");
    CHECK(files[1].print_time_str.empty()); // its metadata formats it
    CHECK(files[2].print_time_str.empty());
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
