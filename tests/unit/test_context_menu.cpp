// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_ams_context_menu.h"
#include "ui_ams_selector_menu.h"
#include "ui_button.h"
#include "ui_context_menu.h"
#include "ui_printer_switch_menu.h"

#include "../lvgl_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/layout_manager_test_access.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "config.h"
#include "layout_manager.h"
#include "lvgl.h"
#include "test_helpers/afc_wire.h"
#include "theme_manager.h"
#include "translation_loader.h"

#include <algorithm>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

// Placement rules for context-menu cards
//
// The clamp order is load-bearing: the low edge is clamped last, so an oversized
// card overflows off the bottom instead of losing its header off the top.

using helix::ui::ContextMenu;
using AnchorMode = ContextMenu::AnchorMode;
using AnchorAlign = ContextMenu::AnchorAlign;

namespace {

constexpr int32_t kMargin = 10;
constexpr int32_t kGap = 4;

} // namespace

TEST_CASE("compute_card_pos: below-anchor and click-point placement", "[context-menu][position]") {
    constexpr auto kBelow = AnchorMode::BelowAnchor;
    constexpr auto kClick = AnchorMode::ClickPoint;
    constexpr auto kCenter = AnchorAlign::Center;
    struct Row {
        const char* name;
        AnchorMode mode;
        AnchorAlign align;
        lv_point_t card;
        lv_area_t anchor;
        int32_t x;
        int32_t y;
    };
    const Row rows[] = {
        {"centred under the anchor", kBelow, kCenter, {80, 60}, {100, 100, 200, 140}, 110, 144},
        {"left-aligned", kBelow, AnchorAlign::Left, {80, 60}, {100, 100, 200, 140}, 100, 144},
        {"flips above near the bottom", kBelow, kCenter, {80, 60}, {100, 400, 200, 440}, 110, 336},
        {"flush with the bottom edge stays",
         kBelow,
         kCenter,
         {80, 60},
         {100, 100, 200, 406},
         110,
         410},
        {"clamps at the left edge", kBelow, kCenter, {80, 60}, {0, 100, 20, 140}, kMargin, 144},
        {"clamps at the right edge", kBelow, kCenter, {80, 60}, {760, 100, 800, 140}, 710, 144},
        {"hangs off the pointer", kClick, kCenter, {80, 60}, {100, 100, 100, 100}, 90, 90},
        {"mirrors at a right-edge click", kClick, kCenter, {80, 60}, {780, 100, 780, 100}, 710, 90},
        {"slides up, never flips", kClick, kCenter, {80, 60}, {100, 460, 100, 460}, 90, 410},
        {"too tall keeps its top", kBelow, kCenter, {80, 500}, {100, 100, 200, 140}, 110, kMargin},
        {"too wide keeps its left", kBelow, kCenter, {900, 60}, {100, 100, 200, 140}, kMargin, 144},
        {"oversized at a click",
         kClick,
         kCenter,
         {900, 500},
         {400, 240, 400, 240},
         kMargin,
         kMargin},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const lv_point_t pos = ContextMenu::compute_card_pos(row.card, row.anchor, {800, 480},
                                                             kMargin, kGap, row.mode, row.align);
        CHECK(pos.x == row.x);
        CHECK(pos.y == row.y);
    }
}

// AroundAnchor

namespace {

using AnchorSide = ContextMenu::AnchorSide;

struct Placed {
    lv_point_t pos;
    AnchorSide side;
};

Placed around(lv_point_t card, lv_area_t anchor, lv_point_t bounds, int32_t margin, int32_t gap) {
    AnchorSide side = AnchorSide::Over;
    const lv_point_t pos = ContextMenu::compute_card_pos(
        card, anchor, bounds, margin, gap, AnchorMode::AroundAnchor, AnchorAlign::Center, &side);
    return {pos, side};
}

/// A tile at (x, y), w by h, as inclusive LVGL coordinates.
lv_area_t tile(int32_t x, int32_t y, int32_t w, int32_t h) {
    return {x, y, x + w - 1, y + h - 1};
}

// The home grid's breakpoints: Medium 800x480 (card 180x138, margin 10, gap
// 5) and Micro 480x272 (card 120x84, margin 6, gap 2).
constexpr lv_point_t kMedium{800, 480};
constexpr lv_point_t kMediumCard{180, 138};
constexpr lv_point_t kMicro{480, 272};
constexpr lv_point_t kMicroCard{120, 84};

} // namespace

TEST_CASE("compute_card_pos: an around-anchored card takes the first side with room",
          "[context-menu][position]") {
    struct Row {
        const char* name;
        bool micro;
        lv_area_t tile;
        AnchorSide side;
        int32_t x;
        int32_t y;
    };
    const Row rows[] = {
        {"below when it fits", false, tile(560, 7, 114, 113), AnchorSide::Below, 527, 125},
        {"above when below overflows", true, tile(46, 136, 286, 132), AnchorSide::Above, 129, 50},
        {"left, top-aligned, at the right edge", false, tile(560, 125, 233, 348), AnchorSide::Left,
         375, 125},
        {"right comes before left", false, tile(7, 125, 233, 348), AnchorSide::Right, 245, 125},
        {"over a tile that fills the screen", true, tile(0, 0, 480, 272), AnchorSide::Over, 180,
         94},
        {"clamped along its side at a corner", true, tile(406, 4, 70, 64), AnchorSide::Below, 354,
         70},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const Placed p = row.micro ? around(kMicroCard, row.tile, kMicro, 6, 2)
                                   : around(kMediumCard, row.tile, kMedium, 10, 5);
        CHECK(p.side == row.side);
        CHECK(p.pos.x == row.x);
        CHECK(p.pos.y == row.y);
    }
}

// side_of_anchor + compute_caret

namespace {

using CaretPlacement = ContextMenu::CaretPlacement;

constexpr int32_t kRadius = 8;
constexpr int32_t kCaret = 8;
// Closest the caret's centre may come to either end of an edge.
constexpr int32_t kInset = kRadius + kCaret;

/// A card at (x, y), w by h, placed against @p anchor; side read off the geometry.
CaretPlacement caret_for(lv_area_t card, lv_area_t anchor) {
    return ContextMenu::compute_caret(card, anchor, ContextMenu::side_of_anchor(card, anchor),
                                      kRadius, kCaret);
}

} // namespace

TEST_CASE("compute_caret: follows the anchor's middle, clear of the card's corners",
          "[context-menu][caret]") {
    // A tall tile; cards beside it are top-aligned.
    const lv_area_t tall = tile(560, 125, 233, 348);
    struct Row {
        const char* name;
        lv_area_t card;
        lv_area_t anchor;
        AnchorSide side;
        int32_t offset;
    };
    const Row rows[] = {
        {"below", tile(250, 260, 200, 100), tile(300, 200, 60, 40), AnchorSide::Below, 79},
        {"above", tile(250, 80, 200, 100), tile(300, 200, 60, 40), AnchorSide::Above, 79},
        {"left end", tile(100, 100, 200, 80), tile(98, 60, 6, 20), AnchorSide::Below, kInset},
        {"right end", tile(100, 100, 200, 80), tile(296, 60, 6, 20), AnchorSide::Below,
         200 - 1 - kInset},
        // The anchor lies wholly beyond the card's span: the nearer end.
        {"anchor past the right", tile(400, 100, 200, 80), tile(700, 20, 60, 40), AnchorSide::Below,
         200 - 1 - kInset},
        {"anchor past the left", tile(400, 100, 200, 80), tile(10, 300, 60, 40), AnchorSide::Above,
         kInset},
        {"left edge, past the bottom", tile(375, 125, 180, 138), tall, AnchorSide::Left,
         138 - 1 - kInset},
        {"right edge", tile(10, 200, 180, 300), tile(0, 250, 5, 21), AnchorSide::Right, 60},
        {"an edge too short for the inset", tile(100, 100, 24, 80), tile(90, 60, 10, 10),
         AnchorSide::Below, 12},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const CaretPlacement p = caret_for(row.card, row.anchor);
        CHECK(p.side == row.side);
        CHECK(p.offset == row.offset);
    }

    // No caret over the anchor, or with no caret size.
    const CaretPlacement over = caret_for(tile(100, 100, 200, 100), tile(150, 120, 20, 20));
    CHECK(over.side == AnchorSide::Over);
    CHECK_FALSE(over.visible());
    CHECK_FALSE(ContextMenu::compute_caret(tile(0, 0, 10, 10), tile(0, 20, 10, 10),
                                           AnchorSide::Above, kRadius, 0)
                    .visible());
}

// Every context menu resolves the card and header the C++ reaches for
//
// ContextMenu looks the card up by the name menu_card_name() returns; a
// component that does not produce it still appears, unpositioned, with only a
// log line to say so. Several menus cannot be opened under the mock.

namespace {

// Every context menu component, including those with no reachable mock state.
constexpr const char* kMenus[] = {
    "thermistor_configure_picker",
    "unit_tile_configure_card",
    "thermistor_sensor_picker",
    "fan_picker",
    "led_picker",
    "fan_stack_picker",
    "power_device_picker",
    "tool_switcher_picker",
    "printer_switch_menu",
    "ams_selector_menu",
    "spoolman_context_menu",
    "belt_retest_menu",
    "ams_context_menu",
    "text_edit_menu",
    "clock_face_picker",
};

} // namespace

TEST_CASE_METHOD(XMLTestFixture, "context menus: every one resolves its card and close button",
                 "[xml][context-menu][sweep]") {
    for (const char* menu : kMenus) {
        INFO("component: " << menu);
        REQUIRE(register_component(menu));

        lv_obj_t* backdrop = create_component(menu, nullptr);
        REQUIRE(backdrop != nullptr);
        lv_obj_update_layout(backdrop);

        // The name ContextMenu::menu_card_name() defaults to. Without it the menu
        // is created but never positioned.
        lv_obj_t* card = lv_obj_find_by_name(backdrop, "context_menu");
        REQUIRE(card != nullptr);

        // The card must be a real box, not a collapsed one - a card that resolved
        // but measured 0x0 would satisfy a pointer check and still show nothing.
        CHECK(lv_obj_get_width(card) > 0);
        CHECK(lv_obj_get_height(card) > 0);

        // The shared dismiss affordance. Its absence is how a menu ends up with
        // backdrop-tap as its only exit, which is the complaint that started this.
        lv_obj_t* close = lv_obj_find_by_name(backdrop, "btn_close");
        REQUIRE(close != nullptr);
        CHECK_FALSE(lv_obj_is_hidden(close));

        lv_obj_delete(backdrop);
    }
}

TEST_CASE_METHOD(XMLTestFixture, "selector menu: the servo row shows only on a linear selector",
                 "[xml][context-menu][ams]") {
    REQUIRE(register_component("ams_selector_menu"));
    AmsBackendMock linear(4); // a Happy Hare style selector
    helix::test::StartedAfc<> hub;
    REQUIRE(linear.get_topology() == PathTopology::LINEAR);
    REQUIRE(hub.get_topology() == PathTopology::HUB);
    // The row's subject outlives each show, so each menu must set its own.
    for (AmsBackend* backend : {static_cast<AmsBackend*>(&hub), static_cast<AmsBackend*>(&linear),
                                static_cast<AmsBackend*>(&hub)}) {
        helix::ui::AmsSelectorMenu menu;
        REQUIRE(menu.show_at(test_screen(), test_screen(), {0, 0}, backend));
        lv_obj_t* row = lv_obj_find_by_name(test_screen(), "servo_row");
        REQUIRE(row != nullptr);
        CHECK(lv_obj_is_hidden(row) == (backend == &hub));
        menu.hide();
        process_lvgl(20);
    }
}

// A `fit_content` context menu is as wide as its rows, within the screen.
//
// The printer switch menu is the live case: its rows are `width="100%"`, which a
// `width="content"` card ignores when sizing itself (`w_ignore_size`), so the
// card has to be told how wide its names are.

using CardWidth = ContextMenu::CardWidth;

// PrinterSwitchMenu

namespace {

class SwitchMenuFixture : public XMLTestFixture {
  public:
    SwitchMenuFixture() {
        REQUIRE(register_component("components/printer_switch_row"));
        REQUIRE(register_component("printer_switch_menu"));

        // Placement follows the app's layout, so no other test's layout may leak in.
        LayoutManagerTestAccess::reset(helix::LayoutManager::instance());

        cfg_ = helix::Config::get_instance();
        saved_data_ = helix::ConfigTestAccess::data(*cfg_);
        saved_active_ = helix::ConfigTestAccess::active_printer_id(*cfg_);

        // A badge-sized anchor at the bottom of the left navbar.
        badge_ = lv_obj_create(test_screen());
        lv_obj_set_size(badge_, 60, 60);
    }

    ~SwitchMenuFixture() override {
        menu_.hide();
        process_lvgl(20);
        helix::ConfigTestAccess::data(*cfg_) = saved_data_;
        helix::ConfigTestAccess::active_printer_id(*cfg_) = saved_active_;
        LayoutManagerTestAccess::reset(helix::LayoutManager::instance());
        lv_translation_set_language(helix::ui::kIdentityLocale);
    }

    /// Initialise LayoutManager as Application does, optionally under a --layout override.
    static void set_layout(int w, int h, const char* override_name = "") {
        helix::LayoutManager::instance().set_override(override_name);
        helix::LayoutManager::instance().init(w, h);
    }

    static int32_t margin() {
        return theme_manager_get_spacing("space_md");
    }

    void set_printers(const std::vector<std::string>& names) {
        nlohmann::json data;
        data["config_version"] = 3;
        data["active_printer_id"] = "p0";
        for (size_t i = 0; i < names.size(); i++) {
            data["printers"]["p" + std::to_string(i)]["printer_name"] = names[i];
        }
        helix::ConfigTestAccess::data(*cfg_) = data;
        helix::ConfigTestAccess::active_printer_id(*cfg_) = "p0";
    }

    lv_obj_t* show() {
        lv_obj_update_layout(test_screen());
        menu_.show(test_screen(), badge_);
        lv_obj_t* card = lv_obj_find_by_name(test_screen(), "context_menu");
        REQUIRE(card != nullptr);
        lv_obj_update_layout(card);
        return card;
    }

    /// Text the printer_name label of row @p id draws: dotted text carries the dots.
    std::string drawn_name(const char* id) {
        lv_obj_t* list = lv_obj_find_by_name(test_screen(), "printer_list");
        REQUIRE(list != nullptr);
        lv_obj_t* row = lv_obj_find_by_name(list, id);
        REQUIRE(row != nullptr);
        lv_obj_t* label = lv_obj_find_by_name(row, "printer_name");
        REQUIRE(label != nullptr);
        return lv_label_get_text(label);
    }

    static void check_on_screen(lv_obj_t* card) {
        lv_area_t a;
        lv_obj_get_coords(card, &a);
        const int32_t w = lv_display_get_horizontal_resolution(lv_display_get_default());
        const int32_t h = lv_display_get_vertical_resolution(lv_display_get_default());
        INFO("card (" << a.x1 << "," << a.y1 << ")-(" << a.x2 << "," << a.y2 << ") in " << w << "x"
                      << h);
        CHECK(a.x1 >= 0);
        CHECK(a.y1 >= 0);
        CHECK(a.x2 < w);
        CHECK(a.y2 < h);
    }

    helix::Config* cfg_ = nullptr;
    helix::ui::PrinterSwitchMenu menu_;
    lv_obj_t* badge_ = nullptr;

  private:
    nlohmann::json saved_data_;
    std::string saved_active_;
};

} // namespace

TEST_CASE_METHOD(SwitchMenuFixture,
                 "Printer switch menu: on a portrait screen it opens above the navbar badge",
                 "[context_menu][fit][printer_switch]") {
    ScopedResolution portrait(lv_display_get_default(), 480, 800);
    lv_obj_set_size(test_screen(), 480, 800);
    const std::string name = "Voron 2.4 350 (Enclosure Build)";
    const std::string endless(90, 'W');
    lv_obj_t* card = nullptr;
    auto show_at = [&](int32_t badge_x, const std::vector<std::string>& names) {
        set_printers(names);
        lv_obj_set_pos(badge_, badge_x, 730);
        card = show();
    };
    SECTION("badge at the right: wider than half, both names whole") {
        show_at(410, {name, "FlashForge Adventurer 5M Pro"});
        CHECK(lv_obj_get_width(card) > 240);
        CHECK(drawn_name("p0") == name);
        CHECK(drawn_name("p1") == "FlashForge Adventurer 5M Pro");
    }
    SECTION("badge at the right: a long name stops at the side margins") {
        show_at(410, {endless});
        CHECK(lv_obj_get_width(card) == 480 - 2 * margin());
        CHECK(drawn_name("p0") != endless);
    }
    SECTION("badge in the left half") {
        set_layout(480, 800);
        show_at(10, {name});
    }
    check_on_screen(card);
    lv_area_t c;
    lv_area_t b;
    lv_obj_get_coords(card, &c);
    lv_obj_get_coords(badge_, &b);
    CHECK(c.y2 < b.y1);
    CHECK(c.x2 >= b.x1);
}

TEST_CASE_METHOD(SwitchMenuFixture,
                 "Printer switch menu: a translated Add Printer button fits on one line",
                 "[context_menu][fit][printer_switch]") {
    helix::ui::ensure_translation_loaded("fr");
    lv_translation_set_language("fr");
    REQUIRE(std::string(lv_tr("+ Add Printer")) != "+ Add Printer");

    set_printers({"K1"});
    lv_obj_set_pos(badge_, 10, 400);
    lv_obj_t* card = show();
    lv_obj_t* add_label = ui_button_get_label(lv_obj_find_by_name(card, "btn_add_printer"));
    REQUIRE(add_label != nullptr);
    REQUIRE(std::string(lv_label_get_text(add_label)) == lv_tr("+ Add Printer"));
    const lv_font_t* font = lv_obj_get_style_text_font(add_label, LV_PART_MAIN);
    REQUIRE(font != nullptr);
    CHECK(lv_obj_get_height(add_label) == lv_font_get_line_height(font));
    CHECK(lv_obj_get_width(card) > 160);
}

// Context menu rows are tappable across their column, and the card fits the screen.
//
// LVGL flex has no cross-axis stretch, and `width="100%"` drops a child out of
// its parent's content width, so the menu code sizes rows and places the card.

using namespace helix;

namespace {

// Drives the base-class show path against a real menu layout. The AMS menu is
// used because it has the widest mix of row lengths ("Load" vs "Spool Info") and
// is the one that overflows a real panel.
class BareContextMenu : public helix::ui::ContextMenu {
    HELIX_CONTEXT_MENU_KIND(BareContextMenu)

  protected:
    const char* xml_component_name() const override {
        return "ams_context_menu";
    }
    const char* menu_card_name() const override {
        return "context_menu";
    }
};

// Stands in for external-spool mode at the base-class contract: every action in
// the Filament group is hidden before the card is measured.
class EmptyFilamentColumnMenu : public BareContextMenu {
    // Not required to compile, the base already satisfies the pure virtual, but
    // active_as<> matches on the exact tag, so a derived menu must claim its own.
    HELIX_CONTEXT_MENU_KIND(EmptyFilamentColumnMenu)

  protected:
    void on_created(lv_obj_t* menu) override {
        // btn_preload and btn_clear_error are bound to subjects that outlive a test, so
        // they are hidden here rather than left to those subjects' current values.
        for (const char* name :
             {"btn_load", "btn_unload", "btn_purge", "btn_gate_check", "btn_preload",
              "btn_load_measured", "btn_clear_error", "btn_mount", "btn_park"}) {
            if (lv_obj_t* btn = lv_obj_find_by_name(menu, name))
                lv_obj_set_hidden(btn, true);
        }
    }
};

bool is_tappable(lv_obj_t* row) {
    return row && !lv_obj_is_hidden(row) && lv_obj_is_clickable(row) && lv_obj_get_height(row) >= 8;
}

lv_obj_t* show_and_get_card(helix::ui::ContextMenu& menu, lv_obj_t* screen) {
    menu.set_click_point({100, 100});
    REQUIRE(menu.show_near_widget(screen, 0, screen));
    lv_obj_t* card = lv_obj_find_by_name(screen, "context_menu");
    REQUIRE(card != nullptr);
    lv_obj_update_layout(card);
    return card;
}

class RowWidthFixture : public XMLTestFixture {
  public:
    RowWidthFixture() {
        REQUIRE(register_component("ams_context_menu"));
        AmsState::instance().init_subjects(true);
        helix::ui::AmsContextMenu::init_subjects();
    }
};

} // namespace

// Stacked one above the other, the groups share one width: a row in the narrower
// group ("Load") must still reach the card's far edge, or a tap on its right end
// lands in dead space beside it.
TEST_CASE_METHOD(RowWidthFixture, "context menu: stacked groups' rows span the whole card",
                 "[ui][context_menu]") {
    ScopedResolution tall(lv_display_get_default(), 800, 1280);

    // Show Preload and Clear Error as well, so the narrower group holds four rows
    // whatever the other lane rows' defaults are.
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_slot_preload"), 2);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_slot_clear_error"), 2);

    BareContextMenu menu;
    lv_obj_t* card = show_and_get_card(menu, test_screen());

    lv_obj_t* columns = lv_obj_find_by_name(card, "menu_columns");
    REQUIRE(columns != nullptr);
    REQUIRE(lv_obj_get_style_flex_flow(columns, LV_PART_MAIN) == LV_FLEX_FLOW_COLUMN);

    lv_area_t columns_area;
    lv_obj_get_coords(columns, &columns_area);

    int checked = 0;
    for (uint32_t i = 0; i < lv_obj_get_child_count(columns); i++) {
        lv_obj_t* col = lv_obj_get_child(columns, i);
        if (!col || lv_obj_is_hidden(col))
            continue;
        for (uint32_t r = 0; r < lv_obj_get_child_count(col); r++) {
            lv_obj_t* row = lv_obj_get_child(col, r);
            if (!is_tappable(row))
                continue;
            lv_area_t row_area;
            lv_obj_get_coords(row, &row_area);
            INFO("column " << i << " row " << r << ": x " << row_area.x1 << ".." << row_area.x2
                           << ", groups x " << columns_area.x1 << ".." << columns_area.x2);
            CHECK(row_area.x1 == columns_area.x1);
            CHECK(row_area.x2 == columns_area.x2);
            checked++;
        }
    }
    CHECK(checked >= 4);

    menu.hide();
    process_lvgl(50);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_slot_preload"), 0);
    lv_subject_set_int(lv_xml_get_subject(nullptr, "ams_slot_clear_error"), 0);
}

// A group whose actions were all hidden would otherwise render as a heading and a
// rule with nothing under them. The 1px rule is the trap here: a bare lv_obj is
// CLICKABLE by default, so a naive "has a clickable child" test keeps it alive.
TEST_CASE_METHOD(RowWidthFixture, "context menu: a column with no visible action is hidden",
                 "[ui][context_menu]") {
    // With both groups showing, both headings stay: they say which group is which.
    {
        BareContextMenu both;
        lv_obj_t* both_card = show_and_get_card(both, test_screen());
        for (const char* col_name : {"col_filament", "col_spool"}) {
            INFO("heading of " << col_name);
            lv_obj_t* col = lv_obj_find_by_name(both_card, col_name);
            REQUIRE(col != nullptr);
            REQUIRE_FALSE(lv_obj_is_hidden(col));
            lv_obj_t* col_heading = lv_obj_find_by_name(col, "col_heading");
            REQUIRE(col_heading != nullptr);
            CHECK_FALSE(lv_obj_is_hidden(col_heading));
        }
        both.hide();
        process_lvgl(50);
    }

    EmptyFilamentColumnMenu menu;
    lv_obj_t* card = show_and_get_card(menu, test_screen());

    lv_obj_t* col_filament = lv_obj_find_by_name(card, "col_filament");
    lv_obj_t* col_spool = lv_obj_find_by_name(card, "col_spool");
    REQUIRE(col_filament != nullptr);
    REQUIRE(col_spool != nullptr);

    CHECK(lv_obj_is_hidden(col_filament));
    CHECK_FALSE(lv_obj_is_hidden(col_spool));

    // The survivor is the only group left, so its heading is redundant with the card
    // header directly above it, the external-spool menu read "External Spool" and
    // then "Spool Info" one line down.
    lv_obj_t* heading = lv_obj_find_by_name(col_spool, "col_heading");
    REQUIRE(heading != nullptr);
    CHECK(lv_obj_is_hidden(heading));

    menu.hide();
    process_lvgl(50);
}
