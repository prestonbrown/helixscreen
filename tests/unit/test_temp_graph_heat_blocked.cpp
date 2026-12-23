// SPDX-License-Identifier: GPL-3.0-or-later

// The temperature overlay's presets and Custom button, in the markup the app
// builds: the nozzle's dim while the filament system refuses nozzle heat, in
// both orientations, and a nozzle preset carries its material's macro mark.

#include "ui_nav_manager.h"
#include "ui_overlay_temp_graph.h"

#include "../lvgl_ui_test_fixture.h"
#include "ams_state.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "preset_materials.h"
#include "theme_manager.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

class TempGraphHeatFixture : public LVGLUITestFixture {
  protected:
    TempGraphHeatFixture() {
        for (auto& p : panels_)
            p = lv_obj_create(lv_screen_active());
        NavigationManager::instance().set_panels(panels_.data());
        helix::AmsState::instance().init_subjects(true);
        // The preset subjects the buttons' names and marks follow, as the app
        // brings them up.
        helix::presets::init_subjects();
    }
    ~TempGraphHeatFixture() override {
        lv_subject_set_int(helix::AmsState::instance().get_nozzle_heat_blocked_subject(), 0);
        StaticPanelRegistry::instance().destroy_all();
        settle();
    }
    void settle() {
        for (int i = 0; i < 5; ++i) {
            helix::ui::UpdateQueue::instance().drain();
            process_lvgl(50);
        }
    }
    std::array<lv_obj_t*, kUiPanelCount> panels_{};
};

void collect_named(lv_obj_t* root, const std::vector<std::string>& names,
                   std::vector<lv_obj_t*>& out) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); ++i) {
        lv_obj_t* child = lv_obj_get_child(root, static_cast<int32_t>(i));
        const char* name = lv_obj_get_name(child);
        if (name && std::find(names.begin(), names.end(), name) != names.end()) {
            out.push_back(child);
        }
        collect_named(child, names, out);
    }
}

} // namespace

TEST_CASE_METHOD(TempGraphHeatFixture,
                 "Temp overlay preset watchers do not outlive the open overlay",
                 "[temp_graph_overlay][preset_mark][2183]") {
    auto& overlay = get_global_temp_graph_overlay();
    // Every watcher of the presets' names and marks: the markup's bindings and
    // the overlay's own, which refit a button when either changes.
    const auto watchers = [](int slot) {
        lv_subject_t* named = helix::presets::name_subject(slot);
        lv_subject_t* marked = helix::presets::has_macro_subject(slot);
        REQUIRE(named != nullptr);
        REQUIRE(marked != nullptr);
        return lv_ll_get_len(&named->subs_ll) + lv_ll_get_len(&marked->subs_ll);
    };
    const auto all_watchers = [&] {
        int sum = 0;
        for (int slot = 0; slot < helix::presets::kPresetCount; ++slot)
            sum += watchers(slot);
        return sum;
    };

    const int before = all_watchers();
    overlay.open(TempGraphOverlay::Mode::Nozzle, lv_screen_active());
    settle();
    // Two of its own per slot: the name and the mark.
    REQUIRE(all_watchers() > before + 2 * helix::presets::kPresetCount - 1);

    // Closed: the overlay's own are gone, whatever the markup still binds.
    NavigationManager::instance().go_back();
    settle();
    const int closed = all_watchers();
    INFO("watchers before " << before << ", closed " << closed);
    CHECK(closed <= before);
}
