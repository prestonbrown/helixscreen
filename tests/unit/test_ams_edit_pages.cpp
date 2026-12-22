// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// The lane spool editor's pages: how each one is reached and left, and the
// jobs that finish on them (Clear Lane and its archive, Same Filament, the Add
// to Spoolman box, Use moving a spool between lanes).

#include "ui_ams_edit_overlay.h"
#include "ui_ams_lane_settings.h"
#include "ui_color_picker_page.h"
#include "ui_component_keypad.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_swatch.h"

#include "../../src/ui/filament/ui_spool_canvas_internal.h"
#include "../test_helpers/ams_edit_overlay_view_access.h"
#include "../test_helpers/backend_user_edit.h"
#include "../test_helpers/modal_answer.h"
#include "../test_helpers/print_state_test_drivers.h"
#include "../test_helpers/toast_log.h"
#include "ams_backend_mock.h"
#include "ams_state.h"
#include "config.h"
#include "core/text_io.h"
#include "core/update_queue.h"
#include "display_numbering.h"
#include "filament_catalog.h"
#include "filament_favorites.h"
#include "filament_variants.h"
#include "lane_spool_history.h"
#include "lane_translation.h"
#include "material_settings_manager.h"
#include "moonraker_client_mock_spoolman.h"
#include "theme_manager.h"

#include <cstdio>
#include <cstdlib>
#include <optional>

#include "../catch_amalgamated.hpp"

namespace {

/// A lane holding a described spool, as a user edit leaves it.
SlotInfo describe_lane(AmsBackendMock& backend, int slot, const char* material) {
    SlotInfo info = backend.get_slot_info(slot);
    info.material = material;
    info.brand = "eSUN";
    info.color_rgb = 0x2050C0;
    info.multi_color_hexes.clear();
    info.color_mode.clear();
    info.status = SlotStatus::AVAILABLE;
    REQUIRE(helix::test::apply_edit(backend, slot, info).success());
    return backend.get_slot_info(slot);
}

struct PagesFixture : OverlayConsumerCommitFixture {
    AmsEditOverlay& overlay = get_ams_edit_overlay();
    AmsEditOverlayViewTestAccess access{overlay};
    std::optional<AmsEditOverlay::EditResult> result;

    ~PagesFixture() override {
        ModalStack::instance().clear();
        set_spoolman_available(false);
    }

    void open(int slot, const SlotInfo& info, bool open_on_picker = false) {
        REQUIRE(overlay.show_for_slot(
            test_screen(), slot, info, &api,
            [this](const AmsEditOverlay::EditResult& r) {
                result = r;
                commit_like_consumer(r);
            },
            open_on_picker));
        settle();
    }

    void settle() {
        UpdateQueue::instance().drain();
        process_lvgl(10);
        UpdateQueue::instance().drain();
    }

    void back() {
        access.call_handle_back();
        settle();
    }

    /// Pick @p index on the color page's Single / Gradient / Coaxial dropdown,
    /// as a finger does.
    void pick_color_mode(lv_obj_t* dropdown, int index) {
        lv_dropdown_set_selected(dropdown, static_cast<uint32_t>(index));
        lv_obj_send_event(dropdown, LV_EVENT_VALUE_CHANGED, nullptr);
        settle();
    }
};

/// Stars @p ids in the app-wide favorites for one test.
struct StarredFavorites {
    explicit StarredFavorites(const std::vector<std::string>& ids) {
        helix::Config::get_instance()->set(helix::filament_favorites::kFavoriteIdsPath, ids);
    }
    ~StarredFavorites() {
        helix::Config::get_instance()->set(helix::filament_favorites::kFavoriteIdsPath,
                                           std::vector<std::string>{});
    }
};

/// The first @p n catalog products of named makers, in catalog order.
std::vector<const helix::printer::EffectiveFilament*>
catalog_products(const helix::printer::FilamentCatalog& catalog, size_t n) {
    std::vector<const helix::printer::EffectiveFilament*> out;
    for (const auto& brand : catalog.all_brands()) {
        if (helix::text_io::equals_ignore_case(brand, "Generic")) {
            continue;
        }
        for (const auto* ef : catalog.products_for_brand(brand)) {
            if (out.size() < n) {
                out.push_back(ef);
            }
        }
    }
    return out;
}
void seed_spool(MoonrakerClientMock& client, int id) {
    auto& spools = client.spoolman_mock().get_mock_spools();
    spools.clear();
    SpoolInfo record;
    record.id = id;
    record.vendor = "eSUN";
    record.material = "PLA";
    record.color_hex = "2050C0";
    spools.push_back(record);
}

bool archived(MoonrakerClientMock& client, int id) {
    for (const auto& update : client.spoolman_mock().spool_updates) {
        if (update.spool_id == id && update.patch.value("archived", false)) {
            return true;
        }
    }
    return false;
}
} // namespace

TEST_CASE_METHOD(PagesFixture, "each page's Back returns to the page that opened it",
                 "[ams_edit_overlay][pages]") {
    const SlotInfo lane = describe_lane(*backend, 1, "PLA");
    open(1, lane);
    REQUIRE(access.page() == AmsEditOverlay::kPageSummary);

    // Filament: leaving the page sends the pick. The lane is linked to a Spoolman spool and
    // Spoolman is offline, so the brand and material cannot be saved: the pick stays, with why.
    access.open_page(AmsEditOverlay::kPageFilament);
    REQUIRE(access.page() == AmsEditOverlay::kPageFilament);
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    back();
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.subject_text("ams_edit_material_line").rfind("PETG", 0) == 0);
    CHECK(access.is_dirty());
    CHECK(access.save_error() == "Spoolman is offline, so brand and material can't be saved.");

    // Lane Settings.
    access.click("lane_line");
    REQUIRE(access.page() == AmsEditOverlay::kPageLane);
    back();
    CHECK(access.page() == AmsEditOverlay::kPageSummary);

    // New Spool, and Back to the lane's own spool.
    access.click("btn_my_spools");
    REQUIRE(access.page() == AmsEditOverlay::kPageList);
    back();
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.mode() == AmsEditOverlay::kModeEdit);
    CHECK(access.subject_text("ams_edit_material_line").rfind("PETG", 0) == 0);

    // The summary's Back closes: every change is already saved.
    back();
    settle();
    REQUIRE(result.has_value());
    CHECK_FALSE(result->saved);
}

TEST_CASE_METHOD(PagesFixture, "an empty lane's New Spool pages lead back to it",
                 "[ams_edit_overlay][pages]") {
    SlotInfo ran_out = describe_lane(*backend, 1, "PLA");
    ran_out.status = SlotStatus::EMPTY;
    open(1, ran_out);
    REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);
    CHECK(access.subject_text("ams_edit_empty_title") == "Gate 2 is empty");

    access.click("btn_choose_spool");
    REQUIRE(access.page() == AmsEditOverlay::kPageList);
    back();
    CHECK(access.page() == AmsEditOverlay::kPageEmpty);

    // Not Listed? Add New Spool: a full 1 kg Generic spool, held on the summary.
    access.click("btn_choose_spool");
    access.click("btn_add_new");
    REQUIRE(access.page() == AmsEditOverlay::kPageFilament);
    back();
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.adding() == 1);
    CHECK(access.subject_text("ams_edit_remaining_text") == "1000 g");
    CHECK(access.subject_text("ams_edit_product_line") == "Generic PLA");
    CHECK(access.subject_text("ams_edit_material_line").rfind("PLA", 0) == 0);
    back();
    CHECK(access.page() == AmsEditOverlay::kPageEmpty);
    CHECK(access.adding() == 0);
    CHECK_FALSE(result.has_value());
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "Clear Lane asks first and archives the spool only when ticked",
                 "[ams_edit_overlay][pages][clear_spool][review]") {
    struct Row {
        const char* name;
        float grams;
        bool ran_out;
        bool spoolman;
        bool ticked;  ///< how the box opens
        bool archive; ///< and whether the spool ends up archived
        bool working_spool_moved_off;
    };
    const auto row = GENERATE(values<Row>({
        {"all but gone", 15, false, true, true, true, true},
        {"ran out while linked", 300, true, true, true, true, false},
        {"plenty left: kept", 600, false, true, false, false, false},
        {"plenty left, ticked by hand", 600, false, true, false, true, false},
        {"Spoolman gone: no box", 15, false, false, false, false, true},
    }));
    CAPTURE(row.name);
    seed_spool(client, 40);
    set_spoolman_available(row.spoolman);
    SlotInfo lane = describe_lane(*backend, 1, "PLA");
    lane.spoolman_id = 40;
    lane.total_weight_g = 1000;
    lane.remaining_weight_g = row.grams;
    if (row.ran_out) {
        lane.status = SlotStatus::EMPTY;
    }
    REQUIRE(helix::test::apply_edit(*backend, 1, lane).success());
    open(1, lane);
    REQUIRE(access.clear_visible() == 1);
    // A ran-out lane opens on its empty page, which has its own Clear.
    CHECK(access.page() ==
          (row.ran_out ? AmsEditOverlay::kPageEmpty : AmsEditOverlay::kPageSummary));
    const char* clear = row.ran_out ? "btn_clear_empty" : "btn_clear_spool";
    REQUIRE(access.shown(clear));
    // The box follows the lane's own spool, not the one the form holds.
    if (row.working_spool_moved_off) {
        access.set_working_info(SlotInfo{});
    }
    access.click(clear);
    settle();
    REQUIRE_FALSE(ModalStack::instance().stack_empty());
    CHECK(helix::test::top_modal_text().find("Clear Gate 2?") != std::string::npos);
    lv_obj_t* check =
        lv_obj_find_by_name(ModalStack::instance().top_dialog(), "clear_archive_check");
    REQUIRE(check != nullptr);
    CHECK(lv_obj_is_hidden(check) == !row.spoolman);
    CHECK(lv_obj_has_state(check, LV_STATE_CHECKED) == row.ticked);
    if (row.archive != row.ticked) {
        lv_obj_add_state(check, LV_STATE_CHECKED);
        lv_obj_send_event(check, LV_EVENT_VALUE_CHANGED, nullptr);
    }
    helix::test::answer_top_modal("btn_primary");
    settle();

    CHECK(backend->get_slot_info(1).spoolman_id == 0);
    CHECK(backend->get_slot_info(1).material.empty());
    CHECK(access.page() == AmsEditOverlay::kPageEmpty);
    CHECK(access.subject_text("ams_edit_last_material").rfind("PLA", 0) == 0);
    CHECK(archived(client, 40) == row.archive);
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "Cancel and an untracked spool's Clear leave Spoolman alone",
                 "[ams_edit_overlay][pages][clear_spool]") {
    const SlotInfo lane = describe_lane(*backend, 1, "PLA");
    open(1, lane);
    access.click("btn_clear_spool");
    settle();
    lv_obj_t* check =
        lv_obj_find_by_name(ModalStack::instance().top_dialog(), "clear_archive_check");
    REQUIRE(check != nullptr);
    CHECK(lv_obj_is_hidden(check));

    helix::test::answer_top_modal("btn_secondary");
    settle();
    CHECK(ModalStack::instance().stack_empty());
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(backend->get_slot_info(1).material == "PLA");

    access.click("btn_clear_spool");
    settle();
    helix::test::answer_top_modal("btn_primary");
    settle();
    CHECK(backend->get_slot_info(1).material.empty());
    CHECK(client.spoolman_mock().spool_updates.empty());
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture,
                 "Same Filament, New Spool assigns a full spool of what the lane held",
                 "[ams_edit_overlay][pages][same_filament]") {
    SlotInfo ran_out = describe_lane(*backend, 1, "PETG");
    ran_out.remaining_weight_g = 0;
    ran_out.total_weight_g = 750;
    ran_out.status = SlotStatus::EMPTY;

    int created = 0;
    SECTION("without Spoolman: the lane alone") {
        set_spoolman_available(false);
    }
    SECTION("with Spoolman: a new Spoolman spool") {
        set_spoolman_available(true);
        client.spoolman_mock().get_mock_spools().clear();
        client.spoolman_mock().next_created_filament_id = 117;
        client.spoolman_mock().next_created_spool_id = 152;
        created = 152;
    }
    open(1, ran_out);
    REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);
    REQUIRE(access.shown("btn_same_filament"));
    access.click("btn_same_filament");
    settle();
    settle();

    REQUIRE(result.has_value());
    CHECK(result->saved);
    const SlotInfo now = backend->get_slot_info(1);
    CHECK(now.material == "PETG");
    CHECK(now.brand == "eSUN");
    CHECK(now.color_rgb == 0x2050C0U);
    CHECK(now.remaining_weight_g == Catch::Approx(1000.0f));
    CHECK(now.total_weight_g == Catch::Approx(1000.0f));
    CHECK(now.spoolman_id == created);
    CHECK(client.spoolman_mock().created_spools.size() == (created ? 1U : 0U));
}

TEST_CASE_METHOD(PagesFixture,
                 "a spool being added stages its panels and saves only on Assign Spool",
                 "[ams_edit_overlay][pages][filament_panel]") {
    const SlotInfo lane_before = backend->get_slot_info(1);
    open(1, SlotInfo{});
    access.click("btn_choose_spool");
    access.click("btn_add_new");
    back();
    REQUIRE(access.shown("btn_add_spool"));
    CHECK_FALSE(access.shown("btn_my_spools"));

    // The Filament panel's Confirm stages the pick.
    access.click("filament_tile");
    settle();
    REQUIRE(access.brand_panel_open());
    access.call_brand_chip(0);
    access.call_product_chip(0);
    access.call_confirm_panel();
    settle();
    process_lvgl(400);
    CHECK_FALSE(access.brand_panel_open());
    // So does the color page's, and the keypad's.
    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    REQUIRE(page.view().attached());
    page.view().pick_cell(31);
    page.confirm();
    settle();
    process_lvgl(400);
    access.confirm_weight(500);
    settle();
    CHECK_FALSE(result.has_value());
    CHECK(backend->get_slot_info(1).material == lane_before.material);
    CHECK(backend->get_slot_info(1).color_rgb == lane_before.color_rgb);

    access.click("btn_add_spool");
    settle();
    settle();
    REQUIRE(result.has_value());
    CHECK(result->saved);
    const SlotInfo saved = backend->get_slot_info(1);
    CHECK(saved.color_rgb == helix::color_palette(helix::ColorPalette::Filament)[31]);
    CHECK(saved.remaining_weight_g == Catch::Approx(500.0f));
}

TEST_CASE_METHOD(PagesFixture, "Save on a new spool follows the Add to Spoolman box",
                 "[ams_edit_overlay][pages][add_to_spoolman]") {
    set_spoolman_available(true);
    client.spoolman_mock().get_mock_spools().clear();
    client.spoolman_mock().next_created_filament_id = 117;
    client.spoolman_mock().next_created_spool_id = 152;
    open(1, SlotInfo{});
    access.click("btn_choose_spool");
    access.click("btn_add_new");
    REQUIRE(access.shown("add_to_spoolman_check"));
    CHECK(lv_obj_has_state(access.widget("add_to_spoolman_check"), LV_STATE_CHECKED));
    REQUIRE(access.pick_dropdown("dropdown_material", "ABS"));
    access.call_apply_color(0xFFFFFF);

    bool ticked = true;
    SECTION("ticked: filed in Spoolman") {}
    SECTION("unticked: the lane alone") {
        ticked = false;
        lv_obj_t* box = access.widget("add_to_spoolman_check");
        lv_obj_remove_state(box, LV_STATE_CHECKED);
        lv_obj_send_event(box, LV_EVENT_VALUE_CHANGED, nullptr);
    }
    back();
    CHECK_FALSE(result.has_value()); // nothing is saved until the button is pressed
    REQUIRE(access.shown("btn_add_spool"));
    access.click("btn_add_spool");
    settle();
    settle();

    REQUIRE(result.has_value());
    CHECK(result->saved);
    CHECK(backend->get_slot_info(1).material == "ABS");
    CHECK(backend->get_slot_info(1).spoolman_id == (ticked ? 152 : 0));
    CHECK(client.spoolman_mock().created_spools.size() == (ticked ? 1U : 0U));
}

TEST_CASE_METHOD(PagesFixture, "Use moves a spool another lane holds",
                 "[ams_edit_overlay][pages][picker]") {
    SlotInfo lane3 = describe_lane(*backend, 3, "PETG");
    lane3.spoolman_id = 22;
    REQUIRE(helix::test::apply_edit(*backend, 3, lane3).success());
    REQUIRE(backend->get_slot_info(3).spoolman_id == 22);

    open(0, backend->get_slot_info(0), /*open_on_picker=*/true);
    SpoolInfo a;
    a.id = 11;
    a.vendor = "Polymaker";
    a.material = "PLA";
    a.color_hex = "1A1A2E";
    SpoolInfo b;
    b.id = 22;
    b.vendor = "eSUN";
    b.material = "PETG";
    b.color_hex = "00FF00";
    access.set_cached_spools({a, b});
    access.use_spool(22);
    settle();

    REQUIRE(result.has_value());
    CHECK(result->saved);
    CHECK(backend->get_slot_info(0).spoolman_id == 22);
    CHECK(backend->get_slot_info(3).spoolman_id == 0);
}

TEST_CASE_METHOD(PagesFixture,
                 "the Filament row's product says the material; Material shows only without one",
                 "[ams_edit_overlay][pages][filament_rows]") {
    // Any named brand's first product, from the catalog itself.
    const auto catalog = helix::printer::FilamentCatalog::load_full();
    const auto* product = catalog_products(catalog, 1).front();

    open(1, describe_lane(*backend, 1, "PLA"));
    access.open_page(AmsEditOverlay::kPageFilament);
    settle();
    REQUIRE(access.pick_dropdown("dropdown_brand", product->brand));
    settle();
    // A brand with no product picked yet: Material says what the spool is.
    CHECK(access.shown("dropdown_product"));
    CHECK(access.shown("dropdown_material"));

    // A product carries its material and type, and Material steps aside.
    REQUIRE(access.pick_dropdown("dropdown_product", product->name));
    settle();
    CHECK_FALSE(access.shown("dropdown_material"));
    CHECK(access.sel().family == filament::display_family(product->type));
    CHECK(access.sel().product_id == product->id);

    // "Other…": described by Material again.
    REQUIRE(access.pick_dropdown("dropdown_product", "Other…"));
    settle();
    CHECK(access.sel().product_id.empty());
    CHECK(access.shown("dropdown_material"));

    // Generic: no Product; one Material list of precise types beside Brand,
    // each family's types in the catalog's order.
    REQUIRE(access.pick_dropdown("dropdown_brand", "Generic"));
    settle();
    CHECK_FALSE(access.shown("dropdown_product"));
    CHECK(access.shown("dropdown_material"));
    CHECK(access.widget("dropdown_variant") == nullptr);
    std::vector<std::string> expected;
    for (const auto& v : catalog.variants_in_family("ASA")) {
        expected.push_back(filament::compose_family_type("ASA", v.label));
    }
    REQUIRE(expected.size() > 1);
    const std::string options = "\n" + access.dropdown_options("dropdown_material") + "\n";
    size_t at = 0;
    for (const auto& type : expected) {
        INFO(type);
        at = options.find("\n" + type + "\n", at);
        REQUIRE(at != std::string::npos);
    }

    // One pick says the precise type; the lane keeps it, and the material a
    // slicer matches reduces from it.
    const std::string precise = expected.back();
    REQUIRE(access.pick_dropdown("dropdown_material", precise));
    settle();
    CHECK(access.sel().family == "ASA");
    back();
    CHECK(access.subject_text("ams_edit_material_line").rfind(precise + " · ", 0) == 0);
    // Save stages the pick into the lane record it writes.
    access.call_handle_save();
    settle();
    CHECK(access.working_info().material == precise);
    CHECK(filament::slicer_material(precise) == "ASA");
    close_editor_overlay();
}

namespace {
/// The machine runs a job for one case, and is free again after it.
struct ScopedPrinting {
    ScopedPrinting() {
        helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::PRINTING);
    }
    ~ScopedPrinting() {
        helix::test::set_wire_state(get_printer_state(), helix::PrintJobState::STANDBY);
    }
};

/// Spoolman knows spool @p id.
} // namespace

TEST_CASE_METHOD(
    PagesFixture,
    "Clear on the lane the print draws from is greyed, and a stale confirm archives nothing",
    "[ams_edit_overlay][pages][clear_spool][review]") {
    set_spoolman_available(true);
    seed_spool(client, 40);
    REQUIRE(backend->slot_is_actively_loaded(0));
    SlotInfo lane = describe_lane(*backend, 0, "PLA");
    lane.spoolman_id = 40;
    lane.remaining_weight_g = 15; // all but gone: the archive box opens ticked
    lane.total_weight_g = 1000;
    REQUIRE(helix::test::apply_edit(*backend, 0, lane).success());

    SECTION("mid-print: greyed with the reason") {
        ScopedPrinting printing;
        open(0, backend->get_slot_info(0));
        REQUIRE(access.shown("btn_clear_spool"));
        CHECK(lv_obj_has_state(access.widget("btn_clear_spool"), LV_STATE_DISABLED));
        CHECK(access.shown("clear_hint"));
        CHECK(access.subject_text("ams_edit_clear_hint").find("feeding the current print") !=
              std::string::npos);
    }
    SECTION("a confirmation opened before the print started") {
        open(0, backend->get_slot_info(0));
        CHECK_FALSE(lv_obj_has_state(access.widget("btn_clear_spool"), LV_STATE_DISABLED));
        access.click("btn_clear_spool");
        settle();
        REQUIRE_FALSE(ModalStack::instance().stack_empty());
        ScopedPrinting printing;
        helix::test::answer_top_modal("btn_primary");
        settle();
        // Refused: the lane keeps its spool, the editor its summary, Spoolman the spool.
        CHECK(backend->get_slot_info(0).spoolman_id == 40);
        CHECK(access.page() == AmsEditOverlay::kPageSummary);
        CHECK_FALSE(archived(client, 40));
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "Use never moves a spool off the lane the print draws from",
                 "[ams_edit_overlay][pages][picker][review]") {
    REQUIRE(backend->slot_is_actively_loaded(0));
    SlotInfo lane0 = describe_lane(*backend, 0, "PETG");
    lane0.spoolman_id = 22;
    REQUIRE(helix::test::apply_edit(*backend, 0, lane0).success());
    ScopedPrinting printing;
    open(1, backend->get_slot_info(1), /*open_on_picker=*/true);
    SpoolInfo b;
    b.id = 22;
    b.vendor = "eSUN";
    b.material = "PETG";
    access.set_cached_spools({b});
    access.call_render_spool_list("");
    settle();
    lv_obj_t* row = lv_obj_get_child(access.widget("picker_spool_list"), 0);
    REQUIRE(row != nullptr);
    CHECK(lv_obj_has_state(lv_obj_find_by_name(row, "row_use"), LV_STATE_DISABLED));
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(row, "row_detail")))
              .find("feeding the print") != std::string::npos);
    // Even a tap that gets through leaves both lanes as they were.
    access.use_spool(22);
    settle();
    CHECK(backend->get_slot_info(0).spoolman_id == 22);
    CHECK(backend->get_slot_info(1).spoolman_id != 22);
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "tapping anywhere on a spool row picks it, as Use does",
                 "[ams_edit_overlay][pages][picker]") {
    SpoolInfo held;
    held.id = 22;
    held.vendor = "eSUN";
    held.material = "PETG";
    held.color_hex = "00FF00";
    SpoolInfo other;
    other.id = 11;
    other.vendor = "Polymaker";
    other.material = "PLA";
    other.color_hex = "1A1A2E";
    SlotInfo lane0 = describe_lane(*backend, 0, "PETG");
    lane0.spoolman_id = held.id;
    REQUIRE(helix::test::apply_edit(*backend, 0, lane0).success());

    open(0, backend->get_slot_info(0), /*open_on_picker=*/true);
    access.set_cached_spools({held, other});
    access.call_render_spool_list("");
    settle();
    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(lv_obj_get_child_count(list) == 2);

    // The row of the spool the lane holds picks nothing.
    lv_obj_t* row = lv_obj_get_child(list, 0);
    REQUIRE(lv_obj_is_hidden(lv_obj_find_by_name(row, "row_use")));
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK_FALSE(result.has_value());

    // Another row, tapped on its name rather than its button.
    row = lv_obj_get_child(list, 1);
    REQUIRE(lv_obj_is_clickable(row));
    lv_obj_send_event(row, LV_EVENT_CLICKED, nullptr);
    settle();
    REQUIRE(result.has_value());
    CHECK(result->saved);
    CHECK(backend->get_slot_info(0).spoolman_id == other.id);
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "the remaining field shows an unknown weight as a full spool",
                 "[ams_edit_overlay][pages][weight][review]") {
    SlotInfo lane = describe_lane(*backend, 1, "PLA");
    lane.remaining_weight_g = -1; // unknown: shown as a full spool of the default size
    lane.total_weight_g = -1;
    REQUIRE(helix::test::apply_edit(*backend, 1, lane).success());
    open(1, backend->get_slot_info(1));
    REQUIRE(access.subject_text("ams_edit_remaining_text") == "1000 g");
    SECTION("a confirmed weight is kept within the default size") {
        access.confirm_weight(500);
        settle();
        CHECK(backend->get_slot_info(1).remaining_weight_g == Catch::Approx(500.0f));
        CHECK(backend->get_slot_info(1).total_weight_g == Catch::Approx(1000.0f));
        CHECK(access.subject_text("ams_edit_remaining_text") == "500 g");
    }
    SECTION("a new spool starts from its full 1 kg") {
        access.click("btn_my_spools");
        access.click("btn_add_new");
        access.call_handle_back();
        CHECK(access.subject_text("ams_edit_remaining_text") == "1000 g");
    }
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture,
                 "a refused Filament Confirm keeps the panel open and Back drops the pick",
                 "[ams_edit_overlay][pages][filament_panel]") {
    // The lane is linked to a Spoolman spool and Spoolman is offline: the brand cannot be saved.
    const SlotInfo lane = describe_lane(*backend, 1, "PLA");
    open(1, lane);
    const std::string brand_before = access.working_info().brand;
    access.click("filament_tile");
    REQUIRE(access.brand_panel_open());
    access.call_brand_chip(0);
    access.call_product_chip(0);
    access.call_confirm_panel();
    settle();
    CHECK(access.brand_panel_open());
    CHECK(AmsEditOverlayViewTestAccess::subject_int("ams_edit_save_state") == 2);
    CHECK_FALSE(access.subject_text("ams_edit_save_error").empty());
    CHECK(lv_obj_is_hidden(access.panel_widget("brand_error")) == false);

    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    CHECK_FALSE(access.brand_panel_open());
    CHECK(access.working_info().brand == brand_before);
    CHECK_FALSE(access.is_dirty());
    CHECK(AmsEditOverlayViewTestAccess::subject_int("ams_edit_save_state") == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture,
                 "a Clear confirmation left open over another lane's editor does nothing",
                 "[ams_edit_overlay][pages][clear_spool][review]") {
    const SlotInfo lane1 = describe_lane(*backend, 1, "PLA");
    const SlotInfo lane2 = describe_lane(*backend, 2, "PETG");
    open(1, lane1);
    access.click("btn_clear_spool");
    settle();
    REQUIRE_FALSE(ModalStack::instance().stack_empty());
    // The editor moves to another lane under the open confirmation.
    open(2, lane2);
    helix::test::answer_top_modal("btn_primary");
    settle();
    CHECK(backend->get_slot_info(1).material == "PLA");
    CHECK(backend->get_slot_info(2).material == "PETG");
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    close_editor_overlay();
}

TEST_CASE_METHOD(
    PagesFixture,
    "Single / Gradient / Coaxial lives on the color page the editor opens, and only there",
    "[ams_edit_overlay][pages][multi_color]") {
    open(0, describe_lane(*backend, 0, "PLA"));
    access.open_page(AmsEditOverlay::kPageFilament);
    settle();
    // The Filament strip has no "+": adding colors is the color page's.
    CHECK_FALSE(access.shown("btn_add_color"));

    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    REQUIRE(page.view().attached());
    lv_subject_t* host = lv_xml_get_subject(nullptr, "color_picker_host_controls");
    REQUIRE(host != nullptr);
    CHECK(lv_subject_get_int(host) == 1);
    lv_obj_t* mode = lv_obj_find_by_name(page.get_root(), "multi_color_mode");
    REQUIRE(mode != nullptr);
    lv_obj_t* dots = lv_obj_find_by_name(page.get_root(), "dots");
    REQUIRE(dots != nullptr);
    // Single: one color, no dots.
    CHECK(lv_dropdown_get_selected(mode) == AmsEditOverlay::kColorModeSingle);
    CHECK(lv_obj_is_visible(mode));
    CHECK_FALSE(lv_obj_is_visible(dots));

    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
    close_editor_overlay();

    // Any other host (LEDs, themes, Spoolman) opens the bare picker.
    helix::ui::ColorPickerConfig cfg;
    cfg.palette = helix::ColorPalette::Led;
    cfg.strip = helix::ui::ColorStrip::LedRecents;
    page.open(test_screen(), 0xFF0000, cfg, nullptr, nullptr);
    settle();
    CHECK(lv_subject_get_int(host) == 0);
    CHECK(lv_obj_find_by_name(page.get_root(), "multi_color_mode") == nullptr);
    NavigationManager::instance().go_back();
    settle();
    process_lvgl(400);
}

TEST_CASE_METHOD(PagesFixture,
                 "Single, Gradient and Coaxial reach the lane and the linked Spoolman filament",
                 "[ams_edit_overlay][pages][multi_color][spoolman]") {
    set_spoolman_available(true);
    auto& spools = client.spoolman_mock().get_mock_spools();
    spools.clear();
    SpoolInfo record;
    record.id = 40;
    record.filament_id = 3;
    record.vendor = "eSUN";
    record.material = "PLA";
    record.color_hex = "2050C0";
    SlotInfo lane = describe_lane(*backend, 1, "PLA");
    lane.spoolman_id = 40;

    int pick = AmsEditOverlay::kColorModeGradient;
    std::string lane_mode = "gradient";
    std::string direction = "longitudinal";
    SECTION("Gradient from one color") {}
    SECTION("Coaxial from one color") {
        pick = AmsEditOverlay::kColorModeCoaxial;
        lane_mode = "coaxial";
        direction = "coaxial";
    }
    SECTION("Single from two colors") {
        pick = AmsEditOverlay::kColorModeSingle;
        lane.multi_color_hexes = "#2050C0,#C0C0C0";
        lane.color_mode = "coaxial";
        record.multi_color_hexes = "2050C0,C0C0C0";
        record.multi_color_direction = "coaxial";
        lane_mode.clear();
        direction.clear();
    }
    spools.push_back(record);
    REQUIRE(helix::test::apply_edit(*backend, 1, lane).success());
    open(1, backend->get_slot_info(1));
    access.open_page(AmsEditOverlay::kPageFilament);
    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    lv_obj_t* mode = lv_obj_find_by_name(page.get_root(), "multi_color_mode");
    REQUIRE(mode != nullptr);
    pick_color_mode(mode, pick);
    const std::vector<uint32_t> colors = access.draft_colors();
    REQUIRE(colors.size() == (pick == AmsEditOverlay::kColorModeSingle ? 1u : 2u));
    CHECK(colors.front() == 0x2050C0);
    client.spoolman_mock().next_created_filament_id = 117;
    // Confirm on the color page sends the colors.
    page.confirm();
    settle();
    process_lvgl(400);
    settle();
    // One color close to a filament on file is offered first: file a new one.
    if (!ModalStack::instance().stack_empty()) {
        REQUIRE(pick == AmsEditOverlay::kColorModeSingle);
        helix::test::answer_top_modal("btn_secondary");
        settle();
    }

    // The lane: the list and its mode, or one color and no mode.
    const SlotInfo saved = backend->get_slot_info(1);
    CHECK(saved.color_rgb == 0x2050C0);
    if (colors.size() == 2) {
        CHECK(AmsEditOverlay::split_color_list(saved.multi_color_hexes) == colors);
    } else {
        CHECK(saved.multi_color_hexes.empty());
    }
    CHECK(saved.color_mode == lane_mode);

    // Spoolman: a filament of those colors and that direction, the spool moved to it.
    const auto& created = client.spoolman_mock().created_filaments;
    REQUIRE(created.size() == 1);
    INFO(created[0].dump());
    if (colors.size() == 2) {
        char second[7];
        std::snprintf(second, sizeof second, "%06X", static_cast<unsigned>(colors[1]));
        CHECK(created[0].value("multi_color_hexes", std::string()) ==
              std::string("2050C0,") + second);
        CHECK(created[0].value("multi_color_direction", std::string()) == direction);
        CHECK_FALSE(created[0].contains("color_hex"));
    } else {
        CHECK(created[0].value("color_hex", std::string()) == "2050C0");
        CHECK_FALSE(created[0].contains("multi_color_hexes"));
        CHECK_FALSE(created[0].contains("multi_color_direction"));
    }
    bool repointed = false;
    for (const auto& update : client.spoolman_mock().spool_updates) {
        if (update.spool_id == 40 && update.patch.value("filament_id", 0) == 117) {
            repointed = true;
        }
    }
    CHECK(repointed);
    if (overlay.is_visible()) {
        close_editor_overlay();
    }
}

namespace {} // namespace

TEST_CASE_METHOD(PagesFixture,
                 "the color page's Translucent checkbox is staged, and Confirm commits it",
                 "[ams_edit_overlay][pages][translucent]") {
    open(0, describe_lane(*backend, 0, "PETG"));
    REQUIRE_FALSE(backend->get_slot_info(0).translucent);
    access.call_open_color_page();
    settle();
    auto& page = helix::ui::get_color_picker_page();
    REQUIRE(page.view().attached());
    lv_obj_t* box = lv_obj_find_by_name(page.get_root(), "translucent_check");
    REQUIRE(box != nullptr);
    CHECK_FALSE(lv_obj_has_state(box, LV_STATE_CHECKED));

    lv_obj_add_state(box, LV_STATE_CHECKED);
    lv_obj_send_event(box, LV_EVENT_VALUE_CHANGED, nullptr);
    settle();
    // Staged: Save lights, the lane waits.
    CHECK(access.is_dirty());
    CHECK_FALSE(backend->get_slot_info(0).translucent);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_edit_translucent")) == 1);

    page.confirm();
    settle();
    process_lvgl(400);
    settle();
    CHECK(backend->get_slot_info(0).translucent);
    close_editor_overlay();
}

namespace {
/// A lane holding a described spool that Spoolman does not track.
SlotInfo untracked_lane(AmsBackendMock& backend, int slot, const char* material) {
    SlotInfo info = describe_lane(backend, slot, material);
    info.spoolman_id = 0;
    REQUIRE(helix::test::apply_edit(backend, slot, info).success());
    return backend.get_slot_info(slot);
}
} // namespace

TEST_CASE_METHOD(PagesFixture, "Add to Spoolman files the lane's spool as it stands and links it",
                 "[ams_edit_overlay][pages][link_spoolman]") {
    set_spoolman_available(true);
    client.spoolman_mock().get_mock_spools().clear();
    client.spoolman_mock().next_created_filament_id = 117;
    client.spoolman_mock().next_created_spool_id = 152;
    SlotInfo lane = untracked_lane(*backend, 1, "ASA");
    lane.color_rgb = 0x101010;
    lane.remaining_weight_g = 640.0F;
    lane.total_weight_g = 750.0F;
    REQUIRE(helix::test::apply_edit(*backend, 1, lane).success());
    open(1, backend->get_slot_info(1));
    REQUIRE(access.shown("add_spoolman_row"));
    helix::test::ToastLog toasts;

    access.click("add_spoolman_row");
    settle();
    settle();
    REQUIRE_FALSE(toasts.shown.empty());
    CHECK(toasts.shown.back().message.find("#152") != std::string::npos);

    REQUIRE(client.spoolman_mock().created_spools.size() == 1U);
    const auto& spool = client.spoolman_mock().created_spools[0];
    CHECK(spool["remaining_weight"].get<double>() == Catch::Approx(640.0));
    CHECK(spool["initial_weight"].get<double>() == Catch::Approx(750.0));
    REQUIRE(client.spoolman_mock().created_filaments.size() == 1U);
    const auto& filament = client.spoolman_mock().created_filaments[0];
    CHECK(filament["material"] == "ASA");
    CHECK(helix::text_io::to_lower(filament["color_hex"].get<std::string>()) == "101010");

    // The lane is linked, and the editor stays on it, showing the link.
    const SlotInfo now = backend->get_slot_info(1);
    CHECK(now.spoolman_id == 152);
    CHECK(now.remaining_weight_g == Catch::Approx(640.0F));
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.working_info().spoolman_id == 152);
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_edit_is_managed")) == 1);
    CHECK_FALSE(access.shown("add_spoolman_row"));
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "a failed Add to Spoolman says so and leaves the lane as it was",
                 "[ams_edit_overlay][pages][link_spoolman]") {
    const bool no_brand = GENERATE(true, false); // else Spoolman refuses the call
    CAPTURE(no_brand);
    set_spoolman_available(true);
    SlotInfo lane = untracked_lane(*backend, 1, "ASA");
    REQUIRE(lane.spoolman_id == 0);
    if (no_brand) {
        lane.brand.clear();
        REQUIRE(helix::test::apply_edit(*backend, 1, lane).success());
        lane = backend->get_slot_info(1);
    }
    open(1, lane);
    if (!no_brand) {
        client.set_mock_spoolman_enabled(false);
    }
    helix::test::ToastLog toasts;

    access.click("add_spoolman_row");
    settle();
    settle();
    CHECK(toasts.shown.size() == 1U);
    if (no_brand) {
        CHECK(access.subject_text("ams_edit_save_error").empty());
    }

    const SlotInfo now = backend->get_slot_info(1);
    CHECK(now.spoolman_id == 0);
    CHECK(now.material == lane.material);
    CHECK(now.color_rgb == lane.color_rgb);
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.shown("add_spoolman_row"));
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture,
                 "a new spool starts from the user's favorites, then the common spools",
                 "[ams_edit_overlay][pages][favorites][lane_material_save]") {
    const auto catalog = helix::printer::FilamentCatalog::load_full();
    const auto favs = catalog_products(catalog, 3);
    REQUIRE(favs.size() == 3);
    StarredFavorites starred({favs[0]->id, favs[1]->id, favs[2]->id});

    open(1, SlotInfo{});
    access.click("btn_choose_spool");
    access.click("btn_add_new");
    settle();
    REQUIRE(access.page() == AmsEditOverlay::kPageFilament);
    REQUIRE(access.shown("common_spools"));

    // Star order, each named; the common spools after them.
    for (int i = 0; i < 3; ++i) {
        INFO(i);
        CHECK(access.subject_text(("ams_edit_tile_label_" + std::to_string(i)).c_str()) ==
              helix::spool_assign::spool_tile_label(favs[static_cast<size_t>(i)]->brand,
                                                    favs[static_cast<size_t>(i)]->name));
        CHECK(lv_subject_get_int(lv_xml_get_subject(
                  nullptr, ("ams_edit_tile_fav_" + std::to_string(i)).c_str())) == 1);
    }
    CHECK(access.subject_text("ams_edit_tile_label_3") == "Generic PLA");
    CHECK(lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_edit_tile_fav_3")) == 0);

    // A favorite fills the form as a catalog pick does.
    lv_obj_t* tile = access.widget("spool_tile_1");
    REQUIRE(tile != nullptr);
    lv_obj_send_event(tile, LV_EVENT_CLICKED, nullptr);
    settle();
    CHECK(access.sel().product_id == favs[1]->id);
    CHECK(access.sel().brand == favs[1]->brand);
    CHECK(access.sel().family == filament::display_family(favs[1]->type));

    // Assign Spool writes the product the tile named onto the lane.
    back();
    access.click("btn_add_spool");
    settle();
    const SlotInfo saved = backend->get_slot_info(1);
    CHECK(saved.material == favs[1]->type);
    CHECK(saved.brand == favs[1]->brand);
    CHECK(saved.firmware_filament_name() == favs[1]->name);
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "the Filament row's star adds the lane's product to the favorites",
                 "[ams_edit_overlay][pages][favorites]") {
    StarredFavorites starred({});
    const auto star_state = [] {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, "ams_edit_star_state"));
    };
    const auto first_brand = [this] {
        const std::string all = access.dropdown_options("dropdown_brand");
        return all.substr(0, all.find('\n'));
    };
    const auto catalog = helix::printer::FilamentCatalog::load_full();
    const auto* product = catalog_products(catalog, 1).front();
    SlotInfo lane = describe_lane(*backend, 1, "PLA");
    lane.brand = product->brand;
    lane.catalog_id = product->id;
    lane.material = product->type;
    REQUIRE(helix::test::apply_edit(*backend, 1, lane).success());
    const auto open_filament = [this] {
        open(1, backend->get_slot_info(1));
        access.open_page(AmsEditOverlay::kPageFilament);
        settle();
    };
    const auto tap_star = [this] {
        access.click("btn_favorite");
        settle();
    };

    // None starred: Generic leads, and the product's star is outlined.
    open_filament();
    CHECK(first_brand() == "Generic");
    REQUIRE(access.sel().product_id == product->id);
    REQUIRE(access.shown("btn_favorite"));
    CHECK(access.shown("favorite_star_outline"));
    CHECK_FALSE(access.shown("favorite_star"));

    tap_star();
    const auto ids = helix::filament_favorites::load_favorite_ids();
    CHECK(std::find(ids.begin(), ids.end(), product->id) != ids.end());
    CHECK(star_state() == 2);
    CHECK(access.shown("favorite_star"));
    CHECK_FALSE(access.shown("favorite_star_outline"));
    // It leads the spool tiles now.
    CHECK(access.subject_text("ams_edit_tile_label_0") ==
          helix::spool_assign::spool_tile_label(product->brand, product->name));
    tap_star(); // and off again
    CHECK(helix::filament_favorites::load_favorite_ids().empty());
    CHECK(star_state() == 1);
    tap_star();
    close_editor_overlay();

    // Starred: Favorites leads, and opens the picker on its Favorites view.
    open_filament();
    REQUIRE(first_brand() == "Favorites \xE2\x98\x85");
    REQUIRE(access.pick_dropdown("dropdown_brand", "Favorites \xE2\x98\x85"));
    settle();
    lv_obj_t* picker = ModalStack::instance().top_dialog();
    REQUIRE(picker != nullptr);
    lv_obj_t* vendor = lv_obj_find_by_name(picker, "vendor_dropdown");
    REQUIRE(vendor != nullptr);
    char buf[64] = {};
    lv_dropdown_get_selected_str(vendor, buf, sizeof(buf));
    CHECK(std::string(buf) == "Favorites");
    ModalStack::instance().clear();

    // Generic has no product to star.
    REQUIRE(access.pick_dropdown("dropdown_brand", "Generic"));
    settle();
    CHECK_FALSE(access.shown("btn_favorite"));
    CHECK(star_state() == 0);
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "a lane holding an unrecorded spool opens on its summary",
                 "[ams_edit_overlay][pages]") {
    SlotInfo lane = backend->get_slot_info(1);
    lane.material.clear();
    lane.brand.clear();
    lane.spoolman_id = 0;
    lane.status = SlotStatus::AVAILABLE;
    open(1, lane);
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    // Its unknown state: no material, a full spool of the lane's size.
    CHECK(access.working_info().material.empty());
    CHECK(access.shown("btn_my_spools"));
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "a label scanned on the empty page or the list opens the summary",
                 "[ams_edit_overlay][pages][scan]") {
    SpoolInfo spool;
    spool.id = 77;
    spool.vendor = "Polymaker";
    spool.material = "PLA";
    spool.color_hex = "202020";
    spool.remaining_weight_g = 700;
    spool.initial_weight_g = 1000;
    SlotInfo empty;
    empty.status = SlotStatus::EMPTY;
    SECTION("from the empty page") {
        open(1, empty);
        REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);
    }
    SECTION("from the New Spool list") {
        open(1, empty);
        access.click("btn_choose_spool");
        settle();
        REQUIRE(access.page() == AmsEditOverlay::kPageList);
    }
    access.scan_spool(spool);
    settle();
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.working_info().spoolman_id == 77);
    close_editor_overlay();
}

namespace {
/// A filament system whose firmware keeps the runout backup.
struct FirmwareRunoutMock : AmsBackendMock {
    using AmsBackendMock::AmsBackendMock;
    helix::printer::EndlessSpoolCapabilities caps;
    std::optional<int> backup;
    helix::printer::EndlessSpoolCapabilities get_endless_spool_capabilities() const override {
        return caps;
    }
    std::optional<int> runout_backup_for(int /*slot*/) const override {
        return backup;
    }
};
} // namespace

TEST_CASE_METHOD(PagesFixture, "a firmware-kept runout reads on the summary, read-only",
                 "[ams_edit_overlay][pages][lane_runout]") {
    using helix::printer::EndlessSpoolAvailability;
    using helix::printer::EndlessSpoolEnabled;
    constexpr auto kAvailable = EndlessSpoolAvailability::Available;
    constexpr auto kOn = EndlessSpoolEnabled::On;
    struct Row {
        const char* name;
        EndlessSpoolAvailability availability;
        EndlessSpoolEnabled enabled;
        bool switchable;
        int backup; ///< -1: no matching spool
        const char* line;
        int card_switch; ///< -1: not this row's concern
    };
    const auto row = GENERATE_COPY(values<Row>({
        {"on, with a match", kAvailable, kOn, false, 2, "Continues from Gate 3 on runout", -1},
        {"on, without one", kAvailable, kOn, false, -1, "Pauses on runout (no matching spool)", -1},
        {"off, switchable", kAvailable, EndlessSpoolEnabled::Off, true, -1,
         "Pauses on runout (automatic refill off)", 1},
        {"on, switchable", kAvailable, kOn, true, 2, "Continues from Gate 3 on runout", 1},
        {"unsupported", EndlessSpoolAvailability::Unsupported, kOn, false, -1, "", 0},
    }));
    CAPTURE(row.name);
    auto owned = std::make_unique<FirmwareRunoutMock>(4);
    FirmwareRunoutMock* mock = owned.get();
    mock->set_remap_strategy(AmsBackend::RemapStrategy::PrePrintSend);
    mock->caps.availability = row.availability;
    mock->caps.editability = helix::printer::EndlessSpoolEditability::ReadOnly;
    mock->caps.enabled = row.enabled;
    mock->caps.switchable = row.switchable;
    mock->backup = row.backup;
    REQUIRE(mock->start().success());
    AmsState::instance().set_backend(std::move(owned));
    open(1, describe_lane(*mock, 1, "PLA"));
    const auto subject = [](const char* name) {
        return lv_subject_get_int(lv_xml_get_subject(nullptr, name));
    };

    CHECK(access.subject_text("ams_edit_lane_line") == row.line);
    // Nothing about the runout opens, so the row is not named for the Endless Spool switch: it
    // opens the lane's page, where its pressure advance is.
    CHECK(subject("ams_edit_lane_tap") == static_cast<int>(helix::spool_assign::LaneTap::LanePage));
    CHECK(access.subject_text("ams_edit_lane_title") != lv_tr("Endless Spool"));
    if (row.enabled == EndlessSpoolEnabled::Off) {
        CHECK(access.shown("lane_line_chevron"));
        CHECK(subject("ams_edit_pa_row_visible") == 1);
    }
    if (row.card_switch >= 0) {
        CHECK(subject("ams_edit_runout_card_switch") == row.card_switch);
    }
    close_editor_overlay();
}

namespace {
/// The lane's sensor now reads @p status, as the backend's next sync reports it.
void lane_reads(AmsBackendMock& backend, int slot, SlotStatus status) {
    backend.force_slot_status(slot, status);
    AmsState::instance().sync_from_backend();
}
} // namespace

TEST_CASE_METHOD(PagesFixture, "the editor follows its lane as a spool goes in and runs out",
                 "[ams_edit_overlay][pages]") {
    backend->force_slot_cleared(1);
    open(1, backend->get_slot_info(1));
    REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);

    lane_reads(*backend, 1, SlotStatus::AVAILABLE);
    settle();
    CHECK(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.mode() == AmsEditOverlay::kModeEdit);
    CHECK_FALSE(access.is_dirty());

    lane_reads(*backend, 1, SlotStatus::EMPTY);
    settle();
    CHECK(access.page() == AmsEditOverlay::kPageEmpty);
    CHECK(access.subject_text("ams_edit_empty_title") ==
          "Gate 1 is empty"); // Happy Hare counts from 0
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture,
                 "a cleared lane that still reads filament offers Edit Filament, not 'is empty'",
                 "[ams_edit_overlay][pages][clear_spool]") {
    const SlotInfo lane = describe_lane(*backend, 1, "PLA");
    open(1, lane);
    access.click("btn_clear_spool");
    settle();
    helix::test::answer_top_modal("btn_primary");
    settle();
    REQUIRE(access.page() == AmsEditOverlay::kPageEmpty);
    REQUIRE(backend->get_slot_info(1).material.empty());
    REQUIRE(slot_status_reports_filament(backend->get_slot_info(1).status).value_or(false));
    const std::string title = access.subject_text("ams_edit_empty_title");
    CHECK(title.find("has no filament type set") != std::string::npos);
    CHECK(title.find("is empty") == std::string::npos);

    REQUIRE(access.shown("btn_edit_filament"));
    access.click("btn_edit_filament");
    settle();
    REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
    CHECK(access.mode() == AmsEditOverlay::kModeEdit);

    access.open_page(AmsEditOverlay::kPageFilament);
    REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
    back();
    settle();
    CHECK(backend->get_slot_info(1).material == "PETG");
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "a lane change never moves an edit in progress or the spools list",
                 "[ams_edit_overlay][pages]") {
    SECTION("an edit held on the summary stays through a runout") {
        const SlotInfo lane = describe_lane(*backend, 1, "PLA");
        open(1, lane);
        REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
        access.open_page(AmsEditOverlay::kPageFilament);
        REQUIRE(access.pick_dropdown("dropdown_material", "PETG"));
        back();
        REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
        REQUIRE(access.is_dirty());

        lane_reads(*backend, 1, SlotStatus::EMPTY);
        settle();
        CHECK(access.page() == AmsEditOverlay::kPageSummary);
        CHECK(access.is_dirty());
        CHECK(access.subject_text("ams_edit_material_line").rfind("PETG", 0) == 0);
    }
    SECTION("the list stays open, and Back from it lands on the lane's new page") {
        backend->force_slot_cleared(1);
        open(1, backend->get_slot_info(1));
        access.click("btn_choose_spool");
        REQUIRE(access.page() == AmsEditOverlay::kPageList);

        lane_reads(*backend, 1, SlotStatus::AVAILABLE);
        settle();
        CHECK(access.page() == AmsEditOverlay::kPageList);
        back();
        CHECK(access.page() == AmsEditOverlay::kPageSummary);
    }
    ModalStack::instance().clear();
    close_editor_overlay();
}

namespace {
/// A lane-history row of the New Spool list whose name reads @p name, or nullptr.
lv_obj_t* history_row(AmsEditOverlayViewTestAccess& access, const std::string& name) {
    lv_obj_t* list = access.widget("picker_spool_list");
    REQUIRE(list != nullptr);
    for (uint32_t i = 0; i < lv_obj_get_child_count(list); ++i) {
        lv_obj_t* row = lv_obj_get_child(list, static_cast<int32_t>(i));
        lv_obj_t* label = lv_obj_find_by_name(row, "row_name");
        if (label && name == lv_label_get_text(label)) {
            return row;
        }
    }
    return nullptr;
}
} // namespace

TEST_CASE_METHOD(PagesFixture,
                 "a filament from My Spools on a lane that holds a spool takes its own name",
                 "[ams_edit_overlay][pages][spool-assign][history]") {
    set_spoolman_available(false);
    helix::test::ToastLog toasts;
    // The lane holds a 750 g spool its user just re-described as ABS, which the
    // firmware keeps as the spool's name.
    SlotInfo lane = backend->get_slot_info(3);
    lane.material = "ABS";
    lane.brand = "Elegoo";
    lane.spool_name = "ABS";
    lane.color_rgb = 0x1A1A1A;
    lane.remaining_weight_g = 750;
    lane.total_weight_g = 1000;
    lane.status = SlotStatus::AVAILABLE;
    REQUIRE(helix::test::apply_edit(*backend, 3, lane).success());
    backend->force_slot_status(3, SlotStatus::AVAILABLE);
    AmsState::instance().sync_from_backend();

    SlotInfo held;
    held.material = "ASA";
    held.brand = "Polymaker";
    held.product_name = "PolyLite ASA";
    held.color_rgb = 0x1A1A1A;
    held.total_weight_g = 1000;
    helix::lane_spool_history::record(api, held);
    for (int i = 0; i < 6; ++i) {
        settle();
    }

    open(3, backend->get_slot_info(3));
    REQUIRE(access.page() == AmsEditOverlay::kPageSummary);
    access.click("btn_my_spools");
    for (int i = 0; i < 4; ++i) {
        settle();
    }
    REQUIRE(access.page() == AmsEditOverlay::kPageList);
    lv_obj_t* row = history_row(access, "Polymaker PolyLite ASA");
    REQUIRE(row != nullptr);
    // The history knows no spool's weight, so its row claims none.
    CHECK(std::string(lv_label_get_text(lv_obj_find_by_name(row, "row_detail")))
              .find(lv_tr("Full")) == std::string::npos);
    lv_obj_send_event(lv_obj_find_by_name(row, "row_use"), LV_EVENT_CLICKED, nullptr);
    for (int i = 0; i < 4; ++i) {
        settle();
    }

    REQUIRE(result.has_value());
    const SlotInfo now = backend->get_slot_info(3);
    CHECK(now.material == "ASA");
    CHECK(now.brand == "Polymaker");
    CHECK(now.product_name == "PolyLite ASA");
    CHECK(now.spool_name != "ABS");
    // The spool in the lane is the one re-described: it keeps its 750 g.
    CHECK(now.remaining_weight_g == Catch::Approx(750));
    CHECK(now.total_weight_g == Catch::Approx(1000));
    REQUIRE_FALSE(toasts.shown.empty());
    CHECK(toasts.shown.back().message.find("PolyLite ASA") != std::string::npos);
    CHECK(toasts.shown.back().message.find("ABS") == std::string::npos);
    close_editor_overlay();
}

TEST_CASE_METHOD(PagesFixture, "the lane page edits the lane's own pressure advance",
                 "[ams_edit_overlay][pages][lane_pa]") {
    const SlotInfo lane = describe_lane(*backend, 1, "PLA");
    open(1, lane);
    access.open_page(AmsEditOverlay::kPageLane);
    REQUIRE(access.shown("pa_row"));
    CHECK(access.subject_text("ams_edit_pa_value") == "Not set");
    CHECK(access.subject_text("ams_edit_pa_note") == "Config default applies");

    SECTION("an entered K is written to the lane, as the user's") {
        CHECK(access.stage_pressure_advance(0.0425f).empty());
        settle();
        settle();
        REQUIRE(result.has_value());
        CHECK(result->saved);
        const SlotInfo saved = backend->get_slot_info(1);
        CHECK(saved.pressure_advance == std::optional<float>(0.0425f));
        CHECK(saved.pressure_advance_source == "user");
        CHECK(access.subject_text("ams_edit_pa_value") == "0.0425");
        CHECK(access.subject_text("ams_edit_pa_note") == "Set by hand");
    }

    SECTION("clearing it writes a lane with no K") {
        REQUIRE(access.stage_pressure_advance(0.05f).empty());
        settle();
        settle();
        REQUIRE(backend->get_slot_info(1).pressure_advance.has_value());
        result.reset();

        CHECK(access.stage_pressure_advance(std::nullopt).empty());
        settle();
        settle();
        REQUIRE(result.has_value());
        const SlotInfo saved = backend->get_slot_info(1);
        CHECK_FALSE(saved.pressure_advance.has_value());
        CHECK(saved.pressure_advance_source.empty());
        CHECK(access.subject_text("ams_edit_pa_value") == "Not set");
    }

    SECTION("the keypad takes a K to its fourth decimal") {
        ui_keypad_init(lv_screen_active());
        access.click("btn_pa_value");
        settle();
        process_lvgl(400);
        settle();
        for (const char* key : {"btn_0", "btn_dot", "btn_0", "btn_3", "btn_2", "btn_5"}) {
            lv_obj_t* btn = lv_obj_find_by_name(helix::nav::top_overlay(), key);
            REQUIRE(btn != nullptr);
            lv_obj_send_event(btn, LV_EVENT_CLICKED, nullptr);
        }
        CHECK(std::string(lv_subject_get_string(ui_keypad_get_display_subject())) == "0.0325");
        lv_obj_send_event(lv_obj_find_by_name(helix::nav::top_overlay(), "btn_set"),
                          LV_EVENT_CLICKED, nullptr);
        settle();
        process_lvgl(400);
        settle();
        CHECK(backend->get_slot_info(1).pressure_advance == std::optional<float>(0.0325f));
    }

    SECTION("a K no lane may hold is refused and nothing changes") {
        CHECK_FALSE(access.stage_pressure_advance(3.5f).empty());
        CHECK_FALSE(access.stage_pressure_advance(-0.1f).empty());
        settle();
        CHECK_FALSE(result.has_value());
        CHECK_FALSE(backend->get_slot_info(1).pressure_advance.has_value());
        CHECK_FALSE(access.is_dirty());
    }
}

namespace {
/// A backend that takes every edit but refuses to remap a tool, as AFC does with
/// multiple_tool_mapping on.
struct RemapRefusingMock : AmsBackendMock {
    using AmsBackendMock::AmsBackendMock;
    AmsError can_set_tool_mapping(int, int) const override {
        return AmsError(AmsResult::NOT_SUPPORTED, "remap refused", "Tools map in the firmware");
    }
};
} // namespace

TEST_CASE_METHOD(PagesFixture, "a refused tool remap greys Assigned Tool and says why",
                 "[ams_edit_overlay][lane_settings]") {
    const bool refusing = GENERATE(true, false);
    CAPTURE(refusing);
    if (refusing) {
        auto owned = std::make_unique<RemapRefusingMock>(4);
        backend = owned.get();
        AmsState::instance().set_backend(std::move(owned));
    }
    open(1, backend->get_slot_info(1));
    lv_obj_t* dd = lv_obj_find_by_name(test_screen(), "tool_dropdown");
    lv_obj_t* why = lv_obj_find_by_name(test_screen(), "tool_refusal");
    REQUIRE(dd != nullptr);
    REQUIRE(why != nullptr);
    CHECK(lv_obj_has_state(dd, LV_STATE_DISABLED) == refusing);
    CHECK(lv_obj_is_hidden(why) != refusing);
    if (refusing) {
        CHECK(std::string(lv_label_get_text(why)) == "Tools map in the firmware");
    }
    close_editor_overlay();
}
