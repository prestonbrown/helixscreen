// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "core/lv_obj_private.h" // spec_attr->event_list: the slot a torn list leaves NULL
#include "lvgl/lvgl.h"
#include "misc/lv_event_private.h"

#include <cstdint>
#include <cstring>

#include "../catch_amalgamated.hpp"

// TEST_MIRROR_OK: exercises patches/lvgl_event_dispatch_cb_guard.patch, shipped LVGL code with
//                 no HelixScreen header to include
//
// The event dispatch loop skips a NULL descriptor instead of faulting on it.
//
// lv_event_send() walks an object's event list and reads dsc->cb for every
// entry. A torn entry (a NULL descriptor pointer in the list) is a fault at
// address 0 unless the loop checks the pointer first. The guard in
// patches/lvgl_event_dispatch_cb_guard.patch reports the slot through
// helix_lvgl_anomaly() and continues with the next callback.
//
// The test plants a NULL between two live callbacks and sends one event. A
// regression SIGSEGVs the test process; the assertions pin the "continue"
// half, i.e. the callback after the torn slot still runs.

namespace {

int g_before_calls = 0;
int g_torn_calls = 0;
int g_after_calls = 0;

void before_cb(lv_event_t*) {
    ++g_before_calls;
}
void torn_cb(lv_event_t*) {
    ++g_torn_calls;
}
void after_cb(lv_event_t*) {
    ++g_after_calls;
}

lv_event_dsc_t** event_slot(lv_obj_t* obj, uint32_t index) {
    lv_event_list_t* list = &obj->spec_attr->event_list;
    return static_cast<lv_event_dsc_t**>(lv_array_at(&list->array, index));
}

} // namespace

class NullDscFixture : public LVGLTestFixture {
  public:
    lv_obj_t* obj = nullptr;
    lv_event_dsc_t* torn_dsc = nullptr;

    NullDscFixture() {
        g_before_calls = 0;
        g_torn_calls = 0;
        g_after_calls = 0;
        obj = lv_obj_create(test_screen());
        lv_obj_add_event_cb(obj, before_cb, LV_EVENT_CLICKED, nullptr);
        torn_dsc = lv_obj_add_event_cb(obj, torn_cb, LV_EVENT_CLICKED, nullptr);
        lv_obj_add_event_cb(obj, after_cb, LV_EVENT_CLICKED, nullptr);
        REQUIRE(lv_obj_get_event_count(obj) == 3);
        REQUIRE(*event_slot(obj, 1) == torn_dsc);
    }

    // Put the real descriptor back so the object tears down through the
    // ordinary remove path and the descriptor is freed rather than leaked.
    ~NullDscFixture() override {
        if (obj && torn_dsc) {
            *event_slot(obj, 1) = torn_dsc;
        }
    }
};

TEST_CASE_METHOD(NullDscFixture, "NULL descriptor in the event list is skipped, not dereferenced",
                 "[lvgl][event][null_dsc]") {
    *event_slot(obj, 1) = nullptr;

    // Without the guard this reads dsc->cb through a NULL pointer.
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);

    CHECK(g_before_calls == 1);
    CHECK(g_torn_calls == 0);
    // The loop continues past the torn slot; a `break` would leave this at 0.
    CHECK(g_after_calls == 1);
}

// TEST_MIRROR_OK: exercises patches/lvgl_event_stack_array.patch, shipped LVGL code with
//                 no HelixScreen header to include
//
// The event-slot stack bound holds for a stack at the top of the address space.
//
// lv_event_mark_deleted() sets `deleted` only on slots lv_event_addr_on_stack()
// accepts. A 32-bit userland on a 64-bit kernel puts the main stack just below
// 0xff000000, where `sp + 16 MB` overflows. If the bound wraps, every slot is
// rejected, an object deleted from inside its own event is never flagged, and
// dispatch walks the freed object (prestonbrown/helixscreen#1601).

namespace {
constexpr uintptr_t kSpan = uintptr_t{16} << 20;
} // namespace

TEST_CASE("event slot stack bound does not wrap near the top of the address space",
          "[lvgl][event_stack]") {
    // Same layout as the field report (slot 0x3dc above sp, sp within 16 MB of
    // the top), placed at this host's UINTPTR_MAX so a 64-bit host wraps too.
    const uintptr_t sp = UINTPTR_MAX - (0xffffffffu - 0xffb68e30u);
    CHECK(lv_event_addr_on_stack(sp + 0x3dc, sp));
    CHECK(lv_event_addr_on_stack(UINTPTR_MAX - 7, sp));
    CHECK_FALSE(lv_event_addr_on_stack(sp - 4, sp));
    CHECK_FALSE(lv_event_addr_on_stack(0x00b68e00u, sp));
}

// TEST_MIRROR_OK: drives lib/lvgl's dropdown, whose list label follows the options upstream
// (ab49eae0e)
//
// A dropdown's list exists from creation and is only hidden on close, and its
// label shows the options as static text. Every call that replaces or frees the
// options re-points that label, so a later set_selected(), which scrolls and lays
// out the hidden list, never measures freed text (#2260).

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
