// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_observer_guard_non_registry_subject.cpp
 * @brief ObserverGuard must not skip lv_observer_delete() for subjects
 *        StaticSubjectRegistry never frees.
 *
 * invalidate_all() marks "the registry's subjects were just freed by
 * deinit_all()". Subjects the registry does NOT free — the file-static theme
 * globals (ui_breakpoint, ui_breakpoint_v, ui_is_portrait) are the live
 * examples — are reseeded in place, never freed, and their owners declare
 * that with ObserverGuard::mark_subject_teardown_exempt(). An epoch bump
 * elsewhere in the process must not suppress removal of an observer on such
 * a subject. A suppressed removal frees the observer context while the
 * observer stays on the live subject; the next lv_subject_notify() then
 * reads the freed context.
 */

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../test_helpers/strict_anomalies.h"
#include "core/observer_factory.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "core/update_queue.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {

struct CountingPanel {
    int notifications = 0;
};

void drain() {
    helix::ui::UpdateQueue::instance().drain();
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "ObserverGuard removes its observer from a live subject after invalidate_all",
                 "[observer][raii][crash_hardening]") {
    struct Row {
        const char* name;
        bool exempt;        // standalone subject its owner declared never freed
        bool owner_token;   // else subject_never_freed()
        bool created_after; // observer attached after invalidate_all()
    };
    const Row rows[] = {
        {"teardown-exempt subject", true, false, false},
        {"owner's token", false, true, false},
        {"created after invalidate_all", false, false, true},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::Subject subject;
        subject.init_int(0);
        if (row.exempt) {
            ObserverGuard::mark_subject_teardown_exempt(&subject);
        }
        SubjectLifetime token = std::make_shared<bool>(true);
        CountingPanel panel;
        if (row.created_after) {
            ObserverGuard::invalidate_all();
        }
        ObserverGuard guard = helix::ui::observe<int>(
            &subject, &panel, [](CountingPanel* p, int /*v*/) { p->notifications++; },
            row.owner_token ? token : subject_never_freed());
        REQUIRE(lv_ll_get_len(&subject.get()->subs_ll) == 1);
        if (!row.created_after) {
            ObserverGuard::invalidate_all();
        }

        guard.reset();
        // Skipping removal orphans the node on a live subject with a freed context.
        REQUIRE(lv_ll_get_len(&subject.get()->subs_ll) == 0);

        drain();
        panel.notifications = 0;
        lv_subject_set_int(&subject, 99);
        drain();
        CHECK(panel.notifications == 0);
        subject.reset();
    }
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "ObserverGuard skips removal once the owner flips its token, or gave none",
                 "[observer][raii][crash_hardening]") {
    for (const bool has_token : {true, false}) {
        CAPTURE(has_token);
        helix::Subject subject;
        subject.init_int(0);
        SubjectLifetime token = has_token ? std::make_shared<bool>(true) : SubjectLifetime{};
        CountingPanel panel;
        ObserverGuard guard = helix::ui::observe<int>(
            &subject, &panel, [](CountingPanel* p, int /*v*/) { p->notifications++; }, token);
        ObserverGuard::invalidate_all();
        if (token) {
            *token = false;
        }
        subject.reset();
        guard.reset();
        // The subject was freed, so its list is empty and reset() left it alone.
        CHECK(lv_ll_get_len(&subject.get()->subs_ll) == 0);
        CHECK_FALSE(static_cast<bool>(guard));
    }
}

// lv_subject_add_observer_obj() returns null for a subject still typed
// LV_SUBJECT_TYPE_INVALID (observed before its owner's init_subjects() ran). The guard
// still owns the context the factory allocated and must free it.
TEST_CASE_METHOD(LVGLTestFixture, "ObserverGuard frees its context when the attach failed",
                 "[observer][lifetime][1279]") {
    // This case binds to a deinitialized subject on purpose.
    helix::test::AllowAnomaly refusal("observer_refused_deinit_subject");
    helix::Subject never_initialized{};
    int ctx = 0;
    bool context_freed = false;

    {
        ObserverGuard guard(
            &never_initialized, [](lv_observer_t*, lv_subject_t*) {}, &ctx,
            [&context_freed]() { context_freed = true; });
        REQUIRE_FALSE(static_cast<bool>(guard));
        CHECK_FALSE(context_freed);
    }

    CHECK(context_freed);
}

TEST_CASE_METHOD(LVGLTestFixture, "A freed subject node is no longer teardown-exempt",
                 "[observer][raii][crash_hardening][2118]") {
    // The exempt set keys on the node address. A node freed while still listed
    // would hand its exemption to the next subject allocated at that address,
    // and a guard on that subject would then delete an observer its subject's
    // reset already freed.
    const lv_subject_t* node = nullptr;
    {
        helix::Subject subject;
        subject.init_int(0);
        ObserverGuard::mark_subject_teardown_exempt(&subject);
        node = subject.get();
        REQUIRE(ObserverGuard::subject_is_teardown_exempt(node));
    }
    // ~Subject queues the node's free; the exemption ends when it runs.
    drain();
    CHECK_FALSE(ObserverGuard::subject_is_teardown_exempt(node));
}
