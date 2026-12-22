// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_product_edit_modal.h"
#include "ui_modal.h"

#include "../lvgl_ui_test_fixture.h"
#include "filament_catalog.h"
#include "helix-xml/src/xml/lv_xml.h"

#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::ui::FilamentProductEditModal;

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "Two filament product modals each title themselves and offer Delete only for an edit",
    "[filament_catalog][modal]") {
    // The Filament panel and the AMS editor each keep one alive all session.
    FilamentProductEditModal add_modal;
    FilamentProductEditModal edit_modal;
    auto dialog = [](const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(ModalStack::instance().top_dialog(), name);
        REQUIRE(obj != nullptr);
        return obj;
    };
    auto title = [&dialog]() { return std::string(lv_label_get_text(dialog("dialog_title"))); };
    auto delete_shown = [&dialog]() { return !lv_obj_is_hidden(dialog("btn_secondary")); };

    // An id the shipped catalog does not hold is the user's own: it can be deleted.
    for (int round = 0; round < 2; ++round) {
        REQUIRE(edit_modal.show_for_edit(test_screen(), "test_user_only_product"));
        const std::string edit_title = title();
        CHECK_FALSE(edit_title.empty());
        CHECK(delete_shown());
        edit_modal.hide();
        process_lvgl(20);

        REQUIRE(add_modal.show_for_add(test_screen()));
        CHECK_FALSE(title().empty());
        CHECK(title() != edit_title);
        CHECK_FALSE(delete_shown());
        add_modal.hide();
        process_lvgl(20);

        // A shipped product the user never overrode has nothing to delete.
        REQUIRE(edit_modal.show_for_edit(test_screen(), "creality-cr-pla"));
        CHECK_FALSE(delete_shown());
        edit_modal.hide();
        process_lvgl(20);
    }
}

TEST_CASE_METHOD(
    LVGLUITestFixture,
    "The product edit modal shows a chamber field only with a chamber heater, prefilled",
    "[filament_catalog][modal]") {
    // A user product that names its own chamber temperature.
    nlohmann::json product = {{"id", "test_chamber_product"},
                              {"brand", "Acme"},
                              {"name", "Hot ASA"},
                              {"type", "ASA"},
                              {"chamber", 61},
                              {"source", "user"}};
    auto products = helix::printer::FilamentCatalog::load_user_products();
    helix::printer::FilamentCatalog::upsert_product(products, product);
    REQUIRE(helix::printer::FilamentCatalog::save_user_products(products));

    lv_subject_t* has_heater = lv_xml_get_subject(nullptr, "printer_has_chamber_heater");
    REQUIRE(has_heater != nullptr);

    FilamentProductEditModal modal;
    auto field = []() {
        lv_obj_t* f = lv_obj_find_by_name(ModalStack::instance().top_dialog(), "field_chamber");
        REQUIRE(f != nullptr);
        return f;
    };

    SECTION("with a chamber heater") {
        lv_subject_set_int(has_heater, 1);
        REQUIRE(modal.show_for_edit(test_screen(), "test_chamber_product"));
        process_lvgl(20);
        CHECK_FALSE(lv_obj_is_hidden(lv_obj_get_parent(field())));
        CHECK(std::string(lv_textarea_get_text(field())) == "61");
        modal.hide();
    }
    SECTION("without a chamber heater") {
        lv_subject_set_int(has_heater, 0);
        REQUIRE(modal.show_for_edit(test_screen(), "test_chamber_product"));
        process_lvgl(20);
        CHECK(lv_obj_is_hidden(lv_obj_get_parent(field()))); // the column carries the flag
        modal.hide();
    }
    process_lvgl(20);

    products = helix::printer::FilamentCatalog::load_user_products();
    helix::printer::FilamentCatalog::remove_product(products, "test_chamber_product");
    helix::printer::FilamentCatalog::save_user_products(products);
}

TEST_CASE_METHOD(LVGLUITestFixture,
                 "A chamber entry of 0 or below saves as 0 and survives reopening",
                 "[filament_catalog][modal]") {
    using helix::printer::FilamentCatalog;
    const auto stored_chamber = [] {
        for (const auto& p : FilamentCatalog::load_user_products()) {
            if (p.value("id", "") == "test_chamber_low") {
                return p.value("chamber", -1);
            }
        }
        return -2;
    };
    const auto save = [this] {
        lv_obj_t* dlg = ModalStack::instance().top_dialog();
        lv_obj_send_event(lv_obj_find_by_name(dlg, "btn_primary"), LV_EVENT_CLICKED, nullptr);
        process_lvgl(20);
    };
    for (const char* entry : {"0", "-18"}) {
        CAPTURE(entry);
        FilamentProductEditModal modal;
        REQUIRE(modal.show_for_add(test_screen()));
        process_lvgl(20);
        lv_obj_t* dlg = ModalStack::instance().top_dialog();
        lv_textarea_set_text(lv_obj_find_by_name(dlg, "field_id"), "test_chamber_low");
        lv_textarea_set_text(lv_obj_find_by_name(dlg, "field_chamber"), entry);
        save();
        CHECK(stored_chamber() == 0);

        REQUIRE(modal.show_for_edit(test_screen(), "test_chamber_low"));
        process_lvgl(20);
        lv_obj_t* field = lv_obj_find_by_name(ModalStack::instance().top_dialog(), "field_chamber");
        REQUIRE(field != nullptr);
        CHECK(std::string(lv_textarea_get_text(field)) != "");
        save();
        CHECK(stored_chamber() == 0);

        auto products = FilamentCatalog::load_user_products();
        FilamentCatalog::remove_product(products, "test_chamber_low");
        FilamentCatalog::save_user_products(products);
    }
}
