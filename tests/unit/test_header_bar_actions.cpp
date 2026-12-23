// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_obj_flags.h"

#include "../test_fixtures.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "printer_network_state.h"

#include <fstream>
#include <lvgl.h>
#include <sstream>
#include <string>

#include "../catch_amalgamated.hpp"

// The calibration panels gate their Start button (in the header, or the wizard footer) on the
// printer connection. The button is a sibling of the panel's content, so a gate on the content
// leaves it live.
//
// Each shipped expression is compiled against live subjects: a cond naming a subject that does
// not exist fails to compile, installs no observer and leaves the button enabled for good.

using helix::ui::UpdateQueue;

namespace {

/// The disabled condition on a panel's Start button: the first `<bind_state_if cond="...">`
/// inside its header actions slot, or the footer's composed condition. Empty if absent.
std::string read_disabled_cond(const std::string& xml_path) {
    std::ifstream f(xml_path);
    if (!f) {
        return {};
    }
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string src = ss.str();

    // The quoted value of the first `key` in [from, to).
    auto value_in = [&src](const std::string& key, size_t from, size_t to) -> std::string {
        const size_t start = src.find(key, from);
        if (start == std::string::npos || start >= to) {
            return {};
        }
        const size_t value_start = start + key.size();
        const size_t end = src.find('"', value_start);
        if (end == std::string::npos) {
            return {};
        }
        return src.substr(value_start, end - value_start);
    };

    const size_t actions = src.find("-actions>");
    if (actions != std::string::npos) {
        return value_in("<bind_state_if cond=\"", actions, src.find("-actions>", actions + 1));
    }
    // A screen on the calibration intro frame names its footer primary btn_start.
    // The wizard footer composes the screen's primary_disabled_cond with the
    // connection gate (pinned by the footer case below), so this is what it binds.
    const size_t framed = src.find("primary_name=\"btn_start\"");
    if (framed != std::string::npos) {
        const size_t open = src.rfind('<', framed);
        const std::string own = value_in("primary_disabled_cond=\"", open, src.find('>', framed));
        return "(nav_buttons_enabled eq 0 and (1)) or (" + (own.empty() ? std::string("0") : own) +
               ")";
    }
    return {};
}

/// Registers a screen whose header actions slot holds one Start button
/// disabled by `cond`, the shape every calibration panel ships.
void register_gated_start_screen(const std::string& name, const std::string& cond) {
    const std::string xml = "<component><view extends=\"overlay_panel\" title=\"Cal\">"
                            "<overlay_panel-actions>"
                            "<ui_button name=\"btn_start\" height=\"content\" text=\"Start\">"
                            "<bind_state_if cond=\"" +
                            cond +
                            "\" state=\"disabled\"/>"
                            "</ui_button>"
                            "</overlay_panel-actions>"
                            "</view></component>";
    REQUIRE(lv_xml_register_component_from_data(name.c_str(), xml.c_str()) == LV_RESULT_OK);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "calibration panels gate their header action button on connection",
                 "[header_bar][xml][calibration_gate]") {
    REQUIRE(register_component("header_bar"));

    // Subjects the shipped expressions reference besides nav_buttons_enabled.
    // In production these are registered by each panel's init_subjects() at
    // startup, long before the overlay XML is created.
    static helix::Subject pid_not_idle;
    pid_not_idle.init_int(0);
    lv_xml_register_subject(nullptr, "pid_cal_not_idle", &pid_not_idle);

    lv_subject_t* nav = state().network_state().get_nav_buttons_enabled_subject();
    REQUIRE(nav != nullptr);

    struct PanelCase {
        const char* xml;
        const char* label;
    };
    const PanelCase panels[] = {
        {"ui_xml/calibration_pid_panel.xml", "PID"},
        {"ui_xml/bed_mesh_panel.xml", "bed mesh"},
    };

    for (const auto& p : panels) {
        INFO("panel: " << p.label << " (" << p.xml << ")");

        const std::string cond = read_disabled_cond(p.xml);
        REQUIRE_FALSE(cond.empty());
        // Whatever else it gates on, reachability must be part of it.
        REQUIRE(cond.find("nav_buttons_enabled") != std::string::npos);

        lv_subject_set_int(nav, 1);
        lv_subject_set_int(&pid_not_idle, 0);

        const std::string screen_name = std::string("gated_start_") + std::to_string(&p - panels);
        register_gated_start_screen(screen_name, cond);
        lv_obj_t* hdr = create_component(screen_name.c_str());
        REQUIRE(hdr != nullptr);
        lv_obj_t* btn = lv_obj_find_by_name(hdr, "btn_start");
        REQUIRE(btn != nullptr);
        REQUIRE(lv_obj_get_parent(btn) == lv_obj_find_by_name(hdr, "header_actions"));

        // Idle and reachable: the button is the whole point of the screen.
        REQUIRE_FALSE(lv_obj_has_state(btn, LV_STATE_DISABLED));

        // Unreachable: dead, regardless of what else the expression gates on.
        // A cond that failed to compile installs no observer and fails here.
        lv_subject_set_int(nav, 0);
        UpdateQueue::instance().drain();
        REQUIRE(lv_obj_has_state(btn, LV_STATE_DISABLED));

        lv_obj_delete(hdr);
        UpdateQueue::instance().drain();
    }

    lv_subject_set_int(nav, 1);
    pid_not_idle.reset();
}

namespace {

/// The quoted value of @p attr on the `<wizard_frame_footer name="footer">`
/// element of @p xml_path, or empty.
std::string footer_attr(const std::string& xml_path, const std::string& footer,
                        const std::string& attr) {
    std::ifstream f(xml_path);
    std::stringstream ss;
    ss << f.rdbuf();
    const std::string src = ss.str();
    const size_t at = src.find("<wizard_frame_footer name=\"" + footer + "\"");
    if (at == std::string::npos) {
        return {};
    }
    const size_t end = src.find("/>", at);
    const std::string key = attr + "=\"";
    const size_t start = src.find(key, at);
    if (start == std::string::npos || start > end) {
        return {};
    }
    const size_t value_start = start + key.size();
    return src.substr(value_start, src.find('"', value_start) - value_start);
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "a wizard footer's primary follows the connection only where it needs the printer",
                 "[calibration_gate][calibration_run]") {
    REQUIRE(register_component("wizard_frame_footer"));
    // Test-owned names: the registry keeps these pointers after the case, and a later case
    // building the real run overlay must find the overlay's own subjects.
    static helix::Subject ready;
    ready.init_int(1);
    lv_xml_register_subject(nullptr, "test_footer_step_ready", &ready);
    static helix::Subject offers_save;
    offers_save.init_int(1);
    lv_xml_register_subject(nullptr, "test_footer_offers_save", &offers_save);
    lv_subject_t* nav = state().network_state().get_nav_buttons_enabled_subject();
    REQUIRE(nav != nullptr);

    auto make_footer = [this](const char* attr, const std::string& value) {
        const char* attrs[] = {"primary_text",
                               "Go",
                               "primary_callback",
                               "on_test_footer_go",
                               "primary_name",
                               "test_footer_go",
                               attr,
                               value.c_str(),
                               nullptr};
        lv_obj_t* footer = create_component("wizard_frame_footer", attrs);
        REQUIRE(footer != nullptr);
        return footer;
    };
    auto disabled = [](lv_obj_t* footer) {
        UpdateQueue::instance().drain();
        lv_obj_t* btn = lv_obj_find_by_name(footer, "test_footer_go");
        REQUIRE(btn != nullptr);
        return lv_obj_has_state(btn, LV_STATE_DISABLED);
    };

    const std::string see_results = footer_attr("ui_xml/calibration_run_overlay.xml",
                                                "cal_run_running_footer", "primary_needs_printer");
    std::string results = footer_attr("ui_xml/calibration_run_overlay.xml",
                                      "cal_run_results_footer", "primary_needs_printer");
    REQUIRE_FALSE(see_results.empty());
    // The real condition, read against the test's subject.
    const std::string kRunSubject = "cal_run_offers_save";
    const size_t at = results.find(kRunSubject);
    REQUIRE(at != std::string::npos);
    results.replace(at, kRunSubject.size(), "test_footer_offers_save");

    // A step with its own condition, the run's See results, and its Save / Done.
    lv_obj_t* step = make_footer("primary_disabled_cond", "test_footer_step_ready eq 0");
    lv_obj_t* running = make_footer("primary_needs_printer", see_results);
    lv_obj_t* finished = make_footer("primary_needs_printer", results);

    const struct {
        int online, step_ready, save_offered;
        bool step_off, finished_off;
    } rows[] = {
        {1, 1, 1, false, false}, {1, 0, 1, true, false},
        {0, 1, 1, true, true},   {0, 1, 0, true, false}, // Done sends nothing
        {1, 1, 1, false, false},
    };
    for (const auto& row : rows) {
        CAPTURE(row.online, row.step_ready, row.save_offered);
        lv_subject_set_int(nav, row.online);
        lv_subject_set_int(&ready, row.step_ready);
        lv_subject_set_int(&offers_save, row.save_offered);
        CHECK(disabled(step) == row.step_off);
        CHECK_FALSE(disabled(running));
        CHECK(disabled(finished) == row.finished_off);
    }

    lv_obj_delete(step);
    lv_obj_delete(running);
    lv_obj_delete(finished);
    UpdateQueue::instance().drain();
    ready.reset();
    offers_save.reset();
}

// header_bar's two slots: header_content, the strip a screen parks readouts in (the Motion
// panel's X/Y/Z), and actions, its own buttons at the right end. A header that fills neither
// must cost no layout and absorb no taps.

TEST_CASE_METHOD(XMLTestFixture,
                 "overlay_panel puts injected readouts and buttons in the header's slots",
                 "[header_bar][xml][header_actions]") {
    REQUIRE(register_component("header_bar"));
    REQUIRE(lv_xml_register_component_from_data(
                "slot_filler_screen",
                "<component>"
                "<view extends=\"overlay_panel\" title=\"Tune\">"
                "<overlay_panel-header_content>"
                "<lv_label name=\"injected_coord\" text=\"X 0.00\"/>"
                "</overlay_panel-header_content>"
                "<overlay_panel-actions>"
                "<ui_button name=\"btn_first\" height=\"content\" text=\"A\"/>"
                "<ui_button name=\"btn_second\" height=\"content\" text=\"B\"/>"
                "</overlay_panel-actions>"
                "<lv_label name=\"body_label\" text=\"body\"/>"
                "</view>"
                "</component>") == LV_RESULT_OK);

    lv_obj_t* screen = create_component("slot_filler_screen");
    REQUIRE(screen != nullptr);
    UpdateQueue::instance().drain();
    lv_obj_update_layout(screen);

    lv_obj_t* header = lv_obj_find_by_name(screen, "overlay_header");
    REQUIRE(header != nullptr);
    lv_obj_t* strip = lv_obj_find_by_name(header, "header_content");
    lv_obj_t* host = lv_obj_find_by_name(header, "header_actions");
    lv_obj_t* injected = lv_obj_find_by_name(screen, "injected_coord");
    lv_obj_t* first = lv_obj_find_by_name(screen, "btn_first");
    lv_obj_t* second = lv_obj_find_by_name(screen, "btn_second");
    REQUIRE(strip != nullptr);
    REQUIRE(host != nullptr);
    REQUIRE(injected != nullptr);
    REQUIRE(first != nullptr);
    REQUIRE(second != nullptr);
    CHECK(lv_obj_get_parent(injected) == strip);
    CHECK(lv_obj_get_parent(first) == host);
    CHECK(lv_obj_get_parent(second) == host);
    CHECK_FALSE(lv_obj_is_hidden(host));
    // Body content still goes to overlay_content, not the header.
    CHECK(lv_obj_get_parent(lv_obj_find_by_name(screen, "body_label")) ==
          lv_obj_find_by_name(screen, "overlay_content"));

    // Title region, readouts, then buttons at the bar's right end.
    lv_obj_t* back = lv_obj_find_by_name(header, "back_button");
    REQUIRE(back != nullptr);
    CHECK(lv_obj_get_index(back) < lv_obj_get_index(strip));
    CHECK(lv_obj_get_index(strip) < lv_obj_get_index(host));

    // Spaced as the bar spaces its own children.
    CHECK(lv_obj_get_style_pad_column(host, LV_PART_MAIN) ==
          lv_obj_get_style_pad_column(header, LV_PART_MAIN));
    lv_area_t a, b;
    lv_obj_get_coords(first, &a);
    lv_obj_get_coords(second, &b);
    CHECK(b.x1 - a.x2 - 1 == lv_obj_get_style_pad_column(header, LV_PART_MAIN));
}
