// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_offset_cal_panel_rows.cpp
 * @brief The tool offset panel's rows, built by the XML <repeat>.
 *
 * The row count, the per-row subject names and the two bind_style_if
 * conditions are only exercised once the widget tree exists, so these build the
 * panel the way the overlay entry point does rather than driving the subjects
 * alone.
 */

#include "ui_modal.h"
#include "ui_panel_calibration_tool_offset.h"

#include "../lvgl_ui_test_fixture.h"
#include "../toolchanger_panel_fixture.h"
#include "../ui_test_utils.h"
#include "ams_state.h"
#include "core/update_queue.h"
#include "display_awake_hold.h"
#include "display_numbering.h"
#include "test_helpers/emergency_stop_test_access.h"
#include "test_helpers/registered_backend.h"
#include "test_helpers/tool_topologies.h"
#include "test_helpers/toolchanger_test_helper.h"
#include "tool_offset_calibration.h"
#include "tool_state.h"

#include <algorithm>
#include <cctype>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

namespace {

/// LVGLUITestFixture, not LVGLTestFixture: lv_xml_create must be able to build
/// the panel's component tree.
struct ToolCalRowsFixture : helix::test::ToolchangerPanelFixture<LVGLUITestFixture> {
    /// Every label under @p root, in tree order.
    static void collect_labels(lv_obj_t* root, std::vector<std::string>& out) {
        for (uint32_t i = 0; i < lv_obj_get_child_count(root); ++i) {
            lv_obj_t* child = lv_obj_get_child(root, i);
            if (lv_obj_check_type(child, &lv_label_class)) {
                out.emplace_back(lv_label_get_text(child));
            }
            collect_labels(child, out);
        }
    }
};

/// A Creator 5 on Z-Mod (zmod_color with the carriage's dock and grab
/// buttons) with its CALIBRATE_EXTRUDERS prompt macro, or OpenCreator's
/// C5_CALIBRATE_OFFSETS wizard on an AFC toolchanger in its place.
helix::PrinterDiscovery creator5(bool opencreator) {
    nlohmann::json objects = nlohmann::json::array(
        {"gcode_move", "toolhead", "extruder", "extruder1", "extruder2", "extruder3"});
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    if (opencreator) {
        for (const char* o : {"creator5_toolchanger", "AFC", "AFC_Toolchanger Tools",
                              "gcode_macro C5_CALIBRATE_OFFSETS"}) {
            objects.push_back(o);
        }
    } else {
        for (const char* o : {"zmod", "zmod_color", "gcode_macro CALIBRATE_EXTRUDERS"}) {
            objects.push_back(o);
        }
    }
    helix::PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

bool sent(const std::vector<std::string>& history, const std::string& gcode) {
    return std::find(history.begin(), history.end(), gcode) != history.end();
}

void click(lv_obj_t* dialog, const char* name) {
    lv_obj_t* obj = lv_obj_find_by_name(dialog, name);
    REQUIRE(obj != nullptr);
    lv_obj_send_event(obj, LV_EVENT_CLICKED, nullptr);
}

/// The alert message's lines.
std::vector<std::string> alert_rows(const std::string& text) {
    std::vector<std::string> rows;
    size_t start = 0;
    for (size_t nl = text.find('\n'); nl != std::string::npos; nl = text.find('\n', start)) {
        rows.push_back(text.substr(start, nl - start));
        start = nl + 1;
    }
    rows.push_back(text.substr(start));
    return rows;
}

/// The parenthesized mark at the end of a head row, or empty.
std::string row_mark(const std::string& row) {
    const size_t open = row.rfind('(');
    return open == std::string::npos ? std::string{} : row.substr(open);
}

} // namespace

TEST_CASE_METHOD(ToolCalRowsFixture,
                 "tool offset entry: Z-Mod asks which heads, then sends only those",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    helix::AmsState::instance().init_subjects(true);
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(4);
    get_printer_state().set_hardware(creator5(/*opencreator=*/false));
    helix::ui::UpdateQueue::instance().drain();
    client->clear_gcode_script_history();

    helix::ui::open_tool_offset_cal_panel(lv_screen_active());
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    // Nothing is sent until the user confirms the heads.
    CHECK(client->gcode_script_history().empty());
    for (int head = 0; head < 4; ++head) {
        CAPTURE(head);
        lv_obj_t* row = lv_obj_find_by_name(dialog, ("item_" + std::to_string(head)).c_str());
        REQUIRE(row != nullptr);
        lv_obj_t* check = lv_obj_find_by_name(row, "check");
        REQUIRE(check != nullptr);
        CHECK(lv_obj_has_state(check, LV_STATE_CHECKED));
    }
    CHECK(lv_obj_find_by_name(dialog, "item_all") != nullptr);

    click(dialog, "item_1");
    click(dialog, "item_3");
    click(dialog, "btn_primary");
    process_lvgl(200);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(sent(client->gcode_script_history(), "CALIBRATE_EXTRUDERS T0=1 T1=0 T2=1 T3=0"));
}

TEST_CASE_METHOD(ToolCalRowsFixture,
                 "tool offset entry: Z-Mod with no heads known yet sends the bare macro",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    // A backend still discovering its tools has no heads to offer: an empty
    // picker could never start the run, so every head is measured.
    helix::AmsState::instance().init_subjects(true);
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(0);
    get_printer_state().set_hardware(creator5(/*opencreator=*/false));
    helix::ui::UpdateQueue::instance().drain();
    client->clear_gcode_script_history();

    helix::ui::open_tool_offset_cal_panel(lv_screen_active());
    process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(Modal::get_top() == nullptr);
    CHECK(sent(client->gcode_script_history(), "CALIBRATE_EXTRUDERS"));
}

TEST_CASE_METHOD(ToolCalRowsFixture,
                 "tool offset entry: OpenCreator's wizard is sent at once, with no head picker",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    helix::AmsState::instance().init_subjects(true);
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(4);
    get_printer_state().set_hardware(creator5(/*opencreator=*/true));
    helix::ui::UpdateQueue::instance().drain();
    client->clear_gcode_script_history();

    helix::ui::open_tool_offset_cal_panel(lv_screen_active());
    process_lvgl(50);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(Modal::get_top() == nullptr);
    CHECK(sent(client->gcode_script_history(), "C5_CALIBRATE_OFFSETS"));
}

TEST_CASE_METHOD(ToolCalRowsFixture, "tool offset panel: the repeat builds one row per tool",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    helix::ui::ToolOffsetCalibrationPanel panel;
    panel.init_subjects();
    lv_obj_t* root = panel.create(lv_screen_active());
    REQUIRE(root != nullptr);
    helix::ui::UpdateQueue::instance().drain();

    // One row per tool the printer has - no fixed cap, the pools grew to fit.
    CHECK(lv_subject_get_int(panel.get_tool_count_subject()) == 4);
    for (int i = 0; i < 4; ++i) {
        CAPTURE(i);
        CHECK(lv_obj_find_by_name(root, ("tool_cal_row_" + std::to_string(i)).c_str()) != nullptr);
    }
    CHECK(lv_obj_find_by_name(root, "tool_cal_row_4") == nullptr);
    // Each row is badged as the head it is, counted as the switcher counts it:
    // a tool changer's tools are its heads.
    std::vector<std::string> labels;
    collect_labels(lv_obj_find_by_name(root, "tool_cal_row_2"), labels);
    REQUIRE_FALSE(labels.empty());
    CHECK(labels.front() ==
          helix::ui::active_head_label_for_tool(2, helix::ui::ToolLabelForm::Short));

    panel.cleanup();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolCalRowsFixture, "tool offset panel: a row shows its tool's offsets",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    // The per-row subjects are pool slots resolved by name from the <repeat>'s
    // ${i}; a slot the pool never registered leaves the label empty.
    helix::ToolState& ts = helix::ToolState::instance();
    ts.set_tool_offset_local(1, helix::Axis::X, -120);
    ts.set_tool_offset_local(1, helix::Axis::Y, 45);

    helix::ui::ToolOffsetCalibrationPanel panel;
    panel.init_subjects();
    lv_obj_t* root = panel.create(lv_screen_active());
    REQUIRE(root != nullptr);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* values = lv_obj_find_by_name(root, "tool_cal_values_1");
    REQUIRE(values != nullptr);
    std::vector<std::string> labels;
    collect_labels(values, labels);
    // X, its value, Y, its value, Z, its value.
    REQUIRE(labels.size() == 6);
    CHECK(labels[0] == "X");
    CHECK(labels[1] == "-0.120");
    CHECK(labels[2] == "Y");
    CHECK(labels[3] == "+0.045");
    CHECK(labels[4] == "Z");

    panel.cleanup();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolCalRowsFixture, "tool offset panel: the mounted tool's row is highlighted",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    // Both bind_style_if conds read tool_cal_active AND active_tool, so only a
    // run in flight highlights, and only the mounted tool's row.
    helix::ui::ToolOffsetCalibrationPanel panel;
    panel.init_subjects();
    lv_obj_t* root = panel.create(lv_screen_active());
    REQUIRE(root != nullptr);
    helix::ui::UpdateQueue::instance().drain();

    lv_obj_t* row1 = lv_obj_find_by_name(root, "tool_cal_row_1");
    lv_obj_t* row2 = lv_obj_find_by_name(root, "tool_cal_row_2");
    REQUIRE(row1 != nullptr);
    REQUIRE(row2 != nullptr);

    lv_subject_set_int(helix::ToolState::instance().get_active_tool_subject(), 2);
    helix::ui::UpdateQueue::instance().drain();

    // Idle: no row is highlighted, whichever tool is mounted.
    CHECK(lv_obj_get_style_border_width(row2, LV_PART_MAIN) == 1);

    panel.begin_run();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_obj_get_style_border_width(row2, LV_PART_MAIN) == 2);
    CHECK(lv_obj_get_style_border_width(row1, LV_PART_MAIN) == 1);

    REQUIRE(panel.abort_in_progress_calibration());
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_obj_get_style_border_width(row2, LV_PART_MAIN) == 1);

    panel.cleanup();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolCalRowsFixture, "tool offset panel: the rows stop following a destroyed UI",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    // on_ui_destroyed() reclaims the pools, unregistering every tool_cal_*_<i>
    // subject. Re-growing them for a <repeat> that no longer exists would
    // publish a count nothing can build and leave the next create() to bind
    // rows to subjects the pool never re-registered.
    helix::ui::ToolOffsetCalibrationPanel panel;
    panel.init_subjects();
    REQUIRE(panel.create(lv_screen_active()) != nullptr);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(lv_subject_get_int(panel.get_tool_count_subject()) == 4);

    panel.on_ui_destroyed();
    CHECK(lv_subject_get_int(panel.get_tool_count_subject()) == 0);

    panel.on_activate();
    helix::ui::UpdateQueue::instance().drain();
    CHECK(lv_subject_get_int(panel.get_tool_count_subject()) == 0);

    panel.cleanup();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolCalRowsFixture,
                 "tool offset panel: a lane rig gets one row per head, with its head's offsets",
                 "[ui_integration][tool_offset_cal][head-identity]") {
    // LB6LEZ44: twelve lanes on six heads; tool T2's offsets are extruder2's.
    helix::ToolState& ts = helix::ToolState::instance();
    ts.init_tools(helix::test::make_lb6lez44_discovery());
    ts.set_ams_topology(helix::test::make_lb6lez44_topology());
    helix::ui::UpdateQueue::instance().drain();
    ts.set_tool_offset_local(2, helix::Axis::X, 250);

    helix::ui::ToolOffsetCalibrationPanel panel;
    panel.init_subjects();
    lv_obj_t* root = panel.create(lv_screen_active());
    REQUIRE(root != nullptr);
    helix::ui::UpdateQueue::instance().drain();

    CHECK(lv_subject_get_int(panel.get_tool_count_subject()) == 6);
    std::vector<std::string> labels;
    collect_labels(lv_obj_find_by_name(root, "tool_cal_row_2"), labels);
    REQUIRE(labels.size() == 7);
    CHECK(labels[0] == "3"); // the head, never the lane's "T0"
    CHECK(labels[2] == "+0.250");
    // extruder5 has no printer tool, so nothing to show.
    labels.clear();
    collect_labels(lv_obj_find_by_name(root, "tool_cal_values_5"), labels);
    REQUIRE(labels.size() == 6);
    CHECK(labels[1] == "--");

    panel.cleanup();
    ts.clear_ams_topology();
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(ToolCalRowsFixture,
                 "tool offset entry: a finished Z-Mod run shows every head's offset in one alert",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    namespace cal = helix::tool_offset_calibration;
    helix::AmsState::instance().init_subjects(true);
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(4);
    get_printer_state().set_hardware(creator5(/*opencreator=*/false));
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::init_tool_offset_row_handler();
    cal::end_progress_run();

    for (const char* line :
         {"// [CALIB] TS: ...", "// [CALIB] TS: X=27.4480 Y=213.5984 Z=-1.5990",
          "// [CALIB] T0: X=14.816852 Y=213.866394 Z=1.751736",
          "// [CALIB] T1: Skipped (parameter T1=0)",
          "// [CALIB] T2: X=14.928038 Y=213.516876 Z=1.562153",
          "// [CALIB] T3: X=15.059766 Y=213.420853 Z=1.753472", "// Calibration complete.",
          "// T0: X=14.816852 Y=213.866394 Z=1.751736",
          "// T1: X=14.890363 Y=213.422256 Z=1.594444",
          "// T2: X=14.928038 Y=213.516876 Z=1.562153"}) {
        cal::report_progress_line(line);
    }
    process_lvgl(50);
    // The summary is still arriving: no alert yet.
    CHECK(Modal::get_top() == nullptr);

    cal::report_progress_line("// T3: X=15.059766 Y=213.420853 Z=1.753472");
    process_lvgl(50);
    lv_obj_t* dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    lv_obj_t* message = lv_obj_find_by_name(dialog, "dialog_message");
    REQUIRE(message != nullptr);
    const std::string text = lv_label_get_text(message);
    // One line per head after the plate reminder, each head named as every
    // other head surface names it.
    CHECK(std::count(text.begin(), text.end(), '\n') == 4);
    const std::string head_name =
        helix::ui::active_head_name_label(helix::ToolState::instance().head_identity_for_tool(1));
    REQUIRE_FALSE(head_name.empty());
    CHECK(text.find("\n" + head_name + ":") != std::string::npos);

    // The reference head and the head left out carry a mark after their
    // numbers; the measured heads end on their Z.
    const auto rows = alert_rows(text);
    REQUIRE(rows.size() == 5);
    CHECK(rows[1].back() == ')'); // head 0, the reference
    CHECK(rows[2].back() == ')'); // head 1, skipped
    CHECK(std::isdigit(static_cast<unsigned char>(rows[3].back())));
    CHECK(std::isdigit(static_cast<unsigned char>(rows[4].back())));
    // The two marks say different things.
    const std::string reference_mark = row_mark(rows[1]);
    const std::string skipped_mark = row_mark(rows[2]);
    CHECK(reference_mark != skipped_mark);
    Modal::hide(dialog);
    process_lvgl(50);

    // A run that leaves the reference head out says both things about it.
    for (const char* line :
         {"// [CALIB] TS: ...", "// [CALIB] T0: Skipped (parameter T0=0)",
          "// [CALIB] T1: X=14.890363 Y=213.422256 Z=1.594444", "// Calibration complete.",
          "// T0: X=14.816852 Y=213.866394 Z=1.751736",
          "// T1: X=14.890363 Y=213.422256 Z=1.594444",
          "// T2: X=14.928038 Y=213.516876 Z=1.562153",
          "// T3: X=15.059766 Y=213.420853 Z=1.753472"}) {
        cal::report_progress_line(line);
    }
    process_lvgl(50);
    dialog = Modal::get_top();
    REQUIRE(dialog != nullptr);
    message = lv_obj_find_by_name(dialog, "dialog_message");
    REQUIRE(message != nullptr);
    const auto both_rows = alert_rows(lv_label_get_text(message));
    REQUIRE(both_rows.size() == 5);
    const std::string both_mark = row_mark(both_rows[1]);
    CHECK_FALSE(both_mark.empty());
    CHECK(both_mark != reference_mark);
    CHECK(both_mark != skipped_mark);

    cal::set_progress_sink(nullptr);
    Modal::hide(dialog);
    process_lvgl(50);
}

TEST_CASE_METHOD(ToolCalRowsFixture,
                 "tool offset entry: the results alert stands in for the completion toast",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    namespace cal = helix::tool_offset_calibration;
    helix::AmsState::instance().init_subjects(true);
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(4);
    get_printer_state().set_hardware(creator5(/*opencreator=*/false));
    helix::ui::UpdateQueue::instance().drain();
    helix::ui::init_tool_offset_row_handler();
    int successes = 0;
    helix::ui::set_test_notification_success_hook(
        [&successes](const std::string&) { ++successes; });
    struct Unhook {
        ~Unhook() {
            helix::ui::set_test_notification_success_hook(nullptr);
            cal::set_progress_sink(nullptr);
            cal::end_progress_run();
        }
    } unhook;
    const auto run = [] {
        cal::end_progress_run();
        for (const char* line :
             {"// [CALIB] TS: ...", "// [CALIB] T0: X=1.000000 Y=2.000000 Z=3.000000",
              "// Calibration complete."}) {
            cal::report_progress_line(line);
        }
    };

    // A completion still waiting out its grace from an earlier run.
    run();
    cal::report_progress_line("// T0: X=1.000000 Y=2.000000 Z=3.000000");
    cal::end_progress_run();

    SECTION("a run whose summary arrives shows the alert and no toast") {
        run();
        for (int t = 0; t < 4; ++t) {
            cal::report_progress_line("// T" + std::to_string(t) +
                                      ": X=1.000000 Y=2.000000 Z=3.000000");
        }
        process_lvgl(3000);
        lv_obj_t* dialog = Modal::get_top();
        REQUIRE(dialog != nullptr);
        CHECK(successes == 0);
        Modal::hide(dialog);
        process_lvgl(50);
    }

    SECTION("a run with no summary still says it finished") {
        run();
        process_lvgl(3000);
        CHECK(Modal::get_top() == nullptr);
        CHECK(successes == 2);
    }
}

namespace {

/// The run's machine hold: the E-stop's count and the display's keep-awake.
struct RunHoldProbe {
    static int busy() {
        return EmergencyStopOverlayTestAccess::machine_busy_count(EmergencyStopOverlay::instance());
    }
    static bool awake() {
        return helix::display_awake_hold().is_held();
    }
    static void idle_timeout(const char* state) {
        get_printer_state().update_from_status({{"idle_timeout", {{"state", state}}}});
    }
    static void settle() {
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
    /// A completion's toast waits out a 2 s grace on an LVGL timer, which no
    /// fixture removes: it fires inside this case, not in whichever runs next.
    static void outlast_completion_grace() {
        UITest::advance_ms(3000);
    }
};

} // namespace

TEST_CASE_METHOD(ToolCalRowsFixture,
                 "tool offset entry: a Z-Mod run holds the E-stop and the screen until it ends",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    namespace cal = helix::tool_offset_calibration;
    using P = RunHoldProbe;
    helix::AmsState::instance().init_subjects(true);
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(4);
    get_printer_state().set_hardware(creator5(/*opencreator=*/false));
    P::settle();
    helix::ui::init_tool_offset_row_handler();
    struct Unhook {
        ~Unhook() {
            cal::end_progress_run();
            cal::set_progress_sink(nullptr);
            RunHoldProbe::idle_timeout("Ready");
            RunHoldProbe::settle();
            RunHoldProbe::outlast_completion_grace();
        }
    } unhook;
    cal::end_progress_run();
    P::settle();
    REQUIRE(P::busy() == 0);
    REQUIRE_FALSE(P::awake());

    // The macro runs for minutes with Klipper busy before and between its steps.
    P::idle_timeout("Printing");
    cal::report_progress_line("// [CALIB] TS: ...");
    P::settle();
    CHECK(P::busy() == 1);
    CHECK(P::awake());

    // Every later step keeps the one hold.
    cal::report_progress_line("// [CALIB] TS: X=27.4480 Y=213.5984 Z=-1.5990");
    cal::report_progress_line("// [CALIB] T0: ...");
    P::settle();
    CHECK(P::busy() == 1);

    SECTION("its completion ends it") {
        cal::report_progress_line("// [CALIB] T0: X=14.816852 Y=213.866394 Z=1.751736");
        cal::report_progress_line("// Calibration complete.");
        P::settle();
    }
    SECTION("the printer going idle without a completion ends it") {
        P::idle_timeout("Ready");
        P::settle();
    }
    SECTION("the run being given up ends it") {
        cal::end_progress_run();
        P::settle();
    }
    SECTION("a run silent past the parser's limit ends it") {
        lv_timer_t* backstop = helix::ui::prompt_run_backstop_for_test();
        REQUIRE(backstop != nullptr);
        lv_timer_ready(backstop);
        process_lvgl(50);
        P::settle();
    }
    CHECK(P::busy() == 0);
    CHECK_FALSE(P::awake());
}

TEST_CASE_METHOD(ToolCalRowsFixture,
                 "tool offset entry: a Z-Mod run's hold waits for Klipper to report it busy",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    namespace cal = helix::tool_offset_calibration;
    using P = RunHoldProbe;
    helix::AmsState::instance().init_subjects(true);
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(4);
    get_printer_state().set_hardware(creator5(/*opencreator=*/false));
    P::settle();
    helix::ui::init_tool_offset_row_handler();
    struct Unhook {
        ~Unhook() {
            cal::end_progress_run();
            cal::set_progress_sink(nullptr);
            RunHoldProbe::idle_timeout("Ready");
            RunHoldProbe::settle();
            RunHoldProbe::outlast_completion_grace();
        }
    } unhook;
    cal::end_progress_run();
    P::idle_timeout("Ready");
    P::settle();

    // A step that lands before idle_timeout's "Printing" frame is a run all the
    // same: the idle reading it starts from is no end.
    cal::report_progress_line("// [CALIB] TS: ...");
    P::settle();
    CHECK(P::awake());

    P::idle_timeout("Printing");
    P::settle();
    CHECK(P::awake());
    P::idle_timeout("Ready");
    P::settle();
    CHECK_FALSE(P::awake());
}

TEST_CASE_METHOD(ToolCalRowsFixture, "tool offset entry: each Z-Mod run takes the hold afresh",
                 "[ui_integration][toolchanger][tool_offset_cal]") {
    namespace cal = helix::tool_offset_calibration;
    using P = RunHoldProbe;
    helix::AmsState::instance().init_subjects(true);
    helix::test::RegisteredBackend<helix::test::ToolChangerHelper> tc(4);
    get_printer_state().set_hardware(creator5(/*opencreator=*/false));
    P::settle();
    helix::ui::init_tool_offset_row_handler();
    struct Unhook {
        ~Unhook() {
            cal::end_progress_run();
            cal::set_progress_sink(nullptr);
            RunHoldProbe::idle_timeout("Ready");
            RunHoldProbe::settle();
            RunHoldProbe::outlast_completion_grace();
        }
    } unhook;
    cal::end_progress_run();
    P::settle();

    const auto run_to = [](const char* end) {
        P::idle_timeout("Printing");
        cal::report_progress_line("// [CALIB] TS: ...");
        P::settle();
        CHECK(P::busy() == 1);
        CHECK(P::awake());
        cal::report_progress_line(end);
        P::settle();
    };

    // The first run ends on Klipper going idle, the second on its completion.
    run_to("// [CALIB] T0: X=14.816852 Y=213.866394 Z=1.751736");
    P::idle_timeout("Ready");
    P::settle();
    REQUIRE_FALSE(P::awake());

    run_to("// Calibration complete.");
    CHECK(P::busy() == 0);
    CHECK_FALSE(P::awake());
}
