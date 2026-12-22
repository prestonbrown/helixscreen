// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_select.h"
#include "ui_print_select_card_view.h"
#include "ui_virtual_list.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/scoped_pointer_indev.h"
#include "lvgl/src/display/lv_display_private.h" // inv_areas
#include "lvgl/src/misc/lv_area_private.h"       // lv_area_is_in

#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::PrintSelectCardView;

TEST_CASE("CardView: is_placeholder_thumbnail means an empty path", "[ui][card_view]") {
    CHECK(PrintSelectCardView::is_placeholder_thumbnail(""));
    CHECK_FALSE(PrintSelectCardView::is_placeholder_thumbnail(
        "A:/home/user/.cache/helix/abc123_160x160_ARGB8888.bin"));
    CHECK_FALSE(PrintSelectCardView::is_placeholder_thumbnail("A:/tmp/thumb.png"));
}

TEST_CASE("CardView: has_real_thumbnail finds a file, with or without the A: prefix",
          "[ui][card_view]") {
    CHECK_FALSE(PrintSelectCardView::has_real_thumbnail(""));
    CHECK_FALSE(
        PrintSelectCardView::has_real_thumbnail("A:/tmp/does_not_exist_helix_test_thumb.bin"));

    const auto tmp = std::filesystem::temp_directory_path() / "helix_test_thumb.bin";
    std::ofstream(tmp) << "test";
    CHECK(PrintSelectCardView::has_real_thumbnail("A:" + tmp.string()));
    CHECK(PrintSelectCardView::has_real_thumbnail(tmp.string()));

    std::filesystem::remove(tmp);
    CHECK_FALSE(PrintSelectCardView::has_real_thumbnail("A:" + tmp.string()));
}

namespace {
std::vector<PrintFileData> make_files(int n) {
    std::vector<PrintFileData> files(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) {
        files[static_cast<size_t>(i)].filename = "file_" + std::to_string(i) + ".gcode";
    }
    return files;
}

/// A set-up card view over a 700x400 container.
struct CardViewFixture : LVGLUITestFixture {
    lv_obj_t* container = lv_obj_create(test_screen());
    PrintSelectCardView view;
    const CardDimensions dims{4, 2, 160, 200};

    CardViewFixture() {
        lv_obj_set_size(container, 700, 400);
        lv_obj_set_flex_flow(container, LV_FLEX_FLOW_ROW_WRAP);
        REQUIRE(view.setup(container, [](size_t) {}, nullptr));
        lv_obj_update_layout(container);
    }
    ~CardViewFixture() override {
        view.cleanup();
        lv_obj_delete(container);
    }
};

/// Cards a window needs at the container's current scroll offset.
size_t window_cards(lv_obj_t* container, const CardDimensions& dims, int file_count) {
    const int stride = dims.card_height + lv_obj_get_style_pad_row(container, LV_PART_MAIN);
    const int rows = (file_count + dims.num_columns - 1) / dims.num_columns;
    const auto w =
        helix::ui::compute_window(lv_obj_get_scroll_y(container), lv_obj_get_height(container),
                                  stride, rows, PrintSelectCardView::kBufferRows);
    return static_cast<size_t>(std::min(file_count, w.last * dims.num_columns) -
                               w.first * dims.num_columns);
}

} // namespace

TEST_CASE_METHOD(CardViewFixture, "CardView: a refresh skips a deleted pool card",
                 "[ui][card_view][print_select]") {
    auto files = make_files(8);
    view.populate(files, dims);
    REQUIRE(view.pool_size() > 1);

    // Child 0 is the leading spacer.
    lv_obj_t* doomed = lv_obj_get_child(container, 1);
    lv_obj_t* survivor = lv_obj_get_child(container, 2);
    lv_obj_delete(doomed);
    view.refresh_content(files, dims);

    CHECK_FALSE(lv_obj_is_hidden(survivor));
}

TEST_CASE_METHOD(CardViewFixture,
                 "CardView: a released gradient leaves no card pointing at it, and comes back",
                 "[ui][card_view][print_select]") {
    view.populate(make_files(8), dims);

    auto card_gradients = [&] {
        std::vector<const void*> srcs;
        for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
            if (lv_obj_t* g = lv_obj_find_by_name(
                    lv_obj_get_child(container, static_cast<int32_t>(i)), "gradient_bg"))
                srcs.push_back(lv_image_get_src(g));
        }
        return srcs;
    };
    REQUIRE(card_gradients().size() == view.pool_size());
    REQUIRE(card_gradients().front() != nullptr);

    view.release_gradient();
    for (const void* src : card_gradients())
        CHECK(src == nullptr);

    view.restore_gradient();
    const auto restored = card_gradients();
    const std::set<const void*> distinct(restored.begin(), restored.end());
    CHECK(distinct.size() == 1);
    REQUIRE(distinct.count(nullptr) == 0);
    const auto* buf = static_cast<const lv_draw_buf_t*>(restored.front());
    CHECK(buf->header.w == 160);
    CHECK(buf->header.h == 200);
}

namespace {
std::string fixture_path(const char* name) {
    std::string dir = __FILE__;
    const auto pos = dir.rfind("/tests/unit/");
    dir = pos != std::string::npos ? dir.substr(0, pos) + "/tests/fixtures/" : "tests/fixtures/";
    return "A:" + std::filesystem::absolute(dir + name).string();
}

/// The file path a shown card's thumbnail image points at, "" for none.
std::string card_thumb_src(lv_obj_t* container, size_t file_index) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
        lv_obj_t* card = lv_obj_get_child(container, static_cast<int32_t>(i));
        if (lv_obj_is_hidden(card) ||
            reinterpret_cast<size_t>(lv_obj_get_user_data(card)) != file_index) {
            continue;
        }
        lv_obj_t* img = lv_obj_find_by_name(card, "thumbnail");
        const void* src = img ? lv_image_get_src(img) : nullptr;
        return src && lv_image_src_get_type(src) == LV_IMAGE_SRC_FILE
                   ? static_cast<const char*>(src)
                   : "";
    }
    return "";
}

} // namespace

TEST_CASE_METHOD(CardViewFixture, "CardView: an arrived thumbnail updates only its own card",
                 "[ui][card_view][print_select]") {
    auto files = make_files(20);
    view.populate(files, dims);

    // Two files gain a thumbnail, but only file 3's arrival is reported.
    const std::string thumb = fixture_path("thumb_filters_rgba.png");
    files[1].thumbnail_path = thumb;
    files[3].thumbnail_path = thumb;
    REQUIRE(card_thumb_src(container, 3) != thumb);

    CHECK(view.update_thumbnail(3, files[3]));
    CHECK(card_thumb_src(container, 3) == thumb);
    CHECK(card_thumb_src(container, 1) != thumb);

    // A file no card shows changes nothing.
    files[19].thumbnail_path = thumb;
    CHECK_FALSE(view.update_thumbnail(19, files[19]));
}

TEST_CASE_METHOD(CardViewFixture,
                 "CardView: every shown card names its own file, in order, as the window moves",
                 "[ui][card_view][print_select]") {
    lv_obj_set_style_pad_row(container, 10, LV_PART_MAIN);

    const auto files = make_files(60);
    view.populate(files, dims);

    const int stride = dims.card_height + 10;
    for (int y : {stride, 3 * stride, 2 * stride + 40, 7 * stride, 0, 5 * stride}) {
        CAPTURE(y);
        lv_obj_scroll_to_y(container, y, LV_ANIM_OFF);
        view.update_visible(files, dims);
        lv_obj_update_layout(container);

        const auto w =
            helix::ui::compute_window(lv_obj_get_scroll_y(container), lv_obj_get_height(container),
                                      stride, 15, PrintSelectCardView::kBufferRows);
        int expect = w.first * dims.num_columns;
        for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
            lv_obj_t* card = lv_obj_get_child(container, static_cast<int32_t>(i));
            lv_obj_t* label = lv_obj_find_by_name(card, "filename_label");
            if (!label || lv_obj_is_hidden(card))
                continue;
            CHECK(std::string(lv_label_get_text(label)) == "file_" + std::to_string(expect));
            ++expect;
        }
        CHECK(expect == std::min(60, w.last * dims.num_columns));
    }
}

namespace {
/// Every area the display has queued to redraw.
std::vector<lv_area_t> invalid_areas() {
    lv_display_t* disp = lv_display_get_default();
    return {disp->inv_areas, disp->inv_areas + disp->inv_p};
}

/// The prebuild timer is periodic, which the test harness only runs with a
/// finite repeat count; the tick still ends it once the pool is full.
void lend_prebuild_ticks(const PrintSelectCardView& view) {
    if (lv_timer_t* t = view.prebuild_timer_for_test()) {
        lv_timer_set_repeat_count(t, 1000);
    }
}

/// The shown card for `file_index`.
lv_obj_t* card_for(lv_obj_t* container, size_t file_index) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(container); ++i) {
        lv_obj_t* card = lv_obj_get_child(container, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(card) &&
            reinterpret_cast<size_t>(lv_obj_get_user_data(card)) == file_index) {
            return card;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(CardViewFixture,
                 "CardView: a thumbnail back from a placeholder at the same path is reloaded",
                 "[ui][card_view][print_select]") {
    auto files = make_files(4);
    const std::string thumb = fixture_path("thumb_filters_rgba.png");
    files[1].thumbnail_path = thumb;
    view.populate(files, dims);
    lv_refr_now(nullptr);
    lv_obj_t* card = card_for(container, 1);
    REQUIRE(card != nullptr);
    lv_obj_t* img = lv_obj_find_by_name(card, "thumbnail");
    REQUIRE(img != nullptr);
    REQUIRE(card_thumb_src(container, 1) == thumb);

    // A re-sliced file can land at the same cache path with new dimensions, so
    // the placeholder in between has to drop the old source.
    files[1].thumbnail_path.clear();
    view.refresh_content(files, dims);
    CHECK(lv_image_get_src(img) == nullptr);

    files[1].thumbnail_path = thumb;
    view.refresh_content(files, dims);
    CHECK(card_thumb_src(container, 1) == thumb);
}

namespace {
int count_objects(lv_obj_t* obj) {
    int n = 1;
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        n += count_objects(lv_obj_get_child(obj, static_cast<int32_t>(i)));
    }
    return n;
}

} // namespace

TEST_CASE_METHOD(
    CardViewFixture,
    "CardView: a prebuild builds the first screen a card per tick, so the fill builds none",
    "[ui][card_view][print_select]") {
    const auto files = make_files(20);
    const size_t window = window_cards(container, dims, 20);
    REQUIRE(window > 2);

    view.prebuild(dims, files.size());
    lend_prebuild_ticks(view);
    CHECK(view.is_prebuilding());
    CHECK(view.pool_size() == 0); // nothing is built in the caller's frame
    process_lvgl(120);
    CHECK(view.pool_size() == 1);
    for (int i = 0; i < 100 && view.is_prebuilding(); ++i) {
        process_lvgl(120);
    }
    CHECK_FALSE(view.is_prebuilding());
    CHECK(view.pool_size() == window);

    view.populate(files, dims);
    CHECK(view.pool_size() == window);
}

TEST_CASE_METHOD(CardViewFixture,
                 "CardView: a listing mid-prebuild fills the window, and a stop builds no more",
                 "[ui][card_view][print_select]") {
    const auto files = make_files(20);
    const size_t window = window_cards(container, dims, 20);
    auto run_ticks = [this](int n) {
        for (int i = 0; i < n; ++i) {
            process_lvgl(120);
        }
    };
    auto start_one_card_in = [&] {
        view.prebuild(dims, files.size());
        lend_prebuild_ticks(view);
        run_ticks(1);
        REQUIRE(view.pool_size() == 1);
    };

    start_one_card_in();
    view.populate(files, dims);
    CHECK(view.pool_size() == window);
    run_ticks(5);
    CHECK_FALSE(view.is_prebuilding());
    CHECK(view.pool_size() == window);

    view.cleanup();
    REQUIRE(view.setup(container, [](size_t) {}, nullptr));
    start_one_card_in();
    view.stop_prebuild();
    CHECK_FALSE(view.is_prebuilding());
    run_ticks(10);
    CHECK(view.pool_size() == 1);

    // Cleanup mid-prebuild leaves no tick behind to reach the freed pool.
    view.prebuild(dims, 20);
    lend_prebuild_ticks(view);
    REQUIRE(view.is_prebuilding());
    view.cleanup();
    run_ticks(5);
    CHECK(view.pool_size() == 0);
}

TEST_CASE_METHOD(CardViewFixture,
                 "CardView: a held file opens its hold action, a slow tap on a folder opens it",
                 "[ui][card_view][print_select][tap_hold]") {
    std::vector<size_t> taps;
    std::vector<size_t> holds;
    REQUIRE(view.setup(container, [&taps](size_t i) { taps.push_back(i); }, nullptr));
    view.set_on_file_long_press([&holds](size_t i) { holds.push_back(i); });
    auto files = make_files(8);
    files[2].is_dir = true;
    view.populate(files, dims);
    lv_obj_update_layout(test_screen());

    lv_obj_t* card = card_for(container, 1);
    REQUIRE(card != nullptr);
    lv_area_t a;
    lv_obj_get_coords(card, &a);
    const int x = (a.x1 + a.x2) / 2, y = (a.y1 + a.y2) / 2;
    helix_test::ScopedPointerIndev finger;

    finger.press(x, y);
    finger.hold(finger.long_press_hold_ms());
    finger.release(x, y);
    CHECK(holds == std::vector<size_t>{1});
    CHECK(taps.empty());

    finger.press(x, y);
    finger.release(x, y);
    CHECK(taps == std::vector<size_t>{1});
    CHECK(holds.size() == 1);

    // A folder has no hold action, so a slow tap on it still opens it.
    lv_obj_t* folder = card_for(container, 2);
    REQUIRE(folder != nullptr);
    lv_obj_get_coords(folder, &a);
    const int fx = (a.x1 + a.x2) / 2, fy = (a.y1 + a.y2) / 2;
    finger.press(fx, fy);
    finger.hold(600);
    finger.release(fx, fy);
    CHECK(taps == std::vector<size_t>{1, 2});
    CHECK(holds.size() == 1);
}
