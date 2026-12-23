// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "core/observer_factory.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "print_lifecycle_state.h"
#include "printer_state.h"

#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::PrintJobState;

// Helper to drain the update queue after subject changes.
// observe<int> and observe<const char*> defer callbacks via queue_update.
static void drain() {
    helix::ui::UpdateQueue::instance().drain();
}

// Dispatch and teardown contract, pinned for every family

namespace {

struct Recorder {
    std::vector<int> ints;
    std::vector<std::string> strings;
};
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Factory: a guard reset before drain drops the queued call",
                 "[factory][observer][safety]") {
    static char buf[16] = "";
    helix::Subject int_subject;
    helix::Subject str_subject;
    int_subject.init_int(0);
    str_subject.init_string(buf, nullptr, sizeof(buf), "");
    Recorder rec;
    ObserverGuard guard;

    SECTION("observe<int>") {
        guard = observe<int>(
            &int_subject, &rec, [](Recorder* r, int v) { r->ints.push_back(v); },
            subject_never_freed());
    }
    SECTION("observe<const char*>") {
        guard = observe<const char*>(
            &str_subject, &rec, [](Recorder* r, const char* s) { r->strings.push_back(s); },
            subject_never_freed());
    }
    SECTION("observe_print_state") {
        guard = observe_print_state<Recorder>(
            &int_subject, &rec,
            [](Recorder* r, PrintJobState s) { r->ints.push_back(static_cast<int>(s)); },
            subject_never_freed());
    }
    SECTION("observe_print_lifecycle") {
        guard = observe_print_lifecycle<Recorder>(
            &int_subject, &rec,
            [](Recorder* r, PrintState s) { r->ints.push_back(static_cast<int>(s)); },
            subject_never_freed());
    }

    REQUIRE(guard);
    drain();
    rec = Recorder{};

    lv_subject_set_int(&int_subject, 2);
    lv_subject_set_string(&str_subject, "x");
    guard.reset();
    drain();

    CHECK(rec.ints.empty());
    CHECK(rec.strings.empty());
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Factory: a dead subject lifetime drops the queued call and frees the context",
                 "[factory][observer][subject_lifetime]") {
    helix::Subject subject;
    subject.init_int(0);
    SubjectLifetime lifetime = std::make_shared<bool>(true);
    Recorder rec;
    auto state = std::make_shared<int>(0);
    std::weak_ptr<int> weak_state = state;

    auto guard = observe<int>(
        &subject, &rec,
        [state](Recorder* r, int v) {
            r->ints.push_back(v);
            *state = v;
        },
        lifetime);
    state.reset();
    drain();
    rec = Recorder{};

    lv_subject_set_int(&subject, 9);
    // Owner teardown order: signal death, then deinit frees the observer node.
    *lifetime = false;
    subject.reset();
    guard.reset(); // must not touch the freed observer (ASAN)
    drain();

    CHECK(rec.ints.empty());
    CHECK(weak_state.expired());
}

namespace {
// Sets *flag when the handler holding it is destroyed. Moves hand the flag over,
// so only the last live copy reports.
struct DestroyProbe {
    bool* flag;
    explicit DestroyProbe(bool* f) : flag(f) {}
    DestroyProbe(const DestroyProbe& o) : flag(o.flag) {}
    DestroyProbe(DestroyProbe&& o) noexcept : flag(std::exchange(o.flag, nullptr)) {}
    ~DestroyProbe() {
        if (flag)
            *flag = true;
    }
};
} // namespace

TEST_CASE_METHOD(LVGLTestFixture,
                 "Factory: an immediate handler that resets its own guard outlives the call",
                 "[factory][observer][safety]") {
    helix::Subject subject;
    subject.init_int(0);
    Recorder rec;
    static bool handler_destroyed = false;
    static bool destroyed_mid_call = true;
    static ObserverGuard* self_guard = nullptr;
    ObserverGuard guard;
    self_guard = &guard;

    guard = observe<int>(
        &subject, &rec,
        [probe = DestroyProbe(&handler_destroyed)](Recorder* r, int v) {
            r->ints.push_back(v);
            if (v == 1) {
                self_guard->reset();
                destroyed_mid_call = handler_destroyed;
            }
        },
        subject_never_freed(), Dispatch::Immediate);
    handler_destroyed = false;

    lv_subject_set_int(&subject, 1);
    CHECK_FALSE(destroyed_mid_call);
    CHECK(handler_destroyed);
    CHECK_FALSE(guard);

    lv_subject_set_int(&subject, 2);
    CHECK(rec.ints == std::vector<int>{0, 1});

    self_guard = nullptr;
}

// ObserverGuard must not skip lv_observer_delete() for subjects
//        StaticSubjectRegistry never frees.
//
// invalidate_all() marks "the registry's subjects were just freed by
// deinit_all()". Subjects the registry does NOT free, the file-static theme
// globals (ui_breakpoint, ui_breakpoint_v, ui_is_portrait) are the live
// examples, are reseeded in place, never freed, and their owners declare
// that with ObserverGuard::mark_subject_teardown_exempt(). An epoch bump
// elsewhere in the process must not suppress removal of an observer on such
// a subject. A suppressed removal frees the observer context while the
// observer stays on the live subject; the next lv_subject_notify() then
// reads the freed context.

namespace {

struct CountingPanel {
    int notifications = 0;
};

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
