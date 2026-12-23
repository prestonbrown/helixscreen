// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// TEST_MIRROR_OK: the code under test is the helix-xml engine in lib/helix-xml/, which ships
// no header under include/ or src/.

#include "ui_animations_pref.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/strict_anomalies.h"
#include "core/subject.h"
#include "core/update_queue.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "helix-xml/src/xml/lv_xml_expr.h"
#include "helix-xml/src/xml/lv_xml_style.h"
#include "lvgl/lvgl.h"
#include "lvgl/lvgl_private.h"

#include <cstring>
#include <lvgl.h>
#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

int g_calls = 0;

const void* g_user_data = reinterpret_cast<const void*>(0x1);

void record_user_data(lv_event_t* e) {
    ++g_calls;
    g_user_data = lv_event_get_user_data(e);
}

lv_obj_t* make_button(const char* component, const char* user_data_attr) {
    lv_xml_register_event_cb(nullptr, "test_record_user_data", record_user_data);
    const std::string xml =
        std::string("<component><view extends=\"lv_button\">"
                    "<event_cb trigger=\"clicked\" callback=\"test_record_user_data\" ") +
        user_data_attr + "/></view></component>";
    lv_xml_register_component_from_data(component, xml.c_str());
    return static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), component, nullptr));
}

constexpr const char* kNested = R"xml(
<component>
  <view name="nested_root" extends="lv_obj">
    <lv_obj name="units">
      <repeat count="2">
        <lv_obj name="unit_row">
          <repeat count="3">
            <lv_label name="cell" text="c"/>
          </repeat>
          <lv_label name="row_tail" text="t"/>
        </lv_obj>
      </repeat>
      <lv_label name="after" text="a"/>
    </lv_obj>
  </view>
</component>
)xml";

int count_by_name(lv_obj_t* root, const char* name) {
    int n = 0;
    for (lv_obj_t* c = lv_obj_get_child(root, 0); c; c = lv_obj_get_sibling(c, 1)) {
        const char* cn = lv_obj_get_name(c);
        if (cn && strcmp(cn, name) == 0)
            ++n;
    }
    return n;
}

constexpr const char* kComponent = "test_subject_events_host";

struct SubjectEventFixture : public XMLTestFixture {
    lv_obj_t* host = nullptr;

    SubjectEventFixture() {
        lv_xml_component_unregister(kComponent);
        REQUIRE(lv_xml_register_component_from_data(
                    kComponent,
                    "<component>"
                    "<subjects>"
                    "<subject name=\"tse_flag\" type=\"int\" value=\"0\"/>"
                    "<subject name=\"tse_level\" type=\"int\" value=\"0\"/>"
                    "<subject name=\"tse_text\" type=\"string\" value=\"before\"/>"
                    "<subject name=\"tse_ratio\" type=\"float\" value=\"0\"/>"
                    "<subject name=\"tse_press\" type=\"int\" value=\"0\"/>"
                    "<subject name=\"tse_tab\" type=\"int\" value=\"0\"/>"
                    "</subjects>"
                    "<view extends=\"lv_obj\">"
                    "<lv_obj name=\"toggle\"><subject_toggle_event subject=\"tse_flag\"/></lv_obj>"
                    "<lv_obj name=\"set_int\">"
                    "<subject_set_int_event subject=\"tse_level\" value=\"7\"/></lv_obj>"
                    "<lv_obj name=\"set_string\">"
                    "<subject_set_string_event subject=\"tse_text\" value=\"after\"/></lv_obj>"
                    "<lv_obj name=\"set_float\">"
                    "<subject_set_float_event subject=\"tse_ratio\" value=\"2.5\"/></lv_obj>"
                    "<lv_obj name=\"on_press\">"
                    "<subject_set_int_event subject=\"tse_press\" trigger=\"pressed\" "
                    "value=\"1\"/></lv_obj>"
                    "<lv_obj name=\"increment\">"
                    "<subject_increment_event subject=\"tse_tab\" step=\"1\" min_value=\"0\" "
                    "max_value=\"2\" rollover=\"true\"/></lv_obj>"
                    "</view></component>") == LV_RESULT_OK);
        host = create_component(kComponent);
        REQUIRE(host != nullptr);
    }

    ~SubjectEventFixture() override {
        lv_obj_delete(host);
        lv_xml_component_unregister(kComponent);
    }

    lv_subject_t* subject(const char* name) {
        lv_subject_t* s = lv_xml_find_subject(lv_xml_component_get_scope(kComponent), name);
        REQUIRE(s != nullptr);
        return s;
    }

    void fire(const char* widget, lv_event_code_t code = LV_EVENT_CLICKED) {
        lv_obj_t* w = lv_obj_find_by_name(host, widget);
        REQUIRE(w != nullptr);
        lv_obj_send_event(w, code, nullptr);
    }
};

// One component owning one style, so the retired scope has style storage to free.
const char* kScopeFixtureXml = R"(
<component>
  <styles>
    <style name="scope_probe_style" bg_color="0xff0000" pad_all="7"/>
  </styles>
  <view extends="lv_obj">
    <lv_obj name="probe_child">
      <style name="scope_probe_style"/>
    </lv_obj>
  </view>
</component>
)";

/// The style a widget resolved, or nullptr when it carries none.
const lv_style_t* first_style_of(lv_obj_t* obj) {
    for (uint32_t i = 0; i < obj->style_cnt; i++) {
        if (!obj->styles[i].is_theme && !obj->styles[i].is_local) {
            return obj->styles[i].style;
        }
    }
    return nullptr;
}

} // namespace

// XML bindings against subjects that die or are already dead. How several bindings on one
// property compose is covered in lib/helix-xml/tests/cases/test_bind_compose.c.

TEST_CASE_METHOD(LVGLTestFixture, "a cond binding outlives a subject it reads without reading it",
                 "[xml][1983]") {
    // The shape of motion_panel.xml: one subject dies with its panel, the other is a
    // setting that outlives it, and the widget is still there when the setting fires.
    auto panel_tab = std::make_unique<helix::Subject>();
    panel_tab->init_int(0);
    helix::Subject setting;
    setting.init_int(0);
    REQUIRE(lv_xml_register_subject(nullptr, "cond_lifetime_tab", panel_tab->get()) ==
            LV_RESULT_OK);
    REQUIRE(lv_xml_register_subject(nullptr, "cond_lifetime_setting", &setting) == LV_RESULT_OK);
    REQUIRE(lv_xml_register_component_from_data(
                "cond_lifetime_view",
                "<component><view extends=\"lv_obj\">"
                "<bind_flag_if cond=\"cond_lifetime_tab eq 0 and cond_lifetime_setting ne 0\" "
                "flag=\"hidden\"/></view></component>") == LV_RESULT_OK);
    auto* view =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "cond_lifetime_view", nullptr));
    REQUIRE(view != nullptr);

    lv_subject_set_int(&setting, 1);
    REQUIRE(lv_obj_is_hidden(view));

    panel_tab.reset();
    helix::ui::UpdateQueue::instance().drain(); // runs the queued free of its node
    lv_subject_set_int(&setting, 0); // reads freed storage if the binding still evaluates

    CHECK(lv_obj_is_hidden(view));
    lv_obj_delete(view);
    setting.reset();
    lv_xml_unregister_subject(nullptr, "cond_lifetime_tab");
    lv_xml_unregister_subject(nullptr, "cond_lifetime_setting");
}

TEST_CASE_METHOD(LVGLTestFixture, "a binding made on a deinitialised subject never reads it",
                 "[xml][1983]") {
    // This case binds to a deinitialized subject on purpose.
    helix::test::AllowAnomaly refusal("observer_refused_deinit_subject");
    helix::Subject gone;
    gone.init_int(0);
    gone.reset();
    helix::Subject live;
    live.init_int(0);
    REQUIRE(lv_xml_register_subject(nullptr, "bind_gone_subject", &gone) == LV_RESULT_OK);
    REQUIRE(lv_xml_register_subject(nullptr, "bind_live_subject", &live) == LV_RESULT_OK);
    lv_xml_expr_t* expr = lv_xml_expr_compile(
        "bind_gone_subject + bind_live_subject",
        [](void*, const char* name) { return lv_xml_get_subject(nullptr, name); }, nullptr);
    REQUIRE(expr != nullptr);

    int fires = 0;
    lv_obj_t* owner = lv_obj_create(test_screen());
    lv_xml_expr_bind(
        expr, owner, [](void* fired, int32_t) { ++*static_cast<int*>(fired); }, &fires);
    lv_subject_set_int(&live, 1);

    CHECK(fires == 0);
    lv_obj_delete(owner);
    live.reset();
    lv_xml_unregister_subject(nullptr, "bind_gone_subject");
    lv_xml_unregister_subject(nullptr, "bind_live_subject");
}

// An empty user_data is what a component prop left at its "" default produces.

TEST_CASE_METHOD(LVGLUITestFixture,
                 "event_cb: user_data reaches the callback as its string, NULL when empty",
                 "[xml][event_cb]") {
    lv_obj_t* empty = make_button("test_empty_user_data_btn", "user_data=\"\"");
    REQUIRE(empty != nullptr);
    lv_obj_send_event(empty, LV_EVENT_CLICKED, nullptr);
    REQUIRE(g_calls == 1);
    CHECK(g_user_data == nullptr);

    lv_obj_t* named = make_button("test_named_user_data_btn", "user_data=\"go:3\"");
    REQUIRE(named != nullptr);
    lv_obj_send_event(named, LV_EVENT_CLICKED, nullptr);
    REQUIRE(g_calls == 2);
    REQUIRE(g_user_data != nullptr);
    CHECK(std::string(static_cast<const char*>(g_user_data)) == "go:3");
}

//
// A <repeat> or <if> nested inside a <repeat> body is not supported. The
// engine logs it and skips the nested fragment, and the outer repeat and the
// rest of the parse stay intact.

TEST_CASE_METHOD(LVGLTestFixture, "nested repeat is skipped and the outer still expands",
                 "[xml][repeat]") {
    REQUIRE(lv_xml_register_component_from_data("nested_repeat_guard", kNested) == LV_RESULT_OK);

    lv_obj_t* root =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "nested_repeat_guard", nullptr));
    REQUIRE(root != nullptr);
    process_lvgl(20);

    lv_obj_t* units = lv_obj_find_by_name(root, "units");
    REQUIRE(units != nullptr);

    // The outer body expands twice, minus the nested repeat.
    CHECK(count_by_name(units, "unit_row") == 2);
    CHECK(count_by_name(units, "cell") == 0);
    lv_obj_t* row = lv_obj_find_by_name(units, "unit_row");
    REQUIRE(row != nullptr);
    CHECK(count_by_name(row, "row_tail") == 1);
    CHECK(count_by_name(row, "cell") == 0);

    // The parse stays balanced: the sibling after the repeat lands in `units`.
    CHECK(count_by_name(units, "after") == 1);

    lv_obj_delete(root);
}

// LVGL keeps radio mode in a setter, not an object flag, so the attribute must call it.
TEST_CASE_METHOD(XMLTestFixture, "xml: radio_button attribute sets the object's radio mode",
                 "[xml][radio_button]") {
    for (const bool on : {true, false}) {
        const std::string xml = std::string("<component><view extends=\"lv_obj\" radio_button=\"") +
                                (on ? "true" : "false") + "\"/></component>";
        lv_xml_component_unregister("test_radio_button");
        REQUIRE(lv_xml_register_component_from_data("test_radio_button", xml.c_str()) ==
                LV_RESULT_OK);
        lv_obj_t* obj = create_component("test_radio_button");
        REQUIRE(obj != nullptr);
        CHECK(lv_obj_is_radio_button(obj) == on);
    }
}

// The XML write events (<subject_*_event>), driven through the application's engine
// build; lib/helix-xml/tests builds against pristine upstream LVGL.

TEST_CASE_METHOD(SubjectEventFixture, "subject write events change their subject on their trigger",
                 "[xml][subject_events]") {
    struct Row {
        const char* widget;
        lv_event_code_t code;
        const char* subject;
        int value;
    };
    // One walk: each row starts from what the rows above it left.
    const Row rows[] = {
        {"toggle", LV_EVENT_CLICKED, "tse_flag", 1},
        {"toggle", LV_EVENT_CLICKED, "tse_flag", 0},
        {"set_int", LV_EVENT_CLICKED, "tse_level", 7},
        {"on_press", LV_EVENT_CLICKED, "tse_press", 0},
        {"on_press", LV_EVENT_PRESSED, "tse_press", 1},
        {"increment", LV_EVENT_CLICKED, "tse_tab", 1},
        {"increment", LV_EVENT_CLICKED, "tse_tab", 2},
        {"increment", LV_EVENT_CLICKED, "tse_tab", 0}, // rolls over at its max
    };
    for (const auto& row : rows) {
        CAPTURE(row.widget, row.value);
        fire(row.widget, row.code);
        CHECK(lv_subject_get_int(subject(row.subject)) == row.value);
    }

    CHECK(std::string(lv_subject_get_string(subject("tse_text"))) == "before");
    fire("set_string");
    CHECK(std::string(lv_subject_get_string(subject("tse_text"))) == "after");

    CHECK(lv_subject_get_float(subject("tse_ratio")) == Catch::Approx(0.0f));
    fire("set_float");
    CHECK(lv_subject_get_float(subject("tse_ratio")) == Catch::Approx(2.5f));
}

// The globals scope answers subject and const lookups through a hash index that
// every register and unregister maintains. Removals in the middle of probe runs
// are the case that breaks an open-addressed index, so churn enough names to
// force collisions and growth, then check every name either way.

TEST_CASE_METHOD(LVGLTestFixture,
                 "globals subjects stay findable across register and unregister churn",
                 "[xml][name_index]") {
    constexpr int N = 300;
    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    std::vector<helix::Subject> subjects(N);
    std::vector<std::string> names;
    for (int i = 0; i < N; ++i) {
        names.push_back("name_index_subj_" + std::to_string(i));
        subjects[i].init_int(i);
        ++expected;
        SAMPLE_REQUIRE(samples,
                       lv_xml_register_subject(nullptr, names[i].c_str(), &subjects[i]) ==
                           LV_RESULT_OK,
                       names[i]);
    }

    for (int i = 0; i < N; i += 3) {
        ++expected;
        SAMPLE_REQUIRE(samples,
                       lv_xml_unregister_subject(nullptr, names[i].c_str()) == LV_RESULT_OK,
                       names[i]);
    }
    for (int i = 0; i < N; ++i) {
        ++expected;
        SAMPLE_CHECK(samples,
                     lv_xml_get_subject(nullptr, names[i].c_str()) ==
                         (i % 3 == 0 ? nullptr : &subjects[i]),
                     names[i]);
    }

    // Re-registering a live name repoints it rather than adding a second record.
    helix::Subject replacement;
    replacement.init_int(-1);
    REQUIRE(lv_xml_register_subject(nullptr, names[1].c_str(), &replacement) == LV_RESULT_OK);
    CHECK(lv_xml_get_subject(nullptr, names[1].c_str()) == &replacement);
    REQUIRE(lv_xml_unregister_subject(nullptr, names[1].c_str()) == LV_RESULT_OK);
    CHECK(lv_xml_get_subject(nullptr, names[1].c_str()) == nullptr);

    for (int i = 0; i < N; i += 3) {
        ++expected;
        SAMPLE_REQUIRE(samples,
                       lv_xml_register_subject(nullptr, names[i].c_str(), &subjects[i]) ==
                           LV_RESULT_OK,
                       names[i]);
    }
    for (int i = 0; i < N; ++i) {
        ++expected;
        SAMPLE_CHECK(samples,
                     lv_xml_get_subject(nullptr, names[i].c_str()) ==
                         (i == 1 ? nullptr : &subjects[i]),
                     names[i]);
    }

    samples.done(expected);

    for (int i = 0; i < N; ++i) {
        lv_xml_unregister_subject(nullptr, names[i].c_str());
        subjects[i].reset();
    }
}

TEST_CASE("globals consts resolve through the index after registration and update",
          "[xml][name_index]") {
    constexpr int N = 200;
    for (int i = 0; i < N; ++i) {
        const std::string name = "name_index_const_" + std::to_string(i);
        const std::string value = std::to_string(i * 7);
        REQUIRE(lv_xml_register_const(nullptr, name.c_str(), value.c_str()) == LV_RESULT_OK);
    }
    REQUIRE(lv_xml_update_const(nullptr, "name_index_const_42", "updated") == LV_RESULT_OK);

    for (int i = 0; i < N; ++i) {
        const std::string name = "name_index_const_" + std::to_string(i);
        const char* got = lv_xml_get_const(nullptr, name.c_str());
        INFO(name);
        REQUIRE(got != nullptr);
        CHECK(std::string(got) == (i == 42 ? std::string("updated") : std::to_string(i * 7)));
    }
    CHECK(lv_xml_get_const_silent(nullptr, "name_index_const_missing") == nullptr);
}

TEST_CASE_METHOD(LVGLTestFixture, "animations pref drives the XML transition scale",
                 "[xml][transition]") {
    lv_subject_t* pref = helix::ui::animations_pref_subject(nullptr);
    REQUIRE(pref != nullptr);

    /* lv_subject_set_int notifies observers synchronously on the calling
     * thread, so no timer pump is needed here. */
    lv_subject_set_int(pref, 1);
    REQUIRE(lv_xml_get_transition_scale() == 256);

    lv_subject_set_int(pref, 0);
    REQUIRE(lv_xml_get_transition_scale() == 0);
}

// A component scope must outlive every widget still using its styles.
//
// Widgets hold RAW `lv_style_t*` into their scope's `style_ll`. Re-registering a
// component replaces its scope and retires the old one, so a widget that
// outlived its view root - reparented onto a layer, or an overlay left standing -
// is pointing into freed storage the moment that scope is released.

TEST_CASE("a widget on a layer keeps its component scope alive", "[xml][style][lifetime]") {
    XMLTestFixture fixture;

    REQUIRE(lv_xml_register_component_from_data("scope_probe", kScopeFixtureXml) == LV_RESULT_OK);

    auto* root = static_cast<lv_obj_t*>(lv_xml_create(lv_screen_active(), "scope_probe", nullptr));
    REQUIRE(root != nullptr);
    lv_obj_t* child = lv_obj_find_by_name(root, "probe_child");
    REQUIRE(child != nullptr);

    const lv_style_t* style = first_style_of(child);
    REQUIRE(style != nullptr);
    REQUIRE(style->sentinel == LV_STYLE_SENTINEL_VALUE);

    // The production path that strands a widget: safe_clean_children() parks each
    // child on lv_layer_top() and hands it to lv_obj_delete_async(). Nothing here
    // pumps LVGL, so the child stays there - still holding the scope's style -
    // while instance_cnt falls to zero with the view root.
    helix::ui::safe_clean_children(root);
    CHECK(lv_obj_get_parent(child) == lv_layer_top());
    lv_obj_delete(root);

    // Replacing the component retires the scope that owns `style`.
    REQUIRE(lv_xml_register_component_from_data("scope_probe", kScopeFixtureXml) == LV_RESULT_OK);

    // Freeing it would leave this pointer dangling. LVGL stamps every live style
    // with the sentinel, so a freed-and-reused one reads as anything else.
    CHECK(style->sentinel == LV_STYLE_SENTINEL_VALUE);

    // And the style must still be usable, not merely unreclaimed.
    lv_style_value_t v{};
    CHECK(lv_style_get_prop(style, LV_STYLE_PAD_TOP, &v) == LV_STYLE_RES_FOUND);
    CHECK(v.num == 7);

    lv_obj_delete(child);
}
