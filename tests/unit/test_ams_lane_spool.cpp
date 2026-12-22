// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// What the ams_lane_spool widget draws from AmsState's per-slot subjects. The lane
// classification itself is classify_lane() (test_ams_lane_state*.cpp).

#include "ui_ams_lane_spool.h"
#include "ui_ams_slot.h"
#include "ui_spool_canvas.h"

#include "../test_fixtures.h"
#include "../test_helpers/backend_user_edit.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_lane_state.h"
#include "ams_state.h"
#include "ams_types.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "filament_tube_stroker.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "theme_manager.h"
#include "ui/ams_drawing_utils.h"

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

lv_obj_t* make_spool(lv_obj_t* parent, int slot_index) {
    const std::string idx = std::to_string(slot_index);
    const char* attrs[] = {"slot_index", idx.c_str(), nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "ams_lane_spool", attrs));
}

lv_obj_t* part(lv_obj_t* root, const char* name) {
    lv_obj_t* o = lv_obj_find_by_name(root, name);
    REQUIRE(o != nullptr);
    return o;
}

/// The error dot is the one root child that is not the spool graphic, the
/// empty placeholder or the glow layer (it is unnamed by the drawing utils).
lv_obj_t* find_error_dot(lv_obj_t* root) {
    lv_obj_t* graphic = lv_obj_find_by_name(root, "spool_graphic");
    lv_obj_t* placeholder = lv_obj_find_by_name(root, "empty_placeholder");
    lv_obj_t* glow = lv_obj_find_by_name(root, "spool_glow");
    uint32_t n = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < n; i++) {
        lv_obj_t* child = lv_obj_get_child(root, i);
        if (child && child != graphic && child != placeholder && child != glow) {
            return child;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "ams_lane_spool: the spool follows its lane's state",
                 "[ams][lane_spool]") {
    ui_ams_lane_spool_register();
    AmsState::instance().init_subjects(true);
    lv_subject_t* state = AmsState::instance().get_slot_lane_state_subject(0);
    auto set_state = [&](helix::ui::LaneState s) {
        lv_subject_set_int(state, static_cast<int>(s));
        process_lvgl(20);
    };
    set_state(helix::ui::LaneState::Empty);
    lv_obj_t* spool = make_spool(test_screen(), 0);
    REQUIRE(spool != nullptr);
    process_lvgl(20);

    // Empty: a faint bare reel under its plus, carrying no filament.
    CHECK(lv_obj_get_style_opa(part(spool, "spool_graphic"), LV_PART_MAIN) ==
          ams_draw::kEmptyReelOpa);
    CHECK_FALSE(lv_obj_is_hidden(part(spool, "empty_placeholder")));
    helix::ui::ams_lane_spool_set_fill_level(spool, 0.8f);
    CHECK(ui_spool_canvas_get_fill_level(part(spool, "spool_graphic")) == 0.0f);

    // Ghosted: assigned but not present, so visible and dimmed.
    set_state(helix::ui::LaneState::Ghosted);
    CHECK_FALSE(lv_obj_is_hidden(part(spool, "spool_graphic")));
    CHECK(lv_obj_get_style_opa(part(spool, "spool_graphic"), LV_PART_MAIN) == ams_draw::kGhostOpa);
    CHECK(lv_obj_is_hidden(part(spool, "empty_placeholder")));

    set_state(helix::ui::LaneState::Present);
    CHECK_FALSE(lv_obj_is_hidden(part(spool, "spool_graphic")));
    CHECK(lv_obj_get_style_opa(part(spool, "spool_graphic"), LV_PART_MAIN) == LV_OPA_COVER);
    lv_obj_delete(spool);
}

TEST_CASE_METHOD(XMLTestFixture, "ams_lane_spool: fill and color follow their subjects",
                 "[ams][lane_spool]") {
    ui_ams_lane_spool_register();
    AmsState::instance().init_subjects(true);
    lv_subject_t* fill = AmsState::instance().get_slot_fill_subject(0);
    lv_subject_t* color = AmsState::instance().get_slot_color_subject(0);
    REQUIRE(fill != nullptr);
    lv_subject_set_int(fill, 50);
    lv_subject_set_int(color, 0xFF0000);

    lv_obj_t* spool = make_spool(test_screen(), 0);
    REQUIRE(spool != nullptr);
    process_lvgl(20);
    lv_obj_t* canvas = part(spool, "spool_graphic");
    REQUIRE(lv_obj_check_type(canvas, &lv_canvas_class)); // 3D style default
    CHECK(helix::ui::ams_lane_spool_get_fill_level(spool) == Catch::Approx(0.50f));
    CHECK(lv_color_eq(ui_spool_canvas_get_color(canvas), lv_color_hex(0xFF0000)));

    // A later change flows through the observer (deferred, #82).
    lv_subject_set_int(fill, 25);
    lv_subject_set_int(color, 0x0000FF);
    process_lvgl(50);
    CHECK(helix::ui::ams_lane_spool_get_fill_level(spool) == Catch::Approx(0.25f));
    CHECK(lv_color_eq(ui_spool_canvas_get_color(canvas), lv_color_hex(0x0000FF)));

    // A no-data frame must not blank a lane that already rendered a value.
    lv_subject_set_int(fill, -1);
    process_lvgl(50);
    CHECK(helix::ui::ams_lane_spool_get_fill_level(spool) == Catch::Approx(0.25f));

    // 0 paints an empty spool, with none of the bar family's visible-sliver floor.
    lv_subject_set_int(fill, 0);
    process_lvgl(50);
    CHECK(helix::ui::ams_lane_spool_get_fill_level(spool) == Catch::Approx(0.0f));

    lv_obj_delete(spool);
    lv_subject_set_int(fill, -1);
}

TEST_CASE_METHOD(XMLTestFixture, "ams_slot embeds ams_lane_spool and forwards a creation-time fill",
                 "[ams][lane_spool]") {
    ui_ams_slot_register();
    AmsState::instance().init_subjects(true);
    // The per-slot fill subject outlives tests; -1 is "no data", which leaves
    // the creation-time attribute standing.
    lv_subject_set_int(AmsState::instance().get_slot_fill_subject(0), -1);

    const char* attrs[] = {"slot_index", "0", "fill_level", "0.25", nullptr};
    auto* slot = static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_slot", attrs));
    REQUIRE(slot != nullptr);
    process_lvgl(20);

    // The embedded widget exists inside the slot's spool_container...
    lv_obj_t* spool_container = UITest::find_by_name(slot, "spool_container");
    REQUIRE(spool_container != nullptr);
    lv_obj_t* embedded = lv_obj_find_by_name(spool_container, "lane_spool");
    REQUIRE(embedded != nullptr);

    // ...and the slot's fill_level attribute reached it (a later per-slot fill
    // subject value overrides it, pinned by the fill test above).
    CHECK(helix::ui::ams_lane_spool_get_fill_level(embedded) == Catch::Approx(0.25f));
    CHECK(ui_ams_slot_get_fill_level(slot) == Catch::Approx(0.25f));

    lv_obj_delete(slot);
}

// A size change or a spool-style flip rebuilds the visual layers; the same
// size in the same style must not (the strip calls this every rebuild).
TEST_CASE_METHOD(XMLTestFixture, "ams_lane_spool: set_size rebuilds only on a real change",
                 "[ams][lane_spool]") {
    ui_ams_lane_spool_register();
    AmsState::instance().init_subjects(true);
    lv_obj_t* spool = make_spool(test_screen(), 0);
    REQUIRE(spool != nullptr);
    process_lvgl(20);
    lv_obj_t* g1 = part(spool, "spool_graphic");
    // The canvas' max width is the size it was built at; step off it by a
    // delta rather than a constant so the case cannot collide with the
    // theme's default.
    const int32_t size1 = lv_obj_get_style_max_width(g1, LV_PART_MAIN);
    const int32_t size2 = size1 + 16;

    helix::ui::ams_lane_spool_set_size(spool, size2);
    process_lvgl(20);
    lv_obj_t* g2 = part(spool, "spool_graphic");
    CHECK(g2 != g1); // resized -> rebuilt
    CHECK(lv_obj_get_style_max_width(g2, LV_PART_MAIN) == size2);

    helix::ui::ams_lane_spool_set_size(spool, size2);
    process_lvgl(20);
    CHECK(part(spool, "spool_graphic") == g2); // same size + style -> no rebuild

    helix::Config::get_instance()->set<std::string>("/ams/spool_style", "flat");
    helix::ui::ams_lane_spool_set_size(spool, size2);
    process_lvgl(20);
    lv_obj_t* g3 = part(spool, "spool_graphic");
    CHECK(g3 != g2); // style flip -> rebuilt even at the same size
    CHECK(helix::ui::spool_canvas_get_view(g3) == helix::ui::SpoolView::Front);

    lv_obj_delete(spool);
    helix::Config::get_instance()->set<std::string>("/ams/spool_style", "3d");
}

// The spool family's shared material-label rule (ams_slot and the strip's
// spool cells both render through it).
TEST_CASE("lane_material_text: the spool family's label rule", "[ams][lane_spool]") {
    using helix::ui::LaneState;
    CHECK(std::string(helix::ui::lane_material_text(LaneState::Empty, "PLA")) ==
          std::string(lv_tr("Empty")));
    CHECK(std::string(helix::ui::lane_material_text(LaneState::Ghosted, "")) == "--");
    CHECK(std::string(helix::ui::lane_material_text(LaneState::Present, "")) == "--");
    CHECK(std::string(helix::ui::lane_material_text(LaneState::Present, nullptr)) == "--");
    CHECK(std::string(helix::ui::lane_material_text(LaneState::Present, "PLA")) == "PLA");
}

namespace {
const lv_draw_buf_t* buf_of(lv_obj_t* obj) {
    if (lv_obj_check_type(obj, &lv_canvas_class))
        return lv_canvas_get_draw_buf(obj);
    return static_cast<const lv_draw_buf_t*>(lv_image_get_src(obj));
}
} // namespace

TEST_CASE_METHOD(XMLTestFixture,
                 "ams_lane_spool: a finish or multi-color change under the same color repaints",
                 "[ams][lane_spool][swatch]") {
    helix::Config::get_instance()->set<std::string>("/ams/spool_style", "flat");
    ui_ams_lane_spool_register();
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto mock = std::make_unique<AmsBackendMock>();
    auto* backend = mock.get();
    backend->set_operation_delay(0);
    ams.set_backend(std::move(mock));
    backend->start();

    SlotInfo slot = backend->get_slot_info(0);
    slot.color_rgb = 0xFF0000;
    slot.material = "PLA";
    slot.product_name.clear();
    slot.spool_name.clear();
    slot.multi_color_hexes.clear();
    helix::test::apply_edit(*backend, 0, slot);
    ams.sync_from_backend();
    lv_subject_set_int(ams.get_slot_lane_state_subject(0),
                       static_cast<int>(helix::ui::LaneState::Present));

    lv_obj_t* spool = make_spool(test_screen(), 0);
    REQUIRE(spool != nullptr);
    process_lvgl(20);
    lv_obj_t* canvas = part(spool, "spool_graphic");
    REQUIRE(helix::ui::spool_canvas_get_view(canvas) == helix::ui::SpoolView::Front);
    const lv_draw_buf_t* buf = lv_canvas_get_draw_buf(canvas);
    REQUIRE(buf != nullptr);
    auto pixels = [buf] { return std::vector<uint8_t>(buf->data, buf->data + buf->data_size); };
    const std::vector<uint8_t> plain = pixels();

    // Neither change moves the color subject.
    slot.material = "PLA Silk";
    helix::test::apply_edit(*backend, 0, slot);
    ams.sync_from_backend();
    process_lvgl(20);
    CHECK(pixels() != plain);

    const std::vector<uint8_t> silk = pixels();
    slot.multi_color_hexes = "#FF0000,#0000FF";
    helix::test::apply_edit(*backend, 0, slot);
    ams.sync_from_backend();
    process_lvgl(20);
    CHECK(pixels() != silk);

    lv_obj_delete(spool);
    backend->stop();
    ams.clear_backends();
    helix::Config::get_instance()->set<std::string>("/ams/spool_style", "3d");
}

TEST_CASE_METHOD(XMLTestFixture,
                 "ams_lane_spool: a printer switch's cleanup leaves no observer on a live subject",
                 "[ams][lane_spool]") {
    ui_ams_lane_spool_register();
    AmsState::instance().init_subjects(true);
    lv_subject_t* theme = theme_manager_get_changed_subject();
    lv_subject_t* lane_state = AmsState::instance().get_slot_lane_state_subject(0);
    REQUIRE(theme != nullptr);
    // An earlier case's spool can still be queued for deletion; its observers must
    // leave before the counts are taken, or they leave mid-measurement.
    process_lvgl(20);
    const uint32_t theme_before = lv_ll_get_len(&theme->subs_ll);
    const uint32_t lane_before = lv_ll_get_len(&lane_state->subs_ll);

    lv_obj_t* spool = make_spool(test_screen(), 0);
    REQUIRE(spool != nullptr);
    process_lvgl(20);
    REQUIRE(lv_ll_get_len(&theme->subs_ll) == theme_before + 1);
    REQUIRE(lv_ll_get_len(&lane_state->subs_ll) > lane_before);

    // Theme and AmsState subjects both outlive this cleanup here, as the theme
    // subject does across every switch.
    REQUIRE(StaticSubjectRegistry::instance().deinit_one(
        "AmsLaneSpoolWidgets", StaticSubjectRegistry::Scope::PrinterSwitch));
    CHECK(lv_ll_get_len(&theme->subs_ll) == theme_before);
    CHECK(lv_ll_get_len(&lane_state->subs_ll) == lane_before);
    lv_obj_delete(spool);
}

namespace {
/// The glow's far-halo hue: the first clearly visible pixel in from the left
/// on the middle row.
lv_color32_t glow_hue(lv_obj_t* glow) {
    const lv_draw_buf_t* buf = buf_of(glow);
    REQUIRE(buf != nullptr);
    const uint32_t mid = buf->header.h / 2;
    const auto* row = reinterpret_cast<const lv_color32_t*>(buf->data + mid * buf->header.stride);
    lv_color32_t best{};
    for (uint32_t x = 0; x < buf->header.w && best.alpha <= 20; x++)
        best = row[x];
    REQUIRE(best.alpha > 0);
    return best;
}

bool hue_is(const lv_color32_t& px, lv_color_t c) {
    return std::abs(px.red - c.red) <= 2 && std::abs(px.green - c.green) <= 2 &&
           std::abs(px.blue - c.blue) <= 2;
}
} // namespace

TEST_CASE_METHOD(XMLTestFixture, "ams_lane_spool: an error glows on the spool, else on the dot",
                 "[ams][lane_spool][highlight]") {
    ui_ams_lane_spool_register();
    AmsState& ams = AmsState::instance();
    ams.init_subjects(true);
    const auto error = ams_draw::severity_color(SlotError::Severity::ERROR);
    auto set = [&](lv_subject_t* subject, int value) {
        lv_subject_set_int(subject, value);
        process_lvgl(20);
    };
    set(ams.get_slot_lane_state_subject(0), static_cast<int>(helix::ui::LaneState::Present));
    set(ams.get_slot_error_severity_subject(0), static_cast<int>(SlotError::Severity::ERROR));
    set(ams.get_slot_has_error_subject(0), 1);
    lv_obj_t* spool = make_spool(test_screen(), 0);
    REQUIRE(spool != nullptr);
    process_lvgl(20);
    lv_obj_t* glow = part(spool, "spool_glow");
    lv_obj_t* dot = find_error_dot(spool);
    REQUIRE(dot != nullptr);

    REQUIRE_FALSE(lv_obj_is_hidden(glow));
    CHECK(hue_is(glow_hue(glow), error));
    CHECK(lv_obj_is_hidden(dot)); // the glow replaces the dot

    // No silhouette to glow around on an empty lane.
    set(ams.get_slot_lane_state_subject(0), static_cast<int>(helix::ui::LaneState::Empty));
    CHECK(lv_obj_is_hidden(glow));
    CHECK_FALSE(lv_obj_is_hidden(dot));
    CHECK(lv_color_eq(lv_obj_get_style_bg_color(dot, LV_PART_MAIN), error));

    set(ams.get_slot_lane_state_subject(0), static_cast<int>(helix::ui::LaneState::Present));
    CHECK(lv_obj_is_hidden(dot));
    CHECK_FALSE(lv_obj_is_hidden(glow));

    set(ams.get_slot_has_error_subject(0), 0);
    CHECK(lv_obj_is_hidden(glow));
    CHECK(lv_image_get_src(glow) == nullptr);
    CHECK(lv_obj_is_hidden(dot));

    // On the current lane the error outranks the accent, and hands it back.
    set(ams.get_slot_has_error_subject(0), 1);
    helix::ui::ams_lane_spool_set_highlight(spool, helix::ui::SpoolHighlight::Steady);
    process_lvgl(20);
    REQUIRE_FALSE(lv_obj_is_hidden(glow));
    CHECK(hue_is(glow_hue(glow), error));
    set(ams.get_slot_has_error_subject(0), 0);
    REQUIRE_FALSE(lv_obj_is_hidden(glow));
    CHECK(hue_is(glow_hue(glow), helix::ui::tube_accent()));

    lv_obj_delete(spool);
    set(ams.get_slot_error_severity_subject(0), static_cast<int>(SlotError::Severity::INFO));
}
