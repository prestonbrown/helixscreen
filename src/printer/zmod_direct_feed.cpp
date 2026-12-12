// SPDX-License-Identifier: GPL-3.0-or-later

#include "zmod_direct_feed.h"

#include "config.h"
#include "json_utils.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix::zmod_direct_feed {

namespace {

constexpr const char* kRecordKey = "ams/zmod_direct_feed_saved";

Settings read_fields(const nlohmann::json& obj, const Settings& fallback) {
    Settings s = fallback;
    if (const auto v = json_util::read_integer_field(obj, "autoinsert")) {
        s.autoinsert = *v;
    }
    if (const auto v = json_util::read_integer_field(obj, "silent")) {
        s.silent = *v;
    }
    if (const auto v = json_util::read_integer_field(obj, "use_trash_on_print")) {
        s.use_trash_on_print = *v;
    }
    return s;
}

std::string save_call(const Settings& s) {
    return fmt::format("{} AUTOINSERT={} SILENT={} USE_TRASH_ON_PRINT={}", kSaveMacro, s.autoinsert,
                       s.silent, s.use_trash_on_print);
}

} // namespace

Settings read_settings(const nlohmann::json& variables) {
    return read_fields(variables, Settings{});
}

std::string enable_gcode() {
    return save_call(Settings{0, kSilentWithoutIfs, 0});
}

std::string restore_gcode(const std::optional<Settings>& saved) {
    if (!saved || feeds_direct(*saved)) {
        return fmt::format("{} SILENT=0", kSaveMacro);
    }
    return save_call(*saved);
}

std::optional<Settings> ConfigSavedSettingsStore::load() const {
    Config* config = Config::get_instance();
    if (config == nullptr) {
        return std::nullopt;
    }
    const auto record =
        config->get<nlohmann::json>(config->df() + kRecordKey, nlohmann::json(nullptr));
    if (!record.is_object()) {
        return std::nullopt;
    }
    return read_fields(record, Settings{});
}

void ConfigSavedSettingsStore::save(const Settings& s) {
    Config* config = Config::get_instance();
    if (config == nullptr) {
        spdlog::warn("[ZmodDirectFeed] no config to keep the user's settings in");
        return;
    }
    config->set<nlohmann::json>(config->df() + kRecordKey,
                                nlohmann::json{{"autoinsert", s.autoinsert},
                                               {"silent", s.silent},
                                               {"use_trash_on_print", s.use_trash_on_print}});
    config->save();
}

void ConfigSavedSettingsStore::clear() {
    Config* config = Config::get_instance();
    if (config == nullptr) {
        return;
    }
    config->set<nlohmann::json>(config->df() + kRecordKey, nlohmann::json(nullptr));
    config->save();
}

} // namespace helix::zmod_direct_feed
