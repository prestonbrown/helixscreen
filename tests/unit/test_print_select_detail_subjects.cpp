// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_print_select_detail_subjects.cpp
 * @brief The print file detail view: its subjects, mapping card, preflight, estimate and
 *        pre-start object exclusion
 */

#include "ui_button.h"
#include "ui_callback_helpers.h"
#include "ui_gcode_viewer.h"
#include "ui_modal.h"
#include "ui_pre_print_options_renderer.h"
#include "ui_print_select_detail_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/mock_bypass.h"
#include "../test_helpers/mock_printer.h"
#include "../test_helpers/widget_in_tree.h"
#include "core/update_queue.h"
#include "printer_versions_state.h"
#include "system/subject_registry.h"
#if HELIX_HAS_PLUGINS
#include "../test_helpers/plugin_host_test_support.h"
#include "../test_helpers/print_select_detail_callbacks.h"
#endif
#include "../test_helpers/print_select_detail_view_test_access.h"
#include "../test_helpers/printer_state_test_access.h"
#include "../test_helpers/scoped_cache_dir.h"
#include "../test_helpers/scoped_mock_ams.h"
#include "../test_helpers/scoped_portrait_layout.h"
#include "../test_helpers/update_queue_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_remap.h"
#include "ams_state.h"
#include "ams_types.h"
#include "app_globals.h"
#include "core/subject.h"
#include "gcode_ops_detector.h"
#include "gcode_parser.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "moonraker_file_api.h"
#include "pre_print_option.h"
#include "preflight_validator.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "test_helpers/pre_print_option_sets.h"
#include "theme_manager.h"
#include "tool_state.h"
#include "tools_used_cache.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::test::make_skip_and_addon_set;

// Pre-print Option Subject Default Tests

// detail_mapping_ready skeleton latch (tools-used cache + scan readiness)

namespace {

using helix::test::detail_noop_cb;
using helix::test::register_detail_callbacks;

using CacheDirGuard = helix::test::ScopedCacheDir;

/// A created detail view, closed on the way out. Declare it after anything it is handed.
struct BuiltDetailView {
    helix::ui::PrintSelectDetailView view;
    lv_obj_t* root = nullptr;

    explicit BuiltDetailView(lv_obj_t* screen) {
        register_detail_callbacks();
        view.init_subjects();
        root = view.create(screen);
        REQUIRE(root != nullptr);
    }
    ~BuiltDetailView() {
        close();
        view.set_dependencies(nullptr, &get_printer_state());
    }
    void close() {
        view.hide();
        helix::ui::UpdateQueue::instance().drain();
        lv_timer_handler(); // the close callback runs on the next tick
    }
};

} // namespace

// A queued job's saved option states arrive as a seed applied over the
// freshly-populated rows for that ONE render. The merge rules live in the
// renderer's set_state(): ids with no row are dropped, ids the seed does not
// mention keep their defaults — which is why this case can assert all three
// (override, default-kept, unknown-dropped) from one seed. And the seed is
// consumed by the show() that applies it, so the NEXT show starts from
// defaults again: a seed that survived would fight the user's own toggles on
// every later file.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "a queued job's saved option states seed the rows for one show only",
                 "[print_select][detail_view][subjects][pre_print_options][job_queue]") {
    CacheDirGuard guard;

    PrinterStateTestAccess::set_option_set(get_printer_state(), make_skip_and_addon_set());

    BuiltDetailView d(test_screen());
    auto& view = d.view;
    view.set_dependencies(nullptr, &get_printer_state());

    // Saved states for a queued job: bed_mesh flipped off, timelapse flipped
    // on, plus an id no option set has ever defined.
    view.seed_option_states(
        {"queued.gcode", {{"bed_mesh", false}, {"timelapse", true}, {"ghost_option", true}}});
    view.show("queued.gcode", "", "PLA");
    helix::ui::UpdateQueue::instance().drain();

    const auto states = view.collect_option_states();
    REQUIRE(states.count("bed_mesh") == 1);
    REQUIRE(states.count("timelapse") == 1);
    CHECK(states.at("bed_mesh") == false);
    CHECK(states.at("timelapse") == true);
    CHECK(states.count("ghost_option") == 0);

    // The seed is consumed: the next show of any file starts from defaults.
    view.hide();
    helix::ui::UpdateQueue::instance().drain();
    lv_timer_handler(); // the close callback runs on the next tick
    view.show("other.gcode", "", "PLA");
    helix::ui::UpdateQueue::instance().drain();

    const auto reset_states = view.collect_option_states();
    REQUIRE(reset_states.count("bed_mesh") == 1);
    REQUIRE(reset_states.count("timelapse") == 1);
    CHECK(reset_states.at("bed_mesh") == true);
    CHECK(reset_states.at("timelapse") == false);
}

// A row whose skip rewrites the job hides when no rewrite can run, and the
// transport alone can be the reason.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "a rewrite-gated row hides on a transport that keeps no local copy",
                 "[print_select][detail_view][pre_print_options][macro_rows]") {
    CacheDirGuard guard;

    register_detail_callbacks();

    const bool local_copies = GENERATE(true, false);
    CAPTURE(local_copies);
    // The view answers for the printer it was handed, not the app's: the
    // app's reads plugin-absent here, the injected one plugin-present.
    MockPrinter device;
    device.api.transfers_mock().mock_no_local_copies(!local_copies);
    PrinterStateTestAccess::set_option_set(device.state, PrePrintOptionSet{});
    device.state.set_helix_plugin_installed(true);
    get_printer_state().set_helix_plugin_installed(false);
    helix::ui::UpdateQueue::instance().drain();

    helix::ui::PrintSelectDetailView view;
    view.set_dependencies(&device.api, &device.state);
    view.init_subjects();
    lv_obj_t* const root = view.create(test_screen());
    REQUIRE(root != nullptr);

    struct CloseOnExit {
        helix::ui::PrintSelectDetailView& v;
        ~CloseOnExit() {
            v.hide();
            helix::ui::UpdateQueue::instance().drain();
            lv_timer_handler(); // the close callback runs on the next tick
            v.set_dependencies(nullptr, &get_printer_state());
        }
    } closer{view};

    // A MacroParam skip with no pre-start block: disabling it rewrites the job.
    helix::PrintStartAnalysis analysis;
    analysis.found = true;
    analysis.macro_name = "PRINT_START";
    helix::PrintStartOperation qgl;
    qgl.name = "QUAD_GANTRY_LEVEL";
    qgl.category = helix::PrintStartOpCategory::QGL;
    qgl.has_skip_param = true;
    qgl.skip_param_name = "SKIP_QGL";
    analysis.operations.push_back(qgl);
    REQUIRE(view.get_prep_manager() != nullptr);
    view.get_prep_manager()->set_macro_analysis(analysis);

    view.show("wrapped.gcode", "", "PLA");
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* const row = lv_obj_find_by_name(root, "option_tile_qgl");
    REQUIRE(row != nullptr);
    CHECK(lv_obj_is_hidden(row) == !local_copies);
}

// An open view follows the analysis as it lands, adding rows and dropping stale ones.
TEST_CASE_METHOD(LVGLUITestFixture, "an open detail view rebuilds its rows when an analysis lands",
                 "[print_select][detail_view][pre_print_options][macro_rows]") {
    CacheDirGuard guard;

    PrinterStateTestAccess::set_option_set(get_printer_state(), PrePrintOptionSet{});

    BuiltDetailView d(test_screen());
    auto& view = d.view;
    view.set_dependencies(nullptr, &get_printer_state());
    int forwarded = 0;
    view.set_on_macro_analysis([&](const helix::PrintStartAnalysis&) { ++forwarded; });

    view.show("wrapped.gcode", "", "PLA");
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(view.collect_option_states().count("qgl") == 0);

    auto* prep = view.get_prep_manager();
    REQUIRE(prep != nullptr);
    helix::PrintStartAnalysis analysis;
    analysis.found = true;
    analysis.macro_name = "PRINT_START";
    helix::PrintStartOperation qgl;
    qgl.name = "QUAD_GANTRY_LEVEL";
    qgl.category = helix::PrintStartOpCategory::QGL;
    qgl.has_skip_param = true;
    qgl.skip_param_name = "SKIP_QGL";
    analysis.operations.push_back(qgl);
    prep->set_macro_analysis(analysis);
    prep->analyze_print_start_macro(); // delivers the cached analysis

    CHECK(view.collect_option_states().count("qgl") == 1);
    CHECK(forwarded == 1);

    analysis.operations.clear();
    prep->set_macro_analysis(analysis);
    prep->analyze_print_start_macro();

    CHECK(view.collect_option_states().count("qgl") == 0);
    CHECK(forwarded == 2);
}

TEST_CASE_METHOD(LVGLUITestFixture, "detail_mapping_ready tracks cache seed and scan readiness",
                 "[print_select][detail_view][subjects]") {
    CacheDirGuard guard;
    // The (path, size, mtime) show() is called with is the cache key.
    constexpr size_t kSize = 1234;
    constexpr time_t kMtime = 5678;
    struct Row {
        const char* name;
        bool warmed, palette;
        time_t mtime;
        int at_show, after_drain; // -1: not judged
    };
    // Metadata can name no filament colors, and chips published then would be grey stand-ins,
    // so a cache hit waits for the palette question to settle.
    const Row row = GENERATE_COPY(Row{"warmed cache", true, true, kMtime, 1, -1},
                                  Row{"cold cache", false, true, kMtime, 0, 1},
                                  Row{"cache hit with no palette", true, false, kMtime, 0, 1},
                                  Row{"re-sliced file misses", true, true, kMtime + 1, 0, -1});
    INFO(row.name);
    if (row.warmed) {
        helix::tools_used_cache().store("sub/flash.gcode", {kSize, kMtime}, {0, 2});
    }
    BuiltDetailView d(test_screen());
    lv_subject_t* ready = lv_xml_get_subject(nullptr, "detail_mapping_ready");
    REQUIRE(ready != nullptr);
    REQUIRE(lv_subject_get_int(ready) == 0); // fresh view: skeleton armed

    const std::vector<std::string> colors{"#FF0000", "#00FF00", "#0000FF", "#FFFF00"};
    d.view.show("flash.gcode", "sub", "PLA", row.palette ? colors : std::vector<std::string>{}, {},
                kSize, row.mtime);
    CHECK(lv_subject_get_int(ready) == row.at_show);
    if (row.at_show == 1) {
        CHECK(d.view.get_tools_used() == std::set<int>{0, 2});
    }
    if (row.after_drain >= 0) {
        helix::ui::UpdateQueue::instance().drain();
        CHECK(lv_subject_get_int(ready) == row.after_drain);
    }
    d.close();
    CHECK(lv_subject_get_int(ready) == 0); // the latch re-arms on deactivate
}

// print_file_detail.xml structure

namespace {
// LVGLUITestFixture registers every production component and initializes
// subjects first, so the root builds; a null return means the detail view's
// own subjects are not part of the fixture and this XML-structure approach
// is not viable.
lv_obj_t* make_detail_root(lv_obj_t* parent) {
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "print_file_detail", nullptr));
}
} // namespace

// The toggle only recolors the live 3D viewer, so it is offered when the viewer is the preview
// (detail_gcode_viewer_mode) and has drawn a first frame over the slicer thumbnail.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "Sliced colors toggle is shown only while the live viewer is on screen",
                 "[print_select][detail][xml]") {
    BuiltDetailView d(test_screen());
    lv_obj_t* const row = lv_obj_find_by_name(d.root, "sliced_colors_toggle");
    lv_subject_t* const mode = lv_xml_get_subject(nullptr, "detail_gcode_viewer_mode");
    lv_subject_t* const first_frame = lv_xml_get_subject(nullptr, "detail_viewer_first_frame");
    lv_subject_t* const prefer = lv_xml_get_subject(nullptr, "detail_prefer_sliced_colors");
    REQUIRE(row != nullptr);
    REQUIRE(mode != nullptr);
    REQUIRE(first_frame != nullptr);
    REQUIRE(prefer != nullptr);

    const struct {
        int viewer_mode, frame;
        bool shown;
    } states[] = {{0, 0, false}, {1, 0, false}, {0, 1, false}, {1, 1, true}, {0, 1, false}};
    for (const auto& state : states) {
        CAPTURE(state.viewer_mode, state.frame);
        lv_subject_set_int(mode, state.viewer_mode);
        lv_subject_set_int(first_frame, state.frame);
        process_lvgl(20);
        CHECK(lv_obj_is_hidden(row) == !state.shown);
    }
    // Checked follows the preference both ways, so a reopened view never shows a stale "on".
    for (const int on : {1, 0}) {
        lv_subject_set_int(prefer, on);
        process_lvgl(20);
        CHECK(lv_obj_has_state(row, LV_STATE_CHECKED) == (on == 1));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "History rides the filename line: the last outcome's glyph, and the count "
                 "after a completed print",
                 "[print_select][detail][xml]") {
    BuiltDetailView d(test_screen());
    auto& view = d.view;
    lv_obj_t* const root = d.root;
    lv_obj_t* const row = lv_obj_find_by_name(root, "history_status_row");
    lv_obj_t* const title = lv_obj_find_by_name(root, "detail_title_row");
    lv_obj_t* const count = lv_obj_find_by_name(root, "history_count_label");
    REQUIRE(row != nullptr);
    REQUIRE(title != nullptr);
    REQUIRE(count != nullptr);
    // On the filename's own line, not a line of its own.
    CHECK(lv_obj_get_parent(row) == title);
    CHECK(lv_obj_get_parent(lv_obj_find_by_name(root, "detail_filename_label")) == title);

    CHECK(lv_obj_is_hidden(row));
    const struct {
        FileHistoryStatus status;
        const char* icon;
        bool shows_count;
    } outcomes[] = {
        {FileHistoryStatus::CURRENTLY_PRINTING, "history_status_printing", false},
        {FileHistoryStatus::COMPLETED, "history_status_completed", true},
        {FileHistoryStatus::FAILED, "history_status_failed", false},
        {FileHistoryStatus::CANCELLED, "history_status_canceled", false},
    };
    for (const auto& o : outcomes) {
        view.update_history_status(o.status, 3);
        INFO(o.icon);
        CHECK_FALSE(lv_obj_is_hidden(row));
        CHECK(lv_obj_is_hidden(count) == !o.shows_count);
        if (o.shows_count) {
            CHECK(std::string(lv_label_get_text(count)) == "3");
        }
        for (const auto& other : outcomes) {
            CHECK(lv_obj_is_hidden(lv_obj_find_by_name(row, other.icon)) == (&other != &o));
        }
    }
    view.update_history_status(FileHistoryStatus::NEVER_PRINTED, 0);
    CHECK(lv_obj_is_hidden(row));
}

// Preflight keeps colour, material and an empty lane apart
//
// PreflightResult separates them: has_block() is the empty lane,
// has_advisory() is the material mismatch, and a colour mismatch is neither.

using ScopedAmsBackend = helix::test::ScopedMockAms;

// The severity rules are test_preflight_validator.cpp's; this is the view running them.
TEST_CASE_METHOD(LVGLUITestFixture, "Preflight blocks a print whose lane is empty",
                 "[print_select][detail_view][subjects][preflight]") {
    CacheDirGuard guard;
    ScopedAmsBackend ams(1);
    BuiltDetailView d(test_screen());
    // recompute_preflight() is a no-op until the used tools are known.
    constexpr size_t kSize = 4321;
    constexpr time_t kMtime = 8765;
    helix::tools_used_cache().store("sub/one_tool.gcode", {kSize, kMtime}, {0});
    // A slot write drops SlotStatus, so EMPTY goes through force_slot_status.
    auto slot = ams.backend->get_slot_info(0);
    slot.color_rgb = 0xFF0000;
    slot.material = "PLA";
    helix::test::apply_edit(*ams.backend, 0, slot);
    ams.backend->force_slot_status(0, helix::SlotStatus::EMPTY);

    d.view.show("one_tool.gcode", "sub", "PLA", {"#FF0000"}, {"PLA"}, kSize, kMtime);
    d.view.recompute_preflight();

    const auto& checks = d.view.preflight_result().checks;
    REQUIRE(checks.size() == 1);
    CHECK(checks[0].severity == helix::ToolCheck::Severity::EmptySlot);
    CHECK_FALSE(d.view.preflight_result().has_advisory());
    CHECK(d.view.preflight_result().has_block());
}

// One card, one gate

// The card shows what is loaded or a lane mapping, and nothing for a single-lane print with
// bypass engaged: a chip there reads as a lane mapping while the job prints off the bypass spool.
// Slots and bypass can change after show().
TEST_CASE_METHOD(LVGLUITestFixture, "The mapping card follows lane slots and bypass",
                 "[print_select][detail_view][subjects][filament_mapping][bypass]") {
    CacheDirGuard guard;
    helix::AmsState::instance().init_subjects(true);
    std::optional<ScopedAmsBackend> ams;
    BuiltDetailView d(test_screen());

    constexpr size_t kSize = 999;
    constexpr time_t kMtime = 1111;
    helix::tools_used_cache().store("sub/one.gcode", {kSize, kMtime}, {0});
    // Three palette colors for one used tool: the used set decides, not the palette.
    auto show = [&] {
        d.view.show("one.gcode", "sub", "PLA", {"#FF0000", "#00FF00", "#0000FF"},
                    {"PLA", "PETG", "ABS"}, kSize, kMtime);
    };
    lv_subject_t* const visible = lv_xml_get_subject(nullptr, "filament_mapping_visible");
    lv_subject_t* const remappable = lv_xml_get_subject(nullptr, "color_card_remappable");
    REQUIRE(visible != nullptr);
    REQUIRE(remappable != nullptr);
    auto chip = [&] { return lv_obj_find_by_name(d.root, "filament_chip_0"); };

    // No backend yet: what is loaded, not a mapping.
    show();
    REQUIRE(lv_subject_get_int(visible) == 1);
    REQUIRE(d.view.get_filament_mappings().empty());

    ams.emplace(4);
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(lv_subject_get_int(visible) == 1);
    CHECK(chip() != nullptr);
    const auto mappings = d.view.get_filament_mappings();
    REQUIRE(mappings.size() == 1);
    CHECK(mappings[0].tool_index == 0);

    REQUIRE(helix::test::unload_for_bypass(*ams->backend));
    REQUIRE(ams->backend->enable_bypass().success());
    helix::ui::UpdateQueue::instance().drain_until_empty();
    REQUIRE(helix::AmsState::instance().any_bypass_active());
    CHECK(lv_subject_get_int(visible) == 0);
    CHECK(chip() == nullptr);

    // Opened with bypass already engaged.
    d.close();
    show();
    CHECK(lv_subject_get_int(visible) == 0);
    CHECK(lv_subject_get_int(remappable) == 0);
    CHECK(lv_obj_is_hidden(lv_obj_find_by_name(d.view.get_widget(), "filament_mapping_card")));
    CHECK(lv_obj_find_by_name(d.view.get_widget(), "filament_chip_0") == nullptr);
}

// The chevron and the card's clickable flag read color_card_remappable: lit only when the card
// shows and this printer can carry out a remap.
TEST_CASE_METHOD(LVGLUITestFixture, "The tap chevron tracks the card, and the backend",
                 "[print_select][detail_view][subjects][remap]") {
    using Strategy = helix::AmsBackend::RemapStrategy;
    using Block = helix::printer::RemapBlock;
    CacheDirGuard guard;
    ScopedAmsBackend ams(4);
    BuiltDetailView d(test_screen());
    d.view.set_analysis_dependencies(nullptr, &get_printer_state());

    constexpr size_t kSize = 2468;
    constexpr time_t kMtime = 1357;
    helix::tools_used_cache().store("sub/two_tools.gcode", {kSize, kMtime}, {0, 1});
    auto show = [&] {
        d.view.show("two_tools.gcode", "sub", "PLA", {"#FF0000", "#00FF00"}, {"PLA", "PETG"}, kSize,
                    kMtime);
    };
    auto value = [](const char* name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name);
        REQUIRE(s != nullptr);
        return lv_subject_get_int(s);
    };

    SECTION("by strategy and plugin") {
        struct Row {
            const char* name;
            Strategy strategy;
            int plugin; // -1: discovery has not answered
            Block block;
            int remappable, needs_setup, help;
        };
        const Row row = GENERATE(
            Row{"rewrite, no plugin", Strategy::GcodeRewrite, 0, Block::NeedsPlugin, 0, 1, 1},
            Row{"rewrite with the plugin", Strategy::GcodeRewrite, 1, Block::None, 1, 0, 0},
            Row{"probe unfinished greys nothing", Strategy::GcodeRewrite, -1, Block::Probing, 0, 0,
                0},
            Row{"no picker: chips but no chevron", Strategy::None, -1, Block::NoStrategy, 0, 0, 0});
        INFO(row.name);
        ams.backend->set_remap_strategy(row.strategy);
        if (row.plugin >= 0) {
            get_printer_state().set_helix_plugin_installed(row.plugin == 1);
            helix::ui::UpdateQueue::instance().drain();
        }
        show();
        CHECK(d.view.current_remap_block() == row.block);
        CHECK(value("filament_mapping_visible") == 1);
        CHECK(value("color_card_remappable") == row.remappable);
        CHECK(value("color_card_remap_needs_setup") == row.needs_setup);
        CHECK(value("color_card_remap_help_visible") == row.help);
        CHECK(lv_obj_find_by_name(d.root, "filament_chip_0") != nullptr);
        if (row.help == 1) {
            // A disabled card takes no pointer events, so the explanation would be unreachable.
            lv_obj_t* const card = lv_obj_find_by_name(d.root, "filament_mapping_card");
            lv_obj_t* const help = lv_obj_find_by_name(d.root, "color_card_remap_help");
            REQUIRE(card != nullptr);
            REQUIRE(help != nullptr);
            CHECK_FALSE(lv_obj_has_state(card, LV_STATE_DISABLED));
            CHECK_FALSE(lv_obj_has_state(help, LV_STATE_DISABLED));
            CHECK(lv_obj_is_clickable(help));
            CHECK_FALSE(lv_obj_is_hidden(help));
        }
    }

    ams.backend->set_remap_strategy(Strategy::GcodeRewrite);
    SECTION("no local copies on this transport: not offered, and nothing to set up") {
        MockPrinter device;
        device.api.transfers_mock().mock_no_local_copies();
        d.view.set_analysis_dependencies(&device.api, &get_printer_state());
        get_printer_state().set_helix_plugin_installed(true);
        helix::ui::UpdateQueue::instance().drain();
        show();

        CHECK(d.view.current_remap_block() == Block::NotOnThisDevice);
        CHECK(value("color_card_remappable") == 0);
        CHECK(value("color_card_remap_needs_setup") == 0);
        CHECK(value("color_card_remap_help_visible") == 0);
        CHECK(value("detail_gcode_rewrite_available") == 0);

        device.api.transfers_mock().mock_no_local_copies(false);
        d.view.set_analysis_dependencies(&device.api, &get_printer_state());
        CHECK(value("detail_gcode_rewrite_available") == 1);
        d.close();
    }

    SECTION("a job-file rewrite warns from the handed printer's Moonraker, not the app's") {
        MockPrinter device;
        device.state.set_helix_plugin_installed(true);
        helix::ui::UpdateQueue::instance().drain();
        lv_subject_set_int(device.state.versions_state().get_moonraker_history_degraded_subject(),
                           1);
        d.view.set_analysis_dependencies(&device.api, &device.state);
        show();

        REQUIRE(d.view.current_remap_block() == Block::None);
        CHECK(value("color_card_remap_help_visible") == 1);
        d.close();
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "A chip tap runs the card's remap gate",
                 "[print_select][detail_view][remap][filament_mapping][chip_tap]") {
    CacheDirGuard guard;
    ScopedAmsBackend ams(4);

    BuiltDetailView d(test_screen());
    auto& view = d.view;
    view.set_analysis_dependencies(nullptr, &get_printer_state());
    lv_obj_t* const root = d.root;
    int opens = 0;
    view.set_on_remap_requested([&opens]() { ++opens; });

    constexpr size_t kSize = 1123;
    constexpr time_t kMtime = 3345;
    helix::tools_used_cache().store("sub/chip_tap.gcode", {kSize, kMtime}, {0, 1});
    ams.backend->set_remap_strategy(helix::AmsBackend::RemapStrategy::GcodeRewrite);

    auto show_and_tap = [&] {
        helix::ui::UpdateQueue::instance().drain();
        view.show("chip_tap.gcode", "sub", "PLA", {"#FF0000", "#00FF00"}, {"PLA", "PETG"}, kSize,
                  kMtime);
        lv_obj_t* const chip = lv_obj_find_by_name(root, "filament_chip_1");
        REQUIRE(chip != nullptr);
        lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
    };
    auto picker_open = [] {
        return lv_obj_find_by_name(lv_screen_active(), "filament_picker_card") != nullptr;
    };

    SECTION("job rewrite: the chip opens the full mapping modal, no dropdown") {
        // A stored pick is printed only by the modal's own apply, never by Print.
        get_printer_state().set_helix_plugin_installed(true);
        helix::ui::UpdateQueue::instance().drain();
        view.show("chip_tap.gcode", "sub", "PLA", {"#FF0000", "#00FF00"}, {"PLA", "PETG"}, kSize,
                  kMtime);
        const auto before = view.get_filament_mappings();
        lv_obj_t* const chip = lv_obj_find_by_name(root, "filament_chip_1");
        REQUIRE(chip != nullptr);
        lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(view.current_remap_block() == helix::printer::RemapBlock::None);
        CHECK_FALSE(picker_open());
        CHECK(opens == 1);
        const auto after = view.get_filament_mappings();
        REQUIRE(after.size() == before.size());
        for (size_t i = 0; i < after.size(); ++i) {
            CHECK(after[i].mapped_slot == before[i].mapped_slot);
            CHECK(after[i].is_auto == before[i].is_auto);
            CHECK_FALSE(after[i].user_picked);
        }
    }

    SECTION("the printer's table or a pre-print send: the chip's dropdown opens") {
        const auto strategy = GENERATE(helix::AmsBackend::RemapStrategy::Native,
                                       helix::AmsBackend::RemapStrategy::PrePrintSend);
        ams.backend->set_remap_strategy(strategy);
        show_and_tap();
        REQUIRE(view.current_remap_block() == helix::printer::RemapBlock::None);
        CHECK(picker_open());
        CHECK(ModalStack::instance().top_dialog() == nullptr);
        // The chip, not the card: the full modal's opener is not called.
        CHECK(opens == 0);

        // The view going away, even only for a blanked screen, closes the dropdown.
        view.on_deactivating(DeactivateReason::Suspended);
        helix::ui::UpdateQueue::instance().drain();
        lv_timer_handler();
        CHECK_FALSE(picker_open());
    }

    SECTION("plugin missing: the help modal, and no dropdown") {
        get_printer_state().set_helix_plugin_installed(false);
        show_and_tap();
        REQUIRE(view.current_remap_block() == helix::printer::RemapBlock::NeedsPlugin);
        CHECK_FALSE(picker_open());
        CHECK(ModalStack::instance().top_dialog() != nullptr);
        CHECK(opens == 0);
    }

    SECTION("plugin probe unfinished: nothing at all") {
        show_and_tap();
        REQUIRE(view.current_remap_block() == helix::printer::RemapBlock::Probing);
        CHECK_FALSE(picker_open());
        CHECK(ModalStack::instance().top_dialog() == nullptr);
        CHECK(opens == 0);
    }
}

// The details row names what the print uses, not T0: an OrcaSlicer file whose
// palette is ABS;ABS;ABS;ABS;ABS-GF and that prints only with T4
// (assets/test_gcodes/ssr_heat_sink_orca.gcode).
TEST_CASE_METHOD(LVGLUITestFixture, "The details row's material follows the used tools",
                 "[print_select][detail_view][filament_chip]") {
    CacheDirGuard guard;
    BuiltDetailView d(test_screen());
    auto& view = d.view;
    lv_obj_t* const root = d.root;
    helix::Subject material{};
    char material_buf[64] = "ABS";
    material.init_string(material_buf, nullptr, sizeof(material_buf), "ABS");
    view.set_material_text_subject(&material);
    const auto text = [&material] { return std::string(lv_subject_get_string(&material)); };

    // No scan answer cached, so the used tools are not known at show().
    view.show("ssr_heat_sink_orca.gcode", "sub", "ABS",
              {"#FFFFFF", "#000000", "#00FFFF", "#DFDFDF", "#363636"},
              {"ABS", "ABS", "ABS", "ABS", "ABS-GF"}, 4242, 5151);
    CHECK(text() == "ABS, ABS-GF");

    PrintSelectDetailViewTestAccess::render_authoritative_chips(view, {4},
                                                                /*refresh_card_from_palette=*/true);
    CHECK(text() == "ABS-GF");

    // The panel's own write (a late metadata fetch) does not outlast the view.
    lv_subject_set_string(&material, "ABS");
    view.publish_material_text();
    CHECK(text() == "ABS-GF");

    view.set_material_text_subject(nullptr);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "No filament system: the loaded chip shows and a tap opens nothing",
                 "[print_select][detail_view][filament_mapping][chip_tap][loaded]") {
    CacheDirGuard guard;
    auto& ams = helix::AmsState::instance();
    ams.init_subjects(true);
    ams.clear_backends();
    helix::ToolState::instance().deinit_subjects();
    helix::ToolState::instance().init_subjects(false);
    helix::PrinterDiscovery hw;
    hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed", "gcode_move"}));
    helix::ToolState::instance().init_tools(hw);
    get_printer_state().set_helix_plugin_installed(true);

    // A backend that presents no filament system (a K2 with no CFS) still has
    // a remap strategy of its own; the loaded chips must not offer it.
    struct ExternalSpoolOnlyMock : helix::AmsBackendMock {
        ExternalSpoolOnlyMock() : helix::AmsBackendMock(4) {}
        [[nodiscard]] helix::AmsSystemInfo get_system_info() const override {
            helix::AmsSystemInfo info = helix::AmsBackendMock::get_system_info();
            info.external_spool_only = true;
            return info;
        }
    };
    SECTION("no backend") {}
    SECTION("a backend presenting no filament system") {
        auto owned = std::make_unique<ExternalSpoolOnlyMock>();
        owned->set_operation_delay(0);
        owned->set_remap_strategy(helix::AmsBackend::RemapStrategy::GcodeRewrite);
        auto* backend = owned.get();
        ams.set_backend(std::move(owned));
        backend->start();
        ams.sync_from_backend();
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(ams.get_backend() != nullptr);
    }
    REQUIRE_FALSE(ams.is_available());
    // Seeded after the backend: registering one starts its lanes, the bypass
    // lane included, from nothing.
    helix::SlotInfo spool;
    spool.material = "PLA";
    spool.color_rgb = 0xFF0000;
    helix::AmsStateTestAccess::seed_external_spool(spool);

    struct DropBackend {
        ~DropBackend() {
            helix::AmsState::instance().clear_external_spool_info();
            if (auto* backend = helix::AmsState::instance().get_backend()) {
                backend->stop();
            }
            helix::AmsState::instance().clear_backends();
            helix::ToolState::instance().deinit_subjects();
        }
    } drop_backend;
    BuiltDetailView d(test_screen());
    auto& view = d.view;
    lv_obj_t* const root = d.root;
    int opens = 0;
    view.set_on_remap_requested([&opens]() { ++opens; });
    constexpr size_t kSize = 1124;
    constexpr time_t kMtime = 3346;
    helix::tools_used_cache().store("sub/loaded.gcode", {kSize, kMtime}, {0});
    view.show("loaded.gcode", "sub", "PETG", {"#FF0000"}, {"PETG"}, kSize, kMtime);
    helix::ui::UpdateQueue::instance().drain();

    REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_mapping_visible")) == 1);
    // No caret: the chip offers no remap.
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "color_card_remappable")) == 0);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_chip_0_slot_state")) == 1);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_chip_0_severity")) == 2);

    lv_obj_t* const chip = lv_obj_find_by_name(root, "filament_chip_0");
    REQUIRE(chip != nullptr);
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(lv_obj_find_by_name(root, "filament_mapping_card"), LV_EVENT_CLICKED,
                      nullptr);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_obj_find_by_name(lv_screen_active(), "filament_picker_card") == nullptr);
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(opens == 0);

    // A spool edit re-judges the chip while the view is open.
    spool.material = "PETG";
    helix::AmsStateTestAccess::seed_external_spool(spool);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "filament_chip_0_severity")) == 0);
}

// Start-blocked reason (prestonbrown/helixscreen#1395)
//
// The Print button's disabled state binds print_select_can_print (owned by
// PrintSelectPanel), and the reason label beside it binds
// print_select_blocked_reason with visibility keyed to the same subject plus
// print_select_button_mode (queue mode keeps the reason on screen as the queue
// hint). Here all three are stubbed so the XML contract is pinned
// independently of the panel: blocked (0) = button disabled AND reason
// visible; printable (1) = button enabled AND no reason on screen.
TEST_CASE_METHOD(LVGLUITestFixture,
                 "print button disables with a visible reason while a print runs",
                 "[print_select][detail][xml][1395]") {
    // Static: the global registry outlives the test, and print_file_detail's
    // bindings resolve these production names in whatever test builds that
    // view next. A stack subject here dangles for that test (SIGSEGV adding
    // an observer to the dead subject).
    static helix::Subject can_print;
    can_print.init_int(0);
    lv_xml_register_subject(nullptr, "print_select_can_print", &can_print);

    static helix::Subject button_mode;
    button_mode.init_int(0);
    lv_xml_register_subject(nullptr, "print_select_button_mode", &button_mode);

    static char reason_buf[96];
    static helix::Subject reason;
    reason.init_string(reason_buf, nullptr, sizeof(reason_buf), "Printing: start after this job");
    lv_xml_register_subject(nullptr, "print_select_blocked_reason", &reason);

    lv_obj_t* const root = make_detail_root(test_screen());
    REQUIRE(root != nullptr);

    // The tree's observers point at the stack subjects above; scrub them before
    // those go out of scope, or LVGL teardown walks a dead subject.
    struct RootDelete {
        lv_obj_t* r;
        ~RootDelete() {
            if (r && helix::test::widget_in_tree(r)) {
                lv_obj_delete(r);
            }
        }
    } root_delete{root};

    lv_obj_t* const print_button = lv_obj_find_by_name(root, "print_button");
    REQUIRE(print_button != nullptr);
    lv_obj_t* const reason_label = lv_obj_find_by_name(root, "print_blocked_reason");
    REQUIRE(reason_label != nullptr);

    // Blocked: disabled button, reason on screen carrying the subject's text.
    REQUIRE(lv_obj_has_state(print_button, LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_is_hidden(reason_label));
    CHECK(std::string(lv_label_get_text(reason_label)) == "Printing: start after this job");

    // Printable: enabled button, reason gone.
    lv_subject_set_int(&can_print, 1);
    helix::ui::UpdateQueue::instance().drain();
    CHECK_FALSE(lv_obj_has_state(print_button, LV_STATE_DISABLED));
    CHECK(lv_obj_is_hidden(reason_label));
}

// Pre-start object picks

TEST_CASE_METHOD(LVGLUITestFixture,
                 "prep time estimate line appears once the file's metadata is in",
                 "[print_select][detail][xml]") {
    // The line hides itself through preprint_estimate_visible, the int twin
    // update_prep_time_label() writes beside the estimate string. The heat-up
    // runs to the file's first-layer temperatures, so the open shows nothing
    // until the metadata fetch lands, then shows the estimate with no option
    // toggled and no direct subject write.
    CacheDirGuard guard;

    BuiltDetailView d(test_screen());
    auto& view = d.view;
    lv_obj_t* const root = d.root;
    // After create(): set_dependencies() forwards the printer state to the
    // prep manager, which create() has just constructed.
    view.set_dependencies(nullptr, &get_printer_state());

    lv_obj_t* const line = lv_obj_find_by_name(root, "prep_time_estimate");
    REQUIRE(line != nullptr);
    lv_subject_t* const visible = lv_xml_get_subject(nullptr, "preprint_estimate_visible");
    REQUIRE(visible != nullptr);

    // Before the view is shown there is no estimate: 0 and hidden.
    CHECK(lv_subject_get_int(visible) == 0);
    CHECK(lv_obj_is_hidden(line));

    // First open. show() defers the push; the drain runs on_activate()
    // -> update_prep_time_label() -> recalculate_estimate(), with no metadata.
    view.show("prep.gcode", "", "PLA");
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    CHECK(lv_subject_get_int(visible) == 0);
    CHECK(lv_obj_is_hidden(line));

    FileMetadata metadata;
    metadata.filename = "prep.gcode";
    metadata.first_layer_bed_temp = 60.0;
    metadata.first_layer_extr_temp = 220.0;
    PrintSelectDetailViewTestAccess::apply_file_metadata(view, "prep.gcode", metadata);
    process_lvgl(20);

    CHECK(lv_subject_get_int(visible) == 1);
    CHECK_FALSE(lv_obj_is_hidden(line));
    CHECK(std::string(lv_label_get_text(line)).find("prep time") != std::string::npos);

    // The binding is reactive in both directions, not a one-shot at build.
    lv_subject_set_int(visible, 0);
    process_lvgl(20);
    CHECK(lv_obj_is_hidden(line));
}

namespace {

/// Holds every metadata request until the test answers it by path.
class HeldMetadataFileAPI : public MoonrakerFileAPI {
  public:
    using MoonrakerFileAPI::MoonrakerFileAPI;

    void get_file_metadata(const std::string& filename, FileMetadataCallback on_success,
                           ErrorCallback /*on_error*/, bool /*silent*/ = false) override {
        held.emplace_back(filename, std::move(on_success));
    }

    /// Answers every held request for @p filename; returns how many there were.
    int answer(const std::string& filename, const FileMetadata& metadata) {
        int answered = 0;
        for (const auto& [name, on_success] : held) {
            if (name == filename && on_success) {
                on_success(metadata);
                ++answered;
            }
        }
        return answered;
    }

    std::vector<std::pair<std::string, FileMetadataCallback>> held;
};

class HeldMetadataAPI : public MoonrakerAPIMock {
  public:
    HeldMetadataAPI(MoonrakerClientMock& client, helix::PrinterState& state)
        : MoonrakerAPIMock(client, state) {
        file_api_ = std::make_unique<HeldMetadataFileAPI>(client);
    }

    HeldMetadataFileAPI& metadata() {
        return static_cast<HeldMetadataFileAPI&>(*file_api_);
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "the metadata fetch sets the estimate for the file shown, and only that file",
                 "[print_select][detail][xml][estimate]") {
    CacheDirGuard guard;

    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    helix::PrinterState state;
    state.init_subjects(false);
    HeldMetadataAPI api(client, state);

    BuiltDetailView d(test_screen());
    auto& view = d.view;
    lv_obj_t* const root = d.root;
    REQUIRE(PrintSelectDetailViewTestAccess::gcode_viewer(view) != nullptr);
    view.set_dependencies(&api, &state);
    lv_subject_t* const estimate = view.get_prep_manager()->get_preprint_estimate_subject();

    FileMetadata a;
    a.filename = "sub/a.gcode";
    a.first_layer_bed_temp = 110.0;
    a.first_layer_extr_temp = 280.0;

    view.show("a.gcode", "sub", "PLA");
    helix::ui::UpdateQueue::instance().drain();
    process_lvgl(20);
    REQUIRE(lv_subject_get_int(estimate) == 0);

    SECTION("the shown file's answer sets its metadata and estimate") {
        REQUIRE(api.metadata().answer("sub/a.gcode", a) > 0);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        REQUIRE(view.get_file_metadata().has_value());
        CHECK(view.get_file_metadata()->first_layer_bed_temp == 110.0);
        CHECK(lv_subject_get_int(estimate) > 0);
    }

    SECTION("an answer arriving after the view moved on to another file is dropped") {
        view.show("b.gcode", "sub", "PLA");
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        REQUIRE(view.current_file_key() == "sub/b.gcode");

        REQUIRE(api.metadata().answer("sub/a.gcode", a) > 0);
        helix::ui::UpdateQueue::instance().drain();
        process_lvgl(20);
        CHECK_FALSE(view.get_file_metadata().has_value());
        CHECK(lv_subject_get_int(estimate) == 0);
    }
}

namespace {

const char* kThreeParts =
    "EXCLUDE_OBJECT_DEFINE NAME=Cone_id_0 CENTER=25,-4 POLYGON=[[20,-9],[31,-9],[31,1],[20,1]]\n"
    "EXCLUDE_OBJECT_DEFINE NAME=Cube_id_1 CENTER=-36,6\n"
    "EXCLUDE_OBJECT_DEFINE NAME=Cylinder_id_2 CENTER=-22,30\n";

/// A printer with or without [exclude_object] configured.
struct ExcludeObjectHardware {
    explicit ExcludeObjectHardware(bool configured) {
        helix::PrinterDiscovery hw;
        hw.parse_objects(configured ? nlohmann::json{"exclude_object", "extruder"}
                                    : nlohmann::json{"extruder"});
        get_printer_state().set_hardware(hw);
    }
    ~ExcludeObjectHardware() {
        get_printer_state().set_hardware(helix::PrinterDiscovery{});
    }
};

/// A shown detail view whose scan of @p file found @p defines.
struct OpenDetail {
    CacheDirGuard cache;
    helix::ui::PrintSelectDetailView view;

    OpenDetail(lv_obj_t* screen, const std::string& file, const char* defines) {
        register_xml_callbacks({
            {"on_print_select_detail_backdrop", detail_noop_cb},
            {"on_print_select_print_button", detail_noop_cb},
            {"on_print_select_delete_button", detail_noop_cb},
            {"on_print_select_more_button", detail_noop_cb},
            {"on_print_detail_back_clicked", detail_noop_cb},
            {"on_toggle_sliced_colors", detail_noop_cb},
            {"on_print_select_detail_objects", detail_noop_cb},
        });
        view.set_dependencies(nullptr, &get_printer_state());
        view.init_subjects();
        REQUIRE(view.create(screen) != nullptr);
        helix::gcode::ScanResult scan;
        scan.objects = helix::gcode::collect_exclude_object_defines(defines);
        view.get_prep_manager()->set_cached_scan_result(scan, file);
        view.show(file, "", "PLA");
        settle();
    }
    ~OpenDetail() {
        close();
    }
    void close() {
        view.hide();
        settle();
        lv_timer_handler(); // the close callback runs on the next tick
    }
    static void settle() {
        helix::ui::UpdateQueue::instance().drain();
    }
    static int subject_int(const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    }
};

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture,
                 "The skip option needs [exclude_object], two objects and G-code",
                 "[print_select][detail_view][pre_start_exclude]") {
    SECTION("no [exclude_object]") {
        ExcludeObjectHardware hw(false);
        OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
        CHECK(OpenDetail::subject_int("detail_exclude_available") == 0);
    }
    SECTION("one object") {
        ExcludeObjectHardware hw(true);
        OpenDetail d(test_screen(), "solo.gcode", "EXCLUDE_OBJECT_DEFINE NAME=Solo CENTER=1,1\n");
        CHECK(OpenDetail::subject_int("detail_exclude_available") == 0);
    }
    // A 3MF is pinned by the pure rule's test: the scan replaces a .3mf's cached
    // result with an empty one, so a view-level case would pass on the count alone.
}

TEST_CASE_METHOD(LVGLUITestFixture, "A pick toggles in the private state, matched upper-case",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);

    d.view.toggle_exclude_pick("CUBE_ID_1");
    OpenDetail::settle();
    CHECK(d.view.exclude_picks() == std::vector<std::string>{"Cube_id_1"});
    CHECK(OpenDetail::subject_int("detail_exclude_pick_count") == 1);
    CHECK(std::string(lv_subject_get_string(
              lv_xml_get_subject(nullptr, "detail_exclude_pick_count_text"))) == "1");
    CHECK(get_printer_state().excluded_objects_state().get_excluded_objects().empty());

    d.view.toggle_exclude_pick("cube_id_1");
    OpenDetail::settle();
    CHECK(d.view.exclude_picks().empty());
    CHECK(OpenDetail::subject_int("detail_exclude_pick_count") == 0);

    d.view.toggle_exclude_pick("Not_an_object");
    CHECK(d.view.exclude_picks().empty());
}

TEST_CASE_METHOD(LVGLUITestFixture, "A name the printer cannot be sent is refused with a toast",
                 "[print_select][detail_view][pre_start_exclude]") {
    std::vector<std::string> warnings;
    helix::ui::set_test_notification_warning_hook(
        [&](const std::string& msg) { warnings.push_back(msg); });
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "names.gcode",
                 "EXCLUDE_OBJECT_DEFINE NAME='Part 1' CENTER=1,1\n"
                 "EXCLUDE_OBJECT_DEFINE NAME=Pi\xc3\xa8"
                 "ce CENTER=5,5\n"
                 "EXCLUDE_OBJECT_DEFINE NAME=Plain CENTER=9,9\n");

    d.view.toggle_exclude_pick("Part 1");
    d.view.toggle_exclude_pick("Pi\xc3\xa8"
                               "ce");
    d.view.toggle_exclude_pick("Plain");
    helix::ui::set_test_notification_warning_hook(nullptr);

    CHECK(d.view.exclude_picks() == std::vector<std::string>{"Pi\xc3\xa8"
                                                             "ce",
                                                             "Plain"});
    REQUIRE(warnings.size() == 1);
    CHECK(warnings[0].find("Part 1") != std::string::npos);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Picks held for a start survive the hide for the same file only, never a shutdown",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
    d.view.toggle_exclude_pick("Cube_id_1");
    d.view.hold_picks_for_start(true);
    CHECK(d.view.picks_held_for_start());

    SECTION("the same file re-shown") {
        d.close();
        CHECK(d.view.exclude_picks() == std::vector<std::string>{"Cube_id_1"});
        // The start failed: details comes back for the same file with the pick intact.
        d.view.show("parts.gcode", "", "PLA");
        OpenDetail::settle();
        CHECK(d.view.exclude_objects().get_defined_objects().size() == 3);
        CHECK(d.view.exclude_picks() == std::vector<std::string>{"Cube_id_1"});
        CHECK(OpenDetail::subject_int("detail_exclude_pick_count") == 1);
        // The hold is spent by that show; leaving the file now clears.
        CHECK_FALSE(d.view.picks_held_for_start());
        d.close();
        CHECK(d.view.exclude_picks().empty());
    }
    SECTION("another file") {
        d.close();
        d.view.show("other.gcode", "", "PLA");
        OpenDetail::settle();
        CHECK(d.view.exclude_objects().get_excluded_objects().empty());
        CHECK(OpenDetail::subject_int("detail_exclude_pick_count") == 0);
        CHECK_FALSE(d.view.picks_held_for_start());
    }
    SECTION("leaving for shutdown") {
        d.view.on_deactivating(DeactivateReason::Shutdown);
        CHECK(d.view.exclude_picks().empty());
    }
}

TEST_CASE_METHOD(LVGLUITestFixture, "Every object picked is reported, and dropping picks says so",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
    CHECK_FALSE(d.view.drop_exclude_picks());

    d.view.toggle_exclude_pick("Cone_id_0");
    d.view.toggle_exclude_pick("Cube_id_1");
    CHECK_FALSE(d.view.all_objects_picked());
    d.view.toggle_exclude_pick("Cylinder_id_2");
    CHECK(d.view.all_objects_picked());

    CHECK(d.view.drop_exclude_picks());
    CHECK(d.view.exclude_picks().empty());
}

TEST_CASE_METHOD(LVGLUITestFixture, "The details skip button shows a pick count",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
    lv_obj_t* root = d.view.get_widget();
    lv_obj_t* btn = lv_obj_find_by_name(root, "btn_detail_objects");
    REQUIRE(btn != nullptr);
    process_lvgl(20);
    CHECK_FALSE(lv_obj_is_hidden(btn));
    // The row around the button leaves taps in its gaps to the preview.
    CHECK_FALSE(lv_obj_is_clickable(lv_obj_find_by_name(root, "detail_top_left_row")));

    lv_obj_t* count = lv_obj_find_by_name(btn, "objects_pick_count");
    REQUIRE(count != nullptr);
    CHECK(lv_obj_is_hidden(count));

    d.view.toggle_exclude_pick("Cube_id_1");
    d.view.toggle_exclude_pick("Cone_id_0");
    OpenDetail::settle();
    process_lvgl(20);
    CHECK_FALSE(lv_obj_is_hidden(count));
    CHECK(std::string(lv_label_get_text(lv_obj_get_child(count, 0))) == "2");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Exclude mode in details toggles a pick on a row tap, with no confirmation",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);

    d.view.toggle_exclude_mode();
    OpenDetail::settle();
    process_lvgl(50);
    REQUIRE(d.view.is_exclude_mode_open());
    lv_obj_t* rows = lv_obj_find_by_name(d.view.get_widget(), "rows_container");
    REQUIRE(rows != nullptr);
    REQUIRE(lv_obj_get_child_count(rows) == 3);

    lv_obj_send_event(lv_obj_get_child(rows, 1), LV_EVENT_CLICKED, nullptr);
    CHECK(d.view.exclude_picks() == std::vector<std::string>{"Cube_id_1"});
    OpenDetail::settle();
    process_lvgl(20);
    CHECK(lv_obj_is_clickable(lv_obj_get_child(rows, 1)));

    lv_obj_send_event(lv_obj_get_child(rows, 1), LV_EVENT_CLICKED, nullptr);
    CHECK(d.view.exclude_picks().empty());

    d.view.toggle_exclude_mode();
    OpenDetail::settle();
    CHECK_FALSE(d.view.is_exclude_mode_open());
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "Exclude mode closes on leaving, a suspend, a viewer clear or another file",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
    lv_obj_t* viewer = lv_obj_find_by_name(d.view.get_widget(), "detail_gcode_viewer");
    REQUIRE(viewer != nullptr);
    d.view.toggle_exclude_pick("Cube_id_1");
    d.view.toggle_exclude_mode();
    OpenDetail::settle();
    REQUIRE(d.view.is_exclude_mode_open());

    SECTION("leaving details") {
        d.close();
        process_lvgl(50);
        CHECK_FALSE(d.view.is_exclude_mode_open());
    }
    SECTION("a suspend keeps the picks") {
        d.view.on_deactivating(DeactivateReason::Suspended);
        OpenDetail::settle();
        CHECK_FALSE(d.view.is_exclude_mode_open());
        CHECK(d.view.exclude_picks() == std::vector<std::string>{"Cube_id_1"});
    }
    SECTION("a viewer clear keeps the picks") {
        // What the memory-pressure responder does to every live viewer.
        helix::ui::gcode_viewer_clear_all_active();
        OpenDetail::settle();
        CHECK_FALSE(d.view.is_exclude_mode_open());
        CHECK(d.view.exclude_picks() == std::vector<std::string>{"Cube_id_1"});
    }
    SECTION("showing another file") {
        d.view.show("other.gcode", "", "PLA");
        OpenDetail::settle();
        CHECK_FALSE(d.view.is_exclude_mode_open());
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "An open details view follows the printer's [exclude_object] as it changes",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
    d.view.toggle_exclude_pick("Cube_id_1");
    OpenDetail::settle();
    REQUIRE(OpenDetail::subject_int("detail_exclude_available") == 1);

    // A printer switch to a machine without [exclude_object], details left open.
    get_printer_state().set_hardware(helix::PrinterDiscovery{});
    OpenDetail::settle();
    CHECK(OpenDetail::subject_int("detail_exclude_available") == 0);
    CHECK(d.view.exclude_picks().empty());

    // Back on a printer that has it: the same picks are offered again.
    helix::PrinterDiscovery with;
    with.parse_objects(nlohmann::json{"exclude_object", "extruder"});
    get_printer_state().set_hardware(with);
    OpenDetail::settle();
    CHECK(OpenDetail::subject_int("detail_exclude_available") == 1);
    CHECK(d.view.exclude_picks() == std::vector<std::string>{"Cube_id_1"});
}

TEST_CASE_METHOD(LVGLUITestFixture, "The pick count counts only picks the file still defines",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
    d.view.toggle_exclude_pick("Cube_id_1");
    d.view.toggle_exclude_pick("Cone_id_0");
    d.view.hold_picks_for_start(true);
    d.close();

    // The same file comes back, now defining only two of its three objects.
    helix::gcode::ScanResult scan;
    scan.objects = helix::gcode::collect_exclude_object_defines(
        "EXCLUDE_OBJECT_DEFINE NAME=Cone_id_0 CENTER=25,-4\n"
        "EXCLUDE_OBJECT_DEFINE NAME=Cylinder_id_2 CENTER=-22,30\n");
    d.view.get_prep_manager()->set_cached_scan_result(scan, "parts.gcode");
    d.view.show("parts.gcode", "", "PLA");
    OpenDetail::settle();

    CHECK(d.view.exclude_picks() == std::vector<std::string>{"Cone_id_0"});
    CHECK(OpenDetail::subject_int("detail_exclude_pick_count") == 1);
    CHECK(std::string(lv_subject_get_string(
              lv_xml_get_subject(nullptr, "detail_exclude_pick_count_text"))) == "1");
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "An open view shown for another file does not list the previous file's parse",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);

    // The viewer parses parts.gcode and finds an object past the scan window.
    const auto path = std::filesystem::path(d.cache.dir) / "parts_full.gcode";
    {
        std::ofstream out(path);
        out << kThreeParts << "EXCLUDE_OBJECT_DEFINE NAME=Late_part CENTER=10,10\n"
            << "G1 Z0.2 F600\nEXCLUDE_OBJECT_START NAME=Late_part\n"
            << "G1 X10 Y10 E1 F1200\nG1 X20 Y10 E2\nEXCLUDE_OBJECT_END NAME=Late_part\n";
    }
    PrintSelectDetailViewTestAccess::begin_viewer_load(d.view, path.string());
    REQUIRE(wait_until(
        [&] {
            OpenDetail::settle();
            return d.view.exclude_objects().get_defined_objects().size() == 4;
        },
        60000));

    helix::gcode::ScanResult scan;
    scan.objects = helix::gcode::collect_exclude_object_defines(
        "EXCLUDE_OBJECT_DEFINE NAME=Left CENTER=1,1\n"
        "EXCLUDE_OBJECT_DEFINE NAME=Right CENTER=9,9\n");
    d.view.get_prep_manager()->set_cached_scan_result(scan, "other.gcode");
    d.view.show("other.gcode", "", "PLA");
    OpenDetail::settle();

    CHECK(d.view.exclude_objects().get_defined_objects() ==
          std::vector<std::string>{"Left", "Right"});
}

// The viewer outlives the view on teardown (its tree is deleted on a later
// tick), so a parse finishing after cleanup() must not reach the view.
TEST_CASE_METHOD(LVGLUITestFixture, "A parse finishing after cleanup never reaches the view",
                 "[print_select][detail_view][pre_start_exclude]") {
    OpenDetail d(test_screen(), "exclude_object_test.gcode", kThreeParts);
    REQUIRE(d.view.get_widget() != nullptr);
    lv_obj_t* viewer = lv_obj_find_by_name(d.view.get_widget(), "detail_gcode_viewer");
    REQUIRE(viewer != nullptr);
    auto& queue = helix::ui::UpdateQueue::instance();
    queue.drain_until_empty();

    int loaded = 0;
    PrintSelectDetailViewTestAccess::begin_viewer_load(
        d.view, "assets/test_gcodes/exclude_object_test.gcode");
    d.view.run_when_loaded([&loaded]() { ++loaded; });

    // The parse's result is built and waiting in the queue, not yet delivered. The
    // worker runs at background priority, so a busy machine can hold it off for as
    // long as it likes: join it rather than wait a fixed time.
    helix::test_access::gcode_viewer_wait_for_build(viewer);
    REQUIRE_FALSE(helix::ui::UpdateQueueTestAccess::queue_empty(queue));
    REQUIRE(loaded == 0);

    d.view.cleanup();
    queue.drain_until_empty();
    // What was queued was the parse result: the viewer installed it.
    REQUIRE(helix::ui::gcode_viewer_has_content(viewer));
    CHECK(loaded == 0);
    CHECK_FALSE(d.view.is_gcode_loaded());
}

// The prep manager outlives cleanup(), and a scan it is still running can
// answer after it.
TEST_CASE_METHOD(LVGLUITestFixture, "A scan answering after cleanup never reaches the view",
                 "[print_select][detail_view][pre_start_exclude]") {
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
    REQUIRE(d.view.exclude_objects().get_defined_objects().size() == 3);
    d.view.cleanup();
    REQUIRE(d.view.exclude_objects().get_defined_objects().size() == 3);

    // With no printer connection the scan answers at once, with no result.
    d.view.get_prep_manager()->scan_file_for_operations("other.gcode", "", "");
    OpenDetail::settle();
    CHECK(d.view.exclude_objects().get_defined_objects().size() == 3);
}

// A tree deleted by anything but destroy_overlay_ui() must not leave queued
// observers or cleanup() reaching a freed viewer.
TEST_CASE_METHOD(LVGLUITestFixture, "cleanup after the tree is deleted forgets the dead viewer",
                 "[print_select][detail_view]") {
    CacheDirGuard guard;
    register_detail_callbacks();

    helix::ui::PrintSelectDetailView view;
    view.set_dependencies(nullptr, &get_printer_state());
    view.init_subjects();
    lv_obj_t* const root = view.create(test_screen());
    REQUIRE(root != nullptr);
    REQUIRE(PrintSelectDetailViewTestAccess::gcode_viewer(view) != nullptr);

    lv_obj_delete(root);
    CHECK(PrintSelectDetailViewTestAccess::gcode_viewer(view) == nullptr);
    helix::ui::UpdateQueue::instance().drain();

    view.cleanup();
}

// The detail view's own show() is the only path back after a tree deleted
// outside destroy_overlay_ui(): it must build a fresh tree, with exclude mode's
// side list and viewer gone along with the old one.
TEST_CASE_METHOD(LVGLUITestFixture, "show after the tree is deleted externally re-creates it",
                 "[print_select][detail_view][pre_start_exclude]") {
    ExcludeObjectHardware hw(true);
    OpenDetail d(test_screen(), "parts.gcode", kThreeParts);
    d.view.toggle_exclude_mode();
    OpenDetail::settle();
    process_lvgl(50);
    REQUIRE(d.view.is_exclude_mode_open());

    lv_obj_delete(d.view.get_widget());
    OpenDetail::settle();
    CHECK_FALSE(d.view.is_exclude_mode_open());

    d.view.show("parts.gcode", "", "PLA");
    OpenDetail::settle();
    lv_obj_t* const root = d.view.get_widget();
    REQUIRE(root != nullptr);
    CHECK(helix::test::widget_in_tree(root));
    CHECK(lv_obj_find_by_name(root, "print_button") != nullptr);
    CHECK(PrintSelectDetailViewTestAccess::gcode_viewer(d.view) != nullptr);
}

// Plugin actions (the more button)

#if HELIX_HAS_PLUGINS
namespace {

/// A host with one enabled plugin; `items` is its menu_items array body.
struct PluginMenuHost {
    helix::plugin::test::TempDir tmp;
    std::unique_ptr<helix::plugin::test::HostRig> rig;

    explicit PluginMenuHost(const std::string& items) {
        std::filesystem::create_directories(tmp.path / "file-plug");
        std::ofstream(tmp.path / "file-plug" / "manifest.json")
            << R"({"id":"file-plug","name":"File Plug","version":"1.0.0","menu_items":[)" << items
            << "]}";
        std::ofstream(tmp.path / "file-plug" / "main.lua") << R"(
            helix.ui.on("go", function(ctx)
                seen_source = ctx.source
                seen_path = tostring(ctx.path)
                seen_local = tostring(ctx.local_path)
                seen_time = tostring(ctx.estimated_time_s)
            end)
        )";
        rig = std::make_unique<helix::plugin::test::HostRig>(
            helix::plugin::test::enabled("file-plug", {}));
        rig->host->load_from(tmp.path.string());
    }

    std::string global(const char* name) {
        lua_State* L = rig->host->runtime("file-plug")->state();
        lua_getglobal(L, name);
        std::string s = lua_isnil(L, -1) ? "nil" : lua_tostring(L, -1);
        lua_pop(L, 1);
        return s;
    }
};

constexpr const char* kFileItem =
    R"({"id":"go","menu":"print_file","label":"Do the thing","handler":"go"})";

struct ShownDetail {
    CacheDirGuard cache;
    helix::ui::PrintSelectDetailView view;

    ShownDetail(lv_obj_t* screen, const std::string& local_path = "") {
        register_xml_callbacks({
            {"on_print_select_detail_backdrop", detail_noop_cb},
            {"on_print_select_print_button", detail_noop_cb},
            {"on_print_select_delete_button", detail_noop_cb},
            {"on_print_select_more_button", detail_noop_cb},
            {"on_print_detail_back_clicked", detail_noop_cb},
            {"on_toggle_sliced_colors", detail_noop_cb},
            {"on_print_select_detail_objects", detail_noop_cb},
        });
        view.set_dependencies(nullptr, &get_printer_state());
        view.init_subjects();
        REQUIRE(view.create(screen) != nullptr);
        view.show("benchy.gcode", "boats", "PLA", {}, {}, 0, 0, 0, local_path);
        helix::ui::UpdateQueue::instance().drain();
    }
    ~ShownDetail() {
        view.hide();
        helix::ui::UpdateQueue::instance().drain();
        lv_timer_handler();
    }
    lv_obj_t* find(const char* name) {
        return lv_obj_find_by_name(lv_obj_get_screen(view.get_widget()), name);
    }
};

bool hidden(lv_obj_t* obj) {
    return obj == nullptr || lv_obj_is_hidden(obj);
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "A plugin print_file item, and only one, adds the more button",
                 "[print_select][detail_view][plugin_menu]") {
    SECTION("no plugin item leaves the print row unchanged") {
        ShownDetail d(test_screen());
        process_lvgl(20);
        CHECK(hidden(d.find("more_button")));
        CHECK_FALSE(hidden(ui_button_get_label(d.find("print_button"))));
        CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "print_detail_has_plugin_items")) ==
              0);
    }
    SECTION("an item adds the more button and drops the print label") {
        PluginMenuHost host(kFileItem);
        ShownDetail d(test_screen());
        process_lvgl(20);
        CHECK_FALSE(hidden(d.find("more_button")));
        CHECK(hidden(ui_button_get_label(d.find("print_button"))));
    }
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "The more button passes a printer file's path, a USB file's none",
                 "[print_select][detail_view][plugin_menu]") {
    struct Row {
        const char* local_path; // "": a printer file
        const char* source;
        const char* path;
        const char* local;
    };
    const Row row =
        GENERATE(Row{"/media/usb0/benchy.gcode", "usb", "nil", "/media/usb0/benchy.gcode"},
                 Row{"", "printer", "boats/benchy.gcode", "nil"});
    CAPTURE(row.source);
    PluginMenuHost host(kFileItem);
    ShownDetail d(test_screen(), row.local_path);
    process_lvgl(20);
    d.view.show_plugin_actions();
    lv_obj_t* label = d.find("item_label");
    REQUIRE(label);
    CHECK(std::string(lv_label_get_text(label)) == "Do the thing");
    lv_obj_send_event(lv_obj_get_parent(lv_obj_get_parent(label)), LV_EVENT_CLICKED, nullptr);
    CHECK(host.global("seen_source") == row.source);
    CHECK(host.global("seen_path") == row.path);
    CHECK(host.global("seen_local") == row.local);
    // Metadata had not arrived: absent, never 0.
    CHECK(host.global("seen_time") == "nil");
    process_lvgl(20);
}
#endif // HELIX_HAS_PLUGINS
