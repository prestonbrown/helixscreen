// SPDX-License-Identifier: GPL-3.0-or-later
#include "callout_presenter.h"

#include "ui_plate_glow.h"

#include "plate_glow.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <string>

namespace helix::ui {

namespace {

/// How far the plate's haze rises, as a share of the plate's pictured width.
constexpr float kPlateHazeRise = 0.55f;

/// A soft disc's radius, as a share of the picture's width.
constexpr float kDiscRadiusShare = 0.15f;
/// How far a window wash carries from its source, as a share of the picture's longer side.
constexpr float kWashReachShare = 0.9f;
/// Chamber heat fills its windows evenly; a light falls away from where it sits.
constexpr float kChamberWashFloor = 0.5f;
constexpr float kChamberWashPeak = 150.f;
constexpr float kLightWashFloor = 0.15f;
constexpr float kLightWashPeak = 235.f;

constexpr uint32_t kFnvBasis = 2166136261u;

uint32_t hash_int(uint32_t h, int v) {
    return (h ^ static_cast<uint32_t>(v)) * 16777619u;
}

uint32_t hash_quad(uint32_t h, const GlowQuad& q) {
    for (const CalloutPoint& p : q)
        h = hash_int(hash_int(h, p.x), p.y);
    return h;
}

const CalloutPresenter::Chip* part_for(const CalloutPresenter::Parts& parts, CalloutKind kind) {
    for (const auto& c : parts.chips)
        if (c.kind == kind)
            return &c;
    if (parts.toolhead && parts.toolhead->kind == kind)
        return &*parts.toolhead;
    return nullptr;
}

/// The layout's input as the area stands, without its chips. An area with no
/// size yet leaves area_w or area_h at 0.
CalloutLayoutInput layout_input(const CalloutPresenter::Parts& parts, const ImageRegions* regions,
                                int natural_w, int natural_h,
                                const CalloutPresenter::Config& config) {
    const bool has_row = parts.row && parts.layer && lv_obj_get_parent(parts.row);
    CalloutLayoutInput in;
    if (has_row && config.offer_row) {
        in.row.w = lv_obj_get_content_width(lv_obj_get_parent(parts.row));
        in.row.gap = config.row_gap;
        in.row.taken =
            lv_obj_is_hidden(parts.row) ? 0 : lv_obj_get_height(parts.row) + config.row_gap;
    }
    in.area_w = lv_obj_get_content_width(parts.area);
    in.area_h = lv_obj_get_content_height(parts.area);
    in.single_cell = config.single_cell;
    if (in.area_w <= 0 || in.area_h <= 0)
        return in;
    in.tagged = regions != nullptr;
    in.image_w = regions ? regions->src_w : natural_w;
    in.image_h = regions ? regions->src_h : natural_h;
    in.chip_h = config.chip_h;
    in.compact_chip_h = config.compact_chip_h;
    in.gap = config.gap;
    in.min_line = config.min_line;
    in.leader_min_distance = config.leader_min_distance;
    if (config.chips_in_padding)
        in.edge_pad = std::min(lv_obj_get_style_pad_left(parts.area, LV_PART_MAIN),
                               lv_obj_get_style_pad_right(parts.area, LV_PART_MAIN));

    return in;
}

/// The whole decision for `parts` on `in`: which mode, and where everything goes.
CalloutLayout solve(const CalloutPresenter::Parts& parts, const ImageRegions* regions,
                    CalloutLayoutInput& in, const CalloutPresenter::Config& config) {
    using Chip = CalloutPresenter::Chip;
    CalloutLayout out;
    const auto anchor = [&](CalloutKind k) -> std::optional<NormPoint> {
        return regions ? region_anchor(*regions, k) : std::nullopt;
    };
    // The mode pass sheds by the phase's rule in both lists: the engine erases
    // a shed kind from budget and active alike, so an active chip never lands
    // without budgeted room.
    for (const Chip& c : parts.chips) {
        if (c.in_budget)
            in.budget.push_back({c.kind, c.w_budget, anchor(c.kind), c.budget_expendable,
                                 c.w_budget_unlabeled, c.h, c.w_compact_budget, c.h_compact,
                                 c.w_row_budget, c.w_row_plain_budget});
        if (c.active)
            in.active.push_back({c.kind, c.w_full, anchor(c.kind), c.budget_expendable,
                                 c.w_full_unlabeled, c.h, c.w_compact, c.h_compact, c.w_row,
                                 c.w_row_plain});
    }
    out = compute_callout_layout(in);
    if (spdlog::should_log(spdlog::level::trace)) {
        int widest = 0;
        std::string widths;
        for (const auto& c : in.budget) {
            widest = std::max(widest, c.w);
            widths += fmt::format(" {}:{}/{}/{}/{}", static_cast<int>(c.kind), c.w, c.w_unlabeled,
                                  c.w_row, c.w_compact);
        }
        spdlog::trace(
            "[CalloutPresenter] area {}x{}, row {} gap {} taken {}, chip gap {} line {} h {}/{}, "
            "image {}x{} at {},{}, "
            "widest budget chip {}, mode {}, budget kind:w/unlabeled/row/compact{}",
            in.area_w, in.area_h, in.row.w, in.row.gap, in.row.taken, in.gap, in.min_line,
            in.chip_h, in.compact_chip_h, out.image.w, out.image.h, out.image.x, out.image.y,
            widest, static_cast<int>(out.mode), widths);
    }
    if (out.mode == CalloutMode::Pinned) {
        // The budget decided the mode; the chips placed on the picture are
        // compact. Without the budget the second pass cannot pick another mode.
        in.budget.clear();
        in.chip_h = config.compact_chip_h;
        in.active.clear();
        for (const Chip& c : parts.chips)
            if (c.active)
                in.active.push_back(
                    {c.kind, c.w_compact, anchor(c.kind), c.expendable, 0, c.h_compact});
        if (parts.toolhead)
            in.toolhead = CalloutChipIn{parts.toolhead->kind, parts.toolhead->w_compact,
                                        anchor(parts.toolhead->kind)};
        const bool unlabeled = out.unlabeled;
        out = compute_callout_layout(in);
        out.unlabeled = unlabeled;
    } else if (!callout_mode_is_compact(out.mode)) {
        // The mode stays fixed for the phase: a shed chip whose reading turns
        // unusual docks into the room the line mode left free instead of
        // relayouting the picture. With no free room it stays off: dock_free's
        // fallback row would land on the band's chips.
        for (auto it = out.dropped.begin(); it != out.dropped.end();) {
            const Chip* part = part_for(parts, *it);
            std::vector<CalloutChipOut> placed = out.chips;
            if (!part || !part->active || part->expendable ||
                !callout::detail::dock_free(in, out.image,
                                            {{part->kind, part->w_full, std::nullopt, false,
                                              part->w_full_unlabeled, part->h}},
                                            placed)) {
                ++it;
                continue;
            }
            out.chips = std::move(placed);
            it = out.dropped.erase(it);
        }
    }
    spdlog::trace("[CalloutPresenter] placed {} chips, chip_h {}", out.chips.size(), in.chip_h);
    return out;
}

bool rects_overlap(const CalloutRect& a, const CalloutRect& b) {
    return a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h;
}

const CalloutChipOut* placed_chip(const CalloutLayout& l, CalloutKind kind) {
    for (const auto& c : l.chips)
        if (c.kind == kind)
            return &c;
    return nullptr;
}

} // namespace

bool CalloutPresenter::can_grow(const Parts& now, const Parts& grown, CalloutKind kind,
                                const ImageRegions* regions, int natural_w, int natural_h,
                                const Config& config) const {
    if (!now.area)
        return false;
    CalloutLayoutInput in = layout_input(now, regions, natural_w, natural_h, config);
    if (in.area_w <= 0 || in.area_h <= 0)
        return false;
    CalloutLayoutInput tall_in = in;
    const CalloutLayout base = solve(now, regions, in, config);
    const CalloutLayout tall = solve(grown, regions, tall_in, config);
    const CalloutChipOut* chip = placed_chip(tall, kind);
    if (!chip || tall.mode != base.mode || tall.unlabeled != base.unlabeled ||
        tall.row_plain != base.row_plain || tall.row_h != base.row_h ||
        tall.toolhead_merged != base.toolhead_merged || tall.dropped != base.dropped ||
        tall.chips.size() != base.chips.size() || tall.image.x != base.image.x ||
        tall.image.y != base.image.y || tall.image.w != base.image.w ||
        tall.image.h != base.image.h)
        return false;
    // A row's chips are placed in the row, whose height row_h already held.
    if (tall.mode != CalloutMode::RowBelow &&
        (chip->rect.y < 0 || chip->rect.y + chip->rect.h > in.area_h ||
         chip->rect.x < -in.edge_pad || chip->rect.x + chip->rect.w > in.area_w + in.edge_pad))
        return false;
    for (const CalloutChipOut& other : tall.chips) {
        if (other.kind == kind)
            continue;
        const CalloutChipOut* before = placed_chip(base, other.kind);
        if (!before || before->rect.w != other.rect.w || before->rect.h != other.rect.h ||
            rects_overlap(chip->rect, other.rect))
            return false;
    }
    return true;
}

bool CalloutPresenter::place_image(lv_obj_t* img, const CalloutRect* moved) {
    if (!img)
        return false;
    const int32_t x = moved ? moved->x : 0;
    const int32_t y = moved ? moved->y : 0;
    const int32_t w = moved ? moved->w : LV_PCT(100);
    const int32_t h = moved ? moved->h : LV_PCT(100);
    if (lv_obj_get_style_x(img, LV_PART_MAIN) == x && lv_obj_get_style_y(img, LV_PART_MAIN) == y &&
        lv_obj_get_style_width(img, LV_PART_MAIN) == w &&
        lv_obj_get_style_height(img, LV_PART_MAIN) == h)
        return false;
    // DECLARATIVE_OK: measured callout layout
    lv_obj_set_pos(img, x, y);
    // DECLARATIVE_OK: measured callout layout
    lv_obj_set_size(img, w, h);
    return true;
}

CalloutLayout CalloutPresenter::apply(const Parts& parts, const ImageRegions* regions,
                                      int natural_w, int natural_h, const Config& config) {
    image_changed_ = false;
    const Chip* probe_part = nullptr;
    for (const auto& c : parts.chips)
        if (c.chip) {
            probe_part = &c;
            break;
        }
    if (!parts.area || !probe_part)
        return {};

    const bool has_row = parts.row && parts.layer && lv_obj_get_parent(parts.row);
    if (has_row) {
        // The row's visibility follows the mode subject at once, the area's
        // size only at the next layout: settle it before reading either.
        lv_obj_update_layout(parts.area);
    }
    CalloutLayoutInput in = layout_input(parts, regions, natural_w, natural_h, config);
    if (in.area_w <= 0 || in.area_h <= 0) {
        image_changed_ = place_image(parts.image, nullptr);
        if (has_row)
            home_chips(parts, CalloutMode::ImageOnly);
        return {};
    }
    const CalloutLayout out = solve(parts, regions, in, config);

    // A moved or shrunk image leaves the container's contain-fit rect.
    const CalloutRect fit = fit_image(in.area_w, in.area_h, in.image_w, in.image_h);
    const bool fitted = out.image.x == fit.x && out.image.y == fit.y && out.image.w == fit.w &&
                        out.image.h == fit.h;
    image_changed_ = place_image(parts.image, fitted ? nullptr : &out.image);

    for (const Chip& c : parts.chips)
        place_glow(c, regions, out.image);
    if (has_row) {
        home_chips(parts, out.mode);
        // The strip stands at its tallest budget chip, whichever chips show, so
        // the area under the picture keeps one height.
        if (out.mode == CalloutMode::RowBelow &&
            lv_obj_get_style_height(parts.row, LV_PART_MAIN) != out.row_h) {
            // DECLARATIVE_OK: measured callout layout
            lv_obj_set_height(parts.row, out.row_h);
        }
    }
    const bool compact = callout_mode_is_compact(out.mode);
    for (const CalloutChipOut& c : out.chips) {
        if (const Chip* part = part_for(parts, c.kind)) {
            place_line(c, *part);
            place_chip(c, *part, compact, out.mode == CalloutMode::RowBelow && out.row_plain);
        }
    }
    return out;
}

void CalloutPresenter::place_glow(const Chip& part, const ImageRegions* regions,
                                  const CalloutRect& image) {
    if (!part.glow || !part.glowing)
        return;
    const auto k = static_cast<size_t>(part.kind);
    if (k >= glow_key_.size())
        return;
    if (!regions || (part.kind != CalloutKind::Bed && !region_anchor(*regions, part.kind))) {
        // This picture has no place for the glow; the last one's mask would sit on top of it.
        if (glow_key_[k] != 0) {
            plate_glow_set_mask(part.glow, {});
            glow_key_[k] = 0;
        }
        return;
    }
    const ImageRegions& r = *regions;
    using callout::detail::px;
    const auto to_px = [&](NormPoint p) {
        return CalloutPoint{px(p.x, image.x, image.w), px(p.y, image.y, image.h)};
    };
    // A rebuilt widget starts with no mask, whatever geometry it inherits.
    const auto is_current = [&](uint32_t key) {
        return lv_image_get_src(part.glow) && key == glow_key_[k];
    };
    // A mask that could not be allocated leaves the key unset, so the next layout retries.
    const auto show = [&](uint32_t key, const PlateGlowMask& mask) {
        glow_key_[k] = plate_glow_set_mask(part.glow, mask) ? key : 0;
    };

    if (part.kind == CalloutKind::Bed) {
        // The plate's quad as pictured, with the haze rising into the picture
        // above it but never past the picture's top.
        GlowQuad quad{};
        const auto norm = plate_quad(r);
        int top = image.y + image.h, left = image.x + image.w, right = image.x;
        for (size_t i = 0; i < quad.size(); ++i) {
            quad[i] = to_px(norm[i]);
            top = std::min(top, quad[i].y);
            left = std::min(left, quad[i].x);
            right = std::max(right, quad[i].x);
        }
        const int rise =
            std::clamp(int(float(right - left) * kPlateHazeRise), 0, std::max(0, top - image.y));
        uint32_t key = hash_quad(kFnvBasis, quad);
        key = hash_int(key, rise);
        if (!is_current(key))
            show(key, render_plate_glow(quad, rise));
        return;
    }

    const CalloutPoint source = to_px(*region_anchor(r, part.kind));
    uint32_t key = hash_int(hash_int(kFnvBasis, source.x), source.y);

    const bool washes = part.kind == CalloutKind::Chamber || part.kind == CalloutKind::Light;
    if (washes && !r.windows.empty()) {
        const auto to_quads = [&](const std::vector<std::array<NormPoint, 4>>& norms) {
            std::vector<GlowQuad> out;
            out.reserve(norms.size());
            for (const auto& norm : norms) {
                GlowQuad q{};
                for (size_t i = 0; i < q.size(); ++i)
                    q[i] = to_px(norm[i]);
                key = hash_quad(key, q);
                out.push_back(q);
            }
            return out;
        };
        const std::vector<GlowQuad> quads = to_quads(r.windows);
        // A marker between the lists, so a quad moving from one to the other re-renders.
        key = hash_int(key, -1);
        const std::vector<GlowQuad> cutouts = to_quads(r.cutouts);
        if (is_current(key)) {
            return;
        }
        const float reach = float(std::max(image.w, image.h)) * kWashReachShare;
        const bool chamber = part.kind == CalloutKind::Chamber;
        show(key,
             render_region_glow(quads, source, reach, chamber ? kChamberWashFloor : kLightWashFloor,
                                chamber ? kChamberWashPeak : kLightWashPeak, cutouts));
        return;
    }

    const int radius = int(float(image.w) * kDiscRadiusShare);
    key = hash_int(key, radius);
    if (!is_current(key))
        show(key, render_disc_glow(source, radius));
}

void CalloutPresenter::place_line(const CalloutChipOut& c, const Chip& part) {
    const auto k = static_cast<size_t>(c.kind);
    if (!part.line || k >= line_pts_.size())
        return;
    // A chip over its own point draws no leader; the home layer shows every
    // line in a line mode, so an empty one is how it draws nothing.
    if (!c.has_line) {
        if (lv_line_get_point_count(part.line) != 0) {
            // DECLARATIVE_OK: measured callout layout
            lv_line_set_points(part.line, line_pts_[k].data(), 0);
        }
        return;
    }
    auto& pts = line_pts_[k];
    const auto v = [](int n) { return static_cast<lv_value_precise_t>(n); };
    const std::array<lv_point_precise_t, 3> want = {
        {{v(c.line_x0), v(c.line_y0)}, {v(c.line_xm), v(c.line_ym)}, {v(c.line_x1), v(c.line_y1)}}};
    const bool same =
        lv_line_get_points(part.line) == pts.data() &&
        lv_line_get_point_count(part.line) == pts.size() &&
        std::equal(pts.begin(), pts.end(), want.begin(),
                   [](const auto& p, const auto& q) { return p.x == q.x && p.y == q.y; });
    if (!same) {
        pts = want;
        // DECLARATIVE_OK: measured callout layout
        lv_line_set_points(part.line, pts.data(), pts.size());
    }
}

void CalloutPresenter::home_chips(const Parts& parts, CalloutMode mode) {
    lv_obj_t* home = mode == CalloutMode::RowBelow ? parts.row : parts.layer;
    const auto move = [home](lv_obj_t* chip) {
        if (chip && lv_obj_get_parent(chip) != home) {
            // DECLARATIVE_OK: the row-below mode carries the chips out of the picture's card
            lv_obj_set_parent(chip, home);
        }
    };
    for (const Chip& c : parts.chips)
        move(c.chip);
    if (parts.toolhead)
        move(parts.toolhead->chip);
}

void CalloutPresenter::place_chip(const CalloutChipOut& c, const Chip& part, bool compact,
                                  bool plain) {
    lv_obj_t* obj = part.chip;
    if (!obj)
        return;
    // Temperatures relayout every tick while heating; an unchanged chip is
    // not rewritten, since every style write invalidates it.
    if (lv_obj_get_style_x(obj, LV_PART_MAIN) != c.rect.x ||
        lv_obj_get_style_y(obj, LV_PART_MAIN) != c.rect.y) {
        // DECLARATIVE_OK: measured callout layout
        lv_obj_set_pos(obj, c.rect.x, c.rect.y);
    }
    if (lv_obj_get_style_width(obj, LV_PART_MAIN) != c.rect.w) {
        // DECLARATIVE_OK: measured callout layout
        lv_obj_set_width(obj, c.rect.w);
    }
    // The label keeps its content width up to what the icons leave, so a
    // chip clamped narrower than its text ends in dots instead of spilling.
    lv_obj_t* label = lv_obj_find_by_name(obj, "chip_text");
    const int chrome_w = lv_obj_get_style_pad_left(obj, LV_PART_MAIN) +
                         lv_obj_get_style_pad_right(obj, LV_PART_MAIN) +
                         2 * lv_obj_get_style_border_width(obj, LV_PART_MAIN);
    // A plain row's heater measured its width without the status glyph.
    const int glyph = plain ? std::max(0, part.w_row - part.w_row_plain) : 0;
    const int around_text =
        chrome_w + part.icons - glyph + lv_obj_get_style_pad_column(obj, LV_PART_MAIN);
    const int label_max =
        std::max(0, c.rect.w - (compact ? chrome_w + part.icons_compact : around_text));
    if (label && lv_obj_get_style_max_width(label, LV_PART_MAIN) != label_max) {
        // DECLARATIVE_OK: measured callout layout
        lv_obj_set_style_max_width(label, label_max, 0);
    }
}

} // namespace helix::ui
