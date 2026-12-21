// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_debug_bundle_modal.cpp
 * @brief The debug-bundle modal's status line follows the upload: it says it is
 *        collecting until the POST starts, then that it is uploading, then the
 *        modal shows the share code (prestonbrown/helixscreen#2374).
 *
 * The collector and the worker are stubs: the collect override blocks until the
 * test lets it go, and HELIX_BUNDLE_WORKER_URL points at a loopback stub, so
 * nothing leaves the process.
 */

#include "ui_debug_bundle_modal.h"
#include "ui_nav_manager.h"

#include "../counting_worker_stub.h"
#include "../lvgl_ui_test_fixture.h"
#include "core/update_queue.h"
#include "netd_test_server.h"
#include "system/bundle_timeline.h"
#include "system/debug_bundle_collector.h"

#include <atomic>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

namespace {

struct SubjectLog {
    std::vector<std::string> entries;
};

void on_state(lv_observer_t* o, lv_subject_t* s) {
    auto* log = static_cast<SubjectLog*>(lv_observer_get_user_data(o));
    log->entries.push_back("state=" + std::to_string(lv_subject_get_int(s)));
}

void on_status(lv_observer_t* o, lv_subject_t* s) {
    auto* log = static_cast<SubjectLog*>(lv_observer_get_user_data(o));
    log->entries.push_back(std::string("status=") + lv_subject_get_string(s));
}

class DebugBundleModalFixture : public LVGLUITestFixture {
  protected:
    DebugBundleModalFixture() {
        base_ = lv_obj_create(test_screen());
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(helix::PanelId::Home)] = base_;
        NavigationManager::instance().set_panels(panels);

        url_.set(stub_.url());
        opt_in_.set("1");
        helix::DebugBundleCollector::set_collect_override_for_test(
            [this](const helix::BundleOptions&) {
                while (!release_collect_) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                return nlohmann::json{{"diag_upload_marked", false}};
            });
    }

    ~DebugBundleModalFixture() override {
        release_collect_ = true;
        helix::DebugBundleCollector::set_collect_override_for_test(nullptr);
        lv_obj_delete(base_);
    }

    lv_obj_t* base_ = nullptr;
    std::atomic<bool> release_collect_{false};
    helix_test::CountingWorkerStub stub_{"{\"share_code\":\"TESTCODE\"}"};
    helix_test::EnvVarGuard url_{"HELIX_BUNDLE_WORKER_URL"};
    helix_test::EnvVarGuard opt_in_{"HELIX_DIAGNOSTIC_UPLOADS"};
};

} // namespace

TEST_CASE_METHOD(DebugBundleModalFixture,
                 "debug bundle modal: collecting, then uploading, then done, in that order",
                 "[debug-bundle][ui]") {
    DebugBundleModal modal;
    REQUIRE(modal.show_modal(test_screen()));

    lv_subject_t* state = lv_xml_get_subject(nullptr, "debug_bundle_state");
    lv_subject_t* status = lv_xml_get_subject(nullptr, "debug_bundle_status");
    REQUIRE(state != nullptr);
    REQUIRE(status != nullptr);

    // An observer reports the current value when it is added; drop that one.
    SubjectLog log;
    lv_subject_add_observer(state, on_state, &log);
    lv_subject_add_observer(status, on_status, &log);
    log.entries.clear();

    lv_obj_t* upload = lv_obj_find_by_name(modal.dialog(), "btn_upload");
    REQUIRE(upload != nullptr);
    lv_obj_send_event(upload, LV_EVENT_CLICKED, nullptr);

    // Collection is held open: the line must still say so after the queue ran.
    for (int i = 0; i < 20; ++i) {
        helix::ui::UpdateQueue::instance().drain();
        lv_timer_handler();
    }
    CHECK(std::string(lv_subject_get_string(status)) == lv_tr("Collecting data..."));
    CHECK(lv_subject_get_int(state) == 1);

    release_collect_ = true;
    REQUIRE(wait_until([&] { return lv_subject_get_int(state) == 2; }));

    const std::vector<std::string> expected = {
        "state=1",
        std::string("status=") + lv_tr("Collecting data..."),
        std::string("status=") + lv_tr("Uploading..."),
        "state=2",
    };
    CHECK(log.entries == expected);
    CHECK(stub_.request_count() == 1);
}

TEST_CASE("BundleTimeline: the summary names the three largest steps, largest first",
          "[debug-bundle]") {
    helix::BundleTimeline t;
    t.record("system", 40);
    t.record("klipper_log", 3210, 1490000);
    t.record("settings", 5);
    t.record("moonraker_log", 640, 470000);
    t.record("kernel_log", 90);

    CHECK(t.summary(4100) == "total 4100 ms; largest: klipper_log 3210 ms, moonraker_log 640 ms, "
                             "kernel_log 90 ms");
}
