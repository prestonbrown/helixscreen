// SPDX-License-Identifier: GPL-3.0-or-later

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/panel_widget_size_harness.h"
#include "../test_helpers/process_async_timers.h"
#include "../test_helpers/scoped_runtime_config.h"
#include "ams_state.h"
#include "bed_mesh_state.h"
#include "core/update_queue.h"
#include "grid_layout.h"
#include "lvgl.h"
#include "misc/lv_timer_private.h"
#include "panel_widget.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "scope_exit.h"
#include "subject_debug_registry.h"

#include <map>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

// The tile root's user_data back-pointer belongs to the base: it is bound before
// attach() and cleared after detach(), on every reuse, so a widget never sets it.

namespace {

struct RootSpy : PanelWidget {
    RootSpy() : PanelWidget("root_spy") {}
    void* user_data_in_attach = nullptr;
    lv_obj_t* root_in_attach = nullptr;
    void* user_data_in_detach = nullptr;
    int attaches = 0;
    int sizes = 0;
    int last_w = 0;

    void attach(lv_obj_t* obj, lv_obj_t*) override {
        ++attaches;
        root_in_attach = root();
        user_data_in_attach = lv_obj_get_user_data(obj);
    }
    void detach() override {
        user_data_in_detach = root() ? lv_obj_get_user_data(root()) : nullptr;
    }
    void on_size_changed(int, int, int w, int) override {
        ++sizes;
        last_w = w;
    }
};

} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "PanelWidget root survives a raw tree delete before detach",
                 "[panel_widget][root_binding]") {
    RootSpy w;
    lv_obj_t* a = lv_obj_create(test_screen());
    w.attach_tile(a, test_screen());

    lv_obj_delete(a);
    CHECK(w.root() == nullptr);
    w.detach_tile(); // must not touch the freed object
    CHECK(w.root() == nullptr);
}

namespace {} // namespace

TEST_CASE_METHOD(LVGLTestFixture, "changed definitions rebuild every widget list",
                 "[widget_registry]") {
    // Panels list widgets through their gate-observer rebuild slot, so both a
    // home panel and a catalog register one; notify schedules an async
    // rebuild per panel rather than rebuilding inline.
    int home = 0, catalog = 0;
    auto& mgr = PanelWidgetManager::instance();
    mgr.setup_gate_observers("test_home", [&] { ++home; });
    mgr.setup_gate_observers("test_catalog", [&] { ++catalog; });
    mgr.notify_widget_defs_changed();
    process_lvgl(50);
    process_async_timers();
    CHECK(home == 1);
    CHECK(catalog == 1);
    PanelWidgetManager::clear_gate_observers("test_home");
    PanelWidgetManager::clear_gate_observers("test_catalog");
}

namespace {

bool inside(lv_obj_t* obj, lv_obj_t* root) {
    for (lv_obj_t* o = obj; o; o = lv_obj_get_parent(o)) {
        if (o == root)
            return true;
    }
    return false;
}

/// A subject a home widget's own code publishes: its presentation, which each
/// copy must own. Shared data comes from printer state, a manager, or a
/// widget-side `*_model` file, and every copy binds it.
bool widget_owned(const SubjectDebugInfo& info) {
    const std::string file = info.file ? info.file : "";
    if (file.find("_model.") != std::string::npos)
        return false;
    return file.find("ui/panel_widgets/") != std::string::npos;
}

/// Every registered subject, by name, with an observer inside @p root.
std::map<std::string, lv_subject_t*> subjects_bound_in(lv_obj_t* root) {
    std::map<std::string, lv_subject_t*> bound;
    auto& registry = SubjectDebugRegistry::instance();
    for (const auto& [name, info] : registry.list_all()) {
        lv_subject_t* subject = registry.lookup_by_name(name);
        if (!subject)
            continue;
        for (void* node = lv_ll_get_head(&subject->subs_ll); node;
             node = lv_ll_get_next(&subject->subs_ll, node)) {
            lv_obj_t* target = lv_observer_get_target_obj(static_cast<lv_observer_t*>(node));
            if (target && inside(target, root)) {
                bound[name] = subject;
                break;
            }
        }
    }
    return bound;
}

struct CopiesFixture : public LVGLUITestFixture {
    ~CopiesFixture() override {
        BedMeshState::instance().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE_METHOD(
    CopiesFixture,
    "two copies of a multi-instance widget never share or re-register its own subjects",
    "[panel_widget][multi_instance]") {
    // Test mode keeps widgets from starting real streams and workers.
    ScopedRuntimeConfig runtime_config;
    get_runtime_config()->test_mode = true;
    AmsState::instance().deinit_subjects();
    AmsState::instance().init_subjects(true);
    BedMeshState::instance().deinit_subjects();
    BedMeshState::instance().init_subjects();
    PanelWidgetManager::instance().init_widget_subjects();

    const GridDimensions dims = GridLayout::get_dimensions(UiBreakpoint::Medium, 710, 466);
    const CellMetrics m = grid_cell_metrics(710, 466, dims.cols, dims.rows, 5);

    std::vector<std::string> collisions;
    int pairs = 0;
    for (const auto& def : get_all_widget_defs()) {
        if (!def.multi_instance)
            continue;
        // Two copies at different sizes, as two tiles of one page would be.
        RegistryWidgetHarness first(test_screen(), def, &m);
        if (!first.created())
            continue;
        const int c = def.effective_min_colspan();
        const int r = def.effective_min_rowspan();
        first.resize(c, r, static_cast<int>(grid_track_extent(m.cell_w, m.gutter, c)),
                     static_cast<int>(grid_track_extent(m.cell_h, m.gutter, r)));
        helix::ui::UpdateQueue::instance().drain_until_empty();
        const auto first_bound = subjects_bound_in(first.root());

        RegistryWidgetHarness second(test_screen(), def, &m, std::string(def.id) + ":2");
        REQUIRE(second.created());
        const int c2 = std::min(c + GridLayout::TRACKS_PER_CELL, def.effective_max_colspan());
        second.resize(c2, r, static_cast<int>(grid_track_extent(m.cell_w, m.gutter, c2)),
                      static_cast<int>(grid_track_extent(m.cell_h, m.gutter, r)));
        helix::ui::UpdateQueue::instance().drain_until_empty();
        const auto second_bound = subjects_bound_in(second.root());
        ++pairs;

        auto& registry = SubjectDebugRegistry::instance();
        for (const auto& [name, subject] : first_bound) {
            const SubjectDebugInfo* info = registry.lookup(subject);
            if (!info || !widget_owned(*info))
                continue;
            if (second_bound.count(name)) {
                collisions.push_back(std::string(def.id) + ": both copies bind '" + name + "'");
            } else if (registry.lookup_by_name(name) != subject) {
                collisions.push_back(std::string(def.id) + ": the second copy re-registers '" +
                                     name + "' over the first's");
            }
        }
    }

    std::string report;
    for (const auto& line : collisions)
        report += "\n  " + line;
    INFO(pairs << " widget pairs built; collisions:" << report);
    REQUIRE(pairs > 0);
    CHECK(collisions.empty());
}
