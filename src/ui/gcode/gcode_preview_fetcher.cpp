// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "gcode_preview_fetcher.h"

#include "app_globals.h"
#include "config.h"
#include "core/file_io.h"
#include "core/gcode_filename.h"
#include "core/update_queue.h"
#include "firmware_3mf_extract.h"
#include "gcode_preview_cache.h"
#include "gcode_preview_gate.h"
#include "gcode_preview_setup.h"
#include "helix_fs.h"
#include "i_moonraker_api.h"
#include "memory_utils.h"
#include "utils/network_validation.h"

#include <spdlog/spdlog.h>

#include <cstdio>
#include <vector>

namespace tio = helix::text_io;
using helix::gcode::resolve_gcode_filename;

namespace helix::ui {

struct GcodePreviewFetcher::SharedWaiter {
    GcodePreviewFetcher* owner = nullptr;
    LifetimeToken owner_token;
    RequestPtr req;
};

std::map<std::string, std::vector<GcodePreviewFetcher::SharedWaiter>>&
GcodePreviewFetcher::shared_in_flight() {
    static std::map<std::string, std::vector<SharedWaiter>> map;
    return map;
}

bool GcodePreviewFetcher::is_downloading(const std::string& local_path) const {
    return shared_in_flight().count(local_path) != 0;
}

void GcodePreviewFetcher::fetch(const std::string& filename, ReadyCb on_ready,
                                UnavailableCb on_unavailable) {
    auto req = std::make_shared<Request>();
    req->generation = ++generation_;
    req->filename = filename;
    req->on_ready = [this, on_ready = std::move(on_ready)](const std::string& path, Source) {
        owned_lease_.reset(path);
        if (on_ready) {
            on_ready(path);
        }
    };
    req->on_unavailable = std::move(on_unavailable);

    // Thumbnail Only or /display/gcode_3d_enabled=false skips all downloading.
    if (!preview_fetch_enabled()) {
        spdlog::info("[{}] G-code preview disabled - skipping G-code load", log_tag_);
        give_up(req, Unavailable::Disabled);
        return;
    }

    // Persistent cache directory (not /tmp, which may be RAM-backed on embedded)
    std::string cache_dir = get_helix_cache_dir("gcode_temp");
    if (cache_dir.empty()) {
        spdlog::warn("[{}] No writable cache directory - skipping G-code preview", log_tag_);
        give_up(req, Unavailable::NoCacheDir);
        return;
    }
    req->temp_path =
        cache_dir + "/" +
        helix::gcode::preview_cache_file_name(helix::gcode::kPreviewCachePrefix, filename);

    // The file is already coming down (from this or another fetcher): join it.
    // Checked BEFORE metadata/cache lookup so partial bytes are never read.
    auto& inflight = shared_in_flight();
    if (auto it = inflight.find(req->temp_path); it != inflight.end()) {
        spdlog::debug("[{}] Joining the running download of '{}'", log_tag_, filename);
        it->second.push_back(SharedWaiter{this, lifetime_.token(), req});
        return;
    }

    if (helix::gcode::is_3mf(filename)) {
        list_firmware_extract(req);
        return;
    }
    // Metadata gives the size, which decides whether to download at all. This
    // prevents OOM on memory-constrained devices like AD5M.
    // A staged plate has its own metadata; the archive it maps back to has none
    // for G-code.
    lookup_metadata(req,
                    helix::gcode::rewritten_archive_plate(filename) > 0
                        ? filename
                        : resolve_gcode_filename(filename),
                    "gcodes", filename);
}

void GcodePreviewFetcher::discard_file() {
    if (owned_lease_.empty()) {
        return;
    }
    const std::string path = owned_lease_.path();
    if (owned_lease_.release_and_try_remove()) {
        spdlog::debug("[{}] Cleaned up temp G-code file: {}", log_tag_, path);
    } else if (helix::gcode::preview_cache_in_use(path)) {
        spdlog::debug("[{}] Kept temp G-code file (still retained by another view): {}", log_tag_,
                      path);
    } else {
        spdlog::trace("[{}] Temp G-code file already removed: {}", log_tag_, path);
    }
}

// Every callback below fires on a background thread (get_file_metadata and
// list_files on libhv's WS event loop, download_file_to_path on
// HttpExecutor::slow()). Each marshals to the main thread through the token
// before touching the fetcher or calling the owner.

// A .3mf is a zip archive the viewer cannot read; its G-code is only on show
// when the firmware extracted the printing plate into a root of its own
// (firmware_3mf::extract_root()). Without that copy there is nothing to render,
// and the archive itself is never downloaded.
void GcodePreviewFetcher::list_firmware_extract(const RequestPtr& req) {
    auto token = lifetime_.token();
    const std::string root = firmware_3mf::extract_root();
    api_->files().list_files(
        root, "", false,
        [this, token, req, root](const std::vector<FileInfo>& files) {
            token.defer("GcodePreviewFetcher::firmware_3mf_extract_list_ok", [this, req, files,
                                                                              root]() {
                if (stale(req)) {
                    return;
                }
                spdlog::debug("[{}] {} returned {} entries for the firmware .3mf extract lookup",
                              log_tag_, root, files.size());

                // A multi-plate .3mf can leave several plate-numbered extracts
                // there, and Moonraker exposes no plate index for the
                // active print. The active plate's shadow is (re)written at print
                // start, so the newest-modified match is the best proxy for "the
                // plate currently printing".
                const FileInfo* best = nullptr;
                for (const auto& file : files) {
                    if (!firmware_3mf::is_extract(file.path, req->filename)) {
                        continue;
                    }
                    if (best == nullptr || file.modified > best->modified) {
                        best = &file;
                    }
                }

                if (best != nullptr) {
                    spdlog::debug("[{}] Selected the firmware's .3mf extract (newest of matches): "
                                  "{}/{} ({} bytes, modified {})",
                                  log_tag_, root, best->path, best->size, best->modified);
                    stream_if_safe(req, root, best->path, best->size);
                    return;
                }

                spdlog::info("[{}] No extracted G-code for '{}' in {} - keeping the thumbnail",
                             log_tag_, req->filename, root);
                give_up(req, Unavailable::NoGcode);
            });
        },
        [this, token, req, root](const MoonrakerError& err) {
            token.defer("GcodePreviewFetcher::firmware_3mf_extract_list_err",
                        [this, req, err, root]() {
                            if (stale(req)) {
                                return;
                            }
                            spdlog::info("[{}] Cannot list {} for '{}': {} - keeping the thumbnail",
                                         log_tag_, root, req->filename, err.message);
                            give_up(req, Unavailable::NoGcode);
                        });
        });
}

void GcodePreviewFetcher::lookup_metadata(const RequestPtr& req, const std::string& metadata_target,
                                          const std::string& root,
                                          const std::string& download_target) {
    auto token = lifetime_.token();
    api_->files().get_file_metadata(
        metadata_target,
        [this, token, req, root, download_target](const FileMetadata& metadata) {
            token.defer("GcodePreviewFetcher::metadata_ok",
                        [this, req, root, download_target, size = metadata.size]() {
                            if (stale(req)) {
                                return;
                            }
                            stream_if_safe(req, root, download_target, size);
                        });
        },
        [this, token, req](const MoonrakerError& err) {
            token.defer("GcodePreviewFetcher::metadata_err", [this, req, err]() {
                if (stale(req)) {
                    return;
                }
                // Metadata only decides whether we need to DOWNLOAD the file. If
                // the owner already renders it, or a cached copy exists (size
                // unknown, so any non-empty copy is trusted), a metadata miss must
                // not blank the preview. Reachable on a flaky link or while
                // Moonraker is rescanning, and the error is silent (no toast), so
                // giving up here would leave a blank preview for the rest of the
                // print.
                if (rendered_probe_ && rendered_probe_()) {
                    spdlog::debug("[{}] G-code metadata unavailable for '{}': {} - keeping "
                                  "already-loaded render",
                                  log_tag_, req->filename, err.message);
                    return;
                }
                const size_t cached_size =
                    static_cast<size_t>(tio::file_size(req->temp_path).value_or(0));
                if (preview_cache_is_current(cached_size, 0)) {
                    switch (preview_gate(cached_size, log_tag_.c_str())) {
                    case PreviewGate::Build:
                        spdlog::info("[{}] G-code metadata unavailable for '{}': {} - using "
                                     "cached copy ({} bytes)",
                                     log_tag_, req->filename, err.message, cached_size);
                        hand_over(req, req->temp_path, Source::Cache);
                        return;
                    case PreviewGate::TooExpensive:
                        // Affordable again once the print ends: keep the copy.
                        give_up(req, Unavailable::TooExpensive);
                        return;
                    case PreviewGate::TooLarge:
                        // It will never fit: remove when no other view retains it.
                        helix::gcode::preview_cache_try_remove(req->temp_path);
                        break;
                    }
                }
                spdlog::debug(
                    "[{}] Failed to get G-code metadata for '{}': {} - skipping 3D render",
                    log_tag_, req->filename, err.message);
                give_up(req, Unavailable::MetadataFailed);
            });
        },
        true // silent - don't trigger RPC_ERROR event/toast
    );
}

void GcodePreviewFetcher::stream_if_safe(const RequestPtr& req, const std::string& root,
                                         const std::string& download_target, uint64_t size) {
    switch (preview_gate(size, log_tag_.c_str())) {
    case PreviewGate::TooLarge:
        give_up(req, Unavailable::TooLarge);
        return;
    case PreviewGate::TooExpensive:
        give_up(req, Unavailable::TooExpensive);
        return;
    case PreviewGate::Build:
        break;
    }

    ensure_local(req, root, download_target, size);
}

void GcodePreviewFetcher::ensure_local(const std::string& root, const std::string& remote_path,
                                       const std::string& local_path, uint64_t expected_bytes,
                                       LocalReadyCb on_ready, UnavailableCb on_unavailable) {
    auto req = std::make_shared<Request>();
    req->generation = generation_;
    req->filename = remote_path;
    req->temp_path = local_path;
    req->on_ready = std::move(on_ready);
    req->on_unavailable = std::move(on_unavailable);
    ensure_local(req, root, remote_path, expected_bytes);
}

void GcodePreviewFetcher::ensure_local(const RequestPtr& req, const std::string& root,
                                       const std::string& remote_path, uint64_t expected_bytes) {
    // A transfer is already running (from any fetcher): join it. Checked BEFORE
    // the disk probe, as the file is partially written and a non-empty copy must
    // not be mistaken for a complete one.
    auto& inflight = shared_in_flight();
    if (auto it = inflight.find(req->temp_path); it != inflight.end()) {
        it->second.push_back(SharedWaiter{this, lifetime_.token(), req});
        return;
    }

    // The cache is keyed by file name alone; the size says whether the copy is
    // still the file on the server. A mismatch means it was re-sliced onto the
    // same path or a transfer was cut short, and scanning or rendering those
    // bytes would show the wrong print.
    const size_t on_disk = static_cast<size_t>(tio::file_size(req->temp_path).value_or(0));
    if (on_disk > 0) {
        if (preview_cache_is_current(on_disk, expected_bytes)) {
            spdlog::info("[{}] Using cached G-code file ({} bytes): {}", log_tag_, on_disk,
                         req->temp_path);
            hand_over(req, req->temp_path, Source::Cache);
            return;
        }
        spdlog::warn("[{}] Cached G-code size mismatch (disk={}, expected={}) - re-downloading",
                     log_tag_, on_disk, expected_bytes);
        std::remove(req->temp_path.c_str());
    }

    // Nothing to join or reuse, and this transport cannot make a copy.
    if (api_ && !api_->transfers().supports_local_copies()) {
        give_up(req, Unavailable::NoLocalCopies);
        return;
    }

    const auto free_bytes =
        helix::fs::space_available(std::string(helix::fs::parent_path(req->temp_path)));
    if (!helix::fs::download_fits(expected_bytes, free_bytes)) {
        spdlog::warn("[{}] NoSpace: not copying '{}' ({} bytes) for a preview, {} bytes free on "
                     "the cache disk",
                     log_tag_, req->filename, expected_bytes, free_bytes.value_or(0));
        give_up(req, Unavailable::NoSpace);
        return;
    }
    inflight[req->temp_path].push_back(SharedWaiter{this, lifetime_.token(), req});

    if (!owned_lease_.empty() && owned_lease_.path() != req->temp_path) {
        owned_lease_.release_and_try_remove();
    }

    // Dispatch on the main thread without tying the transfer to the initiating
    // fetcher's lifetime: another fetcher may have joined the same temp_path and
    // still need the completion even if the initiator was destroyed meanwhile.
    const std::string temp_path = req->temp_path;
    const std::string log_tag = log_tag_;
    api_->transfers().download_file_to_path(
        root, remote_path, temp_path,
        [temp_path, log_tag](const std::string& path) {
            helix::ui::queue_update(
                "GcodePreviewFetcher::download_ok", [temp_path, log_tag, path]() {
                    bool delivered = false;
                    for (const auto& waiter : take_waiters(temp_path)) {
                        if (waiter.owner_token.expired() || waiter.owner->stale(waiter.req)) {
                            continue;
                        }
                        if (!delivered) {
                            spdlog::debug("[{}] Streamed G-code to disk: {}", log_tag, path);
                        }
                        delivered = true;
                        waiter.owner->hand_over(waiter.req, path, Source::Download);
                    }
                    // Nobody wants the copy, no active lease holds it, and no newer
                    // transfer is running for it.
                    if (!delivered && shared_in_flight().count(path) == 0) {
                        helix::gcode::preview_cache_try_remove(path);
                    }
                });
        },
        [temp_path, log_tag](const MoonrakerError& err) {
            helix::ui::queue_update(
                "GcodePreviewFetcher::download_err", [temp_path, log_tag, err]() {
                    for (const auto& waiter : take_waiters(temp_path)) {
                        if (waiter.owner_token.expired() || waiter.owner->stale(waiter.req)) {
                            continue;
                        }
                        spdlog::warn("[{}] Failed to stream G-code '{}': {}", log_tag,
                                     waiter.req->filename, err.message);
                        waiter.owner->give_up(waiter.req, Unavailable::DownloadFailed);
                    }
                });
        });
}

std::vector<GcodePreviewFetcher::SharedWaiter>
GcodePreviewFetcher::take_waiters(const std::string& temp_path) {
    std::vector<SharedWaiter> waiters;
    auto& inflight = shared_in_flight();
    if (auto it = inflight.find(temp_path); it != inflight.end()) {
        waiters = std::move(it->second);
        inflight.erase(it);
    }
    return waiters;
}

void GcodePreviewFetcher::hand_over(const RequestPtr& req, const std::string& path, Source source) {
    if (req->on_ready) {
        req->on_ready(path, source);
    }
}

void GcodePreviewFetcher::give_up(const RequestPtr& req, Unavailable why) {
    if (req->on_unavailable) {
        req->on_unavailable(why);
    }
}

} // namespace helix::ui
