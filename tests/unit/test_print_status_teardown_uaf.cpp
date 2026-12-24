// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_panel_print_status.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/print_status_panel_fixture.h"
#include "../test_helpers/print_status_panel_test_access.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "filament_sensor_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "remote_screen_settings_manager.h"

#include <lvgl.h>
#include <memory>

#include "../catch_amalgamated.hpp"

using helix::ui::UpdateQueue;
using print_status_panel_test::PrintStatusPanelFixture;

// PrintStatusPanel must not touch its widget tree after that tree is deleted
//
// PrintStatusPanel caches raw pointers into a widget tree whose lifetime it does
// not own, and every PrinterState observer it registers lands as a queued
// observe<int> lambda. That gap bites when a queued print-start-progress
// apply is drained from a fixture destructor AFTER lv_obj_delete(root) has
// freed the tree: on_print_start_progress_changed() would run
// lv_bar_set_value() on the freed preparing bar.
//
// The pointers are dropped on the explicit destroy_overlay_ui() path
// (on_ui_destroyed()), but a raw lv_obj_delete gives the panel no call, the
// same hole as PowerPanel (#776 family), closed with an LV_EVENT_DELETE hook on
// the panel root. These tests pin that contract: populate, delete the tree,
// then drain.

namespace {

/// Is the panel's delete hook still installed on `obj` for this panel instance?
///
/// Reaches into LVGL's event list rather than inferring from behavior: the
/// point is that the hook must be gone *before* anything can fire it, and a
/// behavioral probe would have to trigger the very use-after-free under test.
/// Same probe as test_power_panel_teardown_uaf.cpp.
bool delete_hook_installed(lv_obj_t* obj, const void* panel) {
    for (uint32_t i = 0; i < lv_obj_get_event_count(obj); ++i) {
        lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc != nullptr && lv_event_dsc_get_user_data(dsc) == panel) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE_METHOD(
    PrintStatusPanelFixture,
    "PrintStatusPanel queued print-start progress survives a drain after the tree dies",
    "[print_status][teardown][uaf]") {
    // The tree must have populated the pointers, or the null checks pass for the wrong reason.
    REQUIRE(PrintStatusPanelTestAccess::preparing_progress_widget(panel()) != nullptr);
    REQUIRE(panel().get_panel() != nullptr);

    // A print-start-progress change fires the panel's observe<int> observer
    // synchronously; the handler itself is queued. This is the pending lambda
    // that drains after the tree is already gone.
    lv_subject_set_int(state().print_state().get_print_start_progress_subject(), 42);

    // Tree dies while the handler is still sitting in the queue.
    delete_widget_tree();

    // Unguarded, this would run on_print_start_progress_changed() against the
    // freed preparing bar: lv_bar_set_value() on freed memory. SIGSEGV.
    UpdateQueue::instance().drain();

    // The handler must have RUN, not been skipped: it still publishes its own
    // subject, which has no widget subscribers left to notify.
    CHECK(PrintStatusPanelTestAccess::preparing_progress_subject_value(panel()) == 42);
    CHECK(PrintStatusPanelTestAccess::preparing_progress_widget(panel()) == nullptr);
    CHECK(panel().get_panel() == nullptr);
}

// StaticPanelRegistry::destroy_all() runs before lv_deinit(), so in production
// the panel can be destroyed while its widget tree is still alive, the tree is
// then deleted with the panel already freed. If ~PrintStatusPanel() leaves its
// LV_EVENT_DELETE hook installed, that teardown calls on_root_deleted() on
// freed memory.
TEST_CASE_METHOD(PrintStatusPanelFixture,
                 "PrintStatusPanel uninstalls its delete hook when destroyed before its tree",
                 "[print_status][teardown][uaf]") {
    lv_obj_t* tree = panel().get_panel();
    REQUIRE(tree != nullptr);
    // Guards against the test passing for the wrong reason: if create() never
    // installed the hook, its absence after destruction would prove nothing.
    REQUIRE(delete_hook_installed(tree, &panel()));

    const void* dead = &panel();
    UpdateQueue::instance().drain();
    panel_release();

    CHECK_FALSE(delete_hook_installed(tree, dead));

    // The tree outlives the panel exactly as it does under lv_deinit(). With
    // the hook still installed this dereferences freed memory.
    lv_obj_delete(tree);
    UpdateQueue::instance().drain();
    SUCCEED("widget tree torn down after the panel without touching freed memory");
}

// The production memory-reclaim path: destroy_overlay_ui() detaches the tree,
// nulls the panel's pointers, and queues the actual deletion, and the panel can
// be destroyed before that deferred delete executes (StaticPanelRegistry order).
// The delete hook must come off THERE too, or the deferred delete reaches a
// freed panel, and the pointers must drop on this path exactly as they do on a
// raw delete.
TEST_CASE_METHOD(PrintStatusPanelFixture,
                 "PrintStatusPanel explicit teardown drops pointers and disarms the hook",
                 "[print_status][teardown][uaf]") {
    lv_obj_t* tree = panel().get_panel();
    REQUIRE(tree != nullptr);
    REQUIRE(delete_hook_installed(tree, &panel()));

    lv_obj_t* cached = tree;
    panel().destroy_overlay_ui(cached);

    // Deletion is deferred: the tree is detached but still allocated, so these
    // probe it directly rather than inferring from behavior.
    CHECK(cached == nullptr);
    CHECK_FALSE(delete_hook_installed(tree, &panel()));
    CHECK(panel().get_panel() == nullptr);
    CHECK(PrintStatusPanelTestAccess::preparing_progress_widget(panel()) == nullptr);

    // Panel dies before the deferred delete runs; the async pass then tears the
    // tree down with the hook already gone.
    panel_release();
    process_lvgl(50);
    SUCCEED("explicit teardown left nothing armed against the panel");
}

// OverlayBase::rebuild() calls create() again while the replaced root is still
// alive, and only then hands it to safe_delete_subtree(), detached
// synchronously, deleted async. If create() installs the hook on the successor
// without taking it off the predecessor, no uninstall path can ever reach the
// old one again: the destructor and on_ui_destroyed() both work from
// delete_hook_root_, which by then names the successor. A hot-reload rebuild
// followed by shutdown before the async delete tick then fires on_root_deleted()
// through a freed `this`.
TEST_CASE_METHOD(PrintStatusPanelFixture,
                 "PrintStatusPanel moves its delete hook off the root it replaces",
                 "[print_status][teardown][uaf]") {
    lv_obj_t* old_root = panel().get_panel();
    REQUIRE(old_root != nullptr);
    // Guards against the test passing for the wrong reason: if create() never
    // installed the hook, its absence after the rebuild would prove nothing.
    REQUIRE(delete_hook_installed(old_root, &panel()));

    lv_obj_t* new_root = panel().create(test_screen());
    REQUIRE(new_root != nullptr);
    REQUIRE(new_root != old_root);

    CHECK_FALSE(delete_hook_installed(old_root, &panel()));
    CHECK(delete_hook_installed(new_root, &panel()));

    // The failure the stale hook produces: the panel dies with the replaced
    // tree still allocated, and nothing took the hook off it.
    const void* dead = &panel();
    panel_release();
    CHECK_FALSE(delete_hook_installed(old_root, dead));

    lv_obj_delete(old_root);
    lv_obj_delete(new_root);
    root_ = nullptr;
    UpdateQueue::instance().drain();
    SUCCEED("replaced root torn down after the panel without touching freed memory");
}

// OverlayBase::rebuild() deletes the replaced root after overlay_root_ already
// points at the successor. That late delete event must not blank the successor's
// cached pointers.
TEST_CASE_METHOD(PrintStatusPanelFixture,
                 "PrintStatusPanel ignores a replaced root's late delete event",
                 "[print_status][teardown][uaf]") {
    lv_obj_t* old_root = panel().get_panel();
    REQUIRE(old_root != nullptr);

    lv_obj_t* new_root = panel().create(test_screen());
    REQUIRE(new_root != nullptr);
    REQUIRE(new_root != old_root);
    REQUIRE(panel().get_panel() == new_root);

    lv_obj_delete(old_root);
    UpdateQueue::instance().drain();

    CHECK(panel().get_panel() == new_root);
    CHECK(PrintStatusPanelTestAccess::preparing_progress_widget(panel()) != nullptr);

    lv_obj_delete(new_root);
    UpdateQueue::instance().drain();
    root_ = nullptr;
}

// PrintStatusPanel observes subjects owned by two other singletons. Each of
// them frees every observer node it holds in its own deinit_subjects(), so the
// panel's guards have to carry that owner's SubjectLifetime: without it a guard
// stays truthy with a dangling lv_observer_t* and its reset() removes an
// observer that no longer exists. The panel is a process-global, so any test
// that tears one of those singletons down leaves the trap armed for whoever
// destroys the panel next.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrintStatusPanel guards survive an owner singleton's subject teardown",
                 "[print_status][teardown][uaf][observer]") {
    // Both singletons are process-globals whose subjects every later test in
    // this binary resolves by XML name, and deinit_subjects() withdraws those
    // names. Restoring from a destructor, not from the end of the test body,
    // means a failed CHECK or a throw between here and there cannot leave the
    // rest of the shard with a nameless AmsState. AmsState::deinit_subjects()
    // also runs clear_backends(); zero registered backends is the state
    // RegisteredBackend leaves behind, so that side of it needs no restoring.
    struct SubjectOwnerRestore {
        ~SubjectOwnerRestore() {
            helix::AmsState::instance().init_subjects(true);
            helix::FilamentSensorManager::instance().init_subjects();
        }
    } restore_owner_subjects;

    helix::AmsState::instance().init_subjects(true);
    helix::FilamentSensorManager::instance().init_subjects();

    // The lookups the panel performs must resolve, or it attaches nothing and
    // the teardown below would be trivially safe.
    REQUIRE(lv_xml_get_subject(nullptr, "ams_slot_count") != nullptr);
    REQUIRE(lv_xml_get_subject(nullptr, "toolchange_visible") != nullptr);
    REQUIRE(lv_xml_get_subject(nullptr, "filament_sensor_count") != nullptr);

    auto panel = std::make_unique<PrintStatusPanel>(state(), nullptr);
    panel->init_subjects();

    // Frees the observer nodes the panel just attached to both singletons.
    helix::AmsState::instance().deinit_subjects();
    helix::FilamentSensorManager::instance().deinit_subjects();

    // Every guard reset() lands here. Each one that never learned its subject
    // died calls lv_observer_delete() on a freed node.
    panel->deinit_subjects();
    panel.reset();
    UpdateQueue::instance().drain();

    SUCCEED("panel teardown completed without walking freed observer nodes");
}

namespace {

/// The panel with the screen server's subjects set up first, as the app has them,
/// so create() binds its viewer-leaves observer.
struct WatchedPrintStatusFixture : PrintStatusPanelFixture {
    WatchedPrintStatusFixture()
        : PrintStatusPanelFixture([] {
              helix::RemoteScreenSettingsManager::instance().init_subjects();
              return std::shared_ptr<void>();
          }) {}
    ~WatchedPrintStatusFixture() override {
        helix::RemoteScreenSettingsManager::instance().set_viewer_watching(false);
    }
};

/// Observers of the viewer-watching subject bound to @p obj.
int viewer_observers_on(lv_obj_t* obj) {
    lv_subject_t* watching =
        helix::RemoteScreenSettingsManager::instance().subject_viewer_watching();
    int n = 0;
    for (auto* o = static_cast<lv_observer_t*>(lv_ll_get_head(&watching->subs_ll)); o;
         o = static_cast<lv_observer_t*>(lv_ll_get_next(&watching->subs_ll, o))) {
        n += lv_observer_get_target(o) == obj ? 1 : 0;
    }
    return n;
}

} // namespace

// The tree can outlive the panel (the deferred delete after a printer switch). The
// last viewer leaving in that window must not reach the freed panel through the
// observer it bound on its root.
TEST_CASE_METHOD(WatchedPrintStatusFixture,
                 "PrintStatusPanel takes its viewer-leaves observer off a tree that outlives it",
                 "[print_status][teardown][uaf][remote_viewer]") {
    lv_obj_t* tree = panel().get_panel();
    REQUIRE(tree != nullptr);
    // Guards against the test passing for the wrong reason: create() bound it.
    REQUIRE(viewer_observers_on(tree) == 1);
    helix::RemoteScreenSettingsManager::instance().set_viewer_watching(true);

    panel_release();
    CHECK(viewer_observers_on(tree) == 0);

    // With the observer still bound this calls into the freed panel.
    helix::RemoteScreenSettingsManager::instance().set_viewer_watching(false);
    UpdateQueue::instance().drain();
    lv_obj_delete(tree);
    root_ = nullptr;
    UpdateQueue::instance().drain();
}

// PrintStatusPanel's AMS-subject observers must carry AmsState's
//        SubjectLifetime, or their guards dereference observer nodes that
//        AmsState::deinit_subjects() freed.
//
// AmsState::deinit_subjects() runs lv_subject_deinit() on every subject it
// owns, which frees each observer node. It does not bump the
// ObserverGuard invalidation epoch (only StaticSubjectRegistry::deinit_all()
// is paired with that), so the epoch defence never trips for it. The only
// protection for an outside observer is the death token handed out by
// AmsState::get_subjects_lifetime(). An observer created without it, the
// guards fetch their subject by XML name, so there is no token'd accessor to
// route through, calls lv_observer_delete() on a freed node when the panel
// is destroyed, a double free of that node.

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
