// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What the AMS backends say about where their tool -> slot routing came from.

#include "../lvgl_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"

#include "../catch_amalgamated.hpp"

using helix::AmsBackendMock;
using helix::AmsState;

using namespace helix::printer;

// Routing provenance
//
// A table that sends every tool to one lane reads two ways: a half-published
// firmware table degrades to it, and a user builds it on purpose. The backend
// records what stands behind the table to tell them apart.

namespace {

/// A backend that echoes its tool table back from the printer, the way AFC,
/// Happy Hare and the non-K1 CFS forks do.
class EchoingBackend : public AmsBackendMock {
  public:
    explicit EchoingBackend(int slots) : AmsBackendMock(slots) {}

    [[nodiscard]] bool reports_firmware_tool_mapping() const override {
        return true;
    }
    [[nodiscard]] uint64_t firmware_tool_mapping_generation() const override {
        return generation;
    }

    uint64_t generation = 0;
};

/// A backend whose table arrives from somewhere else entirely, the way a
/// subscription parse or a plugin's save_variables row delivers one.
class SeededBackend : public AmsBackendMock {
  public:
    explicit SeededBackend(int slots) : AmsBackendMock(slots) {}

    [[nodiscard]] std::vector<int> get_tool_mapping() const override {
        return seeded;
    }

    std::vector<int> seeded;
};

/// A backend whose mapping verb is refused, the way ACE and an idle U1 refuse.
class RefusingBackend : public AmsBackendMock {
  public:
    explicit RefusingBackend(int slots) : AmsBackendMock(slots) {}

  protected:
    helix::AmsError set_tool_mapping_impl(int, int) override {
        return helix::AmsErrorHelper::not_supported("no mapping on this backend");
    }
};

} // namespace

TEST_CASE("Routing provenance: a table is vouched for by our UI or the printer's echo",
          "[ams][tool_mapping][provenance][1422]") {
    AmsBackendMock mock(4);
    RefusingBackend refusing(4);
    EchoingBackend no_echo_yet(4);
    EchoingBackend echoed(4);
    echoed.generation = 1;
    struct Row {
        const char* name;
        AmsBackendMock* backend;
        bool share_from_ui; // aim T1 at T0's lane
        ToolMappingOrigin origin;
    };
    const Row rows[] = {
        {"untouched", &mock, false, ToolMappingOrigin::Unvouched},
        {"set by our UI", &mock, true, ToolMappingOrigin::Deliberate},
        {"refused write", &refusing, true, ToolMappingOrigin::Unvouched},
        {"echo not arrived", &no_echo_yet, false, ToolMappingOrigin::Unvouched},
        {"echo arrived", &echoed, false, ToolMappingOrigin::Deliberate},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        row.backend->set_operation_delay(0);
        REQUIRE(row.backend->start());
        if (row.share_from_ui) {
            row.backend->set_tool_mapping(1, 0);
        }
        CHECK(row.backend->tool_mapping_origin() == row.origin);
        row.backend->stop();
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "Routing provenance reaches the preview through AmsState",
                 "[ams][tool_mapping][provenance][1422]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    // A share the user built: the print comes out one color and the preview says so.
    auto shared = std::make_unique<AmsBackendMock>(4);
    auto* backend = shared.get();
    backend->set_operation_delay(0);
    REQUIRE(backend->start());
    ams.set_backend(std::move(shared));
    for (int tool = 0; tool < 4; ++tool) {
        REQUIRE(backend->set_tool_mapping(tool, 0));
    }
    const uint32_t lane0 = backend->get_slot_info(0).color_rgb;
    CHECK(ams.routed_tool_colors() == decltype(ams.routed_tool_colors())(4, lane0));
    ams.clear_backends();

    // The same routing arriving as a table nobody chose leaves the file's own palette.
    auto seeded = std::make_unique<SeededBackend>(4);
    auto* collapsed = seeded.get();
    collapsed->set_operation_delay(0);
    REQUIRE(collapsed->start());
    collapsed->seeded = {0, 0, 0, 0};
    ams.set_backend(std::move(seeded));
    REQUIRE(collapsed->tool_mapping_origin() == ToolMappingOrigin::Unvouched);
    CHECK(ams.routed_tool_colors().empty());

    ams.clear_backends();
    ams.deinit_subjects();
}
