// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_xml_hot_reloader.cpp
 * @brief Tests for XmlHotReloader — file scanning, mtime tracking, change detection
 *
 * Uses temp directories with real XML files to test the polling/detection logic
 * without needing LVGL initialized. The reload callback injection lets us verify
 * that changes are detected and the correct component names are derived.
 */

#include "xml_hot_reloader.h"
#include "xml_registration.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace fs = std::filesystem;

class XmlHotReloaderTestAccess {
  public:
    static std::string component_name_from_path(const fs::path& path) {
        return helix::XmlHotReloader::component_name_from_path(path);
    }

    static const auto& file_to_lvgl_path(const helix::XmlHotReloader& hr) {
        return hr.file_to_lvgl_path_;
    }
};

// Fixture: temp directory with XML files

class HotReloadFixture {
  public:
    HotReloadFixture() {
        temp_dir_ = fs::temp_directory_path() /
                    ("helix_hot_reload_test_" +
                     std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(temp_dir_);
    }

    ~HotReloadFixture() {
        std::error_code ec;
        fs::remove_all(temp_dir_, ec);
    }

    void write(const std::string& rel, const std::string& content = "<component/>") {
        const fs::path path = temp_dir_ / rel;
        fs::create_directories(path.parent_path());
        std::ofstream(path) << content;
    }

    /// Write `content` with a later mtime than the file had.
    void rewrite(const std::string& rel,
                 const std::string& content = "<component><view/></component>") {
        const auto before = fs::last_write_time(temp_dir_ / rel);
        write(rel, content);
        fs::last_write_time(temp_dir_ / rel, before + std::chrono::seconds(2));
    }

    /// Start a reloader that only scans when told to, recording what it reloads.
    void start_manual(helix::XmlHotReloader& hr) {
        hr.set_reload_callback(
            [this](const std::string& name, const std::string&) { reloaded_.push_back(name); });
        hr.start({temp_dir_.string()}, 10000);
    }

    fs::path temp_dir_;
    std::vector<std::string> reloaded_;
};

TEST_CASE("component_name_from_path is the file name without .xml", "[hot-reload]") {
    const std::pair<const char*, const char*> rows[] = {
        {"home_panel.xml", "home_panel"},
        {"ui_xml/home_panel.xml", "home_panel"},
        {"/abs/path/ui_xml/components/nozzle_icon.xml", "nozzle_icon"},
        {"no_extension", "no_extension"},
    };
    for (const auto& [path, name] : rows) {
        CAPTURE(path);
        CHECK(XmlHotReloaderTestAccess::component_name_from_path(path) == name);
    }
}

TEST_CASE_METHOD(HotReloadFixture, "the first scan tracks the XML files of a tree",
                 "[hot-reload]") {
    write("panel.xml");
    write("components/nozzle_icon.xml");
    write("ultrawide/home_panel.xml");
    write("translations/en.xml"); // skipped
    write("readme.md", "# readme");

    helix::XmlHotReloader hr;
    // FIXED_TMP_OK: read-only input: the directory does not exist
    hr.start({temp_dir_.string(), "/tmp/nonexistent_dir_12345"}, 10000);
    hr.stop();

    CHECK(hr.tracked_file_count() == 3);
    for (const auto& [abs_path, lvgl_path] : XmlHotReloaderTestAccess::file_to_lvgl_path(hr)) {
        CAPTURE(abs_path);
        CHECK(lvgl_path.substr(0, 2) == "A:");
    }
}

TEST_CASE_METHOD(HotReloadFixture, "the poll thread reloads the files that changed",
                 "[hot-reload]") {
    write("panel_a.xml");
    write("components/panel_b.xml");
    write("panel_c.xml");

    std::mutex mtx;
    std::vector<std::pair<std::string, std::string>> seen;
    helix::XmlHotReloader hr;
    hr.set_reload_callback([&](const std::string& name, const std::string& path) {
        std::lock_guard<std::mutex> lock(mtx);
        seen.emplace_back(name, path);
    });
    hr.start({temp_dir_.string()}, 20);
    rewrite("panel_a.xml");
    rewrite("components/panel_b.xml");

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline) {
        {
            std::lock_guard<std::mutex> lock(mtx);
            if (seen.size() >= 2) {
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    hr.stop();

    std::sort(seen.begin(), seen.end());
    REQUIRE(seen.size() == 2);
    CHECK(seen[0].first == "panel_a");
    CHECK(seen[1].first == "panel_b");
    CHECK(seen[1].second.substr(0, 2) == "A:");
    CHECK(seen[1].second.find("panel_b.xml") != std::string::npos);
}

TEST_CASE_METHOD(HotReloadFixture, "a manual scan reloads each change once", "[hot-reload]") {
    write("manual.xml");
    write("ephemeral.xml");

    std::vector<std::string> after;
    helix::XmlHotReloader hr;
    hr.set_after_reload_callback([&](const std::string& name) { after.push_back(name); });
    start_manual(hr);
    hr.stop();

    hr.scan_and_reload();
    CHECK(reloaded_.empty());

    fs::remove(temp_dir_ / "ephemeral.xml");
    rewrite("manual.xml");
    hr.scan_and_reload();
    hr.scan_and_reload();

    CHECK(reloaded_ == std::vector<std::string>{"manual"});
    CHECK(after == std::vector<std::string>{"manual"});
}

TEST_CASE_METHOD(HotReloadFixture, "a broken or empty file waits until it parses", "[hot-reload]") {
    write("home_panel.xml");
    int after = 0;
    helix::XmlHotReloader hr;
    hr.set_after_reload_callback([&](const std::string&) { ++after; });
    start_manual(hr);

    // An unterminated root, then the empty file of an editor's atomic-rename window.
    for (const char* bad : {"<?xml version=\"1.0\"?>\n<!-- unterminated:\n<component>", ""}) {
        CAPTURE(bad);
        rewrite("home_panel.xml", bad);
        hr.scan_and_reload();
        CHECK(reloaded_.empty());
        CHECK(after == 0);
    }
    rewrite("home_panel.xml");
    hr.scan_and_reload();
    CHECK(reloaded_ == std::vector<std::string>{"home_panel"});
    hr.stop();
}

TEST_CASE_METHOD(HotReloadFixture, "globals.xml and marked components are never reloaded",
                 "[hot-reload]") {
    // globals owns every XML subject and the runtime theme constants, so unregistering it
    // frees storage LVGL does not own. A panel marks the component it injects constants into.
    helix::keep_xml_component_registered("kept_probe");
    write("globals.xml");
    write("kept_probe.xml");
    write("home_panel.xml");

    helix::XmlHotReloader hr;
    start_manual(hr);
    for (int round = 0; round < 2; ++round) { // the skip is permanent, not one poll long
        rewrite("globals.xml");
        rewrite("kept_probe.xml");
        rewrite("home_panel.xml");
        hr.scan_and_reload();
    }
    hr.stop();

    CHECK(reloaded_ == std::vector<std::string>{"home_panel", "home_panel"});
}

TEST_CASE_METHOD(HotReloadFixture, "stop does not wait out the poll interval", "[hot-reload]") {
    // Shutdown runs stop() from the destructor.
    write("panel.xml");

    helix::XmlHotReloader hr;
    hr.stop(); // without a start
    hr.start({temp_dir_.string()}, 10000);
    REQUIRE(hr.is_running());
    // Let the poll thread park in its wait; before that it exits without waiting.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    const auto t0 = std::chrono::steady_clock::now();
    hr.stop();
    CHECK(std::chrono::steady_clock::now() - t0 < std::chrono::seconds(1));
    CHECK_FALSE(hr.is_running());
    hr.stop(); // again
    CHECK_FALSE(hr.is_running());
}
