// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_tap_audit.h"

#include "core/breakpoint.h"
#include "display_settings_manager.h"
#include "fnv1a.h"
#include "lvgl/src/misc/lv_event_private.h" // frozen: no public getter for a callback's filter
#include "panel_widget_size.h"
#include "system/telemetry_manager.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <vector>

namespace helix::tap_audit {
namespace {

// The static names, hashed at compile time in chunks of 256 so each chunk is its
// own constant evaluation. The text of the names never reaches the binary.
#define HELIX_XML_NAMES_CHUNK_BEGIN(n) constexpr uint64_t kXmlNameChunk##n[] = {
#define HELIX_XML_NAME(text) helix::fnv1a64_text(text),
#define HELIX_XML_NAMES_CHUNK_END                                                                  \
    }                                                                                              \
    ;
#define HELIX_XML_NAMES_CHUNK_COUNT(n)
#include "xml_static_names.inc"
#undef HELIX_XML_NAMES_CHUNK_BEGIN
#undef HELIX_XML_NAME
#undef HELIX_XML_NAMES_CHUNK_END
#undef HELIX_XML_NAMES_CHUNK_COUNT

struct NameChunk {
    const uint64_t* first;
    const uint64_t* last;
};
#define HELIX_XML_NAMES_CHUNK_BEGIN(n)                                                             \
    NameChunk{std::begin(kXmlNameChunk##n), std::end(kXmlNameChunk##n)},
#define HELIX_XML_NAME(text)
#define HELIX_XML_NAMES_CHUNK_END
#define HELIX_XML_NAMES_CHUNK_COUNT(n)
constexpr NameChunk kXmlNameChunks[] = {
#include "xml_static_names.inc"
};
#undef HELIX_XML_NAMES_CHUNK_BEGIN
#undef HELIX_XML_NAME
#undef HELIX_XML_NAMES_CHUNK_END
#undef HELIX_XML_NAMES_CHUNK_COUNT

/// Longest name the generator keeps.
constexpr size_t kMaxNameLen = 48;

/// Event codes that make an object react to a tap.
bool is_tap_event(uint32_t filter) {
    const auto code = static_cast<lv_event_code_t>(filter & ~LV_EVENT_PREPROCESS);
    switch (code) {
    case LV_EVENT_ALL:
    case LV_EVENT_PRESSED:
    case LV_EVENT_RELEASED:
    case LV_EVENT_CLICKED:
    case LV_EVENT_SHORT_CLICKED:
    case LV_EVENT_SINGLE_CLICKED:
    case LV_EVENT_LONG_PRESSED:
        return true;
    default:
        return false;
    }
}

bool is_input_widget(const lv_obj_t* obj) {
    static const lv_obj_class_t* const kInputClasses[] = {
        &lv_button_class,   &lv_checkbox_class, &lv_switch_class,
        &lv_slider_class,   &lv_arc_class,      &lv_textarea_class,
        &lv_dropdown_class, &lv_roller_class,   &lv_buttonmatrix_class,
    };
    return std::any_of(std::begin(kInputClasses), std::end(kInputClasses),
                       [obj](const lv_obj_class_t* c) { return lv_obj_has_class(obj, c); });
}

/// True when @p obj itself handles a tap, ignoring bubbling.
bool handles_tap(lv_obj_t* obj) {
    if (is_input_widget(obj) || lv_obj_is_checkable(obj)) {
        return true;
    }
    const uint32_t n = lv_obj_get_event_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        const lv_event_dsc_t* dsc = lv_obj_get_event_dsc(obj, i);
        if (dsc != nullptr && is_tap_event(dsc->filter)) {
            return true;
        }
    }
    return false;
}

bool is_descendant_or_self(lv_obj_t* obj, const lv_obj_t* ancestor) {
    for (; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        if (obj == ancestor) {
            return true;
        }
    }
    return false;
}

/// What LVGL's press would land on at @p point: the same layers in the same order.
lv_obj_t* search(lv_display_t* disp, lv_point_t point) {
    lv_obj_t* const layers[] = {lv_display_get_layer_sys(disp), lv_display_get_layer_top(disp),
                                lv_display_get_screen_active(disp),
                                lv_display_get_layer_bottom(disp)};
    for (lv_obj_t* layer : layers) {
        if (layer == nullptr) {
            continue;
        }
        if (lv_obj_t* hit = lv_indev_search_obj(layer, &point)) {
            return hit;
        }
    }
    return nullptr;
}

struct Candidate {
    lv_obj_t* obj;
    lv_point_t nearest;
    int64_t dist_sq;
};

void collect_candidates(lv_obj_t* obj, lv_point_t point, std::vector<Candidate>& out) {
    if (lv_obj_is_hidden(obj)) {
        return;
    }
    if (lv_obj_is_clickable(obj) && !lv_obj_has_state(obj, LV_STATE_DISABLED) && handles_tap(obj)) {
        lv_area_t area;
        lv_obj_get_click_area(obj, &area);
        const lv_point_t nearest{std::clamp(point.x, area.x1, area.x2),
                                 std::clamp(point.y, area.y1, area.y2)};
        const int64_t dx = nearest.x - point.x;
        const int64_t dy = nearest.y - point.y;
        out.push_back({obj, nearest, dx * dx + dy * dy});
    }
    const uint32_t n = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        collect_candidates(lv_obj_get_child(obj, static_cast<int32_t>(i)), point, out);
    }
}

/// Distance in px to the nearest control a tap could reach, or nullopt when none
/// is reachable. A control covered by another object or scrolled out of its
/// parent is not reachable.
std::optional<int32_t> nearest_reachable_px(lv_display_t* disp, lv_point_t point) {
    std::vector<Candidate> candidates;
    for (lv_obj_t* layer :
         {lv_display_get_layer_sys(disp), lv_display_get_layer_top(disp),
          lv_display_get_screen_active(disp), lv_display_get_layer_bottom(disp)}) {
        if (layer != nullptr) {
            collect_candidates(layer, point, candidates);
        }
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Candidate& a, const Candidate& b) { return a.dist_sq < b.dist_sq; });
    for (const Candidate& c : candidates) {
        if (is_descendant_or_self(search(disp, c.nearest), c.obj)) {
            return static_cast<int32_t>(std::lround(std::sqrt(static_cast<double>(c.dist_sq))));
        }
    }
    return std::nullopt;
}

/// The pointer state between a press and its release.
struct PressTrack {
    bool pressed = false;
    bool moved = false;
    lv_point_t start{};
};
PressTrack s_press;

} // namespace

bool is_static_xml_name(std::string_view name) {
    if (name.empty() || name.size() > kMaxNameLen) {
        return false;
    }
    const uint64_t h = helix::fnv1a64_text(name);
    for (const auto& chunk : kXmlNameChunks) {
        if (std::find(chunk.first, chunk.last, h) != chunk.last) {
            return true;
        }
    }
    return false;
}

std::string control_key(lv_obj_t* obj) {
    for (; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        const char* name = lv_obj_get_name(obj);
        if (name != nullptr && name[0] != '\0') {
            return is_static_xml_name(name) ? std::string(name) : std::string("other");
        }
    }
    return "other";
}

bool reacts_to_tap(lv_obj_t* obj) {
    for (; obj != nullptr; obj = lv_obj_get_parent(obj)) {
        if (handles_tap(obj)) {
            return true;
        }
        if (!lv_obj_is_event_bubble(obj)) {
            return false;
        }
    }
    return false;
}

const char* distance_bucket(std::optional<int32_t> dp) {
    if (!dp) {
        return kMissBuckets[4];
    }
    if (*dp < 8) {
        return kMissBuckets[0];
    }
    if (*dp < 24) {
        return kMissBuckets[1];
    }
    if (*dp < 48) {
        return kMissBuckets[2];
    }
    return kMissBuckets[3];
}

std::string layout_key(std::optional<int> ui_scale_percent) {
    std::string key = helix::breakpoint_name(helix::widget_size::current_breakpoint());
    key += ':';
    if (ui_scale_percent) {
        key += std::to_string((*ui_scale_percent + 5) / 10 * 10);
    } else {
        key += "auto";
    }
    return key;
}

TapClass classify(lv_display_t* disp, lv_point_t point) {
    TapClass out;
    out.target = search(disp, point);
    if (out.target != nullptr && lv_obj_has_state(out.target, LV_STATE_DISABLED)) {
        out.kind = TapKind::Disabled;
        return out;
    }
    if (out.target != nullptr && reacts_to_tap(out.target)) {
        out.kind = TapKind::Hit;
        return out;
    }
    out.kind = TapKind::Miss;
    if (const auto px = nearest_reachable_px(disp, point)) {
        const int32_t dpi = std::max<int32_t>(1, lv_display_get_dpi(disp));
        out.nearest_dp = *px * 160 / dpi;
    }
    return out;
}

void on_pointer_sample(lv_indev_t* indev, bool pressed, lv_point_t point) {
    if (pressed) {
        if (!s_press.pressed) {
            s_press = {true, false, point};
            return;
        }
        const int32_t slop = lv_dpx(LV_INDEV_DEF_SCROLL_LIMIT);
        if (std::abs(point.x - s_press.start.x) > slop ||
            std::abs(point.y - s_press.start.y) > slop ||
            lv_indev_get_scroll_obj(indev) != nullptr) {
            s_press.moved = true;
        }
        return;
    }
    if (!s_press.pressed) {
        return;
    }
    const PressTrack press = s_press;
    s_press = {};
    auto& tm = TelemetryManager::instance();
    if (press.moved || !tm.is_enabled()) {
        return;
    }
    lv_display_t* disp = lv_indev_get_display(indev);
    if (disp == nullptr) {
        return;
    }
    const TapClass tap = classify(disp, press.start);
    tm.notify_tap();
    if (tap.kind == TapKind::Disabled) {
        tm.notify_disabled_tap(control_key(tap.target));
    } else if (tap.kind == TapKind::Miss) {
        const auto& display = DisplaySettingsManager::instance();
        const std::optional<int> scale = display.is_ui_scale_automatic()
                                             ? std::nullopt
                                             : std::optional<int>(display.get_ui_scale_percent());
        tm.notify_touch_miss(layout_key(scale) + ":" + distance_bucket(tap.nearest_dp));
    }
}

} // namespace helix::tap_audit
