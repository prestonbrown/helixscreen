// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_printer_image_manager.cpp
 * @brief Unit tests for PrinterImageManager — image selection, import, and conversion
 */

#include "../../include/lvgl_image_writer.h"
#include "../../include/printer_image_manager.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/icon_test_images.h"
#include "../test_helpers/printer_image_regions_test_access.h"
#include "../test_helpers/typed_mock_backend.h"
#include "ams_state.h"
#include "app_globals.h"
#include "config.h"
#include "lvgl/lvgl.h"
#include "printer_capabilities_state.h"
#include "printer_detector.h"
#include "printer_image_regions.h"
#include "printer_state.h"
#include "stb_alloc_budget.h"
#include "wizard_config_paths.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
namespace fs = std::filesystem;

/// A 24-bit all-red BMP. stb reads by content, so it works under any extension.
static void write_test_bmp(const std::string& path, int width = 4, int height = 4) {
    const int row_stride = ((width * 3 + 3) / 4) * 4;
    const int file_size = 54 + row_stride * height;
    std::vector<uint8_t> bmp(file_size, 0);
    const auto put = [&bmp](int at, int value) {
        for (int i = 0; i < 4; ++i) {
            bmp[at + i] = (value >> (8 * i)) & 0xFF;
        }
    };
    bmp[0] = 'B';
    bmp[1] = 'M';
    put(2, file_size);
    put(10, 54); // pixel data offset
    put(14, 40); // BITMAPINFOHEADER
    put(18, width);
    put(22, height);
    bmp[26] = 1;  // planes
    bmp[28] = 24; // bits per pixel
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            bmp[54 + y * row_stride + x * 3 + 2] = 0xFF;
        }
    }
    std::ofstream f(path, std::ios::binary);
    f.write(reinterpret_cast<const char*>(bmp.data()), bmp.size());
}

/// Write a file filled with zeros (to exceed size limit)
static void write_oversized_file(const std::string& path, size_t size) {
    std::vector<char> data(size, 0);
    // Minimum valid BMP header so it's recognized as an image
    data[0] = 'B';
    data[1] = 'M';
    std::ofstream f(path, std::ios::binary);
    f.write(data.data(), data.size());
}

/// Helper: read entire file into byte vector
static std::vector<uint8_t> read_file_bytes(const std::string& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    if (!f)
        return {};
    auto size = f.tellg();
    f.seekg(0);
    std::vector<uint8_t> buf(static_cast<size_t>(size));
    f.read(reinterpret_cast<char*>(buf.data()), size);
    return buf;
}

namespace {
struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() /
               ("helix_pim_test_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }
    ~TempDir() {
        fs::remove_all(path);
    }
    std::string str() const {
        return path.string();
    }
};
} // namespace

TEST_CASE("PrinterImageManager get_shipped_images returns list", "[printer_image_manager]") {
    auto& pim = helix::PrinterImageManager::instance();
    auto shipped = pim.get_shipped_images(800);

    // Should find PNG files in assets/images/printers/
    // This test depends on the actual assets being present (they are in the worktree)
    if (fs::exists("assets/images/printers/")) {
        REQUIRE(shipped.size() > 0);

        // Each entry should have valid fields
        for (const auto& img : shipped) {
            CHECK(img.id.rfind("shipped:", 0) == 0);
            CHECK_FALSE(img.display_name.empty());
            CHECK_FALSE(img.preview_path.empty());
        }

        // Should contain a known printer
        bool found_voron = false;
        for (const auto& img : shipped) {
            if (img.id == "shipped:voron-v2") {
                found_voron = true;
                break;
            }
        }
        CHECK(found_voron);
    }
}

TEST_CASE("PrinterImageManager refuses a file or a picture that is too large",
          "[printer_image_manager]") {
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.str());

    const std::string big_file = tmp.str() + "/huge.bmp";
    write_oversized_file(big_file, 6 * 1024 * 1024); // over 5 MB
    const std::string big_picture = tmp.str() + "/wide.bmp";
    write_test_bmp(big_picture, 3000, 4); // over 2048 px, in a small file

    for (const auto& path : {big_file, big_picture}) {
        CAPTURE(path);
        const auto result = pim.import_image(path);
        CHECK_FALSE(result.success);
        CHECK(result.error.find("too large") != std::string::npos);
    }
}

TEST_CASE("PrinterImageManager import stores both sizes, lists the picture and deletes it",
          "[printer_image_manager]") {
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.str());
    const std::string test_image = tmp.str() + "/listed-printer.bmp";
    write_test_bmp(test_image);

    const auto result = pim.import_image(test_image);
    REQUIRE(result.success);
    CHECK(result.id == "custom:listed-printer");
    CHECK(result.error.empty());

    std::vector<std::string> stored;
    for (const int size : {300, 150}) {
        CAPTURE(size);
        stored.push_back(pim.get_custom_dir() + "listed-printer-" + std::to_string(size) + ".bin");
        const auto data = read_file_bytes(stored.back());
        lv_image_header_t header;
        REQUIRE(data.size() >= sizeof(header));
        std::memcpy(&header, data.data(), sizeof(header));
        CHECK(header.magic == LV_IMAGE_HEADER_MAGIC);
        CHECK(static_cast<uint8_t>(header.cf) == static_cast<uint8_t>(LV_COLOR_FORMAT_ARGB8888));
        CHECK(header.w > 0);
        CHECK(header.h > 0);
        CHECK(header.w <= size);
        CHECK(header.h <= size);
    }

    const auto custom = pim.get_custom_images();
    REQUIRE(custom.size() == 1);
    CHECK(custom[0].id == result.id);
    CHECK(custom[0].display_name == "listed printer");

    CHECK(pim.delete_custom_image("listed-printer"));
    for (const auto& path : stored) {
        CHECK_FALSE(fs::exists(path));
    }
}

TEST_CASE("PrinterImageManager lists only the pictures that could not be imported",
          "[printer_image_manager]") {
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.str());
    const std::string custom_dir = pim.get_custom_dir();
    CHECK(pim.get_invalid_custom_images().empty());

    write_test_bmp(custom_dir + "good-image.bmp");
    REQUIRE(pim.import_image(custom_dir + "good-image.bmp").success);
    write_test_bmp(custom_dir + "aaa-bad.bmp", 3000, 4);
    REQUIRE_FALSE(pim.import_image(custom_dir + "aaa-bad.bmp").success);
    for (const char* name : {"zzz-anim.gif", "stray.bin", ".DS_Store", "notes.txt", "backup.tmp"}) {
        std::ofstream(custom_dir + name) << "junk";
    }

    std::vector<std::string> ids;
    const auto invalid = pim.get_invalid_custom_images();
    for (const auto& img : invalid) {
        ids.push_back(img.id);
    }
    REQUIRE(ids == std::vector<std::string>{"invalid:aaa-bad", "invalid:zzz-anim"});
    CHECK(invalid[0].display_name == "aaa bad");
}

TEST_CASE("PrinterImageManager scan_for_images finds PNG/JPG case-insensitively",
          "[printer_image_manager]") {
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.str());

    std::string custom_dir = pim.get_custom_dir();

    // scan_for_images checks .png/.jpg/.jpeg — not .bmp
    // Create files with mixed-case extensions
    write_test_bmp(custom_dir + "lower.png");
    write_test_bmp(custom_dir + "upper.PNG");
    write_test_bmp(custom_dir + "mixed.JpG");

    auto found = pim.scan_for_images(custom_dir);
    // All three should be found (case-insensitive extension matching)
    CHECK(found.size() == 3);
}

TEST_CASE("PrinterImageManager auto_import_raw_images imports valid, skips converted",
          "[printer_image_manager]") {
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.str());
    write_test_bmp(pim.get_custom_dir() + "auto-test.png");

    CHECK(pim.auto_import_raw_images() == 1);
    CHECK(pim.auto_import_raw_images() == 0);
}

TEST_CASE("PrinterImageManager::format_display_name", "[printer_image_manager]") {
    struct Row {
        const char* file;
        const char* label;
    };
    // A separator between two digits is a version dot.
    for (const Row& row :
         {Row{"voron-trident", "voron trident"}, Row{"voron_trident", "voron trident"},
          Row{"voron-0-2", "voron 0.2"}, Row{"v1_0_0", "v1.0.0"},
          Row{"my_printer-v2-0-1", "my printer v2.0.1"}, Row{"model-24r2", "model 24r2"},
          Row{"-hello-", " hello "}, Row{"printer", "printer"}, Row{"", ""}}) {
        CAPTURE(row.file);
        CHECK(helix::PrinterImageManager::format_display_name(row.file) == row.label);
    }
}

TEST_CASE("PrinterImageManager import and delete clear the image's user tags",
          "[printer_image_manager][image_tagger]") {
    const helix::ConfigDirGuard cfg("pim_import_clears_tags");
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(cfg.dir.string());
    helix::unload_image_regions();

    const std::string image = cfg.dir.string() + "/test-printer.bmp";
    write_test_bmp(image, 8, 6);
    REQUIRE(pim.import_image(image).success);

    helix::ImageRegions tags;
    tags.src_w = 300;
    tags.src_h = 225;
    tags.nozzle = {0.5f, 0.3f};
    tags.bed_left = {0.2f, 0.8f};
    tags.bed_right = {0.8f, 0.8f};
    REQUIRE(helix::save_user_image_regions("custom:test-printer", tags));
    REQUIRE(helix::save_user_image_regions("voron-v2", tags));

    // A new photo under the same name, the same aspect and so the same tier size.
    write_test_bmp(image, 16, 12);
    REQUIRE(pim.import_image(image).success);
    CHECK(helix::lookup_user_image_regions("custom:test-printer", 300, 225) == nullptr);
    CHECK(helix::lookup_user_image_regions("voron-v2", 300, 225) != nullptr);

    REQUIRE(helix::save_user_image_regions("custom:test-printer", tags));
    REQUIRE(pim.delete_custom_image("test-printer"));
    CHECK(helix::lookup_user_image_regions("custom:test-printer", 300, 225) == nullptr);
    CHECK(helix::lookup_user_image_regions("voron-v2", 300, 225) != nullptr);
    helix::unload_image_regions();
}

namespace {

/// A Creality K2 configured, no filament system registered; restores both after.
struct DetectedK2Fixture : LVGLTestFixture {
    DetectedK2Fixture() {
        AmsState::instance().clear_backends();
        AmsState::instance().init_subjects(true);
        PrinterImageManager::instance().set_active_image("");
        Config* config = Config::get_instance();
        config->set<std::string>(config->df() + helix::wizard::PRINTER_TYPE, "Creality K2");
    }
    ~DetectedK2Fixture() override {
        AmsState::instance().clear_backends();
        Config* config = Config::get_instance();
        config->set<std::string>(config->df() + helix::wizard::PRINTER_TYPE, "");
        PrinterImageManager::instance().set_active_image("");
    }
};

} // namespace

TEST_CASE_METHOD(DetectedK2Fixture,
                 "PrinterImageManager every K2-family printer shows its own CFS picture",
                 "[printer_image_manager][printer_image_variants]") {
    // Every K2 model takes a CFS on top. The models differ in size, so each one's
    // picture shows the CFS in proportion to that printer.
    const std::map<std::string, std::string> cfs_image = {
        {"Creality K2", "creality-k2-cfs"},
        {"Creality K2 Pro", "creality-k2-pro-cfs"},
        {"Creality K2 Plus", "creality-k2-plus-cfs"},
        {"Creality K2 Plus (k2-improvements)", "creality-k2-plus-cfs"},
        {"Creality K2 Pro (k2-improvements)", "creality-k2-pro-cfs"},
        {"Creality K2 Plus (Jacobean firmware)", "creality-k2-plus-cfs"},
        {"Creality K2 Pro (Jacobean firmware)", "creality-k2-pro-cfs"},
    };
    std::vector<std::string> k2_family;
    for (const auto& name : PrinterDetector::get_list_names()) {
        if (name.rfind("Creality K2", 0) == 0) {
            k2_family.push_back(name);
        }
    }
    REQUIRE(k2_family.size() == cfs_image.size());

    AmsState::instance().add_backend(std::make_unique<test::TypedMockBackend>(AmsType::CFS));
    auto& pim = PrinterImageManager::instance();
    Config* config = Config::get_instance();
    for (const auto& name : k2_family) {
        INFO(name);
        const auto expected = cfs_image.find(name);
        REQUIRE(expected != cfs_image.end());
        config->set<std::string>(config->df() + helix::wizard::PRINTER_TYPE, name);
        // The PNG, or a prerendered tier of it ("<name>-300.bin").
        const std::string stem =
            std::filesystem::path(pim.get_detected_image_path(800)).stem().string();
        CHECK((stem == expected->second || stem == expected->second + "-300" ||
               stem == expected->second + "-150"));
    }
}

TEST_CASE_METHOD(DetectedK2Fixture, "PrinterImageManager custom image wins over an image variant",
                 "[printer_image_manager][printer_image_variants]") {
    auto& pim = PrinterImageManager::instance();
    // Declared after cfg so it unwinds first, while the directory still exists.
    struct ClearActive {
        PrinterImageManager& pim;
        ~ClearActive() {
            pim.set_active_image("");
        }
    };
    const ConfigDirGuard cfg("pim_custom_beats_variant");
    const ClearActive clear_active{pim};
    pim.init(cfg.dir.string());
    AmsState::instance().add_backend(std::make_unique<test::TypedMockBackend>(AmsType::CFS));
    REQUIRE(pim.get_displayed_image_path(800).find("creality-k2-cfs") != std::string::npos);

    const std::string image = cfg.dir.string() + "/my-k2.bmp";
    write_test_bmp(image);
    const auto imported = pim.import_image(image);
    REQUIRE(imported.success);
    pim.set_active_image(imported.id);

    const std::string displayed = pim.get_displayed_image_path(800);
    CHECK(displayed.find("my-k2") != std::string::npos);
    CHECK(displayed.find("creality-k2") == std::string::npos);
}

TEST_CASE_METHOD(DetectedK2Fixture,
                 "PrinterImageManager a filament system that reports no hardware shows the plain "
                 "image",
                 "[printer_image_manager][printer_image_variants][1904]") {
    auto& pim = PrinterImageManager::instance();
    const std::string plain = pim.get_detected_image_path(800);
    REQUIRE(plain.find("creality-k2-cfs") == std::string::npos);

    auto backend = std::make_unique<test::TypedMockBackend>(AmsType::CFS);
    auto* cfs = backend.get();
    cfs->set_hardware_absent(true);
    AmsState::instance().add_backend(std::move(backend));
    REQUIRE_FALSE(cfs->get_system_info().presents_filament_system());
    CHECK(pim.get_detected_image_path(800) == plain);

    // A unit reporting in presents the system, and the picture follows it.
    cfs->set_hardware_absent(false);
    CHECK(pim.get_detected_image_path(800).find("creality-k2-cfs") != std::string::npos);
}

TEST_CASE("PrinterImageManager import of a PNG that inflates without end fails within a budget",
          "[printer_image_manager][stb_budget]") {
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.str());
    const std::string bomb_path = tmp.str() + "/bomb.png";
    const std::string bomb = helix::test::png_bomb(256, 256, 64u * 1024 * 1024);
    helix::test::write_bytes(bomb_path, bomb.data(), bomb.size());

    helix::StbAllocBudget outer(SIZE_MAX / 2); // sees every stb allocation the import makes
    const auto result = pim.import_image(bomb_path);
    CHECK_FALSE(result.success);
    CHECK(outer.peak() < 8u * 1024 * 1024);
}
