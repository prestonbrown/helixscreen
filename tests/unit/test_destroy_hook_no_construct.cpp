// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_destroy_hook_no_construct.cpp
 * @brief Subject teardown hooks act on the panel instance that exists and never
 *        build one (prestonbrown/helixscreen#1810).
 *
 * HomePanel and BedMeshPanel register a StaticPanelRegistry destroy hook from
 * init_subjects(); BeltTensionPanel registers a StaticSubjectRegistry deinit
 * hook, which runs after destroy_all() has freed every panel. Each hook reaches
 * the process-wide instance. A hook that reached it through the constructing
 * lazy_global getter would build a whole panel during shutdown, against a
 * PrinterState and LVGL that are being torn down.
 *
 * "Constructed" is observed through lazy_global_if_exists<T>(): the only way
 * the slot becomes non-null is lazy_global<T> building an instance.
 */

#include "ui_panel_bed_mesh.h"
#include "ui_panel_belt_tension.h"
#include "ui_panel_home.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/printer_state_test_access.h"
#include "app_globals.h"
#include "core/static_panel_registry.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "printer_state.h"

#include <lvgl.h>
#include <memory>

#include "../catch_amalgamated.hpp"

using helix::lazy_global_if_exists;
using helix::ui::UpdateQueue;

namespace {

/// The global panels are built against the process-wide PrinterState, so its
/// subjects must exist; every case starts and ends with no lazy_global alive.
class DestroyHookFixture : public LVGLUITestFixture {
  public:
    DestroyHookFixture() {
        helix::PrinterStateTestAccess::reset(get_printer_state());
        get_printer_state().init_subjects(false);
        free_globals();
    }

    ~DestroyHookFixture() override {
        free_globals();
    }

    static void free_globals() {
        UpdateQueue::instance().drain();
        StaticPanelRegistry::instance().destroy_all();
        UpdateQueue::instance().drain();
    }

  protected:
    // Written by a check hook registered in the test body. Members, not
    // locals: a failed REQUIRE skips the test's destroy_all(), and the
    // destructor's free_globals() then runs the hook after the body's locals
    // are gone.
    const void* expected_panel_ = nullptr;
    bool alive_at_check_ = false;
    bool subject_at_check_ = true;
};

bool xml_subject_exists(const char* name) {
    return lv_xml_get_subject(nullptr, name) != nullptr;
}

} // namespace

// HomePanel and BedMeshPanel ("...Subjects" hooks, StaticPanelRegistry)

namespace {

template <class Panel> class PanelHookFixture : public DestroyHookFixture {};

template <class Panel> struct PanelUnderTest;

template <> struct PanelUnderTest<HomePanel> {
    static constexpr const char* subject = "home_populated_pages";
    static std::unique_ptr<HomePanel> make_local() {
        return std::make_unique<HomePanel>(get_printer_state(), nullptr);
    }
    static HomePanel& global() {
        return get_global_home_panel();
    }
};

template <> struct PanelUnderTest<BedMeshPanel> {
    static constexpr const char* subject = "bed_mesh_calibrate_state";
    static std::unique_ptr<BedMeshPanel> make_local() {
        return std::make_unique<BedMeshPanel>();
    }
    static BedMeshPanel& global() {
        return get_global_bed_mesh_panel();
    }
};

} // namespace

TEMPLATE_TEST_CASE_METHOD(PanelHookFixture,
                          "a panel's subjects hook deinits the live global and builds none",
                          "[destroy_hook][home][bed_mesh]", HomePanel, BedMeshPanel) {
    using Under = PanelUnderTest<TestType>;
    REQUIRE(lazy_global_if_exists<TestType>() == nullptr);

    SECTION("no global was ever built") {
        auto local = Under::make_local();
        local->init_subjects();
        StaticPanelRegistry::instance().destroy_all();
        CHECK(lazy_global_if_exists<TestType>() == nullptr);
        local.reset();
        CHECK(lazy_global_if_exists<TestType>() == nullptr);
    }
    SECTION("the global was already destroyed") {
        // The hook registers before the global does, so destroy_all() frees the
        // global first and then runs the hook against an empty slot.
        Under::make_local()->init_subjects();
        Under::global();
        REQUIRE(lazy_global_if_exists<TestType>() != nullptr);
        StaticPanelRegistry::instance().destroy_all();
        CHECK(lazy_global_if_exists<TestType>() == nullptr);
    }
    SECTION("the global is live") {
        TestType& panel = Under::global();
        this->expected_panel_ = &panel;
        // Runs between the subjects hook and the panel's own destruction.
        StaticPanelRegistry::instance().register_destroy("HookCheck", [this] {
            this->alive_at_check_ = lazy_global_if_exists<TestType>() == this->expected_panel_;
            this->subject_at_check_ = xml_subject_exists(Under::subject);
        });
        panel.init_subjects();
        REQUIRE(xml_subject_exists(Under::subject));

        StaticPanelRegistry::instance().destroy_all();
        CHECK(this->alive_at_check_);
        CHECK_FALSE(this->subject_at_check_);
    }
}

// BeltTensionPanel ("BeltTensionPanel", StaticSubjectRegistry)

TEST_CASE_METHOD(DestroyHookFixture,
                 "BeltTensionPanel deinit hook builds no panel when none was built",
                 "[destroy_hook][belt_tension]") {
    REQUIRE(lazy_global_if_exists<BeltTensionPanel>() == nullptr);
    {
        BeltTensionPanel local;
        local.init_subjects();
        REQUIRE(StaticSubjectRegistry::instance().deinit_one("BeltTensionPanel"));
        CHECK(lazy_global_if_exists<BeltTensionPanel>() == nullptr);
    }
    CHECK(lazy_global_if_exists<BeltTensionPanel>() == nullptr);
}

TEST_CASE_METHOD(DestroyHookFixture,
                 "BeltTensionPanel deinit hook builds no panel after destroy_all freed it",
                 "[destroy_hook][belt_tension]") {
    // Application::shutdown() order: panels first, then subject deinit.
    get_global_belt_tension_panel().init_subjects();
    StaticPanelRegistry::instance().destroy_all();
    REQUIRE(lazy_global_if_exists<BeltTensionPanel>() == nullptr);

    REQUIRE(StaticSubjectRegistry::instance().deinit_one("BeltTensionPanel"));
    CHECK(lazy_global_if_exists<BeltTensionPanel>() == nullptr);
}

TEST_CASE_METHOD(DestroyHookFixture,
                 "BeltTensionPanel deinit hook deinits the live global's subjects",
                 "[destroy_hook][belt_tension]") {
    BeltTensionPanel& panel = get_global_belt_tension_panel();
    panel.init_subjects();
    REQUIRE(xml_subject_exists("bt_verdict"));

    REQUIRE(StaticSubjectRegistry::instance().deinit_one("BeltTensionPanel"));
    CHECK(lazy_global_if_exists<BeltTensionPanel>() == &panel);
    CHECK_FALSE(xml_subject_exists("bt_verdict"));
}
