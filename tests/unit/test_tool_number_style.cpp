// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_tool_number_style.cpp
 * @brief Each printer numbers its tools the way the machine is labeled (#2014).
 *
 * A klipper-toolchanger rig whose `[tool]` sections are all T<n> reads "T0",
 * "T1" on every tool-number surface; everything else stays 1-based, and a
 * per-printer setting overrides either.
 */

#include "ui_ams_detail.h"
#include "ui_ams_sidebar.h"
#include "ui_ams_tool_text.h"
#include "ui_batch_filament_modal.h"
#include "ui_filament_path_canvas.h"
#include "ui_head_picker.h"
#include "ui_language_refresh.h"
#include "ui_modal.h"
#include "ui_runout_other_head_modal.h"
#include "ui_stepper_resonance_cal_modal.h"
#include "ui_system_path_canvas.h"
#include "ui_toolhead_view.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_helpers/backend_harness.h"
#include "../test_helpers/toolchanger_test_helper.h"
#include "ams_backend_ace.h"
#include "ams_backend_mock.h"
#include "ams_backend_snapmaker.h"
#include "ams_backend_toolchanger.h"
#include "ams_state.h"
#include "ams_tool_topology.h"
#include "config.h"
#include "core/static_subject_registry.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "indx_contract.h"
#include "printer_discovery.h"
#include "printer_temperature_state.h"
#include "settings_manager.h"
#include "subject_managed_panel.h"
#include "tool_state.h"
#include "toolchanger_addon.h"
#include "ui/ams_drawing_utils.h"
#include "unit_colors.h"

#include <memory>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using helix::AmsBackendToolChanger;
using helix::AmsState;
using helix::PrinterDiscovery;
using helix::SettingsManager;
using helix::ToolState;
using helix::ui::ToolNumberStyle;
using helix::ui::ToolNumberStyleSetting;
using json = nlohmann::json;
namespace addon = helix::toolchanger_addon;

namespace {

PrinterDiscovery discovery_of(const json& objects) {
    PrinterDiscovery hw;
    hw.parse_objects(objects);
    return hw;
}

/// klipper-toolchanger with four tools named the way its owner wrote them.
PrinterDiscovery changer_named(const std::vector<std::string>& tools) {
    json objects = json::array({"toolchanger", "heater_bed", "toolhead", "gcode_move"});
    for (size_t i = 0; i < tools.size(); ++i) {
        objects.push_back("tool " + tools[i]);
        objects.push_back(i == 0 ? std::string("extruder") : "extruder" + std::to_string(i));
    }
    return discovery_of(objects);
}

/// A Creator 5 Pro on Z-Mod: four heads, no `[tool]` sections.
PrinterDiscovery zmod_c5() {
    json objects = json::array({"zmod", "zmod_color", "save_variables", "extruder", "extruder1",
                                "extruder2", "extruder3", "heater_bed", "toolhead", "gcode_move"});
    for (int i = 1; i <= 4; ++i) {
        objects.push_back("gcode_button extruder_pos" + std::to_string(i));
        objects.push_back("gcode_button extruder_grab" + std::to_string(i));
    }
    return discovery_of(objects);
}

/// A tool changer fed a status frame the way Moonraker delivers one, so a resync
/// of AmsState reads the mounted tool from it.
struct FedChanger : public AmsBackendToolChanger {
    using AmsBackendToolChanger::AmsBackendToolChanger;
    void feed(const json& status) {
        handle_status_update(
            json{{"method", "notify_status_update"}, {"params", json::array({status, 0.0})}});
    }
};

/// The real badge observers and the display-text refresh over real subjects, with
/// the active backend and ToolState built from one discovery.
struct ToolStyleFixture : public LVGLUITestFixture {
    ToolStyleFixture() {
        SettingsManager::instance().init_subjects();
        SettingsManager::instance().set_tool_number_style_setting(ToolNumberStyleSetting::Auto);
        AmsState::instance().init_subjects(true);
        ToolState::instance().deinit_subjects();
        ToolState::instance().init_subjects(false);
        helix::ui::init_ams_tool_text_observers();
        helix::ui::init_language_refresh();
    }
    ~ToolStyleFixture() override {
        SettingsManager::instance().set_tool_number_style_setting(ToolNumberStyleSetting::Auto);
        helix::ui::UpdateQueue::instance().drain_until_empty();
        StaticSubjectRegistry::instance().deinit_one("AmsToolTextObservers");
        StaticSubjectRegistry::instance().deinit_one("LanguageRefresh");
        AmsState::instance().clear_backends();
        AmsState::instance().deinit_subjects();
        ToolState::instance().deinit_subjects();
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    /// Discovery as the app runs it: the backend learns the hardware, then the tools.
    void discover_changer(const PrinterDiscovery& hw, int active_tool) {
        const json status = {{"toolchanger", {{"tool_number", active_tool}}}};
        auto backend = std::make_unique<FedChanger>(nullptr, nullptr);
        backend->set_discovery(hw);
        backend->feed(status);
        AmsState::instance().set_backend(std::move(backend));
        auto& ts = ToolState::instance();
        ts.init_tools(hw);
        ts.update_from_status(status);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }

    static std::string badge_text() {
        return lv_subject_get_string(ToolState::instance().get_tool_badge_text_subject());
    }
    static int badge_shown() {
        return lv_subject_get_int(ToolState::instance().get_show_tool_badge_subject());
    }
    static void set_style(ToolNumberStyleSetting setting) {
        SettingsManager::instance().set_tool_number_style_setting(setting);
        helix::ui::UpdateQueue::instance().drain_until_empty();
    }
};

} // namespace

TEST_CASE("tools are named by G-code only when every name has the T<n> shape",
          "[toolchanger][tool_style]") {
    CHECK(addon::tools_named_by_gcode({"T0", "T1", "T2"}));
    CHECK(addon::tools_named_by_gcode({"T0", "T5"}));
    CHECK_FALSE(addon::tools_named_by_gcode({"T0", "Left"}));
    CHECK_FALSE(addon::tools_named_by_gcode({}));
    CHECK_FALSE(addon::tools_named_by_gcode({"T"}));
    CHECK_FALSE(addon::tools_named_by_gcode({"t0"}));
    CHECK_FALSE(addon::tools_named_by_gcode({"T0a"}));
}

TEST_CASE("tool names discovery invented from extruders stay 1-based",
          "[toolchanger][tool_style]") {
    const auto hw = discovery_of(json::array({"extruder", "extruder1", "heater_bed", "toolhead"}));
    // The premise: discovery invents T<n> names without any [tool] section.
    REQUIRE(addon::tools_named_by_gcode(hw.tool_names()));
    CHECK(addon::tool_number_style(hw) == ToolNumberStyle::Physical);
}

TEST_CASE("klipper-toolchanger with T<n> sections numbers by G-code", "[toolchanger][tool_style]") {
    const auto hw = changer_named({"T0", "T1", "T2", "T3"});
    CHECK(addon::tool_number_style(hw) == ToolNumberStyle::Gcode);

    AmsBackendToolChanger backend(nullptr, nullptr);
    CHECK(backend.tool_number_style() == ToolNumberStyle::Physical);
    backend.set_discovery(hw);
    CHECK(backend.traits().tool_number_style == ToolNumberStyle::Gcode);
    // Only the style differs from the constant traits.
    helix::BackendTraits rest = backend.traits();
    rest.tool_number_style = ToolNumberStyle::Physical;
    CHECK(rest == AmsBackendToolChanger::kTraits);
}

TEST_CASE("klipper-toolchanger with a configured tool name stays 1-based",
          "[toolchanger][tool_style]") {
    CHECK(addon::tool_number_style(changer_named({"T0", "Left"})) == ToolNumberStyle::Physical);
}

TEST_CASE("a Creator 5, a MedusaHC and a U1 keep their 1-based heads",
          "[toolchanger][tool_style]") {
    CHECK(addon::tool_number_style(zmod_c5()) == ToolNumberStyle::Physical);
    // MedusaHC runs klipper-toolchanger with T<n> sections, but its docks'
    // labeling is not known: the add-on that claims it keeps it 1-based.
    const auto medusa = discovery_of(json::array({"toolchanger", "tool T0", "tool T1", "medusahc",
                                                  "pin_watch io", "extruder", "extruder1"}));
    REQUIRE(medusa.has_tool_changer());
    CHECK(addon::tool_number_style(medusa) == ToolNumberStyle::Physical);
    AmsBackendToolChanger c5(nullptr, nullptr);
    c5.set_discovery(zmod_c5());
    CHECK(c5.tool_number_style() == ToolNumberStyle::Physical);

    CHECK(helix::AmsBackendSnapmaker::kTraits.tool_number_style == ToolNumberStyle::Physical);
    helix::AmsBackendSnapmaker u1(nullptr, nullptr);
    CHECK(u1.tool_number_style() == ToolNumberStyle::Physical);
}

TEST_CASE_METHOD(ToolStyleFixture, "a printer names its heads in one numbering on every surface",
                 "[tool_state][tool_style][2030]") {
    // A Creator 5 is labeled 1-4 like its stock screen; a T<n> klipper-toolchanger
    // rig is labeled T0-T3. The head picker's rows, the PID/PA head chips and
    // the narrow switcher's Short label must all count the same way.
    struct Printer {
        const char* what;
        PrinterDiscovery hw;
        std::vector<std::string> numbers;
        bool gcode;
    };
    const Printer printers[] = {
        {"Creator 5 on Z-Mod", zmod_c5(), {"1", "2", "3", "4"}, false},
        {"klipper-toolchanger T0..T3",
         changer_named({"T0", "T1", "T2", "T3"}),
         {"T0", "T1", "T2", "T3"},
         true},
    };
    for (const Printer& p : printers) {
        CAPTURE(p.what);
        discover_changer(p.hw, 0);
        auto& ts = ToolState::instance();
        const auto heads = ts.heated_heads();
        REQUIRE(heads.size() == 4);

        helix::ui::HeadPicker chips;
        SubjectManager subjects;
        chips.init_subjects("numbering_test", subjects);
        chips.refresh();

        const helix::AmsBackend* backend = AmsState::instance().get_backend();
        REQUIRE(backend != nullptr);
        for (size_t i = 0; i < heads.size(); ++i) {
            CAPTURE(i);
            const std::string& number = p.numbers[i];
            const helix::HeadIdentity head = ts.head_identity(heads[i]);
            CHECK(helix::ui::active_head_label(head, helix::ui::ToolLabelForm::Short) == number);

            const std::string chip_name = "numbering_test_tool_label_" + std::to_string(i);
            lv_subject_t* chip = lv_xml_get_subject(nullptr, chip_name.c_str());
            REQUIRE(chip != nullptr);
            CHECK(std::string(lv_subject_get_string(chip)) == number);

            helix::ui::BatchFilamentModal::HeadRowText row;
            row.slot_noun = backend->lane_noun();
            row.head = static_cast<int>(i);
            const std::string picker_row =
                helix::ui::BatchFilamentModal::head_row_label(*backend, row);
            // The picker row names the head by its badge, and a 1-based
            // printer's row never names it by a G-code number.
            CHECK(picker_row == number);
            CHECK(picker_row.size() >= number.size());
            CHECK(picker_row.compare(picker_row.size() - number.size(), number.size(), number) ==
                  0);
            CHECK((picker_row.find(helix::ui::tool_label(static_cast<int>(i))) !=
                   std::string::npos) == p.gcode);
        }
    }
}

TEST_CASE_METHOD(ToolStyleFixture, "a head known by its tool is named by its head identity",
                 "[tool_state][tool_style][2030]") {
    using helix::ui::active_head_name_label_for_tool;
    // A configured name is the head's name, where a tool index alone reads "Tool 2".
    discover_changer(changer_named({"T0", "Left", "T2"}), 0);
    CHECK(helix::ui::active_tool_number_style() == ToolNumberStyle::Physical);
    const auto& tools = ToolState::instance().tools();
    int left = -1;
    int t2 = -1;
    for (const auto& t : tools) {
        if (t.name == "Left")
            left = t.index;
        if (t.name == "T2")
            t2 = t.index;
    }
    REQUIRE(left >= 0);
    REQUIRE(t2 >= 0);
    CHECK(active_head_name_label_for_tool(left) == "Left");
    CHECK(active_head_name_label_for_tool(t2) == "Tool " + std::to_string(t2 + 1));
    CHECK(active_head_name_label_for_tool(-1).empty());
    // A tool the list does not hold is still named as a tool.
    CHECK(active_head_name_label_for_tool(7) == "Tool 8");

    helix::ui::BatchFilamentModal::HeadRowText row;
    row.slot_noun = helix::ui::LaneNoun::Slot;
    row.head = left;
    // The picker names the head by its badge, as the switcher does.
    CHECK(helix::ui::BatchFilamentModal::head_row_label(*AmsState::instance().get_backend(), row) ==
          "1");

    discover_changer(changer_named({"T0", "T1", "T2", "T3"}), 0);
    CHECK(active_head_name_label_for_tool(2) == "T2");
    set_style(ToolNumberStyleSetting::Physical);
    CHECK(active_head_name_label_for_tool(2) == "Tool 3");
}

TEST_CASE_METHOD(ToolStyleFixture, "the stepper resonance tool list names each head",
                 "[tool_state][tool_style][2030]") {
    auto options_shown = [this](size_t tools) {
        REQUIRE(helix::ui::StepperResonanceCalModal::show_owned(tools, "message"));
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* dropdown = lv_obj_find_by_name(dialog, "tool_dropdown");
        REQUIRE(dropdown != nullptr);
        std::string options = lv_dropdown_get_options(dropdown);
        Modal::hide(dialog);
        process_lvgl(20);
        return options;
    };
    discover_changer(zmod_c5(), 0);
    CHECK(options_shown(4) == "Tool 1\nTool 2\nTool 3\nTool 4");
    discover_changer(changer_named({"T0", "T1"}), 0);
    CHECK(options_shown(2) == "T0\nT1");
}

namespace {

/// A three-head backend that numbers its heads in another order than the tool
/// list: its head 0 feeds extruder2, as an ASSIGN_TOOL remap leaves a changer.
/// With @p names_extruders its slots say so; without, slot_for_extruder() does.
struct ReorderedHeads : helix::AmsBackendMock {
    explicit ReorderedHeads(bool names_extruders)
        : helix::AmsBackendMock(3), names_extruders_(names_extruders) {}
    int filament_head_count() const override {
        return 3;
    }
    std::optional<int> head_for_slot(int slot) const override {
        return slot >= 0 && slot < 3 ? std::optional<int>(slot) : std::nullopt;
    }
    std::optional<int> slot_for_extruder(int extruder) const override {
        static constexpr int kSlotOf[] = {1, 2, 0};
        if (names_extruders_ || extruder < 0 || extruder > 2)
            return std::nullopt;
        return kSlotOf[extruder];
    }
    helix::AmsSystemInfo get_system_info() const override {
        helix::AmsSystemInfo info = helix::AmsBackendMock::get_system_info();
        static const char* kExtruderOf[] = {"extruder2", "extruder", "extruder1"};
        for (int slot = 0; slot < 3; ++slot) {
            if (helix::SlotInfo* s = info.get_slot_global(slot))
                s->extruder_name = names_extruders_ ? kExtruderOf[slot] : "";
        }
        return info;
    }

  private:
    bool names_extruders_;
};

} // namespace

TEST_CASE_METHOD(ToolStyleFixture, "a backend's head is named by its extruder, not its index",
                 "[tool_state][tool_style][2030]") {
    discover_changer(changer_named({"T0", "T1", "T2"}), 0);
    set_style(ToolNumberStyleSetting::Physical);
    for (const bool names_extruders : {true, false}) {
        CAPTURE(names_extruders);
        const ReorderedHeads backend(names_extruders);
        // Backend head 0 is the head on extruder2: the switcher's "Tool 3".
        const std::string extruder2 = helix::ui::active_head_name_label(
            ToolState::instance().head_identity_for_extruder("extruder2"));
        REQUIRE(extruder2 == "Tool 3");
        CHECK(helix::ui::active_backend_head_name_label(backend, 0) == extruder2);
        CHECK(helix::ui::active_slot_head_name_label(backend, 0) == extruder2);
        helix::ui::BatchFilamentModal::HeadRowText row;
        row.head = 0;
        CHECK(helix::ui::BatchFilamentModal::head_row_label(backend, row) == "3");
    }
}

TEST_CASE_METHOD(ToolStyleFixture, "the AMS tray badges each toolhead as the switcher does",
                 "[tool_state][tool_style][2030]") {
    struct Printer {
        const char* what;
        PrinterDiscovery hw;
        std::vector<std::string> badges;
    };
    const Printer printers[] = {
        {"Creator 5 on Z-Mod", zmod_c5(), {"1", "2", "3", "4"}},
        {"klipper-toolchanger T0..T3",
         changer_named({"T0", "T1", "T2", "T3"}),
         {"T0", "T1", "T2", "T3"}},
    };
    for (const Printer& p : printers) {
        CAPTURE(p.what);
        discover_changer(p.hw, 0);
        const helix::AmsBackend* backend = AmsState::instance().get_backend();
        REQUIRE(backend != nullptr);
        const helix::AmsSystemInfo info = backend->get_system_info();
        REQUIRE(info.total_slots == 4);
        REQUIRE_FALSE(info.units.empty());

        // A unit's own view and the whole-system view (unit -1) badge alike.
        for (const int unit : {0, -1}) {
            CAPTURE(unit);
            lv_obj_t* canvas = ui_filament_path_canvas_create(test_screen());
            REQUIRE(canvas != nullptr);
            ams_detail_setup_path_canvas(canvas, nullptr, unit, backend, info);
            for (int slot = 0; slot < 4; ++slot) {
                CAPTURE(slot);
                const std::string& badge = p.badges[static_cast<size_t>(slot)];
                CHECK(helix::ui::active_slot_head_badge_label(*backend, info, slot) == badge);
                char drawn[16] = {};
                ui_filament_path_canvas_get_head_badge(canvas, slot, drawn, sizeof(drawn));
                CHECK(std::string(drawn) == badge);
            }
            lv_obj_delete(canvas);
        }
    }

    // A backend numbering heads in another order: slot 0's head is on extruder2.
    discover_changer(changer_named({"T0", "T1", "T2"}), 0);
    set_style(ToolNumberStyleSetting::Physical);
    const ReorderedHeads reordered(true);
    CHECK(helix::ui::active_slot_head_badge_label(reordered, reordered.get_system_info(), 0) ==
          "3");
}

TEST_CASE_METHOD(ToolStyleFixture,
                 "the unit view draws each lane's head in its own extruder's colors",
                 "[tool_state][toolhead-art]") {
    // Slot 0 feeds the head on extruder2, slot 1 the one on extruder, slot 2 extruder1: the
    // lanes' order is not the extruders'.
    discover_changer(changer_named({"T0", "T1", "T2"}), 0);
    const ReorderedHeads backend(true);
    const helix::AmsSystemInfo info = backend.get_system_info();
    lv_obj_t* canvas = ui_filament_path_canvas_create(test_screen());
    REQUIRE(canvas != nullptr);
    ams_detail_setup_path_canvas(canvas, nullptr, 0, &backend, info);
    const char* expected[] = {"extruder2", "extruder", "extruder1"};
    for (int slot = 0; slot < 3; ++slot) {
        CAPTURE(slot);
        char head[24] = {};
        ui_filament_path_canvas_get_head_extruder(canvas, slot, head, sizeof(head));
        CHECK(std::string(head) == expected[slot]);
    }
    lv_obj_delete(canvas);
}

TEST_CASE_METHOD(
    ToolStyleFixture,
    "the overview draws each head in its own colors when the backend names no extruders",
    "[tool_state][toolhead-art]") {
    discover_changer(changer_named({"T0", "T1"}), 0);
    // No extruder names published; nozzle 0 is labeled T1 and nozzle 1 T0.
    ams_draw::SystemToolLayout layout;
    layout.total_physical_tools = 2;
    layout.physical_to_extruder_name = {"", ""};
    layout.physical_to_virtual_label = {1, 0};
    const std::vector<std::string> extruders = ams_draw::compute_tool_extruders(layout);
    REQUIRE(extruders == std::vector<std::string>{"extruder1", "extruder"});

    auto& settings = SettingsManager::instance();
    settings.set_toolhead_style(helix::ToolheadStyle::STEALTHBURNER);
    helix::UnitColors blue, green;
    blue.accent = 0x2040FF;
    green.accent = 0x20C040;
    settings.set_toolhead_colors("extruder", blue);
    settings.set_toolhead_colors("extruder1", green);
    const helix::ToolheadStyle style = helix::ToolheadStyle::STEALTHBURNER;
    CHECK(helix::ui::toolhead_colors_for(style, extruders[0]) == green);
    CHECK(helix::ui::toolhead_colors_for(style, extruders[1]) == blue);
    settings.set_toolhead_colors("extruder", {});
    settings.set_toolhead_colors("extruder1", {});
    settings.set_toolhead_style(helix::ToolheadStyle::AUTO);
}

TEST_CASE_METHOD(ToolStyleFixture, "the AMS overview badges each toolhead as the switcher does",
                 "[tool_state][tool_style][2030]") {
    // Three heads with extruder names, on a changer whose tools are its heads.
    discover_changer(changer_named({"T0", "T1", "T2"}), 0);
    ams_draw::SystemToolLayout layout;
    layout.total_physical_tools = 3;
    layout.physical_to_extruder_name = {"extruder", "extruder1", "extruder2"};
    layout.physical_to_virtual_label = {0, 1, 2};
    const helix::AmsSystemInfo info;

    auto drawn = [&](const ams_draw::ToolBadgeLabels& badges) {
        lv_obj_t* canvas = ui_system_path_canvas_create(test_screen());
        REQUIRE(canvas != nullptr);
        std::vector<const char*> text;
        for (const std::string& b : badges.labels)
            text.push_back(b.c_str());
        ui_system_path_canvas_set_tool_badges(canvas, text.data(), static_cast<int>(text.size()));
        std::vector<std::string> out;
        for (int t = 0; t < 3; ++t) {
            char buf[16] = {};
            ui_system_path_canvas_get_tool_badge(canvas, t, buf, sizeof(buf));
            out.emplace_back(buf);
        }
        lv_obj_delete(canvas);
        return out;
    };

    // G-code style, as this rig is labeled: the heads' own G-code names, not E<n>.
    REQUIRE(helix::ui::active_tool_number_style() == ToolNumberStyle::Gcode);
    CHECK(drawn(ams_draw::compute_tool_badge_labels(layout, info, -1, -1)) ==
          std::vector<std::string>{"T0", "T1", "T2"});
    // Physical style: the numbers the switcher shows.
    set_style(ToolNumberStyleSetting::Physical);
    CHECK(drawn(ams_draw::compute_tool_badge_labels(layout, info, -1, -1)) ==
          std::vector<std::string>{"1", "2", "3"});
}

TEST_CASE_METHOD(ToolStyleFixture, "a narrow cell counts a configured-name head by number",
                 "[tool_state][tool_style][2030]") {
    // A mixed rig: one head its owner named, the rest generated. Every narrow
    // cell counts the same way; the name is for the wide label.
    discover_changer(changer_named({"T0", "Left", "T2"}), 0);
    REQUIRE(helix::ui::active_tool_number_style() == ToolNumberStyle::Physical);
    const auto heads = ToolState::instance().heated_heads();
    REQUIRE(heads.size() == 3);
    for (size_t i = 0; i < heads.size(); ++i) {
        CAPTURE(i);
        const helix::HeadIdentity head = ToolState::instance().head_identity(heads[i]);
        CHECK(helix::ui::active_head_label(head, helix::ui::ToolLabelForm::Short) ==
              std::to_string(i + 1));
    }
    // In Gcode style every narrow cell is the G-code name.
    set_style(ToolNumberStyleSetting::Gcode);
    for (size_t i = 0; i < heads.size(); ++i) {
        CAPTURE(i);
        const helix::HeadIdentity head = ToolState::instance().head_identity(heads[i]);
        const std::string code = helix::ui::active_head_label(head, helix::ui::ToolLabelForm::Code);
        CHECK(helix::ui::active_head_label(head, helix::ui::ToolLabelForm::Short) == code);
    }
}

TEST_CASE_METHOD(ToolStyleFixture, "the AMS sidebar's mounted line names the head",
                 "[tool_state][tool_style][2030]") {
    discover_changer(changer_named({"T0", "T1", "T2", "T3"}), 1);
    CHECK(helix::ui::mounted_tool_text(1) == fmt::format(fmt::runtime(lv_tr("Mounted: {}")), "T1"));
    // Counted from 1, the head and the G-code name it answers to.
    discover_changer(zmod_c5(), 1);
    CHECK(helix::ui::mounted_tool_text(1) ==
          fmt::format(fmt::runtime(lv_tr("Mounted: {}")),
                      helix::ui::active_head_label_for_tool(1, helix::ui::ToolLabelForm::Full)));
    CHECK(helix::ui::mounted_tool_text(1).find(helix::ui::tool_label(1)) != std::string::npos);
}

TEST_CASE_METHOD(ToolStyleFixture, "the runout dialog names each head through the label family",
                 "[tool_state][tool_style][runout_other_head][2030]") {
    auto owned = std::make_unique<helix::test::WiredBackend<helix::AmsBackendSnapmaker>>();
    auto* u1 = owned.get();
    REQUIRE(u1->start().success());
    AmsState::instance().set_backend(std::move(owned));
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const json one_red = {{"nums", 1}, {"alpha", 255}, {"mode", 0}, {"colors", {"FF0000"}}};
    json params = json::object();
    params["print_task_config"] = {{"auto_replenish_filament", false},
                                   {"filament_vendor", {"Generic", "Generic", "NONE", "Generic"}},
                                   {"filament_type", {"PLA", "PLA", "NONE", "PLA"}},
                                   {"filament_sub_type", {"Basic", "Basic", "NONE", "Basic"}},
                                   {"filament_color_multi", {one_red, one_red, one_red, one_red}}};
    params["print_stats"] = {{"state", "paused"}};
    params["toolhead"] = {{"extruder", "extruder"}};
    params["filament_feed left"] = {
        {"extruder1", {{"channel_state", "load_finish"}, {"filament_detected", true}}}};
    u1->fire_status(params);

    helix::ui::RunoutOtherHeadModal::init_subjects();
    REQUIRE(helix::ui::RunoutOtherHeadModal::show_owned(0));
    process_lvgl(20);
    auto text = [](const std::string& name) {
        lv_subject_t* s = lv_xml_get_subject(nullptr, name.c_str());
        REQUIRE(s != nullptr);
        return std::string(lv_subject_get_string(s));
    };
    const std::string runout = helix::ui::active_backend_head_name_label(*u1, 0);
    const std::string other = helix::ui::active_backend_head_name_label(*u1, 1);
    // The U1 counts from 1 and calls its heads toolheads; never the G-code name.
    CHECK(other == helix::ui::tool_label_in_form(helix::ui::LaneNoun::Toolhead,
                                                 ToolNumberStyle::Physical, "T1", 1,
                                                 helix::ui::ToolLabelForm::Full)
                       .substr(0, other.size()));
    CHECK(text("runout_other_head_message").rfind(runout, 0) == 0);
    CHECK(text("runout_other_head_row_title_1").rfind(other, 0) == 0);
    CHECK(text("runout_other_head_row_title_1").rfind("T1", 0) != 0);
    if (lv_obj_t* dialog = ModalStack::instance().top_dialog())
        Modal::hide(dialog);
    process_lvgl(20);
    AmsState::instance().set_backend(nullptr);
}

TEST_CASE_METHOD(ToolStyleFixture,
                 "the mounted line gives a head's G-code name only where it is another number",
                 "[tool_state][tool_style][loaded_card]") {
    // A Creator 5 with its second head mounted, as Z-Mod reports it.
    auto mount_c5_head_1 = [this]() {
        discover_changer(zmod_c5(), 1);
        auto* c5 = static_cast<FedChanger*>(AmsState::instance().get_backend());
        json slots = json::array();
        for (int i = 1; i <= 4; ++i)
            slots.push_back({{"ID", std::to_string(i)}, {"Material", "PETG"}, {"HEX", "19C819"}});
        c5->feed({{"zmod_color", {{"active_tool_id", 1}, {"slots", slots}}}});
        helix::ui::UpdateQueue::instance().drain_until_empty();
        REQUIRE(c5->get_system_info().current_slot == 1);
    };
    auto card = [](const char* subject) {
        AmsState::instance().sync_current_loaded_from_backend();
        helix::ui::UpdateQueue::instance().drain_until_empty();
        lv_subject_t* s = lv_xml_get_subject(nullptr, subject);
        REQUIRE(s != nullptr);
        return std::string(lv_subject_get_string(s));
    };

    SECTION("the second head of a Creator 5 answers to T1: the mounted line gives it") {
        mount_c5_head_1();
        const std::string mounted = helix::ui::mounted_tool_text(1);
        CHECK(mounted.find(helix::ui::active_head_name_label_for_tool(1)) != std::string::npos);
        CHECK(mounted.find(helix::ui::tool_label(1)) != std::string::npos);

        // The card under it is the filament, never the tool.
        const helix::SlotInfo slot = AmsState::instance().get_backend()->get_slot_info(1);
        REQUIRE_FALSE(slot.material.empty());
        const std::string top = card("ams_current_slot_text");
        const std::string under = card("ams_current_material_text");
        CAPTURE(top, under);
        CHECK(top == slot.material);
        CHECK_FALSE(under.empty());
        for (const std::string& line : {top, under}) {
            CHECK(line.find(helix::ui::tool_label(1)) == std::string::npos);
            CHECK(line.find(helix::ui::active_head_name_label_for_tool(1)) == std::string::npos);
        }
    }
    SECTION("a head that answers to the number it shows: the mounted line leaves it out") {
        // Counting from zero the second head shows 1 and answers to T1.
        helix::ui::set_lane_numbering_from_zero(true);
        mount_c5_head_1();
        const std::string mounted = helix::ui::mounted_tool_text(1);
        const std::string name = helix::ui::active_head_name_label_for_tool(1);
        const std::string top = card("ams_current_slot_text");
        helix::ui::set_lane_numbering_from_zero(false);
        CAPTURE(mounted);
        CHECK(mounted.find(name) != std::string::npos);
        CHECK(mounted.find(helix::ui::tool_label(1)) == std::string::npos);
        CHECK(top.find(name) == std::string::npos);
    }
}

TEST_CASE_METHOD(ToolStyleFixture, "the nozzle badge follows the tool number style",
                 "[tool_state][tool_style]") {
    discover_changer(changer_named({"T0", "T1", "T2", "T3"}), 1);
    REQUIRE(ToolState::instance().active_tool_index() == 1);
    REQUIRE(badge_shown() == 1);
    CHECK(helix::ui::active_tool_number_style() == ToolNumberStyle::Gcode);
    CHECK(badge_text() == "T1");

    // The setting re-renders the badge on its own, with no new discovery.
    set_style(ToolNumberStyleSetting::Physical);
    CHECK(badge_text() == "2");
    set_style(ToolNumberStyleSetting::Auto);
    CHECK(badge_text() == "T1");
}

TEST_CASE_METHOD(ToolStyleFixture, "a configured tool name is the nozzle badge in either style",
                 "[tool_state][tool_style]") {
    // No backend: the tool list stays as discovery named it.
    auto& ts = ToolState::instance();
    ts.init_tools(changer_named({"Left", "Right"}));
    ts.update_from_status({{"toolchanger", {{"tool_number", 1}}}});
    helix::ui::UpdateQueue::instance().drain_until_empty();
    CHECK(badge_text() == "Right");
    set_style(ToolNumberStyleSetting::Gcode);
    CHECK(badge_text() == "Right");
    CHECK(ts.nozzle_label() == "Nozzle Right");
}

TEST_CASE_METHOD(ToolStyleFixture, "the nozzle label follows the tool number style",
                 "[tool_state][tool_style]") {
    discover_changer(changer_named({"T0", "T1", "T2", "T3"}), 1);
    auto& ts = ToolState::instance();
    CHECK(ts.nozzle_label() == "Nozzle T1");
    CHECK(ts.tools()[1].display_label == "T1");
    set_style(ToolNumberStyleSetting::Physical);
    CHECK(ts.nozzle_label() == "Nozzle 2");
    CHECK(ts.tools()[1].display_label == "Tool 2");
}

TEST_CASE_METHOD(ToolStyleFixture, "extruder names follow the tool number style",
                 "[tool_state][tool_style]") {
    discover_changer(changer_named({"T0", "T1"}), 0);
    auto& temps = state().temperature_state();
    temps.init_extruders({"extruder", "extruder1"});
    CHECK(temps.extruders().at("extruder1").display_name == "Nozzle T1");
    set_style(ToolNumberStyleSetting::Physical);
    CHECK(temps.extruders().at("extruder1").display_name == "Nozzle 2");
}

TEST_CASE_METHOD(ToolStyleFixture, "a hub printer is untouched by a forced G-code style",
                 "[tool_state][tool_style]") {
    AmsState::instance().set_backend(std::make_unique<helix::AmsBackendAce>(nullptr, nullptr));
    auto& ts = ToolState::instance();
    ts.init_tools(discovery_of(json::array({"extruder", "heater_bed", "toolhead"})));
    helix::ToolTopology topo;
    topo.tool_count = 4;
    topo.active_tool = 2;
    topo.tool_to_slot = {0, 1, 2, 3};
    ts.set_ams_topology(topo);
    set_style(ToolNumberStyleSetting::Gcode);

    // A tool behind a hub is named by its lane, which has no tool-number style.
    CHECK(helix::ui::fed_lane_tool_label(helix::ui::lane_label(helix::ui::LaneNoun::Slot, 0), 0,
                                         helix::ui::ToolLabelForm::Full) == "Slot 1 (T0)");
    CHECK(badge_shown() == 0);
    CHECK(badge_text().empty());
    CHECK(ts.nozzle_label() == "Nozzle");
}

TEST_CASE("a tool changer's lane is the tool, spelled in the tool number style", "[tool_style]") {
    using helix::ui::LaneNoun;
    using helix::ui::tool_lane_label;
    CHECK(tool_lane_label(LaneNoun::Tool, ToolNumberStyle::Gcode, 0) == "T0");
    CHECK(tool_lane_label(LaneNoun::Toolhead, ToolNumberStyle::Gcode, 2) == "T2");
    CHECK(tool_lane_label(LaneNoun::Tool, ToolNumberStyle::Physical, 0) == "Tool 1");
    // A lane that is not a tool keeps its number in either style.
    CHECK(tool_lane_label(LaneNoun::Slot, ToolNumberStyle::Gcode, 2) == "Slot 3");
    CHECK(tool_lane_label(LaneNoun::Feeder, ToolNumberStyle::Gcode, 0) == "Feeder 1");
    CHECK(tool_lane_label(LaneNoun::Tool, ToolNumberStyle::Gcode, -1).empty());
}

TEST_CASE_METHOD(ToolStyleFixture, "the AMS mounted line names the mounted tool like the badge",
                 "[ams][tool_style]") {
    discover_changer(changer_named({"T0", "T1", "T2", "T3"}), 1);
    AmsState::instance().sync_from_backend();
    helix::ui::UpdateQueue::instance().drain_until_empty();
    const auto header = [] {
        return std::string(
            lv_subject_get_string(AmsState::instance().get_current_slot_text_subject()));
    };
    REQUIRE(badge_text() == "T1");
    CHECK(helix::ui::mounted_tool_text(1).find("T1") != std::string::npos);
    set_style(ToolNumberStyleSetting::Physical);
    CHECK(badge_text() == "2");
    // Counted from 1, the mounted line names the head and the G-code name it answers to.
    CHECK(helix::ui::mounted_tool_text(1).find(helix::ui::active_head_name_label_for_tool(1)) !=
          std::string::npos);
    CHECK(helix::ui::mounted_tool_text(1).find(helix::ui::tool_label(1)) != std::string::npos);
    // The card's header is the filament, so it never names the tool.
    CHECK(header().find(helix::ui::active_head_name_label_for_tool(1)) == std::string::npos);
    CHECK(header().find(helix::ui::tool_label(1)) == std::string::npos);
}

TEST_CASE_METHOD(ToolStyleFixture, "a tool changer's own messages follow the tool number setting",
                 "[toolchanger][tool_style]") {
    // A T<n> rig whose docks report a failed swap, read through the fault dialog.
    helix::test::ToolChangerHelper tc(4);
    tc.set_discovery(changer_named({"T0", "T1", "T2", "T3"}));
    tc.set_tool_sensor(addon::resolve_tool_sensor(
        discovery_of(json::array({"toolchanger", "tool T0", "tool T1", "tool T2", "tool T3",
                                  "pin_watch io", "servo my_servo", "extruder"}))));
    const std::string failure = "MHC_SET: sensors did not confirm T1";
    tc.feed(json{{"medusahc", {{"operation", "picking"}, {"current_tool", 0}}}});
    tc.feed(json{{"medusahc",
                  {{"operation", "idle"},
                   {"current_tool", -2},
                   {"target_tool", 1},
                   {"sensor_error", true},
                   {"last_error", failure}}}});
    const auto detail = [&tc] {
        const auto err = tc.current_error();
        return err ? err->detail : std::string();
    };

    // Auto: the G-code names the docks carry.
    CHECK(tc.display_tool_number_style() == ToolNumberStyle::Gcode);
    CHECK(detail() == "Tool change to T1 failed: " + failure);

    // Forced to "1, 2, 3": the backend's text follows the setting, not its hint.
    set_style(ToolNumberStyleSetting::Physical);
    CHECK(tc.display_tool_number_style() == ToolNumberStyle::Physical);
    CHECK(detail() == "Tool change to Tool 2 (T1) failed: " + failure);
}

TEST_CASE_METHOD(ToolStyleFixture, "the setting's any-thread copy follows every set and reload",
                 "[settings][tool_style]") {
    auto& settings = SettingsManager::instance();
    CHECK(settings.get_tool_number_style_setting_any_thread() == ToolNumberStyleSetting::Auto);
    settings.set_tool_number_style_setting(ToolNumberStyleSetting::Gcode);
    CHECK(settings.get_tool_number_style_setting_any_thread() == ToolNumberStyleSetting::Gcode);
    settings.set_tool_number_style_setting(ToolNumberStyleSetting::Physical);
    CHECK(settings.get_tool_number_style_setting_any_thread() == ToolNumberStyleSetting::Physical);
    // A reload (printer switch) loads another value into the copy.
    Config* config = Config::get_instance();
    config->set<int>(config->df() + "appearance/tool_number_style", 2);
    settings.reload_from_config();
    REQUIRE(settings.get_tool_number_style_setting() == ToolNumberStyleSetting::Gcode);
    CHECK(settings.get_tool_number_style_setting_any_thread() == ToolNumberStyleSetting::Gcode);
}

TEST_CASE_METHOD(ToolStyleFixture, "a 1-based backend's own text follows a forced G-code style",
                 "[tool_style]") {
    helix::AmsBackendSnapmaker u1(nullptr, nullptr);
    CHECK(u1.display_tool_number_style() == ToolNumberStyle::Physical);
    CHECK(helix::indx::tool_text(0) == "Tool 1 (T0)");

    set_style(ToolNumberStyleSetting::Gcode);
    CHECK(u1.display_tool_number_style() == ToolNumberStyle::Gcode);
    CHECK(helix::indx::tool_text(0) == "T0");
}
