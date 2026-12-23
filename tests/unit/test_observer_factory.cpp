// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
/**
 * @file test_observer_factory.cpp
 * @brief Unit tests for observer factory helpers
 *
 * Tests the observe_* factory functions for correctness,
 * edge cases, and behavior preservation.
 */

#include "../lvgl_test_fixture.h"
#include "core/observer_factory.h"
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
