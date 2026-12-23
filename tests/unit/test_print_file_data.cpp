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
