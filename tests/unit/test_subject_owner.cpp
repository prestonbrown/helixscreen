// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_subject_owner.cpp
 * @brief helix::Subject owns one lv_subject_create() node whose address never changes.
 *
 * Cached getters, the XML subject registry, SubjectDebugRegistry and ObserverGuard key on
 * a subject's address across a printer switch's teardown and re-init, so reset() keeps the
 * node and every init_*() reuses it. The cases that need LVGL down run in a fresh process.
 */

#include "../lvgl_test_fixture.h"
#include "../test_helpers/fresh_process.h"
#include "../test_helpers/strict_anomalies.h"
#include "core/observer_guard.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "display_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "lvgl/lvgl_private.h"
#include "subject_managed_panel.h"

#include <cstdlib>
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

extern char** environ; // the libc environment, handed to the child process

using helix::Subject;

namespace {

int g_calls = 0;
void count_cb(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {
    ++g_calls;
}

uint32_t observer_count(lv_subject_t* subject) {
    return lv_ll_get_len(&subject->subs_ll);
}

uint32_t live_subject_nodes() {
    return lv_ll_get_len(&LV_GLOBAL_DEFAULT()->subject_ll);
}

/// Set only in the process run_case_in_fresh_process() starts; the child cases skip without
/// it, so the serial hidden-set run (make test-hidden) never takes LVGL down under its
/// neighbours.
constexpr const char* kChildEnv = "HELIX_SUBJECT_CHILD_CASE";

struct ManagedOwner {
    SubjectManager subjects_;
    helix::Subject value_{};

    void init_subjects() {
        value_.init_int(7);
        subjects_.register_subject(&value_, "manager_lifetime_probe");
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Moving a Subject keeps its handle and re-points the owner",
                 "[subject][raii]") {
    Subject a;
    a.init_int(4);
    lv_subject_t* const handle = &a;

    Subject b(std::move(a));
    CHECK(&b == handle);
    CHECK(&a == nullptr);
    CHECK(Subject::owner_of(handle) == std::addressof(b));

    std::vector<Subject> lanes(3);
    std::vector<lv_subject_t*> handles;
    for (auto& lane : lanes) {
        lane.init_int(0);
        handles.push_back(&lane);
    }
    lanes.reserve(lanes.capacity() * 4 + 8);
    for (size_t i = 0; i < lanes.size(); ++i) {
        CHECK(&lanes[i] == handles[i]);
        CHECK(Subject::owner_of(handles[i]) == std::addressof(lanes[i]));
    }
}

TEST_CASE_METHOD(LVGLTestFixture, "Subject destructor frees its node once the update queue drains",
                 "[subject][raii]") {
    auto& queue = helix::ui::UpdateQueue::instance();
    queue.drain();
    const uint32_t before = live_subject_nodes();
    {
        Subject s;
        s.init_int(1);
        REQUIRE(lv_subject_add_observer(&s, count_cb, nullptr) != nullptr);
        REQUIRE(live_subject_nodes() == before + 1);
    }
    CHECK(live_subject_nodes() == before + 1);
    queue.drain();
    CHECK(live_subject_nodes() == before);
    {
        Subject never_initialized;
        REQUIRE(live_subject_nodes() == before + 1);
        Subject taker(std::move(never_initialized));
    }
    queue.drain();
    CHECK(live_subject_nodes() == before);
}

TEST_CASE_METHOD(
    LVGLTestFixture,
    "An ObserverGuard destroyed after its Subject deletes its observer without a double free",
    "[subject][raii]") {
    auto& queue = helix::ui::UpdateQueue::instance();
    queue.drain();
    const uint32_t before = live_subject_nodes();
    ObserverGuard guard; // outlives the subject, and carries no lifetime token
    lv_subject_t* node = nullptr;
    {
        Subject s;
        s.init_int(0);
        node = &s;
        guard = ObserverGuard(node, count_cb, nullptr);
        REQUIRE(observer_count(node) == 1);
    }
    REQUIRE(live_subject_nodes() == before + 1);
    guard.reset();
    CHECK(observer_count(node) == 0);
    queue.drain();
    CHECK(live_subject_nodes() == before);
}

TEST_CASE_METHOD(LVGLTestFixture,
                 "Subject re-init while live orphans the old observers and reports it",
                 "[subject][raii]") {
    Subject s;
    s.init_int(1);
    ObserverGuard guard(&s, count_cb, nullptr);
    REQUIRE(observer_count(&s) == 1);
    const uint32_t reported = Subject::anomalies_reported();

    helix::test::AllowAnomaly allow("subject_reinit_while_live");
    s.init_int(9);
    CHECK(Subject::anomalies_reported() == reported + 1);
    CHECK(observer_count(&s) == 0);
    CHECK(s.is_live());
    CHECK(lv_subject_get_int(&s) == 9);
    // The orphan was not freed, so the guard's delete is its only free.
    guard.reset();
    CHECK(observer_count(&s) == 0);
}

TEST_CASE_METHOD(LVGLTestFixture, "subject_reset reports an unowned subject and leaves it alone",
                 "[subject][raii]") {
    lv_subject_t zeroed{}; // SUBJECT_API_OK: the unowned storage owner_of() must not claim
    CHECK(Subject::owner_of(&zeroed) == nullptr);

    // helix-xml's subjects are the unowned kind: created by LVGL, freed by helix-xml.
    lv_subject_t* unowned = lv_subject_create(LV_SUBJECT_TYPE_INT);
    REQUIRE(unowned != nullptr);
    CHECK(Subject::owner_of(unowned) == nullptr);
    REQUIRE(lv_subject_add_observer(unowned, count_cb, nullptr) != nullptr);
    const uint32_t reported = Subject::anomalies_reported();

    helix::subject_reset(unowned);
    CHECK(Subject::anomalies_reported() == reported + 1);
    CHECK(observer_count(unowned) == 1);
    lv_subject_delete(unowned);
}

// The cases below run their bodies in a fresh process: see run_case_in_fresh_process.
TEST_CASE("Subject constructed before lv_init yields null until init_*", "[subject][raii]") {
    const helix::test::ChildRun child = helix::test::run_case_in_fresh_process(
        "subject child: constructed before lv_init", kChildEnv);
    INFO(child.output);
    CHECK(child.rc == 0);
}

TEST_CASE("Subject destructor after lv_deinit leaves the freed node alone", "[subject][raii]") {
    const helix::test::ChildRun child = helix::test::run_case_in_fresh_process(
        "subject child: destructor after lv_deinit", kChildEnv);
    INFO(child.output);
    CHECK(child.rc == 0);
}

TEST_CASE("LVGL teardown leaves XML-owned and helix::Subject nodes alone once freed",
          "[subject][raii]") {
    const helix::test::ChildRun child = helix::test::run_case_in_fresh_process(
        "subject child: teardown with XML subjects", kChildEnv);
    INFO(child.output);
    CHECK(child.rc == 0);
}

// Every case starts with LVGL up (test_main.cpp's listener), so each child case takes it
// down first. Each runs alone in a fresh process started by its [subject][raii] case.
TEST_CASE("subject child: constructed before lv_init", "[.subject_child]") {
    if (std::getenv(kChildEnv) == nullptr) {
        SKIP("runs only in the process its [subject][raii] case starts");
    }
    REQUIRE(lv_is_initialized()); // test_main.cpp's listener ran lv_init_safe()
    lv_deinit();
    REQUIRE_FALSE(lv_is_initialized());
    Subject s;
    REQUIRE(&s == nullptr);
    // init_* before lv_init allocates nothing.
    s.init_int(4);
    REQUIRE(&s == nullptr);
    REQUIRE_FALSE(s.is_live());

    lv_init();
    REQUIRE(&s == nullptr);
    s.init_int(3);
    REQUIRE(&s != nullptr);
    REQUIRE(s.is_live());
    REQUIRE(lv_subject_get_int(&s) == 3);
    // Every assertion held. Exit here: the test process's statics still hold objects of the
    // LVGL generation lv_deinit() freed, and their destructors free them a second time.
    std::_Exit(0);
}

TEST_CASE("subject child: destructor after lv_deinit", "[.subject_child]") {
    if (std::getenv(kChildEnv) == nullptr) {
        SKIP("runs only in the process its [subject][raii] case starts");
    }
    REQUIRE(lv_is_initialized());
    {
        Subject s;
        s.init_int(1);
        REQUIRE(&s != nullptr);
        lv_deinit();
    }
    CHECK_FALSE(lv_is_initialized());
}

namespace {
// An owned <subject>, and a <subject_expr> whose observer sits on an app-owned helix::Subject.
constexpr const char* kTeardownProbeXml = R"(<component>
  <subjects>
    <subject name="teardown_probe_owned" type="string" value="x"/>
    <subject_expr name="teardown_probe_expr" expr="teardown_probe_input ge 1"/>
  </subjects>
  <view extends="lv_obj">
    <lv_label bind_text="teardown_probe_owned"/>
  </view>
</component>)";
} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "subject child: teardown with XML subjects", "[.subject_child]") {
    if (std::getenv(kChildEnv) == nullptr) {
        SKIP("runs only in the process its [subject][raii] case starts");
    }
    REQUIRE(lv_is_initialized());
    {
        Subject input;
        input.init_int(1);
        lv_xml_register_subject(nullptr, "teardown_probe_input", &input);
        REQUIRE(lv_xml_register_component_from_data("teardown_probe", kTeardownProbeXml) ==
                LV_RESULT_OK);
        REQUIRE(lv_xml_create(lv_screen_active(), "teardown_probe", nullptr) != nullptr);
        lv_subject_set_int(&input, 2);

        helix::ui::teardown_lvgl();
        REQUIRE_FALSE(lv_is_initialized());
        // LVGL up again: `input`'s node died with the old one and must stay untouched,
        // so its next init creates a fresh node instead of writing into the freed one.
        lv_init();
        const uint32_t nodes = live_subject_nodes();
        input.init_int(5);
        REQUIRE(live_subject_nodes() == nodes + 1);
        REQUIRE(lv_subject_get_int(&input) == 5);
    }
    helix::ui::UpdateQueue::instance().drain();
    // Every assertion held. Exit here: the test process's statics still hold objects of the
    // LVGL generation lv_deinit() freed, and their destructors free them a second time.
    std::_Exit(0);
}

TEST_CASE_METHOD(LVGLTestFixture, "SubjectManager flips its death signal before freeing subjects",
                 "[observer][raii][crash_hardening]") {
    ManagedOwner owner;
    owner.init_subjects();

    auto token = owner.subjects_.get_subjects_lifetime();
    REQUIRE(token != nullptr);
    REQUIRE(*token);

    // A guard built the way observe_*() builds one: observer attached, token
    // set. Its reset() after the teardown below must skip
    // lv_observer_delete() on the observer the teardown already freed.
    ObserverGuard guard(&owner.value_, count_cb, nullptr);
    guard.set_alive_token(token);
    REQUIRE(lv_ll_get_len(&owner.value_.get()->subs_ll) == 1);

    owner.subjects_.deinit_all();

    CHECK_FALSE(*token);
    CHECK(lv_ll_get_len(&owner.value_.get()->subs_ll) == 0);

    // The crash-hardening half: this reset() dereferences nothing the
    // teardown freed. With the flip missing it calls lv_observer_delete()
    // on a freed node.
    guard.reset();
    CHECK(lv_ll_get_len(&owner.value_.get()->subs_ll) == 0);
}
