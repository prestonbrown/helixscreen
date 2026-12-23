// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../test_helpers/layout_manager_test_access.h"
#include "layout_manager.h"

#include "../catch_amalgamated.hpp"

using helix::LayoutManager;
using helix::LayoutType;

// Reset singleton state between tests
struct LayoutFixture {
    LayoutFixture() {
        LayoutManagerTestAccess::reset(LayoutManager::instance());
    }
    ~LayoutFixture() {
        LayoutManagerTestAccess::reset(LayoutManager::instance());
    }
};

TEST_CASE_METHOD(LayoutFixture, "a screen size picks the layout type and its name",
                 "[layout-manager]") {
    auto& lm = LayoutManager::instance();
    CHECK(lm.width() == 0);
    CHECK(lm.height() == 0);

    using T = LayoutType;
    struct Row {
        int w;
        int h;
        T type;
        const char* name;
    };
    // Micro up to a short side of 272, tiny above it.
    const Row rows[] = {
        {800, 480, T::STANDARD, "standard"},
        {1024, 600, T::STANDARD, "standard"},
        {1920, 1080, T::STANDARD, "standard"},
        {500, 500, T::STANDARD, "standard"},
        {1920, 440, T::ULTRAWIDE, "ultrawide"},
        {1920, 480, T::ULTRAWIDE, "ultrawide"},
        {480, 800, T::PORTRAIT, "portrait"},
        {480, 1600, T::PORTRAIT, "portrait"},
        {480, 272, T::MICRO, "micro"},
        {320, 240, T::MICRO, "micro"},
        {272, 480, T::MICRO_PORTRAIT, "micro_portrait"},
        {240, 320, T::MICRO_PORTRAIT, "micro_portrait"},
        {480, 273, T::TINY, "tiny"},
        {480, 320, T::TINY, "tiny"},
        {320, 480, T::TINY_PORTRAIT, "tiny_portrait"},
        {400, 480, T::TINY_PORTRAIT, "tiny_portrait"},
    };
    for (const Row& r : rows) {
        CAPTURE(r.w, r.h);
        LayoutManagerTestAccess::reset(lm);
        lm.init(r.w, r.h);
        CHECK(lm.width() == r.w);
        CHECK(lm.height() == r.h);
        CHECK(lm.type() == r.type);
        CHECK(lm.name() == r.name);
        CHECK(lm.is_standard() == (r.type == T::STANDARD));
    }
}

TEST_CASE_METHOD(LayoutFixture, "an override name forces the layout type", "[layout-manager]") {
    auto& lm = LayoutManager::instance();
    struct Row {
        const char* first;
        const char* then; // nullptr: only one override set
        const char* name;
    };
    const Row rows[] = {
        {"ultrawide", nullptr, "ultrawide"},
        {"tiny-portrait", nullptr, "tiny_portrait"},
        {"micro-portrait", nullptr, "micro_portrait"},
        {"bogus", nullptr, "standard"},
        {"ultrawide", "", "standard"},
    };
    for (const Row& r : rows) {
        INFO(r.first << (r.then ? ", then cleared" : ""));
        LayoutManagerTestAccess::reset(lm);
        lm.set_override(r.first);
        if (r.then)
            lm.set_override(r.then);
        lm.init(800, 480);
        CHECK(lm.name() == r.name);
    }
}

// What a resize asks of the built views (#1261)

TEST_CASE("a resize is a rotation only when it crosses portrait and landscape",
          "[layout-manager][runtime-rotation]") {
    using helix::classify_layout_change;
    using helix::LayoutChange;
    using T = LayoutType;

    struct Row {
        T before;
        T after;
        bool tokens_moved;
        bool scale_moved;
        LayoutChange want;
    };
    const Row rows[] = {
        {T::STANDARD, T::PORTRAIT, false, false, LayoutChange::Rotation},
        {T::PORTRAIT, T::STANDARD, true, false, LayoutChange::Rotation},
        {T::TINY, T::TINY_PORTRAIT, false, false, LayoutChange::Rotation},
        {T::MICRO_PORTRAIT, T::MICRO, false, true, LayoutChange::Rotation},
        {T::ULTRAWIDE, T::PORTRAIT, false, false, LayoutChange::Rotation},
        // Within one orientation a class change still restyles.
        {T::PORTRAIT, T::TINY_PORTRAIT, false, false, LayoutChange::Restyle},
        {T::STANDARD, T::ULTRAWIDE, false, false, LayoutChange::Restyle},
        {T::STANDARD, T::STANDARD, true, false, LayoutChange::Restyle},
        {T::PORTRAIT, T::PORTRAIT, false, true, LayoutChange::Restyle},
        {T::STANDARD, T::STANDARD, false, false, LayoutChange::None},
        {T::TINY_PORTRAIT, T::TINY_PORTRAIT, false, false, LayoutChange::None},
    };
    for (const Row& r : rows) {
        CAPTURE(static_cast<int>(r.before), static_cast<int>(r.after), r.tokens_moved,
                r.scale_moved);
        CHECK(classify_layout_change(r.before, r.after, r.tokens_moved, r.scale_moved) == r.want);
    }
}

TEST_CASE_METHOD(LayoutFixture,
                 "Micro layouts search their own table, portrait falls back to portrait",
                 "[layout-manager]") {
    auto& lm = LayoutManager::instance();

    lm.init(480, 272);
    CHECK(lm.variant_chain() == std::vector<std::string>{"micro"});

    lm.init(272, 480);
    CHECK(lm.variant_chain() == std::vector<std::string>{"micro_portrait", "portrait"});
}
