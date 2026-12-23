// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_pre_print_options_renderer.h"
#include "ui_print_preparation_manager.h"

#include "../lvgl_ui_test_fixture.h"
#include "core/subject.h"
#include "macro_param_cache.h"
#include "pre_print_option.h"
#include "printer_detector.h"
#include "theme_manager.h"

#include "../catch_amalgamated.hpp"

using namespace helix::ui;

namespace {

/// Build an option set with options across multiple categories. (Categories
/// are sort keys only — the renderer emits a flat row list with no
/// subheaders. This helper just exercises the multi-category sort path.)
/// Mirrors the JSON shape that `parse_pre_print_option_set` accepts but
/// builds it directly to keep the test independent of printer_database.json
/// drift.
PrePrintOptionSet make_multi_category_set() {
    PrePrintOptionSet s;
    s.macro_name = "START_PRINT";

    PrePrintOption mech;
    mech.id = "bed_mesh";
    mech.category = PrePrintCategory::Mechanical;
    mech.order = 10;
    mech.default_enabled = true;
    mech.strategy_kind = PrePrintStrategyKind::MacroParam;
    mech.strategy = PrePrintStrategyMacroParam{"SKIP_BED_MESH", "0", "1", "0"};

    PrePrintOption qual;
    qual.id = "nozzle_clean";
    qual.category = PrePrintCategory::Quality;
    qual.order = 10;
    qual.default_enabled = false;
    qual.strategy_kind = PrePrintStrategyKind::MacroParam;
    qual.strategy = PrePrintStrategyMacroParam{"SKIP_NOZZLE_CLEAN", "0", "1", "0"};

    PrePrintOption mon;
    mon.id = "ai_detect";
    mon.category = PrePrintCategory::Monitoring;
    mon.order = 10;
    mon.default_enabled = false;
    mon.strategy_kind = PrePrintStrategyKind::PreStartGcode;
    mon.strategy = PrePrintStrategyPreStartGcode{"LOAD_AI_RUN SWITCH={value}"};

    s.options = {mech, qual, mon};
    return s;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrePrintOptionsRenderer: one flat row per option until clear()",
                 "[print_file_detail][pre_print_options]") {
    PrePrintOptionsRenderer renderer;
    lv_obj_t* container = lv_obj_create(test_screen());
    renderer.populate(container, make_multi_category_set(), nullptr, nullptr);

    REQUIRE(renderer.row_count() == 3);
    CHECK(renderer.rendered_ids() ==
          std::vector<std::string>{"bed_mesh", "nozzle_clean", "ai_detect"});
    // No category subheaders: the section title comes from the surrounding XML card.
    CHECK(lv_obj_get_child_count(container) == 3);

    CHECK(renderer.get_state("nozzle_clean") == 0);
    renderer.set_state("nozzle_clean", 1);
    CHECK(renderer.get_state("nozzle_clean") == 1);
    renderer.set_state("does_not_exist", 1);
    CHECK(renderer.get_state("does_not_exist") == 0);

    renderer.clear();
    CHECK(renderer.row_count() == 0);
    CHECK(renderer.rendered_ids().empty());
    CHECK(renderer.get_row("bed_mesh") == nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrePrintOptionsRenderer: visibility lookup hides row when subject is 0",
                 "[print_file_detail][pre_print_options]") {
    PrePrintOptionsRenderer renderer;
    lv_obj_t* container = lv_obj_create(test_screen());

    // Single-option set with a paired visibility subject.
    PrePrintOptionSet set;
    set.macro_name = "START_PRINT";
    PrePrintOption opt;
    opt.id = "bed_mesh";
    opt.category = PrePrintCategory::Mechanical;
    opt.order = 10;
    opt.default_enabled = true;
    opt.strategy_kind = PrePrintStrategyKind::MacroParam;
    opt.strategy = PrePrintStrategyMacroParam{"SKIP_LEVELING", "0", "1", "0"};
    set.options.push_back(opt);

    helix::Subject can_show{};
    can_show.init_int(1); // start visible

    auto vis_lookup = [&](const std::string& id) -> lv_subject_t* {
        return id == "bed_mesh" ? &can_show : nullptr;
    };

    renderer.populate(container, set, vis_lookup, nullptr);
    REQUIRE(renderer.row_count() == 1);

    lv_obj_t* row = renderer.get_row("bed_mesh");
    REQUIRE(row != nullptr);

    // Initially visible.
    REQUIRE_FALSE(lv_obj_is_hidden(row));

    // Flipping the visibility subject hides the row.
    lv_subject_set_int(&can_show, 0);
    REQUIRE(lv_obj_is_hidden(row));

    // And restoring re-shows it.
    lv_subject_set_int(&can_show, 1);
    REQUIRE_FALSE(lv_obj_is_hidden(row));

    // Tear down: clear the renderer FIRST so observers are uninstalled
    // before we deinit the local visibility subject (avoids dangling
    // observer pointers).
    renderer.clear();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrePrintOptionsRenderer: DB option labels are English text, not semantic keys",
                 "[print_file_detail][pre_print_options][i18n]") {
    // English loads NO translation pack (translation_loader.cpp skips
    // kIdentityLocale), so lv_tr(key) returns the key unchanged — in tests
    // and in the English UI alike. A label_key holding a semantic key such
    // as "pre_print_option.ai_detect.label" therefore renders the raw dotted
    // identifier to the user (v0.99.114 regression class; the timelapse twin
    // is covered in test_has_any_preprint_options.cpp against the C++
    // synthesis). This reads the REAL printer_database.json entry so a
    // semantic key reintroduced in the DB fails here.
    auto k2set = PrinterDetector::get_pre_print_option_set("Creality K2 Plus");
    const PrePrintOption* ai = k2set.find("ai_detect");
    REQUIRE(ai != nullptr);
    REQUIRE_FALSE(ai->label_key.empty());

    // A semantic key is unmistakable: dotted identifier. English option text
    // ("AI detection") never contains one.
    INFO("label_key: " << ai->label_key);
    REQUIRE(ai->label_key.find('.') == std::string::npos);

    // And through the renderer's own lookup the label is human text.
    PrePrintOptionsRenderer renderer;
    lv_obj_t* container = lv_obj_create(test_screen());
    renderer.populate(container, k2set, nullptr, nullptr);
    lv_obj_t* label = lv_obj_find_by_name(renderer.get_row("ai_detect"), "label");
    REQUIRE(label != nullptr);
    REQUIRE(std::string(lv_label_get_text(label)) == "AI detection");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrePrintOptionsRenderer: a phase toggle reads as its phase's step name",
                 "[print_file_detail][pre_print_options][label]") {
    const auto label = [](const std::string& id, bool adaptive = false) {
        PrePrintOption opt;
        opt.id = id;
        opt.adaptive_active = adaptive;
        return PrePrintOptionsRenderer::label_for(opt);
    };
    CHECK(label("qgl") == "Quad gantry level");
    CHECK(label("z_tilt") == "Z tilt");
    CHECK(label("nozzle_clean") == "Cleaning nozzle");
    CHECK(label("purge_line") == "Purge");

    // The bed mesh row names its variant, not the phase.
    CHECK(label("bed_mesh") == "Auto Bed Mesh");
    CHECK(label("bed_mesh", true) == "Adaptive Bed Mesh");
    CHECK(label("timelapse") == "Record Timelapse");
}

// T4: integration — manager reads option state through a provider that
// delegates to the renderer. Mirrors the production wiring in
// PrintSelectDetailView::populate_option_rows() where the renderer
// becomes the source of truth for per-option toggle state.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrePrintOptionsRenderer: provider integration with PrintPreparationManager",
                 "[print_file_detail][pre_print_options][integration]") {
    PrePrintOptionsRenderer renderer;
    lv_obj_t* container = lv_obj_create(test_screen());
    auto set = make_multi_category_set();
    renderer.populate(container, set, nullptr, nullptr);
    REQUIRE(renderer.row_count() == 3);

    PrintPreparationManager manager;
    manager.set_option_state_provider(
        [&renderer](const std::string& id) { return renderer.get_state(id, -1); });

    SECTION("Initial provider readouts match default_enabled") {
        // bed_mesh: default_enabled=true → ENABLED
        REQUIRE(manager.get_option_state("bed_mesh") == PrePrintOptionState::ENABLED);
        // nozzle_clean: default_enabled=false → DISABLED
        REQUIRE(manager.get_option_state("nozzle_clean") == PrePrintOptionState::DISABLED);
        // ai_detect: default_enabled=false → DISABLED
        REQUIRE(manager.get_option_state("ai_detect") == PrePrintOptionState::DISABLED);
    }

    SECTION("Programmatic state change is reflected in manager reads") {
        renderer.set_state("bed_mesh", 0);
        REQUIRE(manager.get_option_state("bed_mesh") == PrePrintOptionState::DISABLED);

        renderer.set_state("ai_detect", 1);
        REQUIRE(manager.get_option_state("ai_detect") == PrePrintOptionState::ENABLED);
    }

    SECTION("Unknown id falls through to NOT_APPLICABLE") {
        // The provider returns -1 for unknown ids (renderer.get_state default),
        // and the manager has no cached options without a printer_state, so
        // the result is NOT_APPLICABLE.
        REQUIRE(manager.get_option_state("does_not_exist") == PrePrintOptionState::NOT_APPLICABLE);
    }
}

// A `requires_macro` option whose macro Klipper has not registered renders no row:
// its G-code is dropped, so the toggle would be inert (#1122).

TEST_CASE("is_macro_gate_closed: only a declared, unregistered macro gates",
          "[print_file_detail][pre_print_options][requires_macro]") {
    nlohmann::json config = nlohmann::json::object();
    config["gcode_macro LOAD_AI_RUN"] = {{"gcode", "{action_respond_info('ai run')}"}};
    struct Row {
        const char* name;
        const char* requires_macro;
        bool registered;
        bool gated;
    };
    const Row rows[] = {
        {"no gate declared", "", false, false},
        {"macro absent", "LOAD_AI_RUN", false, true},
        {"macro present", "LOAD_AI_RUN", true, false},
        // MacroParamCache lowercases its keys.
        {"another case", "load_ai_run", true, false},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        helix::MacroParamCache::instance().clear();
        if (row.registered) {
            helix::MacroParamCache::instance().populate_from_configfile(config, {"LOAD_AI_RUN"});
        }
        PrePrintOption opt;
        opt.id = "ai_detect";
        opt.requires_macro = row.requires_macro;
        CHECK(is_macro_gate_closed(opt) == row.gated);
    }
    helix::MacroParamCache::instance().clear();
}

TEST_CASE("filter_macro_gated_options: removes only the gated options",
          "[print_file_detail][pre_print_options][requires_macro]") {
    helix::MacroParamCache::instance().clear();
    PrePrintOptionSet input = make_multi_category_set();
    input.setup_gcode = "PRINT_PREPARED";
    input.options[2].requires_macro = "LOAD_AI_RUN"; // ai_detect, absent from the cache

    const PrePrintOptionSet out = filter_macro_gated_options(input);

    REQUIRE(out.options.size() == 2);
    CHECK(out.options[0].id == "bed_mesh");
    CHECK(out.options[1].id == "nozzle_clean");
    CHECK(out.macro_name == "START_PRINT");
    CHECK(out.setup_gcode == "PRINT_PREPARED");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrePrintOptionsRenderer: a K2 Plus shows ai_detect only with LOAD_AI_RUN",
                 "[print_file_detail][pre_print_options][requires_macro][db][ai_detect]") {
    // Stock firmware may not register LOAD_AI_RUN (#1122).
    const bool has_ai = GENERATE(false, true);
    CAPTURE(has_ai);
    nlohmann::json config = nlohmann::json::object();
    config["gcode_macro BED_MESH_CALIBRATE_START_PRINT"] = {{"gcode", "G28"}};
    std::unordered_set<std::string> macros;
    if (has_ai) {
        config["gcode_macro LOAD_AI_RUN"] = {{"gcode", "{action_respond_info('ai run')}"}};
        macros.insert("LOAD_AI_RUN");
    }
    helix::MacroParamCache::instance().clear();
    helix::MacroParamCache::instance().populate_from_configfile(config, macros);

    const auto set = PrinterDetector::get_pre_print_option_set("Creality K2 Plus");
    REQUIRE_FALSE(set.empty());
    const PrePrintOptionSet filtered = filter_macro_gated_options(set);

    PrePrintOptionsRenderer renderer;
    lv_obj_t* container = lv_obj_create(test_screen());
    renderer.populate(container, filtered, nullptr, nullptr);

    CHECK(renderer.get_row("bed_mesh") != nullptr);
    CHECK((renderer.get_row("ai_detect") != nullptr) == has_ai);
    CHECK(renderer.row_count() == filtered.options.size());
    CHECK((filtered.options.size() == set.options.size()) == has_ai);

    helix::MacroParamCache::instance().clear();
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrePrintOptionsRenderer: a K2 without the mesh macro offers no bed mesh toggle",
                 "[print_file_detail][pre_print_options][requires_macro][db][printer]") {
    // k2-improvements and Jacobean's firmware replace Creality's macros. Saved
    // as a stock K2, such a printer would offer a toggle whose command does not
    // exist.
    helix::MacroParamCache::instance().clear();
    const char* model = GENERATE("Creality K2 Plus", "Creality K2 Pro", "Creality K2");
    CAPTURE(model);
    const auto set = PrinterDetector::get_pre_print_option_set(model);
    REQUIRE(set.find("bed_mesh") != nullptr);
    CHECK(filter_macro_gated_options(set).find("bed_mesh") == nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "PrePrintOptionsRenderer: Snapmaker U1 live DB renders three preference toggles",
                 "[print_file_detail][pre_print_options][db][snapmaker_u1]") {
    // Every U1 row drives SET_PRINT_PREFERENCES, which is a setter: an absent
    // parameter leaves the stored preference at its previous value, so each
    // option must emit its line even when switched OFF or turning one off would
    // silently keep the old setting.
    auto set = PrinterDetector::get_pre_print_option_set("Snapmaker U1");
    REQUIRE_FALSE(set.empty());
    REQUIRE(set.options.size() == 3);

    // Input shaping is never offered as a pre-print step.
    REQUIRE(set.find("shaper_calibrate") == nullptr);
    REQUIRE_FALSE(set.declares_capability("shaper_calibrate"));

    for (const char* id : {"bed_mesh", "flow_calibrate", "u1_timelapse"}) {
        CAPTURE(id);
        const PrePrintOption* opt = set.find(id);
        REQUIRE(opt != nullptr);
        REQUIRE(opt->strategy_kind == PrePrintStrategyKind::PreStartGcode);

        const auto* gcode = std::get_if<PrePrintStrategyPreStartGcode>(&opt->strategy);
        REQUIRE(gcode != nullptr);
        REQUIRE(gcode->emit_when_disabled);
        REQUIRE(gcode->gcode_template.find("SET_PRINT_PREFERENCES") != std::string::npos);
        REQUIRE(gcode->gcode_template.find("{value}") != std::string::npos);

        // SET_PRINT_PREFERENCES is registered in Python, not as a [gcode_macro],
        // so it never appears in the macro list; a requires_macro gate would
        // hide every row.
        REQUIRE(opt->requires_macro.empty());
    }

    // PrinterState::apply_dynamic_options() erases every option whose id is
    // "timelapse" before synthesising the moonraker-timelapse one, so the
    // firmware-backed row must not claim that id.
    REQUIRE(set.find("timelapse") == nullptr);

    PrePrintOptionsRenderer renderer;
    lv_obj_t* container = lv_obj_create(test_screen());
    renderer.populate(container, set, nullptr, nullptr);
    REQUIRE(renderer.row_count() == set.options.size());
    REQUIRE(renderer.get_toggle("bed_mesh") != nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture, "PrePrintOptionsRenderer: a tap on a tile toggles its option",
                 "[print_file_detail][pre_print_options]") {
    PrePrintOptionsRenderer renderer;
    lv_obj_t* container = lv_obj_create(test_screen());
    std::string toggled_id;
    int toggled_state = -1;
    renderer.populate(container, make_multi_category_set(), nullptr,
                      [&](const std::string& id, int s) {
                          toggled_id = id;
                          toggled_state = s;
                      });

    lv_obj_t* tile = renderer.get_toggle("nozzle_clean"); // default off
    REQUIRE(tile != nullptr);
    // The tile is not checkable: its checked state is its subject's, never LVGL's own toggle.
    REQUIRE_FALSE(lv_obj_is_checkable(tile));
    REQUIRE_FALSE(lv_obj_has_state(tile, LV_STATE_CHECKED));

    lv_obj_send_event(tile, LV_EVENT_CLICKED, nullptr);

    CHECK(toggled_id == "nozzle_clean");
    CHECK(toggled_state == 1);
    CHECK(renderer.get_state("nozzle_clean") == 1);
    CHECK(lv_obj_has_state(tile, LV_STATE_CHECKED));

    // A second tap turns it back off.
    lv_obj_send_event(tile, LV_EVENT_CLICKED, nullptr);
    CHECK(toggled_state == 0);
    CHECK(renderer.get_state("nozzle_clean") == 0);
    CHECK_FALSE(lv_obj_has_state(tile, LV_STATE_CHECKED));
}
