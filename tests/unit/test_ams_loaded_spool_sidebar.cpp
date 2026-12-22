// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_loaded_spool_sidebar.cpp
 * @brief The AMS sidebar: the loaded card's spool takes the loaded filament's color and
 *        fill, and at 480x320 the action labels stay inside their buttons.
 */

#include "ui_ams_sidebar.h"
#include "ui_ams_slot.h"
#include "ui_button.h"
#include "ui_bypass_spool_widget.h"
#include "ui_filament_path_canvas.h"
#include "ui_panel_ams.h"
#include "ui_spool_canvas.h"

#include "../test_fixtures.h"
#include "../test_helpers/afc_wire.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/scoped_geometry.h"
#include "../test_helpers/u1_wire.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "lvgl.h"
#include "settings_manager.h"
#include "translation_loader.h"

#include <cmath>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

constexpr std::pair<const char*, const char*> kAmsComponents[] = {
    {"ams_unit_detail", "A:ui_xml/components/ams_unit_detail.xml"},
    {"ams_loaded_card", "A:ui_xml/components/ams_loaded_card.xml"},
    {"ams_environment_indicator", "A:ui_xml/components/ams_environment_indicator.xml"},
    {"ams_env_pill", "A:ui_xml/components/ams_env_pill.xml"},
    {"ams_sidebar", "A:ui_xml/components/ams_sidebar.xml"},
    {"ams_panel", "A:ui_xml/ams_panel.xml"},
};

void register_ams_widgets_and_xml_once() {
    static bool done = false;
    if (done) {
        return;
    }
    ui_spool_canvas_register();
    ui_ams_slot_register();
    ui_filament_path_canvas_register();
    helix::ui::AmsOperationSidebar::register_callbacks_static();
    for (const auto& [name, path] : kAmsComponents) {
        (void)name;
        lv_xml_register_component_from_file(path);
    }
    done = true;
}

/// Registers the AMS components again, so their styles take the design tokens
/// of the current geometry. A component resolves its tokens when it is
/// registered, and the first registration in the process may have run at
/// another size.
void reregister_ams_components() {
    register_ams_widgets_and_xml_once();
    for (const auto& [name, path] : kAmsComponents) {
        lv_xml_component_unregister(name);
        lv_xml_register_component_from_file(path);
    }
}

/// Re-registers the AMS components when it goes out of scope. Declared before a
/// ScopedGeometry, it runs after that geometry is restored.
class ReregisterAmsComponentsOnExit {
  public:
    ReregisterAmsComponentsOnExit() = default;
    ~ReregisterAmsComponentsOnExit() {
        reregister_ams_components();
    }
    ReregisterAmsComponentsOnExit(const ReregisterAmsComponentsOnExit&) = delete;
    ReregisterAmsComponentsOnExit& operator=(const ReregisterAmsComponentsOnExit&) = delete;
};

uint32_t rgb(lv_color_t c) {
    return lv_color_to_u32(c) & 0xFFFFFF;
}

// LVGL has no pack-unregister API; selecting the identity locale restores the
// English keys for whatever runs next.
class ScopedLanguage {
  public:
    ScopedLanguage() = default;
    ~ScopedLanguage() {
        lv_translation_set_language(helix::ui::kIdentityLocale);
    }
    ScopedLanguage(const ScopedLanguage&) = delete;
    ScopedLanguage& operator=(const ScopedLanguage&) = delete;
};

/// The button's own text label: the child that is not its icon.
lv_obj_t* button_label(lv_obj_t* btn) {
    lv_obj_t* label = nullptr;
    for (uint32_t i = 0; i < lv_obj_get_child_count(btn); ++i) {
        lv_obj_t* child = lv_obj_get_child(btn, static_cast<int32_t>(i));
        if (lv_obj_check_type(child, &lv_label_class) && child != ui_button_get_icon(btn)) {
            label = child;
        }
    }
    return label;
}

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "AMS sidebar paints the loaded spool's color and fill",
                 "[ui_integration][ams][loaded_card]") {
    auto mock = std::make_unique<AmsBackendMock>(4);
    REQUIRE(mock->start().success());
    mock->set_operation_delay(10);
    auto* backend = mock.get();
    {
        SlotInfo info = backend->get_slot_info(1);
        info.color_rgb = 0x2266AA;
        info.remaining_weight_g = 250.0f;
        info.total_weight_g = 1000.0f;
        REQUIRE(helix::test::apply_edit(*backend, 1, info).success());
    }

    AmsState::instance().set_backend(std::move(mock));
    AmsState::instance().init_subjects(true);
    AmsState::instance().sync_from_backend();

    register_ams_widgets_and_xml_once();
    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    panel.on_activate();
    process_lvgl(20);

    lv_obj_t* spool = lv_obj_find_by_name(panel_obj, "loaded_spool");
    REQUIRE(spool != nullptr);
    auto settle = [&]() {
        backend->wait_for_operation_thread();
        AmsState::instance().sync_from_backend();
        process_lvgl(20);
    };

    SECTION("a loaded slot: its color, filled to its remaining weight") {
        REQUIRE(backend->load_filament(1).success());
        settle();
        REQUIRE(backend->get_current_slot() == 1);
        CHECK(rgb(ui_spool_canvas_get_color(spool)) == 0x2266AA);
        CHECK(std::fabs(ui_spool_canvas_get_fill_level(spool) - 0.25f) < 0.01f);

        // Nothing loaded: an empty spool.
        REQUIRE(backend->unload_filament(1).success());
        settle();
        REQUIRE_FALSE(backend->is_filament_loaded());
        CHECK(ui_spool_canvas_get_fill_level(spool) == 0.0f);
    }

    SECTION("bypass: the external spool when one is assigned, else a full neutral spool") {
        if (backend->is_filament_loaded()) {
            REQUIRE(backend->unload_filament(backend->get_current_slot()).success());
            settle();
        }
        REQUIRE(backend->enable_bypass().success());
        settle();
        REQUIRE(backend->is_bypass_active());

        AmsState::instance().clear_external_spool_info();
        AmsState::instance().sync_from_backend();
        process_lvgl(20);
        CHECK(ui_spool_canvas_get_fill_level(spool) == 1.0f);

        SlotInfo ext;
        ext.color_rgb = 0xCC3311;
        ext.material = "PETG";
        ext.remaining_weight_g = 600.0f;
        ext.total_weight_g = 1000.0f;
        helix::AmsStateTestAccess::seed_external_spool(ext);
        AmsState::instance().sync_from_backend();
        process_lvgl(20);
        CHECK(rgb(ui_spool_canvas_get_color(spool)) == 0xCC3311);
        CHECK(std::fabs(ui_spool_canvas_get_fill_level(spool) - 0.6f) < 0.01f);

        AmsState::instance().clear_external_spool_info();
        REQUIRE(backend->disable_bypass().success());
        settle();
    }

    panel.on_deactivate(DeactivateReason::NavigateAway);
    panel.clear_panel_reference();
    lv_obj_delete(panel_obj);
    process_lvgl(10);
    AmsState::instance().set_backend(nullptr);
}

// The Snapmaker U1's screen: two half-width cells of a 145px column, icon over label. A long
// translation ellipsizes on one line, inside its button.
TEST_CASE_METHOD(XMLTestFixture, "AMS sidebar action labels fit at 480x320",
                 "[ui_integration][ams][i18n]") {
    ReregisterAmsComponentsOnExit restore_tokens;
    helix::test::ScopedGeometry tiny(480, 320);
    reregister_ams_components();
    ScopedLanguage restore_lang;

    for (const char* lang : {"en", "de", "ru"}) {
        CAPTURE(lang);
        if (std::strcmp(lang, "en") == 0) {
            lv_translation_set_language(helix::ui::kIdentityLocale);
        } else {
            helix::ui::ensure_translation_loaded(lang);
            lv_translation_set_language(lang);
        }
        auto u1 = std::make_unique<helix::test::WiredBackend<AmsBackendSnapmaker>>();
        auto* wired = u1.get();
        AmsState::instance().set_backend(std::move(u1));
        REQUIRE(wired->start().success());
        wired->fire_status(helix::test::u1_idle_frame());
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();

        AmsPanel panel(state(), &api());
        panel.init_subjects();
        lv_obj_t* panel_obj =
            static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
        REQUIRE(panel_obj != nullptr);
        panel.setup(panel_obj, test_screen());
        panel.on_activate();
        process_lvgl(20);
        lv_obj_update_layout(test_screen());

        lv_area_t screen;
        lv_obj_get_coords(test_screen(), &screen);
        int checked = 0;
        for (const char* name :
             {"btn_unload", "btn_batch_unload", "btn_load", "btn_reset", "btn_check_gates"}) {
            CAPTURE(name);
            lv_obj_t* btn = lv_obj_find_by_name(panel_obj, name);
            REQUIRE(btn != nullptr);
            if (lv_obj_is_hidden(btn)) {
                continue;
            }
            lv_area_t outer;
            lv_obj_get_coords(btn, &outer);
            CHECK(outer.y2 <= screen.y2);
            CHECK(outer.x2 <= screen.x2);
            lv_obj_t* label = button_label(btn);
            REQUIRE(label != nullptr);
            lv_area_t inner;
            lv_obj_get_content_coords(btn, &inner);
            lv_area_t text;
            lv_obj_get_coords(label, &text);
            CHECK(text.x1 >= inner.x1);
            CHECK(text.x2 <= inner.x2);
            CHECK(text.y1 >= inner.y1);
            CHECK(text.y2 <= inner.y2);
            ++checked;
        }
        CHECK(checked >= 2);

        panel.on_deactivate(DeactivateReason::NavigateAway);
        panel.clear_panel_reference();
        lv_obj_delete(panel_obj);
        process_lvgl(10);
        AmsState::instance().set_backend(nullptr);
    }
}

TEST_CASE_METHOD(XMLTestFixture,
                 "AMS panel: the bypass spool on a virtual bypass follows the always-show setting",
                 "[ui_integration][ams][bypass][bypass-always-show]") {
    auto& settings = helix::SettingsManager::instance();
    settings.init_subjects();
    struct Restore {
        bool value;
        ~Restore() {
            helix::SettingsManager::instance().set_ams_always_show_bypass_spool(value);
        }
    } restore{settings.get_ams_always_show_bypass_spool()};
    settings.set_ams_always_show_bypass_spool(false);

    // AFC publishes a virtual bypass, here disengaged.
    AmsState::instance().init_subjects(true);
    auto afc = std::make_unique<helix::test::WiredBackend<AmsBackendAfc>>();
    auto* wired = afc.get();
    AmsState::instance().set_backend(std::move(afc));
    helix::test::bring_up_afc(*wired, helix::test::afc_boxturtle());
    AmsState::instance().sync_from_backend();
    register_ams_widgets_and_xml_once();
    AmsPanel panel(state(), &api());
    panel.init_subjects();
    lv_obj_t* panel_obj =
        static_cast<lv_obj_t*>(lv_xml_create(test_screen(), "ams_panel", nullptr));
    REQUIRE(panel_obj != nullptr);
    panel.setup(panel_obj, test_screen());
    panel.on_activate();
    process_lvgl(20);
    REQUIRE_FALSE(AmsState::instance().get_backend()->is_bypass_active());
    lv_obj_t* box = lv_obj_find_by_name(panel_obj, "bypass_spool_box");
    REQUIRE(box != nullptr);
    REQUIRE(lv_obj_is_hidden(box));

    // The Device Operations toggle changes nothing the backend publishes; the card follows it.
    settings.set_ams_always_show_bypass_spool(true);
    process_lvgl(20);
    CHECK_FALSE(lv_obj_is_hidden(box));
    settings.set_ams_always_show_bypass_spool(false);
    process_lvgl(20);
    CHECK(lv_obj_is_hidden(box));

    // The backend leaves while the panel's widgets still stand: its observers touch them.
    AmsState::instance().set_backend(nullptr);
    process_lvgl(20);
    lv_obj_delete(panel_obj);
}
