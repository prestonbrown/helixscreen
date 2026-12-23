// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_breakpoint.h"
#include "ui_modal.h"
#include "ui_nav_manager.h"
#include "ui_widget_catalog_overlay.h"

#include "../lvgl_ui_test_fixture.h"
#include "../test_fixtures.h"
#include "../test_helpers/config_test_access.h"
#include "../ui_test_utils.h"
#include "app_globals.h"
#include "config.h"
#include "core/update_queue.h"
#include "grid_edit_mode.h"
#include "grid_layout.h"
#include "home_layout_share.h"
#include "home_layout_sync.h"
#include "moonraker_api_mock.h"
#include "moonraker_client_mock.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "printer_state.h"
#include "scope_exit.h"
#include "theme_manager.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
using json = nlohmann::json;

namespace {

json widget(const char* id, int col, int row, int colspan, int rowspan) {
    return json{{"id", id},   {"enabled", true},    {"col", col},
                {"row", row}, {"colspan", colspan}, {"rowspan", rowspan}};
}

json home_on_12x8() {
    return json{
        {"pages", json::array({json{{"id", "main"},
                                    {"widgets", json::array({widget("temperature", 0, 0, 2, 2),
                                                             widget("fan", 2, 0, 2, 2)})}}})},
        {"main_page_index", 0},
        {"next_page_id", 1},
        {"grid", "12x8"}};
}

json published_layout() {
    return json{
        {"schema", home_layout::kSchema},
        {"grid", "12x8"},
        {"main_page_index", 0},
        {"pages", json::array({json{{"id", "main"},
                                    {"widgets", json::array({widget("printer_image", 0, 0, 4, 4),
                                                             widget("temperature", 4, 0, 2, 2),
                                                             widget("fan", 6, 0, 2, 2)})}}})}};
}

class CopyLayoutFixture : public LVGLUITestFixture {
  public:
    CopyLayoutFixture() : client_(MoonrakerClientMock::PrinterType::VORON_24) {
        api_ = std::make_unique<MoonrakerAPIMock>(client_, get_printer_state());
        config_ = Config::get_instance();
        REQUIRE(config_ != nullptr);
        saved_active_id_ = ConfigTestAccess::active_printer_id(*config_);
        ConfigTestAccess::active_printer_id(*config_) = "printer_a";
        get_printer_state().clear_moonraker_locality();
        drain();
        HomeLayoutSync::instance().init(*api_);

        saved_home_ = config_->get<json>(home_path(), json());
        config_->set<json>(home_path(), home_on_12x8());
        reload_home();
        REQUIRE(home().stamped_grid() == std::pair<int, int>(12, 8));
        edited_ = seats();

        PanelWidgetManager::instance().register_rebuild_callback("home", [this] { ++rebuilds_; });
        WidgetCatalogOverlay::show(test_screen(), home(), [](const std::string&) {});
        process_lvgl(10);
        row_ = lv_obj_find_by_name(WidgetCatalogOverlay::active_root(), "btn_copy_layout");
        REQUIRE(row_ != nullptr);
    }

    ~CopyLayoutFixture() override {
        if (WidgetCatalogOverlay::active_root() != nullptr) {
            WidgetCatalogOverlay::close();
        }
        process_lvgl(10);
        PanelWidgetManager::unregister_rebuild_callback("home");
        HomeLayoutSync::instance().shutdown();
        get_printer_state().clear_moonraker_locality();
        drain();
        config_->set<json>(home_path(), saved_home_);
        reload_home();
        ConfigTestAccess::active_printer_id(*config_) = saved_active_id_;
    }

    static void drain() {
        helix::ui::UpdateQueue::instance().drain();
    }

    std::string home_path() const {
        return config_->df() + "panel_widgets/home";
    }

    void reload_home() {
        auto& mgr = PanelWidgetManager::instance();
        mgr.get_widget_config("home").mark_dirty();
        mgr.clear_panel_config("home");
    }

    PanelWidgetConfig& home() {
        return PanelWidgetManager::instance().get_widget_config("home");
    }

    std::vector<std::string> seats() {
        std::vector<std::string> out;
        for (const auto& e : home().page_entries(0)) {
            if (e.enabled && e.is_placed()) {
                out.push_back(e.id + "@" + std::to_string(e.col) + "," + std::to_string(e.row));
            }
        }
        std::sort(out.begin(), out.end());
        return out;
    }

    void set_locality(bool remote) {
        get_printer_state().set_moonraker_is_remote(remote);
        drain();
        process_lvgl(10);
    }

    void tap_copy() {
        lv_obj_send_event(row_, LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        drain();
    }

    void answer_modal(const char* button_name) {
        lv_obj_t* dialog = ModalStack::instance().top_dialog();
        REQUIRE(dialog != nullptr);
        lv_obj_t* button = lv_obj_find_by_name(dialog, button_name);
        REQUIRE(button != nullptr);
        lv_obj_send_event(button, LV_EVENT_CLICKED, nullptr);
        process_lvgl(50);
        drain();
    }

    MoonrakerClientMock client_;
    std::unique_ptr<MoonrakerAPIMock> api_;
    Config* config_ = nullptr;
    std::string saved_active_id_;
    json saved_home_;
    std::vector<std::string> edited_;
    lv_obj_t* row_ = nullptr;
    int rebuilds_ = 0;
};

std::vector<lv_obj_t*> visible_children(lv_obj_t* parent) {
    std::vector<lv_obj_t*> out;
    for (uint32_t i = 0; i < lv_obj_get_child_count(parent); ++i) {
        lv_obj_t* c = lv_obj_get_child(parent, static_cast<int32_t>(i));
        if (!lv_obj_is_hidden(c))
            out.push_back(c);
    }
    return out;
}

/// A def sized only by the fields the placement search reads. The registry's
/// own defs are pinned by other suites; what varies here is the span pair.
PanelWidgetDef def_with_spans(int colspan, int rowspan, int min_colspan, int min_rowspan) {
    PanelWidgetDef def{};
    def.id = "fit_test_widget";
    def.display_name = "Fit Test";
    def.colspan = colspan;
    def.rowspan = rowspan;
    def.min_colspan = min_colspan;
    def.min_rowspan = min_rowspan;
    return def;
}

/// Whole-cell widget on a whole-cell step, the common case.
constexpr int kCell = GridLayout::TRACKS_PER_CELL;

} // namespace

// The catalog's "Copy layout from printer" action: shown only on a
// remote screen, fetches the layout the printer's own screen published,
// and replaces this screen's home layout after a confirmation.

TEST_CASE_METHOD(CopyLayoutFixture, "copy layout action hidden when Local or Unknown",
                 "[widget_catalog][copy_layout]") {
    // Unknown until the connection's verdict lands.
    CHECK(lv_obj_is_hidden(row_));
    set_locality(false);
    CHECK(lv_obj_is_hidden(row_));
    set_locality(true);
    CHECK_FALSE(lv_obj_is_hidden(row_));
}

TEST_CASE_METHOD(CopyLayoutFixture, "copy layout confirm imports and notifies",
                 "[widget_catalog][copy_layout]") {
    set_locality(true);
    client_.mock_db_set(home_layout::kNamespace, home_layout::kKey, published_layout());

    tap_copy();
    REQUIRE(ModalStack::instance().top_dialog() != nullptr);
    CHECK(seats() == edited_);
    CHECK(rebuilds_ == 0);

    answer_modal("btn_primary");

    const auto now = seats();
    CHECK(now == std::vector<std::string>{"fan@6,0", "printer_image@0,0", "temperature@4,0"});
    CHECK(rebuilds_ == 1);
    CHECK(WidgetCatalogOverlay::active_root() == nullptr);
}

TEST_CASE_METHOD(CopyLayoutFixture, "copy layout ignores a second tap while the fetch is in flight",
                 "[widget_catalog][copy_layout]") {
    set_locality(true);
    client_.mock_db_set(home_layout::kNamespace, home_layout::kKey, published_layout());

    // Both taps land before the queued reply is drained.
    lv_obj_send_event(row_, LV_EVENT_CLICKED, nullptr);
    lv_obj_send_event(row_, LV_EVENT_CLICKED, nullptr);
    process_lvgl(50);
    drain();

    lv_obj_t* dialog = ModalStack::instance().top_dialog();
    REQUIRE(dialog != nullptr);
    answer_modal("btn_secondary");
    CHECK(ModalStack::instance().top_dialog() == nullptr);
    CHECK(seats() == edited_);
    CHECK(rebuilds_ == 0);

    // The flag cleared with the reply: a later tap fetches again.
    tap_copy();
    CHECK(ModalStack::instance().top_dialog() != nullptr);
}

// A close and a reopen inside one queue drain: only the reopened catalog's
// backdrop may land, whatever address its overlay got.
TEST_CASE_METHOD(LVGLUITestFixture, "widget catalog: a reopen in the same drain makes one backdrop",
                 "[widget_catalog]") {
    PanelWidgetConfig config("test_widget_catalog_backdrop", *Config::get_instance());
    config.load();
    auto full_screen_children = [this] {
        int n = 0;
        lv_obj_update_layout(test_screen());
        for (lv_obj_t* c : visible_children(test_screen()))
            if (lv_obj_get_width(c) == lv_obj_get_width(test_screen()) &&
                lv_obj_get_height(c) == lv_obj_get_height(test_screen()))
                ++n;
        return n;
    };
    const int before = full_screen_children();

    WidgetCatalogOverlay::show(test_screen(), config, [](const std::string&) {});
    WidgetCatalogOverlay::close();
    WidgetCatalogOverlay::show(test_screen(), config, [](const std::string&) {});
    process_lvgl(10);

    // Three full-screen backdrops land in this sequence; the closed opening's
    // queued backdrop would make a fourth, orphaned one that nothing deletes.
    CHECK(full_screen_children() == before + 3);

    NavigationManager::instance().go_back();
    process_lvgl(10);
}

// The catalog says why a widget does not fit. Row state and placement share
// find_catalog_placement(), so a row never claims room placement would refuse.

// The placement search, driven directly

TEST_CASE("find_catalog_placement: origin first, then a free spot, shrinking to fit",
          "[widget_catalog][fit]") {
    struct Spot {
        int col, row, colspan, rowspan;
    };
    struct Row {
        const char* name;
        int blocked_cols; // columns 0..n-1 are taken over all eight rows
        int def_span, min_span;
        int origin_col, origin_row;
        std::optional<Spot> want;
    };
    const Row rows[] = {
        {"free origin", 0, 4, 4, 2, 2, Spot{2, 2, 4, 4}},
        {"taken origin", 4, 4, 4, 2, 2, Spot{4, 0, 4, 4}},
        // (1,1) is not a whole-cell boundary; the search must not place there.
        {"origin off the snap step", 0, 2, 2, 1, 1, Spot{0, 0, 2, 2}},
        {"shrinks into a two-track strip", 6, 4, 2, 2, 2, Spot{6, 0, 2, 4}},
        {"full grid", 8, 2, 2, 2, 2, std::nullopt},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        GridLayout grid(UiBreakpoint::Medium, {8, 8});
        if (row.blocked_cols > 0) {
            REQUIRE(grid.place({"blocker", 0, 0, row.blocked_cols, 8}));
        }
        const auto def = def_with_spans(row.def_span, row.def_span, row.min_span, row.min_span);

        const auto p =
            find_catalog_placement(grid, def, row.origin_col, row.origin_row, kCell, kCell);

        REQUIRE(p.has_value() == row.want.has_value());
        if (row.want) {
            CHECK(p->col == row.want->col);
            CHECK(p->row == row.want->row);
            CHECK(p->colspan == row.want->colspan);
            CHECK(p->rowspan == row.want->rowspan);
        }
    }
}
