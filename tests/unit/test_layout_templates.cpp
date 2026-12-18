// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_layout_templates.cpp
 * @brief Home layout templates and the per-page default records they live in.
 *
 * Each page carries its own record of the arrangement the builder gave it
 * (template, resolver signature, hash). A page whose arrangement still hashes
 * to its record follows its table or template; an edited page is the user's.
 * Templates are overlays on the default table, read from
 * layout_templates/<name>.json in the config dir before assets/config/.
 */

#include "../test_helpers/config_dir_guard.h"
#include "../test_helpers/config_test_access.h"
#include "../test_helpers/measured_grids.h"
#include "../test_helpers/page_default_record.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "config.h"
#include "core/breakpoint.h"
#include "core/data_root_resolver.h"
#include "default_layout_resolver.h"
#include "layout_manager.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using helix::test::has_page_default;
using helix::test::page_default;
using json = nlohmann::json;

namespace {

constexpr int kCols = 12;
constexpr int kRows = 8;

/// A medium-tier template: the temperature graph gives way to a clock at
/// @p clock_row. @p version is the template file's own.
json clock_template(int clock_row, int version) {
    return {{"version", version},
            {"anchors",
             {{{"id", "temp_graph"}, {"remove", true}},
              {{"id", "clock"},
               {"placements",
                {{"medium", {{"col", 8}, {"row", clock_row}, {"colspan", 4}, {"rowspan", 2}}}}}}}},
            {"disabled", {{"medium", {"temp_graph"}}}}};
}

/// Writes @p overlay as template @p name. A rewrite moves the file's mtime well
/// past the old one, as an edit seconds later would: the template cache keys on
/// mtime and size, and two same-size writes inside one filesystem timestamp
/// tick would otherwise read as one.
void write_template(const ConfigDirGuard& guard, const std::string& name, const json& overlay) {
    const auto path = guard.dir / "layout_templates" / (name + ".json");
    std::filesystem::create_directories(path.parent_path());
    std::error_code ec;
    const auto before = std::filesystem::last_write_time(path, ec);
    const bool rewrite = !ec;
    {
        std::ofstream out(path);
        out << overlay.dump();
    }
    if (rewrite) {
        std::filesystem::last_write_time(path, before + std::chrono::seconds(2));
    }
}

const PanelWidgetEntry* placed_of_type(const std::vector<PanelWidgetEntry>& entries,
                                       std::string_view type) {
    for (const auto& e : entries) {
        if (e.is_placed() && widget_type_id(e.id) == type) {
            return &e;
        }
    }
    return nullptr;
}

class TemplateFixture {
  protected:
    Config config;
    ConfigDirGuard guard{"layout-templates"};
    helix::test::ScopedBreakpoint bp{UiBreakpoint::Medium};

    TemplateFixture() {
        ConfigTestAccess::data(config) = json::object();
        PanelWidgetConfig::release_cached_tables();
    }
    ~TemplateFixture() {
        PanelWidgetConfig::release_cached_tables();
    }

    json saved_root() {
        return ConfigTestAccess::data(config)["printers"]["default"]["panel_widgets"]["home"];
    }

    /// A loaded home layout whose page 0 is the default table's, resolved.
    void load_resolved(PanelWidgetConfig& wc) {
        wc.load();
        wc.apply_pending_anchors(kCols, kRows);
        REQUIRE(wc.page_is_unedited(0));
        REQUIRE_FALSE(wc.has_pending_anchors());
    }

    /// Ids placed on more than one page, or twice on one.
    static std::set<std::string> ids_placed_twice(const PanelWidgetConfig& wc) {
        std::set<std::string> seen, twice;
        for (size_t p = 0; p < wc.page_count(); ++p) {
            for (const auto& e : wc.page_entries(p)) {
                if (e.is_placed() && !seen.insert(e.id).second) {
                    twice.insert(e.id);
                }
            }
        }
        return twice;
    }
};

} // namespace

TEST_CASE_METHOD(TemplateFixture,
                 "layout templates: a page takes a template, names it, and keeps it on reload",
                 "[layout_templates]") {
    write_template(guard, "glance", clock_template(2, 1));
    PanelWidgetConfig wc("home", config);
    load_resolved(wc);
    REQUIRE(placed_of_type(wc.page_entries(0), "temp_graph") != nullptr);
    REQUIRE(placed_of_type(wc.page_entries(0), "clock") == nullptr);

    REQUIRE(wc.apply_template(0, "glance", kCols, kRows));
    CHECK(wc.page_template(0) == "glance");
    CHECK(wc.page_is_unedited(0));
    CHECK(placed_of_type(wc.page_entries(0), "temp_graph") == nullptr);
    const auto* clock = placed_of_type(wc.page_entries(0), "clock");
    REQUIRE(clock != nullptr);
    CHECK(clock->row == 2);
    CHECK(wc.default_signature().find("|template=glance@1") != std::string::npos);

    const json root = saved_root();
    REQUIRE(has_page_default(root));
    CHECK(page_default(root).value("template", "") == "glance");

    PanelWidgetConfig reloaded("home", config);
    reloaded.load();
    CHECK(reloaded.page_template(0) == "glance");
    CHECK(reloaded.page_is_unedited(0));

    SECTION("Balanced is the default table and stores no template name") {
        REQUIRE(wc.apply_template(0, "balanced", kCols, kRows));
        CHECK(wc.page_template(0).empty());
        CHECK(placed_of_type(wc.page_entries(0), "temp_graph") != nullptr);
        CHECK(wc.default_signature().find("template=") == std::string::npos);
    }
    SECTION("an unknown name changes nothing") {
        CHECK_FALSE(wc.apply_template(0, "nonesuch", kCols, kRows));
        CHECK(wc.page_template(0) == "glance");
    }
}

TEST_CASE_METHOD(
    TemplateFixture,
    "layout templates: a preview shows the tiles a template would place and changes nothing",
    "[layout_templates]") {
    write_template(guard, "glance", clock_template(2, 1));
    PanelWidgetConfig wc("home", config);
    load_resolved(wc);
    const auto before = wc.page_entries(0);

    const auto preview = wc.template_preview("glance", kCols, kRows);
    CHECK(wc.page_entries(0) == before);
    CHECK(wc.page_template(0).empty());
    const auto* clock = placed_of_type(preview, "clock");
    REQUIRE(clock != nullptr);
    CHECK(clock->row == 2);
    CHECK(placed_of_type(preview, "temp_graph") == nullptr);
    // Only placed tiles: a map has nothing to draw for the rest.
    CHECK(std::all_of(preview.begin(), preview.end(),
                      [](const PanelWidgetEntry& e) { return e.is_placed(); }));

    // The same tiles apply_template() then places.
    REQUIRE(wc.apply_template(0, "glance", kCols, kRows));
    for (const auto& tile : preview) {
        CAPTURE(tile.id);
        const auto* applied = placed_of_type(wc.page_entries(0), tile.id);
        REQUIRE(applied != nullptr);
        CHECK(applied->col == tile.col);
        CHECK(applied->row == tile.row);
        CHECK(applied->colspan == tile.colspan);
        CHECK(applied->rowspan == tile.rowspan);
    }

    CHECK(wc.template_preview("nope", kCols, kRows).empty());
    CHECK(wc.template_preview("glance", 0, kRows).empty());
}

TEST_CASE_METHOD(TemplateFixture,
                 "layout templates: page 0 placing a copy keeps the widget's own entry, unplaced",
                 "[layout_templates]") {
    // A Glance without Fan Speeds moves it off page 0; a Balanced page 1 then
    // places it, so Balanced back on page 0 places a copy there.
    write_template(guard, "glance",
                   {{"version", 1},
                    {"anchors", {{{"id", "fan_stack"}, {"remove", true}}}},
                    {"disabled", {{"medium", {"fan_stack"}}}}});
    PanelWidgetConfig wc("home", config);
    load_resolved(wc);
    REQUIRE(wc.apply_template(0, "glance", kCols, kRows));
    REQUIRE(placed_of_type(wc.page_entries(0), "fan_stack") == nullptr);
    REQUIRE(wc.add_page_from_template("balanced", -1, kCols, kRows) == 1);
    REQUIRE(placed_of_type(wc.page_entries(1), "fan_stack") != nullptr);
    REQUIRE(placed_of_type(wc.page_entries(1), "fan_stack")->id == "fan_stack");
    REQUIRE(wc.apply_template(0, "balanced", kCols, kRows));
    REQUIRE(placed_of_type(wc.page_entries(0), "fan_stack") != nullptr);
    CHECK(placed_of_type(wc.page_entries(0), "fan_stack")->id != "fan_stack");

    // The widget's own id stays in page 0's list, unplaced and off, so a reload
    // does not hand it back to the registry enabled, to be placed a second time.
    PanelWidgetConfig reloaded("home", config);
    reloaded.load();
    int enabled_on_page_0 = 0;
    for (const auto& e : reloaded.page_entries(0)) {
        if (widget_type_id(e.id) == "fan_stack" && e.enabled) {
            ++enabled_on_page_0;
        }
    }
    CHECK(enabled_on_page_0 == 1);
    CHECK(reloaded.page_is_unedited(0));
    CHECK(ids_placed_twice(reloaded).empty());
}

TEST_CASE_METHOD(TemplateFixture, "layout templates: a changed template file re-resolves its page",
                 "[layout_templates]") {
    write_template(guard, "glance", clock_template(2, 1));
    PanelWidgetConfig wc("home", config);
    load_resolved(wc);
    REQUIRE(wc.apply_template(0, "glance", kCols, kRows));
    CHECK_FALSE(wc.reresolve_default_if_changed(kCols, kRows));

    write_template(guard, "glance", clock_template(4, 2));
    CHECK(wc.reresolve_default_if_changed(kCols, kRows));
    const auto* clock = placed_of_type(wc.page_entries(0), "clock");
    REQUIRE(clock != nullptr);
    CHECK(clock->row == 4);
    CHECK(wc.page_template(0) == "glance");
}

TEST_CASE_METHOD(TemplateFixture,
                 "layout templates: Pro is offered from medium up and resolves as the default "
                 "table below it",
                 "[layout_templates]") {
    CHECK(PanelWidgetConfig::template_offered("pro", UiBreakpoint::Medium));
    CHECK(PanelWidgetConfig::template_offered("pro", UiBreakpoint::XXLarge));
    CHECK_FALSE(PanelWidgetConfig::template_offered("pro", UiBreakpoint::Small));
    CHECK_FALSE(PanelWidgetConfig::template_offered("pro", UiBreakpoint::Micro));
    CHECK(PanelWidgetConfig::template_offered("glance", UiBreakpoint::Micro));
    CHECK(PanelWidgetConfig::template_offered("balanced", UiBreakpoint::Micro));

    // A Pro page on a small screen shows the default table and keeps its name,
    // so a larger screen shows it as Pro again.
    json pro = clock_template(2, 1);
    pro["anchors"][1]["placements"]["small"] = pro["anchors"][1]["placements"]["medium"];
    write_template(guard, "pro", pro);
    helix::test::ScopedBreakpoint small(UiBreakpoint::Small);
    PanelWidgetConfig wc("home", config);
    wc.load();
    REQUIRE(wc.apply_template(0, "pro", kCols, kRows));
    CHECK(wc.page_template(0) == "pro");
    CHECK(wc.default_signature().find("template=") == std::string::npos);
    CHECK(placed_of_type(wc.page_entries(0), "clock") == nullptr);
}

TEST_CASE_METHOD(TemplateFixture,
                 "layout templates: a page added from a template follows it while an edited page "
                 "stays the user's",
                 "[layout_templates]") {
    write_template(guard, "glance", clock_template(2, 1));
    PanelWidgetConfig wc("home", config);
    load_resolved(wc);
    REQUIRE(wc.apply_template(0, "glance", kCols, kRows));

    // The user moves a widget on page 0: that page is theirs now, template
    // and all.
    auto& main = wc.page_entries_mut(0);
    auto it = std::find_if(main.begin(), main.end(),
                           [](const PanelWidgetEntry& e) { return e.id == "notifications"; });
    REQUIRE(it != main.end());
    REQUIRE(it->is_placed());
    it->row += 2;
    REQUIRE_FALSE(wc.page_is_unedited(0));
    const std::vector<PanelWidgetEntry> page0 = wc.page_entries(0);

    const int at = wc.add_page_from_template("glance", -1, kCols, kRows);
    REQUIRE(at == 1);
    CHECK(wc.page_template(1) == "glance");
    CHECK(wc.page_is_unedited(1));
    // Only what the template places lands off page 0, and no widget is placed
    // twice: those already on page 0 come as copies.
    for (const auto& e : wc.page_entries(1)) {
        CHECK(e.is_placed());
    }
    CHECK(ids_placed_twice(wc).empty());
    CHECK(placed_of_type(wc.page_entries(1), "clock") != nullptr);
    const auto* status = placed_of_type(wc.page_entries(1), "print_status");
    REQUIRE(status != nullptr);
    CHECK(status->id != "print_status");

    // A template update moves the template's page and leaves the user's alone.
    write_template(guard, "glance", clock_template(4, 2));
    const std::string status_id = status->id;
    CHECK(wc.reresolve_default_if_changed(kCols, kRows));
    CHECK(placed_of_type(wc.page_entries(1), "clock")->row == 4);
    // The copy keeps its id, so the page still hashes as the builder's.
    CHECK(placed_of_type(wc.page_entries(1), "print_status")->id == status_id);
    CHECK(wc.page_is_unedited(1));
    CHECK_FALSE(wc.page_is_unedited(0));
    REQUIRE(wc.page_entries(0).size() == page0.size());
    for (size_t i = 0; i < page0.size(); ++i) {
        CHECK(wc.page_entries(0)[i].id == page0[i].id);
        CHECK(wc.page_entries(0)[i].row == page0[i].row);
    }
}

TEST_CASE_METHOD(TemplateFixture,
                 "layout templates: a panel-level default block moves onto page 0 while it still "
                 "describes the pages",
                 "[layout_templates]") {
    PanelWidgetConfig wc("home", config);
    load_resolved(wc);
    wc.save();
    const std::string signature = wc.default_signature();
    REQUIRE_FALSE(signature.empty());

    // The shape a layout saved before pages had records: one block beside the
    // pages, hashing all of them.
    json root = saved_root();
    root["pages"][0].erase("default");
    root["default"] = {{"signature", signature}, {"hash", helix::layout::arrangement_hash(root)}};

    SECTION("a matching hash") {
        ConfigTestAccess::data(config)["printers"]["default"]["panel_widgets"]["home"] = root;
        PanelWidgetConfig migrated("home", config);
        migrated.load();
        CHECK(migrated.page_is_unedited(0));
        CHECK(migrated.default_signature() == signature);
        migrated.save();
        CHECK_FALSE(saved_root().contains("default"));
        CHECK(has_page_default(saved_root()));
    }
    SECTION("a stale hash") {
        root["default"]["hash"] = "0";
        ConfigTestAccess::data(config)["printers"]["default"]["panel_widgets"]["home"] = root;
        PanelWidgetConfig migrated("home", config);
        migrated.load();
        CHECK_FALSE(migrated.page_is_unedited(0));
        CHECK(migrated.default_signature().empty());
    }
}

namespace {

/// The shipped template @p name over the shipped table, as resolved.
json shipped(const std::string& name) {
    std::ifstream in(helix::find_readable(name));
    REQUIRE(in.is_open());
    return json::parse(in);
}

/// Every gate open, an AMS: the most a table can place.
helix::layout::CapabilitySnapshot all_open(const json& table) {
    helix::layout::CapabilitySnapshot caps;
    for (const auto& subject : helix::layout::subjects_named_by(table)) {
        caps.subjects[subject] = subject == "ams_slot_count" ? 4 : 1;
    }
    return caps;
}

struct ScopedLayoutType {
    ScopedLayoutType(int w, int h) {
        helix::LayoutManager::instance().init(w, h);
    }
    ~ScopedLayoutType() {
        helix::LayoutManager::instance().init(800, 480);
    }
};

} // namespace

TEST_CASE("layout templates: below medium no template is denser than Balanced, and Glance "
          "places no filler",
          "[layout_templates][shipped]") {
    const json table = shipped("default_layout.json");
    const json glance = shipped("layout_templates/glance.json");
    const auto caps = all_open(helix::layout::overlaid_table(table, glance));
    int small_grids = 0;
    for (const auto& g : helix::test::kMeasuredGrids) {
        ScopedLayoutType type(g.panel_w, g.panel_h);
        const auto chain = helix::LayoutManager::instance().variant_chain();
        const UiBreakpoint bp = breakpoint_for(std::min(g.panel_w, g.panel_h));
        const char* tier = helix::kBreakpointNames[to_int(bp)];
        INFO(g.name << " (" << tier << " " << g.cols << "x" << g.rows << ")");
        const auto balanced = helix::layout::resolve_default_layout(table, nullptr, tier, g.cols,
                                                                    g.rows, chain, "", caps);
        const auto glanced = helix::layout::resolve_default_layout(
            table, nullptr, tier, g.cols, g.rows, chain, "", caps, &glance, "glance");
        REQUIRE(balanced.ok);
        REQUIRE(glanced.ok);

        for (const auto& p : glanced.placed) {
            INFO("glance places " << p.id);
            for (const char* busy : {"temp_graph", "fan_stack", "z_offset", "speed_flow", "macros",
                                     "motion", "gcode_console", "clock", "tips"}) {
                CHECK(p.id != busy);
            }
        }
        if (to_int(bp) >= to_int(UiBreakpoint::Medium)) {
            continue;
        }
        ++small_grids;
        // On a small screen a template may only be calmer: no more tiles, and
        // none smaller than Balanced's smallest there.
        CHECK(glanced.placed.size() <= balanced.placed.size());
        int min_w = 1 << 20, min_h = 1 << 20;
        for (const auto& p : balanced.placed) {
            min_w = std::min(min_w, p.colspan);
            min_h = std::min(min_h, p.rowspan);
        }
        for (const auto& p : glanced.placed) {
            INFO(p.id << " " << p.colspan << "x" << p.rowspan);
            CHECK(p.colspan >= min_w);
            CHECK(p.rowspan >= min_h);
        }
    }
    CHECK(small_grids >= 8);
}
