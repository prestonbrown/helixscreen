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
#include "helix/ui/text_metrics.h"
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

TEST_CASE_METHOD(TempGraphHeatFixture, "Temp overlay nozzle presets dim while heat is blocked",
                 "[temp_graph][indx][heat]") {
    const int portrait_mode = GENERATE(0, 1);
    CAPTURE(portrait_mode);
    lv_subject_t* portrait = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait != nullptr);
    lv_subject_set_int(portrait, portrait_mode);

    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(TempGraphOverlay::Mode::Nozzle, lv_screen_active());
    settle();
    lv_obj_t* root = overlay.get_root();
    REQUIRE(root != nullptr);

    const std::vector<std::string> names = {"nozzle_preset_1", "nozzle_preset_2", "nozzle_preset_3",
                                            "nozzle_btn_custom"};
    std::vector<lv_obj_t*> controls;
    collect_named(root, names, controls);
    REQUIRE(controls.size() == names.size());

    lv_obj_t* off = lv_obj_find_by_name(root, "nozzle_preset_off");
    REQUIRE(off != nullptr);
    const lv_opa_t off_before = lv_obj_get_style_opa(off, LV_PART_MAIN);

    lv_subject_set_int(helix::AmsState::instance().get_nozzle_heat_blocked_subject(), 1);
    settle();
    for (lv_obj_t* obj : controls) {
        CAPTURE(lv_obj_get_name(obj));
        CHECK(lv_obj_get_style_opa(obj, LV_PART_MAIN) < LV_OPA_COVER);
    }
    // "Off" turns the heater off, which the block never refuses.
    CHECK(lv_obj_get_style_opa(off, LV_PART_MAIN) == off_before);

    NavigationManager::instance().go_back();
    settle();
    lv_subject_set_int(portrait, 0);
}

TEST_CASE_METHOD(TempGraphHeatFixture, "Temp overlay bed presets ignore the nozzle heat block",
                 "[temp_graph][indx][heat]") {
    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(TempGraphOverlay::Mode::Bed, lv_screen_active());
    settle();
    lv_obj_t* root = overlay.get_root();
    REQUIRE(root != nullptr);
    lv_subject_set_int(helix::AmsState::instance().get_nozzle_heat_blocked_subject(), 1);
    settle();
    for (const char* name : {"bed_preset_1", "bed_preset_2", "bed_preset_3", "bed_btn_custom"}) {
        CAPTURE(name);
        lv_obj_t* obj = lv_obj_find_by_name(root, name);
        REQUIRE(obj != nullptr);
        CHECK(lv_obj_get_style_opa(obj, LV_PART_MAIN) == LV_OPA_COVER);
    }
    NavigationManager::instance().go_back();
    settle();
}

namespace {

/// Whether preset button @p button shows a macro mark, on its name line or its
/// temperature line.
bool shows_mark(lv_obj_t* button) {
    lv_obj_t* beside = lv_obj_find_by_name(button, "preset_macro_mark");
    lv_obj_t* below = lv_obj_find_by_name(button, "preset_macro_mark_temps");
    REQUIRE(beside != nullptr);
    REQUIRE(below != nullptr);
    return !lv_obj_is_hidden(beside) || !lv_obj_is_hidden(below);
}

} // namespace

TEST_CASE_METHOD(TempGraphHeatFixture,
                 "Temp overlay nozzle presets carry their material's macro mark, bed presets none",
                 "[temp_graph_overlay][preset_mark][2183]") {
    const int portrait = GENERATE(0, 1);
    CAPTURE(portrait);
    lv_subject_t* portrait_subject = lv_xml_get_subject(nullptr, "ui_is_portrait");
    REQUIRE(portrait_subject != nullptr);
    lv_subject_set_int(portrait_subject, portrait);

    lv_subject_t* abs_has_macro = helix::presets::has_macro_subject(2);
    lv_subject_t* pla_has_macro = helix::presets::has_macro_subject(0);
    REQUIRE(abs_has_macro != nullptr);
    REQUIRE(pla_has_macro != nullptr);
    const int saved_abs = lv_subject_get_int(abs_has_macro);
    const int saved_pla = lv_subject_get_int(pla_has_macro);

    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(TempGraphOverlay::Mode::Nozzle, lv_screen_active());
    settle();
    lv_obj_t* root = overlay.get_root();
    REQUIRE(root != nullptr);
    lv_obj_t* abs_button = lv_obj_find_by_name(root, "nozzle_preset_3");
    lv_obj_t* pla_button = lv_obj_find_by_name(root, "nozzle_preset_1");
    REQUIRE(abs_button != nullptr);
    REQUIRE(pla_button != nullptr);

    // ABS names a macro and PLA names none: one button shows the mark.
    lv_subject_set_int(abs_has_macro, 1);
    lv_subject_set_int(pla_has_macro, 0);
    settle();
    CHECK(shows_mark(abs_button));
    CHECK_FALSE(shows_mark(pla_button));

    lv_subject_set_int(abs_has_macro, 0);
    settle();
    CHECK_FALSE(shows_mark(abs_button));

    // A bed preset runs no macro, so it never carries the mark.
    NavigationManager::instance().go_back();
    settle();
    lv_subject_set_int(abs_has_macro, 1);
    overlay.open(TempGraphOverlay::Mode::Bed, lv_screen_active());
    settle();
    lv_obj_t* bed_abs = lv_obj_find_by_name(overlay.get_root(), "bed_preset_3");
    REQUIRE(bed_abs != nullptr);
    CHECK_FALSE(shows_mark(bed_abs));

    NavigationManager::instance().go_back();
    settle();
    lv_subject_set_int(abs_has_macro, saved_abs);
    lv_subject_set_int(pla_has_macro, saved_pla);
    lv_subject_set_int(portrait_subject, 0);
}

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

TEST_CASE_METHOD(TempGraphHeatFixture,
                 "Temp overlay preset buttons keep a long name and its mark inside the button",
                 "[temp_graph_overlay][preset_mark][2183]") {
    // The two smallest landscape sizes: three across at 480x272, two at 480x320.
    struct Size {
        int32_t w;
        int32_t h;
    };
    const Size size = GENERATE(Size{480, 320}, Size{480, 272});
    CAPTURE(size.w, size.h);
    auto* display = lv_display_get_default();
    REQUIRE(display != nullptr);
    ScopedResolution resolution(display, size.w, size.h);
    theme_manager_refresh_layout_constants(display);

    lv_subject_t* abs_has_macro = helix::presets::has_macro_subject(2);
    lv_subject_t* abs_name = helix::presets::name_subject(2);
    REQUIRE(abs_has_macro != nullptr);
    REQUIRE(abs_name != nullptr);
    const int saved_macro = lv_subject_get_int(abs_has_macro);
    const std::string saved_name = lv_subject_get_string(abs_name);
    lv_subject_set_int(abs_has_macro, 1);

    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(TempGraphOverlay::Mode::Nozzle, lv_screen_active());
    settle();
    lv_obj_t* root = overlay.get_root();
    REQUIRE(root != nullptr);

    const auto inside = [](lv_obj_t* part, lv_obj_t* box_of) {
        lv_area_t box{};
        lv_area_t area{};
        lv_obj_get_coords(box_of, &box);
        lv_obj_get_coords(part, &area);
        return area.x1 >= box.x1 && area.x2 <= box.x2;
    };
    const auto visible_mark = [](lv_obj_t* button) -> lv_obj_t* {
        for (const char* name : {"preset_macro_mark", "preset_macro_mark_temps"}) {
            lv_obj_t* mark = lv_obj_find_by_name(button, name);
            if (mark && !lv_obj_is_hidden(mark))
                return mark;
        }
        return nullptr;
    };

    // A name far wider than the button: it gives up its end, the mark stays,
    // and both stay inside the button.
    const std::string long_name = "PolyMide PA6-CF-GF Pro";
    lv_subject_set_string(abs_name, long_name.c_str());
    settle();
    lv_obj_t* button = lv_obj_find_by_name(root, "nozzle_preset_3");
    REQUIRE(button != nullptr);
    lv_obj_t* name = lv_obj_find_by_name(button, "preset_material_name");
    REQUIRE(name != nullptr);
    lv_obj_t* mark = visible_mark(button);
    REQUIRE(mark != nullptr);
    CHECK(lv_obj_get_width(name) <
          helix::ui::text_width(long_name.c_str(), lv_obj_get_style_text_font(name, LV_PART_MAIN),
                                lv_obj_get_style_text_letter_space(name, LV_PART_MAIN)));
    CHECK(inside(name, button));
    CHECK(inside(mark, button));
    // Too narrow for the mark beside the name: it moves to the temperature line.
    CHECK(std::string(lv_obj_get_name(mark)) == "preset_macro_mark_temps");
    lv_subject_t* beside = lv_xml_get_subject(nullptr, "temp_graph_preset_2_mark_beside_name");
    REQUIRE(beside != nullptr);
    CHECK(lv_subject_get_int(beside) == 0);

    NavigationManager::instance().go_back();
    settle();
    lv_subject_set_string(abs_name, saved_name.c_str());
    lv_subject_set_int(abs_has_macro, saved_macro);
}

TEST_CASE_METHOD(TempGraphHeatFixture,
                 "Temp overlay lights the preset that matches the heater's target",
                 "[temp_graph_overlay][preset_selected]") {
    struct Heater {
        TempGraphOverlay::Mode mode;
        const char* prefix;
        const char* target;
    };
    const Heater heater =
        GENERATE(Heater{TempGraphOverlay::Mode::Nozzle, "nozzle_", "target_nozzle_target"},
                 Heater{TempGraphOverlay::Mode::Bed, "bed_", "bed_target"});
    CAPTURE(heater.prefix);

    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(heater.mode, lv_screen_active());
    settle();
    lv_obj_t* root = overlay.get_root();
    REQUIRE(root != nullptr);
    lv_subject_t* target = lv_xml_get_subject(nullptr, heater.target);
    REQUIRE(target != nullptr);
    const int32_t saved_target = lv_subject_get_int(target);

    const auto button = [&](const char* suffix) {
        lv_obj_t* obj = lv_obj_find_by_name(root, (std::string(heater.prefix) + suffix).c_str());
        REQUIRE(obj != nullptr);
        return obj;
    };
    const auto checked = [&](const char* suffix) {
        return lv_obj_has_state(button(suffix), LV_STATE_CHECKED);
    };
    // The presets' targets as the overlay publishes them for this heater
    // (deci-degrees, Off first).
    const std::array<int32_t, 4> targets = {0, 2050, 2450, 2550};
    for (int i = 0; i < 4; ++i) {
        lv_subject_t* s = lv_xml_get_subject(
            nullptr, ("temp_graph_preset_" + std::to_string(i) + "_target").c_str());
        REQUIRE(s != nullptr);
        lv_subject_set_int(s, targets[static_cast<size_t>(i)]);
    }
    const auto preset_target = [&](int button_index) {
        return targets[static_cast<size_t>(button_index)];
    };

    // The heater aimed at the second preset's temperature: that one lit alone.
    lv_subject_set_int(target, preset_target(2));
    settle();
    CHECK_FALSE(checked("preset_1"));
    CHECK(checked("preset_2"));
    CHECK_FALSE(checked("preset_3"));
    CHECK_FALSE(lv_obj_has_state(button("preset_off"), LV_STATE_DISABLED));

    // A temperature no preset holds: none lit.
    lv_subject_set_int(target, preset_target(2) + 10);
    settle();
    CHECK_FALSE(checked("preset_1"));
    CHECK_FALSE(checked("preset_2"));
    CHECK_FALSE(checked("preset_3"));

    // Off: no preset lit, and Off has nothing left to turn off.
    lv_subject_set_int(target, 0);
    settle();
    CHECK_FALSE(checked("preset_2"));
    CHECK(lv_obj_has_state(button("preset_off"), LV_STATE_DISABLED));

    NavigationManager::instance().go_back();
    settle();
    lv_subject_set_int(target, saved_target);
}

TEST_CASE_METHOD(TempGraphHeatFixture, "Temp overlay title names the heater it controls",
                 "[temp_graph_overlay][title]") {
    struct Expect {
        TempGraphOverlay::Mode mode;
        const char* title;
    };
    const Expect expect = GENERATE(Expect{TempGraphOverlay::Mode::Nozzle, "Nozzle"},
                                   Expect{TempGraphOverlay::Mode::Bed, "Bed"},
                                   Expect{TempGraphOverlay::Mode::GraphOnly, "Temperature"});
    CAPTURE(expect.title);
    auto& overlay = get_global_temp_graph_overlay();
    overlay.open(expect.mode, lv_screen_active());
    settle();
    lv_subject_t* title = lv_xml_get_subject(nullptr, "temp_graph_title");
    REQUIRE(title != nullptr);
    CHECK(std::string(lv_subject_get_string(title)) == expect.title);
    NavigationManager::instance().go_back();
    settle();
}
