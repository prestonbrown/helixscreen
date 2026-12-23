// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2025-2026 356C LLC

#include "ui_ams_context_menu.h"
#include "ui_ams_lane_bar.h"
#include "ui_ams_lane_spool.h"
#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_color_picker_view.h"
#include "ui_guided_device_flow.h"
#include "ui_panel_print_status.h"
#include "ui_print_completion_modal.h"
#include "ui_tile_edit_callout.h"

#include "../helix_test_fixture.h"
#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/print_status_panel_test_access.h"
#include "../test_helpers/scoped_subject_registry_isolation.h"
#include "../test_helpers/strict_anomalies.h"
#include "buffer_status_modal.h"
#include "core/observer_factory.h"
#include "core/observer_guard.h"
#include "core/static_subject_registry.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "detection_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "lock_manager.h"
#include "src/ui/panel_widgets/dryer_model.h"
#include "src/ui/panel_widgets/filament_sensor_widget.h"
#include "src/ui/panel_widgets/print_status_model.h"
#include "src/ui/panel_widgets/print_status_widget.h"
#include "tile_color.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <lvgl.h>
#include <new>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix::ui;
using helix::ui::UpdateQueue;

// Entries registered once per process survive a printer switch.
//
// A printer switch re-runs only the rebuild path. Component registration and
// anything behind a process-once guard does not run again, so an entry those
// register must still be in the registry after the switch, or the next switch
// and process exit find nothing to tear down.

namespace {

bool registered(const char* name) {
    const std::vector<std::string> names = StaticSubjectRegistry::instance().names();
    return std::find(names.begin(), names.end(), name) != names.end();
}

/// Apply a printer switch to @p name and report whether the entry is still registered.
bool survives_switch(const char* name) {
    REQUIRE(StaticSubjectRegistry::instance().deinit_one(
        name, StaticSubjectRegistry::Scope::PrinterSwitch));
    return registered(name);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Subjects and cleanups registered once per process outlive a printer switch",
                 "[ams][sidebar][subjects][shutdown]") {
    // The fixture runs helix::register_xml_components(); the AMS panels' process-once
    // registration creates the rest. A switch re-runs neither.
    helix::ui::ensure_color_picker_view_subjects();
    helix::ui::AmsOperationSidebar::register_callbacks_static();
    ui_ams_slot_register(); // registers ams_lane_spool too
    ui_ams_lane_bar_register();
    for (const char* name :
         {"XmlSubjects", "ColorPickerView", "AmsSidebarButtonGatingReset", "AmsSidebarButtonGating",
          "AmsSlotWidgets", "AmsLaneSpoolWidgets", "AmsLaneBarWidgets"}) {
        CAPTURE(name);
        CHECK(survives_switch(name));
    }
    for (const char* subject :
         {"ams_sidebar_unload_disabled", "ams_sidebar_load_disabled", "ams_sidebar_reset_disabled",
          "ams_sidebar_check_gates_disabled", "ams_sidebar_load_hidden",
          "ams_sidebar_unload_hidden", "ams_sidebar_unload_picks", "ams_sidebar_mount_hidden",
          "ams_sidebar_mount_disabled", "ams_sidebar_park_hidden", "ams_sidebar_park_disabled",
          "ams_sidebar_action_reason", "ams_sidebar_action_reason_shown",
          "ams_sidebar_supports_reset", "color_picker_cell_selected"}) {
        CAPTURE(subject);
        CHECK(lv_xml_get_subject(nullptr, subject) != nullptr);
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Static subjects drop their names and observers at deinit and come back at init",
                 "[modal][ams][subjects][shutdown][1959]") {
    const auto attach_status = [](const char* flow) {
        const helix::ui::GuidedDeviceFlow* found = helix::ui::find_guided_device_flow(flow);
        REQUIRE(found != nullptr);
        found->attach_status(lv_screen_active());
    };
    struct Source {
        const char* registry_name;
        const char* subject;
        std::function<void()> init;
        bool on_demand; ///< Published once per process, so a printer switch spares it.
    };
    helix::ui::register_builtin_guided_device_flows();
    const Source sources[] = {
        {"BufferStatusModalSubjects", "buf_fault_distance", [] { BufferStatusModal modal; }, true},
        {"AmsContextMenuSubjects", "ams_slot_park",
         [] { helix::ui::AmsContextMenu::init_subjects(); }, true},
        {"DetectionManager", "detection_bed_check_switchable",
         [] { helix::detection::DetectionManager::instance().init(nullptr, nullptr); }, true},
#if HELIX_HAS_CFS
        {"CfsCutterSubjects", "cfs_cutter_status", [&] { attach_status("cfs_cutter"); }, true},
#endif
        {"IndxFlowSubjects", "indx_flow_status", [&] { attach_status("indx_cycle_all"); }, true},
        {"FilamentSensorWidget", "filament_tile_source",
         [] { helix::register_filament_sensor_widget(); }, false},
        {"DryerModelSubjects", "home_dryer_available", [] { helix::dryer_model::init_subjects(); },
         false},
        {"PrintCompletion", "print_completion_has_estimate",
         [] { helix::init_print_completion_subjects(); }, false},
        {"LockManager", "lock_pin_set", [] { helix::LockManager::instance().init_subjects(); },
         false},
        {"PrintStatusModelSubjects", "print_status_idle_detail",
         [] { helix::print_status_model_init_subjects(); }, false},
        {"TileColorSubjects", "tile_color_selected", [] { helix::tile_color::register_subjects(); },
         true},
        {"TileEditCallout", "tile_callout_title",
         [] { helix::ui::TileEditCallout::register_callbacks(); }, true},
    };
    for (const Source& source : sources) {
        CAPTURE(source.registry_name);
        // From down, the init adds one entry: a second would tear these subjects down again.
        if (registered(source.registry_name)) {
            REQUIRE(StaticSubjectRegistry::instance().deinit_one(source.registry_name));
        }
        const size_t entries = StaticSubjectRegistry::instance().count();
        source.init();
        CHECK(StaticSubjectRegistry::instance().count() == entries + 1);
        if (source.on_demand) {
            CHECK(survives_switch(source.registry_name));
        }
        lv_subject_t* subject = lv_xml_get_subject(nullptr, source.subject);
        REQUIRE(subject != nullptr);
        lv_obj_t* bound = lv_obj_create(lv_screen_active());
        lv_subject_add_observer_obj(subject, [](lv_observer_t*, lv_subject_t*) {}, bound, nullptr);

        REQUIRE(StaticSubjectRegistry::instance().deinit_one(source.registry_name));
        CHECK(lv_xml_get_subject(nullptr, source.subject) == nullptr);
        CHECK(lv_ll_get_head(&subject->subs_ll) == nullptr);
        // Its observer went with the subject, so the object deletes without touching it.
        lv_obj_delete(bound);

        source.init();
        CHECK(registered(source.registry_name));
        CHECK(lv_xml_get_subject(nullptr, source.subject) == subject);
    }
}

// A deinitialized subject refuses observers until it is initialized again.
//
// helix::Subject::reset() empties the observer list but leaves the subject's type
// set, and every init_*() starts from a fresh list without freeing the old one. An observer
// attached in between would be orphaned by the next init, along with the context its user_data owns
// (prestonbrown/helixscreen#1279). The refusal is logged, so an attach in that window is visible
// rather than silent.

namespace {

int g_refusal_lines = 0;

void refusal_log_cb(lv_log_level_t level, const char* buf) {
    if (level == LV_LOG_LEVEL_WARN &&
        std::string(buf).find("Subject is deinitialized; observer refused") != std::string::npos) {
        ++g_refusal_lines;
    }
}

// Registered for the test body only; nullptr restores LVGL's default print path.
class ScopedRefusalCounter {
  public:
    ScopedRefusalCounter() {
        g_refusal_lines = 0;
        lv_log_register_print_cb(refusal_log_cb);
    }
    ~ScopedRefusalCounter() {
        lv_log_register_print_cb(nullptr);
    }
    ScopedRefusalCounter(const ScopedRefusalCounter&) = delete;
    ScopedRefusalCounter& operator=(const ScopedRefusalCounter&) = delete;

    static int count() {
        return g_refusal_lines;
    }
};

int g_raw_calls = 0;
void counting_cb(lv_observer_t* /*observer*/, lv_subject_t* /*subject*/) {
    ++g_raw_calls;
}

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "Deinitialized subject refuses a widget-bound observer",
                 "[observer][subject_lifetime][1279]") {
    helix::Subject subject;
    subject.init_int(0);
    subject.reset();

    lv_obj_t* obj = lv_obj_create(test_screen());
    const uint32_t events_before = lv_obj_get_event_count(obj);

    ScopedRefusalCounter refusals;
    lv_observer_t* observer = lv_subject_add_observer_obj(&subject, counting_cb, obj, nullptr);

    CHECK(observer == nullptr);
    CHECK(lv_ll_get_len(&subject.get()->subs_ll) == 0);
    // A refused bind must not leave an unsubscribe-on-delete callback on the widget.
    CHECK(lv_obj_get_event_count(obj) == events_before);
    CHECK(ScopedRefusalCounter::count() == 1);

    lv_obj_delete(obj);
}

// The binders own heap user data they hand to the observer; a refused attach must
// leave no NULL dereference, no applied style and no allocation behind.
TEST_CASE_METHOD(LVGLTestFixture, "Style and span binders survive a deinitialized subject",
                 "[observer][subject_lifetime][1279]") {
    // This case binds to a deinitialized subject on purpose.
    helix::test::AllowAnomaly refusal("observer_refused_deinit_subject");
    helix::Subject subject;
    subject.init_int(1);
    subject.reset();

    static lv_style_t style;
    lv_style_init(&style);
    lv_style_set_bg_opa(&style, 77);
    lv_obj_t* obj = lv_obj_create(test_screen());
    REQUIRE(lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) != 77);

    SECTION("lv_obj_bind_style") {
        CHECK(lv_obj_bind_style(obj, &style, LV_PART_MAIN, &subject, 1) == nullptr);
        CHECK(lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) != 77);
    }
    SECTION("lv_obj_bind_style_prop") {
        CHECK(lv_obj_bind_style_prop(obj, LV_STYLE_BG_OPA, LV_PART_MAIN, &subject) == nullptr);
    }
    SECTION("lv_obj_bind_flag_if_eq") {
        CHECK(lv_obj_bind_flag_if_eq(obj, &subject, LV_OBJ_FLAG_HIDDEN, 1) == nullptr);
        CHECK_FALSE(lv_obj_is_hidden(obj));
    }
    SECTION("lv_obj_bind_state_if_eq") {
        CHECK(lv_obj_bind_state_if_eq(obj, &subject, LV_STATE_DISABLED, 1) == nullptr);
        CHECK_FALSE(lv_obj_has_state(obj, LV_STATE_DISABLED));
    }
    SECTION("lv_obj_bind_checked") {
        const uint32_t events_before = lv_obj_get_event_count(obj);
        CHECK(lv_obj_bind_checked(obj, &subject) == nullptr);
        // No write-back handler into a subject the widget does not observe.
        CHECK(lv_obj_get_event_count(obj) == events_before);
    }
    SECTION("lv_spangroup_bind_span_text") {
        lv_obj_t* group = lv_spangroup_create(test_screen());
        lv_span_t* span = lv_spangroup_add_span(group);
        CHECK(lv_spangroup_bind_span_text(group, span, &subject, "%d") == nullptr);
        lv_obj_delete(group);
    }
    CHECK(lv_ll_get_len(&subject.get()->subs_ll) == 0);

    lv_obj_delete(obj);
    lv_style_reset(&style);
}

namespace {
helix::Subject& deinit_probe_subject() {
    static helix::Subject subject;
    static bool registered = false;
    if (!registered) {
        lv_xml_register_subject(nullptr, "deinit_probe_subject", &subject);
        registered = true;
    }
    return subject;
}

} // namespace

// A panel's helix::Subject members hold a clean, observer-refusing node before
//        init_subjects(), whatever bytes the allocation held (#1423).
//
// The panel is constructed into storage pre-filled with 0x02 bytes: read as an
// lv_subject_t that is type LV_SUBJECT_TYPE_INT with a non-null subscriber
// list, the garbage lv_subject_set_int() would walk. Each helix::Subject member
// gets its own freshly created node from LVGL, so a premature publish sees an
// empty list and an observer is refused until init.

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrintStatusPanel subjects refuse observers before init_subjects() (#1423)",
                 "[print_status][subject_lifetime]") {
    // This case binds to a deinitialized subject on purpose.
    helix::test::AllowAnomaly refusal("observer_refused_deinit_subject");
    // Heap storage the constructor cannot see being filled, so the pattern
    // survives to the constructor and only the members' own initializers can
    // clear it.
    void* storage = std::malloc(sizeof(PrintStatusPanel));
    REQUIRE(storage != nullptr);
    std::memset(storage, LV_SUBJECT_TYPE_INT, sizeof(PrintStatusPanel));

    auto* panel = new (storage) PrintStatusPanel(state(), nullptr);
    REQUIRE_FALSE(panel->are_subjects_initialized());

    for (lv_subject_t* subject :
         {PrintStatusPanelTestAccess::print_controls_enabled_subject(*panel),
          PrintStatusPanelTestAccess::gcode_viewer_mode_subject(*panel)}) {
        REQUIRE(subject != nullptr);
        CHECK(lv_ll_get_head(&subject->subs_ll) == nullptr);
        CHECK(subject->deinitialized == 1);

        // The premature publish on_print_state_changed() makes walks an empty list.
        lv_subject_set_int(subject, 1);
        lv_subject_set_string(subject, "x");
        CHECK(lv_ll_get_head(&subject->subs_ll) == nullptr);

        // An observer cannot attach to an uninitialized subject either.
        int calls = 0;
        auto* observer = lv_subject_add_observer(
            subject,
            [](lv_observer_t* o, lv_subject_t*) {
                ++*static_cast<int*>(lv_observer_get_user_data(o));
            },
            &calls);
        CHECK(observer == nullptr);
        lv_subject_set_int(subject, 2);
        CHECK(calls == 0);
    }

    UpdateQueue::instance().drain();
    panel->~PrintStatusPanel();
    std::free(storage);
    UpdateQueue::instance().drain();
}

// A subject source that is rebuilt must not leave its old deinit behind.
//
// Entries are keyed by name because the name identifies a subject source, not a
// registration event. A source that is torn down and re-created re-registers
// under the same name; if both entries survived, shutdown would run a callback
// closed over the destroyed instance alongside the live one.
//
// Cases use deinit_one() rather than deinit_all() so they never touch the other
// entries the process-wide registry is holding for the rest of the suite; the
// deinit_all() case runs against an isolated registry.

TEST_CASE_METHOD(HelixTestFixture,
                 "StaticSubjectRegistry deinit_all at a printer switch keeps what the rebuild "
                 "does not re-register",
                 "[core][subjects]") {
    // The one case here that fires deinit_all(): it walks an isolated registry, so only
    // this case's entries run and the process-wide ones come back afterwards.
    using Lifetime = StaticSubjectRegistry::Lifetime;
    using Scope = StaticSubjectRegistry::Scope;
    ScopedSubjectRegistryIsolation isolated;
    auto& registry = StaticSubjectRegistry::instance();

    std::vector<std::string> ran;
    registry.register_deinit("Printer", [&ran]() { ran.emplace_back("printer"); });
    registry.register_deinit(
        "Process", [&ran]() { ran.emplace_back("process"); }, Lifetime::Process);
    registry.register_deinit(
        "Rerun", [&ran]() { ran.emplace_back("rerun"); }, Lifetime::ProcessRunOnSwitch);
    // A callback that re-registers a kept entry and adds a new one mid-walk.
    registry.register_deinit("Rebuilder", [&ran, &registry]() {
        ran.emplace_back("rebuilder");
        registry.register_deinit(
            "Process", [&ran]() { ran.emplace_back("process:new"); }, Lifetime::Process);
        registry.register_deinit("Fresh", [&ran]() { ran.emplace_back("fresh"); });
    });

    registry.deinit_all(Scope::PrinterSwitch);

    // Reverse order, and the Process entry is neither run nor dropped.
    CHECK(ran == std::vector<std::string>{"rebuilder", "rerun", "printer"});
    // Survivors keep their slots ahead of what the walk registered.
    CHECK(registry.names() == std::vector<std::string>{"Process", "Rerun", "Fresh"});

    // A second switch runs what the rebuild registered and the run-on-switch cleanup again.
    ran.clear();
    registry.deinit_all(Scope::PrinterSwitch);
    CHECK(ran == std::vector<std::string>{"fresh", "rerun"});
    CHECK(registry.names() == std::vector<std::string>{"Process", "Rerun"});

    // Exit runs everything left, and the re-registered callback is the one that runs.
    ran.clear();
    registry.deinit_all(Scope::ProcessExit);
    CHECK(ran == std::vector<std::string>{"rerun", "process:new"});
    CHECK(registry.count() == 0);

    // An emptied registry takes fresh registrations.
    ran.clear();
    registry.register_deinit("Again", [&ran]() { ran.emplace_back("again"); });
    registry.deinit_all();
    CHECK(ran == std::vector<std::string>{"again"});
}
