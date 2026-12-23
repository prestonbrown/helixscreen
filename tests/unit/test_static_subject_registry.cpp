// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_static_subject_registry.cpp
 * @brief A subject source that is rebuilt must not leave its old deinit behind.
 *
 * Entries are keyed by name because the name identifies a subject source, not a
 * registration event. A source that is torn down and re-created re-registers
 * under the same name; if both entries survived, shutdown would run a callback
 * closed over the destroyed instance alongside the live one.
 *
 * Cases use deinit_one() rather than deinit_all() so they never touch the other
 * entries the process-wide registry is holding for the rest of the suite; the
 * deinit_all() case runs against an isolated registry.
 */

#include "../helix_test_fixture.h"
#include "../test_helpers/scoped_subject_registry_isolation.h"
#include "core/static_subject_registry.h"

#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

TEST_CASE_METHOD(HelixTestFixture,
                 "StaticSubjectRegistry deinit_all at a printer switch keeps what the rebuild "
                 "does not re-register",
                 "[core][subjects]") {
    // The one case here that fires deinit_all(): it walks an isolated registry, so only
    // this case's entries run and the process-wide ones come back afterwards.
    using Lifetime = StaticSubjectRegistry::Lifetime;
    using Scope = StaticSubjectRegistry::Scope;
    ScopedSubjectRegistryIsolation isolated;
    auto& registry = StaticSubjectRegistry::instance();

    std::vector<std::string> ran;
    registry.register_deinit("Printer", [&ran]() { ran.emplace_back("printer"); });
    registry.register_deinit(
        "Process", [&ran]() { ran.emplace_back("process"); }, Lifetime::Process);
    registry.register_deinit(
        "Rerun", [&ran]() { ran.emplace_back("rerun"); }, Lifetime::ProcessRunOnSwitch);
    // A callback that re-registers a kept entry and adds a new one mid-walk.
    registry.register_deinit("Rebuilder", [&ran, &registry]() {
        ran.emplace_back("rebuilder");
        registry.register_deinit(
            "Process", [&ran]() { ran.emplace_back("process:new"); }, Lifetime::Process);
        registry.register_deinit("Fresh", [&ran]() { ran.emplace_back("fresh"); });
    });

    registry.deinit_all(Scope::PrinterSwitch);

    // Reverse order, and the Process entry is neither run nor dropped.
    CHECK(ran == std::vector<std::string>{"rebuilder", "rerun", "printer"});
    // Survivors keep their slots ahead of what the walk registered.
    CHECK(registry.names() == std::vector<std::string>{"Process", "Rerun", "Fresh"});

    // A second switch runs what the rebuild registered and the run-on-switch cleanup again.
    ran.clear();
    registry.deinit_all(Scope::PrinterSwitch);
    CHECK(ran == std::vector<std::string>{"fresh", "rerun"});
    CHECK(registry.names() == std::vector<std::string>{"Process", "Rerun"});

    // Exit runs everything left, and the re-registered callback is the one that runs.
    ran.clear();
    registry.deinit_all(Scope::ProcessExit);
    CHECK(ran == std::vector<std::string>{"rerun", "process:new"});
    CHECK(registry.count() == 0);

    // An emptied registry takes fresh registrations.
    ran.clear();
    registry.register_deinit("Again", [&ran]() { ran.emplace_back("again"); });
    registry.deinit_all();
    CHECK(ran == std::vector<std::string>{"again"});
}
