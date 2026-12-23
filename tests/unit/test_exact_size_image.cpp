// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// ExactSizeImage: when a cache generation starts, and when it may not.

#include "../../src/ui/panel_widgets/exact_size_image.h"
#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "prerendered_images.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::ExactSizeImage;

namespace {

/// Art that ships an authored filament mask, and art that does not.
const std::string kMaskedArt = "A:assets/images/printers/flashforge-adventurer-5x.png";
const std::string kUnmaskedArt = "A:assets/images/printers/generic-corexy.png";

} // namespace

namespace helix::ui {
class ExactSizeImageTestAccess {
  public:
    static void display(ExactSizeImage& image, lv_obj_t* obj, const std::string& source,
                        const std::string& frame = "A:already-generated.bin") {
        image.source_ = source;
        image.show_exact(obj, frame);
    }
    static void palette(ExactSizeImage& image, const PrinterImageFilamentPalette& palette) {
        image.update_filament_palette(palette);
    }
    /// Delivers a worker's result as the generation's completion would.
    static void generated(ExactSizeImage& image, const std::string& source,
                          const PrinterImageFilamentPalette& palette, bool ok) {
        image.on_generated(source, "unused.bin", palette, 60, 60, ok);
    }
};
} // namespace helix::ui

namespace {

struct ExactSizeFixture : LVGLTestFixture {
    lv_obj_t* img = lv_image_create(test_screen());
    std::vector<std::string> shown;
    std::function<lv_obj_t*()> image = [this]() { return img; };
    std::function<void(lv_obj_t*, const std::string&)> record =
        [this](lv_obj_t*, const std::string& source) { shown.push_back(source); };
};

} // namespace

TEST_CASE_METHOD(ExactSizeFixture,
                 "palette refresh retains the image until its replacement is ready",
                 "[exact_size_image][filament_image]") {
    // Not laid out: no generation starts, so only the palette hold is exercised.
    int refreshes = 0;
    const bool owner_refresh = GENERATE(true, false);
    const std::function<void()> refresh =
        owner_refresh ? std::function<void()>([&]() { ++refreshes; }) : std::function<void()>{};
    ExactSizeImage exact("PaletteTest", image, record, refresh);
    const std::string& source = kMaskedArt;
    helix::ui::ExactSizeImageTestAccess::display(exact, img, source);
    // Starts the AMS watch now, so its first read does not replace the
    // palettes set below.
    CHECK_FALSE(exact.show_cached(source));
    helix::PrinterImageFilamentPalette palette{};
    palette.set(0, {0x00ff00, true, true});
    helix::ui::ExactSizeImageTestAccess::palette(exact, palette);
    CHECK(refreshes == (owner_refresh ? 1 : 0));
    CHECK_FALSE(exact.show_cached(source));
    exact.show_scaled(source);
    REQUIRE(shown.size() == 1);
    CHECK(shown.back() == "A:already-generated.bin");
    helix::ui::ExactSizeImageTestAccess::palette(exact, palette);
    CHECK(refreshes == (owner_refresh ? 1 : 0));
    palette.set(0, {0x00ff00, false, true});
    helix::ui::ExactSizeImageTestAccess::palette(exact, palette);
    exact.show_scaled(source);
    CHECK(shown.size() == 1);
    CHECK(refreshes == (owner_refresh ? 2 : 0));
    exact.show_scaled("A:different-printer.png");
    CHECK(shown.back() == "A:different-printer.png");
    exact.cancel();
}

TEST_CASE_METHOD(ExactSizeFixture, "a failed palette generation falls back to the plain source",
                 "[exact_size_image][filament_image]") {
    // A full or read-only cache dir fails the new palette's generation; the old
    // palette's frame (a spool since unloaded) must not stay up.
    ExactSizeImage exact("PaletteFailTest", image, record);
    const std::string& source = kMaskedArt;
    helix::ui::ExactSizeImageTestAccess::display(exact, img, source);
    // Starts the AMS watch now, so its first read does not replace the
    // palettes set below.
    CHECK_FALSE(exact.show_cached(source));
    helix::PrinterImageFilamentPalette palette{};
    palette.set(0, {0x00ff00, false, true});
    helix::ui::ExactSizeImageTestAccess::palette(exact, palette);
    REQUIRE(shown.size() == 1);

    helix::ui::ExactSizeImageTestAccess::generated(exact, source, palette, false);
    REQUIRE(shown.size() == 2);
    CHECK(shown.back() == source);

    // Later scaled requests for the source are honored again.
    shown.clear();
    exact.show_scaled(source);
    CHECK(shown.size() == 1);
    exact.cancel();
}

TEST_CASE_METHOD(ExactSizeFixture, "a palette that returns to the shown frame releases the hold",
                 "[exact_size_image][filament_image]") {
    // P1 -> P2 -> P1 before the owner refreshes: the frame up is P1's again.
    lv_obj_set_size(img, 60, 60);
    ExactSizeImage exact("PaletteReturnTest", image, record, []() {});
    const std::string& source = kMaskedArt;
    exact.show_cached(source);
    helix::PrinterImageFilamentPalette p1{};
    p1.set(0, {0x00ff00, true, true});
    helix::PrinterImageFilamentPalette p2 = p1;
    p2.set(0, {0xff0000, true, true});
    helix::ui::ExactSizeImageTestAccess::palette(exact, p1);
    const std::string p1_frame = helix::get_cached_printer_image_path(source, 60, 60, p1);
    std::filesystem::create_directories(std::filesystem::path(p1_frame).parent_path());
    { std::ofstream(p1_frame) << "frame"; }
    REQUIRE(exact.show_cached(source));
    REQUIRE(shown.back() == "A:" + p1_frame);

    helix::ui::ExactSizeImageTestAccess::palette(exact, p2);
    helix::ui::ExactSizeImageTestAccess::palette(exact, p1);
    CHECK(exact.show_cached(source));

    // A resize misses the cache and falls back to the scaled source.
    exact.show_scaled(source);
    CHECK(shown.back() == source);
    exact.cancel();
    std::error_code ec;
    std::filesystem::remove(p1_frame, ec);
}

TEST_CASE_METHOD(
    ExactSizeFixture,
    "one generation serves two surfaces and prunes the cache, none for a missing source",
    "[exact_size_image][filament_image][multi_instance]") {
    // Eleven older entries stand in for a session of spool changes; the oldest is still on screen.
    namespace fs = std::filesystem;
    const fs::path dir = helix::get_printer_image_cache_dir();
    fs::create_directories(dir);
    std::vector<fs::path> seeded;
    const auto now = fs::file_time_type::clock::now();
    for (int i = 0; i < 11; ++i) {
        const fs::path entry = dir / ("palette-churn-" + std::to_string(i) + ".bin");
        { std::ofstream(entry) << "frame"; }
        fs::last_write_time(entry, now - std::chrono::hours(24 - i));
        seeded.push_back(entry);
    }
    const fs::path on_screen = seeded.front();

    constexpr int32_t kSide = 60;
    lv_obj_t* img_b = lv_image_create(test_screen());
    lv_obj_t* img_old = lv_image_create(test_screen());
    for (lv_obj_t* obj : {img, img_b}) {
        lv_obj_set_size(obj, kSide, kSide);
    }
    lv_obj_update_layout(test_screen());
    const std::string source = kUnmaskedArt;
    const std::string cache_path = helix::get_cached_printer_image_path(source, kSide, kSide);
    std::error_code ec;
    fs::remove(cache_path, ec);

    const auto set_src = [](lv_obj_t* obj, const std::string& src) {
        lv_image_set_src(obj, src.c_str());
    };
    ExactSizeImage a("ExactSizeImageTestA", image, set_src);
    ExactSizeImage b("ExactSizeImageTestB", [img_b]() { return img_b; }, set_src);
    ExactSizeImage old("ExactSizeImageTestOld", [img_old]() { return img_old; }, set_src);
    helix::ui::ExactSizeImageTestAccess::display(old, img_old, source, "A:" + on_screen.string());

    const size_t before = ExactSizeImage::generations_started();
    a.generate_if_missing("A:assets/images/printers/no-such-printer.png");
    CHECK(ExactSizeImage::generations_started() == before);
    a.generate_if_missing(source);
    b.generate_if_missing(source);
    CHECK(ExactSizeImage::generations_started() - before == 1);

    const std::string exact = "A:" + cache_path;
    const auto shows_exact = [&exact](lv_obj_t* obj) {
        const void* src = lv_image_get_src(obj);
        return src && lv_image_src_get_type(src) == LV_IMAGE_SRC_FILE &&
               exact == static_cast<const char*>(src);
    };
    // A real PNG is resized on a worker, and a sharded sweep keeps every core busy.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!(shows_exact(img) && shows_exact(img_b)) &&
           std::chrono::steady_clock::now() < deadline) {
        helix::ui::UpdateQueue::instance().drain();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(shows_exact(img));
    CHECK(shows_exact(img_b));

    size_t entries = 0;
    for (const auto& e : fs::directory_iterator(dir)) {
        entries += e.is_regular_file() ? 1 : 0;
    }
    CHECK(entries <= 10);
    CHECK(fs::exists(on_screen));
    CHECK(fs::exists(cache_path));

    a.cancel();
    b.cancel();
    old.cancel();
    for (const auto& entry : seeded) {
        fs::remove(entry, ec);
    }
    fs::remove(cache_path, ec);
}
