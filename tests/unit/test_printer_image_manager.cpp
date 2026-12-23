// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_nav_manager.h"
#include "ui_overlay_printer_image.h"

#include "../../include/printer_image_manager.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/icon_test_images.h"
#include "../test_helpers/printer_image_regions_test_access.h"
#include "../test_helpers/typed_mock_backend.h"
#include "../test_helpers/usb_scan_wait.h"
#include "ams_state.h"
#include "config.h"
#include "core/http_executor.h"
#include "core/update_queue.h"
#include "lvgl/lvgl.h"
#include "printer_capabilities_state.h"
#include "printer_detector.h"
#include "printer_image_regions.h"
#include "printer_image_variants.h"
#include "printer_state.h"
#include "stb_alloc_budget.h"
#include "usb_backend_mock.h"
#include "usb_manager.h"
#include "wizard_config_paths.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
namespace fs = std::filesystem;
using helix::AmsType;
using helix::printer_images::HardwareFacts;
using helix::printer_images::is_known_variant_condition;
using helix::printer_images::is_valid_variant_condition_value;
using helix::printer_images::variant_matches;
using nlohmann::json;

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

TEST_CASE("PrinterImageManager auto_import_raw_images imports valid, skips converted",
          "[printer_image_manager]") {
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.str());
    write_test_bmp(pim.get_custom_dir() + "auto-test.png");

    CHECK(pim.auto_import_raw_images() == 1);
    CHECK(pim.auto_import_raw_images() == 0);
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

// The printer image overlay lists a stick's images without walking it
//        on the UI thread.

TEST_CASE_METHOD(LVGLUITestFixture, "printer image overlay walks the stick off the UI thread",
                 "[usb][usb_async][printer_image]") {
    const fs::path stick =
        fs::temp_directory_path() / ("helix_image_stick_" + std::to_string(::getpid()));
    fs::remove_all(stick);
    fs::create_directories(stick);
    REQUIRE(fs::exists("assets/images/filament_spool.png"));
    fs::copy_file("assets/images/filament_spool.png", stick / "printer.png");

    UsbManager manager(true);
    REQUIRE(manager.start());
    auto* backend = static_cast<UsbBackendMock*>(manager.get_backend());
    REQUIRE(backend != nullptr);
    backend->simulate_drive_insert(UsbDrive(stick.string(), "/dev/sda1", "STICK"));

    auto& overlay = helix::settings::get_printer_image_overlay();
    overlay.set_usb_manager(&manager);

    // Hold every fast-lane worker so a walk handed to the lane cannot finish.
    auto& lane = helix::http::HttpExecutor::fast();
    REQUIRE(lane.running());
    std::promise<void> release;
    std::shared_future<void> gate = release.get_future().share();
    for (int i = 0; i < 4; ++i) {
        lane.submit([gate] { gate.wait(); });
    }

    REQUIRE(overlay.show(test_screen()));
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* list = lv_obj_find_by_name(lv_screen_active(), "usb_images_list");
    REQUIRE(list != nullptr);
    CHECK(lv_obj_get_child_count(list) == 0);

    release.set_value();
    helix::test::wait_for_usb_scan([&] { return overlay.usb_scan_in_flight(); });
    CHECK(lv_obj_get_child_count(list) == 1);

    overlay.close();
    helix::ui::UpdateQueue::instance().drain();
    overlay.set_usb_manager(nullptr);
    manager.stop();
    fs::remove_all(stick);
}

// The image_variants matcher: which database image a detected printer shows

namespace {

const HardwareFacts kNoHardware{};
const HardwareFacts kCfs{{AmsType::CFS}};
const HardwareFacts kTopFitted{{}, true};
const HardwareFacts kChamberHeater{{}, false, true};

} // namespace

TEST_CASE("variant_matches needs every condition, well formed", "[printer_image_variants]") {
    const json cfs_and_top{{"filament_system", "cfs"}, {"enclosure_top", true}};
    struct Row {
        json when;
        HardwareFacts hardware;
        bool matches;
    };
    const Row rows[] = {
        {json::object(), kNoHardware, true},
        {{{"enclosure", true}}, kCfs, false},
        {{{"filament_system", "cfs"}, {"unit_count", 2}}, kCfs, false},
        {"cfs", kCfs, false},
        {json::array(), kCfs, false},
        {{{"filament_system", 6}}, kCfs, false},
        {{{"filament_system", "not-a-system"}}, kNoHardware, false},
        // "none" names no filament system, so it cannot match a bare printer.
        {{{"filament_system", "none"}}, kNoHardware, false},
        // A tool changer is a kind of toolhead, not a filament system.
        {{{"filament_system", "tool_changer"}}, HardwareFacts{{AmsType::TOOL_CHANGER}}, false},
        // false names the bare printer, which includes one that reports no top or heater.
        {{{"enclosure_top", false}}, kNoHardware, true},
        {{{"enclosure_top", false}}, kTopFitted, false},
        {{{"chamber_heater", false}}, kNoHardware, true},
        {{{"chamber_heater", false}}, kChamberHeater, false},
        {cfs_and_top, HardwareFacts{{AmsType::CFS}, true}, true},
        {cfs_and_top, kCfs, false},
        {cfs_and_top, kTopFitted, false},
        {{{"enclosure_top", 1}}, kTopFitted, false},
        {{{"enclosure_top", "true"}}, kTopFitted, false},
        {{{"enclosure_top", nullptr}}, kNoHardware, false},
        {{{"enclosure_top", 0}}, kNoHardware, false},
        {{{"chamber_heater", 1}}, kChamberHeater, false},
        {{{"chamber_heater", nullptr}}, kNoHardware, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.when.dump());
        CHECK(variant_matches(row.when, row.hardware) == row.matches);
    }
}

TEST_CASE("variant condition vocabulary", "[printer_image_variants]") {
    struct Row {
        const char* key;
        json value;
        bool known, valid;
    };
    const Row rows[] = {
        {"filament_system", "cfs", true, true},   {"filament_system", "happy_hare", true, true},
        {"filament_system", "none", true, false}, {"filament_system", "tool_changer", true, false},
        {"filament_system", 6, true, false},      {"enclosure", true, false, false},
        {"enclosure_top", true, true, true},      {"enclosure_top", false, true, true},
        {"enclosure_top", 1, true, false},        {"enclosure_top", "true", true, false},
        {"chamber_heater", true, true, true},     {"chamber_heater", false, true, true},
        {"chamber_heater", 1, true, false},       {"chamber_heater", "true", true, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.key, row.value.dump());
        CHECK(is_known_variant_condition(row.key) == row.known);
        CHECK(is_valid_variant_condition_value(row.key, row.value) == row.valid);
    }
}
