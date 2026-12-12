// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace helix {

class PanelWidget;

/// The widest grid, in tracks, the home layout engine builds
/// (GridLayout::kMaxTracks): the span that means "uncapped" in a definition.
inline constexpr int kWidgetMaxTracks = 64;

using WidgetFactory = std::function<std::unique_ptr<PanelWidget>(const std::string& instance_id)>;
using SubjectInitFn = std::function<void()>;

/// Grouping used to organize the Add Widget catalog.
///
/// Enumerator order is the display order in the catalog, ordered by how often
/// people reach for a group rather than alphabetically: the print you are
/// watching first, the machine housekeeping you rarely touch last.
///
/// These are deliberately coarser than the section list in
/// docs/user/guide/home-panel.md § "Available Widgets". That list is a
/// reference index you read top to bottom; this is a menu you navigate on a
/// 480px panel, where a category holding two widgets costs two taps to reach
/// two things and earns nothing.
enum class WidgetCategory {
    PrintStatus,
    Temperature,
    Filament,
    Controls,
    System,
    /// Runtime-added definitions (plugins). Last: reached for least.
    Plugins,
};

struct WidgetCategoryDef {
    WidgetCategory id;
    const char* display_name;
    const char* translation_tag; // For i18n
    const char* icon;            // Icon name from ui_icon_codepoints.h
};

/// What a widget describes: the printer, or the screen it runs on. A layout
/// published for other screens carries only printer-scoped widgets.
enum class WidgetScope { Printer, Screen };

/// One widget's registry entry. `scope` decides whether the widget describes
/// the printer or the screen it runs on.
struct PanelWidgetDef {
    const char* id;                    // Stable string for JSON config
    const char* display_name;          // For settings overlay UI
    const char* icon;                  // Icon name
    const char* description;           // Short description for settings overlay
    const char* hardware_gate_subject; // nullptr = always available
    const char* hardware_gate_hint; // Human-readable reason, e.g., "Requires AMS or MMU hardware"

    /// Catalog grouping. Deliberately has no default: it sits before the
    /// defaulted fields so every table entry must name one positionally, and a
    /// new widget cannot silently land in whichever category happens to be
    /// first.
    WidgetCategory category;

    bool default_enabled = true; // Whether enabled in fresh/default config
    int colspan = 1;             // Default grid columns spanned
    int rowspan = 1;             // Default grid rows spanned
    int min_colspan = 0;         // Minimum columns (0 = use colspan)
    int min_rowspan = 0;         // Minimum rows (0 = use rowspan)
    int max_colspan = 0;         // Maximum columns (0 = use colspan, i.e. not scalable)
    int max_rowspan = 0;         // Maximum rows (0 = use rowspan, i.e. not scalable)
    bool multi_instance = true;  // Copies may be placed, as base_id:N; false where copies would
                                 // fight over one resource or share subject names
    /// Whether this widget resolves to half a cell on the column / row axis.
    ///
    /// An axis gets half-cell resolution when half a cell of extra room shows
    /// MORE: continuous content (a chart, an aspect-fit frame, wrapping text, a
    /// scrolling strip, stacked readout rows) and a centred glyph, which scales
    /// to whatever box it is given (prestonbrown/helixscreen#1559). Leave it off
    /// for a widget authored around a fixed number of cells, where the finer
    /// drag snap costs real precision at a 34px track and buys nothing.
    ///
    /// A minimum below a whole cell on an axis additionally needs this flag on
    /// that axis AND a widget that can refuse a box it cannot draw
    /// (PanelWidget::fits_at), because a one-track span clips any layout
    /// authored around whole cells. The rule is the same for columns and rows.
    bool supports_half_col = false;
    bool supports_half_row = false;

    /// True when this widget wants the home panel's shared card background
    /// drawn behind it, fused with its neighbours'.
    ///
    /// Most home widgets paint nothing — `extends="lv_obj"` inherits
    /// StyleRole::ObjBase, which is fully transparent — and would render on the
    /// bare panel background without this. The exceptions are the few that
    /// bring their own surface: print_status and camera extend ui_card,
    /// nozzle_temps hand-rolls one, and ams nests a card in its spool view.
    /// Fusing behind those would stack two cards and show a box inside a box.
    ///
    /// printer_image and tips opt out for looks rather than duplication: the
    /// printer render is meant to float on the panel background and tips is a
    /// left accent rule, not a tile.
    ///
    /// It is declared per widget, not inferred from the span: size and whether
    /// a widget paints its own background are unrelated (a 2x1 fan_stack needs
    /// the card, a one-cell ams paints its own).
    bool merges_into_card = true;

    WidgetFactory factory = nullptr;       // nullptr = pure XML or externally managed
    SubjectInitFn init_subjects = nullptr; // Called before XML creation; must be idempotent

    /// Last so the table's positional initialisers reach it only through the
    /// two fields above it.
    WidgetScope scope = WidgetScope::Printer;

    /// Klipper object whose native support retires this widget: while the app reads it
    /// natively the widget is out of the catalog and home does not draw it, and the saved
    /// placement stays. nullptr = never retired.
    const char* hidden_when_native = nullptr;

    // Resolved accessors (0 = "use default colspan/rowspan")
    int effective_min_colspan() const {
        return min_colspan > 0 ? min_colspan : colspan;
    }
    int effective_min_rowspan() const {
        return min_rowspan > 0 ? min_rowspan : rowspan;
    }
    int effective_max_colspan() const {
        return max_colspan > 0 ? max_colspan : colspan;
    }
    int effective_max_rowspan() const {
        return max_rowspan > 0 ? max_rowspan : rowspan;
    }
    bool is_scalable() const {
        return effective_max_colspan() > effective_min_colspan() ||
               effective_max_rowspan() > effective_min_rowspan();
    }
};

/// Categories in catalog display order.
const std::vector<WidgetCategoryDef>& get_widget_categories();
/// nullptr when `id` is not one of the enumerators.
const WidgetCategoryDef* find_widget_category(WidgetCategory id);

const std::vector<PanelWidgetDef>& get_all_widget_defs();
const PanelWidgetDef* find_widget_def(std::string_view id);

/// The registry id an instance id was made from: "fan" for "fan:2" and for "fan".
std::string_view widget_type_id(std::string_view instance_id);

/// The XML component a copy builds unless its widget names another: "panel_widget_"
/// plus the type id, so every copy of "fan" builds panel_widget_fan.
std::string widget_component_name(std::string_view instance_id);

/// Number of grid tracks that make up one authored cell. Authored spans (in the
/// registry, in default_layout.json and in a saved layout) count cells; the grid
/// lays out tracks.
constexpr int kTracksPerCell = 2;

/// Track step each axis of `widget_id` may land on: 1 where its registry entry
/// allows half a cell, kTracksPerCell otherwise. An id with no registry entry
/// gets the conservative whole-cell answer. Returns {col_step, row_step}.
std::pair<int, int> widget_snap_steps(std::string_view widget_id);

/// True when `widget_id` (a `base:N` instance id included) names a registered
/// screen-scoped widget. Unknown ids, plugins among them, are not.
bool is_screen_scoped(const std::string& widget_id);
size_t widget_def_count();
void register_widget_factory(std::string_view id, WidgetFactory factory);
void register_widget_subjects(std::string_view id, SubjectInitFn init_fn);

/// A widget definition added while the app runs. Spans are in grid tracks.
struct RuntimeWidgetDef {
    std::string id;
    std::string display_name;
    std::string icon;
    std::string description;
    /// Klipper object whose native support retires this widget; empty = never.
    std::string hidden_when_native;
    int colspan = 2, rowspan = 2, max_colspan = 0, max_rowspan = 0;
    bool supports_half_col = false, supports_half_row = false;
    WidgetFactory factory;
};

/// Adds, or replaces, a Plugins-category definition whose strings the registry
/// owns. False when `def.id` is a built-in widget. A definition pointer from
/// find_widget_def() or get_all_widget_defs() is valid until the next register
/// or unregister call.
bool register_runtime_widget_def(RuntimeWidgetDef def);
/// Deactivates a runtime definition. The id's storage is kept so pointers
/// handed to LVGL user_data stay readable until the rows using them rebuild.
void unregister_runtime_widget_def(std::string_view id);
/// Bumped by every register/unregister of a runtime definition. A reload that
/// re-registers the same ids leaves every id list unchanged while the
/// factories now build widgets bound to a different owner, so caches keyed on
/// the id list alone (home's page cache) must also compare this.
uint64_t runtime_widget_generation();
// Internal — called once from PanelWidgetManager::init_widget_subjects().
// Do not call directly; widget factories require runtime context (singletons, shared resources).
void init_widget_registrations();

} // namespace helix
