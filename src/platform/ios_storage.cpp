// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/ios_storage.h"

#ifdef HELIX_PLATFORM_IOS
#include "system/child_process.h"

#include <spdlog/spdlog.h>

#include <SDL.h>
#include <cstdlib>
#include <filesystem>
#endif

namespace helix {

namespace {

std::string without_trailing_slash(std::string path) {
    while (path.size() > 1 && path.back() == '/') {
        path.pop_back();
    }
    return path;
}

} // namespace

IosStorageLayout ios_storage_layout(const std::string& bundle_dir, const std::string& pref_dir) {
    return {without_trailing_slash(bundle_dir), without_trailing_slash(pref_dir) + "/config"};
}

#ifdef HELIX_PLATFORM_IOS

namespace {

std::string take_sdl_path(char* path) {
    std::string out = path != nullptr ? path : "";
    SDL_free(path);
    return out;
}

void set_unless_present(const char* name, const std::string& value) {
    if (const char* existing = std::getenv(name); existing != nullptr && *existing != '\0') {
        spdlog::info("[iOSStorage] {} already set: {}", name, existing);
        return;
    }
    set_process_env(name, value.c_str());
    spdlog::info("[iOSStorage] {}={}", name, value);
}

} // namespace

void ios_configure_storage() {
    const std::string bundle = take_sdl_path(SDL_GetBasePath());
    const std::string pref = take_sdl_path(SDL_GetPrefPath("HelixScreen", "HelixScreen"));
    if (bundle.empty() || pref.empty()) {
        spdlog::error("[iOSStorage] SDL reported no {} path: {}", bundle.empty() ? "bundle" : "app",
                      SDL_GetError());
        return;
    }

    const IosStorageLayout layout = ios_storage_layout(bundle, pref);
    std::error_code ec;
    std::filesystem::create_directories(layout.config_dir, ec);
    if (ec) {
        spdlog::error("[iOSStorage] Cannot create {}: {}", layout.config_dir, ec.message());
        return;
    }
    set_unless_present("HELIX_DATA_DIR", layout.data_dir);
    set_unless_present("HELIX_CONFIG_DIR", layout.config_dir);
}

#endif // HELIX_PLATFORM_IOS

} // namespace helix
