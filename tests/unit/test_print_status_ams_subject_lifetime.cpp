// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_status_ams_subject_lifetime.cpp
 * @brief PrintStatusPanel's AMS-subject observers must carry AmsState's
 *        SubjectLifetime, or their guards dereference observer nodes that
 *        AmsState::deinit_subjects() freed.
 *
 * AmsState::deinit_subjects() runs lv_subject_deinit() on every subject it
 * owns, which frees each observer node. It does not bump the
 * ObserverGuard invalidation epoch (only StaticSubjectRegistry::deinit_all()
 * is paired with that), so the epoch defence never trips for it. The only
 * protection for an outside observer is the death token handed out by
 * AmsState::get_subjects_lifetime(). An observer created without it — the
 * guards fetch their subject by XML name, so there is no token'd accessor to
 * route through — calls lv_observer_delete() on a freed node when the panel
 * is destroyed, a double free of that node.
 */

#include "ui_panel_print_status.h"

#include "../test_helpers/print_status_panel_fixture.h"
#include "ams_state.h"
#include "core/update_queue.h"

#include <lvgl.h>
#include <memory>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;

namespace {

struct ObserverBaseline {
    lv_subject_t* subject_ = nullptr;
    size_t observers_ = 0;
};

class PrintStatusAmsLifetimeFixture : protected ObserverBaseline,
                                      public print_status_panel_test::PrintStatusPanelFixture {
  public:
    PrintStatusAmsLifetimeFixture()
        : PrintStatusPanelFixture([this]() {
              // The panel resolves "ams_slot_count" by XML name, so AMS publishes first;
              // the baseline is taken before the panel under test observes it.
              AmsState::instance().init_subjects();
              subject_ = AmsState::instance().get_slot_count_subject();
              observers_ = lv_ll_get_len(&subject_->subs_ll);
              return std::shared_ptr<void>();
          }) {}

    ~PrintStatusAmsLifetimeFixture() override {
        // deinit_subjects() in the test frees the observers of every process-lifetime
        // panel; re-initialize so the next test sees a live AmsState.
        AmsState::instance().init_subjects();
    }
};

} // namespace

TEST_CASE_METHOD(
    PrintStatusAmsLifetimeFixture,
    "PrintStatusPanel AMS observers survive AmsState deinit without touching freed nodes",
    "[observer][raii][crash_hardening][print_status]") {
    // The panel must have actually attached an observer to the subject this
    // test is about to deinit, or the rest passes vacuously.
    REQUIRE(lv_ll_get_len(&subject_->subs_ll) > observers_);

    // The death signal observers rely on: flipped by deinit_subjects() while
    // every shared_ptr copy is still held.
    auto lifetime = AmsState::instance().get_subjects_lifetime();
    REQUIRE(lifetime != nullptr);
    REQUIRE(*lifetime);

    // The teardown path under test: frees every observer node on AmsState's
    // subjects WITHOUT bumping the ObserverGuard invalidation epoch.
    AmsState::instance().deinit_subjects();
    CHECK_FALSE(*lifetime);
    CHECK(lv_ll_get_len(&subject_->subs_ll) == 0);

    // Destroying the panel resets its guards. With the death token the reset
    // skips lv_observer_delete(); without it this is a double free of a node
    // lv_subject_deinit() already freed.
    panel_release();

    // The subject storage lives in the AmsState singleton, so the pointer is
    // still valid here: re-init and notify through it. No observer may be
    // left attached from the destroyed panel.
    AmsState::instance().init_subjects();
    lv_subject_set_int(subject_, 4);
    UpdateQueue::instance().drain();
    CHECK(lv_ll_get_len(&subject_->subs_ll) == 0);
}
