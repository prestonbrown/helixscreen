// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "panel_widget_config.h"

#include "config.h"
#include "core/breakpoint.h"
#include "core/data_root_resolver.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "core/timer_guard.h"
#include "default_layout_resolver.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix_features.h"
#include "helix_fs.h"
#include "helix_psram_attr.h"
#include "home_layout_share.h"
#include "json_utils.h"
#include "layout_manager.h"
#include "layout_port.h"
#include "panel_widget_registry.h"
#include "runtime_config.h"

#include <hv/json.hpp>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>

namespace helix {

namespace {

/// The config version from which a panel layout that places widgets also names
/// the system its coordinates count in — `grid` for tracks, `layout_units` for
/// pre-v22 cells. No layout below it carries either key, so the absence of both
/// says nothing there.
constexpr int kCoordinateSystemNamedFrom = 24;

} // namespace

bool PanelWidgetConfig::has_uninterpretable_coordinates(const nlohmann::json& panel_node,
                                                        int config_version) {
    if (config_version < kCoordinateSystemNamedFrom || !panel_node.is_object()) {
        return false;
    }
    auto* pages = helix::json_util::find_array(panel_node, "pages");
    if (pages == nullptr) {
        return false;
    }
    // A `default` block (or its older spelling, "anchors": "pending") names the
    // defaults builder's own placement, saved before a grid was measured and
    // re-anchored once one is.
    if (!helix::json_util::safe_string(panel_node, "grid").empty() ||
        !helix::json_util::safe_string(panel_node, "layout_units").empty() ||
        helix::json_util::safe_string(panel_node, "anchors") == "pending") {
        return false;
    }
    if (const json* block = helix::json_util::find_member(panel_node, "default");
        block && block->is_object()) {
        return false;
    }
    for (const auto& page : *pages) {
        if (const json* block = helix::json_util::find_member(page, "default");
            block && block->is_object()) {
            return false;
        }
    }

    // Only a placed widget carries a number whose units matter, so a layout
    // that places nothing is not this shape whatever its keys say — rebuilding
    // it would throw away deliberate hides to fix a coordinate that is not
    // there. Placed means what has_grid_position() means, read off the node
    // before any of it is parsed into entries.
    for (const auto& page : *pages) {
        if (!page.is_object()) {
            continue;
        }
        auto* widgets = helix::json_util::find_array(page, "widgets");
        if (widgets == nullptr) {
            continue;
        }
        for (const auto& entry : *widgets) {
            if (entry.is_object() && helix::json_util::safe_int(entry, "col", -1) >= 0 &&
                helix::json_util::safe_int(entry, "row", -1) >= 0) {
                return true;
            }
        }
    }
    return false;
}

PanelWidgetConfig::PanelWidgetConfig(const std::string& panel_id, Config& config)
    : panel_id_(panel_id), config_(config) {}

std::vector<PanelWidgetEntry> PanelWidgetConfig::parse_widget_array(const nlohmann::json& arr,
                                                                    bool append_registry_defaults,
                                                                    nlohmann::json* retained) {
    std::vector<PanelWidgetEntry> result;
    std::set<std::string> seen_ids;

    for (const auto& item : arr) {
        const nlohmann::json* id_field = helix::json_util::find_member(item, "id");
        const nlohmann::json* enabled_field = helix::json_util::find_member(item, "enabled");
        if (!id_field || !enabled_field) {
            continue;
        }

        // Validate field types before extraction
        if (!id_field->is_string() || !enabled_field->is_boolean()) {
            spdlog::debug(
                "[PanelWidgetConfig] Skipping malformed widget entry (wrong field types)");
            continue;
        }

        std::string id = id_field->get<std::string>();

        // Migration: favorite_macro_N -> favorite_macro:N
        {
            static const std::string prefix = "favorite_macro_";
            if (id.size() > prefix.size() && id.substr(0, prefix.size()) == prefix) {
                auto suffix = id.substr(prefix.size());
                bool all_digits =
                    !suffix.empty() && std::all_of(suffix.begin(), suffix.end(),
                                                   [](char c) { return c >= '0' && c <= '9'; });
                if (all_digits) {
                    std::string new_id = "favorite_macro:" + suffix;
                    spdlog::info("[PanelWidgetConfig] Migrating '{}' -> '{}'", id, new_id);
                    id = new_id;
                }
            }
        }

        // Migration: spoolman -> active_spool (widget shows any active material, not just Spoolman)
        if (id == "spoolman") {
            spdlog::info("[PanelWidgetConfig] Migrating 'spoolman' -> 'active_spool'");
            id = "active_spool";
        }

        bool enabled = enabled_field->get<bool>();

        // Skip duplicates
        if (seen_ids.count(id) > 0) {
            spdlog::debug("[PanelWidgetConfig] Skipping duplicate widget ID: {}", id);
            continue;
        }

        // An id with no definition is either kept verbatim (a plugin widget
        // while its plugin is absent, so the placement returns when it does)
        // or dropped, when no destination was given. Recording the id here
        // also collapses a duplicate unknown entry to its first copy.
        seen_ids.insert(id);
        if (find_widget_def(id) == nullptr) {
            if (retained) {
                retained->push_back(item);
                spdlog::debug("[PanelWidgetConfig] Keeping unknown widget ID: {}", id);
            } else {
                spdlog::debug("[PanelWidgetConfig] Dropping unknown widget ID: {}", id);
            }
            continue;
        }

        // Load optional per-widget config. Default to {} rather than the
        // default-constructed JSON null so downstream set_config() implementations
        // can use .value("key", default) without guarding against null. Layouts
        // written before a widget gained config fields omit "config" entirely, and
        // a JSON null there crashes the widget on lookup (json::type_error::306).
        nlohmann::json widget_config = nlohmann::json::object();
        if (const nlohmann::json* config = helix::json_util::find_object(item, "config")) {
            widget_config = *config;
        }

        // Load grid placement coordinates (default to -1 = auto-place).
        // A missing span takes the registry default, not 1: an entry written
        // before the grid moved to half-cell tracks carries no spans at all,
        // and one track is a quarter of the area the widget expects.
        const auto* span_def = find_widget_def(id);
        int col = -1;
        int row_val = -1;
        int colspan = span_def ? span_def->colspan : 1;
        int rowspan = span_def ? span_def->rowspan : 1;
        col = helix::json_util::read_integer_field(item, "col").value_or(col);
        row_val = helix::json_util::read_integer_field(item, "row").value_or(row_val);
        colspan = helix::json_util::read_integer_field(item, "colspan").value_or(colspan);
        rowspan = helix::json_util::read_integer_field(item, "rowspan").value_or(rowspan);

        result.push_back({id, enabled, widget_config, col, row_val, colspan, rowspan});
    }

    // Append any new widgets from registry that are not in saved config
    // (only for primary/main page — secondary pages are user-curated)
    if (append_registry_defaults) {
        for (const auto& def : get_all_widget_defs()) {
            if (seen_ids.count(def.id) == 0) {
                spdlog::debug("[PanelWidgetConfig] Appending new widget: {} (default_enabled={})",
                              def.id, def.default_enabled);
                result.push_back(
                    {def.id, def.default_enabled, {}, -1, -1, def.colspan, def.rowspan});
            }
        }
    }

    return result;
}

void PanelWidgetConfig::load() {
    if (loaded_) {
        return;
    }
    if (!saved_layout_known_) {
        const json node = config_.get<json>(config_.df() + "panel_widgets/" + panel_id_, json());
        const json legacy =
            panel_id_ == "home" ? config_.get<json>("/home_widgets", json()) : json();
        had_saved_layout_ = ((node.is_array() || node.is_object()) && !node.empty()) ||
                            (legacy.is_array() && !legacy.empty());
        saved_layout_known_ = true;
    }
    pages_.clear();
    main_page_index_ = 0;
    next_page_id_ = 1;
    grid_signature_.clear();
    parked_grids_ = json::object();
    legacy_units_ = false;
    legacy_rows_ = 0;

    // Crash-loop safe mode: the saved layout may be what crashes, so this run
    // shows the shipped defaults and write_to() leaves the saved node alone.
    if (get_runtime_config()->crash_loop_safe_mode) {
        PageConfig page;
        page.id = "main";
        page.widgets = build_defaults();
        pages_.push_back(std::move(page));
        stamp_default(0, "");
        loaded_ = true;
        return;
    }

    // Per-panel path: /printers/{active}/panel_widgets/<panel_id>
    std::string panel_path = config_.df() + "panel_widgets/" + panel_id_;
    auto saved = config_.get<json>(panel_path, json());

    // Migration: move legacy "home_widgets" to "panel_widgets.home"
    if (panel_id_ == "home" && (saved.is_null() || (!saved.is_array() && !saved.is_object()))) {
        auto legacy = config_.get<json>("/home_widgets", json());
        if (legacy.is_array() && !legacy.empty()) {
            spdlog::info("[PanelWidgetConfig] Migrating legacy home_widgets to panel_widgets.home");
            config_.set<json>(panel_path, legacy);
            config_.get_json("").erase("home_widgets");
            config_.save();
            saved = legacy;
        }
    }

    // A layout that places widgets but names no system for the coordinates is
    // dropped rather than read. Adopting it would hand switch_to_grid() numbers
    // that are not tracks and get them stamped as this grid's arrangement, so
    // the dashboard comes back rearranged with nothing left to restore it from.
    // Falling through to the fresh-install path below reseats the panel from
    // its preset, or from the shipped defaults: a dashboard that visibly
    // returns to defaults is diagnosable, one that comes back subtly wrong is
    // not.
    const int config_version = config_.get<int>("/config_version", 0);
    if (has_uninterpretable_coordinates(saved, config_version)) {
        spdlog::info("[PanelWidgetConfig] '{}': the saved layout places widgets but names no "
                     "coordinate system (config_version {}, no 'grid', no 'layout_units', {} "
                     "page(s)), so its coordinates cannot be read — rebuilding the panel from "
                     "defaults",
                     panel_id_, config_version, saved["pages"].size());
        saved = json();
    }

    // Format detection: object with "pages" key = new multi-page format
    if (const json* saved_pages = helix::json_util::find_array(saved, "pages")) {
        // New multi-page format.
        //
        // settings.json is hand-editable, so every read here goes through the
        // safe_* helpers: .value() throws type_error.302 on a key that is
        // PRESENT with a null value (missing keys are fine), and one such key
        // would abort the whole panel load instead of costing one field.
        main_page_index_ =
            static_cast<size_t>(helix::json_util::safe_int(saved, "main_page_index"));
        next_page_id_ = helix::json_util::safe_int(saved, "next_page_id");

        // Two independent tags, each naming work that config load cannot do
        // because no grid has been measured yet. They never coexist on one
        // layout — a pre-v22 layout is not a freshly-defaulted one — but both
        // are read here so whichever is present survives to populate.
        //
        // Which grid `pages` counts against, and the arrangements parked for
        // other grids. Absent on every layout written before per-grid storage,
        // which reads as "not stamped yet" and is handled by switch_to_grid().
        grid_signature_ = helix::json_util::safe_string(saved, "grid");
        if (auto* p = helix::json_util::find_object(saved, "parked_grids")) {
            parked_grids_ = *p;
        }

        // Pre-v22 coordinates, tagged by the migration for PanelWidgetManager to
        // port once a measured grid exists. Compared against the one value the
        // migration writes, so a hand-edit of anything else reads as "already
        // ported" and leaves the layout alone rather than porting it twice.
        legacy_units_ = helix::json_util::safe_string(saved, "layout_units") == "cells_v21";
        legacy_rows_ = helix::json_util::safe_int(saved, "legacy_rows");

        size_t page_idx = 0;
        for (const auto& page_json : *saved_pages) {
            // Degrade per-page, not per-dashboard. `"pages": ["main"]` — an
            // easy hand-edit slip — makes page_json a string, and .value() on a
            // non-object throws type_error.306.
            if (!page_json.is_object()) {
                spdlog::warn("[PanelWidgetConfig] Skipping non-object page entry at index {}",
                             page_idx);
                ++page_idx;
                continue;
            }
            PageConfig page;
            page.id = helix::json_util::safe_string(page_json, "id");
            if (const json* widgets = helix::json_util::find_array(page_json, "widgets")) {
                // Only append registry defaults for the first page (main/default
                // page). Keyed off pages_ rather than page_idx so a skipped
                // leading entry doesn't cost the first real page its defaults.
                bool append_defaults = pages_.empty();
                page.widgets = parse_widget_array(*widgets, append_defaults, &page.retained);
            }
            pages_.push_back(std::move(page));
            ++page_idx;
        }

        // The defaults builder's own pages, possibly still waiting for a
        // measured grid. A page without a record, which is every layout that
        // predates them, reads as "already placed" and is left alone.
        read_default_records(saved);

        // Default next_page_id to pages_.size() if missing/zero
        if (next_page_id_ <= 0) {
            next_page_id_ = static_cast<int>(pages_.size());
        }

        if (main_page_index_ >= pages_.size()) {
            main_page_index_ = 0;
        }

        // Ensure at least one page
        const bool defaulted = pages_.empty();
        if (defaulted) {
            PageConfig page;
            page.id = "main";
            page.widgets = build_defaults();
            pages_.push_back(std::move(page));
        }

        const bool migrated = panel_id_ == "home" && migrate_stuck_ams_filament_swap();
        if (defaulted) {
            stamp_default(0, "");
        }
        if (defaulted || migrated) {
            save();
        }

        loaded_ = true;
        return;
    }

    // Legacy format: flat JSON array or null/missing
    if (saved.is_array()) {
        auto entries = parse_widget_array(saved);
        bool defaulted = false;

        if (entries.empty()) {
            entries = build_defaults();
            defaulted = true;
        } else {
            // If no entries have grid positions, this is a pre-grid config — reset to defaults.
            bool has_any_grid =
                std::any_of(entries.begin(), entries.end(),
                            [](const PanelWidgetEntry& e) { return e.has_grid_position(); });
            if (!has_any_grid) {
                spdlog::info("[PanelWidgetConfig] Pre-grid config detected, resetting to default "
                             "grid for '{}'",
                             panel_id_);
                entries = build_defaults();
                defaulted = true;
            }
        }

        // Wrap in a single page
        PageConfig page;
        page.id = "main";
        page.widgets = std::move(entries);
        pages_.push_back(std::move(page));
        next_page_id_ = 1;

        if (panel_id_ == "home") {
            migrate_stuck_ams_filament_swap();
        }
        if (defaulted) {
            // Left pending and unsaved: the old array stays on disk until the
            // READY resolve writes the default that replaces it.
            stamp_default(0, "");
        } else {
            // Migrate to new format on disk
            save();
        }
        loaded_ = true;
        return;
    }

    // No saved config: breakpoint-driven defaults, with the preset's seed
    // overlay applied when it ships one.
    PageConfig page;
    page.id = "main";
    page.widgets = build_defaults();
    pages_.push_back(std::move(page));
    next_page_id_ = 1;
    // Left pending and unsaved: the first READY populate resolves it from the
    // printer's own capabilities and writes it then.
    stamp_default(0, "");
    loaded_ = true;
}

/// True when @p entry is exactly what parse_widget_array() appends for a
/// registry widget the saved page does not mention: off by default, unplaced,
/// unconfigured, at the registry spans. Only the disabled kind qualifies: an
/// enabled unplaced entry's position in the list is its auto-placement order.
static bool is_appended_registry_default(const PanelWidgetEntry& entry) {
    const auto* def = find_widget_def(entry.id);
    return def != nullptr && def->id == entry.id && !def->default_enabled && !entry.enabled &&
           entry.col < 0 && entry.row < 0 && entry.config.empty() &&
           entry.colspan == def->colspan && entry.rowspan == def->rowspan;
}

nlohmann::json PanelWidgetConfig::serialize_page(size_t page_index) const {
    const PageConfig& page = pages_[page_index];
    json_util::ObjectBuilder page_obj;
    page_obj.add("id", page.id);

    // The first page is read back with the registry defaults appended, so
    // writing those defaults out would cost every printer's settings.json
    // a copy of the registry: about 2.4 KB, on a K-Touch whose whole
    // settings partition is 128 KB.
    const bool registry_appended_on_read = page_index == 0;
    json widgets_array = json::array();
    for (const auto& entry : page.widgets) {
        if (registry_appended_on_read && is_appended_registry_default(entry)) {
            continue;
        }
        json_util::ObjectBuilder item;
        item.add("id", entry.id).add("enabled", entry.enabled);
        if (!entry.config.empty()) {
            item.add("config", entry.config);
        }
        // Always write grid coordinates so auto-placed positions survive reload
        item.add("col", entry.col)
            .add("row", entry.row)
            .add("colspan", entry.colspan)
            .add("rowspan", entry.rowspan);
        widgets_array.push_back(item.build());
    }
    // The saved entries no definition vouches for ride after the known
    // ones, verbatim, so the layout keeps them until the definition returns.
    for (const auto& item : page.retained) {
        widgets_array.push_back(item);
    }
    page_obj.add("widgets", std::move(widgets_array));
    // Inside the page so a parked grid carries the record its own arrangement
    // was stamped with, and each page follows its own table or template.
    if (page.dflt.present) {
        json_util::ObjectBuilder block;
        if (!page.dflt.template_name.empty()) {
            block.add("template", page.dflt.template_name);
        }
        block.add("signature", page.dflt.signature).add("hash", page.dflt.hash);
        page_obj.add("default", block.build());
    }
    return page_obj.build();
}

nlohmann::json PanelWidgetConfig::serialize_pages() const {
    json pages_json = json::array();
    for (size_t i = 0; i < pages_.size(); ++i) {
        pages_json.push_back(serialize_page(i));
    }

    json_util::ObjectBuilder out;
    out.add("pages", std::move(pages_json));
    out.add("main_page_index", static_cast<std::int64_t>(main_page_index_));
    out.add("next_page_id", next_page_id_);
    return out.build();
}

std::string PanelWidgetConfig::page_hash(size_t page_index) const {
    json payload = json::object();
    payload["pages"] = json::array({serialize_page(page_index)});
    return helix::layout::arrangement_hash(payload);
}

void PanelWidgetConfig::stamp_default(size_t page_index, std::string signature) {
    PageDefault& d = pages_[page_index].dflt;
    d.present = true;
    d.provisional.clear();
    d.signature = std::move(signature);
    d.hash = page_hash(page_index);
}

namespace {

/// A page's `default` record as saved, or an absent one.
PageDefault read_page_record(const json& page_json) {
    PageDefault d;
    if (const json* block = helix::json_util::find_member(page_json, "default");
        block && block->is_object()) {
        d.present = true;
        d.template_name = helix::json_util::safe_string(*block, "template");
        d.signature = helix::json_util::safe_string(*block, "signature");
        d.hash = helix::json_util::safe_string(*block, "hash");
    }
    return d;
}

} // namespace

void PanelWidgetConfig::read_default_records(const nlohmann::json& node) {
    size_t k = 0;
    if (const json* pages = helix::json_util::find_array(node, "pages")) {
        for (const auto& page_json : *pages) {
            if (!page_json.is_object()) {
                continue;
            }
            if (k < pages_.size()) {
                pages_[k].dflt = read_page_record(page_json);
            }
            ++k;
        }
    }
    if (pages_.empty() || pages_[0].dflt.present) {
        return;
    }
    // The panel-level block a layout carried before pages had records of their
    // own. It hashed every page and the page count, so it still describes the
    // layout only if that hash matches; then it is page 0's.
    if (const json* block = helix::json_util::find_member(node, "default");
        block && block->is_object()) {
        const std::string signature = helix::json_util::safe_string(*block, "signature");
        const std::string hash = helix::json_util::safe_string(*block, "hash");
        if (hash.empty()) {
            if (signature.empty()) {
                pages_[0].dflt.present = true;
            }
        } else if (hash == helix::layout::arrangement_hash(node)) {
            stamp_default(0, signature);
        }
        return;
    }
    // The older spelling of a block still waiting for a measured grid.
    if (helix::json_util::safe_string(node, "anchors") == "pending") {
        pages_[0].dflt.present = true;
    }
}

bool PanelWidgetConfig::page_is_unedited(size_t page_index) const {
    if (page_index >= pages_.size() || !pages_[page_index].dflt.present) {
        return false;
    }
    const PageDefault& d = pages_[page_index].dflt;
    if (d.hash.empty()) {
        return d.signature.empty();
    }
    return d.hash == page_hash(page_index);
}

bool PanelWidgetConfig::is_unedited_default() const {
    if (pages_.empty()) {
        return false;
    }
    for (size_t i = 0; i < pages_.size(); ++i) {
        if (!page_is_unedited(i)) {
            return false;
        }
    }
    return true;
}

bool PanelWidgetConfig::has_pending_anchors() const {
    for (size_t i = 0; i < pages_.size(); ++i) {
        if (page_is_pending(i)) {
            return true;
        }
    }
    return false;
}

bool PanelWidgetConfig::page_is_pending(size_t page_index) const {
    return page_is_unedited(page_index) && pages_[page_index].dflt.signature.empty();
}

std::string PanelWidgetConfig::page_template(size_t page_index) const {
    if (page_index >= pages_.size() || !pages_[page_index].dflt.present) {
        return {};
    }
    return pages_[page_index].dflt.template_name;
}

void PanelWidgetConfig::restamp_default_hash() {
    for (size_t i = 0; i < pages_.size(); ++i) {
        restamp_default_hash(i);
    }
}

void PanelWidgetConfig::restamp_default_hash(size_t page_index) {
    if (page_index < pages_.size() && pages_[page_index].dflt.present) {
        pages_[page_index].dflt.hash = page_hash(page_index);
    }
}

std::string PanelWidgetConfig::default_signature() const {
    return pages_.empty() || !pages_[0].dflt.present ? std::string{} : pages_[0].dflt.signature;
}

void PanelWidgetConfig::mark_dirty() {
    flush_pending_save();
    loaded_ = false;
}

void PanelWidgetConfig::mark_printer_changed() {
    mark_dirty();
    saved_layout_known_ = false;
}

void PanelWidgetConfig::DeferredSave::cancel() {
    helix::ui::lv_timer_cancel_safe(timer);
    timer = nullptr;
    path.clear();
}

PanelWidgetConfig::DeferredSave::~DeferredSave() {
    cancel();
}

void PanelWidgetConfig::save_soon() {
    if (!deferred_save_.timer) {
        deferred_save_.path = config_.df() + "panel_widgets/" + panel_id_;
        deferred_save_.timer = lv_timer_create(
            [](lv_timer_t* t) {
                auto* self = static_cast<PanelWidgetConfig*>(lv_timer_get_user_data(t));
                // One-shot: the runner retires it.
                self->deferred_save_.timer = nullptr;
                const std::string path = std::move(self->deferred_save_.path);
                self->deferred_save_.path.clear();
                self->write_to(path);
            },
            kSaveSettleMs, this);
        lv_timer_set_repeat_count(deferred_save_.timer, 1);
        return;
    }
    lv_timer_reset(deferred_save_.timer);
}

void PanelWidgetConfig::flush_pending_save() {
    if (!deferred_save_.timer) {
        return;
    }
    const std::string path = deferred_save_.path;
    deferred_save_.cancel();
    write_to(path);
}

namespace {

std::function<void(const PanelWidgetConfig&)>& save_listener() {
    static HELIX_PSRAM_BSS std::function<void(const PanelWidgetConfig&)> listener;
    return listener;
}

} // namespace

void PanelWidgetConfig::set_save_listener(std::function<void(const PanelWidgetConfig&)> fn) {
    save_listener() = std::move(fn);
}

void PanelWidgetConfig::save() {
    deferred_save_.cancel();
    write_to(config_.df() + "panel_widgets/" + panel_id_);
}

void PanelWidgetConfig::write_to(const std::string& panel_path) {
    if (get_runtime_config()->crash_loop_safe_mode) {
        return;
    }
    // This node also carries layout state written by builds newer than this
    // one, which arrives whenever an update channel is rolled back. Those keys
    // are unreadable here but must survive the trip, so the node is edited
    // rather than replaced (prestonbrown/helixscreen#1460). A first save, or a
    // legacy array left by an older format, starts from an empty object.
    json root = config_.get<json>(panel_path, json());
    if (!root.is_object()) {
        root = json::object();
    }

    // Every key below is rewritten from member state, and the conditional ones
    // are cleared first: a key this build owns must not outlive the state that
    // asked for it just because an earlier save wrote it.
    for (const char* owned :
         {"anchors", "default", "layout_units", "legacy_rows", "grid", "parked_grids"}) {
        root.erase(owned);
    }
    // Named, not iterated straight off the call: items() is a proxy that does
    // not keep the document it walks alive.
    json owned_keys = serialize_pages();
    for (auto& [key, value] : owned_keys.items()) {
        root[key] = std::move(value);
    }

    // Survives a save that happens before the port has run — the placement
    // engine writes back auto-placed positions on every populate, so dropping
    // the tag here would silently re-read cell coordinates as tracks.
    if (legacy_units_) {
        root["layout_units"] = "cells_v21";
        root["legacy_rows"] = legacy_rows_;
    }
    // The grid these coordinates count against, and the arrangements belonging
    // to grids that are not active. Both omitted while empty so a single-grid
    // config — every printer — is byte-identical to what it wrote before.
    if (!grid_signature_.empty()) {
        root["grid"] = grid_signature_;
    }
    if (!parked_grids_.empty()) {
        root["parked_grids"] = parked_grids_;
    }

    config_.set<json>(panel_path, root);
    if (!config_.save()) {
        return;
    }
    // A held save can land after the active printer changed; that layout is
    // not the one the connected printer shows.
    if (save_listener() && panel_path == config_.df() + "panel_widgets/" + panel_id_) {
        save_listener()(*this);
    }
}

void PanelWidgetConfig::clear_legacy_units() {
    if (!legacy_units_) {
        return;
    }
    legacy_units_ = false;
    legacy_rows_ = 0;
    save();
}

void PanelWidgetConfig::reorder(size_t from_index, size_t to_index) {
    auto& e = pages_[0].widgets;
    if (from_index >= e.size() || to_index >= e.size()) {
        return;
    }
    if (from_index == to_index) {
        return;
    }

    // Extract element, then insert at new position
    auto entry = std::move(e[from_index]);
    e.erase(e.begin() + static_cast<ptrdiff_t>(from_index));
    e.insert(e.begin() + static_cast<ptrdiff_t>(to_index), std::move(entry));
}

void PanelWidgetConfig::set_enabled(size_t index, bool enabled) {
    auto& e = pages_[0].widgets;
    if (index >= e.size()) {
        return;
    }
    e[index].enabled = enabled;
}

bool PanelWidgetConfig::set_enabled_by_id(const std::string& id, bool enabled) {
    for (auto& page : pages_) {
        auto it = std::find_if(page.widgets.begin(), page.widgets.end(),
                               [&id](const PanelWidgetEntry& e) { return e.id == id; });
        if (it != page.widgets.end()) {
            it->enabled = enabled;
            return true;
        }
    }
    return false;
}

void PanelWidgetConfig::reset_to_defaults() {
    // Reset page 0 to defaults, remove all other pages
    pages_.resize(1);
    pages_[0].id = "main";
    pages_[0].widgets = build_defaults();
    main_page_index_ = 0;
    next_page_id_ = 1;
    pages_[0].dflt = PageDefault{};
    stamp_default(0, "");
    had_saved_layout_ = true;
}

std::string PanelWidgetConfig::mint_instance_id(const std::string& base_id) {
    int max_n = 0;
    std::string prefix = base_id + ":";

    // Scan ALL pages for existing instance IDs
    for (const auto& page : pages_) {
        for (const auto& entry : page.widgets) {
            if (entry.id.size() > prefix.size() && entry.id.substr(0, prefix.size()) == prefix) {
                auto suffix = entry.id.substr(prefix.size());
                const auto n = helix::text_io::parse_leading<int>(suffix);
                if (n && *n > max_n)
                    max_n = *n;
            }
        }
    }
    return base_id + ":" + std::to_string(max_n + 1);
}

std::string PanelWidgetConfig::next_placeable_id(const std::string& base_id) {
    return is_placed(base_id) ? mint_instance_id(base_id) : base_id;
}

void PanelWidgetConfig::delete_entry(const std::string& id) {
    // Search all pages, remove first match
    for (auto& page : pages_) {
        auto it = std::find_if(page.widgets.begin(), page.widgets.end(),
                               [&id](const PanelWidgetEntry& e) { return e.id == id; });
        if (it != page.widgets.end()) {
            page.widgets.erase(it);
            return;
        }
    }
}

void PanelWidgetConfig::remove_from_page(size_t page_index, size_t index) {
    auto& widgets = pages_[page_index].widgets;
    if (widgets[index].id.find(':') != std::string::npos) {
        widgets.erase(widgets.begin() + static_cast<std::ptrdiff_t>(index));
    } else {
        widgets[index].disable_and_unplace();
    }
}

bool PanelWidgetConfig::restore_entry(size_t page_index, size_t index, PanelWidgetEntry entry) {
    if (page_index >= pages_.size() || is_placed(entry.id)) {
        return false;
    }
    auto& landing = pages_[page_index].widgets;
    landing.erase(std::remove_if(landing.begin(), landing.end(),
                                 [&entry](const PanelWidgetEntry& e) { return e.id == entry.id; }),
                  landing.end());
    const size_t at = std::min(index, landing.size());
    landing.insert(landing.begin() + static_cast<std::ptrdiff_t>(at), std::move(entry));
    return true;
}

bool PanelWidgetConfig::is_enabled(const std::string& id) const {
    for (const auto& page : pages_) {
        auto it = std::find_if(page.widgets.begin(), page.widgets.end(),
                               [&id](const PanelWidgetEntry& e) { return e.id == id; });
        if (it != page.widgets.end()) {
            return it->enabled;
        }
    }
    return false;
}

bool PanelWidgetConfig::is_placed(const std::string& id) const {
    // Every page, not the first match: a default-enabled widget placed on a
    // secondary page is also re-appended, unplaced, to the main page on load.
    for (const auto& page : pages_) {
        if (std::any_of(page.widgets.begin(), page.widgets.end(),
                        [&id](const PanelWidgetEntry& e) { return e.id == id && e.is_placed(); })) {
            return true;
        }
    }
    return false;
}

bool PanelWidgetConfig::is_any_copy_placed(std::string_view type_id) const {
    for (const auto& page : pages_) {
        if (std::any_of(page.widgets.begin(), page.widgets.end(),
                        [type_id](const PanelWidgetEntry& e) {
                            return e.is_placed() && widget_type_id(e.id) == type_id;
                        })) {
            return true;
        }
    }
    return false;
}

bool PanelWidgetConfig::page_is_populated(size_t page_index) const {
    const auto& entries = page_entries(page_index);
    return std::any_of(entries.begin(), entries.end(),
                       [](const PanelWidgetEntry& e) { return e.is_placed(); });
}

int PanelWidgetConfig::place_entry(std::string id, size_t page_index, int col, int row, int colspan,
                                   int rowspan) {
    if (page_index >= pages_.size()) {
        spdlog::warn("[PanelWidgetConfig] Cannot place '{}' on page {}: {} pages exist", id,
                     page_index, pages_.size());
        return -1;
    }

    // The first entry named id on the landing page is kept; every other one is
    // erased and offers its config. On the landing page the erased entries all
    // come after the kept one, so its index stays valid.
    int kept = -1;
    nlohmann::json carried = nlohmann::json::object();
    for (size_t p = 0; p < pages_.size(); ++p) {
        auto& widgets = pages_[p].widgets;
        size_t i = 0;
        while (i < widgets.size()) {
            if (widgets[i].id != id) {
                ++i;
                continue;
            }
            if (p == page_index && kept < 0) {
                kept = static_cast<int>(i);
                ++i;
                continue;
            }
            if (carried.empty() && !widgets[i].config.empty()) {
                carried = widgets[i].config;
            }
            spdlog::debug("[PanelWidgetConfig] Removing '{}' from page {}: placed on page {}", id,
                          p, page_index);
            widgets.erase(widgets.begin() + static_cast<ptrdiff_t>(i));
        }
    }

    auto& landing = pages_[page_index].widgets;
    if (kept < 0) {
        landing.push_back({std::move(id), true, std::move(carried), col, row, colspan, rowspan});
        return static_cast<int>(landing.size() - 1);
    }
    auto& entry = landing[static_cast<size_t>(kept)];
    entry.enabled = true;
    entry.col = col;
    entry.row = row;
    entry.colspan = colspan;
    entry.rowspan = rowspan;
    if (entry.config.empty() && !carried.empty()) {
        entry.config = std::move(carried);
    }
    return kept;
}

nlohmann::json PanelWidgetConfig::get_widget_config(const std::string& id) const {
    for (const auto& page : pages_) {
        auto it = std::find_if(page.widgets.begin(), page.widgets.end(),
                               [&id](const PanelWidgetEntry& e) { return e.id == id; });
        if (it != page.widgets.end() && !it->config.empty()) {
            return it->config;
        }
    }
    return nlohmann::json::object();
}

void PanelWidgetConfig::set_widget_config(const std::string& id, const nlohmann::json& config) {
    for (auto& page : pages_) {
        auto it = std::find_if(page.widgets.begin(), page.widgets.end(),
                               [&id](const PanelWidgetEntry& e) { return e.id == id; });
        if (it != page.widgets.end()) {
            it->config = config;
            save();
            return;
        }
    }
    spdlog::debug("[PanelWidgetConfig] set_widget_config: widget '{}' not found", id);
}

int PanelWidgetConfig::add_page(const std::string& name, int position) {
    if (!can_add_page()) {
        spdlog::warn("[PanelWidgetConfig] Cannot add page: at maximum ({} pages)", kMaxPages);
        return -1;
    }

    PageConfig page;
    page.id = name.empty() ? generate_page_id() : name;
    if (position < 0) {
        position = static_cast<int>(pages_.size());
    }
    position = std::min(position, static_cast<int>(pages_.size()));
    const size_t at = static_cast<size_t>(position);
    pages_.insert(pages_.begin() + static_cast<int64_t>(at), std::move(page));
    // A page landing at or before the main page shifts it one later, so the
    // main page keeps its place in the numbering.
    if (main_page_index_ >= at) {
        ++main_page_index_;
    }
    return position;
}

bool PanelWidgetConfig::remove_page(size_t page_index) {
    // A refusal is an expected answer: callers may offer any page that emptied.
    if (pages_.size() <= 1) {
        spdlog::debug("[PanelWidgetConfig] Not removing the last page");
        return false;
    }
    if (page_index >= pages_.size()) {
        return false;
    }
    if (page_index == main_page_index_) {
        spdlog::debug("[PanelWidgetConfig] Not removing the main page (index {})", page_index);
        return false;
    }

    // A removed page's undefined-widget entries move to the main page rather
    // than dying with it: the plugin they wait for is absent either way, and
    // the main page is the one that survives every removal.
    json retained = std::move(pages_[page_index].retained);
    pages_.erase(pages_.begin() + static_cast<ptrdiff_t>(page_index));

    if (main_page_index_ > page_index) {
        --main_page_index_;
    }

    for (const auto& item : retained) {
        pages_[main_page_index_].retained.push_back(item);
    }

    return true;
}

std::string PanelWidgetConfig::generate_page_id() {
    return "page_" + std::to_string(next_page_id_++);
}

const char* choose_breakpoint_key(const nlohmann::json& by_bp, UiBreakpoint breakpoint) {
    for (const char* tier : layout::breakpoint_fallback_chain(breakpoint)) {
        if (!tier) {
            break;
        }
        if (by_bp.contains(tier)) {
            return tier;
        }
    }
    return nullptr;
}

namespace {

/// One axis of a "<cols>x<rows>" signature, or 0 when it does not parse.
int parse_grid_axis(const std::string& signature, bool want_cols) {
    const auto x = signature.find('x');
    if (x == std::string::npos) {
        return 0;
    }
    const std::string part = want_cols ? signature.substr(0, x) : signature.substr(x + 1);
    if (part.empty() || part.find_first_not_of("0123456789") != std::string::npos) {
        return 0;
    }
    return std::atoi(part.c_str());
}

/// Whether an anchor's rectangle lies wholly inside a track grid.
bool anchor_fits_grid(int col, int row, int colspan, int rowspan, int cols, int rows) {
    return col >= 0 && row >= 0 && colspan >= 1 && rowspan >= 1 && col + colspan <= cols &&
           row + rowspan <= rows;
}

} // namespace

namespace {

/// A parsed runtime-editable JSON file, reused until the file's path, mtime or
/// size changes.
struct ParsedFileCache {
    std::string path;
    std::int64_t mtime_ns = -1;
    std::int64_t size = -1;
    std::shared_ptr<const nlohmann::json> parsed;
    int reads = 0;
};

ParsedFileCache& default_table_cache() {
    static ParsedFileCache cache;
    return cache;
}

ParsedFileCache& preset_overlay_cache() {
    static ParsedFileCache cache;
    return cache;
}

/// One slot per template name: a layout's pages may follow different templates,
/// and each populate resolves them all.
std::map<std::string, ParsedFileCache>& template_overlay_caches() {
    static std::map<std::string, ParsedFileCache> caches;
    return caches;
}

int& template_overlay_read_count() {
    static int reads = 0;
    return reads;
}

/// The default table's own arrangement: picking it stores no template name.
constexpr const char* kBalancedTemplate = "balanced";
/// The dense template, offered from this breakpoint up.
constexpr const char* kProTemplate = "pro";
constexpr UiBreakpoint kProMinBreakpoint = UiBreakpoint::Medium;

/// @p name as a page record stores it: the default table's own name is empty.
std::string stored_template_name(const std::string& name) {
    return name == kBalancedTemplate ? std::string{} : name;
}

/// @p path parsed through @p cache: @p interpret turns the file's text into the
/// tree to keep. A file that cannot be read is null. Callers share one
/// immutable tree; a reload swaps the pointer, so a tree a caller still holds
/// stays valid.
template <typename Interpret>
std::shared_ptr<const nlohmann::json>
load_cached_json(ParsedFileCache& cache, const std::string& path, Interpret interpret) {
    const auto mtime = path.empty() ? std::nullopt : helix::fs::mtime_ns(path);
    const auto size = path.empty() ? std::nullopt : helix::text_io::file_size(path);
    const bool have_stat = mtime && size;
    const std::int64_t mtime_ns = have_stat ? *mtime : -1;
    const std::int64_t size_bytes = have_stat ? static_cast<std::int64_t>(*size) : -1;
    if (have_stat && cache.parsed && path == cache.path && mtime_ns == cache.mtime_ns &&
        size_bytes == cache.size) {
        return cache.parsed;
    }

    ++cache.reads;
    nlohmann::json tree;
    if (const auto text = helix::text_io::read_file(path)) {
        tree = interpret(*text);
    }
    auto parsed = std::make_shared<const nlohmann::json>(std::move(tree));
    if (have_stat) {
        cache.path = path;
        cache.mtime_ns = mtime_ns;
        cache.size = size_bytes;
        cache.parsed = parsed;
    }
    return parsed;
}

} // namespace

void PanelWidgetConfig::release_cached_tables() {
    default_table_cache().parsed.reset();
    preset_overlay_cache().parsed.reset();
    for (auto& [name, cache] : template_overlay_caches()) {
        cache.parsed.reset();
    }
}

int PanelWidgetConfig::template_overlay_reads() {
    return template_overlay_read_count();
}

const std::vector<std::string>& PanelWidgetConfig::template_names() {
    static const std::vector<std::string> names{"glance", kBalancedTemplate, kProTemplate};
    return names;
}

bool PanelWidgetConfig::template_offered(const std::string& name, UiBreakpoint breakpoint) {
    if (name == kProTemplate) {
        return to_int(breakpoint) >= to_int(kProMinBreakpoint);
    }
    return std::find(template_names().begin(), template_names().end(), name) !=
           template_names().end();
}

bool PanelWidgetConfig::template_available(const std::string& name) {
    const std::string stored = stored_template_name(name);
    if (stored.empty()) {
        return name == kBalancedTemplate;
    }
    if (!HELIX_HAS_LAYOUT_TEMPLATES) {
        return false;
    }
    if (std::find(template_names().begin(), template_names().end(), stored) ==
        template_names().end()) {
        return false;
    }
    return helix::text_io::file_size(helix::find_readable("layout_templates/" + stored + ".json"))
        .has_value();
}

std::shared_ptr<const nlohmann::json>
PanelWidgetConfig::load_template_overlay(const std::string& name) {
    static const auto none = std::make_shared<const nlohmann::json>();
    const std::string stored = stored_template_name(name);
    if (!HELIX_HAS_LAYOUT_TEMPLATES || stored.empty() ||
        stored.find_first_of("/\\.") != std::string::npos) {
        return none;
    }
    const std::string path = helix::find_readable("layout_templates/" + stored + ".json");
    ParsedFileCache& cache = template_overlay_caches()[stored];
    const int before = cache.reads;
    auto parsed = load_cached_json(cache, path, [&](const std::string& text) {
        nlohmann::json overlay = nlohmann::json::parse(text, nullptr, false);
        if (!overlay.is_object()) {
            spdlog::warn("[PanelWidgetConfig] Layout template '{}' is not a JSON object", path);
            return nlohmann::json();
        }
        return overlay;
    });
    template_overlay_read_count() += cache.reads - before;
    return parsed;
}

int PanelWidgetConfig::default_table_reads() {
    return default_table_cache().reads;
}

int PanelWidgetConfig::preset_overlay_reads() {
    return preset_overlay_cache().reads;
}

std::shared_ptr<const nlohmann::json> PanelWidgetConfig::load_default_table() {
    return load_cached_json(default_table_cache(), helix::find_readable("default_layout.json"),
                            [](const std::string& text) {
                                nlohmann::json layout = nlohmann::json::parse(text, nullptr, false);
                                if (layout.is_discarded()) {
                                    spdlog::warn("[PanelWidgetConfig] Failed to parse "
                                                 "default_layout.json: not valid JSON");
                                    return nlohmann::json();
                                }
                                return layout;
                            });
}

std::shared_ptr<const nlohmann::json>
PanelWidgetConfig::load_preset_overlay(const std::string& preset) {
    if (preset.empty()) {
        static const auto none = std::make_shared<const nlohmann::json>();
        return none;
    }
    const std::string seed_path = helix::find_readable("panel_widgets/" + preset + "/home.json");
    return load_cached_json(preset_overlay_cache(), seed_path, [&](const std::string& text) {
        nlohmann::json seed = nlohmann::json::parse(text, nullptr, false);
        if (!seed.is_object()) {
            spdlog::warn("[PanelWidgetConfig] Preset seed '{}' is not a JSON object", seed_path);
            return nlohmann::json();
        }
        return seed;
    });
}

helix::layout::CapabilitySnapshot
PanelWidgetConfig::snapshot_capabilities(const nlohmann::json& table,
                                         const nlohmann::json* overlay) {
    std::set<std::string> gates;
    for (const auto& def : get_all_widget_defs()) {
        if (def.hardware_gate_subject) {
            gates.insert(def.hardware_gate_subject);
        }
    }

    std::vector<std::string> names = helix::layout::subjects_named_by(table);
    if (overlay) {
        const auto more = helix::layout::subjects_named_by(*overlay);
        names.insert(names.end(), more.begin(), more.end());
    }

    helix::layout::CapabilitySnapshot snap;
    for (const auto& name : names) {
        if (lv_subject_t* subj = lv_xml_get_subject(nullptr, name.c_str())) {
            snap.subjects[name] = lv_subject_get_int(subj);
        } else {
            snap.subjects[name] = gates.count(name) ? 1 : 0;
        }
    }
    return snap;
}

namespace {

/// The current breakpoint tier, MEDIUM before the subject exists.
UiBreakpoint current_breakpoint() {
    lv_subject_t* bp_subj = lv_xml_find_subject(nullptr, kBreakpointSubjectName);
    return bp_subj ? as_breakpoint(lv_subject_get_int(bp_subj)) : UiBreakpoint::Medium;
}

/// The name the default table keys the current breakpoint's tier by.
const char* current_tier_name() {
    const UiBreakpoint breakpoint = current_breakpoint();

    // One name per UiBreakpoint tier. Indexed by the enum, so it must stay
    // seven long: XXLarge is 6 and a six-entry table read past its end.
    static const char* bp_names[] = {"micro", "tiny",   "small",  "medium",
                                     "large", "xlarge", "xxlarge"};
    static_assert(std::size(bp_names) == to_int(UiBreakpoint::XXLarge) + 1,
                  "bp_names must cover every UiBreakpoint tier");
    return bp_names[to_int(breakpoint)];
}

} // namespace

helix::layout::ResolvedDefault
PanelWidgetConfig::resolve_default(int grid_cols, int grid_rows, const nlohmann::json* overlay,
                                   const std::string& template_name) {
    // A missing or malformed table is null, which the resolver reports as
    // unusable.
    const auto layout_ptr = load_default_table();
    const nlohmann::json& layout = *layout_ptr;

    // Anchor tables are keyed by layout variant in the same most-specific-first
    // order LayoutManager uses for ui_xml/ overrides: "variants": { "portrait":
    // [...] } wins over the top-level (landscape) "anchors" on a portrait panel,
    // and TINY_PORTRAIT falls through tiny_portrait → portrait → base (#1216).
    const Config* cfg = Config::get_instance();
    const std::string preset = cfg ? cfg->get_preset() : std::string{};
    // A template the current breakpoint does not offer resolves as the
    // default table; the page keeps its name, and takes the template again on
    // a screen that offers it.
    const std::string applied =
        template_offered(template_name, current_breakpoint()) ? template_name : std::string{};
    const auto tmpl = load_template_overlay(applied);
    const nlohmann::json* tmpl_json =
        HELIX_HAS_LAYOUT_TEMPLATES && tmpl->is_object() ? tmpl.get() : nullptr;
    auto caps = snapshot_capabilities(layout, overlay);
    if (tmpl_json) {
        const auto more = snapshot_capabilities(*tmpl_json, nullptr);
        caps.subjects.insert(more.subjects.begin(), more.subjects.end());
    }
    return helix::layout::resolve_default_layout(
        layout, overlay, current_tier_name(), grid_cols, grid_rows,
        LayoutManager::instance().variant_chain(), preset, caps, tmpl_json,
        tmpl_json ? stored_template_name(applied) : std::string{});
}

std::vector<PanelWidgetEntry>
PanelWidgetConfig::build_default_grid(int grid_cols, int grid_rows, std::string* signature,
                                      const nlohmann::json* overlay,
                                      const std::string& template_name) {
    const auto& defs = get_all_widget_defs();
    const char* bp_name = current_tier_name();
    const bool portrait = is_portrait_layout(LayoutManager::instance().type());

    auto resolved = resolve_default(grid_cols, grid_rows, overlay, template_name);
    if (signature) {
        *signature = resolved.signature;
    }

    // Widgets the table switches off here: the tier's `disabled` list and every
    // slot candidate that was passed over. Leaving a widget out of the anchors
    // does NOT disable it, since the registry pass below appends it at its
    // default_enabled, so this has to be said explicitly.
    const std::set<std::string> disabled_ids(resolved.disabled.begin(), resolved.disabled.end());

    std::vector<helix::layout::ResolvedPlacement> anchors = std::move(resolved.placed);

    // Fallback: if the table placed nothing, use hardcoded defaults so the
    // dashboard always has printer_image and print_status placed sensibly.
    if (!resolved.ok) {
        spdlog::debug("[PanelWidgetConfig] Using hardcoded anchor fallback (bp={}, {})", bp_name,
                      portrait ? "portrait" : "landscape");
        if (portrait) {
            anchors = {
                {"printer_image", 0, 0, 8, 4, {}},
                {"print_status", 0, 4, 8, 4, {}},
            };
        } else {
            anchors = {
                {"printer_image", 0, 0, 4, 4, {}},
                {"print_status", 0, 4, 4, 4, {}},
            };
        }
    }

    // Drop anchors the measured grid cannot hold. Keeping one would hand it to
    // clamp_to_grid(), which shrinks the span and walks the origin back until it
    // fits — on a grid narrower than the table assumed that lands several
    // widgets on the same track, each looking like a chosen position. An
    // unseated widget goes through the auto-placement pass below instead, which
    // is the honest answer: this anchor does not describe this grid.
    //
    // The table chose these widgets for this printer, so one it cannot seat
    // stays on, waiting for auto-placement, rather than falling back to its
    // registry default_enabled.
    std::set<std::string> unseated;
    if (grid_cols > 0 && grid_rows > 0) {
        // Manual join — fmt::join needs fmt/ranges.h, which spdlog's bundled
        // copy does not carry.
        std::string rejected;
        int rejected_count = 0;
        anchors.erase(std::remove_if(anchors.begin(), anchors.end(),
                                     [&](const helix::layout::ResolvedPlacement& a) {
                                         // A widget this tier switches off is never placed, so
                                         // whether its anchor fits is not a fact about anything.
                                         if (disabled_ids.count(a.id) > 0) {
                                             return false;
                                         }
                                         if (anchor_fits_grid(a.col, a.row, a.colspan, a.rowspan,
                                                              grid_cols, grid_rows)) {
                                             return false;
                                         }
                                         if (!rejected.empty()) {
                                             rejected += ", ";
                                         }
                                         rejected += a.id;
                                         ++rejected_count;
                                         unseated.insert(a.id);
                                         return true;
                                     }),
                      anchors.end());
        if (rejected_count > 0) {
            spdlog::warn("[PanelWidgetConfig] {} of {} default anchors do not fit the {}x{} track "
                         "grid and will be auto-placed: {}",
                         rejected_count, rejected_count + static_cast<int>(anchors.size()),
                         grid_cols, grid_rows, rejected);
        }
    }

    // Build result: anchored widgets first, then all others with auto-placement
    std::vector<PanelWidgetEntry> result;
    result.reserve(defs.size());
    std::set<std::string> fixed_ids;

    for (const auto& a : anchors) {
        if (!find_widget_def(a.id))
            continue;
        result.push_back({a.id, true, a.config.is_object() ? a.config : nlohmann::json::object(),
                          a.col, a.row, a.colspan, a.rowspan});
        fixed_ids.insert(a.id);
    }

    // All other widgets: enabled/disabled per registry, no grid position.
    // Positions computed dynamically at populate time.
    // Multi-instance widgets (fan_stack, thermistor, etc.) are included once as their
    // base ID — only additional instances (fan_stack:1, fan_stack:2) are user-added.
    for (const auto& def : defs) {
        if (fixed_ids.count(def.id) > 0)
            continue;
        const bool enabled = def.default_enabled || unseated.count(def.id) > 0;
        result.push_back({def.id, enabled, {}, -1, -1, def.colspan, def.rowspan});
    }

    // Applied after the registry pass so it reaches widgets that were appended
    // by default rather than anchored.
    for (auto& entry : result) {
        if (disabled_ids.count(entry.id) == 0) {
            continue;
        }
        entry.disable_and_unplace();
        spdlog::debug("[PanelWidgetConfig] '{}' disabled by the default layout at bp={}", entry.id,
                      bp_name);
    }

    // Bed temperature: move to end so it is the last widget placed.
    {
        auto it = std::find_if(result.begin(), result.end(),
                               [](const PanelWidgetEntry& e) { return e.id == "bed_temperature"; });
        if (it != result.end()) {
            auto entry = std::move(*it);
            result.erase(it);
            result.push_back(std::move(entry));
        }
    }

    // Safety: ensure at least some widgets are enabled
    bool any_enabled = std::any_of(result.begin(), result.end(),
                                   [](const PanelWidgetEntry& e) { return e.enabled; });
    if (!any_enabled) {
        spdlog::warn("[PanelWidgetConfig] No widgets enabled — enabling registry defaults");
        for (auto& entry : result) {
            const auto* def = find_widget_def(entry.id);
            if (def && def->default_enabled) {
                entry.enabled = true;
            }
        }
    }

    return result;
}

bool PanelWidgetConfig::migrate_stuck_ams_filament_swap() {
    bool mutated = false;
    for (auto& page : pages_) {
        PanelWidgetEntry* ams = nullptr;
        PanelWidgetEntry* fil = nullptr;
        for (auto& entry : page.widgets) {
            if (entry.id == "ams")
                ams = &entry;
            else if (entry.id == "filament")
                fil = &entry;
        }
        if (!ams || !fil)
            continue;
        if (!ams->enabled || ams->has_grid_position())
            continue;
        if (!fil->is_placed())
            continue;

        spdlog::info("[PanelWidgetConfig] Migrating stuck ams/filament on page '{}': "
                     "ams(-1,-1) + filament({},{}) → ams({},{}), filament disabled",
                     page.id, fil->col, fil->row, fil->col, fil->row);
        ams->col = fil->col;
        ams->row = fil->row;
        fil->disable_and_unplace();
        mutated = true;
    }
    return mutated;
}

bool PanelWidgetConfig::is_grid_format() const {
    for (const auto& page : pages_) {
        if (std::any_of(page.widgets.begin(), page.widgets.end(),
                        [](const PanelWidgetEntry& e) { return e.has_grid_position(); })) {
            return true;
        }
    }
    return false;
}

std::vector<PanelWidgetEntry> PanelWidgetConfig::build_default_grid_with_seed(
    int grid_cols, int grid_rows, std::string* signature, const std::string& template_name) const {
    const auto overlay = load_preset_overlay(config_.get_preset());
    return build_default_grid(grid_cols, grid_rows, signature,
                              overlay->is_null() ? nullptr : overlay.get(), template_name);
}

std::vector<PanelWidgetEntry> PanelWidgetConfig::build_defaults() const {
    return build_default_grid_with_seed(0, 0, nullptr);
}

void PanelWidgetConfig::restore_pages(const nlohmann::json& payload) {
    pages_.clear();
    main_page_index_ = static_cast<size_t>(helix::json_util::safe_int(payload, "main_page_index"));
    next_page_id_ = helix::json_util::safe_int(payload, "next_page_id");
    if (const json* pages = helix::json_util::find_array(payload, "pages")) {
        for (const auto& page_json : *pages) {
            if (!page_json.is_object()) {
                continue;
            }
            PageConfig page;
            page.id = helix::json_util::safe_string(page_json, "id");
            if (const json* widgets = helix::json_util::find_array(page_json, "widgets")) {
                page.widgets = parse_widget_array(*widgets, pages_.empty(), &page.retained);
            }
            pages_.push_back(std::move(page));
        }
    }
    read_default_records(payload);
    if (pages_.empty()) {
        PageConfig page;
        page.id = "main";
        page.widgets = build_defaults();
        pages_.push_back(std::move(page));
        stamp_default(0, "");
    }
    if (main_page_index_ >= pages_.size()) {
        main_page_index_ = 0;
    }
    if (next_page_id_ <= 0) {
        next_page_id_ = static_cast<int>(pages_.size());
    }
}

void PanelWidgetConfig::switch_to_grid(int cols, int rows) {
    if (cols <= 0 || rows <= 0 || pages_.empty()) {
        return;
    }
    const std::string target = std::to_string(cols) + "x" + std::to_string(rows);
    if (grid_signature_ == target) {
        return;
    }

    // Never stamped. Which grid these coordinates were arranged on is not
    // recoverable, so the honest move is to claim the grid we are on now and
    // change nothing else — reseating a real arrangement on a guess is the
    // failure this whole change exists to stop.
    if (grid_signature_.empty()) {
        grid_signature_ = target;
        spdlog::info("[PanelWidgetConfig] '{}': layout adopted by the {} grid", panel_id_, target);
        save();
        return;
    }

    const std::string outgoing = grid_signature_;
    // A page still the builder's is the table's or its template's on the new
    // grid too: it resolves there rather than keeping a port. In an open Edit
    // Mode session it is ported like any arrangement, so the session keeps what
    // it is showing, and resolves when the session closes.
    std::vector<bool> builders(pages_.size());
    for (size_t i = 0; i < pages_.size(); ++i) {
        builders[i] = page_is_unedited(i);
    }
    const int old_cols = parse_grid_axis(outgoing, /*want_cols=*/true);
    const int old_rows = parse_grid_axis(outgoing, /*want_cols=*/false);

    // Park the outgoing arrangement before touching anything.
    parked_grids_[outgoing] = serialize_pages();

    if (auto* it = helix::json_util::find_object(parked_grids_, target)) {
        restore_pages(*it);
        parked_grids_.erase(target);
        grid_signature_ = target;
        spdlog::info("[PanelWidgetConfig] '{}': restored the saved {} arrangement (was {})",
                     panel_id_, target, outgoing);
        save();
        return;
    }

    // First visit. Seed from the arrangement being left rather than from the
    // shipped defaults: it is the layout the user was last looking at, and the
    // remapper seats it on the new grid or drops a widget to auto-placement,
    // per widget, rather than failing the layout.
    const int seated =
        (old_cols > 0 && old_rows > 0) ? port_pages(old_cols, old_rows, cols, rows) : 0;

    grid_signature_ = target;
    // A builder's page goes pending: it resolves for this grid at the next
    // populate (after the session closes, in Edit Mode). A user's page keeps
    // its port.
    int pending = 0;
    for (size_t i = 0; i < pages_.size(); ++i) {
        if (builders[i]) {
            stamp_default(i, "");
            ++pending;
        } else {
            pages_[i].dflt = PageDefault{};
        }
    }
    if (pending > 0 && edit_session_open_) {
        spdlog::info("[PanelWidgetConfig] '{}': carried {} default page(s) onto the {} grid for "
                     "the open edit session; they resolve when the session closes",
                     panel_id_, pending, target);
        if (pending == static_cast<int>(pages_.size())) {
            return;
        }
    }
    spdlog::info("[PanelWidgetConfig] '{}': seeded the {} grid from {} ({} widget(s) reseated, "
                 "the rest auto-placed)",
                 panel_id_, target, outgoing, seated);
    save();
}

int PanelWidgetConfig::port_pages(int old_cols, int old_rows, int cols, int rows) {
    int seated = 0;
    for (auto& page : pages_) {
        std::vector<LegacyPlacement> saved;
        saved.reserve(page.widgets.size());
        for (const auto& e : page.widgets) {
            saved.push_back({e.id, e.col, e.row, e.colspan, e.rowspan});
        }
        const auto ported = port_legacy_layout(saved, old_cols, old_rows, cols, rows);
        for (size_t i = 0; i < page.widgets.size() && i < ported.size(); ++i) {
            if (ported[i].seated) {
                page.widgets[i].col = ported[i].col;
                page.widgets[i].row = ported[i].row;
                page.widgets[i].colspan = ported[i].colspan;
                page.widgets[i].rowspan = ported[i].rowspan;
                ++seated;
            } else {
                page.widgets[i].col = -1;
                page.widgets[i].row = -1;
            }
        }
    }
    return seated;
}

bool PanelWidgetConfig::payload_holds_a_widget(const nlohmann::json& payload) {
    const json* pages = helix::json_util::find_member(payload, "pages");
    if (!pages || !pages->is_array()) {
        return false;
    }
    for (const auto& page_json : *pages) {
        const json* widgets = helix::json_util::find_member(page_json, "widgets");
        if (widgets && widgets->is_array() &&
            !parse_widget_array(*widgets, /*append_registry_defaults=*/false).empty()) {
            return true;
        }
    }
    return false;
}

bool PanelWidgetConfig::import_layout(const helix::home_layout::ParsedLayout& layout, int cols,
                                      int rows, bool keep_screen_scoped) {
    if (cols <= 0 || rows <= 0 || layout.cols <= 0 || layout.rows <= 0) {
        spdlog::warn("[PanelWidgetConfig] '{}': import refused, grid {}x{} -> {}x{}", panel_id_,
                     layout.cols, layout.rows, cols, rows);
        return false;
    }
    // Validated in full on a copy: restore_pages() rebuilds defaults from a
    // payload with no usable page, so it must only ever see one that has one.
    json payload = layout.pages_payload;
    if ((!keep_screen_scoped && !helix::home_layout::strip_screen_scoped(payload)) ||
        !payload_holds_a_widget(payload)) {
        spdlog::warn("[PanelWidgetConfig] '{}': import refused, no page holds a known widget",
                     panel_id_);
        return false;
    }

    restore_pages(payload);
    // The import is the user's arrangement, whatever bookkeeping it carried.
    for (auto& page : pages_) {
        page.dflt = PageDefault{};
    }
    legacy_units_ = false;
    legacy_rows_ = 0;
    loaded_ = true;

    // Every parked grid is a port of the layout being replaced, and would bring
    // it back on the next grid change.
    parked_grids_ = json::object();
    // Run on an identical grid too: there the port copies each placement as it
    // is and clamps one that lies off the grid.
    const int seated = port_pages(layout.cols, layout.rows, cols, rows);
    grid_signature_ = std::to_string(cols) + "x" + std::to_string(rows);

    // Screen-scoped widgets describe this screen, so it keeps its own. A copy
    // the registry appended disabled is replaced by the enabled one.
    auto& main_widgets = pages_[main_page_index_].widgets;
    int added = 0;
    std::vector<PanelWidgetEntry> screen_defaults;
    if (!keep_screen_scoped) {
        screen_defaults = build_defaults();
    }
    for (auto& entry : screen_defaults) {
        if (!entry.enabled || !is_screen_scoped(entry.id) || is_enabled(entry.id)) {
            continue;
        }
        for (auto& page : pages_) {
            auto& w = page.widgets;
            w.erase(std::remove_if(w.begin(), w.end(),
                                   [&](const PanelWidgetEntry& e) { return e.id == entry.id; }),
                    w.end());
        }
        entry.col = -1;
        entry.row = -1;
        main_widgets.push_back(std::move(entry));
        ++added;
    }

    spdlog::info("[PanelWidgetConfig] '{}': imported a {}x{} layout onto the {} grid ({} page(s), "
                 "{} widget(s) seated, {} screen widget(s) added)",
                 panel_id_, layout.cols, layout.rows, grid_signature_, pages_.size(), seated,
                 added);
    save();
    return true;
}

void PanelWidgetConfig::apply_pending_anchors(int grid_cols, int grid_rows) {
    if (!has_pending_anchors() || grid_cols <= 0 || grid_rows <= 0) {
        return;
    }

    // Rebuild rather than patch. The anchor table decides enable/disable per
    // tier and carries per-widget config, and a grid-qualified entry may differ
    // from the tier entry in any of those, not only in coordinates — so the
    // answer for this grid is whatever build_default_grid() says for it.
    int resolved = 0;
    for (size_t i = 0; i < pages_.size(); ++i) {
        if (!page_is_pending(i)) {
            continue;
        }
        std::string signature;
        auto rebuilt = build_default_grid_with_seed(grid_cols, grid_rows, &signature,
                                                    pages_[i].dflt.template_name);
        if (rebuilt.empty()) {
            continue;
        }
        install_default(i, std::move(rebuilt), std::move(signature), grid_cols, grid_rows);
        ++resolved;
    }
    if (resolved == 0) {
        return;
    }
    spdlog::info("[PanelWidgetConfig] '{}': applied default anchors for a {}x{} track grid to {} "
                 "page(s)",
                 panel_id_, grid_cols, grid_rows, resolved);
    save();
}

void PanelWidgetConfig::install_default(size_t page_index, std::vector<PanelWidgetEntry> rebuilt,
                                        std::string signature, int cols, int rows) {
    PageConfig& page = pages_[page_index];
    const bool registry_page = page_index == 0;

    // Off the registry page only what the builder placed lands: the rest of
    // its list is the registry's catalog, which page 0 already holds.
    if (!registry_page) {
        rebuilt.erase(std::remove_if(rebuilt.begin(), rebuilt.end(),
                                     [](const PanelWidgetEntry& e) { return !e.is_placed(); }),
                      rebuilt.end());
    }

    // Ids are unique across pages. A widget this page already showed keeps
    // the id it had here, so the page hashes the same on the next resolve;
    // one placed on another page lands as a copy, or not at all when the
    // widget allows no copies.
    std::vector<std::string> kept_ids;
    // Page 0 keeps an entry under every widget's own id; one it places as a
    // copy keeps that entry too, unplaced and off, or a reload hands the id
    // back to the registry enabled and the widget is placed a second time.
    std::vector<PanelWidgetEntry> own_entries;
    for (auto it = rebuilt.begin(); it != rebuilt.end();) {
        if (!it->is_placed()) {
            ++it;
            continue;
        }
        const std::string type{widget_type_id(it->id)};
        std::string reuse;
        for (const auto& old : page.widgets) {
            if (old.is_placed() && widget_type_id(old.id) == type &&
                std::find(kept_ids.begin(), kept_ids.end(), old.id) == kept_ids.end()) {
                reuse = old.id;
                break;
            }
        }
        bool elsewhere = false;
        const std::string& candidate = reuse.empty() ? it->id : reuse;
        for (size_t p = 0; p < pages_.size(); ++p) {
            if (p == page_index) {
                continue;
            }
            for (const auto& e : pages_[p].widgets) {
                elsewhere = elsewhere || (e.id == candidate && e.is_placed());
            }
        }
        if (!elsewhere) {
            it->id = candidate;
        } else {
            const auto* def = find_widget_def(type);
            if (def && def->multi_instance) {
                if (registry_page) {
                    PanelWidgetEntry own = *it;
                    own.disable_and_unplace();
                    own_entries.push_back(std::move(own));
                }
                it->id = mint_instance_id(type);
            } else if (registry_page) {
                it->disable_and_unplace();
                ++it;
                continue;
            } else {
                it = rebuilt.erase(it);
                continue;
            }
        }
        kept_ids.push_back(it->id);
        ++it;
    }
    rebuilt.insert(rebuilt.end(), std::make_move_iterator(own_entries.begin()),
                   std::make_move_iterator(own_entries.end()));

    // Per-widget config (an LED strip, a print_status style) is outside the
    // arrangement, so it belongs to the widget and survives a re-resolve. The
    // table's config for the new placement is the base: a key the widget's
    // config does not set keeps the table's value.
    for (auto& entry : rebuilt) {
        for (const auto& old : page.widgets) {
            if (old.id != entry.id || old.config.empty()) {
                continue;
            }
            if (entry.config.is_object() && old.config.is_object()) {
                entry.config.update(old.config);
            } else {
                entry.config = old.config;
            }
            break;
        }
    }
    page.widgets = std::move(rebuilt);
    grid_signature_ = std::to_string(cols) + "x" + std::to_string(rows);
    stamp_default(page_index, std::move(signature));
}

bool PanelWidgetConfig::parked_layout_is_users(const std::string& signature) const {
    auto* it = helix::json_util::find_object(parked_grids_, signature);
    if (it == nullptr) {
        return false;
    }
    // Read back the way the pages would be, so a parked grid answers as
    // page_is_unedited() would once restored.
    PanelWidgetConfig probe(panel_id_, config_);
    probe.restore_pages(*it);
    return !probe.is_unedited_default();
}

bool PanelWidgetConfig::reresolve_default_if_changed(int cols, int rows, bool persist) {
    if (edit_session_open_ || cols <= 0 || rows <= 0 || pages_.empty()) {
        return false;
    }
    const std::string target = std::to_string(cols) + "x" + std::to_string(rows);
    const bool grid_changes = grid_signature_ != target;
    // A grid change resolves only a layout that is the builder's throughout;
    // one with a page of the user's is ported, page by page, by switch_to_grid().
    if (grid_changes && (!is_unedited_default() || parked_layout_is_users(target))) {
        return false;
    }
    // Capabilities read while the printer is not READY do not rearrange a
    // default that has already resolved; only a pending one, or one whose grid
    // changed, needs an arrangement to show meanwhile.
    if (!persist && !grid_changes && !has_pending_anchors()) {
        return false;
    }

    const auto overlay = load_preset_overlay(config_.get_preset());
    const nlohmann::json* seed = overlay->is_null() ? nullptr : overlay.get();
    bool changed = false;
    for (size_t i = 0; i < pages_.size(); ++i) {
        if (!page_is_unedited(i)) {
            continue;
        }
        PageDefault& d = pages_[i].dflt;
        if (!persist && !grid_changes && !d.signature.empty()) {
            continue;
        }
        // The signature decides; the entries are built only when it moved. A
        // pending record has no signature yet, so it always differs when
        // persisting.
        const std::string signature = resolve_default(cols, rows, seed, d.template_name).signature;
        const std::string& shown = persist ? d.signature : d.provisional;
        if (!grid_changes && signature == shown) {
            continue;
        }
        auto rebuilt = build_default_grid(cols, rows, nullptr, seed, d.template_name);
        if (rebuilt.empty()) {
            continue;
        }

        if (!persist) {
            // Shown, but left pending and unsaved: the first READY populate
            // resolves it from the printer's own values and writes it then.
            install_default(i, std::move(rebuilt), "", cols, rows);
            pages_[i].dflt.provisional = signature;
            spdlog::debug("[PanelWidgetConfig] '{}': resolved page {} for the {} grid for "
                          "display while the printer is not READY ({}); it stays pending",
                          panel_id_, i, target, signature);
            changed = true;
            continue;
        }

        const std::string from = d.signature;
        install_default(i, std::move(rebuilt), signature, cols, rows);
        spdlog::info("[PanelWidgetConfig] '{}': re-resolved page {} for the {} grid ({} -> {})",
                     panel_id_, i, target, from.empty() ? "pending" : from, signature);
        changed = true;
    }
    if (changed && persist) {
        // This grid's arrangement is the one just resolved; a parked copy of an
        // older default for it would only shadow it on the next switch.
        parked_grids_.erase(target);
        save_soon();
    }
    return changed;
}

bool PanelWidgetConfig::apply_template(size_t page_index, const std::string& name, int cols,
                                       int rows) {
    if (page_index >= pages_.size() || cols <= 0 || rows <= 0) {
        return false;
    }
    const std::string stored = stored_template_name(name);
    if (!stored.empty() &&
        (!HELIX_HAS_LAYOUT_TEMPLATES || std::find(template_names().begin(), template_names().end(),
                                                  stored) == template_names().end())) {
        spdlog::warn("[PanelWidgetConfig] '{}': no layout template '{}'", panel_id_, name);
        return false;
    }
    // install_default() reads the page's current entries for the ids and
    // per-widget config it carries across.
    std::string signature;
    auto rebuilt = build_default_grid_with_seed(cols, rows, &signature, stored);
    if (rebuilt.empty()) {
        return false;
    }
    pages_[page_index].dflt = PageDefault{};
    pages_[page_index].dflt.template_name = stored;
    install_default(page_index, std::move(rebuilt), std::move(signature), cols, rows);
    spdlog::info("[PanelWidgetConfig] '{}': page {} now follows the {} layout", panel_id_,
                 page_index, stored.empty() ? kBalancedTemplate : stored);
    save();
    return true;
}

std::vector<PanelWidgetEntry> PanelWidgetConfig::template_preview(const std::string& name, int cols,
                                                                  int rows) const {
    const std::string stored = stored_template_name(name);
    if (!HELIX_HAS_LAYOUT_TEMPLATES || cols <= 0 || rows <= 0 ||
        (!stored.empty() && std::find(template_names().begin(), template_names().end(), stored) ==
                                template_names().end())) {
        return {};
    }
    auto entries = build_default_grid_with_seed(cols, rows, nullptr, stored);
    entries.erase(std::remove_if(entries.begin(), entries.end(),
                                 [](const PanelWidgetEntry& e) { return !e.is_placed(); }),
                  entries.end());
    return entries;
}

int PanelWidgetConfig::add_page_from_template(const std::string& name, int position, int cols,
                                              int rows) {
    const int at = add_page("", position);
    if (at < 0) {
        return -1;
    }
    if (!apply_template(static_cast<size_t>(at), name, cols, rows)) {
        remove_page(static_cast<size_t>(at));
        return -1;
    }
    return at;
}

std::pair<int, int> PanelWidgetConfig::stamped_grid() const {
    return {parse_grid_axis(grid_signature_, /*want_cols=*/true),
            parse_grid_axis(grid_signature_, /*want_cols=*/false)};
}

namespace {
std::unordered_map<std::string, PanelWidgetConfig>& panel_widget_config_cache() {
    static std::unordered_map<std::string, PanelWidgetConfig> cache;
    return cache;
}
} // namespace

PanelWidgetConfig& cached_panel_widget_config(const std::string& panel_id) {
    auto& cache = panel_widget_config_cache();
    auto it = cache.find(panel_id);
    if (it == cache.end()) {
        it = cache.emplace(panel_id, PanelWidgetConfig(panel_id, *Config::get_instance())).first;
    }
    it->second.load();
    return it->second;
}

void mark_cached_panel_widget_configs_printer_changed() {
    for (auto& [panel_id, config] : panel_widget_config_cache()) {
        (void)panel_id;
        config.mark_printer_changed();
    }
}

} // namespace helix
