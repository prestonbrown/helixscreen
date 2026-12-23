// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_search_debounce.h"

#include "../lvgl_ui_test_fixture.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::ui::SearchDebounce;

namespace {
constexpr uint32_t kDelayMs = helix::ui::kDefaultSearchDebounceMs;

class DebounceFixture : public LVGLUITestFixture {
  public:
    std::vector<std::string> fired;
    std::unique_ptr<SearchDebounce> debounce =
        std::make_unique<SearchDebounce>([this](const std::string& q) { fired.push_back(q); });
};
} // namespace

TEST_CASE("SearchDebounce coalesces a keystroke burst into one fire", "[ui][debounce]") {
    DebounceFixture f;

    for (const char* q : {"p", "po", "pol", "poly", "polym", "polyma", "polymak"}) {
        f.debounce->schedule(q);
        // Fast typists never see a synchronous render mid-burst.
        CHECK(f.fired.empty());
    }
    CHECK(f.debounce->pending());

    // Each keystroke restarts the countdown.
    f.process_lvgl(kDelayMs - 50);
    f.debounce->schedule("polymaker");
    f.process_lvgl(kDelayMs - 60);
    CHECK(f.fired.empty());

    f.process_lvgl(100);
    REQUIRE(f.fired.size() == 1);
    CHECK(f.fired[0] == "polymaker");
    CHECK_FALSE(f.debounce->pending());
}

TEST_CASE("SearchDebounce destructor with pending timer never fires", "[ui][debounce]") {
    DebounceFixture f;
    f.debounce->schedule("poly");
    REQUIRE(f.debounce->pending());
    f.debounce.reset();
    f.process_lvgl(kDelayMs * 2);
    CHECK(f.fired.empty());
}
