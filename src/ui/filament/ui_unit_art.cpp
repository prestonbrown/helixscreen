// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_unit_art.h"

#include "ui_swatch.h"
#include "ui_utils.h"

#include "ams_lane_state.h"
#include "ams_types.h"
#include "ams_unit_shell.h"
#include "baked_art.h"
#include "core/data_root_resolver.h"
#include "core/update_queue.h"
#include "display_settings_manager.h"
#include "helix-xml/src/xml/lv_xml.h"
#include "helix-xml/src/xml/lv_xml_parser.h"
#include "helix-xml/src/xml/lv_xml_utils.h"
#include "helix-xml/src/xml/lv_xml_widget.h"
#include "helix-xml/src/xml/parsers/lv_xml_obj_parser.h"
#include "image_cache_env.h"
#include "lv_draw_buf_guard.h"
#include "lvgl/src/misc/cache/instance/lv_image_cache.h"
#include "memory_monitor.h"
#include "settings_manager.h"
#include "theme_manager.h"
#include "ui/opa_pulse.h"
#include "unit_art_geometry.h"
#include "unit_art_internal.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <image/lv_image_decoder_private.h>
#include <string>
#include <vector>

namespace helix::ui {

using namespace unit_art_detail;

namespace {

constexpr uint64_t kFnvPrime = 1099511628211ull;
constexpr int kGlowPeakAlpha = 150;
constexpr int kChamberSpreadDivisor = 24; ///< blur radius is the short side over this
constexpr int kChamberSpreadGain = 2;     ///< lifts the blur so it reaches past the lanes
constexpr OpaPulse kGlowPulse{110, LV_OPA_COVER, 2000};
constexpr uint32_t kCarriageSlideMs = 600;
/// What the drawings may hold of decoded layers between flat images: room for one full-size
/// drawing (a four-lane CFS holds about 4.9 MB).
constexpr size_t kDecodedLayerBudgetBytes = 8u * 1024u * 1024u;

/// One blur pass over @p lines lines of @p line_len samples. @p step separates the samples of
/// a line and @p line_step the lines, so the same pass runs along rows and along columns.
void box_blur(std::vector<uint8_t>& px, int line_len, int lines, int step, int line_step,
              int radius) {
    std::vector<uint8_t> line(static_cast<size_t>(line_len));
    for (int l = 0; l < lines; ++l) {
        uint8_t* first = px.data() + static_cast<size_t>(l) * static_cast<size_t>(line_step);
        for (int i = 0; i < line_len; ++i)
            line[static_cast<size_t>(i)] = first[i * step];
        int sum = 0;
        for (int i = -radius; i <= radius; ++i)
            sum += line[static_cast<size_t>(std::clamp(i, 0, line_len - 1))];
        for (int i = 0; i < line_len; ++i) {
            first[i * step] = static_cast<uint8_t>(sum / (2 * radius + 1));
            sum += line[static_cast<size_t>(std::min(i + radius + 1, line_len - 1))];
            sum -= line[static_cast<size_t>(std::max(i - radius, 0))];
        }
    }
}

void draw_ghost_rim(lv_event_t* e);
void draw_sensor_faults(lv_event_t* e);

/// A layer of @p data's drawing showing the PNG at @p path, decoded when a flat image needs it.
lv_obj_t* add_layer(ArtData* data, lv_obj_t* parent, const std::string& path) {
    lv_obj_t* image = lv_image_create(parent);
    lv_obj_set_size(image, lv_pct(100), lv_pct(100));
    lv_obj_center(image);
    lv_image_set_inner_align(image, LV_IMAGE_ALIGN_CONTAIN);
    lv_image_set_src(image, path.c_str());
    lv_obj_set_clickable(image, false);
    data->decoded.push_back({image, path, nullptr});
    return image;
}

/// A white mask the widget fills with one live color: a lane's filament.
lv_obj_t* add_tint_layer(ArtData* data, lv_obj_t* parent, const std::string& path,
                         const std::string& name) {
    lv_obj_t* image = add_layer(data, parent, path);
    lv_obj_set_name(image, name.c_str());
    // DECLARATIVE_OK: the tint's colour is per-widget live data.
    lv_obj_set_style_image_recolor_opa(image, LV_OPA_COVER, LV_PART_MAIN);
    return image;
}

/// The drawing's layer at @p depth from its PNG under @p stem (relative to the asset root). When
/// the user colored a region it bakes, the layer is that image with the regions recolored inside
/// its own outline (baked_art_fill_regions), so the drawing keeps its edges whatever the colors.
lv_obj_t* add_depth_layer(ArtData* data, lv_obj_t* layers, const std::string& stem,
                          const std::vector<UnitColorLayer>& regions, UnitArtDepth depth,
                          const char* name) {
    const std::string file = stem + (depth == UnitArtDepth::Back ? "_back.png" : "_front.png");
    lv_obj_t* image = nullptr;
    if (std::any_of(regions.begin(), regions.end(),
                    [depth](const UnitColorLayer& layer) { return layer.depth == depth; })) {
        BakedPixels body = baked_art_decode(file, "UnitArt");
        if (body.w > 0) {
            baked_art_fill_regions(body, stem, regions, depth, "UnitArt");
            lv_draw_buf_t* buf = baked_art_copy(body);
            if (buf) {
                image = lv_image_create(layers);
                lv_obj_set_size(image, lv_pct(100), lv_pct(100));
                lv_obj_center(image);
                lv_image_set_inner_align(image, LV_IMAGE_ALIGN_CONTAIN);
                lv_image_set_src(image, buf);
                lv_obj_set_clickable(image, false);
                free_with(image, buf);
            }
        }
    }
    if (!image)
        image = add_layer(data, layers, helix::asset_component_uri(file));
    lv_obj_set_name(image, name);
    return image;
}

void set_lane_visible(lv_obj_t* image, bool visible) {
    // DECLARATIVE_OK: per-lane state with no subject behind it.
    if (visible)
        lv_obj_set_hidden(image, false);
    else
        lv_obj_set_hidden(image, true);
}

} // namespace

void unit_art_detail::build_layers(lv_obj_t* art, ArtData* data, const tray::UnitShell* shell,
                                   int lane_count, const std::vector<UnitColorLayer>& regions) {
    // The old children are deleted asynchronously and may draw once more, so each old buffer
    // goes with the child that shows it: the masks with the lane stacks under layers.
    free_with(data->flat, data->flat_buf);
    free_with(data->glow, data->glow_buf);
    free_with(data->carriage_flat, data->carriage_buf);
    for (LaneImages& lane : data->lanes) {
        free_with(data->layers, lane.mask);
        free_with(data->layers, lane.checks_buf);
    }
    for (DecodedLayer& layer : data->decoded)
        free_with(data->layers, layer.buf);
    data->decoded.clear();
    for (LaneSpin& spin : data->spins)
        free_spin(spin);
    data->spins.clear();
    // Runs under subject observers, where a synchronous delete corrupts the event batch.
    helix::ui::safe_clean_children(art);
    data->flat_key = 0;
    data->front = nullptr;
    data->glow = nullptr;
    data->glow_key = 0;
    data->press = nullptr;
    data->carriage = nullptr;
    data->carriage_flat = nullptr;
    data->carriage_gate = 0;
    data->carriage_placed = false;
    data->lanes.clear();
    data->track = tray::unit_shell_carriage(*shell, lane_count);
    data->layers = lv_obj_create(art);
    lv_obj_remove_style_all(data->layers);
    lv_obj_set_size(data->layers, lv_pct(100), lv_pct(100));
    lv_obj_set_clickable(data->layers, false);
    data->flat = lv_image_create(art);
    lv_obj_set_size(data->flat, lv_pct(100), lv_pct(100));
    lv_obj_set_clickable(data->flat, false);
    lv_obj_set_hidden(data->flat, true);
    // A development comparison of the two feeder drawings, fixed for the process's life.
    static const FeederLook look = parse_feeder_look(std::getenv("HELIX_UNIT_ART_FEEDER"));
    const std::string art_stem = unit_art_base_stem(*shell, lane_count, data->tier, look);
    const std::string base = helix::asset_component_uri(art_stem);
    // The stub look frames its own body, which the spool look's geometry does not describe.
    data->geom = shell->has_stub_art && look == FeederLook::Stubs
                     ? nullptr
                     : tray::unit_art_geometry(shell->id, lane_count);
    // Back to front: the back layer, then each lane's stack in the order the bake painted
    // them (UnitArtGeom::lane_at, farthest first), then the front layer. A lane's glow stands
    // just behind its spool and its dim just in front of it, so whatever stands nearer covers
    // both as it covers the spool.
    add_depth_layer(data, data->layers, art_stem, regions, UnitArtDepth::Back, "back");
    const bool stacks = data->geom != nullptr; // a drawing with spools bakes a stack per lane
    const bool marked = stacks && data->tier == UnitArtTier::Full;
    data->lanes.resize(static_cast<size_t>(lane_count));
    data->spins.resize(static_cast<size_t>(lane_count));
    data->base = base;
    for (int pos = 0; pos < lane_count; ++pos) {
        const int drawn = data->geom ? data->geom->lane_at(pos) : pos;
        const int lane = drawn >= 0 && drawn < lane_count ? drawn : pos;
        const std::string stem = base + "_lane" + std::to_string(lane);
        const std::string name = "lane" + std::to_string(lane);
        LaneImages images{};
        if (marked) {
            images.glow = add_layer(data, data->layers, stem + "_glow.png");
            lv_obj_set_name(images.glow, (name + "_glow").c_str());
            set_lane_visible(images.glow, false);
        }
        if (stacks) {
            images.body = add_layer(data, data->layers, stem + "_body.png");
            lv_obj_set_name(images.body, (name + "_body").c_str());
        }
        images.color = add_tint_layer(data, data->layers, stem + ".png", name + "_tint");
        // Filled at the widget's size once a translucent filament needs it.
        images.checks = lv_image_create(data->layers);
        lv_obj_set_size(images.checks, lv_pct(100), lv_pct(100));
        lv_obj_set_clickable(images.checks, false);
        lv_obj_set_name(images.checks, (name + "_checks").c_str());
        set_lane_visible(images.checks, false);
        images.shade = add_layer(data, data->layers, stem + "_shade.png");
        lv_obj_set_name(images.shade, (name + "_shade").c_str());
        if (marked && data->geom->silhouettes) {
            images.dim = add_layer(data, data->layers, stem + "_silhouette.png");
            lv_obj_set_name(images.dim, (name + "_dim").c_str());
            set_lane_visible(images.dim, false);
        }
        if (marked) {
            // A ghost's dashed rim, in the lane's own place in the depth: nearer lanes cover it.
            images.rim = lv_obj_create(data->layers);
            lv_obj_remove_style_all(images.rim);
            lv_obj_set_size(images.rim, lv_pct(100), lv_pct(100));
            lv_obj_set_clickable(images.rim, false);
            lv_obj_set_name(images.rim, (name + "_rim").c_str());
            lv_obj_set_user_data(images.rim, reinterpret_cast<void*>(static_cast<intptr_t>(lane)));
            lv_obj_add_event_cb(images.rim, draw_ghost_rim, LV_EVENT_DRAW_MAIN, nullptr);
            set_lane_visible(images.rim, false);
        }
        data->lanes[static_cast<size_t>(lane)] = images;
    }
    data->front =
        add_depth_layer(data, data->layers, art_stem, regions, UnitArtDepth::Front, "front");
    if (data->geom && data->tier == UnitArtTier::Full) {
        // A faulted sensor shows over everything it is drawn in.
        lv_obj_t* faults = lv_obj_create(data->layers);
        lv_obj_remove_style_all(faults);
        lv_obj_set_size(faults, lv_pct(100), lv_pct(100));
        lv_obj_set_clickable(faults, false);
        lv_obj_set_name(faults, "sensor_faults");
        lv_obj_add_event_cb(faults, draw_sensor_faults, LV_EVENT_DRAW_MAIN, nullptr);
    }
    if (data->track) {
        data->carriage = add_layer(data, data->layers, base + "_carriage.png");
        data->carriage_flat = lv_image_create(art);
        lv_obj_set_size(data->carriage_flat, lv_pct(100), lv_pct(100));
        lv_obj_set_clickable(data->carriage_flat, false);
        lv_obj_set_hidden(data->carriage_flat, true);
    }
    data->built_id = shell->id;
    data->built_lanes = lane_count;
    data->built_colors = unit_color_layers_key(regions);
}

namespace {

constexpr lv_opa_t kDimOpa = 150;         ///< how far a missing bay's spool fades into the card
constexpr lv_opa_t kGhostAlpha = 110;     ///< how opaque a ghost spool is drawn
constexpr lv_opa_t kGhostGray = 70;       ///< how much of its color a ghost keeps against gray
constexpr lv_opa_t kSensorFaultOpa = 225; ///< how strongly a faulted sensor's region reddens
constexpr lv_opa_t kSensorSeenOpa = 110;  ///< the subtle tint of a sensor that sees filament

/// Color a lane's stack. A lane with no silhouette of its own dims by fading each layer of its
/// stack toward the card, which over an opaque pixel is the card laid over it at kDimOpa.
void apply_lane_colors(LaneImages& lane) {
    const bool fade = lane.mark.dim && !lane.dim;
    const lv_color_t card = theme_manager_get_color("card_bg");
    // A ghost keeps a trace of its color, grayed, and is see-through: what stands behind it
    // shows.
    const lv_color_t gray =
        lv_color_mix(theme_manager_get_color("text_muted"), lane.filament, kGhostGray);
    const lv_color_t filament = lane.mark.ghost ? gray
                                : fade          ? lv_color_mix(card, lane.filament, kDimOpa)
                                                : lane.filament;
    // DECLARATIVE_OK: each lane's colour is per-widget live data.
    lv_obj_set_style_image_recolor(lane.color, filament, LV_PART_MAIN);
    for (lv_obj_t* layer : {lane.body, lane.shade}) {
        if (!layer)
            continue;
        // DECLARATIVE_OK: a missing bay fades into the card it stands on.
        lv_obj_set_style_image_recolor(layer, card, LV_PART_MAIN);
        lv_obj_set_style_image_recolor_opa(layer, fade ? kDimOpa : LV_OPA_TRANSP, LV_PART_MAIN);
    }
    for (lv_obj_t* layer : {lane.body, lane.color, lane.checks, lane.shade}) {
        if (layer)
            // DECLARATIVE_OK: per-lane state with no subject behind it.
            lv_obj_set_style_image_opa(layer, lane.mark.ghost ? kGhostAlpha : LV_OPA_COVER,
                                       LV_PART_MAIN);
    }
    // A bay with no spool draws none: its spool, filament and shading all go.
    if (lane.body)
        set_lane_visible(lane.body, !lane.mark.absent);
    set_lane_visible(lane.color, lane.filled && !lane.mark.absent);
    if (lane.checks)
        set_lane_visible(lane.checks, lane.filled && lane.translucent && lane.checks_buf &&
                                          !lane.mark.absent && !lane.mark.ghost);
    set_lane_visible(lane.shade, lane.filled && !lane.mark.absent);
}

/// The lanes' marks, folded into the flat image's key so a new mark builds a new image.
uint64_t marks_key(const ArtData* data) {
    uint64_t key = 0x9e3779b97f4a7c15ull;
    for (const LaneImages& lane : data->lanes) {
        key = (key ^ (lane.mark.glow ? lv_color_to_u32(lane.mark.color) + 1u : 0u)) * kFnvPrime;
        key = (key ^ (lane.mark.dim ? 1u : 0u)) * kFnvPrime;
        key = (key ^ (lane.mark.absent ? 2u : 0u) ^ (lane.mark.ghost ? 4u : 0u) ^
               (lane.mark.prep_fault ? 8u : 0u)) *
              kFnvPrime;
    }
    key = (key ^ lv_color_to_u32(theme_manager_get_color("card_bg"))) * kFnvPrime;
    return key;
}

/// Where the drawing stands in a widget @p w by @p h: it is contained and centered.
/// Draws rims round both of @p lane's spool's flanges in @p a, the drawing's area, each
/// flange's disc of radius 1 in the lane's (ey, ez) basis: dashed and muted, or @p solid
/// and bright.
void draw_flange_rims(lv_layer_t* layer, const lv_area_t& a, const ArtData* data, int lane,
                      bool solid) {
    const Content c = content_of(data, lv_area_get_width(&a), lv_area_get_height(&a));
    const tray::ArtLaneGeom& g = data->geom->lane[lane];
    float fx = g.near_x, fy = g.near_y;
    const auto at = [&](float t) {
        const float sx = fx + g.ey_x * std::cos(t) + g.ez_x * std::sin(t);
        const float sy = fy + g.ey_y * std::cos(t) + g.ez_y * std::sin(t);
        return lv_point_precise_t{(lv_value_precise_t)(a.x1 + c.x + sx * c.w),
                                  (lv_value_precise_t)(a.y1 + c.y + sy * c.w)};
    };
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = theme_manager_get_color(solid ? "text" : "text_muted");
    line.width = solid ? 2 : c.w > 300 ? 2 : 1;
    line.round_start = line.round_end = true;
    constexpr int kDashes = 18;
    constexpr int kSteps = 3; // per dash, so a dash follows the curve
    for (const auto& [x, y] : {std::pair{g.far_x, g.far_y}, std::pair{g.near_x, g.near_y}}) {
        fx = x;
        fy = y;
        for (int d = 0; d < kDashes; ++d) {
            const float t0 = 2.0f * 3.14159265f * (float)d / kDashes;
            // Half the period, dash then gap; a solid rim fills the whole period.
            const float span = (solid ? 2.0f : 1.0f) * 3.14159265f / kDashes;
            for (int k = 0; k < kSteps; ++k) {
                line.p1 = at(t0 + span * (float)k / kSteps);
                line.p2 = at(t0 + span * (float)(k + 1) / kSteps);
                lv_draw_line(layer, &line);
            }
        }
    }
}

/// A ghost lane's layer: dashed rims in the lane's own place in the depth.
void draw_ghost_rim(lv_event_t* e) {
    lv_obj_t* rim = lv_event_get_target_obj(e);
    lv_obj_t* art = lv_obj_get_parent(lv_obj_get_parent(rim));
    const ArtData* data = art ? data_of(art) : nullptr;
    const int lane = (int)reinterpret_cast<intptr_t>(lv_obj_get_user_data(rim));
    if (!data || !data->geom || lane < 0 || lane >= data->geom->lanes)
        return;
    lv_area_t a;
    lv_obj_get_coords(rim, &a);
    draw_flange_rims(lv_event_get_layer(e), a, data, lane, /*solid=*/false);
}

/// Over the whole drawing: solid rims round each lane a finger is down on.
void draw_press_outline(lv_event_t* e) {
    lv_obj_t* press = lv_event_get_target_obj(e);
    const ArtData* data = data_of(lv_obj_get_parent(press));
    if (!data || !data->geom)
        return;
    lv_area_t a;
    lv_obj_get_coords(press, &a);
    for (int lane = 0; lane < data->geom->lanes && lane < (int)data->lanes.size(); ++lane)
        if (data->lanes[static_cast<size_t>(lane)].mark.outline)
            draw_flange_rims(lv_event_get_layer(e), a, data, lane, /*solid=*/true);
}

/// Draws each lane's drawn prep sensor over the whole drawing: red where it reports a fault,
/// tinted the lane's filament color where it sees filament, left as drawn while empty.
void draw_sensor_faults(lv_event_t* e) {
    lv_obj_t* obj = lv_event_get_target_obj(e);
    lv_obj_t* art = lv_obj_get_parent(lv_obj_get_parent(obj));
    const ArtData* data = art ? data_of(art) : nullptr;
    if (!data || !data->geom)
        return;
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    const Content c = content_of(data, lv_area_get_width(&a), lv_area_get_height(&a));
    lv_draw_triangle_dsc_t tri;
    lv_draw_triangle_dsc_init(&tri);
    lv_layer_t* layer = lv_event_get_layer(e);
    for (size_t i = 0; i < data->lanes.size() && (int)i < data->geom->lanes; ++i) {
        const tray::ArtLaneGeom& g = data->geom->lane[i];
        const LaneImages& lane = data->lanes[i];
        const bool fault = lane.mark.prep_fault;
        const bool seen = lane.filled && !lane.mark.absent;
        if ((!fault && !seen) || g.prep_n < 3)
            continue;
        tri.color = fault ? theme_manager_get_color("danger") : lane.filament;
        tri.opa = fault ? kSensorFaultOpa : kSensorSeenOpa;
        const auto pt = [&](int k) {
            return lv_point_precise_t{(lv_value_precise_t)(a.x1 + c.x + g.prep[2 * k] * c.w),
                                      (lv_value_precise_t)(a.y1 + c.y + g.prep[2 * k + 1] * c.w)};
        };
        // The region is convex: a fan from its first corner fills it.
        for (int k = 1; k + 1 < g.prep_n; ++k) {
            tri.p[0] = pt(0);
            tri.p[1] = pt(k);
            tri.p[2] = pt(k + 1);
            lv_draw_triangle(layer, &tri);
        }
    }
}

/// Masks lane @p i's color and shading to the filament wound at @p pct percent, or lifts
/// the mask on a full spool.
void apply_fill_mask(ArtData* data, int i, int pct, int32_t w, int32_t h) {
    LaneImages& lane = data->lanes[static_cast<size_t>(i)];
    if (!data->geom || pct >= 100 || w <= 0 || h <= 0) {
        if (lane.mask) {
            lv_obj_set_style_bitmap_mask_src(lane.color, nullptr, LV_PART_MAIN);
            lv_obj_set_style_bitmap_mask_src(lane.shade, nullptr, LV_PART_MAIN);
            destroy_buf(lane.mask);
            lane.mask = nullptr;
        }
        lane.mask_pct = 100;
        return;
    }
    if (lane.mask && lane.mask_pct == pct && data->mask_w == w && data->mask_h == h)
        return;
    lv_draw_buf_t* buf = lv_draw_buf_create(w, h, LV_COLOR_FORMAT_A8, LV_STRIDE_AUTO);
    if (!buf)
        return;
    const tray::ArtLaneGeom& g = data->geom->lane[i];
    const Content c = content_of(data, w, h);
    const float k = tray::art_lane_px_per_unit(g, c.w);
    const float r = tray::wound_radius(g.core, g.wound, (float)pct / 100.0f);
    for (int32_t y = 0; y < h; ++y) {
        auto* row = static_cast<uint8_t*>(lv_draw_buf_goto_xy(buf, 0, y));
        const float sy = ((float)y + 0.5f - c.y) / c.w;
        for (int32_t x = 0; x < w; ++x) {
            const float sx = ((float)x + 0.5f - c.x) / c.w;
            row[x] = static_cast<uint8_t>(
                std::lround(255.0f * tray::art_lane_coverage(g, sx, sy, r, k)));
        }
    }
    // DECLARATIVE_OK: the live fill of this lane's spool.
    lv_obj_set_style_bitmap_mask_src(lane.color, buf, LV_PART_MAIN);
    lv_obj_set_style_bitmap_mask_src(lane.shade, buf, LV_PART_MAIN);
    if (lane.mask)
        destroy_buf(lane.mask);
    lane.mask = buf;
    lane.mask_pct = pct;
}

/// How many layer PNGs have been decoded (unit_art_detail::layers_decoded()).
int s_layers_decoded = 0;

/// True while LVGL's image cache is big enough to keep the layers' pixels itself. The drawings
/// then keep none: a second copy would double what a drawing costs.
bool image_cache_serves_layers() {
    return helix::image_cache_max_bytes() >= kDecodedLayerBudgetBytes;
}

/// Decodes each shown layer of @p data that still draws from its file, so a snapshot reads
/// every PNG once however many strips it draws a layer in. With the image cache serving the
/// layers they stay file sources and the cache does that.
void decode_shown_layers(ArtData* data) {
    if (image_cache_serves_layers())
        return;
    const uint32_t start = lv_tick_get();
    int count = 0;
    size_t bytes = 0;
    for (DecodedLayer& layer : data->decoded) {
        if (layer.buf || lv_obj_is_hidden(layer.image))
            continue;
        // The drawing keeps its own copy, so the decoder must not store a second in the cache.
        lv_image_decoder_args_t args{};
        args.stride_align = LV_DRAW_BUF_STRIDE_ALIGN != 1;
        args.no_cache = true;
        lv_image_decoder_dsc_t dsc{};
        if (lv_image_decoder_open(&dsc, layer.uri.c_str(), &args) == LV_RESULT_OK && dsc.decoded) {
            layer.buf = lv_draw_buf_dup(dsc.decoded);
            ++s_layers_decoded;
            ++count;
            bytes += layer.buf ? layer.buf->data_size : 0;
        }
        if (dsc.decoder)
            lv_image_decoder_close(&dsc);
        if (layer.buf)
            lv_image_set_src(layer.image, layer.buf);
    }
    if (count > 0)
        spdlog::debug("[UnitArt] decoded {} layers ({} bytes) in {} ms", count, bytes,
                      lv_tick_elaps(start));
}

/// Points each of @p data's layers back at its file and frees the decoded copy.
void release_decoded_layers(ArtData* data) {
    for (DecodedLayer& layer : data->decoded) {
        if (!layer.buf)
            continue;
        lv_image_set_src(layer.image, layer.uri.c_str());
        destroy_buf(layer.buf);
        layer.buf = nullptr;
    }
}

size_t held_bytes(const ArtData* data) {
    size_t bytes = 0;
    for (const DecodedLayer& layer : data->decoded)
        bytes += layer.buf ? layer.buf->data_size : 0;
    return bytes;
}

/// Each flat image built from decoded layers takes the next number, so the drawing built
/// longest ago gives its layers up first.
uint64_t s_decoded_use = 0;

/// After @p data's layers built an image: the drawings keep their decoded layers, so a new lane
/// color or fill costs only the drawing, up to kDecodedLayerBudgetBytes in all and while memory
/// is not short. Past the budget the drawings built longest ago let theirs go.
void settle_decoded_layers(ArtData* data) {
    if (image_cache_serves_layers() ||
        MemoryMonitor::instance().pressure_level() >= MemoryPressureLevel::warning) {
        release_decoded_layers(data);
        return;
    }
    data->decoded_use = ++s_decoded_use;
    for (;;) {
        size_t total = 0;
        ArtData* oldest = nullptr;
        for (lv_obj_t* art : live_arts()) {
            ArtData* other = data_of(art);
            const size_t bytes = other ? held_bytes(other) : 0;
            total += bytes;
            if (bytes > 0 && (!oldest || other->decoded_use < oldest->decoded_use))
                oldest = other;
        }
        if (total <= kDecodedLayerBudgetBytes || !oldest)
            return;
        release_decoded_layers(oldest);
    }
}

/// Registers, once, the responder that frees every drawing's decoded layers under pressure.
void ensure_decoded_layers_responder() {
    static bool registered = false;
    if (registered)
        return;
    registered = true;
    MemoryMonitor::instance().add_pressure_responder([](MemoryPressureLevel level) {
        if (level < MemoryPressureLevel::warning)
            return;
        helix::ui::queue_update("UnitArt::release_decoded_layers", []() {
            for (lv_obj_t* art : live_arts())
                if (ArtData* data = data_of(art))
                    release_decoded_layers(data);
        });
    });
}

lv_obj_t* live_carriage(const ArtData* data) {
    return data->carriage_buf ? data->carriage_flat : data->carriage;
}

void set_translate_x(void* obj, int32_t value) {
    // DECLARATIVE_OK: per-frame animation of a pre-rendered layer.
    lv_obj_set_style_translate_x(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
}

void set_translate_y(void* obj, int32_t value) {
    // DECLARATIVE_OK: per-frame animation of a pre-rendered layer.
    lv_obj_set_style_translate_y(static_cast<lv_obj_t*>(obj), value, LV_PART_MAIN);
}

void place_carriage(lv_obj_t* art, ArtData* data, bool slide) {
    lv_obj_t* obj = live_carriage(data);
    if (!obj)
        return;
    lv_anim_delete(obj, set_translate_x);
    lv_anim_delete(obj, set_translate_y);
    const tray::CarriageOffset to = tray::carriage_offset(
        *data->track, data->carriage_gate, lv_obj_get_width(art), lv_obj_get_height(art));
    if (!slide) {
        set_translate_x(obj, to.x);
        set_translate_y(obj, to.y);
        return;
    }
    const auto start = [&](lv_anim_exec_xcb_t exec, int32_t from, int32_t end) {
        if (from == end)
            return;
        lv_anim_t anim;
        lv_anim_init(&anim);
        lv_anim_set_var(&anim, obj);
        lv_anim_set_exec_cb(&anim, exec);
        lv_anim_set_values(&anim, from, end);
        lv_anim_set_duration(&anim, kCarriageSlideMs);
        lv_anim_set_path_cb(&anim, lv_anim_path_ease_in_out);
        lv_anim_start(&anim);
    };
    start(set_translate_x, lv_obj_get_style_translate_x(obj, LV_PART_MAIN), to.x);
    start(set_translate_y, lv_obj_get_style_translate_y(obj, LV_PART_MAIN), to.y);
}

/// Render the carriage once at gate 0, so moving it is a plain blit of one image.
void flatten_carriage(lv_obj_t* art, ArtData* data, int32_t width, int32_t height) {
    if (!data->carriage)
        return;
    if (data->carriage_buf && data->carriage_w == width && data->carriage_h == height)
        return;
    lv_anim_delete(data->carriage, nullptr);
    set_translate_x(data->carriage, 0);
    set_translate_y(data->carriage, 0);
    lv_obj_set_hidden(data->carriage, false);
    lv_obj_update_layout(art);
    decode_shown_layers(data);
    lv_draw_buf_t* snap = lv_snapshot_take(data->carriage, LV_COLOR_FORMAT_ARGB8888);
    lv_obj_set_hidden(data->carriage, true);
    if (!snap)
        return;
    lv_image_set_src(data->carriage_flat, snap);
    if (data->carriage_buf)
        destroy_buf(data->carriage_buf);
    data->carriage_buf = snap;
    data->carriage_w = width;
    data->carriage_h = height;
    lv_obj_set_hidden(data->carriage_flat, false);
    place_carriage(art, data, false);
}

/// How many UnitArtFlattenHold objects live.
int s_flatten_holds = 0;
/// How many flat images have been built (unit_art_detail::flat_images_built()).
int s_flat_images_built = 0;
/// Replace the stack of decoded layers with one image of the current lane state.
/// Each layer would otherwise be decoded from its PNG on every redraw.
void flatten(lv_obj_t* art, ArtData* data, uint64_t key) {
    if (s_flatten_holds > 0) {
        data->flatten_pending = true;
        return;
    }
    lv_obj_update_layout(art);
    const int32_t width = lv_obj_get_width(art);
    const int32_t height = lv_obj_get_height(art);
    // The image is one bitmap at the widget's size, so a new size is a new image.
    key = (key ^ static_cast<uint64_t>(width)) * kFnvPrime;
    key = (key ^ static_cast<uint64_t>(height)) * kFnvPrime;
    if (width <= 0 || height <= 0 || key == data->flat_key)
        return;
    lv_obj_set_hidden(data->layers, false);
    lv_obj_set_hidden(data->flat, true);
    const bool glow_shown = data->glow && !lv_obj_is_hidden(data->glow);
    if (glow_shown)
        lv_obj_set_hidden(data->glow, true); // the glow must not bake into the drawing
    if (data->press)
        lv_obj_set_hidden(data->press, true); // nor a press
    // The carriage moves on its own, so it stays out of the flat image.
    if (data->carriage) {
        lv_obj_set_hidden(data->carriage, true);
        lv_obj_set_hidden(data->carriage_flat, true);
    }
    const std::vector<lv_obj_t*> spins = hide_spins(data); // they turn over the flat image
    const uint32_t start = lv_tick_get();
    decode_shown_layers(data);
    lv_draw_buf_t* snap = lv_snapshot_take(art, LV_COLOR_FORMAT_ARGB8888);
    spdlog::debug("[UnitArt] flat image {}x{} in {} ms", width, height, lv_tick_elaps(start));
    show_spins(spins);
    if (glow_shown)
        lv_obj_set_hidden(data->glow, false);
    if (data->press)
        lv_obj_set_hidden(data->press, false);
    if (!snap) {
        if (data->carriage)
            lv_obj_set_hidden(live_carriage(data), false);
        return;
    }
    ++s_flat_images_built;
    lv_image_set_src(data->flat, snap);
    if (data->flat_buf)
        destroy_buf(data->flat_buf);
    data->flat_buf = snap;
    data->flat_key = key;
    lv_obj_set_hidden(data->flat, false);
    lv_obj_set_hidden(data->layers, true);
    flatten_carriage(art, data, width, height);
    if (data->carriage_buf)
        lv_obj_set_hidden(data->carriage_flat, false);
    settle_decoded_layers(data);
}

/// The alpha of @p shown alone, drawn at the widget's size. Empty when it cannot be taken.
std::vector<uint8_t> layer_alpha(lv_obj_t* art, ArtData* data, const std::vector<lv_obj_t*>& shown,
                                 int w, int h) {
    const uint32_t count = lv_obj_get_child_count(data->layers);
    std::vector<bool> was_hidden(count);
    for (uint32_t i = 0; i < count; ++i) {
        lv_obj_t* layer = lv_obj_get_child(data->layers, static_cast<int32_t>(i));
        was_hidden[i] = lv_obj_is_hidden(layer);
        lv_obj_set_hidden(layer, true);
    }
    for (lv_obj_t* layer : shown)
        lv_obj_set_hidden(layer, false);
    const bool layers_hidden = lv_obj_is_hidden(data->layers);
    const bool flat_hidden = lv_obj_is_hidden(data->flat);
    const bool glow_hidden = !data->glow || lv_obj_is_hidden(data->glow);
    lv_obj_set_hidden(data->layers, false);
    lv_obj_set_hidden(data->flat, true);
    if (data->glow)
        lv_obj_set_hidden(data->glow, true);

    const std::vector<lv_obj_t*> spins = hide_spins(data);
    decode_shown_layers(data);
    lv_draw_buf_t* snap = lv_snapshot_take(art, LV_COLOR_FORMAT_ARGB8888);
    show_spins(spins);
    settle_decoded_layers(data);

    if (data->glow)
        lv_obj_set_hidden(data->glow, glow_hidden);
    lv_obj_set_hidden(data->flat, flat_hidden);
    lv_obj_set_hidden(data->layers, layers_hidden);
    for (uint32_t i = 0; i < count; ++i)
        lv_obj_set_hidden(lv_obj_get_child(data->layers, static_cast<int32_t>(i)), was_hidden[i]);

    std::vector<uint8_t> alpha;
    if (snap && snap->header.w == w && snap->header.h == h) {
        alpha.reserve(static_cast<size_t>(w) * static_cast<size_t>(h));
        for (int y = 0; y < h; ++y) {
            const auto* row = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(snap, 0, y));
            for (int x = 0; x < w; ++x)
                alpha.push_back(row[x * 4 + 3]);
        }
    }
    if (snap)
        lv_draw_buf_destroy(snap);
    return alpha;
}

/// Lay the swatch checkerboard over lane @p i's tint, where its filament is drawn: an image
/// over the tint's bounds, rebuilt only when the tint's outline, the size or the check tones
/// move.
void refresh_lane_checks(lv_obj_t* art, ArtData* data, int i, int32_t w, int32_t h) {
    LaneImages& lane = data->lanes[static_cast<size_t>(i)];
    if (!lane.checks || !lane.filled || !lane.translucent || w <= 0 || h <= 0)
        return;
    const helix::ui::SwatchCheckTones tones = helix::ui::swatch_check_tones();
    uint64_t key = 0x84222325cbf29ce4ull;
    for (uint64_t v :
         {static_cast<uint64_t>(lane.mask_pct), static_cast<uint64_t>(w), static_cast<uint64_t>(h),
          static_cast<uint64_t>(lv_color_to_u32(tones.light)),
          static_cast<uint64_t>(lv_color_to_u32(tones.dark))})
        key = (key ^ v) * kFnvPrime;
    if (lane.checks_buf && key == lane.checks_key)
        return;
    const std::vector<uint8_t> tint = layer_alpha(art, data, {lane.color}, w, h);
    if (tint.empty())
        return;
    // The image covers only the tint's own bounds, not the whole drawing: a
    // lane's spool is a fraction of the widget, and small boards keep one per
    // translucent lane.
    int32_t x0 = w, y0 = h, x1 = -1, y1 = -1;
    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = 0; x < w; ++x) {
            if (tint[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)]) {
                x0 = std::min(x0, x);
                y0 = std::min(y0, y);
                x1 = std::max(x1, x);
                y1 = std::max(y1, y);
            }
        }
    }
    if (x1 < x0 || y1 < y0)
        return;
    const int32_t bw = x1 - x0 + 1;
    const int32_t bh = y1 - y0 + 1;
    lv_draw_buf_t* buf = lv_draw_buf_create(bw, bh, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    if (!buf)
        return;
    lv_draw_buf_clear(buf, nullptr);
    const helix::ui::SwatchCoverage cover = [&tint, w, x0, y0](float x, float y) {
        const auto px = static_cast<int32_t>(x) + x0;
        const auto py = static_cast<int32_t>(y) + y0;
        return static_cast<float>(tint[static_cast<size_t>(py) * static_cast<size_t>(w) +
                                       static_cast<size_t>(px)]) /
               255.0f;
    };
    // The squares are sized to the spool, as a swatch's are to its shape.
    helix::ui::swatch_paint_check_pixels(buf, {0, 0, bw - 1, bh - 1}, cover,
                                         helix::ui::swatch_check_cell_px(bh / 3), tones);
    spdlog::debug("[UnitArt] lane {} checks {}x{} at ({}, {}) of {}x{}: {} bytes", i, bw, bh, x0,
                  y0, w, h, buf->data_size);
    // DECLARATIVE_OK: the checks image follows its lane's tint, measured at runtime.
    lv_obj_set_pos(lane.checks, x0, y0);
    lv_obj_set_size(lane.checks, bw, bh);
    lv_image_set_src(lane.checks, buf);
    if (lane.checks_buf)
        destroy_buf(lane.checks_buf);
    lane.checks_buf = buf;
    lane.checks_key = key;
}

/// Paint the glow for the current drawing, reusing the last image while neither the drawing
/// nor the theme colour has changed. False when there is no drawing to take an outline from.
bool refresh_glow_image(lv_obj_t* art, ArtData* data) {
    const lv_draw_buf_t* art_buf = data->flat_buf;
    if (!art_buf)
        return false;
    const lv_color_t color = theme_manager_get_color("warning");
    const uint64_t key = (data->flat_key ^ lv_color_to_u32(color)) * kFnvPrime;
    if (data->glow && key == data->glow_key)
        return true;
    const int w = art_buf->header.w;
    const int h = art_buf->header.h;
    // Every bay counts, filled or not: the chamber is lit around an empty bay too.
    std::vector<lv_obj_t*> lane_layers;
    for (const LaneImages& lane : data->lanes)
        lane_layers.push_back(lane.color);
    const std::vector<uint8_t> chamber =
        unit_art_chamber_mask(layer_alpha(art, data, lane_layers, w, h),
                              layer_alpha(art, data, {data->front}, w, h), w, h);
    if (chamber.empty())
        return false;
    lv_draw_buf_t* buf = lv_draw_buf_create(w, h, LV_COLOR_FORMAT_ARGB8888, LV_STRIDE_AUTO);
    if (!buf)
        return false;
    for (int y = 0; y < h; ++y) {
        const auto* src = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(art_buf, 0, y));
        auto* dst = static_cast<uint8_t*>(lv_draw_buf_goto_xy(buf, 0, y));
        for (int x = 0; x < w; ++x) {
            dst[x * 4 + 0] = color.blue;
            dst[x * 4 + 1] = color.green;
            dst[x * 4 + 2] = color.red;
            dst[x * 4 + 3] = unit_art_glow_alpha(
                chamber[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)],
                src[x * 4 + 3]);
        }
    }
    if (!data->glow) {
        data->glow = lv_image_create(art);
        lv_obj_set_size(data->glow, lv_pct(100), lv_pct(100));
        lv_obj_set_clickable(data->glow, false);
    }
    lv_image_set_src(data->glow, buf);
    if (data->glow_buf)
        destroy_buf(data->glow_buf);
    data->glow_buf = buf;
    data->glow_key = key;
    return true;
}

void delete_cb(lv_event_t* e) {
    lv_obj_t* art = lv_event_get_target_obj(e);
    std::vector<lv_obj_t*>& arts = live_arts();
    arts.erase(std::remove(arts.begin(), arts.end(), art), arts.end());
    if (ArtData* data = data_of(art)) {
        if (data->flat_buf)
            lv_draw_buf_destroy(data->flat_buf);
        if (data->glow_buf)
            lv_draw_buf_destroy(data->glow_buf);
        if (data->carriage_buf)
            lv_draw_buf_destroy(data->carriage_buf);
        for (const DecodedLayer& layer : data->decoded)
            if (layer.buf)
                lv_draw_buf_destroy(layer.buf);
        for (const LaneImages& lane : data->lanes) {
            if (lane.mask)
                lv_draw_buf_destroy(lane.mask);
            if (lane.checks_buf)
                lv_draw_buf_destroy(lane.checks_buf);
        }
        for (const LaneSpin& spin : data->spins) {
            for (const FlangeSpin& f : spin.flange) {
                for (lv_draw_buf_t* buf : {f.frame[0], f.frame[1], f.face, f.vents, f.lit, f.front})
                    if (buf)
                        lv_draw_buf_destroy(buf);
            }
        }
    }
    delete data_of(art);
    lv_obj_set_user_data(art, nullptr);
}

lv_obj_t* make_widget(lv_obj_t* parent, UnitArtTier tier) {
    lv_obj_t* art = lv_obj_create(parent);
    lv_obj_remove_style_all(art);
    lv_obj_set_scrollable(art, false);
    lv_obj_set_clickable(art, false);
    auto* data = new ArtData{};
    data->tier = tier;
    lv_obj_set_user_data(art, data);
    // DECLARATIVE_OK: a custom widget's own teardown hook.
    lv_obj_add_event_cb(art, delete_cb, LV_EVENT_DELETE, nullptr);
    // DECLARATIVE_OK: a custom widget's own hook; being drawn is its only sign of coming back
    // into view.
    lv_obj_add_event_cb(art, spin_draw_cb, LV_EVENT_DRAW_MAIN_BEGIN, nullptr);
    live_arts().push_back(art);
    ensure_decoded_layers_responder();
    return art;
}

void* xml_create(lv_xml_parser_state_t* state, const char** /*attrs*/) {
    return make_widget(static_cast<lv_obj_t*>(lv_xml_state_get_parent(state)), UnitArtTier::Thumb);
}

void xml_apply(lv_xml_parser_state_t* state, const char** attrs) {
    auto* art = static_cast<lv_obj_t*>(lv_xml_state_get_item(state));
    lv_xml_obj_apply(state, attrs);
    const char* tier = lv_xml_get_value_of(attrs, "tier");
    if (tier && std::strcmp(tier, "full") == 0)
        data_of(art)->tier = UnitArtTier::Full;
    const char* fit = lv_xml_get_value_of(attrs, "fit");
    if (fit)
        data_of(art)->fit_drawing = std::strcmp(fit, "drawing") == 0;
}

} // namespace

FeederLook parse_feeder_look(const char* value) {
    return value && std::strcmp(value, "stubs") == 0 ? FeederLook::Stubs : FeederLook::Spools;
}

std::string unit_art_base_stem(const tray::UnitShell& shell, int lanes, UnitArtTier tier,
                               FeederLook look) {
    std::string stem = std::string("assets/images/units/") + shell.id + "/";
    if (shell.has_stub_art && look == FeederLook::Stubs)
        stem += "stubs/";
    if (shell.art_lane_variants != 0)
        stem += std::to_string(lanes) + "/";
    return stem + (tier == UnitArtTier::Full ? "full" : "thumb");
}

tray::ShellChoices unit_art_choices(const AmsSystemInfo& info) {
    tray::ShellChoices choices;
#ifdef ESP_PLATFORM
    (void)info; // the firmware carries no unit art to pick
#else
    const auto drawings = SettingsManager::instance().get_ams_unit_drawings();
    if (drawings.empty())
        return choices;
    choices.reserve(info.units.size());
    for (const AmsUnit& unit : info.units) {
        const auto it = drawings.find(ams_unit_identity(unit));
        choices.push_back(it == drawings.end() ? std::string{} : it->second);
    }
#endif
    return choices;
}

UnitColors unit_art_colors(const AmsUnit& unit) {
#ifdef ESP_PLATFORM
    (void)unit; // the firmware carries no unit art to color
    return {};
#else
    return SettingsManager::instance().get_ams_unit_colors(ams_unit_identity(unit));
#endif
}

std::map<std::string, std::string> unit_art_effective_picks(const AmsSystemInfo& info) {
    std::map<std::string, std::string> picks;
    const tray::ShellChoices choices = unit_art_choices(info);
    for (size_t u = 0; u < choices.size(); ++u) {
        if (choices[u].empty())
            continue;
        const tray::UnitShell* shell =
            tray::unit_shell_for(info, static_cast<int>(u), false, choices);
        if (shell && choices[u] == shell->id)
            picks[ams_unit_identity(info.units[u])] = choices[u];
    }
    return picks;
}

std::string lane_labels_layout_key(const AmsSystemInfo& info) {
    std::string key;
    for (int i = 0; i < info.total_slots; ++i) {
        const SlotInfo* slot = info.get_slot_global(i);
        if (!slot || slot->lane_tools.size() < 2)
            continue;
        key += std::to_string(i) + ":" + std::to_string(slot->mapped_tool) + ":";
        for (const int tool : slot->lane_tools)
            key += std::to_string(tool) + ",";
        key += ";";
    }
    for (const AmsUnit& unit : info.units) {
        // A length and a weight reserve different widths.
        bool length = false, weight = false;
        for (const SlotInfo& s : unit.slots) {
            const std::string left = s.remaining_lane_text();
            if (!left.empty())
                (left.back() == 'm' ? length : weight) = true;
        }
        key += length ? "m" : "-";
        key += weight ? "g" : "-";
    }
    return key;
}

const tray::UnitShell* unit_art_shell_for(const AmsSystemInfo& info, int unit_index,
                                          bool has_dryer) {
    return tray::unit_shell_for(info, unit_index, has_dryer, unit_art_choices(info));
}

UnitArtLane unit_art_lane(const SlotInfo& slot) {
    // A bay that still names its spool shows it, as the drawn spool does; only an empty
    // one is a bare reel.
    const bool filled = classify_lane(slot) != LaneState::Empty;
    return {filled, slot.color_rgb, slot.display_fill_level().value_or(1.0f), slot.translucent};
}

namespace {

/// The drawing a picture of @p scope shows for unit @p unit_index, with the units it covers.
tray::DeviceShell art_shell_for(const AmsSystemInfo& info, int unit_index, bool has_dryer,
                                UnitArtScope scope) {
    const tray::ShellChoices choices = unit_art_choices(info);
    if (scope == UnitArtScope::Device)
        return tray::device_shell_for(info, unit_index, has_dryer, choices);
    return {tray::unit_shell_for(info, unit_index, has_dryer, choices), {unit_index}};
}

/// Every bay the drawing shows, unit after unit.
std::vector<UnitArtLane> art_lanes(const AmsSystemInfo& info, const std::vector<int>& units) {
    std::vector<UnitArtLane> lanes;
    for (int u : units) {
        const AmsUnit& unit = info.units[static_cast<size_t>(u)];
        for (int i = 0; i < unit.slot_count; ++i)
            lanes.push_back(i < static_cast<int>(unit.slots.size())
                                ? unit_art_lane(unit.slots[static_cast<size_t>(i)])
                                : UnitArtLane{});
    }
    return lanes;
}

} // namespace

bool unit_art_available(const AmsSystemInfo& info, int unit_index, bool has_dryer,
                        UnitArtScope scope) {
    const tray::DeviceShell drawn = art_shell_for(info, unit_index, has_dryer, scope);
    return drawn.shell &&
           tray::unit_shell_has_art_for(
               *drawn.shell, static_cast<int>(art_lanes(info, drawn.unit_indices).size()));
}

void register_unit_art_widget() {
    lv_xml_register_widget("unit_art", xml_create, xml_apply);
}

lv_obj_t* unit_art_create(lv_obj_t* parent, UnitArtTier tier) {
    return make_widget(parent, tier);
}

namespace {

/// Sizes a center-aligned @p art so the drawing itself, not the frame it is baked in, is as large
/// as its parent's content box allows and centered in it. The widget's transparent margin may
/// then reach past the parent.
void fit_to_parent(lv_obj_t* art, ArtData* data) {
    lv_obj_t* box = lv_obj_get_parent(art);
    if (!box || !data->geom || data->geom->aspect <= 0.0f)
        return;
    lv_obj_update_layout(box);
    const float room_w = (float)lv_obj_get_content_width(box);
    const float room_h = (float)lv_obj_get_content_height(box);
    // The drawn bounds are in units of the drawing's width, on both axes.
    const float* d = data->geom->drawn;
    const float drawn_w = d[2] - d[0];
    const float drawn_h = d[3] - d[1];
    if (room_w <= 0 || room_h <= 0 || drawn_w <= 0 || drawn_h <= 0)
        return;
    const float w = std::min(room_w / drawn_w, room_h / drawn_h);
    const float h = w / data->geom->aspect;
    // DECLARATIVE_OK: measured layout; the size comes from the drawing's baked bounds.
    lv_obj_set_size(art, (int32_t)std::lround(w), (int32_t)std::lround(h));
    // Center-aligned, the offset moves the drawn bounds' middle onto the box's middle.
    lv_obj_set_pos(art, (int32_t)std::lround(w / 2 - w * (d[0] + d[2]) / 2),
                   (int32_t)std::lround(h / 2 - w * (d[1] + d[3]) / 2));
}

/// Shows @p shell on @p art with @p lanes, building its layers when the drawing, its lane count or
/// its colors changed. A widget that fits its drawing sizes itself first, so it renders once, at
/// the size it is seen at.
void show_shell(lv_obj_t* art, ArtData* data, const tray::UnitShell* shell,
                const std::vector<UnitArtLane>& lanes, const std::vector<UnitColorLayer>& regions) {
    const int lane_count = static_cast<int>(lanes.size());
    const uint64_t colors_key = unit_color_layers_key(regions);
    if (data->built_id != shell->id || data->built_lanes != lane_count ||
        data->built_colors != colors_key)
        build_layers(art, data, shell, lane_count, regions);
    lv_obj_set_hidden(art, false);
    if (data->fit_drawing)
        fit_to_parent(art, data);

    lv_obj_update_layout(art);
    const int32_t w = lv_obj_get_width(art);
    const int32_t h = lv_obj_get_height(art);
    uint64_t key = 1469598103934665603ull;
    for (size_t i = 0; i < data->lanes.size(); ++i) {
        const UnitArtLane lane = i < lanes.size() ? lanes[i] : UnitArtLane{};
        const int pct = static_cast<int>(std::lround(std::clamp(lane.fill, 0.0f, 1.0f) * 100.0f));
        apply_fill_mask(data, static_cast<int>(i), lane.filled ? pct : 100, w, h);
        key = (key ^ (lane.filled ? static_cast<uint64_t>(lane.color) + 1 : 0)) * kFnvPrime;
        key = (key ^ static_cast<uint64_t>(data->lanes[i].mask_pct)) * kFnvPrime;
        key = (key ^ (lane.translucent ? 0x5bd1e995ull : 0ull)) * kFnvPrime;
        data->lanes[i].filled = lane.filled;
        data->lanes[i].translucent = lane.translucent;
        if (lane.filled)
            data->lanes[i].filament = lv_color_hex(lane.color);
        refresh_lane_checks(art, data, static_cast<int>(i), w, h);
        apply_lane_colors(data->lanes[i]);
    }
    data->mask_w = w;
    data->mask_h = h;
    key = (key ^ colors_key) * kFnvPrime;
    data->lane_key = key;
    flatten(art, data, key ^ marks_key(data));
    refresh_spins(art, data);
}

/// The drawing named @p drawing_id, when it has art at its own lane count.
const tray::UnitShell* drawing_with_art(const std::string& drawing_id) {
#ifdef ESP_PLATFORM
    // The firmware image carries no unit art and stays on logos.
    (void)drawing_id;
    return nullptr;
#else
    const tray::UnitShell* shell =
        drawing_id.empty() ? nullptr : tray::unit_shell_by_id(drawing_id.c_str());
    return shell && tray::unit_shell_has_art_for(*shell, shell->art_lanes) ? shell : nullptr;
#endif
}

} // namespace

bool unit_art_drawing_available(const std::string& drawing_id) {
    return drawing_with_art(drawing_id) != nullptr;
}

int unit_art_drawing_bays(const std::string& drawing_id) {
    const tray::UnitShell* shell = drawing_with_art(drawing_id);
    return shell ? shell->art_lanes : 0;
}

void unit_art_set_drawing(lv_obj_t* art, const std::string& drawing_id,
                          const std::vector<UnitArtLane>& lanes) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data)
        return;
    const tray::UnitShell* shell = drawing_with_art(drawing_id);
    if (!shell) {
        lv_obj_set_hidden(art, true);
        return;
    }
    if (!lanes.empty()) {
        show_shell(art, data, shell, lanes, {});
        return;
    }
    // Nothing says what the device holds, so each bay shows a stand-in spool: a few
    // plausible colors at different fill levels, so the box reads as holding filament
    // rather than drying empty reels. Only the drawing shows them; no chip or text does.
    constexpr uint32_t kStandInColors[] = {0x2F6FD6, 0x3FA34D, 0xD9822B, 0x9B59B6};
    constexpr float kStandInFill[] = {0.9f, 0.5f, 0.7f, 0.35f};
    std::vector<UnitArtLane> stand_ins(static_cast<size_t>(shell->art_lanes));
    for (size_t i = 0; i < stand_ins.size(); ++i) {
        stand_ins[i].filled = true;
        stand_ins[i].color = kStandInColors[i % std::size(kStandInColors)];
        stand_ins[i].fill = kStandInFill[i % std::size(kStandInFill)];
    }
    show_shell(art, data, shell, stand_ins, {});
}

std::vector<UnitArtLane> dryer_drawn_lanes(const standalone_dryer::SpoolPositions& positions,
                                           int bays,
                                           const standalone_dryer::LaneReader& read_lane) {
    if (bays <= 0 || !standalone_dryer::any_assigned(positions))
        return {};
    // Once any place is assigned, a stand-in beside it would read as a real spool too.
    std::vector<UnitArtLane> lanes(static_cast<size_t>(bays));
    for (size_t i = 0; i < lanes.size() && i < positions.size(); ++i) {
        if (const auto spool = standalone_dryer::position_spool(positions[i], read_lane))
            lanes[i] = unit_art_lane(*spool);
    }
    return lanes;
}

void unit_art_set_unit(lv_obj_t* art, const AmsSystemInfo& info, int unit_index, bool has_dryer,
                       UnitArtScope scope) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data)
        return;
    if (!unit_art_available(info, unit_index, has_dryer, scope)) {
        lv_obj_set_hidden(art, true);
        return;
    }
    const tray::DeviceShell drawn = art_shell_for(info, unit_index, has_dryer, scope);
    const tray::UnitShell* shell = drawn.shell;
    const AmsUnit& unit = info.units[static_cast<size_t>(unit_index)];
    show_shell(art, data, shell, art_lanes(info, drawn.unit_indices),
               unit_color_layers(shell->color_regions, unit_art_colors(unit)));

    if (data->track) {
        const int gate = info.current_slot - unit.first_slot_global_index;
        const bool on_this_unit = gate >= 0 && gate < unit.slot_count;
        const bool moved = on_this_unit && gate != data->carriage_gate;
        if (on_this_unit)
            data->carriage_gate = gate;
        if (moved || !data->carriage_placed) {
            place_carriage(art, data,
                           moved && data->carriage_placed &&
                               DisplaySettingsManager::instance().get_animations_enabled());
        }
        data->carriage_placed = true;
    }
}

bool unit_art_lane_place(lv_obj_t* art, int lane, lv_area_t& spool, lv_point_t& outlet) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || !data->geom || lane < 0 || lane >= data->geom->lanes)
        return false;
    lv_obj_update_layout(art);
    const Content c = content_of(data, lv_obj_get_width(art), lv_obj_get_height(art));
    const tray::ArtLaneGeom& g = data->geom->lane[lane];
    auto px = [&](float sx) { return (int32_t)std::lround(c.x + sx * c.w); };
    auto py = [&](float sy) { return (int32_t)std::lround(c.y + sy * c.w); };
    spool = {px(g.box_x0), py(g.box_y0), px(g.box_x1), py(g.box_y1)};
    outlet = {px(g.outlet_x), py(g.outlet_y)};
    return true;
}

bool unit_art_lane_mark(lv_obj_t* art, int lane, lv_area_t& mark) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || !data->geom || lane < 0 || lane >= data->geom->lanes)
        return false;
    const tray::ArtLaneGeom& g = data->geom->lane[lane];
    if (g.mark[2] <= g.mark[0] || g.mark[3] <= g.mark[1])
        return false;
    lv_obj_update_layout(art);
    const Content c = content_of(data, lv_obj_get_width(art), lv_obj_get_height(art));
    auto px = [&](float sx) { return (int32_t)std::lround(c.x + sx * c.w); };
    auto py = [&](float sy) { return (int32_t)std::lround(c.y + sy * c.w); };
    mark = {px(g.mark[0]), py(g.mark[1]), px(g.mark[2]), py(g.mark[3])};
    return true;
}

bool unit_art_draws_prep(lv_obj_t* art) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || !data->geom)
        return false;
    for (int i = 0; i < data->geom->lanes; ++i)
        if (data->geom->lane[i].prep_n >= 3)
            return true;
    return false;
}

bool unit_art_drawn_area(lv_obj_t* art, lv_area_t& out) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || !data->geom)
        return false;
    lv_obj_update_layout(art);
    const Content c = content_of(data, lv_obj_get_width(art), lv_obj_get_height(art));
    const float* d = data->geom->drawn;
    out = {(int32_t)std::lround(c.x + d[0] * c.w), (int32_t)std::lround(c.y + d[1] * c.w),
           (int32_t)std::lround(c.x + d[2] * c.w), (int32_t)std::lround(c.y + d[3] * c.w)};
    return true;
}

void unit_art_set_fit_drawing(lv_obj_t* art, bool fit) {
    if (ArtData* data = art ? data_of(art) : nullptr)
        data->fit_drawing = fit;
}

bool unit_art_bottom_edge(lv_obj_t* art, lv_point_t& a, lv_point_t& b) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || !data->geom)
        return false;
    lv_obj_update_layout(art);
    const Content c = content_of(data, lv_obj_get_width(art), lv_obj_get_height(art));
    const float* e = data->geom->bottom_edge;
    a = {(int32_t)std::lround(c.x + e[0] * c.w), (int32_t)std::lround(c.y + e[1] * c.w)};
    b = {(int32_t)std::lround(c.x + e[2] * c.w), (int32_t)std::lround(c.y + e[3] * c.w)};
    return true;
}

float unit_art_aspect(lv_obj_t* art) {
    ArtData* data = art ? data_of(art) : nullptr;
    return data && data->geom ? data->geom->aspect : 0.0f;
}

namespace {
// Fainter than this is the drawing's soft shadow, not the unit.
constexpr uint8_t kArtBodyAlpha = 64;
} // namespace

namespace {
/// @p art's flattened image at its current size, or null while it has none at that size.
const lv_draw_buf_t* flat_image(lv_obj_t* art) {
    if (!unit_art_is_flattened(art))
        return nullptr;
    const lv_draw_buf_t* buf = data_of(art)->flat_buf;
    // An image from before a resize would put its rows in the wrong place.
    lv_obj_update_layout(art);
    if ((int32_t)buf->header.w != lv_obj_get_width(art) ||
        (int32_t)buf->header.h != lv_obj_get_height(art))
        return nullptr;
    return buf;
}

bool is_body(const lv_draw_buf_t* buf, int32_t x, int32_t y) {
    const auto* row = static_cast<const uint8_t*>(lv_draw_buf_goto_xy(buf, 0, y));
    return row[x * 4 + 3] >= kArtBodyAlpha;
}
} // namespace

bool unit_art_row_right_edges(lv_obj_t* art, std::vector<int32_t>& out) {
    const lv_draw_buf_t* buf = flat_image(art);
    if (!buf)
        return false;
    const int32_t w = buf->header.w;
    const int32_t h = buf->header.h;
    out.assign(static_cast<size_t>(h), -1);
    for (int32_t y = 0; y < h; ++y) {
        for (int32_t x = w - 1; x >= 0; --x) {
            if (is_body(buf, x, y)) {
                out[static_cast<size_t>(y)] = x;
                break;
            }
        }
    }
    return true;
}

bool unit_art_column_tops(lv_obj_t* art, std::vector<int32_t>& out) {
    const lv_draw_buf_t* buf = flat_image(art);
    if (!buf)
        return false;
    const int32_t w = buf->header.w;
    const int32_t h = buf->header.h;
    out.assign(static_cast<size_t>(w), -1);
    for (int32_t x = 0; x < w; ++x) {
        for (int32_t y = 0; y < h; ++y) {
            if (is_body(buf, x, y)) {
                out[static_cast<size_t>(x)] = y;
                break;
            }
        }
    }
    return true;
}

int unit_art_detail::flat_images_built() {
    return s_flat_images_built;
}

int unit_art_detail::layers_decoded() {
    return s_layers_decoded;
}

size_t unit_art_detail::decoded_layer_bytes(lv_obj_t* art) {
    const ArtData* data = art ? data_of(art) : nullptr;
    return data ? held_bytes(data) : 0;
}

std::string unit_art_detail::layer_file(lv_obj_t* art, lv_obj_t* layer) {
    const ArtData* data = art ? data_of(art) : nullptr;
    if (data)
        for (const DecodedLayer& decoded : data->decoded)
            if (decoded.image == layer)
                return decoded.uri;
    return {};
}

UnitArtFlattenHold::UnitArtFlattenHold() {
    ++s_flatten_holds;
}

UnitArtFlattenHold::~UnitArtFlattenHold() {
    if (--s_flatten_holds > 0)
        return;
    // A copy: building an image runs layout, which may delete a drawing (it then leaves
    // live_arts()).
    const std::vector<lv_obj_t*> arts = live_arts();
    for (lv_obj_t* art : arts) {
        const std::vector<lv_obj_t*>& live = live_arts();
        if (std::find(live.begin(), live.end(), art) == live.end())
            continue;
        ArtData* data = data_of(art);
        if (!data || !data->flatten_pending)
            continue;
        data->flatten_pending = false;
        flatten(art, data, data->lane_key ^ marks_key(data));
        // The glow is cut from the flat image, so it follows the image just built.
        if (data->glow_wanted != UnitArtGlow::Off)
            unit_art_set_glow(art, data->glow_wanted);
    }
}

bool unit_art_is_flattened(lv_obj_t* art) {
    ArtData* data = art ? data_of(art) : nullptr;
    return data && data->flat_buf && !lv_obj_is_hidden(data->flat);
}

UnitArtGlow unit_art_glow_for(bool drying, bool animations_enabled, bool reduced_effects) {
    if (!drying || reduced_effects)
        return UnitArtGlow::Off;
    return animations_enabled ? UnitArtGlow::Pulsing : UnitArtGlow::Steady;
}

std::vector<uint8_t> unit_art_chamber_mask(const std::vector<uint8_t>& lane_alpha,
                                           const std::vector<uint8_t>& front_alpha, int w, int h) {
    const size_t pixels = static_cast<size_t>(std::max(w, 0)) * static_cast<size_t>(std::max(h, 0));
    if (pixels == 0 || lane_alpha.size() != pixels || front_alpha.size() != pixels)
        return {};
    const int radius = std::max(1, std::min(w, h) / kChamberSpreadDivisor);
    std::vector<uint8_t> mask = lane_alpha;
    box_blur(mask, w, h, 1, w, radius); // along rows
    box_blur(mask, h, w, w, 1, radius); // along columns
    for (size_t i = 0; i < pixels; ++i) {
        const int spread = std::min(255, mask[i] * kChamberSpreadGain);
        mask[i] = static_cast<uint8_t>(spread * (255 - front_alpha[i]) / 255);
    }
    return mask;
}

uint8_t unit_art_glow_alpha(uint8_t chamber, uint8_t art_alpha) {
    return static_cast<uint8_t>(chamber * art_alpha / 255 * kGlowPeakAlpha / 255);
}

void unit_art_set_glow(lv_obj_t* art, UnitArtGlow glow) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data)
        return;
    data->glow_wanted = glow;
    if (glow == UnitArtGlow::Off || !refresh_glow_image(art, data)) {
        if (data->glow) {
            set_image_opa_pulse(data->glow, false, kGlowPulse);
            lv_obj_set_hidden(data->glow, true);
        }
        return;
    }
    lv_obj_set_hidden(data->glow, false);
    set_image_opa_pulse(data->glow, glow == UnitArtGlow::Pulsing, kGlowPulse);
}

void unit_art_set_lane_marks(lv_obj_t* art, const std::vector<UnitArtLaneMark>& marks) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data)
        return;
    const lv_color_t dim_color = theme_manager_get_color("card_bg");
    for (size_t i = 0; i < data->lanes.size(); ++i) {
        LaneImages& lane = data->lanes[i];
        lane.mark = i < marks.size() ? marks[i] : UnitArtLaneMark{};
        if (lane.glow) {
            set_lane_visible(lane.glow, lane.mark.glow);
            // DECLARATIVE_OK: the glow takes the live lane state's color.
            lv_obj_set_style_image_recolor(lane.glow, lane.mark.color, LV_PART_MAIN);
            lv_obj_set_style_image_recolor_opa(lane.glow, LV_OPA_COVER, LV_PART_MAIN);
        }
        if (lane.rim)
            set_lane_visible(lane.rim, lane.mark.ghost);
        if (lane.dim) {
            set_lane_visible(lane.dim, lane.mark.dim);
            // DECLARATIVE_OK: a missing bay fades into the card it stands on.
            lv_obj_set_style_image_recolor(lane.dim, dim_color, LV_PART_MAIN);
            lv_obj_set_style_image_recolor_opa(lane.dim, LV_OPA_COVER, LV_PART_MAIN);
            lv_obj_set_style_image_opa(lane.dim, kDimOpa, LV_PART_MAIN);
        }
        apply_lane_colors(lane);
    }
    flatten(art, data, data->lane_key ^ marks_key(data));
    refresh_spins(art, data);
    if (!data->press && data->geom) {
        data->press = lv_obj_create(art);
        lv_obj_remove_style_all(data->press);
        lv_obj_set_size(data->press, lv_pct(100), lv_pct(100));
        lv_obj_set_name(data->press, "press_outline");
        lv_obj_set_clickable(data->press, false);
        // DECLARATIVE_OK: a draw hook; the outline follows the drawing's own geometry
        lv_obj_add_event_cb(data->press, draw_press_outline, LV_EVENT_DRAW_MAIN, nullptr);
    }
    if (data->press)
        lv_obj_invalidate(data->press);
}

UnitArtLaneMark unit_art_lane_mark(lv_obj_t* art, int lane) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || lane < 0 || lane >= static_cast<int>(data->lanes.size()))
        return {};
    return data->lanes[static_cast<size_t>(lane)].mark;
}

std::vector<std::string> unit_art_compose_order(lv_obj_t* art) {
    std::vector<std::string> names;
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || !data->layers)
        return names;
    for (uint32_t i = 0; i < lv_obj_get_child_count(data->layers); ++i) {
        const char* name = lv_obj_get_name(lv_obj_get_child(data->layers, static_cast<int32_t>(i)));
        names.emplace_back(name ? name : "");
    }
    return names;
}

int unit_art_lane_fill_pct(lv_obj_t* art, int lane) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || lane < 0 || lane >= static_cast<int>(data->lanes.size()))
        return 100;
    return data->lanes[static_cast<size_t>(lane)].mask_pct;
}

lv_obj_t* unit_art_glow_obj(lv_obj_t* art) {
    ArtData* data = art ? data_of(art) : nullptr;
    return data ? data->glow : nullptr;
}

lv_obj_t* unit_art_carriage_obj(lv_obj_t* art) {
    ArtData* data = art ? data_of(art) : nullptr;
    return data ? live_carriage(data) : nullptr;
}

lv_obj_t* unit_art_lane_color_obj(lv_obj_t* art, int lane) {
    ArtData* data = art ? data_of(art) : nullptr;
    if (!data || lane < 0 || lane >= static_cast<int>(data->lanes.size()))
        return nullptr;
    return data->lanes[static_cast<size_t>(lane)].color;
}

} // namespace helix::ui
