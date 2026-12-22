// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "keyboard_shortcuts.h"

#include <set>

#include "../catch_amalgamated.hpp"

using namespace helix::input;

TEST_CASE("KeyboardShortcuts fire once per press, subject to condition and modifier",
          "[keyboard][input]") {
    KeyboardShortcuts shortcuts;
    int plain = 0, other = 0, gated = 0, combo = 0;
    bool enabled = false;
    shortcuts.register_key(10, [&plain] { plain++; });
    shortcuts.register_key(20, [&other] { other++; });
    shortcuts.register_key_if(30, [&gated] { gated++; }, [&enabled] { return enabled; });
    shortcuts.register_combo(0x0400, 40, [&combo] { combo++; }); // KMOD_LGUI

    const auto press = [&shortcuts](std::set<int> keys, int modifiers = 0) {
        shortcuts.process([&keys](int scancode) { return keys.count(scancode) != 0; }, modifiers);
    };

    press({10});
    press({10}); // held: no repeat
    CHECK(plain == 1);
    CHECK(other == 0);
    press({});
    press({10, 20});
    CHECK(plain == 2);
    CHECK(other == 1);

    press({30});
    CHECK(gated == 0);
    press({});
    enabled = true; // the condition is read on each press
    press({30});
    CHECK(gated == 1);

    press({40});
    press({}, 0x0400);
    CHECK(combo == 0);
    press({40}, 0x0400);
    CHECK(combo == 1);
    press({});
    press({40}, 0x0400 | 0x0001); // extra modifiers still match
    CHECK(combo == 2);

    press({});
    press({10});
    shortcuts.clear();
    press({});
    press({10});
    CHECK(plain == 3);
    // A binding registered while its key is held starts unpressed, so it fires.
    shortcuts.register_key(10, [&plain] { plain++; });
    press({10});
    CHECK(plain == 4);
}
