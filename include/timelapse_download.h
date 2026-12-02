// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

/// Local copies of timelapse videos a screen downloads from a Moonraker on
/// another host before playing them: what each copy is called, whether a
/// download may start, and which copies are kept.
///
/// Every name here comes from the server's file listing, so none of it is
/// trusted to form a local path: local_download_name() is the only way a
/// server name reaches the filesystem.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace helix::timelapse {

/// Copies kept in the download directory; older ones are deleted.
inline constexpr size_t kKeptDownloads = 3;

/// Space left free beside a download, so a copy never fills the disk to the
/// last byte.
inline constexpr uint64_t kDownloadHeadroomBytes = 16ULL * 1024 * 1024;

/// The local file name for @p server_name, a video on the printer @p printer
/// ("host:port"). A single path element, never "." or "..", with no separator,
/// control byte or leading dot: a hash of printer and name, then the name's
/// last element reduced to letters, digits, '-', '_' and '.', at most 96 bytes
/// from its end so the extension stays. Two printers' or two folders' videos of
/// one name get different copies.
[[nodiscard]] std::string local_download_name(std::string_view printer,
                                              std::string_view server_name);

/// Why a download is not started.
enum class DownloadRefusal {
    None,     ///< Start it.
    NeedsTls, ///< An https server and an HTTP client built without TLS.
    NoSpace,  ///< The listed size and the headroom do not fit in the free space.
};

struct DownloadCheck {
    uint64_t listed_size = 0;           ///< From the file listing; 0 when unknown.
    std::optional<uint64_t> free_bytes; ///< At the destination; nullopt when unknown.
    bool needs_platform_tls = false;    ///< helix::needs_platform_tls() of the URL.
};

/// An unknown size or unknown free space never refuses: the transfer itself
/// fails cleanly when the disk fills.
[[nodiscard]] DownloadRefusal check_download(const DownloadCheck& check);

/// How far a download of @p size bytes is after @p received: the percent,
/// 0 to 100, or with an unknown size (0) the whole MiB received. The math is
/// 64-bit, so a 32-bit size_t never wraps it.
[[nodiscard]] int64_t download_progress_step(uint64_t received, uint64_t size);

/// A copy already on disk is played again instead of downloaded when its size
/// is the listing's. A listing without a size never matches.
[[nodiscard]] bool reuse_local_copy(std::optional<uint64_t> on_disk_size, uint64_t listed_size);

struct LocalCopy {
    std::string name;         ///< File name in the download directory.
    int64_t last_used_ns = 0; ///< Its modification time: downloaded or last played.
};

/// The names to delete so that only the @p keep most recently used copies
/// remain. A partial copy (ITransfersAPI::kPartialSuffix) is always deleted: no download is
/// running when this is asked. Ties keep the name that sorts last.
[[nodiscard]] std::vector<std::string> downloads_to_evict(std::vector<LocalCopy> copies,
                                                          size_t keep);

/// Applies downloads_to_evict() to the regular files in @p dir. Call it only
/// while no download into @p dir runs. Returns the number of files deleted.
size_t prune_downloads(const std::string& dir, size_t keep = kKeptDownloads);

/// Marks the copy at @p path as used now, so pruning keeps it longest.
void mark_used(const std::string& path);

} // namespace helix::timelapse
