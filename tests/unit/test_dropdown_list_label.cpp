// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
// TEST_MIRROR_OK: drives lib/lvgl's dropdown, whose list label follows the options upstream
// (ab49eae0e)
//
// A dropdown's list exists from creation and is only hidden on close, and its
// label shows the options as static text. Every call that replaces or frees the
// options re-points that label, so a later set_selected(), which scrolls and lays
// out the hidden list, never measures freed text (#2260).

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"

#include <cstring>

#include "../catch_amalgamated.hpp"

namespace {

constexpr const char* kFirstOptions = "PLA\nPETG\nABS\nASA\nTPU\nPA\nPC\nPVA\nHIPS\nPP";

lv_obj_t* list_label(lv_obj_t* dropdown) {
    lv_obj_t* list = lv_dropdown_get_list(dropdown);
    REQUIRE(list != nullptr);
    lv_obj_t* label = lv_obj_get_child(list, 0);
    REQUIRE(label != nullptr);
    return label;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "A dropdown's list label follows the options after they change",
                 "[dropdown][lvgl_patch]") {
    lv_obj_t* dd = lv_dropdown_create(test_screen());
    lv_dropdown_set_options(dd, kFirstOptions);
    lv_dropdown_open(dd);
    lv_dropdown_close(dd);

    lv_obj_t* label = list_label(dd);
    // Opening hands the label the options buffer itself, which is what a later
    // options change frees.
    REQUIRE(static_cast<const void*>(lv_label_get_text(label)) ==
            static_cast<const void*>(lv_dropdown_get_options(dd)));

    const char* expected = nullptr;

    SECTION("set_options with new text") {
        lv_dropdown_set_options(dd, "Generic\nPolymaker\nBambu\nPrusament\neSun\nOverture");
        expected = "Generic\nPolymaker\nBambu\nPrusament\neSun\nOverture";
    }

    SECTION("set_options_static") {
        static const char kStatic[] = "One\nTwo\nThree\nFour";
        lv_dropdown_set_options_static(dd, kStatic);
        expected = kStatic;
    }

    SECTION("add_option") {
        lv_dropdown_add_option(dd, "CF", LV_DROPDOWN_POS_LAST);
        expected = "PLA\nPETG\nABS\nASA\nTPU\nPA\nPC\nPVA\nHIPS\nPP\nCF";
    }

    SECTION("clear_options") {
        lv_dropdown_clear_options(dd);
        expected = "";
    }

    REQUIRE(expected != nullptr);
    // Compared by address first: a stale pointer is freed memory and must not be read.
    CHECK(static_cast<const void*>(lv_label_get_text(label)) ==
          static_cast<const void*>(lv_dropdown_get_options(dd)));
    if (lv_label_get_text(label) == lv_dropdown_get_options(dd)) {
        CHECK(std::strcmp(lv_label_get_text(label), expected) == 0);
    }

    // The production path that read the freed text: selecting a later item
    // scrolls the hidden list, and layout measures its label.
    if (lv_dropdown_get_option_count(dd) > 3) {
        lv_dropdown_set_selected(dd, 3);
        lv_obj_update_layout(lv_dropdown_get_list(dd));
    }
}
