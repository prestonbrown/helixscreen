// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "ui_user_icons.h"

#include "ui_icon_image.h"
#include "ui_icon_picker.h"

#include "user_icons.h"

#include <spdlog/spdlog.h>

#include <filesystem>
#include <map>
#include <optional>

namespace helix::ui::user_icons {

namespace files = ::helix::user_icons;

namespace {

struct State {
    files::Store store;
    bool scanned = false;
    /// name -> the cache file it is registered from.
    std::map<std::string, std::string> registered;

    State(std::string icons_dir, std::string cache_dir)
        : store(std::move(icons_dir), std::move(cache_dir)) {}

    void ensure_scanned() {
        if (!scanned) {
            store.scan();
            scanned = true;
        }
    }

    bool register_name(const std::string& name) {
        const std::string bin = store.cached_bin(name);
        if (bin.empty()) {
            return false;
        }
        const auto status =
            icon::register_image_icon(files::icon_source(name), bin, "image_broken_variant");
        if (status != icon::ImageIconStatus::Ok) {
            spdlog::warn("[UserIcons] {} did not load from its cache ({})", name, bin);
            return false;
        }
        registered[name] = bin;
        return true;
    }
};

std::optional<State>& state() {
    static std::optional<State> s;
    return s;
}

bool resolve(const std::string& source) {
    State* s = state() ? &*state() : nullptr;
    const std::string name = files::name_of(source);
    if (!s || name.empty()) {
        return false;
    }
    s->ensure_scanned();
    if (!s->store.find(name)) {
        s->store.scan(); // a file dropped in since the last read
    }
    return s->register_name(name);
}

} // namespace

void init(const std::string& icons_dir, const std::string& cache_dir) {
    std::error_code ec;
    std::filesystem::create_directories(icons_dir, ec);
    std::filesystem::create_directories(cache_dir, ec);
    state().emplace(icons_dir, cache_dir);
    icon::set_image_icon_resolver(resolve);
    set_custom_icon_provider(pickable_sources);
    spdlog::debug("[UserIcons] Icons folder {}", icons_dir);
}

void shutdown() {
    icon::set_image_icon_resolver({});
    set_custom_icon_provider({});
    if (State* s = state() ? &*state() : nullptr) {
        for (const auto& [name, bin] : s->registered) {
            icon::unregister_image_icon(files::icon_source(name));
        }
    }
    state().reset();
}

std::vector<std::string> pickable_sources() {
    State* s = state() ? &*state() : nullptr;
    if (!s) {
        return {};
    }
    s->store.scan();
    s->scanned = true;
    std::vector<std::string> sources;
    for (const std::string& name : s->store.usable_names()) {
        if (!s->store.cached_bin(name).empty()) {
            sources.push_back(files::icon_source(name));
        }
    }
    return sources;
}

void refresh() {
    State* s = state() ? &*state() : nullptr;
    if (!s) {
        return;
    }
    s->store.scan();
    s->scanned = true;
    std::vector<std::string> gone;
    for (const auto& [name, bin] : s->registered) {
        const std::string now = s->store.cached_bin(name);
        if (now.empty()) {
            gone.push_back(name);
        } else if (now != bin) {
            s->register_name(name); // the file was replaced: every label showing it redraws
        }
    }
    for (const std::string& name : gone) {
        icon::unregister_image_icon(files::icon_source(name));
        s->registered.erase(name);
    }
}

} // namespace helix::ui::user_icons
