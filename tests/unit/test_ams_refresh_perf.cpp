// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "core/update_queue.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

static void drain() {
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(LVGLTestFixture, "AMS slots_version does not increment on identical sync",
                 "[ams][perf]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);

    auto mock = std::make_unique<AmsBackendMock>();
    auto* mock_ptr = mock.get();
    ams.set_backend(std::move(mock));
    mock_ptr->start();

    // Initial sync to populate state from the mock's default 4 slots
    ams.sync_from_backend();
    drain();

    int version_after_first = lv_subject_get_int(ams.get_slots_version_subject());

    SECTION("second sync with identical data does not bump version") {
        ams.sync_from_backend();
        drain();

        int version_after_second = lv_subject_get_int(ams.get_slots_version_subject());
        REQUIRE(version_after_second == version_after_first);
    }

    SECTION("sync after slot color change bumps version") {
        // Modify a slot color in the mock backend
        auto slot = mock_ptr->get_slot_info(0);
        slot.color_rgb = 0x00FF00; // Change from default to green
        helix::test::apply_edit(*mock_ptr, 0, slot);

        ams.sync_from_backend();
        drain();

        int version_after_change = lv_subject_get_int(ams.get_slots_version_subject());
        REQUIRE(version_after_change > version_after_first);
    }

    // Cleanup
    mock_ptr->stop();
    ams.clear_backends();
    ams.deinit_subjects();
}
