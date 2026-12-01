// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_sounds.h"

#include "core/data_root_resolver.h"
#include "core/text_io.h"
#include "json_utils.h"
#include "sound_manager.h"
#include "sound_theme.h"
#include "web_setup_files.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <set>
#include <system_error>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

constexpr const char* kThemeExt = ".json";

SetupReply json_reply(int status, const nlohmann::json& j) {
    return {status, json_util::safe_dump(j)};
}

/// The theme names (`<name>.json`) in @p dir.
std::set<std::string> themes_in(const std::string& dir) {
    std::set<std::string> names;
    std::error_code ec;
    for (const auto& e : std::filesystem::directory_iterator(dir, ec)) {
        const std::string f = e.path().filename().string();
        if (f.size() > 5 && f.compare(f.size() - 5, 5, kThemeExt) == 0) {
            names.insert(f.substr(0, f.size() - 5));
        }
    }
    return names;
}

} // namespace

bool is_valid_theme_name(const std::string& name) {
    return !name.empty() && name.size() <= 32 &&
           std::all_of(name.begin(), name.end(), [](unsigned char c) {
               return std::islower(c) || std::isdigit(c) || c == '_' || c == '-';
           });
}

std::shared_ptr<FileUpload> FileUpload::open(const std::string& final_path, Validate validate,
                                             std::string reply_name) {
    std::shared_ptr<FileUpload> u(new FileUpload());
    u->final_path_ = final_path;
    u->tmp_path_ = final_path + ".part";
    u->validate_ = std::move(validate);
    u->reply_name_ = std::move(reply_name);
    u->out_.open(u->tmp_path_, std::ios::binary | std::ios::trunc);
    if (!u->out_) {
        return nullptr;
    }
    return u;
}

FileUpload::~FileUpload() {
    if (out_.is_open()) {
        out_.close();
    }
    if (!done_) {
        std::error_code ec;
        std::filesystem::remove(tmp_path_, ec);
    }
}

bool FileUpload::write(const char* data, size_t size) {
    out_.write(data, static_cast<std::streamsize>(size));
    return static_cast<bool>(out_);
}

SetupReply FileUpload::finish() {
    out_.flush();
    const bool written = static_cast<bool>(out_);
    out_.close();
    if (!written) {
        return json_reply(507, {{"reason", "write_failed"}});
    }
    if (!validate_ || !validate_(tmp_path_)) {
        return json_reply(400, {{"reason", "invalid_theme"}});
    }
    // Never replaces a file that appeared while this one arrived.
    std::error_code ec;
    if (std::filesystem::exists(final_path_, ec)) {
        return json_reply(409, {{"reason", "exists"}});
    }
    std::filesystem::rename(tmp_path_, final_path_, ec);
    if (ec) {
        return json_reply(507, {{"reason", "write_failed"}});
    }
    done_ = true;
    spdlog::info("[WebSetup] Sound theme '{}' uploaded by a paired browser", reply_name_);
    return json_reply(201, {{"name", reply_name_}});
}

SoundsEndpoint::SoundsEndpoint(Env env) : env_(std::move(env)) {}

bool SoundsEndpoint::user_theme_exists(const std::string& name) const {
    std::error_code ec;
    return std::filesystem::exists(env_.user_dir + "/" + name + kThemeExt, ec);
}

bool SoundsEndpoint::shipped_theme_exists(const std::string& name) const {
    std::error_code ec;
    return std::filesystem::exists(env_.shipped_dir + "/" + name + kThemeExt, ec);
}

SetupReply SoundsEndpoint::handle(SetupRoute route, const std::string& body,
                                  const std::string& query) {
    switch (route) {
    case SetupRoute::GetSounds: {
        const std::string active = env_.active_theme ? env_.active_theme() : std::string();
        const auto user = themes_in(env_.user_dir);
        std::set<std::string> all = themes_in(env_.shipped_dir);
        all.insert(user.begin(), user.end());
        nlohmann::json list = nlohmann::json::array();
        for (const std::string& name : all) {
            list.push_back(
                {{"name", name}, {"user", user.count(name) > 0}, {"active", name == active}});
        }
        return json_reply(200, {{"themes", std::move(list)}, {"max_bytes", kMaxSoundThemeBytes}});
    }
    case SetupRoute::UploadSound: {
        const std::string name = query_param(query, "name");
        if (!is_valid_theme_name(name)) {
            return json_reply(400, {{"reason", "bad_name"}});
        }
        const auto length = text_io::parse_int<unsigned long long>(body);
        if (!length || *length == 0) {
            return json_reply(400, {{"reason", "empty"}});
        }
        if (*length > kMaxSoundThemeBytes) {
            return json_reply(413, {{"reason", "too_large"}, {"max_bytes", kMaxSoundThemeBytes}});
        }
        if (shipped_theme_exists(name)) {
            return json_reply(409, {{"reason", "shipped_name"}});
        }
        if (user_theme_exists(name)) {
            return json_reply(409, {{"reason", "exists"}});
        }
        std::error_code ec;
        std::filesystem::create_directories(env_.user_dir, ec);
        if (env_.free_bytes && env_.free_bytes(env_.user_dir) < *length + kSpareDiskBytes) {
            return json_reply(507, {{"reason", "no_space"}});
        }
        SetupReply r;
        r.upload = FileUpload::open(env_.user_dir + "/" + name + kThemeExt, env_.valid_theme, name);
        if (!r.upload) {
            return json_reply(507, {{"reason", "write_failed"}});
        }
        return r;
    }
    case SetupRoute::DownloadSound: {
        const std::string name = query_param(query, "name");
        if (!is_valid_theme_name(name) || !user_theme_exists(name)) {
            return json_reply(404, {{"reason", "no_theme"}});
        }
        SetupReply r;
        r.download = FileDownload::open(env_.user_dir + "/" + name + kThemeExt);
        if (!r.download) {
            return json_reply(404, {{"reason", "no_theme"}});
        }
        r.content_type = "application/json";
        r.filename = name + kThemeExt;
        return r;
    }
    case SetupRoute::DeleteSound: {
        const auto j = nlohmann::json::parse(body, nullptr, false);
        const std::string name = j.is_object() ? json_util::safe_string(j, "name") : "";
        if (!is_valid_theme_name(name) || !user_theme_exists(name)) {
            return json_reply(404, {{"reason", "no_theme"}});
        }
        if (env_.active_theme && env_.active_theme() == name) {
            return json_reply(409, {{"reason", "in_use"}});
        }
        std::error_code ec;
        std::filesystem::remove(env_.user_dir + "/" + name + kThemeExt, ec);
        if (ec) {
            return json_reply(500, {{"reason", "delete_failed"}});
        }
        spdlog::info("[WebSetup] Sound theme '{}' deleted by a paired browser", name);
        return json_reply(200, {{"deleted", name}});
    }
    default:
        break;
    }
    return {404};
}

SoundsEndpoint::Env app_sounds_env() {
    SoundsEndpoint::Env env;
    env.user_dir = helix::writable_path("sounds");
    env.shipped_dir = helix::get_data_dir() + "/assets/config/sounds";
    env.active_theme = [] { return SoundManager::instance().get_current_theme(); };
    env.valid_theme = [](const std::string& path) {
        // The parser the app loads themes with; a theme with no sound plays nothing.
        const auto theme = SoundThemeParser::load_from_file(path);
        return theme && !theme->sounds.empty();
    };
    env.free_bytes = disk_free_bytes;
    return env;
}

} // namespace helix::web_setup
