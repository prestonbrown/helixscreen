// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "layout_port.h"

#include "core/breakpoint.h"
#include "layout_manager.h"
#include "panel_widget_registry.h"

#include <algorithm>
#include <array>
#include <map>
#include <set>

namespace helix {

namespace {

// Frozen pre-v22 grid constants.
//
// These are dead values in the live grid — it derives both axes from one
// square-cell target — and exist only to reconstruct what the saved
// coordinates were counted against. Nothing here may be "kept in sync" with
// GridLayout: the whole point is that it describes a grid that no longer runs.

/// main GridLayout::GRID_DIMS, {cols, rows} per breakpoint. Six tiers, because
/// XXLarge did not exist yet and clamped onto XLarge.
constexpr int kLegacyBreakpoints = 6;
constexpr std::array<int, kLegacyBreakpoints> kLegacyCols = {6, 6, 6, 6, 8, 8};

constexpr int kLegacyTargetCellW = 160; // main TARGET_CELL_W_PX
constexpr int kLegacyMinDynamicCols = 4;
constexpr int kLegacyMaxDynamicCols = 16;
constexpr int kLegacyMinPortraitCols = 2;

/// Track step each axis of this widget may occupy, from the same registry
/// answer edit mode enforces during a drag.
std::pair<int, int> steps_for(const std::string& widget_id) {
    auto [c, r] = widget_snap_steps(widget_id);
    return {std::max(1, c), std::max(1, r)};
}

/// Map one axis's distinct boundary coordinates onto tracks, once each.
///
/// Rebuilding every widget from a shared boundary map is what keeps neighbours
/// flush. Mapping a widget's own two edges instead lets the boundary it shares
/// with the next widget round one way here and the other way there, which opens
/// a sliver between two widgets the user had touching.
std::map<int, int> map_boundaries(const std::vector<LegacyPlacement>& saved, bool column_axis,
                                  int old_n, int new_n) {
    const int cell = kTracksPerCell;

    // Every boundary any positioned widget uses, plus both grid edges.
    // A disabled widget's edges are left out: it held no space on the old grid,
    // so its stale coordinates must not move an edge an enabled widget sits on.
    std::set<int> bounds = {0, old_n};
    for (const auto& p : saved) {
        if (p.col < 0 || p.row < 0 || !p.enabled)
            continue;
        bounds.insert(column_axis ? p.col : p.row);
        bounds.insert(column_axis ? p.col + p.colspan : p.row + p.rowspan);
    }

    // A boundary may land on a half-cell track only where EVERY widget touching
    // it supports half cells on this axis. One whole-cell neighbour forces the
    // shared edge onto a cell, which is what stops the port handing a widget a
    // position edit mode would immediately refuse to give back.
    auto half_ok = [&](int b) {
        bool touched = false;
        for (const auto& p : saved) {
            if (p.col < 0 || p.row < 0 || !p.enabled)
                continue;
            const int lo = column_axis ? p.col : p.row;
            const int hi = lo + (column_axis ? p.colspan : p.rowspan);
            if (lo != b && hi != b)
                continue;
            touched = true;
            const auto [cs, rs] = steps_for(p.id);
            if ((column_axis ? cs : rs) != 1)
                return false;
        }
        return touched;
    };

    std::map<int, int> out;
    for (int b : bounds) {
        if (b <= 0) {
            out[b] = 0;
            continue;
        }
        if (b >= old_n) {
            out[b] = new_n;
            continue;
        }
        const double t = static_cast<double>(b) / old_n * new_n;
        out[b] = half_ok(b) ? static_cast<int>(t + 0.5) : static_cast<int>(t / cell + 0.5) * cell;
    }

    // A strictly increasing source must stay strictly increasing. Two
    // boundaries collapsing onto one track would hand a widget a zero span,
    // which reads downstream as "occupies nothing" rather than as a failure.
    //
    // Capped at the grid edge: more boundaries than tracks — an old grid finer
    // than the new one — would otherwise walk the tail past new_n and hand out
    // coordinates off the grid. Pinning them to the edge instead makes those
    // widgets collide and fall to auto-placement, which is the honest outcome.
    int prev = -1;
    for (auto& [b, t] : out) {
        const int step = half_ok(b) ? 1 : cell;
        if (t <= prev) {
            t = std::min(prev + step, new_n);
        }
        prev = t;
    }
    return out;
}

/// Give every seated widget at least its minimum span on each axis.
///
/// A widget scaled onto a coarser grid can map narrower than it can draw: two
/// tracks of sixteen are one and a quarter of ten, which rounds to one. It grows
/// into free tracks beside it where there are enough; otherwise it is unseated,
/// and the manager's auto-placement pass finds it a spot it fits, the same
/// per-widget fallback a collision takes.
void enforce_min_spans(std::vector<PortedPlacement>& out, int cols, int rows) {
    std::vector<int> owner(static_cast<size_t>(cols) * static_cast<size_t>(rows), -1);
    auto at = [&](int x, int y) -> int& {
        return owner[static_cast<size_t>(y) * static_cast<size_t>(cols) + static_cast<size_t>(x)];
    };
    auto stamp = [&](const PortedPlacement& p, int who) {
        for (int y = p.row; y < p.row + p.rowspan; ++y)
            for (int x = p.col; x < p.col + p.colspan; ++x)
                at(x, y) = who;
    };
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i].seated)
            stamp(out[i], static_cast<int>(i));
    }

    for (size_t i = 0; i < out.size(); ++i) {
        PortedPlacement& p = out[i];
        const auto* def = find_widget_def(p.id);
        if (!p.seated || !def)
            continue;
        for (bool column_axis : {true, false}) {
            int& origin = column_axis ? p.col : p.row;
            int& span = column_axis ? p.colspan : p.rowspan;
            const int need =
                (column_axis ? def->effective_min_colspan() : def->effective_min_rowspan()) - span;
            if (need <= 0)
                continue;
            const int lo_cross = column_axis ? p.row : p.col;
            const int hi_cross = lo_cross + (column_axis ? p.rowspan : p.colspan);
            const int axis_n = column_axis ? cols : rows;
            auto free_track = [&](int a, int c) {
                return a >= 0 && a < axis_n && (column_axis ? at(a, c) : at(c, a)) < 0;
            };
            auto run = [&](bool far_side) {
                int shortest = need;
                for (int c = lo_cross; c < hi_cross; ++c) {
                    int n = 0;
                    while (n < need && free_track(far_side ? origin + span + n : origin - 1 - n, c))
                        ++n;
                    shortest = std::min(shortest, n);
                }
                return shortest;
            };
            // Each side grows by a whole number of the widget's steps, so a
            // whole-cell widget never lands on an odd origin.
            const auto [cs, rs] = steps_for(p.id);
            const int step = column_axis ? cs : rs;
            const int far_room = (run(true) / step) * step;
            const int near_room = (run(false) / step) * step;
            const int far = std::min(far_room, need);
            const int near = std::min(near_room, ((need - far + step - 1) / step) * step);
            if (far + near < need) {
                stamp(p, -1);
                p = {p.id, -1, -1, p.colspan, p.rowspan, false};
                break;
            }
            stamp(p, -1);
            origin -= near;
            span += far + near;
            stamp(p, static_cast<int>(i));
        }
    }
}

/// Close every gap narrower than a cell left beside a seated half-cell widget.
///
/// Boundaries are mapped one at a time, so two that sat a cell apart in the old grid
/// can land a single track apart in the new one: a half-cell edge rounded one way
/// and its neighbour's whole-cell edge the other. Seated as mapped, that leaves a
/// one-track strip no widget can fill. The widget whose edge stopped short grows
/// into the strip when its span allows, and otherwise gives back the rest of a
/// cell, so what remains beside it is flush or at least a whole cell.
void close_slivers(std::vector<PortedPlacement>& out, int cols, int rows) {
    const int cell = kTracksPerCell;
    std::vector<int> owner(static_cast<size_t>(cols) * static_cast<size_t>(rows), -1);
    auto at = [&](int x, int y) -> int& {
        return owner[static_cast<size_t>(y) * static_cast<size_t>(cols) + static_cast<size_t>(x)];
    };
    auto stamp = [&](const PortedPlacement& p, int who) {
        for (int y = p.row; y < p.row + p.rowspan; ++y)
            for (int x = p.col; x < p.col + p.colspan; ++x)
                at(x, y) = who;
    };
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i].seated)
            stamp(out[i], static_cast<int>(i));
    }

    for (bool column_axis : {true, false}) {
        for (size_t i = 0; i < out.size(); ++i) {
            PortedPlacement& p = out[i];
            if (!p.seated)
                continue;
            const auto [cs, rs] = steps_for(p.id);
            if ((column_axis ? cs : rs) != 1)
                continue; // a whole-cell widget's edges are whole; the sliver is its neighbour's
            const auto* def = find_widget_def(p.id);
            int& origin = column_axis ? p.col : p.row;
            int& span = column_axis ? p.colspan : p.rowspan;
            const int lo_cross = column_axis ? p.row : p.col;
            const int hi_cross = lo_cross + (column_axis ? p.rowspan : p.colspan);
            const int axis_n = column_axis ? cols : rows;
            const int max_span =
                def ? (column_axis ? def->effective_max_colspan() : def->effective_max_rowspan())
                    : span;
            const int min_span =
                def ? (column_axis ? def->effective_min_colspan() : def->effective_min_rowspan())
                    : span;
            auto free_track = [&](int a, int c) {
                return column_axis ? at(a, c) < 0 : at(c, a) < 0;
            };
            // The free run beside one side, over every track the widget spans across.
            auto run = [&](bool far_side) {
                int shortest = axis_n;
                for (int c = lo_cross; c < hi_cross; ++c) {
                    int n = 0;
                    int a = far_side ? origin + span : origin - 1;
                    while (a >= 0 && a < axis_n && free_track(a, c)) {
                        ++n;
                        a += far_side ? 1 : -1;
                    }
                    shortest = std::min(shortest, n);
                }
                return shortest;
            };
            for (bool far_side : {true, false}) {
                const int gap = run(far_side);
                if (gap <= 0 || gap >= cell)
                    continue;
                stamp(p, -1);
                if (span + gap <= max_span) {
                    if (!far_side)
                        origin -= gap;
                    span += gap;
                } else if (span - (cell - gap) >= std::max(min_span, 1)) {
                    if (!far_side)
                        origin += cell - gap;
                    span -= cell - gap;
                }
                stamp(p, static_cast<int>(i));
            }
        }
    }
}

} // namespace

int legacy_grid_cols(int panel_w, int panel_h) {
    if (panel_w <= 0 || panel_h <= 0) {
        return 0;
    }
    // Explicit template argument: to_int() yields int32_t, which is long on the
    // xtensa toolchain, so deduction against the int literals fails there while
    // compiling clean on desktop.
    const int bp = std::clamp<int32_t>(to_int(breakpoint_for(std::min(panel_w, panel_h))), 0,
                                       kLegacyBreakpoints - 1);
    const LayoutType type = detect_layout_type(panel_w, panel_h);

    if (type == LayoutType::ULTRAWIDE) {
        return std::clamp(panel_w / kLegacyTargetCellW, kLegacyMinDynamicCols,
                          kLegacyMaxDynamicCols);
    }
    if (is_portrait_layout(type)) {
        return std::clamp(panel_w / kLegacyTargetCellW, kLegacyMinPortraitCols,
                          kLegacyMaxDynamicCols);
    }
    return kLegacyCols[static_cast<size_t>(bp)];
}

int legacy_grid_rows(const std::vector<LegacyPlacement>& saved, int cached_rows) {
    int used = 0;
    for (const auto& p : saved) {
        // A disabled widget held no rows on the old grid: a stale row below the
        // last enabled one would stretch the grid and squash the real layout.
        if (p.col < 0 || p.row < 0 || !p.enabled) {
            continue;
        }
        used = std::max(used, p.row + p.rowspan);
    }
    // The cache was a floor for widgets whose hardware gate had not yet fired,
    // never a cap: a layout taller than the cache is the layout that is real.
    return std::max({used, cached_rows, 1});
}

std::vector<PortedPlacement> port_legacy_layout(const std::vector<LegacyPlacement>& saved,
                                                int old_cols, int old_rows, int new_cols,
                                                int new_rows) {
    std::vector<PortedPlacement> out;
    out.reserve(saved.size());
    for (const auto& p : saved) {
        out.push_back({p.id, -1, -1, p.colspan, p.rowspan, false});
    }
    if (old_cols <= 0 || old_rows <= 0 || new_cols <= 0 || new_rows <= 0) {
        return out;
    }

    const auto xmap = map_boundaries(saved, true, old_cols, new_cols);
    const auto ymap = map_boundaries(saved, false, old_rows, new_rows);

    // Occupancy in tracks, so a collision is detected against what the grid will
    // actually hold rather than against the caller's intent.
    std::vector<bool> occupied(static_cast<size_t>(new_cols) * static_cast<size_t>(new_rows),
                               false);
    auto free_at = [&](int c, int r, int cs, int rs) {
        if (c < 0 || r < 0 || cs < 1 || rs < 1 || c + cs > new_cols || r + rs > new_rows) {
            return false;
        }
        for (int y = r; y < r + rs; ++y) {
            for (int x = c; x < c + cs; ++x) {
                if (occupied[static_cast<size_t>(y) * static_cast<size_t>(new_cols) +
                             static_cast<size_t>(x)]) {
                    return false;
                }
            }
        }
        return true;
    };
    auto occupy = [&](int c, int r, int cs, int rs) {
        for (int y = r; y < r + rs; ++y) {
            for (int x = c; x < c + cs; ++x) {
                occupied[static_cast<size_t>(y) * static_cast<size_t>(new_cols) +
                         static_cast<size_t>(x)] = true;
            }
        }
    };

    // Enabled widgets first: the live grid never counted a disabled one, so a
    // disabled widget is seated only in space every enabled widget left free.
    std::vector<size_t> order;
    order.reserve(saved.size());
    for (bool enabled_pass : {true, false}) {
        for (size_t i = 0; i < saved.size(); ++i) {
            if (saved[i].enabled == enabled_pass) {
                order.push_back(i);
            }
        }
    }

    for (size_t i : order) {
        const auto& in = saved[i];
        if (in.col < 0 || in.row < 0) {
            continue; // never had a position; auto-placement already owns it
        }
        const auto cx0 = xmap.find(in.col);
        const auto cx1 = xmap.find(in.col + in.colspan);
        const auto cy0 = ymap.find(in.row);
        const auto cy1 = ymap.find(in.row + in.rowspan);
        if (cx0 == xmap.end() || cx1 == xmap.end() || cy0 == ymap.end() || cy1 == ymap.end()) {
            continue;
        }

        const auto [col_step, row_step] = steps_for(in.id);
        auto ceil_to = [](int v, int step) { return ((v + step - 1) / step) * step; };
        auto floor_to = [](int v, int step) { return (v / step) * step; };

        int col = floor_to(cx0->second, col_step);
        int row = floor_to(cy0->second, row_step);
        int colspan = std::max(col_step, ceil_to(cx1->second - cx0->second, col_step));
        int rowspan = std::max(row_step, ceil_to(cy1->second - cy0->second, row_step));

        // A span wider than the grid cannot be seated at all; clamp it to the
        // grid rather than dropping the widget, then push the origin back far
        // enough to hold it. Same order as clamp_to_grid() in the manager.
        colspan = std::min(colspan, floor_to(new_cols, col_step));
        rowspan = std::min(rowspan, floor_to(new_rows, row_step));
        if (col + colspan > new_cols) {
            col = std::max(0, floor_to(new_cols - colspan, col_step));
        }
        if (row + rowspan > new_rows) {
            row = std::max(0, floor_to(new_rows - rowspan, row_step));
        }

        if (!free_at(col, row, colspan, rowspan)) {
            continue; // per-widget fallback: the manager's auto-place pass takes it
        }
        occupy(col, row, colspan, rowspan);
        out[i] = {in.id, col, row, colspan, rowspan, true};
    }
    enforce_min_spans(out, new_cols, new_rows);
    close_slivers(out, new_cols, new_rows);
    return out;
}

} // namespace helix
