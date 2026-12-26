// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "config.h"
#include "gcode_gl_fallback.h"
#include "system/drm_render_driver.h"
#include "system/telemetry_manager.h"

#include <atomic>
#include <fstream>
#include <utility>

using json = nlohmann::json;
using namespace helix;

namespace {

/// Keeps [A-Za-z0-9 .+_-] (and ',' when allowed), drops everything else, collapses
/// runs of spaces, cuts to @p max_len and trims trailing spaces.
std::string sanitize_hardware_text(const std::string& text, size_t max_len, bool allow_comma) {
    std::string out;
    for (char c : text) {
        const bool keep = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                          (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '_' || c == '-' ||
                          c == ' ' || (allow_comma && c == ',');
        if (!keep) {
            continue;
        }
        if (c == ' ' && (out.empty() || out.back() == ' ')) {
            continue;
        }
        out.push_back(c);
    }
    if (out.size() > max_len) {
        out.resize(max_len);
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    return out;
}

/// Longest device-tree property read whole; a `compatible` list runs to a few hundred bytes.
constexpr size_t kMaxDeviceTreeProperty = 4096;

/// Property @p name from the first of @p roots that holds it; "" when none does,
/// when it is longer than kMaxDeviceTreeProperty (a cut list would name a middle
/// entry) or off Linux.
std::string read_device_tree_property(const std::vector<std::string>& roots, const char* name) {
#if defined(__linux__)
    for (const auto& root : roots) {
        std::ifstream in(root + "/" + name, std::ios::binary);
        if (!in.good()) {
            continue;
        }
        std::string bytes(kMaxDeviceTreeProperty, '\0');
        in.read(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        const auto got = static_cast<size_t>(in.gcount());
        if (got == bytes.size()) {
            return {};
        }
        bytes.resize(got);
        return bytes;
    }
#else
    (void)roots;
    (void)name;
#endif
    return {};
}

/// @p renderer without its "(R)" and "(TM)" marks.
std::string strip_trademark_marks(const char* renderer) {
    std::string text(renderer);
    for (const char* mark : {"(R)", "(TM)"}) {
        for (auto at = text.find(mark); at != std::string::npos; at = text.find(mark)) {
            text.erase(at, std::char_traits<char>::length(mark));
        }
    }
    return text;
}

} // namespace

namespace helix {
namespace telemetry_context {
std::atomic<int> print_state_int{-1};
std::atomic<int> active_panel_int{-1};
std::atomic<bool> gcode_renderer_loaded{false};
std::atomic<int> klippy_state_int{-1};
std::atomic<bool> screensaver_active{false};
std::atomic<bool> awake_hold_held{false};
std::atomic<bool> job_holding_machine{false};
std::atomic<bool> awake_holds_lapsed{false};
std::atomic<int> gcode_viewer_render_mode{0};
std::atomic<uint32_t> gcode_watchdog_kicks{0};
TimedState conn_state{-1};
TimedState display_sleep{0};

namespace {
// Strings cannot be atomics; one lock guards both. Writers hold it for a
// string copy, so a reader on the monitor thread never waits on a wedged main
// thread. Never destroyed: NavigationManager publishes from its own teardown,
// which can run after this file's statics are gone.
struct ScreenContext {
    std::mutex mutex;
    GlRenderer gl_renderer;
    GlRenderer persisted_gl_renderer; ///< previous run's, for the session event only
    std::string top_overlay;
    std::string top_modal;
};

ScreenContext& screen_context() {
    static auto* context = new ScreenContext();
    return *context;
}
} // namespace

void set_gl_renderer(const char* raw_renderer, const char* raw_version, bool refused) {
    GlRenderer recorded;
    recorded.name = normalize_gl_renderer(raw_renderer);
    recorded.software = gcode::gl_renderer_is_software(raw_renderer);
    recorded.driver = normalize_gl_driver_tag(raw_renderer);
    recorded.version = normalize_gl_version(raw_version);
    recorded.denylisted = refused;
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    ctx.gl_renderer = std::move(recorded);
}

GlRenderer gl_renderer() {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return ctx.gl_renderer;
}

GlRenderer prior_run_gl_renderer() {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return ctx.persisted_gl_renderer;
}

void seed_persisted_gl_renderer(GlRenderer persisted) {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    ctx.persisted_gl_renderer = std::move(persisted);
}

namespace {
constexpr const char* kGlIdentityPath = "/display/gl_identity";
} // namespace

void persist_gl_renderer() {
    auto* cfg = Config::get_instance();
    if (cfg == nullptr) {
        return;
    }
    GlRenderer current;
    {
        auto& ctx = screen_context();
        std::lock_guard<std::mutex> lock(ctx.mutex);
        current = ctx.gl_renderer;
    }
    if (current.name.empty()) {
        return;
    }
    json identity = {{"renderer", current.name},
                     {"driver", current.driver},
                     {"version", current.version},
                     {"denylisted", current.denylisted},
                     {"software", current.software}};
    const json* stored = cfg->try_get_json(kGlIdentityPath);
    if (stored != nullptr && *stored == identity) {
        return;
    }
    cfg->set<json>(kGlIdentityPath, identity);
    cfg->save();
}

void load_persisted_gl_renderer() {
    auto* cfg = Config::get_instance();
    if (cfg == nullptr) {
        return;
    }
    const json* node = cfg->try_get_json(kGlIdentityPath);
    GlRenderer persisted;
    if (node != nullptr && node->is_object()) {
        const json& stored = *node;
        // Every value is re-sanitized: the file is user-writable.
        auto text = [&](const char* key) {
            const auto it = stored.find(key);
            return it != stored.end() && it->is_string() ? it->get<std::string>() : std::string();
        };
        auto flag = [&](const char* key) {
            const auto it = stored.find(key);
            return it != stored.end() && it->is_boolean() && it->get<bool>();
        };
        persisted.name = normalize_gl_renderer(text("renderer").c_str());
        persisted.driver = sanitize_hardware_text(text("driver"), 32, false);
        persisted.version = normalize_gl_version(text("version").c_str());
        persisted.denylisted = flag("denylisted");
        persisted.software = flag("software");
    }
    seed_persisted_gl_renderer(std::move(persisted));
}

void set_top_overlay(std::string overlay_id) {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    ctx.top_overlay = std::move(overlay_id);
}

std::string top_overlay() {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return ctx.top_overlay;
}

void set_top_modal(std::string component_name) {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    ctx.top_modal = std::move(component_name);
}

std::string top_modal() {
    auto& ctx = screen_context();
    std::lock_guard<std::mutex> lock(ctx.mutex);
    return ctx.top_modal;
}
} // namespace telemetry_context

std::string normalize_gl_renderer(const char* renderer) {
    constexpr size_t kMaxLen = 40;
    if (renderer == nullptr) {
        return {};
    }
    std::string text = strip_trademark_marks(renderer);
    const auto detail = text.find('(');
    if (detail != std::string::npos) {
        text.erase(detail);
    }
    return sanitize_hardware_text(text, kMaxLen, false);
}

std::string normalize_gl_driver_tag(const char* renderer) {
    constexpr size_t kMaxLen = 32;
    if (renderer == nullptr) {
        return {};
    }
    const std::string text = strip_trademark_marks(renderer);
    const auto open = text.find('(');
    if (open == std::string::npos) {
        return {};
    }
    auto tag = text.substr(open + 1);
    tag = tag.substr(0, tag.find_first_of("),"));
    return sanitize_hardware_text(tag, kMaxLen, false);
}

std::string normalize_gl_version(const char* version) {
    constexpr size_t kMaxLen = 48;
    return version == nullptr ? std::string() : sanitize_hardware_text(version, kMaxLen, false);
}

std::string normalize_dt_model(const std::string& bytes) {
    constexpr size_t kMaxLen = 48;
    return sanitize_hardware_text(bytes.substr(0, bytes.find('\0')), kMaxLen, false);
}

void add_host_hardware_identity(nlohmann::json& host, const std::vector<std::string>& dt_roots,
                                const std::string& drm_class_dir) {
    const std::string model = normalize_dt_model(read_device_tree_property(dt_roots, "model"));
    if (!model.empty()) {
        host["board_model"] = model;
    }
    const std::string soc =
        soc_from_dt_compatible(read_device_tree_property(dt_roots, "compatible"));
    if (!soc.empty()) {
        host["soc"] = soc;
    }
    const std::string gpu_driver =
        sanitize_hardware_text(drm_render_driver_name_at(drm_class_dir), 32, false);
    if (!gpu_driver.empty()) {
        host["gpu_driver"] = gpu_driver;
    }
}

std::string soc_from_dt_compatible(const std::string& bytes) {
    constexpr size_t kMaxLen = 32;
    const std::string list = bytes.substr(0, bytes.find_last_not_of('\0') + 1);
    const auto last_separator = list.rfind('\0');
    const size_t from = last_separator == std::string::npos ? 0 : last_separator + 1;
    return sanitize_hardware_text(list.substr(from), kMaxLen, true);
}

const char* gcode_render_mode_name(int mode) {
    switch (mode) {
    case 0:
        return "auto";
    case 1:
        return "3d";
    case 2:
        return "2d";
    case 3:
        return "thumbnail";
    default:
        return "unknown";
    }
}
} // namespace helix
