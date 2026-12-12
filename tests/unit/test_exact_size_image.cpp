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

TEST_CASE_METHOD(LVGLTestFixture,
                 "palette refresh retains the image until its replacement is ready",
                 "[exact_size_image][filament_image]") {
    // Not laid out: no generation starts, so only the palette hold is exercised.
    lv_obj_t* img = lv_image_create(test_screen());
    std::vector<std::string> shown;
    int refreshes = 0;
    const bool owner_refresh = GENERATE(true, false);
    const std::function<void()> refresh =
        owner_refresh ? std::function<void()>([&]() { ++refreshes; }) : std::function<void()>{};
    {
        ExactSizeImage exact(
            "PaletteTest", [img]() { return img; },
            [&](lv_obj_t*, const std::string& source) { shown.push_back(source); }, refresh);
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
    lv_obj_delete(img);
}

TEST_CASE_METHOD(LVGLTestFixture, "a failed palette generation falls back to the plain source",
                 "[exact_size_image][filament_image]") {
    // A full or read-only cache dir fails the new palette's generation; the old
    // palette's frame (a spool since unloaded) must not stay up.
    lv_obj_t* img = lv_image_create(test_screen());
    std::vector<std::string> shown;
    {
        ExactSizeImage exact(
            "PaletteFailTest", [img]() { return img; },
            [&](lv_obj_t*, const std::string& source) { shown.push_back(source); });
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
    lv_obj_delete(img);
}

TEST_CASE_METHOD(LVGLTestFixture, "a palette that returns to the shown frame releases the hold",
                 "[exact_size_image][filament_image]") {
    // P1 -> P2 -> P1 before the owner refreshes: the frame up is P1's again.
    lv_obj_t* img = lv_image_create(test_screen());
    lv_obj_set_size(img, 60, 60);
    std::vector<std::string> shown;
    {
        ExactSizeImage exact(
            "PaletteReturnTest", [img]() { return img; },
            [&](lv_obj_t*, const std::string& source) { shown.push_back(source); }, []() {});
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
    lv_obj_delete(img);
}

TEST_CASE_METHOD(LVGLTestFixture, "a palette change holds nothing on art without a mask",
                 "[exact_size_image][filament_image]") {
    lv_obj_t* img = lv_image_create(test_screen());
    std::vector<std::string> shown;
    {
        ExactSizeImage exact(
            "PaletteNoMaskTest", [img]() { return img; },
            [&](lv_obj_t*, const std::string& source) { shown.push_back(source); });
        helix::ui::ExactSizeImageTestAccess::display(exact, img, kUnmaskedArt);
        helix::PrinterImageFilamentPalette palette{};
        palette.set(0, {0x00ff00, true, true});
        helix::ui::ExactSizeImageTestAccess::palette(exact, palette);
        exact.show_scaled(kUnmaskedArt);
        CHECK(shown.back() == kUnmaskedArt);
        exact.cancel();
    }
    lv_obj_delete(img);
}

namespace {

/// A generation decodes and resizes a real PNG on a worker thread; a sharded
/// sweep keeps every core busy, so the wait is generous.
constexpr auto kGenerationBudget = std::chrono::seconds(30);

constexpr int32_t kSide = 60;

/// Poll the disk only. Draining the UpdateQueue would deliver a running
/// generation's result, which is what frees the slot a missing source took.
bool file_appears(const std::string& path, std::chrono::seconds budget) {
    const auto deadline = std::chrono::steady_clock::now() + budget;
    while (std::chrono::steady_clock::now() < deadline) {
        if (std::filesystem::exists(path)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return std::filesystem::exists(path);
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a source that is not on disk starts no generation and holds no slot",
                 "[exact_size_image]") {
    lv_obj_t* img = lv_image_create(test_screen());
    lv_obj_set_size(img, kSide, kSide);
    lv_obj_update_layout(img);

    {
        ExactSizeImage exact(
            "ExactSizeImageTest", [img]() { return img; },
            [](lv_obj_t* obj, const std::string& src) { lv_image_set_src(obj, src.c_str()); });

        const std::string real = "A:assets/images/printers/generic-corexy.png";
        const std::string cache_path = helix::get_cached_printer_image_path(real, kSide, kSide);
        std::error_code ec;
        std::filesystem::remove(cache_path, ec);

        // A generation for the missing source would take the one slot, and the
        // real source's request would wait for its result to be delivered.
        exact.generate_if_missing("A:assets/images/printers/no-such-printer.png");
        exact.generate_if_missing(real);
        CHECK(file_appears(cache_path, kGenerationBudget));

        helix::ui::UpdateQueue::instance().drain();
        exact.cancel();
        std::filesystem::remove(cache_path, ec);
    }
    lv_obj_delete(img);
}

TEST_CASE_METHOD(LVGLTestFixture, "two surfaces asking for one copy share one generation",
                 "[exact_size_image][multi_instance]") {
    // Two printer image copies the same size ask for the same cache entry.
    lv_obj_t* img_a = lv_image_create(test_screen());
    lv_obj_t* img_b = lv_image_create(test_screen());
    for (lv_obj_t* img : {img_a, img_b}) {
        lv_obj_set_size(img, kSide, kSide);
    }
    lv_obj_update_layout(test_screen());

    const auto set_src = [](lv_obj_t* obj, const std::string& src) {
        lv_image_set_src(obj, src.c_str());
    };
    const std::string source = "A:assets/images/printers/generic-corexy.png";
    const std::string cache_path = helix::get_cached_printer_image_path(source, kSide, kSide);
    std::error_code ec;
    std::filesystem::remove(cache_path, ec);
    {
        ExactSizeImage a("ExactSizeImageTestA", [img_a]() { return img_a; }, set_src);
        ExactSizeImage b("ExactSizeImageTestB", [img_b]() { return img_b; }, set_src);

        const size_t before = ExactSizeImage::generations_started();
        a.generate_if_missing(source);
        b.generate_if_missing(source);
        CHECK(ExactSizeImage::generations_started() - before == 1);

        // The one result reaches both surfaces.
        const std::string exact = "A:" + cache_path;
        const auto shows_exact = [&exact](lv_obj_t* img) {
            const void* src = lv_image_get_src(img);
            return src && lv_image_src_get_type(src) == LV_IMAGE_SRC_FILE &&
                   exact == static_cast<const char*>(src);
        };
        const auto deadline = std::chrono::steady_clock::now() + kGenerationBudget;
        while (!(shows_exact(img_a) && shows_exact(img_b)) &&
               std::chrono::steady_clock::now() < deadline) {
            helix::ui::UpdateQueue::instance().drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(shows_exact(img_a));
        CHECK(shows_exact(img_b));
        a.cancel();
        b.cancel();
    }
    std::filesystem::remove(cache_path, ec);
    lv_obj_delete(img_a);
    lv_obj_delete(img_b);
}

TEST_CASE_METHOD(LVGLTestFixture, "palette churn leaves the cache within its budget",
                 "[exact_size_image][filament_image]") {
    // Every palette writes its own entry. Eleven older entries stand in for a
    // session of spool changes; the oldest is still on another surface.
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

    lv_obj_t* img_a = lv_image_create(test_screen());
    lv_obj_t* img_b = lv_image_create(test_screen());
    lv_obj_set_size(img_a, kSide, kSide);
    lv_obj_update_layout(test_screen());
    const std::string source = kUnmaskedArt;
    const std::string cache_path = helix::get_cached_printer_image_path(source, kSide, kSide);
    std::error_code ec;
    fs::remove(cache_path, ec);
    {
        const auto set_src = [](lv_obj_t* obj, const std::string& src) {
            lv_image_set_src(obj, src.c_str());
        };
        ExactSizeImage a("PruneTestA", [img_a]() { return img_a; }, set_src);
        ExactSizeImage b("PruneTestB", [img_b]() { return img_b; }, set_src);
        helix::ui::ExactSizeImageTestAccess::display(b, img_b, source, "A:" + on_screen.string());

        a.generate_if_missing(source);
        const std::string exact = "A:" + cache_path;
        const auto deadline = std::chrono::steady_clock::now() + kGenerationBudget;
        const auto shows_exact = [&]() {
            const void* src = lv_image_get_src(img_a);
            return src && lv_image_src_get_type(src) == LV_IMAGE_SRC_FILE &&
                   exact == static_cast<const char*>(src);
        };
        while (!shows_exact() && std::chrono::steady_clock::now() < deadline) {
            helix::ui::UpdateQueue::instance().drain();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(shows_exact());

        size_t entries = 0;
        for (const auto& e : fs::directory_iterator(dir))
            entries += e.is_regular_file() ? 1 : 0;
        CHECK(entries <= 10);
        CHECK(fs::exists(on_screen));
        CHECK(fs::exists(cache_path));
        a.cancel();
        b.cancel();
    }
    for (const auto& entry : seeded)
        fs::remove(entry, ec);
    fs::remove(cache_path, ec);
    lv_obj_delete(img_a);
    lv_obj_delete(img_b);
}
