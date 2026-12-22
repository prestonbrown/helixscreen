// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// PrinterCacheRegistry — the structural replacement for the single hardcoded
// clear_all_panel_configs() call that fixed #804. Components that memoize
// Config::df()-derived state self-register an invalidator; every active-printer
// change fires all of them.

#include "../helix_test_fixture.h"
#include "../test_helpers/printer_cache_registry_test_access.h"
#include "printer_cache_registry.h"
#include "printer_state.h"

#include <stdexcept>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::PrinterCacheRegistry;

namespace {

/// Registry entries are process-wide and persist by design, so every test starts
/// from an empty registry. Its registrations capture the test's locals and go
/// with it; the process singletons' entries come back.
class PrinterCacheRegistryFixture : public HelixTestFixture {
  public:
    ~PrinterCacheRegistryFixture() override {
        PrinterCacheRegistry::instance().clear();
    }

  private:
    helix::ScopedPrinterCacheRegistry scoped_registry_;
};

} // namespace

TEST_CASE_METHOD(
    PrinterCacheRegistryFixture,
    "PrinterCacheRegistry: entries fire in order, replace by name and owner, and leave",
    "[printer_cache_registry][core]") {
    auto& reg = PrinterCacheRegistry::instance();
    int first_owner = 0;
    int second_owner = 0;
    std::vector<std::string> fired;
    const auto record = [&fired](const char* tag) {
        return [&fired, tag]() { fired.emplace_back(tag); };
    };

    reg.register_invalidator("A", record("stale A"));
    reg.register_invalidator("B", record("B"));
    reg.register_invalidator("Shared", record("first"), &first_owner);
    reg.register_invalidator("Shared", record("second"), &second_owner);
    // init_subjects() runs again after a soft restart: replaced in place, not appended.
    reg.register_invalidator("A", record("A"));
    CHECK(reg.names() == std::vector<std::string>{"A", "B", "Shared", "Shared"});

    // Registrations survive: every printer switch drops the caches again.
    reg.invalidate_all();
    reg.invalidate_all();
    CHECK(fired ==
          std::vector<std::string>{"A", "B", "first", "second", "A", "B", "first", "second"});

    fired.clear();
    CHECK(reg.invalidate_one("B"));
    CHECK_FALSE(reg.invalidate_one("nope"));
    CHECK_FALSE(reg.invalidate_one(nullptr));
    CHECK(fired == std::vector<std::string>{"B"});
    CHECK(reg.count() == 4);

    // Unregistering runs nothing, and one owner leaving takes only its own entry.
    fired.clear();
    CHECK(reg.unregister("A"));
    CHECK_FALSE(reg.unregister("Shared"));
    CHECK(reg.unregister("Shared", &second_owner));
    CHECK_FALSE(reg.unregister("nope"));
    CHECK_FALSE(reg.unregister(nullptr));
    CHECK(fired.empty());
    reg.invalidate_all();
    CHECK(fired == std::vector<std::string>{"B", "first"});
}

TEST_CASE_METHOD(PrinterCacheRegistryFixture,
                 "PrinterCacheRegistry: a throwing invalidator does not strand the rest",
                 "[printer_cache_registry][core]") {
    auto& reg = PrinterCacheRegistry::instance();

    int before = 0;
    int after = 0;
    reg.register_invalidator("before", [&before]() { before++; });
    reg.register_invalidator("throws", []() { throw std::runtime_error("boom"); });
    reg.register_invalidator("after", [&after]() { after++; });

    REQUIRE_NOTHROW(reg.invalidate_all());

    // Letting one component's failure skip the others would leave those others
    // serving the previous printer's data — the exact class of bug this registry exists
    // to make impossible.
    REQUIRE(before == 1);
    REQUIRE(after == 1);
    REQUIRE(reg.count() == 3);

    SECTION("invalidate_one also contains the throw") {
        REQUIRE_NOTHROW(reg.invalidate_one("throws"));
    }
}

TEST_CASE_METHOD(PrinterCacheRegistryFixture,
                 "PrinterCacheRegistry: a callback that registers during invalidate_all is safe",
                 "[printer_cache_registry][core]") {
    auto& reg = PrinterCacheRegistry::instance();

    int late_fired = 0;
    int tail_fired = 0;

    // Enough entries that a push_back into the vector being iterated would
    // reallocate and dangle the loop's iterators.
    reg.register_invalidator("re-registers", [&reg, &late_fired]() {
        reg.register_invalidator("late", [&late_fired]() { late_fired++; });
    });
    reg.register_invalidator("tail", [&tail_fired]() { tail_fired++; });

    REQUIRE_NOTHROW(reg.invalidate_all());

    // The new entry lands for NEXT time; the current pass still completes.
    REQUIRE(tail_fired == 1);
    REQUIRE(late_fired == 0);
    REQUIRE(reg.count() == 3);

    reg.invalidate_all();
    REQUIRE(late_fired == 1);
    REQUIRE(tail_fired == 2);
}

TEST_CASE_METHOD(PrinterCacheRegistryFixture,
                 "PrinterCacheRegistry: a PrinterState that dies without deinit leaves no "
                 "invalidator and spares another instance's",
                 "[printer_cache_registry][core][printer_state]") {
    auto& reg = PrinterCacheRegistry::instance();
    int survivor_fired = 0;
    int survivor_owner = 0;
    reg.register_invalidator(
        "PrinterState", [&survivor_fired]() { survivor_fired++; }, &survivor_owner);

    {
        // MockPrinter's shape: initialized, then destroyed with its subjects still up.
        helix::PrinterState state;
        state.init_subjects(false);
        REQUIRE(reg.count() == 2);
    }

    REQUIRE(reg.count() == 1);
    reg.invalidate_all();
    CHECK(survivor_fired == 1);
}
