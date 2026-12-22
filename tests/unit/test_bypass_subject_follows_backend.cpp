// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_bypass_subject_follows_backend.cpp
 * @brief The bypass toggle renders the same answer the tap acts on: is_bypass_active(),
 *        which a declaration holds true with no filament at the toolhead.
 */

#include "../lvgl_test_fixture.h"
#include "ams_backend_mock.h"
#include "ams_state.h"

#include "../catch_amalgamated.hpp"

namespace {

/// A backend whose declaration is latched independently of the seated slot —
/// the stock-CFS shape. AmsBackendMock alone cannot express this: its
/// is_bypass_active() is exactly current_slot == -2, so the two readers can
/// never disagree.
class DeclaredBypassBackend : public helix::AmsBackendMock {
  public:
    using helix::AmsBackendMock::AmsBackendMock;

    [[nodiscard]] bool is_bypass_active() const override {
        return declared_ || helix::AmsBackendMock::is_bypass_active();
    }

    void set_declared(bool declared) {
        declared_ = declared;
    }

  private:
    bool declared_ = false;
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "bypass subject follows the backend, not the seated slot",
                 "[ams][bypass][1289]") {
    auto mock = std::make_unique<DeclaredBypassBackend>(4);
    REQUIRE(mock->start().success());
    auto* backend = mock.get();

    helix::AmsState::instance().set_backend(std::move(mock));
    helix::AmsState::instance().init_subjects(true);

    lv_subject_t* subject = helix::AmsState::instance().get_bypass_active_subject();
    REQUIRE(subject != nullptr);

    // Declared with nothing at the toolhead: no backend writes current_slot to the -2
    // sentinel, and the switch must still show what the tap would act on.
    for (bool declared : {true, false, true, false}) {
        CAPTURE(declared);
        backend->set_declared(declared);
        helix::AmsState::instance().sync_from_backend();

        CHECK(backend->get_system_info().current_slot != -2);
        CHECK(backend->is_bypass_active() == declared);
        CHECK(lv_subject_get_int(subject) == declared);
    }

    helix::AmsState::instance().set_backend(nullptr);
}
