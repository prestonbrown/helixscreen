// SPDX-License-Identifier: GPL-3.0-or-later

// The store of a macro's saved default parameters and its "Ask for parameters" toggle. Records sit
// under the active printer's settings, keyed by the macro's lowercase name. An empty value means
// "use the macro's own default" and is never stored.

#include "../helix_test_fixture.h"
#include "config.h"
#include "macro_param_defaults.h"

#include <map>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::MacroParamDefaults;
using Values = std::map<std::string, std::string>;

TEST_CASE_METHOD(HelixTestFixture, "what a saved record reads back, and clear removes only it",
                 "[macro][defaults]") {
    helix::Config::get_instance()->reset_to_defaults();
    auto& store = MacroParamDefaults::instance();

    struct Row {
        const char* macro;
        Values first; // saved before, then replaced
        Values saved;
        bool ask;
        Values read;
    };
    const Row rows[] = {
        {"EMPTY_STRING", {}, {{"TEMP", "210"}, {"SPEED", ""}}, true, {{"TEMP", "210"}}},
        {"CLEARED", {{"TEMP", "210"}}, {}, true, {}}, // the record is removed
        {"NEVER_ASK", {}, {}, false, {}},             // everything at its own default persists
    };
    for (const auto& row : rows) {
        INFO(row.macro);
        if (!row.first.empty()) {
            store.set(row.macro, {row.first, true});
        }
        store.set(row.macro, {row.saved, row.ask});
        const auto back = store.get(row.macro);
        CHECK(back.values == row.read);
        CHECK(back.ask_for_params == row.ask);
    }

    store.clear("empty_string");
    CHECK(store.get("EMPTY_STRING").values.empty());
    CHECK_FALSE(store.get("NEVER_ASK").ask_for_params);
}
