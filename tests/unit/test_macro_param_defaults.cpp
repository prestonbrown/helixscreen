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

using helix::MacroParamDefaultRecord;
using helix::MacroParamDefaults;
using Values = std::map<std::string, std::string>;

namespace {

/// Seed two printers so set_active_printer() can switch between real subtrees.
void seed_two_printers() {
    auto* config = helix::Config::get_instance();
    config->set<json>("/printers/voron", json::object());
    config->set<json>("/printers/k2", json::object());
    REQUIRE(config->set_active_printer("voron"));
}

/// Write raw JSON of any shape straight into the store's leaf.
void seed_store_json(const json& shape) {
    auto* config = helix::Config::get_instance();
    config->set<json>(config->df() + "macros/param_defaults", shape);
}

} // namespace

TEST_CASE_METHOD(HelixTestFixture, "records round-trip, keyed case-insensitively",
                 "[macro][defaults]") {
    helix::Config::get_instance()->reset_to_defaults();

    MacroParamDefaultRecord record;
    record.values = {{"TEMP", "210"}, {"SPEED", "50"}};
    record.ask_for_params = false;
    MacroParamDefaults::instance().set("CLEAN_NOZZLE", record);

    // MacroParamCache keys names lowercase; the store must agree with it.
    auto back = MacroParamDefaults::instance().get("clean_nozzle");
    CHECK(back.values == Values({{"SPEED", "50"}, {"TEMP", "210"}}));
    CHECK_FALSE(back.ask_for_params);
}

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

TEST_CASE_METHOD(HelixTestFixture, "damaged records read as defaults, and can be saved over",
                 "[macro][defaults]") {
    helix::Config::get_instance()->reset_to_defaults();

    struct Row {
        json shape;
        Values values;
        bool ask;
    };
    const Row rows[] = {
        {json::array({"clean_nozzle"}), {}, true},
        {json("oops"), {}, true},
        {json({{"clean_nozzle", "run it"}}), {}, true},
        {json({{"clean_nozzle", {{"values", {{"TEMP", "210"}}}, {"ask", "false"}}}}),
         {{"TEMP", "210"}},
         true},
        {json({{"clean_nozzle", {{"values", json::array({1})}, {"ask", false}}}}), {}, false},
    };
    for (const auto& row : rows) {
        INFO(row.shape.dump());
        seed_store_json(row.shape);
        const auto record = MacroParamDefaults::instance().get("CLEAN_NOZZLE");
        CHECK(record.values == row.values);
        CHECK(record.ask_for_params == row.ask);

        // Saving over the damage replaces it.
        MacroParamDefaults::instance().set("CLEAN_NOZZLE", {{{"TEMP", "180"}}, true});
        CHECK(MacroParamDefaults::instance().get("CLEAN_NOZZLE").values ==
              Values({{"TEMP", "180"}}));
    }
}

TEST_CASE_METHOD(HelixTestFixture, "a printer switch never leaks another printer's records",
                 "[macro][defaults]") {
    helix::Config::get_instance()->reset_to_defaults();
    seed_two_printers();

    MacroParamDefaultRecord record;
    record.values = {{"TEMP", "210"}};
    record.ask_for_params = false;
    MacroParamDefaults::instance().set("LOAD_FILAMENT", record);

    REQUIRE(helix::Config::get_instance()->set_active_printer("k2"));
    auto other = MacroParamDefaults::instance().get("LOAD_FILAMENT");
    CHECK(other.values.empty());
    CHECK(other.ask_for_params);

    // Writing under the second printer leaves the first printer's record alone.
    MacroParamDefaultRecord k2_record;
    k2_record.values = {{"TEMP", "180"}};
    MacroParamDefaults::instance().set("LOAD_FILAMENT", k2_record);

    REQUIRE(helix::Config::get_instance()->set_active_printer("voron"));
    auto back = MacroParamDefaults::instance().get("LOAD_FILAMENT");
    CHECK(back.values == Values({{"TEMP", "210"}}));
    CHECK_FALSE(back.ask_for_params);
}
