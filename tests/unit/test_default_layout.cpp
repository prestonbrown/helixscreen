// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "../helix_test_fixture.h"
#include "../test_helpers/measured_grids.h"
#include "../test_helpers/sample_checks.h"
#include "../test_helpers/scoped_breakpoint.h"
#include "../test_helpers/scoped_int_subject.h"
#include "../test_helpers/xml_stand_in_subject.h"
#include "ams_state.h"
#include "core/data_root_resolver.h"
#include "core/update_queue.h"
#include "default_layout_resolver.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_component.h"
#include "layout_manager.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "theme_manager.h"

extern "C" void lv_xml_component_init(void);

#include "core/subject.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"

using namespace helix;
namespace fs = std::filesystem;

// RAII helper: change CWD to a temp directory, restore on destruction
//
// build_default_grid() opens "config/default_layout.json" relative to CWD.
// Tests use this guard to control which file (if any) the function sees.
//
// NOTE: The breakpoint subject is a zero-initialized static lv_subject_t in
// theme_manager.cpp. In tests (no LVGL theme init), lv_subject_get_int()
// returns 0, which maps to breakpoint index 0 = "tiny". All test JSON
// placements must use "tiny" to match the runtime breakpoint.

class TempCwdGuard {
  public:
    TempCwdGuard() {
        char buf[4096];
        auto* r = getcwd(buf, sizeof(buf));
        (void)r;
        original_cwd_ = buf;
        tmp_dir_ = fs::temp_directory_path() / ("helix_test_layout_" + std::to_string(getpid()));
        fs::create_directories(tmp_dir_);
        int rc = chdir(tmp_dir_.c_str());
        (void)rc;

        // Isolate from HELIX_DATA_DIR / HELIX_CONFIG_DIR leaked by other tests
        // (e.g. test_display_manager.cpp::ensure_data_dir sets HELIX_DATA_DIR to
        // the project root and never clears it). Without this, find_readable()
        // would resolve the real assets/config/default_layout.json and the
        // "missing file" fallback tests would see JSON data instead.
        save_and_unset_env("HELIX_DATA_DIR", saved_data_dir_, had_data_dir_);
        save_and_unset_env("HELIX_CONFIG_DIR", saved_config_dir_, had_config_dir_);

        // Breakpoint is pinned to Micro by the bp_ member below, which also puts
        // it back. Setting it here without restoring left every later test in
        // the process building a Micro-cell grid.
    }

    ~TempCwdGuard() {
        (void)chdir(original_cwd_.c_str());
        std::error_code ec;
        fs::remove_all(tmp_dir_, ec);
        restore_env("HELIX_DATA_DIR", saved_data_dir_, had_data_dir_);
        restore_env("HELIX_CONFIG_DIR", saved_config_dir_, had_config_dir_);
    }

    /// Write config/default_layout.json with given content
    void write_layout(const std::string& content) {
        fs::create_directories(tmp_dir_ / "config");
        std::ofstream out(tmp_dir_ / "config" / "default_layout.json");
        out << content;
        out.close();
    }

    /// Remove config/default_layout.json if it exists
    void remove_layout() {
        std::error_code ec;
        fs::remove(tmp_dir_ / "config" / "default_layout.json", ec);
    }

    TempCwdGuard(const TempCwdGuard&) = delete;
    TempCwdGuard& operator=(const TempCwdGuard&) = delete;

  private:
    /// Micro for the whole guard's life: this file's JSON placements are all
    /// authored under the "tiny" key, which is breakpoint index 0. Restored on
    /// destruction so it does not redefine the grid for the rest of the suite.
    helix::test::ScopedBreakpoint bp_{UiBreakpoint::Micro};

    static void save_and_unset_env(const char* name, std::string& saved, bool& had) {
        const char* v = getenv(name);
        had = (v != nullptr);
        if (had) {
            saved = v;
            unsetenv(name);
        }
    }

    static void restore_env(const char* name, const std::string& saved, bool had) {
        if (had) {
            setenv(name, saved.c_str(), 1);
        } else {
            unsetenv(name);
        }
    }

    std::string original_cwd_;
    fs::path tmp_dir_;
    std::string saved_data_dir_;
    std::string saved_config_dir_;
    bool had_data_dir_ = false;
    bool had_config_dir_ = false;
};

// Helper: count of widget defs that build_default_grid() includes
//
// build_default_grid() includes every widget definition once (multi-instance
// widgets are included as their base ID; additional instances are user-added).

static size_t grid_widget_count() {
    return get_all_widget_defs().size();
}

// Helper: find entry by ID in a vector

static const PanelWidgetEntry* find_entry(const std::vector<PanelWidgetEntry>& entries,
                                          const std::string& id) {
    for (const auto& e : entries) {
        if (e.id == id)
            return &e;
    }
    return nullptr;
}

// Tests

// The runtime breakpoint is Micro (index 0), whose placement key is "tiny", so
// the JSON below places under "tiny" and adds other tiers only to prove they are
// not the ones read.
TEST_CASE("default_layout: the layout file's anchors, and the fallback when it has none",
          "[default_layout]") {
    struct Expect {
        const char* id;
        bool placed;
        int col = -1, row = -1;
        int colspan = 0, rowspan = 0; // 0: not checked; -1: the registry's span
    };
    struct Row {
        const char* what;
        const char* json; // nullptr: no file at all
        std::vector<Expect> expect;
        std::vector<const char*> absent;
        bool only_expected_placed = false;
    };
    // The built-in anchors every unusable file falls back to.
    const std::vector<Expect> fallback = {{"printer_image", true, 0, 0, 4, 4},
                                          {"print_status", true, 0, 4, 4, 4}};
    const Row rows[] = {
        {"valid tiny placements",
         R"({"anchors": [
               {"id": "printer_image", "placements": {"tiny": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}}},
               {"id": "print_status", "placements": {"tiny": {"col": 0, "row": 2, "colspan": 2, "rowspan": 2}}},
               {"id": "tips", "placements": {"tiny": {"col": 2, "row": 0, "colspan": 4, "rowspan": 2}}}]})",
         {{"printer_image", true, 0, 0, 2, 2},
          {"print_status", true, 0, 2, 2, 2},
          {"tips", true, 2, 0, 4, 2}}},
        {"only the runtime tier's placement is read",
         R"({"anchors": [
               {"id": "printer_image", "placements": {
                   "tiny": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2},
                   "large": {"col": 0, "row": 0, "colspan": 3, "rowspan": 3}}},
               {"id": "tips", "placements": {
                   "tiny": {"col": 2, "row": 0, "colspan": 2, "rowspan": 2},
                   "large": {"col": 3, "row": 0, "colspan": 5, "rowspan": 2}}}]})",
         {{"printer_image", true, 0, 0, 2, 2}, {"tips", true, 2, 0, 2, 2}}},
        {"no file", nullptr, fallback},
        {"malformed JSON", "{ this is not valid json }}}}", fallback},
        {"an empty anchors array", R"({ "anchors": [] })", fallback},
        {"no anchors key", R"({ "something_else": true })", fallback},
        {"no anchor has the runtime tier: the nearest authored tier that fits is used",
         R"({"anchors": [{"id": "printer_image", "placements": {"large": {"col": 0, "row": 0, "colspan": 3, "rowspan": 3}}}]})",
         {{"printer_image", true, 0, 0, 3, 3}}},
        {"one anchor with the runtime tier is enough: the other is auto-placed",
         R"({"anchors": [
               {"id": "printer_image", "placements": {"tiny": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}}},
               {"id": "tips", "placements": {"large": {"col": 3, "row": 0, "colspan": 5, "rowspan": 2}}}]})",
         {{"printer_image", true, 0, 0, 2, 2}, {"tips", false}}},
        {"an unknown id is ignored",
         R"({"anchors": [
               {"id": "totally_bogus_widget", "placements": {"tiny": {"col": 0, "row": 0, "colspan": 1, "rowspan": 1}}},
               {"id": "printer_image", "placements": {"tiny": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}}}]})",
         {{"printer_image", true, 0, 0, 2, 2}},
         {"totally_bogus_widget"}},
        {"an empty id is skipped",
         R"({"anchors": [
               {"id": "", "placements": {"tiny": {"col": 0, "row": 0, "colspan": 1, "rowspan": 1}}},
               {"id": "printer_image", "placements": {"tiny": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}}}]})",
         {{"printer_image", true, 0, 0, 2, 2}}},
        {"widgets the file does not anchor are auto-placed",
         R"({"anchors": [{"id": "printer_image", "placements": {"tiny": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}}}]})",
         {{"printer_image", true, 0, 0, 2, 2}},
         {},
         true},
        // An omitted span takes the registry span rather than one track: one track
        // is a quarter of the area the widget declares as its minimum.
        {"omitted fields: row 0 and the registry span",
         R"({"anchors": [{"id": "printer_image", "placements": {"tiny": {"col": 1}}}]})",
         {{"printer_image", true, 1, 0, -1, -1}}},
        {"file positions override the built-in ones",
         R"({"anchors": [{"id": "printer_image", "placements": {"tiny": {"col": 5, "row": 3, "colspan": 1, "rowspan": 1}}}]})",
         {{"printer_image", true, 5, 3, 1, 1}}},
    };

    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            TempCwdGuard guard;
            if (row.json != nullptr) {
                guard.write_layout(row.json);
            }
            const auto entries = PanelWidgetConfig::build_default_grid();

            // Every registry widget appears once, and some are on.
            REQUIRE(entries.size() == grid_widget_count());
            std::set<std::string> ids;
            for (const auto& e : entries) {
                ids.insert(e.id);
            }
            for (const auto& def : get_all_widget_defs()) {
                if (!def.multi_instance) {
                    CHECK(ids.count(def.id) == 1);
                }
            }
            CHECK(std::any_of(entries.begin(), entries.end(),
                              [](const PanelWidgetEntry& e) { return e.enabled; }));

            for (const auto& x : row.expect) {
                CAPTURE(x.id);
                const auto* e = find_entry(entries, x.id);
                REQUIRE(e != nullptr);
                CHECK(e->has_grid_position() == x.placed);
                if (!x.placed) {
                    continue;
                }
                CHECK(e->enabled);
                CHECK(e->col == x.col);
                CHECK(e->row == x.row);
                const auto* def = find_widget_def(x.id);
                REQUIRE(def != nullptr);
                // A registry span of one track could not tell "the registry span"
                // from "defaulted to one track".
                if (x.colspan < 0) {
                    REQUIRE(def->colspan > 1);
                    REQUIRE(def->rowspan > 1);
                }
                if (x.colspan != 0) {
                    CHECK(e->colspan == (x.colspan < 0 ? def->colspan : x.colspan));
                    CHECK(e->rowspan == (x.rowspan < 0 ? def->rowspan : x.rowspan));
                }
            }
            for (const char* id : row.absent) {
                CHECK(find_entry(entries, id) == nullptr);
            }
            if (row.only_expected_placed) {
                for (const auto& e : entries) {
                    const bool listed = std::any_of(row.expect.begin(), row.expect.end(),
                                                    [&e](const Expect& x) { return e.id == x.id; });
                    if (!listed) {
                        CAPTURE(e.id);
                        CHECK(e.col == -1);
                        CHECK(e.row == -1);
                    }
                }
            }
        }
    }
}

// RAII helper: register an ams_slot_count subject for testing
//
// Ensures the XML "globals" scope exists so lv_xml_register_subject() and
// lv_xml_get_subject() work in the unit-test environment (no full lv_init).

class AmsSubjectGuard {
  public:
    explicit AmsSubjectGuard(int slot_count) {
        if (!lv_xml_component_get_scope("globals"))
            lv_xml_component_init();
        // AmsState's own subject, not a private one published under its name: a
        // panel that attaches to the name carries AmsState's lifetime token, so
        // an observer left on a foreign subject outlives the context it points to.
        helix::AmsState::instance().init_subjects(true);
        subject_ = lv_xml_get_subject(nullptr, "ams_slot_count");
        REQUIRE(subject_ != nullptr);
        lv_subject_set_int(subject_, slot_count);
    }

    void set(int val) {
        lv_subject_set_int(subject_, val);
    }

    ~AmsSubjectGuard() {
        // Reset to 0 so subsequent tests see "no AMS" by default
        lv_subject_set_int(subject_, 0);
        // Observers of the subject defer their applies; run them while it is alive.
        helix::ui::UpdateQueue::instance().drain();
    }

    AmsSubjectGuard(const AmsSubjectGuard&) = delete;
    AmsSubjectGuard& operator=(const AmsSubjectGuard&) = delete;

  private:
    lv_subject_t* subject_ = nullptr;
};

// Helper: set breakpoint and restore on scope exit

class BreakpointGuard {
  public:
    explicit BreakpointGuard(UiBreakpoint bp) {
        subj_ = theme_manager_get_breakpoint_subject();
        if (subj_) {
            if (auto* owner = helix::Subject::owner_of(subj_); owner && !owner->is_live()) {
                owner->init_int(0);
            }
            original_ = lv_subject_get_int(subj_);
            lv_subject_set_int(subj_, to_int(bp));
        }
    }

    ~BreakpointGuard() {
        if (subj_)
            lv_subject_set_int(subj_, original_);
    }

    BreakpointGuard(const BreakpointGuard&) = delete;
    BreakpointGuard& operator=(const BreakpointGuard&) = delete;

  private:
    lv_subject_t* subj_ = nullptr;
    int original_ = 0;
};

// bed_temperature conditional placement tests

TEST_CASE("default_layout: bed_temperature is on, at its anchor or else last",
          "[default_layout][regression]") {
    // An anchor states where its tier puts the widget; unanchored, the square-cell
    // grid has the cells to seat it beside an AMS widget.
    struct Row {
        const char* what;
        const char* json;
        int col, row; // -1: not anchored
    };
    const Row rows[] = {
        {"anchored",
         R"({"anchors": [{"id": "bed_temperature", "placements": {"medium": {"col": 3, "row": 3, "colspan": 1, "rowspan": 1}}}]})",
         3, 3},
        {"unanchored",
         R"({"anchors": [{"id": "printer_image", "placements": {"medium": {"col": 0, "row": 0, "colspan": 2, "rowspan": 2}}}]})",
         -1, -1},
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            TempCwdGuard guard;
            BreakpointGuard bp(UiBreakpoint::Medium);
            AmsSubjectGuard ams(4);
            guard.write_layout(row.json);

            const auto entries = PanelWidgetConfig::build_default_grid();
            const auto* bed = find_entry(entries, "bed_temperature");
            REQUIRE(bed != nullptr);
            CHECK(bed->enabled);
            if (row.col >= 0) {
                CHECK(bed->col == row.col);
                CHECK(bed->row == row.row);
            } else {
                CHECK(entries.back().id == "bed_temperature");
            }
        }
    }
}

// Portrait anchor variants (#1216)
//
// A 480x800 portrait panel has a cramped axis of 480, the same MEDIUM
// breakpoint as an 800x480 landscape one, so a table keyed by breakpoint alone
// would hand it anchors authored for a landscape grid. Anchor tables are keyed
// by layout variant in LayoutManager::variant_chain()'s most-specific-first
// order.

namespace {

/// A layout file with a distinguishable base anchor and portrait variant.
constexpr const char* kVariantLayout = R"({
    "anchors": [
        {
            "id": "printer_image",
            "placements": { "micro": { "col": 4, "row": 0, "colspan": 2, "rowspan": 2 } }
        },
        {
            "id": "notifications",
            "placements": { "micro": { "col": 0, "row": 0, "colspan": 4, "rowspan": 2 } }
        }
    ],
    "variants": {
        "portrait": [
            {
                "id": "printer_image",
                "placements": { "micro": { "col": 0, "row": 0, "colspan": 2, "rowspan": 3 } }
            }
        ]
    }
})";

class LayoutTypeGuard {
  public:
    LayoutTypeGuard(int w, int h) {
        helix::LayoutManager::instance().init(w, h);
    }
    ~LayoutTypeGuard() {
        helix::LayoutManager::instance().init(800, 480); // back to STANDARD
    }
};

} // namespace

TEST_CASE("default_layout: the anchor table follows the layout variant chain",
          "[default_layout][portrait]") {
    constexpr const char* kBaseOnly = R"({"anchors": [
        {"id": "printer_image", "placements": {"micro": {"col": 1, "row": 1, "colspan": 2, "rowspan": 2}}}]})";
    struct Expect {
        const char* id;
        int col, row, colspan, rowspan; // -2: not checked
    };
    struct Row {
        const char* what;
        int w, h;
        helix::LayoutType type;
        const char* json;
        std::vector<Expect> expect;
    };
    const Row rows[] = {
        // notifications is absent from the portrait variant, so it must not inherit the
        // base 4-wide anchor: a 4-column widget cannot exist on a portrait grid.
        {"portrait uses the portrait variant",
         480,
         800,
         helix::LayoutType::PORTRAIT,
         kVariantLayout,
         {{"printer_image", 0, -2, -2, 3}, {"notifications", -1, -1, -2, -2}}},
        {"landscape ignores it",
         800,
         480,
         helix::LayoutType::STANDARD,
         kVariantLayout,
         {{"printer_image", 4, -2, -2, 2}, {"notifications", 0, -2, 4, -2}}},
        // TINY_PORTRAIT's chain is {tiny_portrait, portrait}, as for ui_xml/
        // overrides: with no tiny_portrait table it reaches portrait, not the base.
        {"a portrait sub-class inherits the shared portrait variant",
         320,
         480,
         helix::LayoutType::TINY_PORTRAIT,
         kVariantLayout,
         {{"printer_image", 0, -2, -2, 3}}},
        {"portrait with no variant uses the base anchors",
         480,
         800,
         helix::LayoutType::PORTRAIT,
         kBaseOnly,
         {{"printer_image", 1, 1, -2, -2}}},
    };
    const auto check = [](int got, int want) {
        if (want != -2) {
            CHECK(got == want);
        }
    };
    for (const auto& row : rows) {
        DYNAMIC_SECTION(row.what) {
            TempCwdGuard guard;
            guard.write_layout(row.json);
            LayoutTypeGuard layout(row.w, row.h);
            REQUIRE(helix::LayoutManager::instance().type() == row.type);

            const auto entries = PanelWidgetConfig::build_default_grid();
            for (const auto& x : row.expect) {
                CAPTURE(x.id);
                const auto* e = find_entry(entries, x.id);
                REQUIRE(e != nullptr);
                check(e->col, x.col);
                check(e->row, x.row);
                check(e->colspan, x.colspan);
                check(e->rowspan, x.rowspan);
            }
            // A default-on widget with no portrait anchor stays on, waiting for
            // auto-placement, in both orientations.
            if (row.json == kVariantLayout) {
                const auto* notifications = find_entry(entries, "notifications");
                REQUIRE(notifications != nullptr);
                CHECK(notifications->enabled);
            }
        }
    }
}

namespace {

/// Track budget for one breakpoint, from GridLayout's square-cell sizing on the
/// measured content boxes pinned in test_grid_square_cells.cpp kMeasured. Both
/// axes matter: the square-cell model derives rows and columns independently,
/// so a table authored by scaling one axis does not automatically fit the other.
struct TrackBudget {
    int cols;
    int rows;
};

/// The table the app ships, as the app finds it.
nlohmann::json load_shipped_layout() {
    std::ifstream in(helix::find_readable("default_layout.json"));
    REQUIRE(in.is_open());
    return nlohmann::json::parse(in);
}

const std::map<std::string, TrackBudget> kPortraitBudget = {
    {"micro", {8, 12}},
    {"tiny", {8, 10}},
    {"small", {10, 10}},
    {"medium", {8, 12}},
    {"large", {10, 14}},
    {"xlarge", {10, 16}},
    // 1080x1920, measured: content 1056x1756 over the 144px cell of the 72px track
    // edge is 7x12 cells. These are the scale 1.0 grids, which every shipping printer
    // runs; the high-DPI UI scale factor gives the same panel fewer tracks.
    {"xxlarge", {14, 24}},
};

const std::map<std::string, TrackBudget> kLandscapeBudget = {
    {"micro", {12, 8}},
    {"tiny", {10, 8}},
    {"small", {10, 10}},
    {"medium", {12, 8}},
    {"large", {16, 10}},
    {"xlarge", {16, 10}},
    // 1920x1080, measured: 1720x1056 of content over the 72px track edge is 12x7 cells.
    {"xxlarge", {24, 14}},
};

/// The ultrawide panels, measured the same way.
const std::map<std::string, TrackBudget> kUltrawideBudget = {
    {"tiny", {36, 8}},   // 1480x320
    {"small", {46, 10}}, // 1920x440
    {"medium", {30, 8}}, // 1920x480
    {"xlarge", {34, 10}} // 2560x720
};

struct AnchorRect {
    std::string id;
    int col;
    int row;
    int colspan;
    int rowspan;
};

bool anchors_overlap(const AnchorRect& a, const AnchorRect& b) {
    return a.col < b.col + b.colspan && b.col < a.col + a.colspan && a.row < b.row + b.rowspan &&
           b.row < a.row + a.rowspan;
}

/// Resolve through the shipped loader's own fallback chain, so a change to it
/// moves these assertions instead of leaving them green against a stale copy.
const char* resolve_key(const nlohmann::json& by_bp, int bp_idx) {
    return helix::choose_breakpoint_key(by_bp, static_cast<UiBreakpoint>(bp_idx));
}

/// Widget ids the table switches off at this tier.
std::set<std::string> disabled_at(const nlohmann::json& table, int bp_idx) {
    std::set<std::string> off;
    auto d = table.find("disabled");
    if (d == table.end() || !d->is_object()) {
        return off;
    }
    if (const char* key = resolve_key(*d, bp_idx)) {
        for (const auto& id : (*d)[key]) {
            off.insert(id.get<std::string>());
        }
    }
    return off;
}

/// Resolve one table at one tier the way the loader does, and hold it to two
/// invariants.
///
/// The first is geometric and only runs when `budget` is given: every effective
/// placement fits both axes and overlaps no sibling.
///
/// The second is the one arithmetic on a single tier cannot see. A tier may
/// author no placements at all and let every widget inherit from a wider key —
/// that is how ultrawide micro works. What it must never do is author
/// placements for SOME widgets while others silently inherit a wider key's
/// coordinates, because those coordinates were written for a wider grid: the
/// widget lands off the edge, gets slid back into a collision, and is evicted
/// with a "grid full" toast, taking whatever would have auto-placed with it.
void check_table_at_tier(const nlohmann::json& table, int bp_idx, const std::string& bp_name,
                         const TrackBudget* budget) {
    const auto& anchors = table.contains("anchors") ? table["anchors"] : table;
    const std::set<std::string> off = disabled_at(table, bp_idx);

    std::vector<AnchorRect> placed;
    std::set<std::string> keys_used;
    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    for (const auto& anchor : anchors) {
        // A slot's region is checked like an anchor's rectangle: whatever fills
        // it stays inside it.
        const std::string id = anchor.contains("slot")
                                   ? "slot:" + anchor.value("slot", std::string{})
                                   : anchor.value("id", std::string{});
        if (off.count(id)) {
            continue;
        }
        const std::string label = "anchor " + id + " bp " + bp_name;
        ++expected;
        SAMPLE_REQUIRE(samples, anchor.contains("placements"), label);
        const char* key = resolve_key(anchor["placements"], bp_idx);
        if (!key) {
            continue;
        }
        keys_used.insert(key);
        if (!budget) {
            continue;
        }
        const auto& p = anchor["placements"][key];
        const AnchorRect r{id, p.value("col", 0), p.value("row", 0), p.value("colspan", 1),
                           p.value("rowspan", 1)};
        expected += 4 + placed.size();
        SAMPLE_CHECK(samples, r.col >= 0, label);
        SAMPLE_CHECK(samples, r.row >= 0, label);
        SAMPLE_CHECK(samples, r.col + r.colspan <= budget->cols, label);
        SAMPLE_CHECK(samples, r.row + r.rowspan <= budget->rows, label);
        for (const auto& other : placed) {
            SAMPLE_CHECK_FALSE(samples, anchors_overlap(r, other),
                               label + " overlaps anchor " + other.id);
        }
        placed.push_back(r);
    }

    std::string joined;
    for (const auto& k : keys_used) {
        joined += (joined.empty() ? "" : ", ") + k;
    }
    SAMPLE_CHECK(samples, keys_used.size() <= 1,
                 "tier " + bp_name + " resolves placements from key(s): " + joined);
    samples.done(expected + 1);
}

const char* kBpNames[] = {"micro", "tiny", "small", "medium", "large", "xlarge", "xxlarge"};

} // namespace

// A variant in its object shape, read on a measured 6x14 grid with an AMS.
TEST_CASE(
    "default_layout: the default grid follows a variant's placements, config and disabled list",
    "[default_layout][portrait][grid_key]") {
    // clock is off in the registry, so only the table's choice keeps it on once
    // its anchor, which is off this grid, is dropped for auto-placement.
    const auto* clock_def = helix::find_widget_def("clock");
    REQUIRE(clock_def);
    REQUIRE_FALSE(clock_def->default_enabled);

    TempCwdGuard guard;
    guard.write_layout(R"({
        "anchors": [],
        "variants": { "portrait": {
            "anchors": [
                { "id": "printer_image", "placements": {
                    "tiny":      { "col": 0, "row": 0, "colspan": 8, "rowspan": 2 },
                    "tiny@6x14": { "col": 2, "row": 4, "colspan": 4, "rowspan": 2 } } },
                { "id": "print_status", "config": { "zz_key": "zz_value" },
                  "placements": { "tiny": { "col": 0, "row": 6, "colspan": 4, "rowspan": 4 } } },
                { "id": "filament",
                  "placements": { "tiny": { "col": 4, "row": 0, "colspan": 2, "rowspan": 2 } } },
                { "id": "clock",
                  "placements": { "tiny": { "col": 8, "row": 0, "colspan": 4, "rowspan": 2 } } }
            ],
            "disabled": { "tiny": ["tips"] }
        } }
    })");
    LayoutTypeGuard portrait(480, 800);
    AmsSubjectGuard ams(4);
    const auto entries = PanelWidgetConfig::build_default_grid(6, 14);

    const auto* pi = find_entry(entries, "printer_image");
    REQUIRE(pi);
    CHECK(pi->col == 2);
    CHECK(pi->row == 4);
    CHECK(pi->colspan == 4);
    const auto* ps = find_entry(entries, "print_status");
    REQUIRE(ps);
    REQUIRE(ps->config.is_object());
    CHECK(ps->config.value("zz_key", std::string{}) == "zz_value");

    // tips is default_enabled, so only the disabled list switches it off.
    const auto* tips = find_entry(entries, "tips");
    REQUIRE(tips);
    CHECK_FALSE(tips->enabled);
    CHECK_FALSE(tips->has_grid_position());

    const auto* clock = find_entry(entries, "clock");
    REQUIRE(clock);
    CHECK(clock->enabled);
    CHECK_FALSE(clock->has_grid_position());
    CHECK(clock->colspan == clock_def->colspan);

    // Which spool tile shows is the table's decision; an AMS swaps nothing.
    const auto* fil = find_entry(entries, "filament");
    REQUIRE(fil);
    CHECK(fil->enabled);
    CHECK(fil->col == 4);
    CHECK(fil->row == 0);
    const auto* ams_def = helix::find_widget_def("ams");
    REQUIRE(ams_def);
    const auto* a = find_entry(entries, "ams");
    REQUIRE(a);
    CHECK(a->enabled == ams_def->default_enabled);
}

// The shipped landscape anchors must fit each breakpoint's grid on both axes
// without overlapping. Track counts are measured from the real content box per
// geometry — see test_grid_square_cells.cpp kMeasured. micro/tiny/small/medium
// are all distinct and must each have their own key.
TEST_CASE("default_layout: the shipped landscape and ultrawide anchors fit their grids",
          "[default_layout][shipped][ultrawide]") {
    nlohmann::json layout = load_shipped_layout();
    REQUIRE(layout.contains("anchors"));
    REQUIRE(layout.contains("variants"));
    REQUIRE(layout["variants"].contains("ultrawide"));

    const std::pair<const nlohmann::json*, const std::map<std::string, TrackBudget>*> tables[] = {
        {&layout, &kLandscapeBudget}, {&layout["variants"]["ultrawide"], &kUltrawideBudget}};
    for (const auto& [table, budgets] : tables) {
        for (int i = 0; i < 7; i++) {
            auto it = budgets->find(kBpNames[i]);
            check_table_at_tier(*table, i, kBpNames[i],
                                it == budgets->end() ? nullptr : &it->second);
        }
    }
}

namespace {

using helix::test::ScopedIntSubject;

/// The medium landscape grid of an 800x480 panel: 12x8 tracks.
constexpr int kMediumCols = 12;
constexpr int kMediumRows = 8;

/// An 800x480 landscape panel at the medium tier with no dryer, chamber or
/// Spoolman; @p readouts sets the LED and filament-sensor gates together.
struct MediumSlotScene {
    MediumSlotScene(int ams_slots, int readouts)
        : ams(ams_slots), led("led_controllable", readouts),
          fil("filament_sensor_count", readouts) {}
    helix::test::ScopedBreakpoint bp{UiBreakpoint::Medium};
    LayoutTypeGuard landscape{800, 480};
    AmsSubjectGuard ams;
    ScopedIntSubject dryer{"home_dryer_available", 0};
    ScopedIntSubject chamber{"printer_has_chamber", 0};
    ScopedIntSubject led;
    ScopedIntSubject fil;
    ScopedIntSubject spoolman{"printer_has_spoolman", 0};
};

void require_every_default_widget_placed_or_off(const std::vector<PanelWidgetEntry>& entries) {
    for (const auto& e : entries) {
        const auto* def = helix::find_widget_def(e.id);
        REQUIRE(def != nullptr);
        if (!def->default_enabled) {
            continue;
        }
        INFO("default-enabled widget " << e.id << " at (" << e.col << "," << e.row << ")");
        CHECK((e.is_placed() || !e.enabled));
    }
}

} // namespace

TEST_CASE("default_layout: the medium spool slot takes what the printer has",
          "[default_layout][slot][shipped]") {
    struct At {
        const char* id;
        int col, row, colspan, rowspan;
    };
    struct Row {
        const char* name;
        int ams_slots;
        int readouts;
        int cols;
        std::vector<At> placed;
        std::vector<const char*> off;      // the slot's losing candidates
        std::vector<const char*> unplaced; // on, but left to auto-placement
    };
    const Row rows[] = {
        {"an AMS takes it",
         4,
         1,
         kMediumCols,
         {{"ams", 4, 2, 4, 2}},
         {"filament", "led", "dryer", "chamber_temperature"},
         {}},
        // The cell beside the graph fills first, so a lone readout strands no empty cell.
        {"no AMS: the readouts",
         0,
         1,
         kMediumCols,
         {{"filament", 6, 2, 2, 2}, {"led", 4, 2, 2, 2}},
         {"ams"},
         {}},
        {"no readout hardware", 0, 0, kMediumCols, {}, {"led", "filament", "clock"}, {}},
        // The shipped region ends at track 8; a 6-column grid cuts it.
        {"an AMS on a narrow grid", 4, 1, 6, {}, {"filament"}, {"ams"}},
    };
    for (const Row& row : rows) {
        INFO(row.name);
        const MediumSlotScene scene(row.ams_slots, row.readouts);
        std::string signature;
        const auto entries =
            PanelWidgetConfig::build_default_grid(row.cols, kMediumRows, &signature);

        for (const auto& at : row.placed) {
            INFO(at.id);
            const auto* e = find_entry(entries, at.id);
            REQUIRE(e);
            CHECK(e->enabled);
            CHECK(e->col == at.col);
            CHECK(e->row == at.row);
            CHECK(e->colspan == at.colspan);
            CHECK(e->rowspan == at.rowspan);
        }
        for (const char* id : row.off) {
            INFO(id);
            const auto* e = find_entry(entries, id);
            REQUIRE(e);
            CHECK_FALSE(e->enabled);
            CHECK_FALSE(e->has_grid_position());
        }
        for (const char* id : row.unplaced) {
            INFO(id);
            const auto* e = find_entry(entries, id);
            REQUIRE(e);
            CHECK(e->enabled);
            CHECK_FALSE(e->has_grid_position());
        }
        if (row.cols != kMediumCols) {
            continue;
        }
        require_every_default_widget_placed_or_off(entries);
        if (row.ams_slots == 0 && row.readouts == 0) {
            // No stand-in: the region (4,2,4,2) holds nothing at all.
            for (const auto& e : entries) {
                if (e.enabled && e.has_grid_position()) {
                    INFO(e.id);
                    CHECK_FALSE(
                        (e.col < 8 && e.col + e.colspan > 4 && e.row < 4 && e.row + e.rowspan > 2));
                }
            }
            REQUIRE(find_entry(entries, "print_status"));
            CHECK(find_entry(entries, "print_status")->is_placed());
            // The signature names what the resolution consulted.
            CHECK(signature.find("medium|12|8|") == 0);
            CHECK(signature.find("led_controllable=0") != std::string::npos);
            CHECK(signature.find("ams_slot_count=0") != std::string::npos);
        }
    }
}

TEST_CASE("default_layout: snapshot reads an absent gate as open and an absent requires as off",
          "[default_layout][slot]") {
    const auto table = nlohmann::json::parse(R"({
        "anchors": [],
        "candidate_lists": {
            "X": ["dryer", {"id": "active_spool", "requires": ["zz_test_absent_capability"]},
                  {"id": "clock", "requires": ["zz_test_present_capability"]}]
        }
    })");
    ScopedIntSubject present("zz_test_present_capability", 7);
    REQUIRE(lv_xml_get_subject(nullptr, "zz_test_absent_capability") == nullptr);

    const bool dryer_registered = lv_xml_get_subject(nullptr, "home_dryer_available") != nullptr;
    const auto snap = PanelWidgetConfig::snapshot_capabilities(table);

    CHECK(snap.subjects.count("zz_test_absent_capability") == 1);
    CHECK(snap.get("zz_test_absent_capability") == 0);
    CHECK(snap.get("zz_test_present_capability") == 7);
    if (!dryer_registered) {
        CHECK(snap.get("home_dryer_available") == 1);
    }
    {
        ScopedIntSubject dryer("home_dryer_available", 0);
        CHECK(PanelWidgetConfig::snapshot_capabilities(table).get("home_dryer_available") == 0);
    }

    // An overlay's subjects are read as well as the table's.
    const auto overlay = nlohmann::json::parse(R"({
        "candidate_lists": { "Y": [{"id": "clock", "requires": ["zz_test_overlay_capability"]}] }
    })");
    ScopedIntSubject ov("zz_test_overlay_capability", 3);
    CHECK(PanelWidgetConfig::snapshot_capabilities(table, &overlay)
              .get("zz_test_overlay_capability") == 3);
    CHECK(PanelWidgetConfig::snapshot_capabilities(table).subjects.count(
              "zz_test_overlay_capability") == 0);
}

namespace {

using helix::layout::CapabilitySnapshot;
using helix::layout::ResolvedDefault;

/// One table of the shipped file: the base (landscape) anchors or a variant,
/// with the variant chain that selects it and the measured grid of each tier.
struct ShippedTable {
    std::string name;
    const nlohmann::json* table;
    std::vector<std::string> chain;
    const std::map<std::string, TrackBudget>* budgets;
};

std::vector<ShippedTable> shipped_tables(const nlohmann::json& layout) {
    std::vector<ShippedTable> out;
    out.push_back({"base", &layout, {}, &kLandscapeBudget});
    out.push_back({"portrait", &layout["variants"]["portrait"], {"portrait"}, &kPortraitBudget});
    out.push_back(
        {"ultrawide", &layout["variants"]["ultrawide"], {"ultrawide"}, &kUltrawideBudget});
    return out;
}

/// A cell's candidates: its inline array, or the named `candidate_lists` entry.
const nlohmann::json& cell_candidate_list(const nlohmann::json& layout,
                                          const nlohmann::json& cell) {
    const auto& c = cell.at("candidates");
    if (c.is_array()) {
        return c;
    }
    REQUIRE(c.is_string());
    const std::string name = c.get<std::string>();
    INFO("candidate list " << name);
    REQUIRE(layout["candidate_lists"].contains(name));
    return layout["candidate_lists"][name];
}

std::string candidate_id(const nlohmann::json& c) {
    return c.is_string() ? c.get<std::string>() : c.value("id", std::string{});
}

AnchorRect rect_of(const std::string& id, const nlohmann::json& p) {
    return {id, p.value("col", 0), p.value("row", 0), p.value("colspan", 1), p.value("rowspan", 1)};
}

bool alternative_fits(const nlohmann::json& alternative, int w, int h) {
    for (const auto& cell : alternative["cells"]) {
        const auto& at = cell["at"];
        if (at[0].get<int>() + at[2].get<int>() > w || at[1].get<int>() + at[3].get<int>() > h) {
            return false;
        }
    }
    return true;
}

/// Every gate and `requires` subject the file names, all closed.
CapabilitySnapshot all_closed(const nlohmann::json& layout) {
    CapabilitySnapshot snap;
    for (const auto& s : helix::layout::subjects_named_by(layout)) {
        snap.subjects[s] = 0;
    }
    return snap;
}

const helix::layout::ResolvedPlacement* placed_widget(const ResolvedDefault& r,
                                                      const std::string& id) {
    for (const auto& p : r.placed) {
        if (p.id == id) {
            return &p;
        }
    }
    return nullptr;
}

bool resolved_disabled(const ResolvedDefault& r, const std::string& id) {
    return std::find(r.disabled.begin(), r.disabled.end(), id) != r.disabled.end();
}

} // namespace

TEST_CASE("default_layout: every shipped candidate is gated on hardware or a capability",
          "[default_layout][shipped][slot]") {
    // A slot holds a readout the printer actually has, or nothing: no candidate
    // is a stand-in that every printer qualifies for.
    const auto layout = load_shipped_layout();
    int candidates = 0;
    auto check_list = [&](const std::string& what, const nlohmann::json& list) {
        INFO(what);
        REQUIRE(list.is_array());
        REQUIRE_FALSE(list.empty());
        for (const auto& c : list) {
            const std::string id = candidate_id(c);
            const auto* def = helix::find_widget_def(id);
            INFO("candidate " << id);
            REQUIRE(def != nullptr);
            const bool has_requires =
                c.is_object() && c.contains("requires") && !c["requires"].empty();
            CHECK((def->hardware_gate_subject != nullptr || has_requires));
            if (id == "chamber_temperature") {
                // A chamber sensor on an open frame reads the room.
                REQUIRE(has_requires);
                const auto& req = c["requires"];
                CHECK(std::find(req.begin(), req.end(), "printer_is_enclosed") != req.end());
            }
            ++candidates;
        }
    };

    for (auto it = layout["candidate_lists"].begin(); it != layout["candidate_lists"].end(); ++it) {
        check_list("named list " + it.key(), it.value());
    }
    for (const auto& t : shipped_tables(layout)) {
        for (const auto& entry : (*t.table)["anchors"]) {
            if (!entry.contains("slot")) {
                continue;
            }
            for (const auto& alt : entry["alternatives"]) {
                for (const auto& cell : alt["cells"]) {
                    if (cell["candidates"].is_array()) {
                        check_list(t.name + " slot " + entry["slot"].get<std::string>(),
                                   cell["candidates"]);
                    }
                }
            }
        }
    }
    CHECK(candidates > 0);
}

TEST_CASE("default_layout: every shipped slot's last alternative fits every region it inherits",
          "[default_layout][shipped][slot]") {
    // The last alternative has no lead requirement, so it is what a slot falls
    // back to; a region it does not fit leaves the slot empty on that tier.
    const auto layout = load_shipped_layout();
    int checked = 0;
    for (const auto& t : shipped_tables(layout)) {
        for (const auto& entry : (*t.table)["anchors"]) {
            if (!entry.contains("slot")) {
                continue;
            }
            const auto& last = entry["alternatives"].back();
            for (int bp = 0; bp < 7; ++bp) {
                const auto budget = t.budgets->find(kBpNames[bp]);
                const int cols = budget == t.budgets->end() ? 0 : budget->second.cols;
                const int rows = budget == t.budgets->end() ? 0 : budget->second.rows;
                for (const auto& [c, r] : {std::pair{0, 0}, std::pair{cols, rows}}) {
                    const std::string key = helix::layout::choose_placement_key(
                        entry["placements"], static_cast<UiBreakpoint>(bp), c, r);
                    if (key.empty() || !entry["placements"][key].is_object()) {
                        continue;
                    }
                    const AnchorRect region = rect_of("region", entry["placements"][key]);
                    INFO("table " << t.name << " slot " << entry["slot"].get<std::string>()
                                  << " tier " << kBpNames[bp] << " key " << key);
                    CHECK(alternative_fits(last, region.colspan, region.rowspan));
                    ++checked;
                }
            }
        }
    }
    CHECK(checked > 0);
}

TEST_CASE("default_layout: the shipped table repeats no key within an object",
          "[default_layout][shipped]") {
    // The parser keeps the last of two equal keys, so a repeated tier silently
    // discards the placement written first.
    std::ifstream in(helix::find_readable("default_layout.json"));
    REQUIRE(in.is_open());
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());

    std::vector<std::set<std::string>> open_objects;
    std::vector<std::string> repeated;
    const auto table = nlohmann::json::parse(
        text, [&](int /*depth*/, nlohmann::json::parse_event_t event, nlohmann::json& parsed) {
            switch (event) {
            case nlohmann::json::parse_event_t::object_start:
                open_objects.emplace_back();
                break;
            case nlohmann::json::parse_event_t::object_end:
                open_objects.pop_back();
                break;
            case nlohmann::json::parse_event_t::key:
                if (!open_objects.back().insert(parsed.get<std::string>()).second) {
                    repeated.push_back(parsed.get<std::string>());
                }
                break;
            default:
                break;
            }
            return true;
        });
    REQUIRE(table.is_object());
    INFO("repeated keys: " << nlohmann::json(repeated).dump());
    CHECK(repeated.empty());
}

namespace {

struct ExpectedRect {
    const char* id;
    int col;
    int row;
    int colspan;
    int rowspan;
};

struct Persona {
    const char* name;
    const char* tier;
    int cols;
    int rows;
    std::vector<std::string> chain;
    std::map<std::string, int> open;  // every subject not named here reads 0
    std::vector<ExpectedRect> placed; // the whole page: nothing else is placed
    std::vector<const char*> not_placed;
};

// Capability subjects as each printer publishes them, tracks as the shipped
// table places them at that printer's own measured grid.
// clang-format off
const std::vector<Persona> kPersonas = {
    {"k2 medium: the CFS takes the spool slot as one 2x1 tile", "medium", 12, 8, {},
     {{"ams_slot_count", 4}, {"led_controllable", 1}, {"printer_has_chamber", 1},
      {"printer_is_enclosed", 1}},
     {{"printer_image", 0, 0, 4, 4}, {"temperature", 4, 0, 2, 2}, {"bed_temperature", 6, 0, 2, 2},
      {"fan_stack", 8, 0, 2, 2}, {"notifications", 10, 0, 2, 2}, {"ams", 4, 2, 4, 2},
      {"temp_graph", 8, 2, 4, 6}, {"print_status", 0, 4, 8, 4}},
     {"filament", "led", "chamber_temperature", "tips"}},
    {"cc1 micro: print status beside the graph, filament and LED beside the fans", "micro", 12, 8, {},
     {{"led_controllable", 1}, {"filament_sensor_count", 1}},
     {{"printer_image", 0, 0, 6, 4}, {"temperature", 6, 0, 2, 2}, {"bed_temperature", 8, 0, 2, 2},
      {"notifications", 10, 0, 2, 2}, {"fan_stack", 6, 2, 2, 2}, {"filament", 8, 2, 2, 2},
      {"led", 10, 2, 2, 2}, {"print_status", 0, 4, 8, 4}, {"temp_graph", 8, 4, 4, 4}},
     {"ams", "tips"}},
    {"tool changer medium: the Creator 5 Pro's own arrangement, a gap beside the image", "medium",
     12, 8, {},
     {{"ams_slot_count", 4}, {"ams_is_tool_changer", 1}, {"printer_has_chamber", 1},
      {"printer_is_enclosed", 1}, {"led_controllable", 1}, {"filament_sensor_count", 1},
      {"printer_has_bed_mesh", 1}},
     {{"printer_image", 0, 0, 6, 4}, {"fan_stack", 8, 0, 2, 2}, {"notifications", 10, 0, 2, 2},
      {"tool_switcher", 8, 2, 4, 2}, {"print_status", 0, 4, 8, 4}, {"temp_graph", 8, 4, 4, 4}},
     {"ams", "toolhead", "chamber_temperature", "led", "filament", "bed_mesh_tile", "temperature",
      "bed_temperature"}},
    {"voron_24 large without a bed mesh: the mesh cell stays empty", "large", 16, 10, {},
     {{"printer_has_chamber", 1}, {"printer_is_enclosed", 1}, {"led_controllable", 1},
      {"filament_sensor_count", 1}},
     {{"printer_image", 0, 0, 6, 6}, {"temperature", 6, 0, 2, 2}, {"bed_temperature", 8, 0, 2, 2},
      {"filament", 10, 0, 2, 2}, {"led", 12, 0, 2, 2}, {"notifications", 14, 0, 2, 2},
      {"print_status", 6, 2, 10, 4}, {"fan_stack", 4, 6, 2, 4}, {"temp_graph", 6, 6, 10, 4}},
     {"bed_mesh_tile", "job_queue", "tips"}},
    {"k1 portrait medium: filament and LED beside the graph", "medium", 8, 12, {"portrait"},
     {{"led_controllable", 1}, {"filament_sensor_count", 1}},
     {{"printer_image", 0, 0, 4, 4}, {"temperature", 4, 0, 2, 2}, {"notifications", 6, 0, 2, 2},
      {"bed_temperature", 4, 2, 2, 2}, {"fan_stack", 6, 2, 2, 2},
      {"print_status", 0, 4, 8, 6}, {"temp_graph", 0, 10, 4, 2}, {"filament", 4, 10, 2, 2},
      {"led", 6, 10, 2, 2}},
     {"ams", "clock"}},
    {"ultrawide 1920x440: image, empty span, readout cluster; print status beside the graph",
     "small", 46, 10, {"ultrawide"},
     {{"led_controllable", 1}, {"filament_sensor_count", 1}},
     {{"printer_image", 0, 0, 8, 4}, {"temperature", 38, 0, 2, 2}, {"bed_temperature", 40, 0, 2, 2},
      {"fan_stack", 42, 0, 2, 2}, {"notifications", 44, 0, 2, 2}, {"filament", 44, 2, 2, 2},
      {"led", 42, 2, 2, 2}, {"print_status", 0, 4, 23, 6}, {"temp_graph", 23, 4, 23, 6}},
     {"ams", "tips"}},
};
// clang-format on

} // namespace

TEST_CASE("default_layout: shipped tables resolve each printer persona",
          "[default_layout][shipped][persona]") {
    const auto layout = load_shipped_layout();
    helix::test::SampleChecks samples;
    std::size_t expected = 0;
    for (const auto& persona : kPersonas) {
        const std::string persona_label = std::string("persona: ") + persona.name;
        CapabilitySnapshot caps = all_closed(layout);
        for (const auto& [subject, value] : persona.open) {
            ++expected;
            SAMPLE_REQUIRE(samples, caps.subjects.count(subject) == 1, persona_label);
            caps.subjects[subject] = value;
        }

        const ResolvedDefault r = helix::layout::resolve_default_layout(
            layout, nullptr, persona.tier, persona.cols, persona.rows, persona.chain, "", caps);
        ++expected;
        SAMPLE_REQUIRE(samples, r.ok, persona_label);

        for (const auto& e : persona.placed) {
            const std::string label = persona_label + " widget " + e.id;
            const auto* p = placed_widget(r, e.id);
            expected += 5;
            SAMPLE_REQUIRE(samples, p != nullptr, label);
            SAMPLE_CHECK(samples, p->col == e.col, label);
            SAMPLE_CHECK(samples, p->row == e.row, label);
            SAMPLE_CHECK(samples, p->colspan == e.colspan, label);
            SAMPLE_CHECK(samples, p->rowspan == e.rowspan, label);
        }
        for (const char* id : persona.not_placed) {
            ++expected;
            SAMPLE_CHECK(samples, placed_widget(r, id) == nullptr,
                         persona_label + " widget " + id + " is placed");
        }

        ++expected;
        SAMPLE_CHECK(samples, r.placed.size() == persona.placed.size(), persona_label);
        std::set<std::string> ids;
        for (const auto& p : r.placed) {
            ++expected;
            SAMPLE_CHECK(samples, ids.insert(p.id).second,
                         persona_label + " placed twice: " + p.id);
        }
        // Nothing default-enabled is left for auto-placement to squeeze in.
        for (const auto& def : helix::get_all_widget_defs()) {
            if (!def.default_enabled) {
                continue;
            }
            ++expected;
            SAMPLE_CHECK(samples,
                         (placed_widget(r, def.id) != nullptr || resolved_disabled(r, def.id)),
                         persona_label + " default-enabled widget " + def.id +
                             " neither placed nor disabled");
        }
    }
    samples.done(expected);
}

namespace {

/// The table the resolver reads for @p chain: the first variant in it with
/// anchors, else the base.
const nlohmann::json& active_table(const nlohmann::json& layout,
                                   const std::vector<std::string>& chain) {
    for (const auto& name : chain) {
        if (layout["variants"].contains(name) && layout["variants"][name].is_object() &&
            layout["variants"][name].contains("anchors")) {
            return layout["variants"][name];
        }
    }
    return layout;
}

using TrackSet = std::set<std::pair<int, int>>;

void add_rect(TrackSet& out, int col, int row, int colspan, int rowspan) {
    for (int r = row; r < row + rowspan; ++r) {
        for (int c = col; c < col + colspan; ++c) {
            out.insert({c, r});
        }
    }
}

/// The capability subjects of @p caps as choose_placement_key() reads them.
std::function<int(const std::string&)> subjects_of(const CapabilitySnapshot& caps) {
    return [&caps](const std::string& name) { return caps.get(name); };
}

/// The tracks @p table declares empty on purpose on this grid for @p caps.
TrackSet declared_gaps(const nlohmann::json& table, int bp, int cols, int rows,
                       const CapabilitySnapshot& caps) {
    TrackSet out;
    if (!table.contains("gaps")) {
        return out;
    }
    const std::string key = helix::layout::choose_placement_key(
        table["gaps"], static_cast<UiBreakpoint>(bp), cols, rows, subjects_of(caps));
    if (key.empty()) {
        return out;
    }
    for (const auto& g : table["gaps"][key]) {
        add_rect(out, g[0].get<int>(), g[1].get<int>(), g[2].get<int>(), g[3].get<int>());
    }
    return out;
}

/// The tracks of every slot region @p table resolves on this grid for @p caps.
TrackSet slot_regions(const nlohmann::json& table, int bp, int cols, int rows,
                      const CapabilitySnapshot& caps) {
    TrackSet out;
    for (const auto& entry : table["anchors"]) {
        if (!entry.contains("slot")) {
            continue;
        }
        const std::string key = helix::layout::choose_placement_key(
            entry["placements"], static_cast<UiBreakpoint>(bp), cols, rows, subjects_of(caps));
        if (key.empty() || !entry["placements"][key].is_object()) {
            continue;
        }
        const auto& p = entry["placements"][key];
        add_rect(out, p["col"].get<int>(), p["row"].get<int>(), p["colspan"].get<int>(),
                 p["rowspan"].get<int>());
    }
    return out;
}

std::string describe(const TrackSet& tracks) {
    std::string out;
    for (const auto& [c, r] : tracks) {
        out += " (" + std::to_string(c) + "," + std::to_string(r) + ")";
    }
    return out;
}

} // namespace

TEST_CASE("default_layout: every measured grid is covered or declared empty, in every template",
          "[default_layout][shipped][coverage][layout_templates]") {
    helix::test::SampleChecks samples;
    // The resolver's own output, with nothing left to auto-placement. Every
    // track belongs to at most one tile, at a span its widget can take, and
    // print_status is always placed because it is the only progress readout on
    // home. An empty track is either a gap the table declares for this grid or,
    // when the printer lacks the hardware, a slot cell nothing qualified for.
    // With every gate open each slot fills, so the empty tracks are exactly the
    // declared gaps, with or without an AMS taking its spool slot. A printer
    // that is not a tool changer leaves the switcher-only slots empty, so it is
    // held to the closed rule.
    const auto layout = load_shipped_layout();
    // Balanced is the table itself; each other template is resolved over it on
    // every grid of a tier that offers it, and held to the same rules.
    struct Arrangement {
        std::string name;
        nlohmann::json overlay;
        nlohmann::json doc;
    };
    std::vector<Arrangement> arrangements{{"balanced", nullptr, layout}};
    for (const std::string& name : PanelWidgetConfig::template_names()) {
        std::ifstream in(helix::find_readable("layout_templates/" + name + ".json"));
        if (name == "balanced") {
            REQUIRE_FALSE(in.is_open());
            continue;
        }
        REQUIRE(in.is_open());
        auto overlay = nlohmann::json::parse(in);
        auto doc = helix::layout::overlaid_table(layout, overlay);
        arrangements.push_back({name, std::move(overlay), std::move(doc)});
    }
    REQUIRE(arrangements.size() == PanelWidgetConfig::template_names().size());

    CapabilitySnapshot closed = all_closed(layout);
    CapabilitySnapshot open = closed;
    for (auto& [subject, value] : open.subjects) {
        value = subject == "ams_slot_count" ? 4 : 1;
    }
    CapabilitySnapshot open_no_ams = open;
    open_no_ams.subjects["ams_slot_count"] = 0;
    CapabilitySnapshot open_no_tool_changer = open;
    open_no_tool_changer.subjects["ams_is_tool_changer"] = 0;

    size_t probe = 0;
    size_t expected_probes = 0;
    for (const auto& arr : arrangements)
        for (const auto& g : helix::test::kMeasuredGrids) {
            LayoutTypeGuard layout_type(g.panel_w, g.panel_h);
            const std::vector<std::string> chain = helix::LayoutManager::instance().variant_chain();
            const int bp = static_cast<int>(breakpoint_for(std::min(g.panel_w, g.panel_h)));
            if (!PanelWidgetConfig::template_offered(arr.name, static_cast<UiBreakpoint>(bp))) {
                continue;
            }
            expected_probes += 4;
            const auto& table = active_table(arr.doc, chain);
            const nlohmann::json* tmpl = arr.overlay.is_object() ? &arr.overlay : nullptr;

            for (const CapabilitySnapshot* caps :
                 {&open, &open_no_ams, &open_no_tool_changer, &closed}) {
                probe++;
                const char* gates = caps == &open                   ? "open"
                                    : caps == &open_no_ams          ? "open, no AMS"
                                    : caps == &open_no_tool_changer ? "open, not a tool changer"
                                                                    : "closed";
                const TrackSet gaps = declared_gaps(table, bp, g.cols, g.rows, *caps);
                const TrackSet slots = slot_regions(table, bp, g.cols, g.rows, *caps);
                INFO(arr.name << ": " << g.name << " (" << kBpNames[bp] << " " << g.cols << "x"
                              << g.rows << " tracks), gates " << gates);
                const ResolvedDefault r = helix::layout::resolve_default_layout(
                    layout, nullptr, kBpNames[bp], g.cols, g.rows, chain, "", *caps, tmpl,
                    tmpl ? arr.name : std::string{});
                SAMPLE_REQUIRE(samples, r.ok, probe);

                std::vector<std::vector<std::string>> owner(
                    static_cast<size_t>(g.rows),
                    std::vector<std::string>(static_cast<size_t>(g.cols)));
                for (const auto& p : r.placed) {
                    const auto* def = helix::find_widget_def(p.id);
                    INFO("widget " << p.id << " at (" << p.col << "," << p.row << ") " << p.colspan
                                   << "x" << p.rowspan);
                    SAMPLE_REQUIRE(samples, def != nullptr, probe);
                    SAMPLE_CHECK(samples, p.colspan >= def->effective_min_colspan(), probe);
                    SAMPLE_CHECK(samples, p.colspan <= def->effective_max_colspan(), probe);
                    SAMPLE_CHECK(samples, p.rowspan >= def->effective_min_rowspan(), probe);
                    SAMPLE_CHECK(samples, p.rowspan <= def->effective_max_rowspan(), probe);
                    SAMPLE_CHECK(samples, (p.colspan % 2 == 0 || def->supports_half_col), probe);
                    SAMPLE_CHECK(samples, (p.rowspan % 2 == 0 || def->supports_half_row), probe);
                    const bool on_grid = p.col >= 0 && p.row >= 0 && p.col + p.colspan <= g.cols &&
                                         p.row + p.rowspan <= g.rows;
                    SAMPLE_CHECK(samples, on_grid, probe);
                    if (!on_grid) {
                        continue;
                    }
                    for (int row = p.row; row < p.row + p.rowspan; ++row) {
                        for (int col = p.col; col < p.col + p.colspan; ++col) {
                            auto& cell = owner[static_cast<size_t>(row)][static_cast<size_t>(col)];
                            INFO("track (" << col << "," << row << ") already holds " << cell);
                            SAMPLE_CHECK(samples, cell.empty(), probe);
                            cell = p.id;
                        }
                    }
                }

                TrackSet holes;
                for (int row = 0; row < g.rows; ++row) {
                    for (int col = 0; col < g.cols; ++col) {
                        if (owner[static_cast<size_t>(row)][static_cast<size_t>(col)].empty()) {
                            holes.insert({col, row});
                        }
                    }
                }
                if (caps == &closed || caps == &open_no_tool_changer) {
                    TrackSet undeclared;
                    for (const auto& t : holes) {
                        if (!gaps.count(t) && !slots.count(t)) {
                            undeclared.insert(t);
                        }
                    }
                    INFO("empty tracks neither a declared gap nor a slot cell:"
                         << describe(undeclared));
                    SAMPLE_CHECK(samples, undeclared.empty(), probe);
                } else {
                    INFO("empty tracks:" << describe(holes));
                    INFO("declared gaps:" << describe(gaps));
                    SAMPLE_CHECK(samples, holes == gaps, probe);
                }

                SAMPLE_CHECK(samples, placed_widget(r, "print_status") != nullptr, probe);
                for (const auto& def : helix::get_all_widget_defs()) {
                    if (def.default_enabled) {
                        INFO("default-enabled widget " << def.id << " neither placed nor disabled");
                        SAMPLE_CHECK(
                            samples,
                            (placed_widget(r, def.id) != nullptr || resolved_disabled(r, def.id)),
                            probe);
                    }
                }
            }
        }
    // Every measured grid of every arrangement offered there, under each of the
    // four capability sets, was probed.
    CHECK(probe == expected_probes);
    CHECK(probe > helix::test::kMeasuredGrids.size() * 4 * 2);
}

namespace {

/// @p layout with every tool_switcher candidate taken out: the slot that holds
/// only the switcher, and each alternative whose lead cell names it.
nlohmann::json without_tool_switcher(nlohmann::json layout) {
    auto names_switcher = [](const nlohmann::json& cell) {
        const auto it = cell.find("candidates");
        if (it == cell.end() || !it->is_array())
            return false;
        for (const auto& c : *it) {
            if ((c.is_string() && c == "tool_switcher") ||
                (c.is_object() && c.value("id", "") == "tool_switcher"))
                return true;
        }
        return false;
    };
    auto& anchors = layout["anchors"];
    nlohmann::json kept = nlohmann::json::array();
    for (auto anchor : anchors) {
        if (anchor.contains("alternatives")) {
            nlohmann::json alts = nlohmann::json::array();
            for (const auto& alt : anchor["alternatives"]) {
                if (!names_switcher(alt["cells"][0]))
                    alts.push_back(alt);
            }
            if (alts.empty())
                continue;
            anchor["alternatives"] = alts;
        }
        kept.push_back(anchor);
    }
    anchors = kept;
    return layout;
}

} // namespace
