// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_filament_mapping_card.h"
#include "ui_filament_mapping_overlay.h"
#include "ui_swatch.h"
#include "ui_utils.h"

#include "../lvgl_test_fixture.h"
#include "../lvgl_ui_test_fixture.h"
#include "../mapping_card_render_fixture.h"
#include "../test_helpers/ams_state_test_access.h"
#include "../test_helpers/filament_mapping_overlay_test_access.h"
#include "../test_helpers/mock_bypass.h"
#include "../test_helpers/overlay_nav_scope.h"
#include "../test_helpers/u1_wire.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "app_globals.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_mapper.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "settings_manager.h"
#include "tool_state.h"

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

// The picker's auto-color toggle writes straight through to SettingsManager, so every
//        close but OK restores the stored value.

using helix::ui::FilamentMappingOverlay;

namespace {

/// LVGLUITestFixture: the page needs every XML component registered. Restores the
/// persisted preference, which is process-wide.
struct MappingCancelFixture : public LVGLUITestFixture {
    helix::test::OverlayNavScope nav{test_screen()};

    MappingCancelFixture() {
        // Without this set_auto_color_map() silently does not stick.
        helix::SettingsManager::instance().init_subjects();
        prev_ = helix::SettingsManager::instance().get_auto_color_map();
    }

    ~MappingCancelFixture() override {
        helix::SettingsManager::instance().set_auto_color_map(prev_);
        helix::ui::UpdateQueue::instance().drain();
    }

    static bool persisted() {
        return helix::SettingsManager::instance().get_auto_color_map();
    }

    static void set_persisted(bool on) {
        helix::SettingsManager::instance().set_auto_color_map(on);
        REQUIRE(helix::SettingsManager::instance().get_auto_color_map() == on);
    }

    /// A two-tool print against two loaded lanes.
    static void seed(FilamentMappingOverlay& page) {
        page.set_tool_info({{0, 0xE72F1D, "PLA"}, {1, 0x080A0D, "PLA"}});
        page.set_available_slots(
            {{0, 0, 0x080A0D, "PLA", false, -1}, {1, 0, 0xE72F1D, "PLA", false, -1}});
        page.set_mappings({});
    }

    bool prev_ = false;
};

} // namespace

TEST_CASE_METHOD(MappingCancelFixture,
                 "OK keeps the toggled auto-color preference; every other "
                 "close restores the stored one",
                 "[filament_mapping][page][cancel][dismiss]") {
    enum class Close { Ok, Back };
    struct Row {
        const char* name;
        bool stored;
        bool toggled;
        Close close;
        bool after;
    };
    const Row row = GENERATE(values<Row>({
        {"cancel, on", true, true, Close::Back, true},
        {"cancel, off", false, true, Close::Back, false},
        {"cancel, untouched", true, false, Close::Back, true},
        {"OK", true, true, Close::Ok, false},
    }));
    CAPTURE(row.name);
    set_persisted(row.stored);

    FilamentMappingOverlay page;
    seed(page);
    int answers = 0;
    page.set_on_mappings_updated([&answers](std::vector<helix::ToolMapping>) { ++answers; });
    REQUIRE(page.open(test_screen()));
    lv_obj_t* root = page.get_root();
    if (row.toggled) {
        FilamentMappingOverlayTestAccess::toggle(page, !row.stored);
        // The toggle writes through, so the revert below has something to undo.
        REQUIRE(persisted() == !row.stored);
    }

    switch (row.close) {
    case Close::Ok:
        FilamentMappingOverlayTestAccess::ok(page);
        FilamentMappingOverlayTestAccess::ok(page); // a second tap answers nothing more
        break;
    case Close::Back:
        FilamentMappingOverlayTestAccess::cancel(page);
        break;
    }
    helix::ui::UpdateQueue::instance().drain();
    UITest::advance_ms(400);

    CHECK_FALSE(helix::nav::is_open(root));
    CHECK(persisted() == row.after);
    CHECK(answers == (row.close == Close::Ok ? 1 : 0));
}

TEST_CASE_METHOD(MappingCancelFixture,
                 "The start macro note shows only while the picks move a tool",
                 "[filament_mapping][page][note]") {
    auto find = [](FilamentMappingOverlay& page, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(page.get_root(), name);
        REQUIRE(obj != nullptr);
        return obj;
    };
    auto identity = [](FilamentMappingOverlay& page) {
        helix::ToolMapping t0;
        t0.tool_index = 0;
        t0.mapped_slot = 0;
        t0.mapped_backend = 0;
        helix::ToolMapping t1 = t0;
        t1.tool_index = 1;
        t1.mapped_slot = 1;
        page.set_mappings({t0, t1});
    };
    auto note_hidden = [&](FilamentMappingOverlay& page) {
        return lv_obj_is_hidden(find(page, "start_macro_note_row"));
    };

    {
        FilamentMappingOverlay page;
        seed(page);
        identity(page);
        page.set_start_macro_note("Your PRINT_START line passes EXTRUDER1_TEMP");
        REQUIRE(page.open(test_screen()));
        CHECK(std::string(lv_label_get_text(find(page, "start_macro_note"))) ==
              "Your PRINT_START line passes EXTRUDER1_TEMP");
        // Identity picks rewrite nothing, so nothing is left behind.
        CHECK(note_hidden(page));

        // Tool 0 moved onto slot 1: the rewrite now changes a tool number.
        FilamentMappingOverlayTestAccess::select_slot(page, 0, {1, 0, false});
        CHECK_FALSE(note_hidden(page));

        // Back to its own slot.
        FilamentMappingOverlayTestAccess::select_slot(page, 0, {0, 0, false});
        CHECK(note_hidden(page));

        FilamentMappingOverlayTestAccess::select_slot(page, 0, {1, 0, false});
        REQUIRE_FALSE(note_hidden(page));
        FilamentMappingOverlayTestAccess::cancel(page);
        helix::ui::UpdateQueue::instance().drain();

        // Cancel restored identity picks, so a reopen starts hidden.
        REQUIRE(page.open(test_screen()));
        CHECK(note_hidden(page));
        FilamentMappingOverlayTestAccess::cancel(page);
        helix::ui::UpdateQueue::instance().drain();
    }

    // A second caller that never sets a note must not inherit the first one's,
    // even with a move: the subjects behind the label are shared by every instance.
    FilamentMappingOverlay other;
    seed(other);
    identity(other);
    REQUIRE(other.open(test_screen()));
    FilamentMappingOverlayTestAccess::select_slot(other, 0, {1, 0, false});
    CHECK(note_hidden(other));
    FilamentMappingOverlayTestAccess::cancel(other);
    helix::ui::UpdateQueue::instance().drain();
}

TEST_CASE_METHOD(MappingCancelFixture, "A remap row shows its tool, pick and warning",
                 "[filament_mapping][page][rows]") {
    set_persisted(false);
    FilamentMappingOverlay page;
    page.set_tool_info({{0, 0xE72F1D, "PLA"}, {1, 0x080A0D, ""}});
    page.set_available_slots({{0, 0, 0x080A0D, "PLA", false, -1}, {1, 0, 0, "", true, -1}});
    helix::ToolMapping t0;
    t0.tool_index = 0;
    t0.mapped_slot = 0;
    t0.mapped_backend = 0;
    helix::ToolMapping t1 = t0;
    t1.tool_index = 1;
    t1.mapped_slot = 1;
    page.set_mappings({t0, t1});
    REQUIRE(page.open(test_screen()));
    UITest::advance_ms(400); // the slide-in finishes, so the page answers taps

    lv_obj_t* list = lv_obj_find_by_name(page.get_root(), "mapping_tool_rows");
    REQUIRE(list != nullptr);
    REQUIRE(lv_obj_get_child_count(list) == 2); // one per tool
    auto part = [&](int tool, const char* name) {
        lv_obj_t* obj = lv_obj_find_by_name(lv_obj_get_child(list, tool), name);
        REQUIRE(obj != nullptr);
        return obj;
    };
    auto shown = [&](int tool, const char* name) { return !lv_obj_is_hidden(part(tool, name)); };
    auto text = [&](int tool, const char* name) {
        return std::string(lv_label_get_text(part(tool, name)));
    };

    CHECK(text(0, "tool_label") == "T0");
    CHECK(text(0, "material_label") == "PLA");
    CHECK(shown(0, "material_label"));
    CHECK_FALSE(shown(1, "material_label"));
    CHECK(shown(0, "chosen_swatch"));
    CHECK_FALSE(shown(0, "chosen_swatch_empty"));
    CHECK_FALSE(shown(0, "trigger_warn"));
    // Mapped onto an empty slot: a warning ring and the warning glyph.
    CHECK_FALSE(shown(1, "chosen_swatch"));
    CHECK(shown(1, "chosen_swatch_empty"));
    CHECK(shown(1, "trigger_warn"));
    CHECK(shown(0, "trigger_chevron"));

    // A tap opens the slot picker on the screen.
    const uint32_t before = lv_obj_get_child_count(lv_screen_active());
    lv_obj_send_event(lv_obj_get_child(list, 0), LV_EVENT_CLICKED, nullptr);
    CHECK(lv_obj_get_child_count(lv_screen_active()) > before);

    // Auto-color mode, through the toggle row's switch: the rows dim, lose
    // the chevron and stop taking taps.
    lv_obj_t* toggle =
        lv_obj_find_by_name(lv_obj_find_by_name(page.get_root(), "auto_color_map_row"), "toggle");
    REQUIRE(toggle != nullptr);
    REQUIRE_FALSE(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    lv_obj_add_state(toggle, LV_STATE_CHECKED);
    lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, nullptr);
    CHECK_FALSE(shown(0, "trigger_chevron"));
    CHECK_FALSE(lv_obj_is_clickable(lv_obj_get_child(list, 0)));
    // The rows rebuilt in auto-color mode; the toggle row stays, still on.
    CHECK(lv_obj_has_state(toggle, LV_STATE_CHECKED));
    FilamentMappingOverlayTestAccess::cancel(page);
    helix::ui::UpdateQueue::instance().drain();
}

// publish_chips() runs no queued work under itself (#1221).
//
// NavigationManager::go_back() is fully deferred, so a pop of the print-detail
// overlay can sit in the queue when set_used_tools() reaches
// publish_chips(). The pop deletes the container and calls
// on_ui_destroyed(). The rebuild must finish against the live container, the
// pop must run on the next tick, and the card must stay usable after it.

using helix::ui::FilamentMappingCard;

namespace {

struct MappingCardFixture : public LVGLTestFixture {
    FilamentMappingCard card;
    lv_obj_t* card_widget = nullptr;
    lv_obj_t* rows = nullptr;
    lv_obj_t* warning = nullptr;

    MappingCardFixture() {
        card_widget = lv_obj_create(test_screen());
        rows = lv_obj_create(card_widget);
        warning = lv_obj_create(card_widget);
        card.create(card_widget, rows, warning);
    }
};

} // namespace

TEST_CASE_METHOD(MappingCardFixture, "publish_chips: a pop queued ahead of it runs after it",
                 "[filament][mapping][filament_mapping][crash][1221][drain_reentrancy]") {
    // Stand in for the deferred go_back() that pops the print-detail overlay:
    // the same two steps destroy_overlay_ui() takes, in the same order.
    bool ran = false;
    helix::ui::queue_update([this, &ran]() {
        ran = true;
        helix::ui::safe_delete_deferred(rows); // nulls `rows`
        card.on_ui_destroyed();                // nulls rows_container_ / card_ / warning_container_
    });

    // set_used_tools() is the entry point the crash came through.
    REQUIRE_NOTHROW(card.set_used_tools(std::set<int>{0}));
    CHECK_FALSE(ran);
    CHECK(rows != nullptr);

    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(ran);
    REQUIRE(rows == nullptr);

    // The card outlives its widgets: a later call finds no container and does nothing.
    REQUIRE_NOTHROW(card.set_used_tools(std::set<int>{1}));
}

// Hand-picking a lane recomputes both mismatch warnings.

using helix::ToolMapping;
using helix::ui::FilamentSlotPicker;

namespace {

/// LVGLUITestFixture: the page needs every XML component registered.
struct MappingReclassifyFixture : public LVGLUITestFixture {
    /// One red PLA tool against three lanes: near-black PLA, red PLA and red PETG.
    static void seed(FilamentMappingOverlay& page) {
        page.set_tool_info({{0, 0xE72F1D, "PLA"}});
        page.set_available_slots({
            {0, 0, 0x080A0D, "PLA", false, -1},  // right material, wrong colour
            {1, 0, 0xE72F1D, "PLA", false, -1},  // the lane the file asked for
            {2, 0, 0xE72F1D, "PETG", false, -1}, // right colour, wrong material
        });

        // Seeded with both warnings standing.
        ToolMapping stale;
        stale.tool_index = 0;
        stale.mapped_slot = 0;
        stale.mapped_backend = 0;
        stale.material_mismatch = true;
        stale.color_mismatch = true;
        page.set_mappings({stale});
    }

    /// The mappings the page hands back at OK.
    static std::vector<ToolMapping> pick(FilamentMappingOverlay& page,
                                         const FilamentSlotPicker::Selection& selection) {
        std::vector<ToolMapping> out;
        page.set_on_mappings_updated([&out](std::vector<ToolMapping> m) { out = std::move(m); });
        FilamentMappingOverlayTestAccess::select_slot(page, 0, selection);
        FilamentMappingOverlayTestAccess::ok(page);
        helix::ui::UpdateQueue::instance().drain();
        return out;
    }
};

} // namespace

// Print start sends a remap only for a pick, and a card refresh re-seeds every row that is not
// one; "Auto" pairs no lane yet, so it has nothing to warn about.
TEST_CASE_METHOD(MappingReclassifyFixture,
                 "A pick comes back at OK as the user's, with both warnings recomputed",
                 "[filament_mapping][page][color_mismatch][routing]") {
    struct Row {
        const char* name;
        FilamentSlotPicker::Selection pick;
        bool material_mismatch;
        bool color_mismatch;
    };
    const Row row = GENERATE(values<Row>({
        {"the lane the file asked for", {1, 0, false}, false, false},
        {"wrong color", {0, 0, false}, false, true},
        {"wrong material", {2, 0, false}, true, false},
        {"Auto", {-1, -1, true}, false, false},
    }));
    CAPTURE(row.name);

    FilamentMappingOverlay page;
    seed(page);
    REQUIRE(page.open(test_screen()));

    const auto result = pick(page, row.pick);
    REQUIRE(result.size() == 1);
    CHECK(result[0].user_picked);
    CHECK(result[0].is_auto == row.pick.is_auto);
    if (!row.pick.is_auto)
        CHECK(result[0].mapped_slot == row.pick.slot_index);
    CHECK(result[0].material_mismatch == row.material_mismatch);
    CHECK(result[0].color_mismatch == row.color_mismatch);
}

// The remap page names a position in the printer's own word.
//
// Two paths reach a row's slot text. A mapping that resolves to an
// AvailableSlot is spelled by FilamentMapper::format_slot_label() from that
// slot's own noun; a mapping that resolves to nothing falls back to the active
// printer's noun. Both have to agree with what every other surface calls the
// position, so both are pinned here.

using helix::AmsState;
using helix::AvailableSlot;

namespace {

/// AmsBackendMock reports Happy Hare, so active_lane_noun() answers Gate and a
/// hardcoded "Slot" cannot pass either section.
struct MappingLabelFixture : public LVGLUITestFixture {
    MappingLabelFixture() {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        ams.deinit_subjects();
        // AmsState::init_subjects observes PrinterState's print-state subject;
        // it must exist first or the observer attaches to nothing.
        get_printer_state().init_subjects(false);
        ams.init_subjects(false);
        ams.set_backend(std::make_unique<AmsBackendMock>(4));
    }

    ~MappingLabelFixture() override {
        auto& ams = AmsState::instance();
        ams.clear_backends();
        helix::ui::UpdateQueue::instance().drain();
        ams.deinit_subjects();
    }

    static ToolMapping mapping_to(int slot) {
        ToolMapping m;
        m.tool_index = 0;
        m.mapped_slot = slot;
        m.mapped_backend = 0;
        return m;
    }
};

} // namespace

TEST_CASE_METHOD(MappingLabelFixture, "the remap row names a position in the printer's own word",
                 "[filament_mapping][page][i18n]") {
    REQUIRE(AmsState::instance().get_backend()->lane_noun() == helix::ui::LaneNoun::Gate);

    AvailableSlot known{1, 0, 0xE72F1D, "PLA", false, -1};
    known.local_slot_index = 1;
    known.noun = helix::ui::LaneNoun::Gate;

    FilamentMappingOverlay page;
    page.set_available_slots({known});

    SECTION("a mapping that resolves to a known slot is spelled from that slot's noun") {
        const std::string text =
            FilamentMappingOverlayTestAccess::slot_display_text(page, mapping_to(1));
        CHECK(text.find("Gate 2") != std::string::npos);
        CHECK(text.find("Slot") == std::string::npos);
    }

    SECTION("a mapping that resolves to nothing falls back to the active printer's noun") {
        // Slot 2 is not among the available slots, so find_mapped_slot() misses
        // and the fallback is what renders. 1-based, like every other surface.
        const std::string text =
            FilamentMappingOverlayTestAccess::slot_display_text(page, mapping_to(2));
        CHECK(text == "Gate 3");
    }
}

// FilamentMappingCard::should_show(): any used tool on a multi-tool printer, 2+ on a
//        single extruder, never a single lane under bypass. Whether the backend can edit its
//        mapping does not matter. With no filament system the card shows the loaded spool.

namespace {

/// A single extruder with no filament system at all: no AMS backend, one tool,
/// and whatever external spool record the test writes.
struct NoFilamentSystemCardFixture : LVGLUITestFixture {
    FilamentMappingCard card;
    lv_obj_t* card_widget = nullptr;
    lv_obj_t* rows = nullptr;

    NoFilamentSystemCardFixture() {
        auto& ams = AmsState::instance();
        ams.init_subjects(false);
        ams.clear_backends();
        ams.clear_external_spool_info();
        helix::ToolState::instance().deinit_subjects();
        helix::ToolState::instance().init_subjects(false);
        helix::PrinterDiscovery hw;
        hw.parse_objects(nlohmann::json::array({"extruder", "heater_bed", "gcode_move"}));
        helix::ToolState::instance().init_tools(hw);
        REQUIRE_FALSE(ams.is_available());
        REQUIRE_FALSE(helix::ToolState::instance().has_multiple_toolheads());

        card_widget = lv_obj_create(test_screen());
        rows = lv_obj_create(card_widget);
        FilamentMappingCard::init_subjects();
        lv_xml_create(rows, "filament_chip_row", nullptr);
        card.create(card_widget, rows, lv_obj_create(card_widget));
    }

    ~NoFilamentSystemCardFixture() override {
        AmsState::instance().clear_external_spool_info();
        helix::ui::UpdateQueue::instance().drain();
        AmsState::instance().deinit_subjects();
        helix::ToolState::instance().deinit_subjects();
    }

    static void load(const char* material, uint32_t rgb) {
        helix::SlotInfo spool;
        spool.material = material;
        spool.color_rgb = rgb;
        spool.status = helix::SlotStatus::LOADED;
        helix::AmsStateTestAccess::seed_external_spool(spool);
    }
};

using Chip = MappingCardRenderFixture;

} // namespace

TEST_CASE_METHOD(NoFilamentSystemCardFixture,
                 "No filament system: chips judge the loaded spool, then ask for a swap",
                 "[filament_mapping][visibility][loaded]") {
    struct Expect {
        const char* material;
        int severity;
        int slot_state; ///< 1 loaded dot, 3 swap, 4 question mark; -1 not stated
    };
    struct Row {
        const char* loaded; ///< nullptr: the loaded filament is unknown
        uint32_t rgb;
        std::optional<std::set<int>> used;
        std::vector<std::string> colors, materials;
        std::vector<Expect> chips;
    };
    const Row row = GENERATE(values<Row>({
        {"PLA", 0xFF0000, std::nullopt, {"#FF0000"}, {"PLA"}, {{"PLA", 0, 1}}},
        {"PLA", 0x00FF00, std::nullopt, {"#00FF00"}, {"PETG"}, {{"PETG", 2, -1}}},
        {nullptr, 0, std::nullopt, {"#00FF00"}, {"PETG"}, {{"PETG", 0, 4}}},
        // Nothing is loaded for a swap yet, so PETG is not judged against PLA.
        {"PLA",
         0xFF0000,
         std::set<int>{1, 2},
         {"#000000", "#FF0000", "#0000FF"},
         {"ABS", "PLA", "PETG"},
         {{"PLA", 0, -1}, {"PETG", 0, 3}}},
    }));
    CAPTURE(row.chips[0].material, row.chips[0].severity, row.chips.size());
    if (row.loaded)
        load(row.loaded, row.rgb);
    card.set_used_tools(row.used);
    card.update(row.colors, row.materials);
    REQUIRE(card.should_show());
    CHECK(card.shows_loaded());
    CHECK(card.get_mappings().empty());
    REQUIRE(Chip::chip_count() == static_cast<int>(row.chips.size()));
    for (int i = 0; i < Chip::chip_count(); ++i) {
        CAPTURE(i);
        CHECK(Chip::chip_string(i, "_material") == row.chips[i].material);
        CHECK(Chip::chip_string(i, "_slot").empty());
        CHECK(Chip::chip_int(i, "_severity") == row.chips[i].severity);
        if (row.chips[i].slot_state >= 0)
            CHECK(Chip::chip_int(i, "_slot_state") == row.chips[i].slot_state);
    }

    // A tap has nothing to open: no lane to pick.
    lv_obj_t* chip = lv_obj_find_by_name(rows, "filament_chip_0");
    REQUIRE(chip != nullptr);
    lv_obj_send_event(chip, LV_EVENT_CLICKED, nullptr);
    CHECK_FALSE(card.slot_picker().is_visible());

    // A blocked chip follows a spool edit.
    if (row.chips[0].severity == 2) {
        load(row.chips[0].material, row.rgb);
        card.refresh_slot_data();
        CHECK(Chip::chip_int(0, "_severity") == 0);
    }
    process_lvgl(100);
}

TEST_CASE_METHOD(NoFilamentSystemCardFixture,
                 "No filament system: a file naming no material shows no card",
                 "[filament_mapping][visibility][loaded]") {
    load("PLA", 0xFF0000);
    card.update({"#FF0000"}, {""});
    CHECK_FALSE(card.should_show());
    // Only the used tools count: an unused tool's material is not the file's.
    card.set_used_tools(std::set<int>{0});
    card.update({"#FF0000", "#00FF00"}, {"", "PLA"});
    CHECK_FALSE(card.should_show());
    process_lvgl(100);
}

TEST_CASE_METHOD(NoFilamentSystemCardFixture,
                 "A filament system arriving seeds the card; one leaving clears its mappings",
                 "[filament_mapping][visibility][loaded]") {
    load("PLA", 0xFF0000);
    card.update({"#FF0000", "#00FF00"}, {"PLA", "PETG"});
    REQUIRE(card.should_show());
    REQUIRE(card.shows_loaded());
    REQUIRE(card.get_mappings().empty());

    auto& ams = AmsState::instance();
    auto owned = std::make_unique<helix::AmsBackendMock>(2);
    helix::AmsBackendMock* const backend = owned.get();
    backend->set_operation_delay(0);
    ams.set_backend(std::move(owned));
    backend->start();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE(ams.is_available());

    int changed = 0;
    card.set_on_mappings_changed([&changed] { ++changed; });
    card.refresh_slot_data();
    REQUIRE(card.should_show());
    CHECK_FALSE(card.shows_loaded());
    const auto mappings = card.get_mappings();
    REQUIRE(mappings.size() == 2);
    CHECK_FALSE(card.get_available_slots().empty());
    CHECK(changed == 1);
    // Seeded onto the mock's lanes, so neither chip is the red no-lane state.
    REQUIRE(Chip::chip_count() == 2);
    CHECK(Chip::chip_int(0, "_slot_state") != 0);
    CHECK(Chip::chip_int(1, "_slot_state") != 0);
    CHECK_FALSE(Chip::chip_string(0, "_slot").empty());

    helix::ui::UpdateQueue::instance().drain();
    backend->stop();
    ams.clear_backends();
    helix::ui::UpdateQueue::instance().drain();
    REQUIRE_FALSE(ams.is_available());
    card.refresh_slot_data();
    REQUIRE(card.should_show());
    CHECK(card.shows_loaded());
    CHECK(card.get_mappings().empty());
    CHECK(card.get_available_slots().empty());
    process_lvgl(100);
}
