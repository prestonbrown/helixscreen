// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../include/color_picker_model.h"
#include "../../include/color_recents.h"
#include "../helix_test_fixture.h"
#include "../test_helpers/config_test_access.h"
#include "config.h"

#include <algorithm>
#include <set>

#include "../catch_amalgamated.hpp"

using helix::ColorRecents;
using helix::Hsv;

namespace {

/// Every test starts from a fresh install: no recents key written.
void forget_recents() {
    auto& data = helix::ConfigTestAccess::data(*helix::Config::get_instance());
    if (data.is_object()) {
        data.erase("color_recents");
    }
}

using Kind = ColorRecents::Kind;

} // namespace

// HSV

TEST_CASE("HSV converts both ways for primaries and grays", "[color_picker]") {
    CHECK(helix::rgb_to_hsv(0xFF0000) == Hsv{0, 100, 100});
    CHECK(helix::rgb_to_hsv(0x00FF00) == Hsv{120, 100, 100});
    CHECK(helix::rgb_to_hsv(0x0000FF) == Hsv{240, 100, 100});
    CHECK(helix::rgb_to_hsv(0x808080) == Hsv{0, 0, 50});
    CHECK(helix::hsv_to_rgb({0, 100, 100}) == 0xFF0000);
    CHECK(helix::hsv_to_rgb({240, 100, 100}) == 0x0000FF);
    CHECK(helix::hsv_to_rgb({229, 0, 100}) == 0xFFFFFF);
    CHECK(helix::hsv_to_rgb({229, 53, 0}) == 0x000000);
}

// Recents

TEST_CASE_METHOD(HelixTestFixture, "Recents: a new color leads, and a repeat keeps its place",
                 "[color_picker]") {
    forget_recents();
    ColorRecents::remember(Kind::Filament, 0x112233);
    const auto l = ColorRecents::list(Kind::Filament);
    CHECK(l.front() == 0x112233);
    CHECK(l.size() == ColorRecents::seed(Kind::Filament).size() + 1);

    ColorRecents::remember(Kind::Filament, 0xFFFFFF); // in the seed, not at its front
    CHECK(ColorRecents::list(Kind::Filament) == l);

    // Several at once: only the ones the list lacks join it, in their order.
    ColorRecents::remember_all(Kind::Filament, {0x445566, 0x112233, 0x778899});
    std::vector<uint32_t> expected{0x445566, 0x778899};
    expected.insert(expected.end(), l.begin(), l.end());
    CHECK(ColorRecents::list(Kind::Filament) == expected);
}

TEST_CASE_METHOD(HelixTestFixture, "Recents: the cap drops the oldest", "[color_picker]") {
    forget_recents();
    for (uint32_t i = 1; i <= ColorRecents::kCap + 3; ++i) {
        ColorRecents::remember(Kind::Filament, i);
    }
    const auto l = ColorRecents::list(Kind::Filament);
    REQUIRE(l.size() == ColorRecents::kCap);
    CHECK(l.front() == ColorRecents::kCap + 3);
    CHECK(l.back() == 4);
}
