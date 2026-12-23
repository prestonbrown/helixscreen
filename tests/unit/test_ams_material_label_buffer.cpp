// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_material_label_buffer.cpp
 * @brief lv_subject_set_string() drops whatever exceeds the subject's buffer without a word, so
 * the loaded material label's buffer has to hold a long Spoolman name.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;

TEST_CASE_METHOD(LVGLTestFixture, "AmsState current-material label carries a full Spoolman name",
                 "[ams][ams_state][label]") {
    auto& ams = AmsState::instance();
    ams.init_subjects(false);
    auto mock = std::make_unique<AmsBackendMock>(4);
    auto* backend = mock.get();
    ams.set_backend(std::move(mock));
    // The mock boots with slot 0 loaded.
    REQUIRE(backend->get_current_slot() == 0);

    SlotInfo slot = backend->get_slot_info(0);
    slot.spoolman_id = 42;
    slot.spool_name = "Polymaker PolyTerra Dual Sakura Pink & Cotton White";
    slot.brand.clear();
    slot.color_name.clear();
    slot.material = "PLA";
    helix::test::apply_edit(*backend, 0, slot);
    ams.sync_current_loaded_from_backend();

    CHECK(std::string(lv_subject_get_string(ams.get_current_material_text_subject())) ==
          "Polymaker PolyTerra Dual Sakura Pink & Cotton White PLA");

    ams.clear_backends();
    ams.deinit_subjects();
}
