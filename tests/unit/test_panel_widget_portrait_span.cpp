// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// A grid with fewer columns than a widget's authored span seats it at a smaller span, down to
// its declared minimum, and disables only what cannot fit even then (#1216). Track counts are
// read off the live grid, so each case asserts its premise instead of naming a dimension.

#include "../test_fixtures.h"
#include "../test_helpers/layout_manager_test_access.h"
#include "../test_helpers/scoped_xml_component_stub.h"
#include "config.h"
#include "grid_layout.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "layout_manager.h"
#include "panel_widget.h"
#include "panel_widget_config.h"
#include "panel_widget_manager.h"
#include "panel_widget_registry.h"
#include "theme_manager.h"

#include <map>
#include <string>
#include <utility>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;

namespace {

/// Temporarily rewrite a widget definition's span limits. The registry hands out
/// const pointers because callers must not edit definitions; a test that needs a
/// widget too large for ANY grid has no other lever, and the mutation is undone
/// in the destructor.
class ScopedSpanOverride {
  public:
    ScopedSpanOverride(const char* id, int colspan, int rowspan, int min_colspan, int min_rowspan) {
        def_ = const_cast<PanelWidgetDef*>(helix::find_widget_def(id));
        REQUIRE(def_ != nullptr);
        saved_ = *def_;
        def_->colspan = colspan;
        def_->rowspan = rowspan;
        def_->min_colspan = min_colspan;
        def_->min_rowspan = min_rowspan;
    }
    ~ScopedSpanOverride() {
        def_->colspan = saved_.colspan;
        def_->rowspan = saved_.rowspan;
        def_->min_colspan = saved_.min_colspan;
        def_->min_rowspan = saved_.min_rowspan;
    }

  private:
    PanelWidgetDef* def_ = nullptr;
    PanelWidgetDef saved_{};
};

/// The breakpoint PanelWidgetManager builds its grid from
/// (panel_widget_manager.cpp). It comes from the theme's display, not from
/// LayoutManager, so a test premise that names a tier by hand can quietly
/// describe a different grid than the code under test uses.
UiBreakpoint active_breakpoint() {
    lv_subject_t* subject = theme_manager_get_breakpoint_subject();
    return subject ? as_breakpoint(lv_subject_get_int(subject)) : UiBreakpoint::Medium;
}

/// The grid PanelWidgetManager will build inside a container of this outer
/// size. Track counts come from the CONTENT box, and lv_obj's default padding
/// and border sit between that and the outer size, so a premise stated against
/// the outer size describes a different grid than the code under test uses.
/// Measures a throwaway container rather than assuming the inset.
GridDimensions grid_for_container(lv_obj_t* parent, int w, int h) {
    lv_obj_t* probe = lv_obj_create(parent);
    lv_obj_set_size(probe, w, h);
    lv_obj_update_layout(probe);
    const GridDimensions dims = GridLayout::get_dimensions(
        active_breakpoint(), lv_obj_get_content_width(probe), lv_obj_get_content_height(probe));
    lv_obj_delete(probe);
    return dims;
}

/// Records the span populate_widgets() handed each widget.
struct RecordingWidget : helix::PanelWidget {
    static std::map<std::string, std::pair<int, int>> s_spans;
    static std::vector<std::string> s_attached;

    explicit RecordingWidget(std::string wid) : PanelWidget(wid) {}
    void attach(lv_obj_t*, lv_obj_t*) override {
        s_attached.push_back(id());
    }
    void detach() override {}
    void on_size_changed(int colspan, int rowspan, int, int) override {
        s_spans[id()] = {colspan, rowspan};
    }
    std::string get_component_name() const override {
        return "test_span_spy_widget";
    }
};

std::map<std::string, std::pair<int, int>> RecordingWidget::s_spans;
std::vector<std::string> RecordingWidget::s_attached;

/// Point a whole list of widget ids at RecordingWidget, restoring every factory
/// on destruction.
class ScopedRecordingFactories {
  public:
    explicit ScopedRecordingFactories(const std::vector<std::string>& ids) {
        for (const auto& id : ids) {
            const auto* def = helix::find_widget_def(id);
            REQUIRE(def != nullptr);
            saved_.emplace_back(id, def->factory);
            helix::register_widget_factory(id, [id](const std::string&) {
                return std::unique_ptr<PanelWidget>(new RecordingWidget(id));
            });
        }
    }
    ~ScopedRecordingFactories() {
        for (auto& [id, factory] : saved_) {
            helix::register_widget_factory(id, factory);
        }
    }

  private:
    std::vector<std::pair<std::string, WidgetFactory>> saved_;
};

/// Page 1 holds @p ids, each at its authored span: auto-placed at (-1,-1), or saved at (col,col).
/// Page 1 is a secondary page, so no registry default is appended to it.
nlohmann::json make_layout(const std::vector<std::string>& ids, int tips_col = -1) {
    nlohmann::json widgets = nlohmann::json::array();
    for (const auto& id : ids) {
        const auto* def = helix::find_widget_def(id);
        REQUIRE(def != nullptr);
        const int at = id == "tips" ? tips_col : -1;
        widgets.push_back({{"id", id},
                           {"enabled", true},
                           {"col", at},
                           {"row", at},
                           {"colspan", def->colspan},
                           {"rowspan", def->rowspan}});
    }
    return nlohmann::json{{"main_page_index", 0},
                          {"next_page_id", 2},
                          {"pages",
                           {{{"id", "main"}, {"widgets", nlohmann::json::array()}},
                            {{"id", "spy"}, {"widgets", std::move(widgets)}}}}};
}

} // namespace

/// Fixture on a given screen geometry.
class GeometryFixture : public XMLTestFixture {
  public:
    GeometryFixture(int w, int h) : width_(w), height_(h) {
        helix::init_widget_registrations();
        lv_xml_register_component_from_data(
            "test_span_spy_widget",
            "<component><view extends=\"lv_obj\" width=\"100%\" height=\"100%\"/></component>");
        RecordingWidget::s_spans.clear();
        RecordingWidget::s_attached.clear();
        LayoutManagerTestAccess::reset(helix::LayoutManager::instance());
        helix::LayoutManager::instance().init(w, h);
    }
    ~GeometryFixture() override {
        LayoutManagerTestAccess::reset(helix::LayoutManager::instance());
    }

    /// Store @p layout as @p panel_id and populate its page 1 into a screen-sized container.
    std::vector<std::unique_ptr<PanelWidget>> populate(const std::string& panel_id,
                                                       const nlohmann::json& layout) {
        auto* cfg = Config::get_instance();
        cfg->set<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, layout);
        auto& mgr = PanelWidgetManager::instance();
        mgr.get_widget_config(panel_id).mark_dirty();
        mgr.clear_panel_config(panel_id);
        lv_obj_t* container = lv_obj_create(test_screen());
        lv_obj_set_size(container, width_, height_);
        process_lvgl(10);
        return mgr.populate_widgets(panel_id, container, /*page_index=*/1);
    }

    static PanelWidgetEntry entry_of(const std::string& panel_id, const std::string& id) {
        const auto& entries =
            PanelWidgetManager::instance().get_widget_config(panel_id).page_entries(1);
        auto it = std::find_if(entries.begin(), entries.end(),
                               [&](const PanelWidgetEntry& e) { return e.id == id; });
        REQUIRE(it != entries.end());
        return *it;
    }

  private:
    int width_;
    int height_;
};

/// Portrait 320x1480 (Waveshare 11.9"), where `tips` is authored wider than the grid.
class PortraitSpanFixture : public GeometryFixture {
  public:
    PortraitSpanFixture() : GeometryFixture(320, 1480) {}

    // populate_widgets() injects the firmware_restart tile while Klipper is not
    // READY; a quiet stand-in keeps that build path free of its dependencies.
    helix::test::ScopedXmlComponentStub firmware_restart_stub_{"panel_widget_firmware_restart"};
};

class Portrait480x800Fixture : public GeometryFixture {
  public:
    Portrait480x800Fixture() : GeometryFixture(480, 800) {}
};

TEST_CASE_METHOD(PortraitSpanFixture, "Portrait shrinks an over-wide widget instead of losing it",
                 "[panel_widget][manager][regression][1216]") {
    const auto grid = grid_for_container(test_screen(), 320, 1480);
    const auto* tips_def = helix::find_widget_def("tips");
    REQUIRE(tips_def != nullptr);
    REQUIRE(tips_def->colspan > grid.cols);                  // authored for landscape…
    REQUIRE(tips_def->effective_min_colspan() <= grid.cols); // …but its minimum fits
    ScopedRecordingFactories factories({"tips", "shutdown"});

    // Auto-placed alone, auto-placed beside a companion, and saved at (0,0) by a landscape
    // session. The auto-placed companion makes the pass write the layout back.
    const struct {
        int saved_col;
        bool companion;
    } rows[] = {{-1, false}, {-1, true}, {0, true}};
    for (const auto& row : rows) {
        CAPTURE(row.saved_col, row.companion);
        RecordingWidget::s_spans.clear();
        RecordingWidget::s_attached.clear();
        const std::string panel_id = "test_portrait_span_" + std::to_string(row.saved_col) + "_" +
                                     std::to_string(row.companion);
        std::vector<std::string> ids = {"tips"};
        if (row.companion) {
            ids.push_back("shutdown");
        }
        auto widgets = populate(panel_id, make_layout(ids, row.saved_col));

        CHECK(std::count(RecordingWidget::s_attached.begin(), RecordingWidget::s_attached.end(),
                         "tips") == 1);
        // The span beside an auto-placed companion is left open.
        if (row.saved_col == 0 || !row.companion) {
            CHECK(RecordingWidget::s_spans["tips"] == std::pair{grid.cols, tips_def->rowspan});
        }
        const auto entry = entry_of(panel_id, "tips");
        CHECK(entry.enabled);
        CHECK(entry.col >= 0);
        CHECK(entry.row >= 0);
        if (row.saved_col == 0) {
            CHECK(entry.col == 0);
            CHECK(entry.row == 0);
        }

        // A span cut for this orientation is never written back, or rotating to landscape
        // once would leave the widget narrow.
        if (row.companion) {
            auto* cfg = Config::get_instance();
            const auto stored =
                cfg->get<nlohmann::json>(cfg->df() + "panel_widgets/" + panel_id, nlohmann::json());
            INFO("persisted layout: " << stored.dump());
            const auto& tips = stored["pages"][1]["widgets"][0];
            REQUIRE(tips["id"] == "tips");
            CHECK(tips["enabled"] == true);
            CHECK(tips["col"].get<int>() >= 0);
            CHECK(tips["colspan"].get<int>() == tips_def->colspan);
        }

        PanelWidgetManager::instance().clear_panel_config(panel_id);
    }
}

// The other side of the branch: a widget that genuinely cannot fit even at its
// declared minimum IS still disabled. Without this, a placement that never
// disables anything would pass and the "grid full" path would rot untested.
TEST_CASE_METHOD(PortraitSpanFixture, "Portrait still disables a widget that cannot fit at minimum",
                 "[panel_widget][manager][regression][1216]") {
    // A minimum wider than the whole grid — unplaceable at any span. Derived
    // from the live track count so the scenario cannot become satisfiable.
    const auto grid = grid_for_container(test_screen(), 320, 1480);
    const int too_wide = grid.cols + GridLayout::TRACKS_PER_CELL;
    ScopedSpanOverride span("tips", /*colspan=*/too_wide, /*rowspan=*/2,
                            /*min_colspan=*/too_wide, /*min_rowspan=*/2);
    ScopedRecordingFactories factories({"tips"});

    const std::string panel_id = "test_portrait_span_toobig";
    auto widgets = populate(panel_id, make_layout({"tips"}));

    CHECK(RecordingWidget::s_attached.empty());
    const auto entry = entry_of(panel_id, "tips");
    CHECK_FALSE(entry.enabled);
    CHECK(entry.col == -1);
    CHECK(entry.row == -1);

    // …and the reason is reported as "too large", not "grid full" — the grid was
    // completely empty.
    GridLayout empty_grid(active_breakpoint(), grid);
    auto fit = empty_grid.find_available_bottom_min(too_wide, 2);
    CHECK(fit.failure == GridLayout::PlacementFailure::TooLargeForGrid);

    PanelWidgetManager::instance().clear_panel_config(panel_id);
}

// At 480x800 the authored spans want more of the grid than exists. Placing everything at its
// minimum first, and handing only the leftover back out as growth, keeps every widget.
//
// The widget list is sized so the scenario stays scarce: the two REQUIREs below
// assert the oversubscription from the live grid, so a grid that outgrows it
// fails here rather than leaving a green test that exercises nothing.
TEST_CASE_METHOD(Portrait480x800Fixture,
                 "Portrait 480x800 loses no widget that fits at its minimum",
                 "[panel_widget][manager][regression][1216][portrait]") {
    const std::vector<std::string> ids = {
        "printer_image", "print_status", "tips",       "clock",           "notifications",
        "shutdown",      "macros",       "motion",     "gcode_console",   "lock",
        "temperature",   "network",      "temp_stack", "bed_temperature", "tool_switcher"};
    ScopedRecordingFactories factories(ids);

    const auto grid = grid_for_container(test_screen(), 480, 800);
    const int capacity = grid.cols * grid.rows;
    int authored_tracks = 0;
    int minimum_tracks = 0;
    for (const auto& id : ids) {
        const auto* def = helix::find_widget_def(id);
        REQUIRE(def != nullptr);
        authored_tracks += def->colspan * def->rowspan;
        minimum_tracks += def->effective_min_colspan() * def->effective_min_rowspan();
    }
    INFO("grid " << grid.cols << "x" << grid.rows << " = " << capacity << " track cells; authored "
                 << authored_tracks << ", minimum " << minimum_tracks);
    REQUIRE(authored_tracks > capacity); // the authored spans cannot all be granted…
    REQUIRE(minimum_tracks < capacity);  // …but every widget fits at its declared minimum

    const std::string panel_id = "test_portrait_no_loss";
    auto widgets = populate(panel_id, make_layout(ids));

    // Nothing dropped.
    INFO("attached: " << RecordingWidget::s_attached.size() << " of " << ids.size());
    CHECK(RecordingWidget::s_attached.size() == ids.size());

    std::string disabled;
    for (const auto& id : ids) {
        const auto entry = entry_of(panel_id, id);
        if (!entry.enabled || entry.col < 0 || entry.row < 0) {
            disabled += (disabled.empty() ? "" : ", ") + id;
        }
    }
    INFO("disabled: " << disabled);
    CHECK(disabled.empty());

    // Every widget got at least its declared minimum…
    for (const auto& id : ids) {
        const auto* def = helix::find_widget_def(id);
        REQUIRE(def != nullptr);
        auto it = RecordingWidget::s_spans.find(id);
        INFO("widget " << id);
        REQUIRE(it != RecordingWidget::s_spans.end());
        CHECK(it->second.first >= std::min(def->effective_min_colspan(), grid.cols));
        CHECK(it->second.second >= def->effective_min_rowspan());
        // …and nothing grew past what its definition authors.
        CHECK(it->second.first <= def->colspan);
        CHECK(it->second.second <= def->rowspan);
    }

    // The grid is not over-subscribed.
    int cells = 0;
    for (const auto& [id, span] : RecordingWidget::s_spans) {
        (void)id;
        cells += span.first * span.second;
    }
    INFO("track cells consumed: " << cells << " of " << capacity);
    CHECK(cells <= capacity);

    PanelWidgetManager::instance().clear_panel_config(panel_id);
}
