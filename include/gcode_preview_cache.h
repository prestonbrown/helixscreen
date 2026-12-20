// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace helix::gcode {

/// Shared prefix for preview copies in gcode_temp so DetailView and
/// PrintStatus reuse the same cached file instead of downloading twice.
inline constexpr const char* kPreviewCachePrefix = "preview_";

/// Name of the local cache file for @p file_key, e.g. "preview_<hash>.gcode".
/// Keyed by the connected printer's address as well as @p file_key: a file of
/// the same name on another printer is a different file, and a copy of it can
/// match the new one's size.
std::string preview_cache_file_name(const char* prefix, const std::string& file_key);

/// Track active owners of a gcode_temp preview file so one owner closing or
/// discarding does not unlink a copy another owner still holds open.
void preview_cache_retain(const std::string& path);
void preview_cache_release(const std::string& path);
[[nodiscard]] bool preview_cache_in_use(const std::string& path);

/// Remove @p path from disk only when no active owner retains it.
/// Returns true if std::remove() succeeded.
bool preview_cache_try_remove(const std::string& path);

/// A download must leave at least this much of the disk free: a card filled by
/// a preview copy stops Klipper and Moonraker writing their own files.
inline constexpr std::uint64_t kPreviewFreeReserveBytes = 256ull * 1024 * 1024;

/// Whether a copy of @p file_bytes fits beside the reserve, with
/// @p available_bytes free on the cache disk (nullopt: unknown, allowed).
[[nodiscard]] constexpr bool preview_fits_disk(std::uint64_t file_bytes,
                                               std::optional<std::uint64_t> available_bytes) {
    return !available_bytes || *available_bytes >= file_bytes + kPreviewFreeReserveBytes;
}

/// Move-only RAII lease on a cached preview file path.
/// Releases its refcount on reset/destruction without unlinking; call
/// release_and_try_remove() to unlink once no other owner retains the path.
class PreviewCacheLease {
  public:
    PreviewCacheLease() = default;
    explicit PreviewCacheLease(std::string path);
    ~PreviewCacheLease();

    PreviewCacheLease(PreviewCacheLease&& other) noexcept;
    PreviewCacheLease& operator=(PreviewCacheLease&& other) noexcept;
    PreviewCacheLease(const PreviewCacheLease&) = delete;
    PreviewCacheLease& operator=(const PreviewCacheLease&) = delete;

    [[nodiscard]] const std::string& path() const {
        return path_;
    }
    [[nodiscard]] bool empty() const {
        return path_.empty();
    }

    void reset(std::string new_path = {});
    bool release_and_try_remove();

  private:
    std::string path_;
};

} // namespace helix::gcode
