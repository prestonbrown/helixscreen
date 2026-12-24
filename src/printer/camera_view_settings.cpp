// SPDX-License-Identifier: GPL-3.0-or-later

#include "camera_view_settings.h"

#include "config.h"
#include "json_utils.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "webcam_selection.h"

#include <spdlog/spdlog.h>

#include <utility>

namespace helix::camera_views {

namespace {

/// Under the printer's section: an object keyed by webcam name.
constexpr const char* kViewsKey = "camera_views";

constexpr const char* kPrintScreenKey = "print_status_camera";

std::string views_path(const std::string& printer_id) {
    const Config* cfg = Config::get_instance();
    return (printer_id.empty() ? cfg->df() : "/printers/" + printer_id + "/") + kViewsKey;
}

/// The rotation and flips in @p node, a camera's entry or a tile's config. A
/// missing or wrong-typed field reads as unrotated, unflipped.
CameraViewSetting read_setting(const nlohmann::json& node) {
    CameraViewSetting s;
    const int rotation =
        static_cast<int>(json_util::read_integer_field(node, "rotation").value_or(0));
    s.rotation = (rotation == 90 || rotation == 180 || rotation == 270) ? rotation : 0;
    s.flip_h = json_util::read_field<bool>(node, "flip_h").value_or(false);
    s.flip_v = json_util::read_field<bool>(node, "flip_v").value_or(false);
    return s;
}

} // namespace

std::optional<CameraViewSetting> saved(const std::string& name, const std::string& printer_id) {
    const nlohmann::json* views = Config::get_instance()->try_get_json(views_path(printer_id));
    const nlohmann::json* entry = views ? json_util::find_object(*views, name.c_str()) : nullptr;
    if (!entry) {
        return std::nullopt;
    }
    return read_setting(*entry);
}

void save(const std::string& name, const CameraViewSetting& setting) {
    Config* cfg = Config::get_instance();
    // Indexed as a key, not a JSON pointer: a webcam name may hold '/' or '~'.
    nlohmann::json& views = cfg->get_json(views_path({}));
    if (!views.is_object()) {
        views = nlohmann::json::object();
    }
    views[name] = {
        {"rotation", setting.rotation}, {"flip_h", setting.flip_h}, {"flip_v", setting.flip_v}};
    cfg->save();
}

CameraViewSetting setting_for(const WebcamInfo& cam, const std::string& printer_id) {
    if (auto entry = saved(cam.name, printer_id)) {
        return *entry;
    }
    CameraViewSetting s;
    s.rotation = cam.rotation;
    return s;
}

CameraViewSetting view_of(const WebcamInfo& cam, const std::string& printer_id) {
    CameraViewSetting s = setting_for(cam, printer_id);
    s.flip_h = cam.flip_horizontal != s.flip_h;
    s.flip_v = cam.flip_vertical != s.flip_v;
    return s;
}

std::string print_screen_camera() {
    const Config* cfg = Config::get_instance();
    return cfg->get<std::string>(cfg->df() + kPrintScreenKey, std::string());
}

void set_print_screen_camera(const std::string& name) {
    Config* cfg = Config::get_instance();
    cfg->set<std::string>(cfg->df() + kPrintScreenKey, name);
    cfg->save();
}

void adopt_tile_settings(const std::vector<WebcamInfo>& cams) {
    if (cams.empty()) {
        return;
    }
    // The camera an Automatic tile shows when every camera is up. One that is
    // down now makes the pick land on another, whose settings these are not.
    std::vector<WebcamInfo> all_up = cams;
    for (auto& cam : all_up) {
        cam.unavailable_reason.clear();
    }
    // Copied out first: saving a tile rewrites the entries. Tiles on the
    // dashboard come first, so theirs win over a disabled tile's.
    std::vector<std::pair<std::string, nlohmann::json>> tiles;
    PanelWidgetConfig& layout = cached_panel_widget_config("home");
    for (const bool enabled : {true, false}) {
        for (size_t page = 0; page < layout.page_count(); ++page) {
            for (const auto& entry : std::as_const(layout).page_entries(page)) {
                if (entry.enabled == enabled && widget_type_id(entry.id) == "camera" &&
                    entry.config.is_object()) {
                    tiles.emplace_back(entry.id, entry.config);
                }
            }
        }
    }
    for (auto& [id, config] : tiles) {
        if (!config.contains("rotation") && !config.contains("flip_h") &&
            !config.contains("flip_v")) {
            continue;
        }
        const CameraViewSetting held = read_setting(config);
        if (held.rotation != 0 || held.flip_h || held.flip_v) {
            std::string name = json_util::safe_string(config, "source");
            if (name.empty()) {
                const auto pick = webcam::auto_pick(cams);
                const auto usual = webcam::auto_pick(all_up);
                if (!pick || !usual || pick->name != usual->name) {
                    continue; // The tile keeps its values for a later list
                }
                name = pick->name;
            }
            if (!saved(name)) {
                save(name, held);
                spdlog::info("[CameraViews] Tile '{}' rotation and flips now belong to camera '{}'",
                             id, name);
            }
        }
        config.erase("rotation");
        config.erase("flip_h");
        config.erase("flip_v");
        layout.set_widget_config(id, config);
    }
}

} // namespace helix::camera_views
