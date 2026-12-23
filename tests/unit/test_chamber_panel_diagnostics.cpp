// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// The chamber heater's card in the temp graph overlay: what each backend state shows, that it
// fits its column at every breakpoint, and that its switch and buttons reach
// TemperatureController.

#include "../test_fixtures.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/scoped_geometry.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "app_globals.h"
#include "chamber_heater_backend.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "lvgl/src/widgets/label/lv_label_private.h" // lv_label_t::dot_begin: the ellipsization signal
#include "moonraker_api.h"
#include "moonraker_client_mock.h"
#include "panel_widget_manager.h"
#include "printer_state.h"
#include "printer_temperature_state.h"
#include "temperature_controller.h"
#include "temperature_service.h"
#include "theme_manager.h"

#include <algorithm>
#include <cstring>
#include <lvgl.h>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::test::ScopedGeometry;

using helix::PrinterTemperatureState;
using helix::TemperatureController;

namespace {

/// Set an int subject in the XML registry: the name the overlay binds, which
/// may be this fixture's registration or a prior test's; either way it is the
/// live subject the overlay's bindings observe.
lv_subject_t* set_xml_int(const char* name, int value) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    if (subject == nullptr) {
        FAIL("subject not registered: " << name);
    }
    lv_subject_set_int(subject, value);
    return subject;
}

lv_subject_t* set_xml_string(const char* name, const char* value) {
    lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
    if (subject == nullptr) {
        FAIL("subject not registered: " << name);
    }
    lv_subject_set_string(subject, value);
    return subject;
}

bool hidden(lv_obj_t* obj) {
    return obj == nullptr || lv_obj_is_hidden(obj);
}

/// Absolute right edge in display coordinates, so a widget nested any depth
/// inside the card compares against the card itself rather than against its
/// own parent's content area.
int32_t abs_x2(lv_obj_t* obj) {
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    return coords.x2;
}

/// Absolute bottom edge. lv_obj_get_y() reads the STYLE position, which is 0
/// for flex-placed children: the flex offset lives only in the computed
/// coords, so a y+h<=height comparison against the parent never sees a
/// flex overflow.
int32_t abs_y2(lv_obj_t* obj) {
    lv_area_t coords;
    lv_obj_get_coords(obj, &coords);
    return coords.y2;
}

/// The widest data the chamber card renders: 2-digit current and target
/// ("37.7 / 60°C"), heating glyph with "100%", element at "106.2°C", fan at
/// "100%", fault banner carrying its reason, External marker shown.
void set_worst_case_chamber_data() {
    set_xml_int("chamber_temp", 377);
    set_xml_int("chamber_effective_target", 600);
    set_xml_int("chamber_status_state", 1);
    set_xml_string("chamber_status", "100%");
    set_xml_int("chamber_heater_externally_controlled", 1);
    set_xml_int("chamber_heater_fault", 1);
    set_xml_int("chamber_heater_inhibited", 0);
    set_xml_int("chamber_heater_offline", 0);
    set_xml_string("chamber_heater_fault_reason_text", lv_tr("Heater over-temperature"));
    set_xml_string("chamber_heater_element_temp_text", "106.2°C");
    set_xml_string("chamber_filter_fan_percent_text", "100%");
    set_xml_int("chamber_filter_fan_device_driven", 0);
}

/// Single-line natural width of a label's current text in the label's own
/// font, for labels that clip rather than ellipsize.
int32_t label_text_width(lv_obj_t* label) {
    const lv_font_t* font = lv_obj_get_style_text_font(label, LV_PART_MAIN);
    const int32_t letter_space = lv_obj_get_style_text_letter_space(label, LV_PART_MAIN);
    lv_point_t text_size{};
    lv_text_get_size(&text_size, lv_label_get_text(label), font, letter_space, 0, LV_COORD_MAX,
                     LV_TEXT_FLAG_NONE);
    return text_size.x;
}

/// lv_label's "unset" marker for dot_begin (LV_LABEL_DOT_BEGIN_INV lives in
/// lv_label.c, unreached from here).
constexpr uint32_t kLabelDotBeginNone = 0xFFFFFFFF;

/// Every visible label in the subtree must render its whole text. Dots-mode
/// labels rewrite their own text in place when they ellipsize
/// (lv_label_set_dots), so lv_label_get_text() returns the SHORTENED string
/// and a width comparison against it is self-referential: it measures the
/// ellipsized text against the width that produced it. dot_begin is the
/// engine's own record of whether that rewrite ever fired, and is the only
/// honest signal. Clip-mode labels have no such marker, so they keep the
/// width comparison. The fault banner's reason label is the one designed
/// ellipsis (vendor reasons of unbounded length share a row with the Reset
/// action), so its subtree is skipped by name. Hidden subtrees are skipped
/// too: they take no layout, so their widths are stale.
void check_no_label_truncated_in(lv_obj_t* root, helix::test::SampleChecks& samples,
                                 std::size_t& expected) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); ++i) {
        lv_obj_t* child = lv_obj_get_child(root, i);
        const char* child_name = lv_obj_get_name(child);
        if (child_name != nullptr && strcmp(child_name, "fault_banner") == 0)
            continue;
        if (lv_obj_is_hidden(child))
            continue;
        check_no_label_truncated_in(child, samples, expected);
        if (lv_obj_check_type(child, &lv_label_class)) {
            const lv_label_long_mode_t mode = lv_label_get_long_mode(child);
            if (mode == LV_LABEL_LONG_MODE_DOTS) {
                const lv_label_t* label = (const lv_label_t*)child;
                ++expected;
                SAMPLE_CHECK(samples, label->dot_begin == kLabelDotBeginNone,
                             std::string(child_name ? child_name : "(unnamed)"));
            } else if (mode == LV_LABEL_LONG_MODE_CLIP) {
                const int32_t content_width = lv_obj_get_width(child) -
                                              lv_obj_get_style_pad_left(child, LV_PART_MAIN) -
                                              lv_obj_get_style_pad_right(child, LV_PART_MAIN);
                ++expected;
                SAMPLE_CHECK(samples, label_text_width(child) <= content_width,
                             std::string(child_name ? child_name : "(unnamed)"));
            }
        }
    }
}

void check_no_label_truncated(lv_obj_t* root) {
    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    check_no_label_truncated_in(root, samples, expected);
    samples.done(expected);
}

/// Every visible widget in the card must end inside the card's content area.
/// A row whose natural width exceeds the column (a third text beside the
/// readout and the status) overflows instead of shrinking: LVGL keeps the
/// children's sizes and lets the last ones run past the edge, which no
/// truncation check sees because the labels themselves never ellipsize.
/// Hidden subtrees are skipped: they take no layout, so their coordinates
/// are stale.
void check_no_descendant_past_card_content_in(lv_obj_t* node, int32_t content_right,
                                              helix::test::SampleChecks& samples,
                                              std::size_t& expected) {
    for (uint32_t i = 0; i < lv_obj_get_child_count(node); ++i) {
        lv_obj_t* child = lv_obj_get_child(node, i);
        if (lv_obj_is_hidden(child))
            continue;
        check_no_descendant_past_card_content_in(child, content_right, samples, expected);
        const char* name = lv_obj_get_name(child);
        ++expected;
        SAMPLE_CHECK(samples, abs_x2(child) <= content_right,
                     std::string(name ? name : "(unnamed)"));
    }
}

void check_no_descendant_past_card_content(lv_obj_t* node, int32_t content_right) {
    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    check_no_descendant_past_card_content_in(node, content_right, samples, expected);
    samples.done(expected);
}

/// Nominal faulted dragonbreath frame (same shape as
/// test_chamber_diagnostics_subjects.cpp): latched fault, PTC element at
/// 106.2°C, filter fan purging at 100%, pin on.
nlohmann::json faulted_dragonbreath_status() {
    return nlohmann::json::parse(R"({
      "heater_generic dragonbreath": {"temperature": 25.5, "target": 30.0},
      "dragonbreath": {"fault": true, "inhibited": false, "fault_reason": "ptc_overtemp",
        "ptc_temp": 106.2, "fan_percent": 100, "fan_reason": "purge",
        "mode": "off", "source": "device", "lease_owned": false},
      "output_pin dragonbreath_filter": {"value": 1.0}})");
}

/// Builds the real temp_graph_overlay.xml with its component dependencies,
/// in the same shape production's xml_registration.cpp uses. temp_graph_mode
/// is a TempGraphOverlay-owned subject in production; the fixture publishes a
/// stand-in (xml_stand_in_subject.h) when no overlay does.
class ChamberOverlayFixture : public XMLTestFixture {
  public:
    ChamberOverlayFixture() : XMLTestFixture() {
        // Chamber mode BEFORE build: the chamber strip's hidden bind and the
        // graph column's width bind both observe it, and the orientation
        // branch is structural, evaluated at view creation.
        mode_subject_ = helix::test::xml_stand_in("temp_graph_mode", 3);
        // A prior test case may have left another mode on the shared static
        // subject: chamber is the default for every section here.
        lv_subject_set_int(mode_subject_, 3);

        // TemperatureService owns the heater duty/status-state subjects in
        // production; this fixture never runs it, so the card's heater_status
        // bindings need static stand-ins (registered BEFORE the overlay is
        // built, the same stand-in discipline as temp_graph_mode above).
        helix::test::xml_stand_in("chamber_status", "");
        helix::test::xml_stand_in("chamber_status_state", 0);

        REQUIRE(register_component("components/nozzle_icon"));
        REQUIRE(register_component("components/heater_icon"));
        REQUIRE(register_component("components/chamber_fault_banner"));
        REQUIRE(register_component("components/chamber_dryer_row"));
        REQUIRE(register_component("header_bar"));
        REQUIRE(register_component("overlay_panel"));
        // The card's two diagnostics callbacks must exist before the overlay's
        // XML resolves them: same registration TemperatureService performs.
        lv_xml_register_event_cb(nullptr, "on_chamber_fault_reset_clicked",
                                 TemperatureService::on_chamber_fault_reset_clicked);
        lv_xml_register_event_cb(nullptr, "on_chamber_retry_target_clicked",
                                 TemperatureService::on_chamber_retry_target_clicked);
        lv_xml_register_event_cb(nullptr, "on_chamber_filter_fan_clicked",
                                 TemperatureService::on_chamber_filter_fan_clicked);
        lv_xml_register_event_cb(nullptr, "on_chamber_dryer_start_clicked",
                                 TemperatureService::on_chamber_dryer_start_clicked);
        lv_xml_register_event_cb(nullptr, "on_chamber_dryer_stop_clicked",
                                 TemperatureService::on_chamber_dryer_stop_clicked);
        // The overlay's own callbacks (no-ops here; production registers the
        // TempGraphOverlay handlers in xml_registration.cpp).
        lv_xml_register_event_cb(nullptr, "on_temp_graph_preset_clicked", xml_test_noop_event_cb);
        lv_xml_register_event_cb(nullptr, "on_temp_graph_custom_clicked", xml_test_noop_event_cb);
        REQUIRE(register_component("temp_graph_overlay"));
    }

    /// Creates the overlay at the display's CURRENT geometry. Call after any
    /// ScopedGeometry so the structural orientation branch evaluates against
    /// the resized screen. Capability gates default to 0 (surfaces not
    /// built); raise them before the build so the bind-hidden block shows:
    /// the hidden-when-off cases re-set them explicitly.
    lv_obj_t* build_overlay() {
        lv_subject_set_int(mode_subject_, 3);
        set_xml_int("printer_has_chamber_heater", 1);
        set_xml_int("printer_has_chamber_heater_diagnostics", 1);
        set_xml_int("printer_has_chamber_filter_fan", 1);
        set_xml_int("printer_has_chamber_element_temp", 1);
        set_xml_int("printer_has_chamber_dryer", 0);

        overlay_ = create_component("temp_graph_overlay");
        REQUIRE(overlay_ != nullptr);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_update_layout(overlay_);
        return overlay_;
    }

    /// The stock appliance's card: a diagnostics object carrying link state
    /// and a drying cycle, with no element temperature and no filter fan.
    lv_obj_t* build_stock_overlay() {
        lv_subject_set_int(mode_subject_, 3);
        set_xml_int("printer_has_chamber_heater", 1);
        set_xml_int("printer_has_chamber_heater_diagnostics", 1);
        set_xml_int("printer_has_chamber_filter_fan", 0);
        set_xml_int("printer_has_chamber_element_temp", 0);
        set_xml_int("printer_has_chamber_dryer", 1);

        overlay_ = create_component("temp_graph_overlay");
        REQUIRE(overlay_ != nullptr);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_update_layout(overlay_);
        return overlay_;
    }

    lv_obj_t* overlay_ = nullptr;
    lv_subject_t* mode_subject_ = nullptr;

  private:
    static void xml_test_noop_event_cb(lv_event_t* /*e*/) {}
};

} // namespace

// Card-path visibility and content

TEST_CASE_METHOD(ChamberOverlayFixture,
                 "temp graph overlay chamber card diagnostics visibility and content",
                 "[chamber][panel][xml]") {
    build_overlay();
    auto set = [](const char* name, int value) {
        set_xml_int(name, value);
        helix::ui::UpdateQueue::instance().drain();
    };
    auto find = [this](const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(overlay_, name);
        CAPTURE(name);
        REQUIRE(obj != nullptr);
        return obj;
    };
    // Subjects are process-global, so every row starts from this healthy chamber card.
    const std::pair<const char*, int> healthy[] = {
        {"temp_graph_mode", 3},
        {"printer_has_chamber_heater_diagnostics", 1},
        {"printer_has_chamber_filter_fan", 1},
        {"printer_has_chamber_element_temp", 1},
        {"chamber_heater_fault", 0},
        {"chamber_heater_inhibited", 0},
        {"chamber_heater_offline", 0},
        {"chamber_heater_command_rejected", 0},
        {"chamber_heater_externally_controlled", 0},
        {"chamber_filter_fan_device_driven", 0},
    };
    struct Row {
        const char* subject;
        int value;
        std::vector<const char*> visible;
        std::vector<const char*> hidden;
    };
    const Row rows[] = {
        {"chamber_heater_fault",
         0,
         {"chamber_diagnostics_block", "chamber_compact_header", "filter_fan_switch",
          "element_readout", "filter_fan_readout"},
         {"fault_banner", "chamber_hero_header", "external_control_badge"}},
        {"chamber_heater_fault", 1, {"fault_banner", "reset_fault_button"}, {"offline_label"}},
        {"chamber_heater_inhibited", 1, {"fault_banner"}, {}},
        {"printer_has_chamber_heater_diagnostics",
         0,
         {"chamber_hero_header", "chamber_hero_temp_display"},
         {"chamber_diagnostics_block", "chamber_compact_header"}},
        {"printer_has_chamber_filter_fan",
         0,
         {"chamber_diagnostics_block"},
         {"filter_fan_readout"}},
        // A backend with no element temperature (stock Panda Breath).
        {"printer_has_chamber_element_temp",
         0,
         {"chamber_diagnostics_block", "filter_fan_readout"},
         {"element_readout"}},
        {"chamber_heater_externally_controlled", 1, {"external_control_badge"}, {}},
        {"temp_graph_mode", 1, {}, {"chamber_control_strip"}},
        {"temp_graph_mode", 0, {}, {"chamber_control_strip"}},
        {"temp_graph_mode", 3, {"chamber_control_strip", "chamber_diagnostics_block"}, {}},
    };
    for (const auto& row : rows) {
        CAPTURE(row.subject, row.value);
        for (const auto& [name, value] : healthy) {
            set(name, value);
        }
        set(row.subject, row.value);
        for (const char* name : row.visible) {
            CAPTURE(name);
            CHECK_FALSE(hidden(find(name)));
        }
        for (const char* name : row.hidden) {
            CAPTURE(name);
            CHECK(hidden(find(name)));
        }
    }

    // Readout labels bind the formatter subjects, and nothing about the heater is under the chart.
    set_xml_string("chamber_heater_fault_reason_text", lv_tr("Heater over-temperature"));
    set_xml_string("chamber_heater_element_temp_text", "106°C");
    set_xml_string("chamber_filter_fan_percent_text", "100%");
    set("chamber_heater_fault", 1);
    CHECK(std::string(lv_label_get_text(find("fault_reason_label"))) ==
          lv_tr("Heater over-temperature"));
    CHECK(std::string(lv_label_get_text(find("element_temp_label"))) == "106°C");
    CHECK(std::string(lv_label_get_text(find("fan_percent_label"))) == "100%");
    CHECK(lv_obj_find_by_name(find("graph_outer_container"), "filter_fan_switch") == nullptr);
    CHECK(lv_obj_find_by_name(find("graph_outer_container"), "element_temp_label") == nullptr);

    // Offline outranks a fault reason and has no Reset: DRAGONBREATH_RESET cannot reach a
    // device that is not answering.
    set("chamber_heater_fault", 0);
    set("chamber_heater_offline", 1);
    CHECK_FALSE(hidden(find("fault_banner")));
    CHECK(hidden(find("reset_fault_button")));
    CHECK(hidden(find("fault_reason_label")));
    CHECK_FALSE(hidden(find("offline_label")));
    CHECK(std::string(lv_label_get_text(find("offline_label"))) == lv_tr("Heater offline"));
    set("chamber_heater_offline", 0);
    CHECK(hidden(find("fault_banner")));

    // A refused target banners its reason with Retry, which needs the route around the queue
    // a chamber wait may hold. A fault behind the refusal outranks it.
    set_xml_string("chamber_heater_rejection_text", "The heater didn't accept the command.");
    set("printer_has_chamber_target_route", 1);
    set("chamber_heater_command_rejected", 1);
    CHECK_FALSE(hidden(find("fault_banner")));
    CHECK_FALSE(hidden(find("rejection_reason_label")));
    CHECK(std::string(lv_label_get_text(find("rejection_reason_label"))) ==
          "The heater didn't accept the command.");
    CHECK_FALSE(hidden(find("retry_target_button")));
    CHECK(hidden(find("reset_fault_button")));
    CHECK(hidden(find("fault_reason_label")));
    set("printer_has_chamber_target_route", 0);
    CHECK(hidden(find("retry_target_button")));
    set("printer_has_chamber_target_route", 1);
    set("chamber_heater_fault", 1);
    CHECK(hidden(find("retry_target_button")));
    CHECK(hidden(find("rejection_reason_label")));
    CHECK_FALSE(hidden(find("reset_fault_button")));
    set("chamber_heater_fault", 0);
    set("chamber_heater_command_rejected", 0);
    CHECK(hidden(find("fault_banner")));

    // The device running the fan itself: its badge replaces the percent of our request, and
    // the switch cannot stop it.
    set("chamber_filter_fan_on", 1);
    CHECK_FALSE(hidden(find("fan_percent_label")));
    CHECK(hidden(find("fan_device_badge")));
    CHECK_FALSE(lv_obj_has_state(find("filter_fan_switch"), LV_STATE_DISABLED));
    CHECK(lv_obj_has_state(find("filter_fan_switch"), LV_STATE_CHECKED));
    set("chamber_filter_fan_on", 0);
    set("chamber_filter_fan_device_driven", 1);
    CHECK(hidden(find("fan_percent_label")));
    CHECK_FALSE(hidden(find("fan_device_badge")));
    CHECK(lv_obj_has_state(find("filter_fan_switch"), LV_STATE_DISABLED));
    CHECK_FALSE(lv_obj_has_state(find("filter_fan_switch"), LV_STATE_CHECKED));
    set("chamber_filter_fan_device_driven", 0);

    // Portrait has one flat readout row, so a missing filter fan hides each fan part itself,
    // and the fault banner takes the row's place.
    ScopedGeometry portrait(272, 480);
    build_overlay();
    set("chamber_heater_fault", 0);
    CHECK_FALSE(hidden(find("chamber_readout_row")));
    set("printer_has_chamber_filter_fan", 0);
    CHECK(hidden(find("fan_percent_label")));
    CHECK(hidden(find("fan_device_badge")));
    CHECK(hidden(find("filter_fan_switch")));
    CHECK_FALSE(hidden(find("element_temp_label")));
    set("printer_has_chamber_filter_fan", 1);
    CHECK_FALSE(hidden(find("fan_percent_label")));
    set("chamber_heater_fault", 1);
    CHECK(hidden(find("chamber_readout_row")));
}

// Geometry

// The strip is not scrollable and content-width labels overflow instead of ellipsizing, so the
// card, its labels and the column's last button are walked by their edges. [slow]: 18 overlay
// builds, each laid out in every state.
TEST_CASE_METHOD(ChamberOverlayFixture,
                 "chamber card fits its column at every size, card and state",
                 "[chamber][panel][geometry][dryer][1299][slow]") {
    struct Size {
        int32_t w, h;
        int32_t graph_floor; // the chart's least height beside a faulted card; 0: not held
    };
    const Size sizes[] = {{480, 272, 0},  {480, 320, 220}, {800, 480, 0},
                          {1024, 600, 0}, {272, 480, 110}, {320, 480, 0}};
    enum Card { Diagnostics, Plain, Dryer };
    enum State { Healthy, Fault, Offline };
    helix::test::SampleChecks samples;
    std::size_t visited = 0;
    for (const auto& size : sizes) {
        ScopedGeometry geo(size.w, size.h);
        for (int card_kind : {Diagnostics, Plain, Dryer}) {
            CAPTURE(size.w, size.h, card_kind);
            card_kind == Dryer ? build_stock_overlay() : build_overlay();
            set_xml_int("printer_has_chamber_heater_diagnostics", card_kind == Plain ? 0 : 1);
            set_xml_int("chamber_dryer_active", card_kind == Dryer ? 1 : 0);
            // The widest readout a stock cycle produces: a 12-hour run.
            set_xml_string("chamber_dryer_text",
                           (std::string("59/60°C \xC2\xB7 12:00 ") + lv_tr("left")).c_str());
            lv_obj_t* strip = lv_obj_find_by_name(overlay_, "chamber_control_strip");
            lv_obj_t* card = lv_obj_find_by_name(overlay_, "chamber_display_card");
            lv_obj_t* custom = lv_obj_find_by_name(overlay_, "chamber_btn_custom");
            lv_obj_t* first_row = lv_obj_find_by_name(overlay_, "chamber_preset_row_1");
            REQUIRE((strip && card && custom && first_row));
            for (int state : {Healthy, Fault, Offline}) {
                // Both shapes of the fan row (percent or Device badge), with and without the
                // External marker.
                for (int shape = 0; shape < 4; ++shape) {
                    CAPTURE(state, shape);
                    const bool external = shape < 2;
                    set_worst_case_chamber_data();
                    set_xml_int("chamber_heater_fault", state == Fault);
                    set_xml_int("chamber_heater_offline", state == Offline);
                    set_xml_int("chamber_filter_fan_device_driven", shape % 2);
                    set_xml_int("chamber_heater_externally_controlled", external);
                    helix::ui::UpdateQueue::instance().drain();
                    lv_obj_update_layout(overlay_);

                    const int32_t content_right =
                        abs_x2(card) - lv_obj_get_style_pad_right(card, LV_PART_MAIN);
                    check_no_descendant_past_card_content_in(card, content_right, samples, visited);
                    check_no_label_truncated(strip);
                    // Portrait grows the band with the External marker, out of the chart.
                    const bool column_held =
                        size.w > size.h || (size.w == 272 && !external && state == Fault);
                    if (column_held) {
                        CHECK_FALSE(hidden(custom));
                        CHECK(abs_y2(custom) <= abs_y2(strip));
                    }
                    // At the tiny breakpoint the buttons keep their touch height whatever
                    // the card shows, and the card stays clear of the first row.
                    if (size.w == 480 && size.h == 320) {
                        CHECK(lv_obj_get_height(first_row) == 48);
                        CHECK(lv_obj_get_height(custom) == 48);
                        lv_area_t card_box{}, row_box{};
                        lv_obj_get_coords(card, &card_box);
                        lv_obj_get_coords(first_row, &row_box);
                        CHECK(row_box.y1 - card_box.y2 >= 2);
                    }
                    if (card_kind == Diagnostics && state == Fault && column_held &&
                        size.w <= 480) {
                        lv_obj_t* column = lv_obj_find_by_name(overlay_, "graph_outer_container");
                        CHECK(lv_obj_get_scroll_bottom(column) == 0);
                        CHECK(lv_obj_get_scroll_y(column) == 0);
                        CHECK(lv_obj_get_height(lv_obj_find_by_name(overlay_, "graph_container")) >=
                              size.graph_floor);
                    }
                }
            }
            // A dead overlay would keep observing the subjects and slow every later write.
            lv_obj_delete(overlay_);
            overlay_ = nullptr;
        }
    }
    samples.done(visited);
}

// Switch and Reset actions delegate to the globally-registered
// TemperatureController

TEST_CASE_METHOD(ChamberOverlayFixture, "chamber card controls drive the controller",
                 "[chamber][panel][xml][actions]") {
    build_overlay();

    // The XML callbacks reach the controller through app_globals, exactly as
    // production wires it: register the fixture's controller there.
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, state());
    TemperatureController controller(state(), &api);
    controller.set_chamber_actions("DRAGONBREATH_RESET", "output_pin dragonbreath_filter", 60.0);
    // execute_gcode gates on klippy state; the subject defaults to SHUTDOWN.
    state().set_klippy_state_sync(helix::KlippyState::READY);
    helix::PanelWidgetManager::instance().register_shared_resource<helix::TemperatureController>(
        &controller);

    set_xml_int("chamber_heater_fault", 1);
    set_xml_int("chamber_heater_inhibited", 0);
    helix::ui::UpdateQueue::instance().drain();

    SECTION("reset button sends the backend reset gcode") {
        lv_obj_t* reset = lv_obj_find_by_name(overlay_, "reset_fault_button");
        REQUIRE(reset != nullptr);

        client.clear_gcode_script_history();
        lv_obj_send_event(reset, LV_EVENT_CLICKED, nullptr);
        helix::ui::UpdateQueue::instance().drain();

        REQUIRE(client.gcode_script_history().size() == 1);
        CHECK(client.gcode_script_history()[0] == "DRAGONBREATH_RESET");
    }

    // ui_switch is checkable: a user flip arrives as VALUE_CHANGED, the
    // trigger the XML callback is bound to. Inverting the REQUEST (not the
    // reported running state) is the controller's contract.
    SECTION("filter-fan switch toggles our request, not the device's running state") {
        lv_obj_t* fan_switch = lv_obj_find_by_name(overlay_, "filter_fan_switch");
        REQUIRE(fan_switch != nullptr);

        // Request off (pin 0) -> flip turns our request on.
        set_xml_int("chamber_filter_fan_requested", 0);
        client.clear_gcode_script_history();
        lv_obj_send_event(fan_switch, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(client.gcode_script_history().size() == 1);
        CHECK(client.gcode_script_history()[0] == "SET_PIN PIN=dragonbreath_filter VALUE=1");

        // Request on -> flip turns it off.
        set_xml_int("chamber_filter_fan_requested", 1);
        client.clear_gcode_script_history();
        lv_obj_send_event(fan_switch, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(client.gcode_script_history().size() == 1);
        CHECK(client.gcode_script_history()[0] == "SET_PIN PIN=dragonbreath_filter VALUE=0");

        // The running state is the DEVICE's business: a fan the device runs
        // at full speed while our request is still off must not flip the next
        // toggle to VALUE=0: the toggle inverts the request.
        set_xml_int("chamber_filter_fan_on", 1);
        set_xml_int("chamber_filter_fan_requested", 0);
        client.clear_gcode_script_history();
        lv_obj_send_event(fan_switch, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE(client.gcode_script_history().size() == 1);
        CHECK(client.gcode_script_history()[0] == "SET_PIN PIN=dragonbreath_filter VALUE=1");
    }

    // The switch flips ITSELF on tap, but chamber_filter_fan_on only changes
    // when a status frame confirms the new state. A click whose request no
    // frame has confirmed yet (rejected SET_PIN, Klippy not ready, device
    // reporting 0%) must snap the switch back to what the subject says, not
    // leave the tapped position.
    SECTION("filter-fan switch snaps back when the request changes nothing") {
        lv_obj_t* fan_switch = lv_obj_find_by_name(overlay_, "filter_fan_switch");
        REQUIRE(fan_switch != nullptr);

        set_xml_int("chamber_filter_fan_requested", 0);
        set_xml_int("chamber_filter_fan_on", 0);
        helix::ui::UpdateQueue::instance().drain();
        REQUIRE_FALSE(lv_obj_has_state(fan_switch, LV_STATE_CHECKED));

        // The tap's optimistic flip: checked, with no confirmation behind it.
        lv_obj_add_state(fan_switch, LV_STATE_CHECKED);
        client.clear_gcode_script_history();
        lv_obj_send_event(fan_switch, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        // Preconditions: the click reached the controller, and no status
        // frame confirmed the flip (nothing here processes the SET_PIN into
        // a chamber_filter_fan_on change).
        REQUIRE(client.gcode_script_history().size() == 1);
        REQUIRE(lv_subject_get_int(lv_xml_get_subject(nullptr, "chamber_filter_fan_on")) == 0);
        CHECK_FALSE(lv_obj_has_state(fan_switch, LV_STATE_CHECKED));

        // The same notify follows the truth upward: a confirmed on-state
        // leaves the switch checked.
        set_xml_int("chamber_filter_fan_on", 1);
        helix::ui::UpdateQueue::instance().drain();
        lv_obj_send_event(fan_switch, LV_EVENT_VALUE_CHANGED, nullptr);
        helix::ui::UpdateQueue::instance().drain();
        CHECK(lv_obj_has_state(fan_switch, LV_STATE_CHECKED));
    }

    // Drop the registration so later tests' get_temperature_controller()
    // sees no controller instead of this fixture's soon-destroyed one.
    helix::PanelWidgetManager::instance().register_shared_resource<helix::TemperatureController>(
        std::shared_ptr<TemperatureController>{});
}

// Dryer row (#1299)

TEST_CASE_METHOD(ChamberOverlayFixture, "chamber dryer row follows the cycle",
                 "[chamber][panel][xml][dryer][1299]") {
    build_stock_overlay();
    set_xml_int("chamber_heater_offline", 0);
    set_xml_int("chamber_heater_fault", 0);
    set_xml_int("chamber_heater_inhibited", 0);
    set_xml_int("machine_motion_blocked", 0);

    lv_obj_t* row = lv_obj_find_by_name(overlay_, "dryer_row");
    lv_obj_t* start = lv_obj_find_by_name(overlay_, "dryer_start_button");
    lv_obj_t* stop = lv_obj_find_by_name(overlay_, "dryer_stop_button");
    lv_obj_t* text = lv_obj_find_by_name(overlay_, "dryer_text");
    REQUIRE(row != nullptr);
    REQUIRE(start != nullptr);
    REQUIRE(stop != nullptr);
    REQUIRE(text != nullptr);

    struct Row {
        const char* name;
        int active, blocked, offline;
        const char* readout;
    };
    const char* const running = "41/55°C \xC2\xB7 3:12 left";
    const Row rows[] = {
        {"idle", 0, 0, 0, ""},
        {"running", 1, 0, 0, running},
        {"machine may not move", 0, 1, 0, ""},
        {"appliance offline", 0, 0, 1, ""},
        {"idle again", 0, 0, 0, ""},
    };
    for (const auto& r : rows) {
        INFO(r.name);
        set_xml_int("chamber_dryer_active", r.active);
        set_xml_string("chamber_dryer_text", r.readout);
        set_xml_int("machine_motion_blocked", r.blocked);
        set_xml_int("chamber_heater_offline", r.offline);
        helix::ui::UpdateQueue::instance().drain();
        CHECK_FALSE(hidden(row));
        CHECK(hidden(start) == (r.active == 1));
        CHECK(hidden(stop) == (r.active == 0));
        CHECK(hidden(text) == (r.active == 0));
        CHECK(lv_obj_has_state(start, LV_STATE_DISABLED) == (r.blocked || r.offline));
        if (r.active) {
            CHECK(std::string(lv_label_get_text(text)) == r.readout);
        }
    }
    set_xml_int("printer_has_chamber_dryer", 0);
    helix::ui::UpdateQueue::instance().drain();
    CHECK(hidden(row));
}

TEST_CASE_METHOD(ChamberOverlayFixture, "chamber dryer Stop drives the controller",
                 "[chamber][panel][xml][actions][dryer][1299]") {
    build_stock_overlay();
    MoonrakerClientMock client(MoonrakerClientMock::PrinterType::VORON_24);
    MoonrakerAPI api(client, state());
    TemperatureController controller(state(), &api);
    controller.set_chamber_dryer(helix::chamber::backend_by_id("panda_breath"), true);
    state().set_klippy_state_sync(helix::KlippyState::READY);
    helix::PanelWidgetManager::instance().register_shared_resource<helix::TemperatureController>(
        &controller);

    set_xml_int("chamber_dryer_active", 1);
    helix::ui::UpdateQueue::instance().drain();
    lv_obj_t* stop = lv_obj_find_by_name(overlay_, "dryer_stop_button");
    REQUIRE(stop != nullptr);
    client.clear_gcode_script_history();
    lv_obj_send_event(stop, LV_EVENT_CLICKED, nullptr);
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(client.gcode_script_history().size() == 1);
    CHECK(client.gcode_script_history()[0] == "PANDA_BREATH_DRY_STOP");

    helix::PanelWidgetManager::instance().register_shared_resource<helix::TemperatureController>(
        std::shared_ptr<helix::TemperatureController>{});
}
