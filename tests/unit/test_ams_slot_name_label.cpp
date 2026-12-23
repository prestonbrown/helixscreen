// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_slot_name_label.cpp
 * @brief The AMS slot card names its spool above its material: the pure decision
 * (slot_card_name() / slot_card_lines()) and the ams_slot widget painting it.
 */

#include "ui_ams_slot.h"
#include "ui_spool_canvas.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_user_edit.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_lane_state.h"
#include "ams_state.h"
#include "filament_display_name.h"
#include "helix/ui/text_metrics.h"
#include "lvgl.h"
#include "theme_manager.h"

#include <memory>
#include <string>

#include "../catch_amalgamated.hpp"

using helix::AmsBackendMock;
using helix::AmsState;
using helix::SlotInfo;
using helix::SlotStatus;
using helix::SpoolIdentity;

namespace {
lv_obj_t* create_ams_slot(lv_obj_t* parent, int slot_index) {
    const std::string index_str = std::to_string(slot_index);
    const char* attrs[] = {"slot_index", index_str.c_str(), nullptr};
    return static_cast<lv_obj_t*>(lv_xml_create(parent, "ams_slot", attrs));
}

lv_obj_t* name_label(lv_obj_t* slot) {
    lv_obj_t* label = lv_obj_find_by_name(slot, "name_label");
    REQUIRE(label != nullptr);
    return label;
}

lv_obj_t* material_label(lv_obj_t* slot) {
    lv_obj_t* label = lv_obj_find_by_name(slot, "material_label");
    REQUIRE(label != nullptr);
    return label;
}

std::string text_of(lv_obj_t* label) {
    return std::string(lv_label_get_text(label));
}

bool shown(lv_obj_t* obj) {
    return !lv_obj_is_hidden(obj);
}

/// Seed slot @p i's name/material/lane_state subjects as one sync would.
void seed_slot(int i, const char* name, const char* material,
               helix::ui::LaneState state = helix::ui::LaneState::Present) {
    auto& ams = AmsState::instance();
    lv_subject_t* name_subject = ams.get_slot_name_subject(i);
    REQUIRE(name_subject != nullptr);
    lv_subject_set_string(name_subject, name);
    lv_subject_set_string(ams.get_slot_material_subject(i), material);
    lv_subject_set_int(ams.get_slot_lane_state_subject(i), static_cast<int>(state));
}

SlotInfo named_slot(const char* spool_name, const char* color_name, const char* material) {
    SlotInfo slot;
    slot.spool_name = spool_name;
    slot.color_name = color_name;
    slot.material = material;
    return slot;
}

} // namespace

// The pure decision

TEST_CASE("slot_card_name: the brand, then Spoolman's vendor, never a color",
          "[ams][slot_name][pure]") {
    // Spool and filament names are free text that opens with a brand on one spool and a color on
    // the next; the card names every lane by its brand.
    SpoolIdentity identity;
    identity.vendor = "Overture";
    identity.filament_name = "Overture Gray ASA";
    identity.material = "ASA";

    SlotInfo slot = named_slot("Deep Gray ABS+HS", "Gray", "ASA");
    slot.product_name = "PLA+ 2.0";
    slot.brand = "eSUN";
    CHECK(helix::slot_card_name(slot, &identity) == "eSUN");
    slot.brand.clear();
    CHECK(helix::slot_card_name(slot, &identity) == "Overture");
    CHECK(helix::slot_card_name(slot, nullptr).empty());

    // The spool graphic shows the color, so no color name reaches the card, and an identity with
    // nothing a label can use is a miss.
    SlotInfo teal = named_slot("", "Medium Vibrant Teal", "PLA");
    teal.color_rgb = 0x00BCD4;
    CHECK(helix::slot_card_name(teal, nullptr).empty());
    SpoolIdentity ids_only;
    ids_only.filament_id = 7;
    ids_only.color_hex = "#00BCD4";
    CHECK(helix::slot_card_name(teal, &ids_only).empty());
}

TEST_CASE("slot_card_name: no brand, Generic, or the material names nothing",
          "[ams][slot_name][pure]") {
    struct Row {
        const char* brand;
        const char* expected;
    };
    const Row rows[] = {
        {"", ""},                       // no brand
        {"Generic", ""},                // names no maker
        {" generic ", ""},              // in any case or spacing
        {"ABS+", ""},                   // a brand spelled as the material repeats it
        {"  Polymaker  ", "Polymaker"}, // spacing normalized
    };
    for (const Row& r : rows) {
        SlotInfo slot = named_slot("Bone White", "", "ABS+");
        slot.brand = r.brand;
        CAPTURE(r.brand);
        CHECK(helix::slot_card_name(slot, nullptr) == r.expected);
    }
}

// The widget

TEST_CASE_METHOD(LVGLUITestFixture,
                 "ams_slot: the name sits over the material, repaints, and yields to a crowd",
                 "[ams][slot_name][ui]") {
    ui_ams_slot_register();
    AmsState::instance().init_subjects(true);
    seed_slot(0, "Bone White", "PETG-CF");
    seed_slot(1, "Bone White", "PLA", helix::ui::LaneState::Ghosted);

    lv_obj_t* slot = create_ams_slot(test_screen(), 0);
    REQUIRE(slot != nullptr);
    lv_obj_update_layout(test_screen());

    CHECK(shown(name_label(slot)));
    CHECK(text_of(name_label(slot)) == "Bone White");
    CHECK(text_of(material_label(slot)) == "PETG-CF");
    // Name first, material below it, both above the spool.
    lv_area_t name_a, mat_a, spool_a;
    lv_obj_get_coords(name_label(slot), &name_a);
    lv_obj_get_coords(material_label(slot), &mat_a);
    lv_obj_get_coords(lv_obj_find_by_name(slot, "spool_container"), &spool_a);
    CHECK(name_a.y2 <= mat_a.y1);
    CHECK(mat_a.y2 <= spool_a.y1);

    lv_subject_set_string(AmsState::instance().get_slot_name_subject(0), "Jet Black");
    process_lvgl(50);
    CHECK(text_of(name_label(slot)) == "Jet Black");
    CHECK(text_of(material_label(slot)) == "PETG-CF");
    // Losing the name falls back to the material line alone.
    lv_subject_set_string(AmsState::instance().get_slot_name_subject(0), "");
    process_lvgl(50);
    CHECK_FALSE(shown(name_label(slot)));
    CHECK(text_of(material_label(slot)) == "PETG-CF");
    lv_subject_set_string(AmsState::instance().get_slot_name_subject(0), "Jet Black");
    process_lvgl(50);

    // The containers learn the count after the slot is built, and the label follows on that call.
    ui_ams_slot_set_layout_info(slot, 0, 8);
    CHECK_FALSE(shown(name_label(slot)));
    CHECK(text_of(material_label(slot)) == "PETG");
    ui_ams_slot_set_layout_info(slot, 0, 4);
    CHECK(shown(name_label(slot)));
    CHECK(text_of(material_label(slot)) == "PETG-CF");

    lv_obj_t* ghost = create_ams_slot(test_screen(), 1);
    REQUIRE(ghost != nullptr);
    CHECK(shown(name_label(ghost)));
    CHECK(lv_obj_get_style_text_opa(name_label(ghost), LV_PART_MAIN) ==
          lv_obj_get_style_text_opa(material_label(ghost), LV_PART_MAIN));
    CHECK(lv_obj_get_style_text_opa(name_label(ghost), LV_PART_MAIN) < LV_OPA_COVER);

    lv_obj_delete(ghost);
    lv_obj_delete(slot);
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: a brand too wide for the slot hides its line",
                 "[ams][slot_name][ui][layout]") {
    ui_ams_slot_register();
    AmsState::instance().init_subjects(true);
    seed_slot(0, "eSUN", "PLA");

    lv_obj_t* slot = create_ams_slot(test_screen(), 0);
    REQUIRE(slot != nullptr);
    lv_obj_update_layout(test_screen());

    lv_obj_t* name = name_label(slot);
    const lv_font_t* font = lv_obj_get_style_text_font(name, LV_PART_MAIN);
    CHECK(lv_obj_get_height(name) == lv_font_get_line_height(font));
    CHECK(text_of(name) == "eSUN");
    CHECK(shown(name));

    // Far wider than the slot: the line goes rather than showing a few letters.
    const char* wide = "Polymaker PolyTerra Ambrosia Pink Matte";
    REQUIRE(helix::ui::text_width(wide, font, 0) > lv_obj_get_content_width(slot));
    lv_subject_set_string(AmsState::instance().get_slot_name_subject(0), wide);
    process_lvgl(50);
    CHECK(text_of(name).empty());
    CHECK_FALSE(shown(name));
    CHECK(text_of(material_label(slot)) == "PLA");

    // A narrower slot drops a brand that fit before.
    lv_subject_set_string(AmsState::instance().get_slot_name_subject(0), "eSUN");
    process_lvgl(50);
    REQUIRE(text_of(name) == "eSUN");
    lv_obj_set_width(slot, helix::ui::text_width("eSUN", font, 0) / 2);
    lv_obj_update_layout(test_screen());
    CHECK(text_of(name).empty());

    lv_obj_delete(slot);
}

// An empty lane's label through the real status and material observers

namespace {

lv_opa_t material_opa(lv_obj_t* slot) {
    return lv_obj_get_style_text_opa(material_label(slot), LV_PART_MAIN);
}

/// The dashed "add filament here" circle that replaces the spool on a lane with
/// no identity. Every spool style creates it.
bool placeholder_visible(lv_obj_t* slot) {
    lv_obj_t* ph = lv_obj_find_by_name(slot, "empty_placeholder");
    REQUIRE(ph != nullptr);
    return shown(ph);
}

/// A started mock in AmsState, with lane @p slot_index stripped to "never
/// assigned" (unassigned) or ejected keeping @p material (assigned). Status goes
/// through force_slot_status(): no backend's apply_user_edit() accepts it.
AmsBackendMock* install_empty_lane(int slot_index, const char* material) {
    auto& ams = AmsState::instance();
    ams.init_subjects(true);
    auto owned = std::make_unique<AmsBackendMock>(4);
    owned->set_operation_delay(0);
    AmsBackendMock* mock = owned.get();
    ams.set_backend(std::move(owned));

    SlotInfo info = mock->get_slot_info(slot_index);
    info.material = material;
    if (material[0] == '\0') {
        info.brand.clear();
        info.spool_name.clear();
        info.color_name.clear();
        info.spoolman_id = 0;
    }
    REQUIRE(helix::test::apply_edit(*mock, slot_index, info).success());
    mock->force_slot_status(slot_index, SlotStatus::EMPTY);
    ams.sync_from_backend();
    ui_spool_canvas_register();
    ui_ams_slot_register();
    return mock;
}

} // namespace

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: assigned ejected lane keeps its material, ghosted",
                 "[ams][slot]") {
    install_empty_lane(2, "PETG");
    lv_obj_t* slot = create_ams_slot(test_screen(), 2);
    REQUIRE(slot != nullptr);

    CHECK(text_of(material_label(slot)) == "PETG");
    CHECK(material_opa(slot) == LV_OPA_30);
    // A retained identity ghosts the real spool rather than swapping in the
    // placeholder.
    CHECK_FALSE(placeholder_visible(slot));

    lv_obj_delete(slot);
    AmsState::instance().clear_backends();
}

TEST_CASE_METHOD(LVGLUITestFixture, "ams_slot: an unassigned empty lane reads Empty and stays so",
                 "[ams][slot]") {
    install_empty_lane(3, "");
    lv_obj_t* slot = create_ams_slot(test_screen(), 3);
    REQUIRE(slot != nullptr);

    // Already on first paint, not the material pass's "--".
    CHECK(text_of(material_label(slot)) == std::string(lv_tr("Empty")));
    // Full strength: an unassigned lane is a named blank, not a ghost.
    CHECK(material_opa(slot) == LV_OPA_COVER);
    CHECK(placeholder_visible(slot));

    // Status and material have separate observers; a material notify leaves "Empty".
    lv_subject_t* material_subject = AmsState::instance().get_slot_material_subject(3);
    REQUIRE(material_subject != nullptr);
    lv_subject_set_string(material_subject, "PLA");
    process_lvgl(20);
    lv_subject_set_string(material_subject, "");
    process_lvgl(20);
    CHECK(text_of(material_label(slot)) == std::string(lv_tr("Empty")));

    lv_obj_delete(slot);
    AmsState::instance().clear_backends();
}
