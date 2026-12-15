// SPDX-License-Identifier: GPL-3.0-or-later

#include "zmod_direct_feed.h"

#include "config.h"
#include "json_utils.h"

#include <spdlog/spdlog.h>

#include "hv/json.hpp"

namespace helix::zmod_direct_feed {

namespace {

/// Per printer (under Config::df()); vendor-named, so it stays in this module.
constexpr const char* kRecordKey = "ams/zmod_direct_feed_saved";

/// @p key's value when it is an integer in [0, @p max], else @p fallback: a
/// value outside the range reads as the default, as GET_ZMOD_DATA reads it.
int read_setting(const nlohmann::json& obj, const char* key, int max, int fallback) {
    const auto v = json_util::read_integer_field(obj, key);
    return v && *v >= 0 && *v <= max ? *v : fallback;
}

constexpr const char* kRemoveFilamentKey = "remove_filament";

Settings read_fields(const nlohmann::json& obj) {
    const Settings defaults;
    Settings s;
    s.autoinsert = read_setting(obj, "autoinsert", 1, defaults.autoinsert);
    s.silent = read_setting(obj, "silent", 2, defaults.silent);
    s.use_trash_on_print = read_setting(obj, "use_trash_on_print", 2, defaults.use_trash_on_print);
    // END_PRINT unloads on any non-zero integer, unlike GET_ZMOD_DATA's 0..1
    // range, and a SAVE_ZMOD_DATA can keep only 0 or 1: that is the value kept.
    const auto remove = json_util::read_integer_field(obj, kRemoveFilamentKey);
    s.remove_filament = remove ? (*remove != 0 ? 1 : 0) : *defaults.remove_filament;
    return s;
}

std::string save_call(const Settings& s) {
    std::string call = fmt::format("{} AUTOINSERT={} SILENT={} USE_TRASH_ON_PRINT={}", kSaveMacro,
                                   s.autoinsert, s.silent, s.use_trash_on_print);
    if (s.remove_filament) {
        call += fmt::format(" REMOVE_FILAMENT={}", *s.remove_filament);
    }
    return call;
}

} // namespace

Settings read_settings(const nlohmann::json& variables) {
    return read_fields(variables);
}

std::string enable_gcode() {
    return save_call(Settings{0, kSilentWithoutIfs, 0, 0});
}

std::string restore_gcode(const std::optional<Settings>& saved) {
    if (!saved) {
        return fmt::format("{} SILENT=0", kSaveMacro);
    }
    if (feeds_direct(*saved)) {
        return saved->remove_filament ? fmt::format("{} SILENT=0 REMOVE_FILAMENT={}", kSaveMacro,
                                                    *saved->remove_filament)
                                      : fmt::format("{} SILENT=0", kSaveMacro);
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
    Settings saved = read_fields(record);
    if (!record.contains(kRemoveFilamentKey)) {
        saved.remove_filament.reset();
    }
    return saved;
}

void ConfigSavedSettingsStore::save(const Settings& s) {
    Config* config = Config::get_instance();
    if (config == nullptr) {
        spdlog::warn("[ZmodDirectFeed] no config to keep the user's settings in");
        return;
    }
    nlohmann::json record{{"autoinsert", s.autoinsert},
                          {"silent", s.silent},
                          {"use_trash_on_print", s.use_trash_on_print}};
    if (s.remove_filament) {
        record[kRemoveFilamentKey] = *s.remove_filament;
    }
    config->set<nlohmann::json>(config->df() + kRecordKey, record);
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
