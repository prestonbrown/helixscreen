// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../src/ui/panel_widgets/exact_size_image.h"
#include "../lvgl_test_fixture.h"
#include "core/update_queue.h"
#include "image_cache_env.h"
#include "prerendered_images.h"
#include "printer_image_manager.h"
#include "thumbnail_processor.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <image/lv_image_decoder_private.h>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "../catch_amalgamated.hpp"

// ExactSizeImage: when a cache generation starts, and when it may not.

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

// A file rewritten under the same path shows its new pixels with the image cache on.
//
// LVGL keys a decoded file by its path, so every writer that replaces a displayed file
// has to forget the old copy.

namespace fs = std::filesystem;

namespace {

struct GoodTierCache {
    GoodTierCache() {
        helix::apply_image_cache_bytes(helix::image_cache_bytes(helix::kImageCacheGoodTierKb));
    }
    ~GoodTierCache() {
        helix::apply_image_cache_bytes(0);
    }
};

struct TempDir {
    fs::path path;
    TempDir() {
        path = fs::temp_directory_path() /
               ("helix_stale_" +
                std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        fs::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

/// A 4x4 24-bit BMP of one color.
void write_bmp(const std::string& path, uint8_t r, uint8_t g, uint8_t b) {
    std::vector<uint8_t> bmp(54 + 4 * 12, 0);
    const uint32_t size = static_cast<uint32_t>(bmp.size());
    bmp[0] = 'B';
    bmp[1] = 'M';
    bmp[2] = size & 0xFF;
    bmp[10] = 54;
    bmp[14] = 40;
    bmp[18] = 4;
    bmp[22] = 4;
    bmp[26] = 1;
    bmp[28] = 24;
    for (size_t i = 54; i < bmp.size(); i += 3) {
        bmp[i] = b;
        bmp[i + 1] = g;
        bmp[i + 2] = r;
    }
    std::ofstream(path, std::ios::binary)
        .write(reinterpret_cast<const char*>(bmp.data()), static_cast<std::streamsize>(bmp.size()));
}

/// A checksum of the pixels LVGL hands back for `lvgl_path`: the cached copy when it has one.
uint64_t decoded_checksum(const std::string& lvgl_path) {
    lv_image_decoder_dsc_t dsc{};
    if (lv_image_decoder_open(&dsc, lvgl_path.c_str(), nullptr) != LV_RESULT_OK || !dsc.decoded) {
        return 0;
    }
    uint64_t sum = 1469598103934665603ull;
    for (uint32_t i = 0; i < dsc.decoded->data_size; ++i) {
        sum = (sum ^ dsc.decoded->data[i]) * 1099511628211ull;
    }
    lv_image_decoder_close(&dsc);
    return sum;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Image cache: re-importing a printer image shows the new pixels",
                 "[image_cache][stale]") {
    GoodTierCache cache;
    TempDir tmp;
    auto& pim = helix::PrinterImageManager::instance();
    pim.init(tmp.path.string());
    const std::string source = (tmp.path / "stale-printer.bmp").string();

    write_bmp(source, 200, 20, 20);
    REQUIRE(pim.import_image(source).success);
    const std::string shown = "A:" + pim.get_custom_dir() + "stale-printer-300.bin";
    const uint64_t red = decoded_checksum(shown);
    REQUIRE(red != 0);
    REQUIRE(decoded_checksum(shown) == red);

    write_bmp(source, 20, 20, 200);
    REQUIRE(pim.import_image(source).success);
    CHECK(decoded_checksum(shown) != red);
}
