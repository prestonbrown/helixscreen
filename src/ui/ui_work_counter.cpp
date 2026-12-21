// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_work_counter.h"

#include "lvgl.h"
#include "lvgl/src/display/lv_display_private.h"     // screens[]: no public screen iterator
#include "lvgl/src/image/lv_image_decoder_private.h" // open_cb: no public decode hook

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

namespace helix::ui {

namespace {

UiWorkSample g_totals;
bool g_in_refresh = false;

constexpr std::size_t kMaxPathsPerWindow = 4096;

// Decoders run on the draw thread when LVGL draws on one, so their tally is locked.
struct DecodeTally {
    std::mutex mu;
    std::array<std::pair<lv_image_decoder_t*, lv_image_decoder_open_f_t>, 16> wrapped{};
    std::size_t wrapped_count = 0;
    std::unordered_map<std::string, uint32_t> window_of_path;
    uint32_t window = 1;
    uint32_t decodes = 0;
    uint32_t repeats = 0;
    uint64_t decode_us = 0;
    std::unordered_map<std::string, uint32_t> count_of_source;
};
DecodeTally& tally() {
    static DecodeTally t;
    return t;
}

// An encoded image in memory (PNG or JPEG bytes) is a decode too; the binary decoder
// opening a raw pixel map in memory is not.
const char* decode_source_key(const lv_image_decoder_t* decoder,
                              const lv_image_decoder_dsc_t* dsc) {
    if (!dsc->src) {
        return nullptr;
    }
    if (dsc->src_type == LV_IMAGE_SRC_FILE) {
        // The file name alone: a path carries the device's user and install directories.
        const char* path = static_cast<const char*>(dsc->src);
        const char* slash = std::strrchr(path, '/');
        return slash ? slash + 1 : path;
    }
    if (dsc->src_type == LV_IMAGE_SRC_VARIABLE && decoder->name &&
        std::strcmp(decoder->name, "BIN") != 0) {
        return decoder->name;
    }
    return nullptr;
}

lv_result_t counted_open(lv_image_decoder_t* decoder, lv_image_decoder_dsc_t* dsc) {
    lv_image_decoder_open_f_t original = nullptr;
    const char* key = nullptr;
    {
        DecodeTally& t = tally();
        std::lock_guard<std::mutex> lock(t.mu);
        for (std::size_t i = 0; i < t.wrapped_count; ++i) {
            if (t.wrapped[i].first == decoder) {
                original = t.wrapped[i].second;
            }
        }
        if (original && dsc->src_type == LV_IMAGE_SRC_FILE && dsc->src) {
            ++t.decodes;
            // Only the current window's entries can mark a repeat, so a window never holds
            // more than the paths drawn in it.
            if (t.window_of_path.size() >= kMaxPathsPerWindow) {
                t.window_of_path.clear();
            }
            uint32_t& seen = t.window_of_path[static_cast<const char*>(dsc->src)];
            if (seen == t.window) {
                ++t.repeats;
            }
            seen = t.window;
        }
        if (original) {
            key = decode_source_key(decoder, dsc);
        }
    }
    if (!original) {
        return LV_RESULT_INVALID;
    }
    const auto start = std::chrono::steady_clock::now();
    const lv_result_t res = original(decoder, dsc);
    if (key) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                            std::chrono::steady_clock::now() - start)
                            .count();
        DecodeTally& t = tally();
        std::lock_guard<std::mutex> lock(t.mu);
        ++t.count_of_source[key];
        t.decode_us += static_cast<uint64_t>(us);
    }
    return res;
}

// Wraps each decoder's open once; a decoder created since (after lv_init, or one an
// image library added) is wrapped at the next sample.
void hook_decoders() {
    DecodeTally& t = tally();
    std::lock_guard<std::mutex> lock(t.mu);
    for (lv_image_decoder_t* d = lv_image_decoder_get_next(nullptr); d;
         d = lv_image_decoder_get_next(d)) {
        if (!d->open_cb || d->open_cb == counted_open) {
            continue;
        }
        std::size_t slot = t.wrapped_count;
        for (std::size_t i = 0; i < t.wrapped_count; ++i) {
            if (t.wrapped[i].first == d) {
                slot = i;
            }
        }
        if (slot == t.wrapped.size()) {
            continue;
        }
        t.wrapped[slot] = {d, d->open_cb};
        if (slot == t.wrapped_count) {
            ++t.wrapped_count;
        }
        d->open_cb = counted_open;
    }
}

void read_decodes(UiWorkSample& s, bool new_window) {
    DecodeTally& t = tally();
    std::lock_guard<std::mutex> lock(t.mu);
    s.image_decodes = t.decodes;
    s.repeat_image_decodes = t.repeats;
    if (new_window) {
        ++t.window;
        t.window_of_path.clear();
    }
}

// A layout pass inside a refresh is the frame's own; one outside it was forced by code
// that asked for a size before the frame.
void on_display_event(lv_event_t* e) {
    switch (lv_event_get_code(e)) {
    case LV_EVENT_REFR_START:
        ++g_totals.refreshes;
        g_in_refresh = true;
        break;
    case LV_EVENT_REFR_READY:
        g_in_refresh = false;
        break;
    case LV_EVENT_UPDATE_LAYOUT_COMPLETED:
        if (!g_in_refresh) {
            ++g_totals.forced_layouts;
        }
        break;
    default:
        break;
    }
}

// Re-hooked on every sample so a display created since the last one is the one watched,
// and the hook never stacks.
void watch(lv_display_t* display) {
    if (!display) {
        return;
    }
    lv_display_remove_event_cb_with_user_data(display, on_display_event, nullptr);
    lv_display_add_event_cb(display, on_display_event, LV_EVENT_REFR_START, nullptr);
    lv_display_add_event_cb(display, on_display_event, LV_EVENT_REFR_READY, nullptr);
    lv_display_add_event_cb(display, on_display_event, LV_EVENT_UPDATE_LAYOUT_COMPLETED, nullptr);
}

uint32_t count_tree(lv_obj_t* obj) {
    if (!obj) {
        return 0;
    }
    uint32_t n = 1;
    const uint32_t children = lv_obj_get_child_count(obj);
    for (uint32_t i = 0; i < children; ++i) {
        n += count_tree(lv_obj_get_child(obj, static_cast<int32_t>(i)));
    }
    return n;
}

uint32_t count_live(lv_display_t* display) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < display->screen_cnt; ++i) {
        n += count_tree(display->screens[i]);
    }
    n += count_tree(lv_display_get_layer_bottom(display));
    n += count_tree(lv_display_get_layer_top(display));
    n += count_tree(lv_display_get_layer_sys(display));
    return n;
}

uint32_t grew(uint32_t from, uint32_t to) {
    return to > from ? to - from : 0;
}

} // namespace

UiWork ui_work_between(const UiWorkSample& from, const UiWorkSample& to) {
    UiWork w;
    w.widgets_created = grew(from.widgets_created, to.widgets_created);
    w.forced_layouts = grew(from.forced_layouts, to.forced_layouts);
    w.sync_refreshes = grew(from.refreshes, to.refreshes);
    w.image_decodes = grew(from.image_decodes, to.image_decodes);
    w.repeat_image_decodes = grew(from.repeat_image_decodes, to.repeat_image_decodes);
    // Whatever was created and is not part of the growth in live widgets was deleted.
    const int64_t net = static_cast<int64_t>(to.live_widgets) - from.live_widgets;
    const int64_t deleted = static_cast<int64_t>(w.widgets_created) - net;
    w.widgets_deleted = deleted > 0 ? static_cast<uint32_t>(deleted) : 0;
    return w;
}

void note_widget_created() {
    ++g_totals.widgets_created;
}

UiWorkSample sample_ui_work_counters() {
    watch(lv_display_get_default());
    UiWorkSample s = g_totals;
    s.live_widgets = 0;
    read_decodes(s, false);
    return s;
}

void hook_image_decoders() {
    hook_decoders();
}

ImageDecodeTotals image_decode_totals(std::size_t top_n) {
    ImageDecodeTotals out;
    DecodeTally& t = tally();
    std::lock_guard<std::mutex> lock(t.mu);
    for (const auto& [source, n] : t.count_of_source) {
        out.decodes += n;
        out.top.emplace_back(source, n);
    }
    out.decode_us = t.decode_us;
    std::sort(out.top.begin(), out.top.end(),
              [](const auto& a, const auto& b) { return a.second > b.second; });
    if (out.top.size() > top_n) {
        out.top.resize(top_n);
    }
    return out;
}

UiWorkSample sample_ui_work(lv_display_t* display) {
    watch(display);
    hook_decoders();
    UiWorkSample s = g_totals;
    s.live_widgets = display ? count_live(display) : 0;
    read_decodes(s, true);
    return s;
}

} // namespace helix::ui
