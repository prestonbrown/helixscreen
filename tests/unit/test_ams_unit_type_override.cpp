// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_ams_unit_type_override.cpp
 * @brief A unit's picked drawing (Unit Type): the resolver input, its menu, and its setting.
 */

#include "ui_ams_device_operations_overlay.h"
#include "ui_color_picker_view.h"
#include "ui_nav_manager.h"
#include "ui_panel_ams_overview.h"
#include "ui_unit_art.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/afc_wire.h"
#include "../test_helpers/ams_panel_test_access.h"
#include "../test_helpers/config_test_access.h"
#include "../ui_test_utils.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "ams_types.h"
#include "ams_unit_shell.h"
#include "ams_unit_type_menu.h"
#include "baked_art.h"
#include "config.h"
#include "core/static_panel_registry.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "settings_manager.h"
#include "src/ui/filament/unit_art_internal.h"
#include "unit_colors.h"

#include <algorithm>
#include <filesystem>
#include <optional>
#include <set>
#include <string>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::ui;

namespace {

AmsSystemInfo happy_hare_unit(const char* name, const char* model, int lanes) {
    AmsSystemInfo info;
    info.type = AmsType::HAPPY_HARE;
    AmsUnit unit;
    unit.name = name;
    unit.model = model;
    unit.slot_count = lanes;
    unit.topology = PathTopology::HUB;
    for (int i = 0; i < lanes; ++i)
        unit.slots.push_back(SlotInfo{});
    info.units.push_back(unit);
    return info;
}

std::string id_of(const tray::UnitShell* shell) {
    return shell ? shell->id : "";
}

/// Two printers, printer-a active; the config is put back as it was on the way out.
class TwoPrinterConfig {
  public:
    TwoPrinterConfig() : cfg_(Config::get_instance()) {
        saved_data_ = ConfigTestAccess::data(*cfg_);
        saved_active_ = ConfigTestAccess::active_printer_id(*cfg_);
        json data;
        data["config_version"] = kCurrentConfigVersion;
        data["active_printer_id"] = "printer-a";
        data["printers"]["printer-a"]["printer_name"] = "A";
        data["printers"]["printer-b"]["printer_name"] = "B";
        ConfigTestAccess::data(*cfg_) = data;
        ConfigTestAccess::active_printer_id(*cfg_) = "printer-a";
    }
    ~TwoPrinterConfig() {
        ConfigTestAccess::data(*cfg_) = saved_data_;
        ConfigTestAccess::active_printer_id(*cfg_) = saved_active_;
    }
    void use(const char* printer) {
        ConfigTestAccess::active_printer_id(*cfg_) = printer;
    }

  private:
    Config* cfg_;
    json saved_data_;
    std::string saved_active_;
};

} // namespace

TEST_CASE("unit type: a saved pick is the drawing only when it has art for the unit",
          "[ams][unit-type]") {
    struct Row {
        const char* model; // "Other" names no hardware
        int lanes;
        const char* pick; // "" is Automatic
        const char* drawn;
    };
    const Row rows[] = {
        {"Other", 4, "qidi_box", "qidi_box"},
        {"Other", 4, "box_turtle", "box_turtle"},
        {"Other", 4, "", ""},
        {"QIDI", 4, "", "qidi_box"},
        {"EMU", 4, "", "emu"},
        {"BoxTurtle", 6, "qidi_box", "box_turtle"}, // the QIDI Box has four bays only
        {"BoxTurtle", 6, "no_such_unit", "box_turtle"},
        {"Other", 6, "ercf_rail", ""}, // a sliding selector needs lanes that share one path
        {"Other", 4, "yammu_upper", ""},
    };
    for (const Row& r : rows) {
        CAPTURE(r.model, r.lanes, r.pick);
        const AmsSystemInfo info = happy_hare_unit("MMU", r.model, r.lanes);
        CHECK(id_of(tray::unit_shell_for(info, 0, false, {r.pick})) == r.drawn);
        CHECK(id_of(tray::device_shell_for(info, 0, false, {r.pick}).shell) == r.drawn);
    }

    // A picked unit is drawn alone, never as a slice of a device.
    AmsSystemInfo two = happy_hare_unit("YAMMU", "", 4);
    two.units.push_back(two.units[0]);
    REQUIRE(tray::device_shell_for(two, 1).unit_indices.size() == 2);
    const tray::ShellChoices choices{"", "qidi_box"};
    const tray::DeviceShell picked = tray::device_shell_for(two, 1, false, choices);
    CHECK(id_of(picked.shell) == "qidi_box");
    CHECK(picked.unit_indices == std::vector<int>{1});
    const tray::DeviceShell other = tray::device_shell_for(two, 0, false, choices);
    CHECK(id_of(other.shell) == "yammu");
    CHECK(other.unit_indices == std::vector<int>{0});
}

TEST_CASE("unit type: the choices are every drawing with art for the unit's bays",
          "[ams][unit-type]") {
    auto unit = [](int lanes, PathTopology topology) {
        AmsUnit u;
        u.slot_count = lanes;
        u.topology = topology;
        return u;
    };
    std::set<std::string> offered;
    for (int lanes = 1; lanes <= 16; ++lanes) {
        for (PathTopology topology : {PathTopology::HUB, PathTopology::LINEAR}) {
            for (const tray::ShellChoice& choice :
                 tray::unit_shell_choices(unit(lanes, topology))) {
                const tray::UnitShell* shell = tray::unit_shell_by_id(choice.shell_id);
                REQUIRE(shell != nullptr);
                CHECK(tray::unit_shell_has_art_for(*shell, lanes));
                CHECK(std::string(choice.name).size() > 0);
                offered.insert(choice.shell_id);
            }
        }
    }
    // Every baked drawing can be picked, but for the halves of a device drawn whole and the
    // standalone dryers: a new one with no choice row fails here.
    const std::set<std::string> not_offered{"yammu_upper", "yammu_lower", "ff_vds"};
    for (const auto& dir : std::filesystem::directory_iterator("assets/images/units")) {
        if (dir.is_directory()) {
            const std::string id = dir.path().filename().string();
            INFO(id);
            CHECK(offered.count(id) == (not_offered.count(id) ? 0u : 1u));
        }
    }
}

TEST_CASE("unit type: the menu opens on the saved pick and saves the option tapped",
          "[ams][unit-type]") {
    const AmsSystemInfo info = happy_hare_unit("MMU", "Other", 4);
    const UnitTypeMenu automatic = unit_type_menu(info.units[0], "", "Automatic");
    CHECK(automatic.selected == 0);
    CHECK(automatic.options.rfind("Automatic\n", 0) == 0);
    CHECK(unit_type_menu_choice(automatic, 0).empty());

    const UnitTypeMenu qidi = unit_type_menu(info.units[0], "qidi_box", "Automatic");
    REQUIRE(qidi.selected > 0);
    CHECK(unit_type_menu_choice(qidi, qidi.selected) == "qidi_box");
    CHECK(unit_type_menu_choice(qidi, static_cast<int>(qidi.choices.size()) + 1).empty());
    // A saved pick the unit's bays have no art for opens on Automatic.
    CHECK(unit_type_menu(happy_hare_unit("MMU", "Other", 6).units[0], "qidi_box", "Automatic")
              .selected == 0);
}

TEST_CASE("unit type and colors are saved per printer and per unit",
          "[ams][unit-type][unit-colors]") {
    TwoPrinterConfig config;
    auto& settings = SettingsManager::instance();
    UnitColors colors;
    colors.main = 0x2E7D3A;
    colors.accent = 0xD4A72C;
    settings.set_ams_unit_drawing("MMU", "qidi_box");
    settings.set_ams_unit_colors("MMU", colors);
    CHECK(settings.get_ams_unit_drawing("Turtle_1").empty());
    CHECK(settings.get_ams_unit_colors("Turtle_1").empty());
    CHECK(Config::get_instance()->get<json>("/printers/printer-a/ams/unit_drawings") ==
          json{{"MMU", "qidi_box"}});
    CHECK(Config::get_instance()->get<json>("/printers/printer-a/ams/unit_colors") ==
          json{{"MMU", {{"main", "#2E7D3A"}, {"accent", "#D4A72C"}}}});

    config.use("printer-b");
    CHECK(settings.get_ams_unit_drawing("MMU").empty());
    CHECK(settings.get_ams_unit_colors("MMU").empty());
    settings.set_ams_unit_drawing("MMU", "emu");

    config.use("printer-a");
    CHECK(settings.get_ams_unit_drawing("MMU") == "qidi_box");
    CHECK(settings.get_ams_unit_colors("MMU") == colors);
    settings.set_ams_unit_drawing("MMU", "");
    settings.set_ams_unit_colors("MMU", UnitColors{});
    CHECK(settings.get_ams_unit_drawing("MMU").empty());
    CHECK(settings.get_ams_unit_colors("MMU").empty());
    CHECK(Config::get_instance()->get<json>("/printers/printer-a/ams/unit_colors") ==
          json::object());
    config.use("printer-b");
    CHECK(settings.get_ams_unit_drawing("MMU") == "emu");
}

TEST_CASE_METHOD(LVGLTestFixture, "unit type: the pick changes the drawing, not the backend",
                 "[ams][unit-type]") {
    TwoPrinterConfig config;
    auto mock = std::make_unique<AmsBackendMock>(4);
    mock->set_unit_model("Other", PathTopology::HUB);
    REQUIRE(mock->start().success());
    AmsBackendMock* backend = mock.get();
    AmsState::instance().init_subjects(true);
    AmsState::instance().set_backend(std::move(mock));

    const AmsSystemInfo before = backend->get_system_info();
    REQUIRE_FALSE(unit_art_available(before, 0));

    SettingsManager::instance().set_ams_unit_drawing(ams_unit_identity(before.units[0]),
                                                     "qidi_box");
    const AmsSystemInfo after = backend->get_system_info();
    CHECK(unit_art_available(after, 0));
    CHECK(id_of(unit_art_shell_for(after, 0)) == "qidi_box");

    // What the backend reports, and so how it is driven, is what it was.
    CHECK(after.type == before.type);
    CHECK(after.units[0].model == "Other");
    CHECK(after.units[0].name == before.units[0].name);
    CHECK(after.units[0].topology == PathTopology::HUB);
    CHECK(backend->get_topology() == PathTopology::HUB);
    CHECK(backend->get_unit_topology(0) == PathTopology::HUB);
    CHECK(after.units[0].slot_count == before.units[0].slot_count);

    AmsState::instance().set_backend(nullptr);
    ui::UpdateQueue::instance().drain();
}

namespace {

/// The drawing a unit_art widget shows, "" when none.
std::string drawn_id(lv_obj_t* art) {
    if (!art || lv_obj_is_hidden(art))
        return "";
    const auto* data = unit_art_detail::data_of(art);
    return data && data->built_id ? data->built_id : "";
}

/// The real AMS screens: @p multi_unit puts AFC's Box Turtle and Night Owl on the overview;
/// otherwise the mock's one Happy Hare unit of vendor "Other", which nothing names, opens
/// straight on its detail page.
class UnitTypePanel : public LVGLUITestFixture {
  public:
    explicit UnitTypePanel() {
        animations_were_enabled_ = DisplaySettingsManager::instance().get_animations_enabled();
        DisplaySettingsManager::instance().set_animations_enabled(false);
        helix::ui::destroy_static_panels();
        lv_obj_t* panels[kUiPanelCount] = {nullptr};
        panels[static_cast<int>(PanelId::Home)] = lv_obj_create(test_screen());
        panels[static_cast<int>(PanelId::Controls)] = lv_obj_create(test_screen());
        NavigationManager::instance().set_panels(panels);
        UITest::init(test_screen());
    }
    ~UnitTypePanel() override {
        UITest::cleanup();
        helix::ui::destroy_static_panels();
        ui::UpdateQueue::instance().drain();
        AmsState::instance().set_backend(nullptr);
        DisplaySettingsManager::instance().set_animations_enabled(animations_were_enabled_);
    }

    void install(bool multi_unit) {
        if (multi_unit) {
            afc_.emplace(helix::test::shared_afc_rig("multi"));
            AmsState::instance().init_subjects(true);
            AmsState::instance().sync_from_backend();
            return;
        }
        auto mock = std::make_unique<AmsBackendMock>(4);
        mock->set_unit_model("Other", PathTopology::HUB);
        install(std::move(mock));
    }
    void install(std::unique_ptr<AmsBackendMock> mock) {
        REQUIRE(mock->start().success());
        AmsState::instance().set_backend(std::move(mock));
        AmsState::instance().init_subjects(true);
        AmsState::instance().sync_from_backend();
    }
    std::string identity(int unit) {
        return ams_unit_identity(
            AmsState::instance().get_backend()->get_system_info().units[static_cast<size_t>(unit)]);
    }
    void open() {
        navigate_to_ams_panel();
        settle();
        process_lvgl(80);
    }
    /// Save @p shell_id for @p unit and ask for the refresh Unit Type asks for.
    void pick(int unit, const char* shell_id) {
        SettingsManager::instance().set_ams_unit_drawing(identity(unit), shell_id);
        AmsState::instance().bump_slots_version();
        settle();
        process_lvgl(80);
    }
    void settle() {
        ui::UpdateQueue::instance().drain();
        ui::UpdateQueue::instance().drain();
    }
    AmsOverviewPanel& overview() {
        auto* p = helix::lazy_global_if_exists<AmsOverviewPanel>();
        REQUIRE(p != nullptr);
        return *p;
    }
    /// The drawing on the overview tile of the unit at @p unit.
    std::string tile_drawing(int unit) {
        const auto tiles = AmsPanelTestAccess::unit_cards(overview());
        const auto units = AmsPanelTestAccess::unit_card_units(overview());
        for (size_t i = 0; i < tiles.size(); ++i) {
            if (units[i] == unit)
                return drawn_id(lv_obj_find_by_name(tiles[i], "unit_art"));
        }
        FAIL("no tile for unit " << unit);
        return "";
    }
    /// The drawing behind the spools of the unit page on screen.
    std::string unit_page_drawing() {
        return drawn_id(lv_obj_find_by_name(lv_screen_active(), "unit_view_art"));
    }

    TwoPrinterConfig config_;
    /// The AFC Box Turtle and Night Owl, when install(true) put them up.
    std::optional<helix::test::RegisteredAfc<>> afc_;

  private:
    bool animations_were_enabled_ = true;
};

} // namespace

TEST_CASE_METHOD(UnitTypePanel, "unit type: the overview and its unit page draw the pick",
                 "[ams][unit-type][ui_integration]") {
    install(true);
    open();
    REQUIRE(tile_drawing(1) == "night_owl");
    const std::string first = tile_drawing(0);
    REQUIRE_FALSE(first.empty());

    // A pick made while the unit's page is on screen redraws that page.
    overview().show_unit_view(1);
    settle();
    process_lvgl(80);
    REQUIRE(unit_page_drawing() == "night_owl");
    pick(1, "emu");
    CHECK(unit_page_drawing() == "emu");

    overview().show_overview();
    settle();
    process_lvgl(80);
    CHECK(tile_drawing(1) == "emu");
    CHECK(tile_drawing(0) == first);
}

namespace {

/// Two Happy Hare units, each numbered apart from its position, as a CFS numbers its boxes
/// 1 and 3 when box 2 is absent.
class NumberedUnits : public AmsBackendMock {
  public:
    NumberedUnits() : AmsBackendMock(6) {
        set_unit_layout({4, 2});
    }
    AmsSystemInfo get_system_info() const override {
        AmsSystemInfo info = AmsBackendMock::get_system_info();
        for (size_t i = 0; i < info.units.size(); ++i)
            info.units[i].unit_index = static_cast<int>(2 * i + 1);
        if (reversed)
            std::reverse(info.units.begin(), info.units.end());
        return info;
    }
    /// The backend now lists its units the other way round, as after a resplit.
    bool reversed = false;
};

} // namespace

TEST_CASE_METHOD(UnitTypePanel, "unit type: the rows open on the viewed unit and save its pick",
                 "[ams][unit-type][ui_integration]") {
    auto mock = std::make_unique<NumberedUnits>();
    NumberedUnits* backend = mock.get();
    REQUIRE(mock->start().success());
    auto& ams = AmsState::instance();
    ams.set_backend(std::move(mock));
    ams.init_subjects(true);
    ams.sync_from_backend();
    const AmsSystemInfo info = ams.get_backend()->get_system_info();
    REQUIRE(info.units.size() == 2);
    REQUIRE(info.units[1].unit_index == 3);

    ams.set_viewed_unit(3); // the second unit's own number
    auto& overlay = ui::get_ams_device_operations_overlay();
    overlay.init_subjects();
    overlay.show(test_screen());
    settle();

    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_unit_type_unit")) == 1);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_unit_type_many_units")) == 1);
    // The second unit has two bays: its menu is the two-bay one.
    const UnitTypeMenu two_bay = unit_type_menu(info.units[1], "", lv_tr("Automatic"));
    CHECK(std::string(lv_subject_get_string(
              lv_xml_get_subject(nullptr, "ams_unit_type_options"))) == two_bay.options);

    lv_obj_t* dropdown = lv_obj_find_by_name(overlay.get_root(), "unit_type_dropdown");
    REQUIRE(dropdown != nullptr);
    int emu = 0;
    for (size_t i = 0; i < two_bay.choices.size(); ++i)
        emu = std::string(two_bay.choices[i].shell_id) == "emu" ? static_cast<int>(i) + 1 : emu;
    REQUIRE(emu > 0);
    // The units reorder while the dropdown is open: the tap still means what it showed.
    backend->reversed = true;
    lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(emu));
    lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
    settle();
    CHECK(SettingsManager::instance().get_ams_unit_drawing(ams_unit_identity(info.units[1])) ==
          "emu");
    CHECK(
        SettingsManager::instance().get_ams_unit_drawing(ams_unit_identity(info.units[0])).empty());

    NavigationManager::instance().go_back();
    settle();
}

TEST_CASE("unit colors: the menu offers the drawing's own colors, each preset and Custom",
          "[ams][unit-colors]") {
    const auto& presets = unit_color_presets();
    const int custom = unit_color_option_count() - 1;
    UnitColors one;
    one.panels = 0x123456;
    CHECK(unit_color_option(UnitColors{}) == 0);
    CHECK(unit_color_option(presets[1].colors()) == 2);
    CHECK(unit_color_option(one) == custom);

    CHECK(unit_colors_for_option(0) == UnitColors{});
    CHECK(unit_colors_for_option(1) == presets[0].colors());
    // Custom saves nothing by itself: only a swatch the user changes does.
    CHECK_FALSE(unit_colors_for_option(custom).has_value());
    CHECK_FALSE(unit_colors_for_option(custom + 1).has_value());

    UnitColors picked;
    picked.accent = 0xABCDEF;
    CHECK(unit_colors_shown(picked, {0x111111, 0x222222, 0x333333}) ==
          UnitColors{0x111111, 0xABCDEF, 0x333333});
}

namespace {

/// AFC's Box Turtle and Night Owl behind the device operations overlay, the Night Owl drawn as
/// an EMU, whose drawing has no color regions.
class UnitColorsRows : public UnitTypePanel {
  public:
    UnitColorsRows() {
        install(true);
        SettingsManager::instance().set_ams_unit_drawing(identity(1), "emu");
        // The rows open on the viewed unit: the Box Turtle.
        AmsState::instance().set_viewed_unit(
            AmsState::instance().get_backend()->get_system_info().units[0].unit_index);
        overlay().init_subjects();
        overlay().show(test_screen());
        settle();
    }
    ~UnitColorsRows() override {
        NavigationManager::instance().go_back();
        settle();
    }
    static AmsDeviceOperationsOverlay& overlay() {
        return ui::get_ams_device_operations_overlay();
    }
    static int subject_int(const char* name) {
        lv_subject_t* subject = lv_xml_get_subject(nullptr, name);
        REQUIRE(subject != nullptr);
        return lv_subject_get_int(subject);
    }
    lv_obj_t* named(const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(overlay().get_root(), name);
        REQUIRE(obj != nullptr);
        return obj;
    }
    void choose(const char* dropdown_name, int option) {
        lv_obj_t* dropdown = named(dropdown_name);
        lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(option));
        lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
        settle();
    }
};

/// Whether @p art's layers are built in @p colors over @p shell's region masks; empty colors
/// means as baked.
bool built_in(lv_obj_t* art, const tray::UnitShell& shell, const UnitColors& colors) {
    const auto* data = unit_art_detail::data_of(art);
    return data && data->built_colors ==
                       unit_color_layers_key(unit_color_layers(shell.color_regions, colors));
}

lv_obj_t* find_on_screen(const char* name) {
    for (lv_obj_t* root : {lv_layer_top(), lv_screen_active(), lv_layer_sys()}) {
        if (lv_obj_t* obj = lv_obj_find_by_name(root, name))
            return obj;
    }
    return nullptr;
}

} // namespace

TEST_CASE_METHOD(UnitColorsRows,
                 "unit colors: the rows show only for a unit whose drawing has masks",
                 "[ams][unit-colors][ui_integration]") {
    const AmsSystemInfo info = AmsState::instance().get_backend()->get_system_info();
    REQUIRE(unit_art_shell_for(info, 0)->color_regions != 0);
    REQUIRE(unit_art_shell_for(info, 1)->color_regions == 0);

    // The rows open on the first unit, the Box Turtle.
    REQUIRE(subject_int("ams_unit_type_unit") == 0);
    CHECK(subject_int("ams_unit_colors_available") == 1);
    CHECK_FALSE(lv_obj_is_hidden(named("unit_colors_rows")));

    choose("unit_dropdown", 1);
    CHECK(subject_int("ams_unit_colors_available") == 0);
    CHECK(lv_obj_is_hidden(named("unit_colors_rows")));

    choose("unit_dropdown", 0);
    CHECK(subject_int("ams_unit_colors_available") == 1);
}

TEST_CASE_METHOD(UnitColorsRows, "unit colors: a pick is saved and the unit's art redraws in it",
                 "[ams][unit-colors][ui_integration]") {
    const AmsSystemInfo info = AmsState::instance().get_backend()->get_system_info();
    const std::string turtle = ams_unit_identity(info.units[0]);
    lv_obj_t* art = unit_art_create(test_screen(), UnitArtTier::Full);
    lv_obj_set_size(art, 230, 195);
    unit_art_set_unit(art, info, 0);
    // Nothing set: the drawing as baked, and the swatches show its own colors.
    const tray::UnitShell* shell = unit_art_shell_for(info, 0);
    REQUIRE(built_in(art, *shell, {}));
    CHECK(subject_int("ams_unit_colors_option") == 0);
    CHECK((lv_color_to_u32(
               lv_subject_get_color(lv_xml_get_subject(nullptr, "ams_unit_color_panels"))) &
           0xFFFFFFu) == shell->color_defaults[2]);

    SECTION("a preset, then Custom, then back to Original") {
        const UnitColorPreset& preset = unit_color_presets()[0];
        choose("unit_colors_dropdown", 1);
        CHECK(SettingsManager::instance().get_ams_unit_colors(turtle) == preset.colors());
        CHECK(subject_int("ams_unit_colors_option") == 1);
        unit_art_set_unit(art, info, 0);
        CHECK(built_in(art, *shell, preset.colors()));

        // Custom keeps the colors on screen, and a refresh of the rows keeps Custom though
        // the colors still match the preset.
        const int custom = unit_color_option_count() - 1;
        choose("unit_colors_dropdown", custom);
        overlay().refresh();
        settle();
        CHECK(subject_int("ams_unit_colors_option") == custom);
        CHECK(SettingsManager::instance().get_ams_unit_colors(turtle) == preset.colors());

        choose("unit_colors_dropdown", 0);
        CHECK(SettingsManager::instance().get_ams_unit_colors(turtle).empty());
        CHECK(subject_int("ams_unit_colors_option") == 0);
        unit_art_set_unit(art, info, 0);
        CHECK(built_in(art, *shell, {}));
    }

    SECTION("a swatch's picker saves only a color the user changed") {
        lv_obj_send_event(named("unit_color_main_swatch"), LV_EVENT_CLICKED, nullptr);
        settle();
        lv_obj_t* done = find_on_screen("cpm_done");
        REQUIRE(done != nullptr);
        lv_obj_send_event(done, LV_EVENT_CLICKED, nullptr);
        settle();
        // Done on the color it opened with leaves the drawing as baked.
        CHECK(SettingsManager::instance().get_ams_unit_colors(turtle).empty());
        CHECK(subject_int("ams_unit_colors_option") == 0);

        lv_obj_send_event(named("unit_color_main_swatch"), LV_EVENT_CLICKED, nullptr);
        settle();
        ColorPickerView* picker = ColorPickerView::active();
        REQUIRE(picker != nullptr);
        picker->pick_cell(10);
        const uint32_t picked = picker->color();
        REQUIRE(picked != shell->color_defaults[0]);
        done = find_on_screen("cpm_done");
        REQUIRE(done != nullptr);
        lv_obj_send_event(done, LV_EVENT_CLICKED, nullptr);
        settle();
        const UnitColors saved = SettingsManager::instance().get_ams_unit_colors(turtle);
        CHECK(saved.main == picked);
        CHECK_FALSE(saved.accent.has_value());
        CHECK_FALSE(saved.panels.has_value());
        CHECK(subject_int("ams_unit_colors_option") == unit_color_option_count() - 1);
        unit_art_set_unit(art, info, 0);
        UnitColors main_only;
        main_only.main = picked;
        CHECK(built_in(art, *shell, main_only));
    }
}

namespace {

/// Holds the pointer at the middle of @p obj long enough to long-press it, then lets go.
void hold(lv_obj_t* obj) {
    REQUIRE(obj != nullptr);
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    const int32_t x = (a.x1 + a.x2) / 2, y = (a.y1 + a.y2) / 2;
    REQUIRE(UITest::press_at(x, y));
    UITest::advance_ms(1500);
    // The test pump runs no input read timer: a read on the same spot sees the hold.
    REQUIRE(UITest::move_to(x, y));
    REQUIRE(UITest::release());
    ui::UpdateQueue::instance().drain();
}

/// Whether the device operations overlay is up with its Colors rows set to @p unit, in view.
bool colors_open_on(int unit) {
    lv_obj_t* root = get_ams_device_operations_overlay().get_root();
    if (!root || lv_obj_is_hidden(root))
        return false;
    lv_obj_t* rows = lv_obj_find_by_name(root, "unit_colors_rows");
    if (!rows || lv_obj_is_hidden(rows))
        return false;
    const int set_to = lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_unit_type_unit"));
    lv_obj_t* view = lv_obj_get_parent(lv_obj_get_parent(rows)); // the scrolled content
    lv_area_t r, v;
    lv_obj_get_coords(rows, &r);
    lv_obj_get_coords(view, &v);
    return set_to == unit && r.y1 >= v.y1 && r.y1 < v.y2;
}

} // namespace

TEST_CASE_METHOD(UnitTypePanel, "unit colors: a hold on an overview tile opens its colors",
                 "[ams][unit-colors][ui_integration]") {
    install(true);
    open();
    pick(1, "emu"); // a drawing with no color regions
    const AmsSystemInfo info = AmsState::instance().get_backend()->get_system_info();
    REQUIRE(unit_colors_editable(info, 0)); // the Box Turtle
    REQUIRE_FALSE(unit_colors_editable(info, 1));
    const auto tiles = AmsPanelTestAccess::unit_cards(overview());
    const auto units = AmsPanelTestAccess::unit_card_units(overview());
    auto tile_of = [&](int unit) -> lv_obj_t* {
        for (size_t i = 0; i < tiles.size(); ++i)
            if (units[i] == unit)
                return lv_obj_find_by_name(tiles[i], "unit_art");
        return nullptr;
    };

    SECTION("a unit whose drawing has color regions") {
        hold(tile_of(0));
        CHECK(colors_open_on(0));
        // The hold is not also a tap that opens the unit's page.
        CHECK_FALSE(overview().is_in_unit_view());
        NavigationManager::instance().go_back();
        settle();
    }
    SECTION("a unit whose drawing has none: the hold ends in the tap") {
        hold(tile_of(1));
        CHECK(get_ams_device_operations_overlay().get_root() == nullptr);
        CHECK(overview().is_in_unit_view());
    }
}
