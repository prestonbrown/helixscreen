// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "default_layout_resolver.h"

#include "json_utils.h"
#include "panel_widget_registry.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <iterator>
#include <set>

namespace helix::layout {

using json = nlohmann::json;
namespace ju = helix::json_util;

int CapabilitySnapshot::get(const std::string& name) const {
    auto it = subjects.find(name);
    return it == subjects.end() ? 0 : it->second;
}

namespace {

/// Call @p fn with each subject @p key names after its first '+', until it returns false.
template <typename Fn> bool every_key_subject(const std::string& key, Fn fn) {
    size_t plus = key.find('+');
    while (plus != std::string::npos) {
        const size_t next = key.find('+', plus + 1);
        const std::string subject = key.substr(plus + 1, next - plus - 1);
        if (subject.empty() || !fn(subject)) {
            return false;
        }
        plus = next;
    }
    return true;
}

/// The "<base>+<subject>[+<subject>...]" key of @p by_bp whose subjects all
/// read non-zero, or "": the one naming the most, the first of those on a tie.
std::string capability_key(const json& by_bp, const std::string& base,
                           const std::function<int(const std::string&)>& subject_value) {
    if (!subject_value || !by_bp.is_object()) {
        return {};
    }
    const std::string prefix = base + '+';
    // subject_value records each subject it reads, so only a key that could
    // replace the match is read.
    std::string found;
    std::ptrdiff_t found_subjects = 0;
    ju::for_each_member(by_bp, [&](const std::string& key, const json&) {
        const std::ptrdiff_t subjects = std::count(key.begin(), key.end(), '+');
        if (subjects > found_subjects && key.compare(0, prefix.size(), prefix) == 0 &&
            every_key_subject(key, [&](const std::string& s) { return subject_value(s) != 0; })) {
            found = key;
            found_subjects = subjects;
        }
    });
    return found;
}

} // namespace

const BreakpointChain& breakpoint_fallback_chain(UiBreakpoint breakpoint) {
    static constexpr BreakpointChain kChains[] = {
        {"micro", "tiny", "small"},     // bp=0 Micro
        {"tiny", "small", nullptr},     // bp=1 Tiny
        {"small", nullptr},             // bp=2 Small
        {"medium", nullptr},            // bp=3 Medium
        {"large", nullptr},             // bp=4 Large
        {"xlarge", "large", nullptr},   // bp=5 XLarge
        {"xxlarge", "xlarge", "large"}, // bp=6 XXLarge
    };
    static_assert(std::size(kChains) == to_int(UiBreakpoint::XXLarge) + 1,
                  "kChains must cover every UiBreakpoint tier");
    static constexpr BreakpointChain kNoChain{};

    const int bp_idx = to_int(breakpoint);
    if (bp_idx < 0 || bp_idx >= static_cast<int>(std::size(kChains))) {
        return kNoChain;
    }
    return kChains[bp_idx];
}

std::string choose_placement_key(const json& by_bp, UiBreakpoint breakpoint, int grid_cols,
                                 int grid_rows,
                                 const std::function<int(const std::string&)>& subject_value) {
    const bool have_grid = grid_cols > 0 && grid_rows > 0;
    const std::string suffix =
        have_grid ? "@" + std::to_string(grid_cols) + "x" + std::to_string(grid_rows)
                  : std::string{};

    for (const char* name : breakpoint_fallback_chain(breakpoint)) {
        if (!name) {
            break;
        }
        const std::string tier = name;
        if (have_grid) {
            if (std::string key = capability_key(by_bp, tier + suffix, subject_value);
                !key.empty()) {
                return key;
            }
            if (ju::has_member(by_bp, tier + suffix)) {
                return tier + suffix;
            }
        }
        if (std::string key = capability_key(by_bp, tier, subject_value); !key.empty()) {
            return key;
        }
        if (ju::has_member(by_bp, tier)) {
            return tier;
        }
    }
    return {};
}

namespace {

/// The array member @p key of @p j, or nullptr.
const json* array_member(const json& j, const char* key) {
    const json* v = ju::find_member(j, key);
    return v && v->is_array() ? v : nullptr;
}

/// An anchor or slot entry's identity for overlay matching: "id:<id>" or
/// "slot:<name>", or "" for an entry that has neither.
std::string entry_key(const json& entry) {
    const std::string slot = ju::safe_string(entry, "slot");
    if (!slot.empty()) {
        return "slot:" + slot;
    }
    const std::string id = ju::safe_string(entry, "id");
    return id.empty() ? std::string{} : "id:" + id;
}

/// Overlay entries replace the base entry with the same id or slot, are
/// appended when the base has none, and `"remove": true` deletes the match.
void merge_entries(json& base, const json& overlay) {
    if (!base.is_array()) {
        base = json::array();
    }
    ju::for_each_element(overlay, [&](const json& entry) {
        const std::string key = entry_key(entry);
        if (key.empty()) {
            return;
        }
        auto it = base.begin();
        while (it != base.end() && entry_key(*it) != key) {
            ++it;
        }
        if (ju::safe_bool(entry, "remove")) {
            if (it != base.end()) {
                base.erase(it);
            }
        } else if (it != base.end()) {
            *it = entry;
        } else {
            base.push_back(entry);
        }
    });
}

/// Per-key replacement of an object member: overlay `disabled` tiers and
/// `candidate_lists` names win over the base's.
void merge_object_member(json& base, const json& overlay, const char* key) {
    const json* o = ju::find_member(overlay, key);
    if (!o || !o->is_object()) {
        return;
    }
    json& b = base[key];
    if (!b.is_object()) {
        b = json::object();
    }
    ju::for_each_member(*o, [&](const std::string& k, const json& v) { b[k] = v; });
}

json apply_overlay(const json& table, const json& overlay) {
    json doc = table;
    // A whole overlay is a complete arrangement: it keeps the table's candidate
    // lists and replaces everything that places or declares, so an anchor the
    // table gains later never leaks into it.
    if (ju::safe_bool(overlay, "whole")) {
        for (const char* key : {"anchors", "disabled", "gaps", "variants"}) {
            const json* o = ju::find_member(overlay, key);
            doc[key] =
                o ? *o : (std::string_view(key) == "anchors" ? json::array() : json::object());
        }
        merge_object_member(doc, overlay, "candidate_lists");
        return doc;
    }
    if (const json* a = array_member(overlay, "anchors")) {
        merge_entries(doc["anchors"], *a);
    }
    merge_object_member(doc, overlay, "disabled");
    merge_object_member(doc, overlay, "candidate_lists");

    const json* ov = ju::find_member(overlay, "variants");
    if (!ov || !ov->is_object()) {
        return doc;
    }
    json& variants = doc["variants"];
    if (!variants.is_object()) {
        variants = json::object();
    }
    ju::for_each_member(*ov, [&](const std::string& name, const json& o) {
        json& v = variants[name];
        // A bare-array variant is the anchors-only form of the object form.
        if (v.is_array()) {
            v = ju::ObjectBuilder().add("anchors", std::move(v)).build();
        } else if (!v.is_object()) {
            v = json::object();
        }
        if (o.is_array()) {
            merge_entries(v["anchors"], o);
        } else if (o.is_object()) {
            if (const json* a = array_member(o, "anchors")) {
                merge_entries(v["anchors"], *a);
            }
            merge_object_member(v, o, "disabled");
        }
    });
    return doc;
}

/// One `[col, row, colspan, rowspan]` rectangle, or false when malformed.
bool read_rect(const json& at, int out[4]) {
    if (!at.is_array() || at.size() != 4) {
        return false;
    }
    for (size_t i = 0; i < 4; ++i) {
        if (!at[i].is_number_integer()) {
            return false;
        }
        out[i] = ju::as_int(at[i]);
    }
    return out[0] >= 0 && out[1] >= 0 && out[2] >= 1 && out[3] >= 1;
}

/// Whether every cell of an alternative lies inside a @p region_w x @p region_h box.
bool cells_fit(const json& cells, int region_w, int region_h) {
    return !ju::any_element(cells, [&](const json& cell) {
        const json* at = ju::find_member(cell, "at");
        int r[4];
        return !at || !read_rect(*at, r) || r[0] + r[2] > region_w || r[1] + r[3] > region_h;
    });
}

/// The ids @p owner's `disabled` map switches off at @p bp on a @p cols x @p rows
/// grid, or null when it names none.
const json* tier_disabled_ids(const json* owner, UiBreakpoint bp, int cols, int rows,
                              const std::function<int(const std::string&)>& subject_value = {}) {
    const json* d = owner ? ju::find_member(*owner, "disabled") : nullptr;
    if (!d || !d->is_object()) {
        return nullptr;
    }
    const std::string key = choose_placement_key(*d, bp, cols, rows, subject_value);
    return key.empty() ? nullptr : array_member(*d, key.c_str());
}

struct Candidate {
    std::string id;
    std::vector<std::string> requires_;
};

Candidate read_candidate(const json& c) {
    Candidate out;
    if (c.is_string()) {
        out.id = c.get<std::string>();
        return out;
    }
    out.id = ju::safe_string(c, "id");
    if (const json* req = array_member(c, "requires")) {
        ju::for_each_element(*req, [&](const json& r) {
            if (r.is_string()) {
                out.requires_.push_back(r.get<std::string>());
            }
        });
    }
    return out;
}

/// A cell's candidate list: inline, or named in the table's `candidate_lists`.
const json* cell_candidates(const json& cell, const json& doc) {
    const json* c = ju::find_member(cell, "candidates");
    if (!c) {
        return nullptr;
    }
    if (c->is_array()) {
        return c;
    }
    if (c->is_string()) {
        const json* lists = ju::find_member(doc, "candidate_lists");
        const json* named =
            lists ? ju::find_member(*lists, c->get_ref<const std::string&>().c_str()) : nullptr;
        return named && named->is_array() ? named : nullptr;
    }
    return nullptr;
}

class Resolver {
  public:
    Resolver(const json& doc, UiBreakpoint bp, int cols, int rows, const CapabilitySnapshot& caps)
        : doc_(doc), bp_(bp), cols_(cols), rows_(rows), caps_(caps) {}

    void collect_tier_disabled(const json* owner) {
        const json* ids = tier_disabled_ids(owner, bp_, cols_, rows_, subject_value_);
        if (!ids) {
            return;
        }
        ju::for_each_element(*ids, [&](const json& id) {
            if (id.is_string() && find_widget_def(id.get_ref<const std::string&>())) {
                tier_disabled_.insert(id.get<std::string>());
            }
        });
    }

    void place_anchor(const json& anchor) {
        const std::string id = ju::safe_string(anchor, "id");
        const auto* def = id.empty() ? nullptr : find_widget_def(id);
        if (!def || placed_ids_.count(id) || tier_disabled_.count(id)) {
            return;
        }
        const json* placements = ju::find_member(anchor, "placements");
        if (!placements || !placements->is_object()) {
            return;
        }
        const std::string key =
            choose_placement_key(*placements, bp_, cols_, rows_, subject_value_);
        const json* p = key.empty() ? nullptr : ju::find_member(*placements, key.c_str());
        if (!p || !p->is_object()) {
            return;
        }
        // Anchor-level config first, then placement-level so one tier can override.
        json cfg = json::object();
        if (const json* ac = ju::find_member(anchor, "config"); ac && ac->is_object()) {
            cfg = *ac;
        }
        if (const json* pc = ju::find_member(*p, "config"); pc && pc->is_object()) {
            ju::for_each_member(*pc, [&](const std::string& k, const json& v) { cfg[k] = v; });
        }
        place(id, ju::safe_int(*p, "col", 0), ju::safe_int(*p, "row", 0),
              ju::safe_int(*p, "colspan", def->colspan), ju::safe_int(*p, "rowspan", def->rowspan),
              std::move(cfg));
    }

    void fill_slot(const json& slot) {
        const json* alternatives = array_member(slot, "alternatives");
        if (!alternatives) {
            return;
        }
        note_candidates(*alternatives);

        const json* placements = ju::find_member(slot, "placements");
        if (!placements || !placements->is_object()) {
            return;
        }
        const std::string key =
            choose_placement_key(*placements, bp_, cols_, rows_, subject_value_);
        const json* region = key.empty() ? nullptr : ju::find_member(*placements, key.c_str());
        if (!region || !region->is_object()) {
            return;
        }
        const int rc = ju::safe_int(*region, "col", 0);
        const int rr = ju::safe_int(*region, "row", 0);
        const int rw = ju::safe_int(*region, "colspan", 0);
        const int rh = ju::safe_int(*region, "rowspan", 0);

        // An alternative whose cells run off the measured grid gives way to a
        // later one that stays on it. When none does, the choice falls back to
        // the region alone: the caller auto-places a winner it cannot seat,
        // where resolving nothing would switch every candidate off.
        const bool have_grid = cols_ > 0 && rows_ > 0;
        for (const bool within_grid : {true, false}) {
            if (!within_grid && !have_grid) {
                break;
            }
            if (fill_from_first_qualifying(*alternatives, rc, rr, rw, rh,
                                           within_grid && have_grid)) {
                return;
            }
        }
        // The last alternative wins whenever it fits, so reaching here means
        // none fits the region.
        spdlog::debug("[DefaultLayoutResolver] slot '{}' at {}: no alternative fits region "
                      "{},{} {}x{}",
                      ju::safe_string(slot, "slot"), key, rc, rr, rw, rh);
    }

    std::vector<ResolvedPlacement> take_placed() {
        return std::move(placed_);
    }

    std::vector<std::string> disabled() const {
        std::set<std::string> out = tier_disabled_;
        for (const auto& id : named_) {
            if (!placed_ids_.count(id)) {
                out.insert(id);
            }
        }
        return {out.begin(), out.end()};
    }

    const std::map<std::string, int>& consulted() const {
        return consulted_;
    }

  private:
    int consult(const std::string& name) {
        const int v = caps_.get(name);
        consulted_[name] = v;
        return v;
    }

    /// Placed-ness and the tier list are checked before any subject so a
    /// subject is only consulted when its value can change the outcome.
    bool qualifies(const Candidate& c) {
        const auto* def = c.id.empty() ? nullptr : find_widget_def(c.id);
        if (!def || placed_ids_.count(c.id) || tier_disabled_.count(c.id)) {
            return false;
        }
        if (def->hardware_gate_subject && consult(def->hardware_gate_subject) == 0) {
            return false;
        }
        for (const auto& r : c.requires_) {
            if (consult(r) == 0) {
                return false;
            }
        }
        return true;
    }

    /// True when any candidate in @p list qualifies.
    bool any_qualifies(const json* list) {
        return list != nullptr && ju::any_element(*list, [this](const json& c) {
                   return qualifies(read_candidate(c));
               });
    }

    /// Fill the region at (@p rc, @p rr) from the first alternative that fits
    /// it, and the grid too when @p check_grid, and whose lead cell has a
    /// qualifying candidate (the last alternative has no lead requirement).
    /// False when none is taken.
    bool fill_from_first_qualifying(const json& alternatives, int rc, int rr, int rw, int rh,
                                    bool check_grid) {
        const size_t n = alternatives.size();
        for (size_t i = 0; i < n; ++i) {
            const json* cells = array_member(alternatives[i], "cells");
            if (!cells || cells->empty() || !cells_fit(*cells, rw, rh) ||
                (check_grid && !cells_fit(*cells, cols_ - rc, rows_ - rr))) {
                continue;
            }
            const bool last = i + 1 == n;
            if (!last && !any_qualifies(cell_candidates((*cells)[0], doc_))) {
                continue;
            }
            ju::for_each_element(*cells, [&](const json& cell) {
                int at[4];
                read_rect(*ju::find_member(cell, "at"), at);
                const json* list = cell_candidates(cell, doc_);
                if (!list) {
                    return;
                }
                ju::any_element(*list, [&](const json& c) {
                    Candidate cand = read_candidate(c);
                    if (!qualifies(cand)) {
                        return false;
                    }
                    place(cand.id, rc + at[0], rr + at[1], at[2], at[3], json::object());
                    return true;
                });
            });
            return true;
        }
        return false;
    }

    void note_candidates(const json& alternatives) {
        ju::for_each_element(alternatives, [&](const json& alt) {
            const json* cells = array_member(alt, "cells");
            if (!cells) {
                return;
            }
            ju::for_each_element(*cells, [&](const json& cell) {
                const json* list = cell_candidates(cell, doc_);
                if (!list) {
                    return;
                }
                ju::for_each_element(*list, [&](const json& c) {
                    Candidate cand = read_candidate(c);
                    if (!cand.id.empty() && find_widget_def(cand.id)) {
                        named_.insert(cand.id);
                    }
                });
            });
        });
    }

    void place(const std::string& id, int col, int row, int colspan, int rowspan, json config) {
        placed_.push_back({id, col, row, colspan, rowspan, std::move(config)});
        placed_ids_.insert(id);
    }

    const json& doc_;
    UiBreakpoint bp_;
    int cols_, rows_;
    const CapabilitySnapshot& caps_;
    std::vector<ResolvedPlacement> placed_;
    std::set<std::string> placed_ids_;
    std::set<std::string> tier_disabled_;
    std::set<std::string> named_;
    std::map<std::string, int> consulted_;
    /// Capability-qualified placement keys read their subject through consult(),
    /// so the signature records it.
    const std::function<int(const std::string&)> subject_value_ = [this](const std::string& name) {
        return consult(name);
    };
};

std::string make_signature(std::string_view tier, int cols, int rows,
                           const std::vector<std::string>& chain, std::string_view preset,
                           const std::map<std::string, int>& consulted, int table_version = 0,
                           std::string_view template_name = {}, int template_version = 0) {
    std::string sig(tier);
    sig += '|' + std::to_string(cols) + '|' + std::to_string(rows) + '|';
    for (size_t i = 0; i < chain.size(); ++i) {
        sig += (i ? "," : "") + chain[i];
    }
    sig += '|';
    sig += preset;
    sig += '|';
    bool first = true;
    for (const auto& [name, value] : consulted) {
        sig += (first ? "" : ",") + name + '=' + std::to_string(value);
        first = false;
    }
    if (table_version > 0) {
        sig += "|table=" + std::to_string(table_version);
    }
    if (!template_name.empty()) {
        sig += "|template=";
        sig += template_name;
        sig += '@' + std::to_string(template_version);
    }
    return sig;
}

enum class TierFit { Unauthored, Fits, OffGrid };

/// Whether some alternative of @p slot, laid from (@p col, @p row), stays on a
/// @p cols x @p rows grid. Its region may run past the edge: a narrower
/// alternative is how a slot fits a smaller grid.
bool slot_fits_grid(const json& slot, int col, int row, int cols, int rows) {
    const json* alternatives = array_member(slot, "alternatives");
    if (!alternatives) {
        return true;
    }
    return ju::any_element(*alternatives, [&](const json& alt) {
        const json* cells = array_member(alt, "cells");
        return cells && !cells->empty() && cells_fit(*cells, cols - col, rows - row);
    });
}

/// Whether @p list places anything at @p bp, and if so whether everything it
/// resolves stays on a @p cols x @p rows grid: each fixed anchor, and some
/// alternative of each slot. An anchor @p disabled_owner switches off at @p bp
/// is never placed, so where it would land does not count. A grid of 0x0 fits
/// anything.
TierFit tier_fit(const json& list, const json* disabled_owner, UiBreakpoint bp, int cols, int rows,
                 const std::function<int(const std::string&)>& subject_value) {
    const json* disabled = tier_disabled_ids(disabled_owner, bp, cols, rows, subject_value);
    bool authored = false;
    // Stops at the first entry that lands off the grid.
    const bool off_grid = ju::any_element(list, [&](const json& entry) {
        const json* placements = entry.is_object() ? ju::find_member(entry, "placements") : nullptr;
        if (!placements || !placements->is_object()) {
            return false;
        }
        const std::string key = choose_placement_key(*placements, bp, cols, rows, subject_value);
        const json* p = key.empty() ? nullptr : ju::find_member(*placements, key.c_str());
        if (!p || !p->is_object()) {
            return false;
        }
        authored = true;
        if (cols <= 0 || rows <= 0) {
            return false;
        }
        const int col = ju::safe_int(*p, "col", 0);
        const int row = ju::safe_int(*p, "row", 0);
        if (disabled) {
            const std::string id = ju::safe_string(entry, "id");
            if (ju::any_element(*disabled, [&id](const json& d) {
                    return d.is_string() && d.get_ref<const std::string&>() == id;
                })) {
                return false;
            }
        }
        const bool on_grid = ju::find_member(entry, "slot")
                                 ? slot_fits_grid(entry, col, row, cols, rows)
                                 : col + ju::safe_int(*p, "colspan", 1) <= cols &&
                                       row + ju::safe_int(*p, "rowspan", 1) <= rows;
        return !on_grid;
    });
    if (off_grid) {
        return TierFit::OffGrid;
    }
    return authored ? TierFit::Fits : TierFit::Unauthored;
}

/// The tier the whole table resolves at. @p bp itself whenever the table
/// authors it and it fits the grid. Otherwise the nearest tier the table does
/// author that fits, the smaller one first on a tie since it is the
/// one more likely to fit. A tier written for a wider grid than the screen's (16
/// columns on an iPad's 14) would otherwise drop the widgets past the edge. When
/// no tier fits: @p bp if the table authors it, else -1. Substituting the whole tier, rather
/// than letting each widget inherit on its own, keeps one tier's coordinates
/// from landing beside another's.
int effective_tier(const json& list, const json* disabled_owner, int bp, int cols, int rows,
                   const std::function<int(const std::string&)>& subject_value) {
    const TierFit own =
        tier_fit(list, disabled_owner, as_breakpoint(bp), cols, rows, subject_value);
    if (own == TierFit::Fits) {
        return bp;
    }
    constexpr int kTiers = to_int(UiBreakpoint::XXLarge) + 1;
    for (int d = 1; d < kTiers; ++d) {
        for (const int t : {bp - d, bp + d}) {
            if (t >= 0 && t < kTiers &&
                tier_fit(list, disabled_owner, as_breakpoint(t), cols, rows, subject_value) ==
                    TierFit::Fits) {
                return t;
            }
        }
    }
    return own == TierFit::OffGrid ? bp : -1;
}

} // namespace

json overlaid_table(const json& table, const json& overlay) {
    return apply_overlay(table, overlay);
}

ResolvedDefault resolve_default_layout(const json& table, const json* overlay,
                                       std::string_view tier, int cols, int rows,
                                       const std::vector<std::string>& variant_chain,
                                       std::string_view preset, const CapabilitySnapshot& caps,
                                       const json* layout_template,
                                       std::string_view template_name) {
    ResolvedDefault out;
    const bool templated = layout_template && layout_template->is_object();
    if (!templated) {
        template_name = {};
    }
    const int template_version = templated ? ju::safe_int(*layout_template, "version", 0) : 0;
    const int bp = breakpoint_from_name(std::string(tier).c_str());
    if (!table.is_object() || bp < 0) {
        out.signature = make_signature(tier, cols, rows, variant_chain, preset, {}, 0,
                                       template_name, template_version);
        return out;
    }

    json merged;
    if (overlay && overlay->is_object()) {
        merged = apply_overlay(table, *overlay);
    }
    if (templated) {
        merged = apply_overlay(merged.is_object() ? merged : table, *layout_template);
    }
    const json& doc = merged.is_object() ? merged : table;

    // Most-specific variant with a non-empty anchor list wins; the top-level
    // table is the final fallback. A bare-array variant carries no `disabled`.
    const json* list = array_member(doc, "anchors");
    const json* disabled_owner = &doc;
    std::string variant_used = "base";
    if (const json* variants = ju::find_member(doc, "variants");
        variants && variants->is_object()) {
        for (const auto& dir : variant_chain) {
            const json* v = ju::find_member(*variants, dir.c_str());
            if (!v) {
                continue;
            }
            if (v->is_array() && !v->empty()) {
                list = v;
                disabled_owner = nullptr;
                variant_used = dir;
                break;
            }
            const json* va = v->is_object() ? array_member(*v, "anchors") : nullptr;
            if (!va || va->empty()) {
                continue;
            }
            list = va;
            disabled_owner = v;
            variant_used = dir;
            break;
        }
    }

    // The fit check reads capability keys as the resolver does, and what it reads
    // goes into the signature: a subject that changes the chosen tier re-resolves.
    std::map<std::string, int> fit_consulted;
    const auto fit_subject = [&caps, &fit_consulted](const std::string& name) {
        return fit_consulted[name] = caps.get(name);
    };
    const int tier_bp =
        list ? effective_tier(*list, disabled_owner, bp, cols, rows, fit_subject) : bp;
    if (tier_bp != bp) {
        spdlog::debug("[DefaultLayoutResolver] table {} has no {} placements on {}x{}; using {}",
                      variant_used, tier, cols, rows,
                      tier_bp < 0 ? "none" : breakpoint_fallback_chain(as_breakpoint(tier_bp))[0]);
    }
    Resolver r(doc, as_breakpoint(tier_bp < 0 ? bp : tier_bp), cols, rows, caps);
    if (list && tier_bp >= 0) {
        r.collect_tier_disabled(disabled_owner);
        ju::for_each_element(*list, [&r](const json& entry) {
            if (entry.is_object() && !ju::find_member(entry, "slot")) {
                r.place_anchor(entry);
            }
        });
        ju::for_each_element(*list, [&r](const json& entry) {
            if (entry.is_object() && ju::find_member(entry, "slot")) {
                r.fill_slot(entry);
            }
        });
    }

    out.placed = r.take_placed();
    out.disabled = r.disabled();
    std::map<std::string, int> consulted = r.consulted();
    consulted.insert(fit_consulted.begin(), fit_consulted.end());
    out.signature =
        make_signature(tier, cols, rows, variant_chain, preset, consulted,
                       ju::safe_int(doc, "version", 0), template_name, template_version);
    out.ok = !out.placed.empty();
    spdlog::debug("[DefaultLayoutResolver] tier={} grid={}x{} table={} placed={} disabled={} "
                  "signature={}",
                  tier, cols, rows, variant_used, out.placed.size(), out.disabled.size(),
                  out.signature);
    return out;
}

namespace {

void add_gate(const std::string& id, std::set<std::string>& out) {
    const auto* def = id.empty() ? nullptr : find_widget_def(id);
    if (def && def->hardware_gate_subject) {
        out.insert(def->hardware_gate_subject);
    }
}

void add_candidate_subjects(const json& c, std::set<std::string>& out) {
    const Candidate cand = read_candidate(c);
    add_gate(cand.id, out);
    out.insert(cand.requires_.begin(), cand.requires_.end());
}

/// The subjects named by the capability-qualified keys of @p by_key.
void add_key_subjects(const json* by_key, std::set<std::string>& out) {
    if (!by_key || !by_key->is_object()) {
        return;
    }
    ju::for_each_member(*by_key, [&out](const std::string& key, const json&) {
        every_key_subject(key, [&out](const std::string& subject) {
            out.insert(subject);
            return true;
        });
    });
}

void add_entry_list_subjects(const json& list, std::set<std::string>& out) {
    ju::for_each_element(list, [&out](const json& entry) {
        if (!entry.is_object()) {
            return;
        }
        add_key_subjects(ju::find_member(entry, "placements"), out);
        if (!ju::find_member(entry, "slot")) {
            add_gate(ju::safe_string(entry, "id"), out);
            return;
        }
        const json* alternatives = array_member(entry, "alternatives");
        if (!alternatives) {
            return;
        }
        ju::for_each_element(*alternatives, [&out](const json& alt) {
            const json* cells = array_member(alt, "cells");
            if (!cells) {
                return;
            }
            ju::for_each_element(*cells, [&out](const json& cell) {
                // Named lists are walked once, from `candidate_lists`.
                if (const json* inline_list = array_member(cell, "candidates")) {
                    ju::for_each_element(*inline_list,
                                         [&out](const json& c) { add_candidate_subjects(c, out); });
                }
            });
        });
    });
}

} // namespace

std::vector<std::string> subjects_named_by(const json& table) {
    std::set<std::string> out;
    if (!table.is_object()) {
        return {};
    }
    if (const json* a = array_member(table, "anchors")) {
        add_entry_list_subjects(*a, out);
    }
    add_key_subjects(ju::find_member(table, "disabled"), out);
    if (const json* variants = ju::find_member(table, "variants");
        variants && variants->is_object()) {
        ju::for_each_member(*variants, [&out](const std::string&, const json& v) {
            if (v.is_array()) {
                add_entry_list_subjects(v, out);
            } else if (v.is_object()) {
                if (const json* a = array_member(v, "anchors")) {
                    add_entry_list_subjects(*a, out);
                }
                add_key_subjects(ju::find_member(v, "disabled"), out);
            }
        });
    }
    if (const json* lists = ju::find_member(table, "candidate_lists");
        lists && lists->is_object()) {
        ju::for_each_member(*lists, [&out](const std::string&, const json& list) {
            ju::for_each_element(list, [&out](const json& c) { add_candidate_subjects(c, out); });
        });
    }
    return {out.begin(), out.end()};
}

std::string arrangement_hash(const json& pages_payload) {
    std::string text;
    size_t page_count = 0;
    if (const json* pages = array_member(pages_payload, "pages")) {
        page_count = pages->size();
        ju::for_each_element(*pages, [&text](const json& page) {
            text += '[';
            if (const json* widgets = array_member(page, "widgets")) {
                ju::for_each_element(*widgets, [&text](const json& w) {
                    const std::string id = ju::safe_string(w, "id");
                    const int col = ju::safe_int(w, "col", -1);
                    const int row = ju::safe_int(w, "row", -1);
                    if (id.empty() || !ju::safe_bool(w, "enabled", true) || col < 0 || row < 0) {
                        return;
                    }
                    text += id + ',' + std::to_string(col) + ',' + std::to_string(row) + ',' +
                            std::to_string(ju::safe_int(w, "colspan", 0)) + ',' +
                            std::to_string(ju::safe_int(w, "rowspan", 0)) + ';';
                });
            }
            text += ']';
        });
    }
    text += '#' + std::to_string(page_count);

    // FNV-1a 64: stable across platforms and library versions, which a hash
    // stored in settings.json has to be.
    std::uint64_t h = 0xcbf29ce484222325ULL;
    for (unsigned char ch : text) {
        h ^= ch;
        h *= 0x100000001b3ULL;
    }
    char buf[17];
    std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
    return buf;
}

} // namespace helix::layout
