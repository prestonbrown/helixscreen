// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ui_carousel.cpp
 * @brief Unit tests for ui_carousel XML widget
 *
 * Tests carousel creation, state management, and tile management.
 */

#include "ui_carousel.h"

#include "../lvgl_test_fixture.h"
#include "../test_helpers/widget_in_tree.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"

#include <vector>

#include "../catch_amalgamated.hpp"

// Needed to access lv_timer_t internals for direct callback invocation in tests
#include "core/subject.h"
#include "lib/lvgl/src/misc/lv_timer_private.h"

namespace {

/// A carousel from the real create function, holding @p items pages.
lv_obj_t* carousel_with(lv_obj_t* parent, int items) {
    lv_obj_t* carousel = ui_carousel_create_obj(parent);
    for (int i = 0; i < items; i++) {
        ui_carousel_add_item(carousel, lv_obj_create(parent));
    }
    return carousel;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Carousel goto_page clamps or wraps and publishes the page",
                 "[carousel][wrap][edge]") {
    const struct {
        int items;
        bool wrap;
        int target;
        int page;
    } rows[] = {
        {3, false, 1, 1}, {3, false, 2, 2}, {3, false, -5, 0}, {3, false, 99, 2},
        {3, true, 3, 0},  {3, true, -1, 2}, {3, true, 7, 1},   {3, true, -4, 2},
        {1, false, 1, 0}, {1, true, 1, 0},  {0, false, 0, 0},
    };
    for (const auto& row : rows) {
        CAPTURE(row.items, row.wrap, row.target);
        lv_obj_t* carousel = carousel_with(test_screen(), row.items);
        CarouselState* state = ui_carousel_get_state(carousel);
        REQUIRE(state != nullptr);
        state->wrap = row.wrap;
        helix::Subject subject;
        subject.init_int(0);
        state->page_subject = &subject;

        ui_carousel_goto_page(carousel, row.target, false);
        CHECK(ui_carousel_get_page_count(carousel) == row.items);
        CHECK(ui_carousel_get_current_page(carousel) == row.page);
        CHECK(lv_subject_get_int(&subject) == row.page);

        state->page_subject = nullptr;
        subject.reset();
        lv_obj_delete(carousel);
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "Carousel indicator dots follow the real page count",
                 "[carousel][real_page_count]") {
    lv_obj_t* carousel = carousel_with(test_screen(), 5);
    CarouselState* state = ui_carousel_get_state(carousel);
    state->wrap = false;
    const auto dot_opa = [state](int i) {
        return lv_obj_get_style_bg_opa(lv_obj_get_child(state->indicator_row, i), LV_PART_MAIN);
    };
    REQUIRE(lv_obj_get_child_count(state->indicator_row) == 5);
    CHECK(dot_opa(0) == LV_OPA_COVER);
    ui_carousel_goto_page(carousel, 1, false);
    CHECK(dot_opa(0) < LV_OPA_COVER);
    CHECK(dot_opa(1) == LV_OPA_COVER);

    const struct {
        int real;
        int dots;
    } rows[] = {{3, 3}, {2, 2}, {-1, 5}};
    for (const auto& row : rows) {
        CAPTURE(row.real);
        ui_carousel_set_real_page_count(carousel, row.real);
        CHECK(static_cast<int>(lv_obj_get_child_count(state->indicator_row)) == row.dots);
        // goto_page stops at the last real page.
        ui_carousel_goto_page(carousel, 4, false);
        CHECK(ui_carousel_get_current_page(carousel) == row.dots - 1);
    }

    // A carousel without an indicator row rebuilds nothing.
    lv_obj_delete(state->indicator_row);
    state->indicator_row = nullptr;
    ui_carousel_rebuild_indicators(carousel);
    CHECK(ui_carousel_get_page_count(carousel) == 5);
}

TEST_CASE_METHOD(LVGLTestFixture, "Carousel auto-advance timer", "[carousel][timer]") {
    lv_obj_t* carousel = carousel_with(test_screen(), 3);
    CarouselState* cs = ui_carousel_get_state(carousel);

    cs->auto_scroll_ms = 0;
    ui_carousel_start_auto_advance(carousel);
    REQUIRE(cs->auto_timer == nullptr);

    cs->auto_scroll_ms = 1000;
    ui_carousel_start_auto_advance(carousel);
    REQUIRE(cs->auto_timer != nullptr);
    REQUIRE(cs->auto_timer->timer_cb != nullptr);
    // The callback is called by hand: lv_timer_handler_safe() skips repeating timers in tests.
    const auto fire = [cs] { cs->auto_timer->timer_cb(cs->auto_timer); };
    fire();
    CHECK(cs->current_page == 1);
    cs->user_touching = true;
    fire();
    CHECK(cs->current_page == 1);
    cs->user_touching = false;
    fire();
    CHECK(cs->current_page == 2);
    ui_carousel_stop_auto_advance(carousel);
    CHECK(cs->auto_timer == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "remove_item drops the tile and keeps the page in range",
                 "[carousel][remove_item]") {
    const struct {
        const char* name;
        int items;
        int start;
        int remove;
        int count;
        int page;
    } rows[] = {
        {"first of three", 3, 0, 0, 2, 0},         {"middle of three", 3, 0, 1, 2, 0},
        {"last, while showing it", 3, 2, 2, 2, 1}, {"the only page", 1, 0, 0, 0, 0},
        {"index below range", 1, 0, -1, 1, 0},     {"index above range", 1, 0, 5, 1, 0},
    };
    for (const auto& row : rows) {
        INFO(row.name);
        lv_obj_t* carousel = carousel_with(test_screen(), row.items);
        CarouselState* state = ui_carousel_get_state(carousel);
        state->wrap = false;
        helix::Subject subject;
        subject.init_int(0);
        state->page_subject = &subject;
        ui_carousel_goto_page(carousel, row.start, false);

        ui_carousel_remove_item(carousel, row.remove);
        CHECK(ui_carousel_get_page_count(carousel) == row.count);
        CHECK(static_cast<int>(state->real_tiles.size()) == row.count);
        CHECK(state->current_page == row.page);
        CHECK(lv_subject_get_int(&subject) == row.page);
        // One page or none shows no dots.
        CHECK(static_cast<int>(lv_obj_get_child_count(state->indicator_row)) ==
              (row.count > 1 ? row.count : 0));

        state->page_subject = nullptr;
        subject.reset();
        lv_obj_delete(carousel);
    }
}

// set_bubble_events tests

namespace {

int g_released_count = 0;

void count_released(lv_event_t* /*e*/) {
    ++g_released_count;
}

/// True when a RELEASED sent to @p page reaches the object count_released is
/// registered on.
bool reaches_counter(lv_obj_t* page) {
    const int before = g_released_count;
    lv_obj_send_event(page, LV_EVENT_RELEASED, nullptr);
    return g_released_count == before + 1;
}

lv_obj_t* add_bubbling_page(lv_obj_t* carousel, lv_obj_t* screen) {
    lv_obj_t* page = lv_obj_create(screen);
    lv_obj_set_event_bubble(page, true);
    ui_carousel_add_item(carousel, page);
    return page;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "a bubbling carousel routes page events to its parent at every page count",
                 "[carousel][bubble]") {
    lv_obj_t* parent = lv_obj_create(test_screen());
    lv_obj_add_event_cb(parent, count_released, LV_EVENT_RELEASED, nullptr);
    lv_obj_t* carousel = ui_carousel_create_obj(parent);
    helix::ui::carousel_set_bubble_events(carousel, true);

    lv_obj_t* first = add_bubbling_page(carousel, test_screen());
    ui_carousel_set_real_page_count(carousel, 1);
    CHECK(reaches_counter(first));

    // A second page switches the tiles to capturing input for the swipe; the
    // setting holds through that switch.
    lv_obj_t* second = add_bubbling_page(carousel, test_screen());
    ui_carousel_set_real_page_count(carousel, 2);
    CHECK(reaches_counter(first));
    CHECK(reaches_counter(second));

    // A page added after the count was set bubbles from add_item alone, before
    // any count update; then a removal rebuilds too.
    lv_obj_t* third = add_bubbling_page(carousel, test_screen());
    CHECK(reaches_counter(third));
    ui_carousel_set_real_page_count(carousel, 3);
    CHECK(reaches_counter(third));
    ui_carousel_remove_item(carousel, 2);
    CHECK(reaches_counter(first));
    CHECK(reaches_counter(second));
}

TEST_CASE_METHOD(LVGLTestFixture, "a default multi-page carousel keeps page events to itself",
                 "[carousel][bubble]") {
    lv_obj_t* carousel = ui_carousel_create_obj(test_screen());

    lv_obj_t* first = add_bubbling_page(carousel, test_screen());
    add_bubbling_page(carousel, test_screen());
    ui_carousel_set_real_page_count(carousel, 2);
    // Counted on the scroll container, the tile's own parent: the carousel
    // object never bubbles by default, so a count further up could not tell
    // whether the tile kept the event.
    lv_obj_add_event_cb(ui_carousel_get_state(carousel)->scroll_container, count_released,
                        LV_EVENT_RELEASED, nullptr);
    CHECK_FALSE(reaches_counter(first));
}

// Swipe policy tests

namespace {

lv_obj_t* carousel_with_pages(lv_obj_t* screen, int pages) {
    lv_obj_t* carousel = ui_carousel_create_obj(screen);
    for (int i = 0; i < pages; i++) {
        ui_carousel_add_item(carousel, lv_obj_create(screen));
    }
    return carousel;
}

/// Swipeable: the scroll container scrolls, horizontally.
bool swipe_live(lv_obj_t* carousel) {
    lv_obj_t* scroll = ui_carousel_get_state(carousel)->scroll_container;
    return lv_obj_is_scrollable(scroll) && lv_obj_get_scroll_dir(scroll) == LV_DIR_HOR;
}

/// Not swipeable: the scroll container neither scrolls nor has a direction.
bool swipe_off(lv_obj_t* carousel) {
    lv_obj_t* scroll = ui_carousel_get_state(carousel)->scroll_container;
    return !lv_obj_is_scrollable(scroll) && lv_obj_get_scroll_dir(scroll) == LV_DIR_NONE;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "changing the swipe or bubbling leaves the indicator dots in place",
                 "[carousel][swipe]") {
    using helix::ui::CarouselSwipe;
    lv_obj_t* carousel = carousel_with_pages(test_screen(), 2);
    CarouselState* state = ui_carousel_get_state(carousel);

    auto dots = [state]() {
        std::vector<lv_obj_t*> children;
        for (uint32_t i = 0; i < lv_obj_get_child_count(state->indicator_row); i++) {
            children.push_back(lv_obj_get_child(state->indicator_row, static_cast<int32_t>(i)));
        }
        return children;
    };
    const std::vector<lv_obj_t*> original = dots();
    REQUIRE(original.size() == 2);

    // These run inside input dispatch whenever an edit gesture locks or
    // releases the swipe, so they write flags and nothing else.
    helix::ui::carousel_set_swipe(carousel, CarouselSwipe::Disabled);
    REQUIRE(swipe_off(carousel));
    CHECK(dots() == original);

    helix::ui::carousel_set_swipe(carousel, CarouselSwipe::Auto);
    REQUIRE(swipe_live(carousel));
    CHECK(dots() == original);

    helix::ui::carousel_set_bubble_events(carousel, true);
    REQUIRE(lv_obj_is_event_bubble(state->real_tiles[0]));
    CHECK(dots() == original);
}

TEST_CASE_METHOD(LVGLTestFixture, "the swipe policy holds through page-count changes",
                 "[carousel][swipe]") {
    using helix::ui::CarouselSwipe;

    SECTION("Auto, the default, follows the reachable tiles") {
        lv_obj_t* carousel = carousel_with_pages(test_screen(), 0);
        CHECK(swipe_off(carousel));
        ui_carousel_add_item(carousel, lv_obj_create(test_screen()));
        CHECK(swipe_off(carousel));
        ui_carousel_add_item(carousel, lv_obj_create(test_screen()));
        CHECK(swipe_live(carousel));
        // A tile past the page count stays swipeable while it is reachable: the
        // home panel's next-page slot rides on one.
        ui_carousel_set_real_page_count(carousel, 1);
        CHECK(swipe_live(carousel));
        helix::ui::carousel_set_trailing_tiles_reachable(carousel, false);
        CHECK(swipe_off(carousel));
    }

    SECTION("Disabled keeps a carousel still past one page") {
        lv_obj_t* carousel = carousel_with_pages(test_screen(), 1);
        helix::ui::carousel_set_swipe(carousel, CarouselSwipe::Disabled);
        ui_carousel_add_item(carousel, lv_obj_create(test_screen()));
        CHECK(swipe_off(carousel));
        ui_carousel_set_real_page_count(carousel, 2);
        CHECK(swipe_off(carousel));
        ui_carousel_add_item(carousel, lv_obj_create(test_screen()));
        ui_carousel_set_real_page_count(carousel, -1);
        ui_carousel_remove_item(carousel, 0);
        CHECK(swipe_off(carousel));
    }
}

// Page tracking across programmatic and settled scrolls

namespace {

void record_published(lv_observer_t* observer, lv_subject_t* subject) {
    auto* published = static_cast<std::vector<int>*>(lv_observer_get_user_data(observer));
    published->push_back(lv_subject_get_int(subject));
}

/// A four-tile carousel filling the test screen, with a page subject that
/// records every value published to it.
struct RecordedCarousel {
    lv_obj_t* carousel = nullptr;
    CarouselState* state = nullptr;
    helix::Subject subject{};
    std::vector<int> published;
    int32_t page_w = 0;

    explicit RecordedCarousel(lv_obj_t* screen) {
        carousel = ui_carousel_create_obj(screen);
        state = ui_carousel_get_state(carousel);
        REQUIRE(state != nullptr);
        state->wrap = false;
        for (int i = 0; i < 4; i++) {
            ui_carousel_add_item(carousel, lv_obj_create(screen));
        }
        lv_obj_update_layout(carousel);
        page_w = lv_obj_get_content_width(state->scroll_container);
        REQUIRE(page_w > 0);

        subject.init_int(0);
        state->page_subject = &subject;
        lv_subject_add_observer(&subject, record_published, &published);
        published.clear(); // adding the observer reports the current value once
    }

    ~RecordedCarousel() {
        state->page_subject = nullptr;
        subject.reset();
    }

    RecordedCarousel(const RecordedCarousel&) = delete;
    RecordedCarousel& operator=(const RecordedCarousel&) = delete;

    int32_t scroll_x() const {
        return lv_obj_get_scroll_x(state->scroll_container);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "an animated goto replacing one in flight publishes only the pages it set",
                 "[carousel][goto]") {
    RecordedCarousel rc(test_screen());

    ui_carousel_goto_page(rc.carousel, 3, true);
    for (int step = 0; step < 100 && rc.scroll_x() < rc.page_w; ++step) {
        process_lvgl(5);
    }
    // In flight over page 1: the offset the replaced animation reports belongs
    // to neither the page it was heading for nor the page the next goto sets.
    REQUIRE(rc.scroll_x() >= rc.page_w);
    REQUIRE(rc.scroll_x() < 2 * rc.page_w);

    ui_carousel_goto_page(rc.carousel, 0, true);
    process_lvgl(600); // the second animation runs out and sends its own SCROLL_END

    CHECK(rc.published == std::vector<int>{3, 0});
    CHECK(ui_carousel_get_current_page(rc.carousel) == 0);
    CHECK(rc.scroll_x() == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "a swipe that interrupts an animated goto still settles the page",
                 "[carousel][goto]") {
    RecordedCarousel rc(test_screen());

    ui_carousel_goto_page(rc.carousel, 3, true);
    for (int step = 0; step < 100 && rc.scroll_x() < rc.page_w; ++step) {
        process_lvgl(5);
    }
    REQUIRE(rc.scroll_x() >= rc.page_w); // the animation is in flight

    // A drag taking over the scroll container: LVGL's indev stops the running
    // scroll animation, then the swipe moves the offset and ends with its own
    // SCROLL_END. Neither passes through a carousel goto.
    lv_obj_stop_scroll_anim(rc.state->scroll_container);
    lv_obj_scroll_to_x(rc.state->scroll_container, 2 * rc.page_w, LV_ANIM_OFF);

    CHECK(ui_carousel_get_current_page(rc.carousel) == 2);
    REQUIRE_FALSE(rc.published.empty());
    CHECK(rc.published.back() == 2);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "a scroll settling beside a page boundary reports the nearest page",
                 "[carousel][scroll_end]") {
    RecordedCarousel rc(test_screen());
    lv_obj_t* scroll = rc.state->scroll_container;

    // A few px short of page 2 is page 2...
    lv_obj_scroll_to_x(scroll, 2 * rc.page_w - 3, LV_ANIM_OFF);
    REQUIRE(rc.scroll_x() == 2 * rc.page_w - 3);
    CHECK(ui_carousel_get_current_page(rc.carousel) == 2);
    CHECK(lv_subject_get_int(&rc.subject) == 2);

    // ...and a few px past page 1 is page 1.
    lv_obj_scroll_to_x(scroll, rc.page_w + 3, LV_ANIM_OFF);
    REQUIRE(rc.scroll_x() == rc.page_w + 3);
    CHECK(ui_carousel_get_current_page(rc.carousel) == 1);
    CHECK(lv_subject_get_int(&rc.subject) == 1);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "goto_tile reaches the tile past the last page while goto_page stops at it",
                 "[carousel][goto]") {
    RecordedCarousel rc(test_screen());
    ui_carousel_set_real_page_count(rc.carousel, 3); // the fourth tile is past the last page

    SECTION("without wrap, each clamps to its own count") {
        helix::ui::carousel_goto_tile(rc.carousel, 3, false);
        CHECK(ui_carousel_get_current_page(rc.carousel) == 3);
        CHECK(lv_subject_get_int(&rc.subject) == 3);
        CHECK(rc.scroll_x() == 3 * rc.page_w);

        ui_carousel_goto_page(rc.carousel, 3, false);
        CHECK(ui_carousel_get_current_page(rc.carousel) == 2);
        CHECK(lv_subject_get_int(&rc.subject) == 2);
        CHECK(rc.scroll_x() == 2 * rc.page_w);

        helix::ui::carousel_goto_tile(rc.carousel, 9, false);
        CHECK(ui_carousel_get_current_page(rc.carousel) == 3);
    }

    SECTION("with wrap, each wraps over its own count") {
        rc.state->wrap = true;
        helix::ui::carousel_goto_tile(rc.carousel, 5, false); // 5 wraps over 4 tiles
        CHECK(ui_carousel_get_current_page(rc.carousel) == 1);
        ui_carousel_goto_page(rc.carousel, 5, false); // 5 wraps over 3 pages
        CHECK(ui_carousel_get_current_page(rc.carousel) == 2);
        helix::ui::carousel_goto_tile(rc.carousel, -1, false);
        CHECK(ui_carousel_get_current_page(rc.carousel) == 3);
    }
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "a tile past the last page out of reach takes no goto and leaves the swipe no room",
    "[carousel][goto]") {
    RecordedCarousel rc(test_screen());
    ui_carousel_set_real_page_count(rc.carousel, 3); // the fourth tile is past the last page
    lv_obj_t* scroll = rc.state->scroll_container;

    helix::ui::carousel_set_trailing_tiles_reachable(rc.carousel, false);
    helix::ui::carousel_goto_tile(rc.carousel, 3, false);
    CHECK(ui_carousel_get_current_page(rc.carousel) == 2);
    CHECK(lv_subject_get_int(&rc.subject) == 2);
    CHECK(rc.scroll_x() == 2 * rc.page_w);
    // On the last page, a swipe toward the next tile has nothing left to scroll.
    lv_obj_update_layout(rc.carousel);
    CHECK(lv_obj_get_scroll_right(scroll) <= 0);

    // Back in reach, the tile is a goto away again.
    helix::ui::carousel_set_trailing_tiles_reachable(rc.carousel, true);
    lv_obj_update_layout(rc.carousel);
    CHECK(lv_obj_get_scroll_right(scroll) == rc.page_w);
    helix::ui::carousel_goto_tile(rc.carousel, 3, false);
    CHECK(ui_carousel_get_current_page(rc.carousel) == 3);
    CHECK(rc.scroll_x() == 3 * rc.page_w);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "taking the tiles past the last page out of reach moves no page and stops no "
                 "slide",
                 "[carousel][goto]") {
    RecordedCarousel rc(test_screen());
    ui_carousel_set_real_page_count(rc.carousel, 3); // the fourth tile is past the last page
    lv_obj_t* scroll = rc.state->scroll_container;

    // On the tile past the last page, a goto starts the slide back to a page,
    // and the tiles past the pages go out of reach under it.
    helix::ui::carousel_goto_tile(rc.carousel, 3, false);
    ui_carousel_goto_page(rc.carousel, 1, /*animate=*/true);
    REQUIRE(lv_anim_get(scroll, nullptr) != nullptr);
    rc.published.clear();

    helix::ui::carousel_set_trailing_tiles_reachable(rc.carousel, false);

    // Flags only: the tile hides, the page stands with nothing published, and
    // the slide runs on to its page.
    CHECK(lv_obj_is_hidden(rc.state->real_tiles[3]));
    CHECK(ui_carousel_get_current_page(rc.carousel) == 1);
    CHECK(rc.published.empty());
    CHECK(lv_anim_get(scroll, nullptr) != nullptr);
    for (int step = 0; step < 100 && lv_anim_get(scroll, nullptr) != nullptr; ++step) {
        process_lvgl(20);
    }
    REQUIRE(lv_anim_get(scroll, nullptr) == nullptr);
    CHECK(ui_carousel_get_current_page(rc.carousel) == 1);
    CHECK(rc.scroll_x() == rc.page_w);
}

// Pages written as XML children

TEST_CASE_METHOD(LVGLTestFixture, "each XML child of a carousel is a page in its own tile",
                 "[carousel][xml]") {
    ui_carousel_init();
    REQUIRE(lv_xml_register_component_from_data(
                "carousel_xml_pages_probe",
                "<component><view name=\"root\">"
                "<ui_carousel name=\"c\" width=\"200\" height=\"100\" bubble_events=\"true\">"
                "<lv_obj name=\"first\"><lv_label name=\"inside\"/></lv_obj>"
                "<lv_label name=\"second\"/>"
                "</ui_carousel>"
                "</view></component>") == LV_RESULT_OK);
    auto* root =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "carousel_xml_pages_probe", nullptr));
    REQUIRE(root != nullptr);
    lv_obj_t* carousel = lv_obj_find_by_name(root, "c");
    CarouselState* state = ui_carousel_get_state(carousel);
    REQUIRE(state != nullptr);

    REQUIRE(ui_carousel_get_page_count(carousel) == 2);
    lv_obj_t* first = lv_obj_find_by_name(root, "first");
    lv_obj_t* second = lv_obj_find_by_name(root, "second");
    CHECK(lv_obj_get_parent(first) == state->real_tiles[0]);
    CHECK(lv_obj_get_parent(second) == state->real_tiles[1]);
    CHECK(lv_obj_get_parent(lv_obj_find_by_name(root, "inside")) == first);
    CHECK(lv_obj_get_child_count(state->indicator_row) == 2);
    CHECK(state->bubble_events);
    lv_obj_delete(root);
}
