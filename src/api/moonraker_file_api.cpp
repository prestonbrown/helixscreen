// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "moonraker_file_api.h"

#include "core/error_reporting.h"
#include "core/gcode_filename.h"
#include "core/text_io.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_api_internal.h"
#include "spdlog/spdlog.h"
#include "three_mf_conversions.h"
#include "try_reserve.h"

using namespace moonraker_internal;

// ============================================================================
// Root List Parsing (pure — unit-tested against real K1/K2 payloads)
// ============================================================================

namespace helix {

std::vector<FileRoot> parse_file_roots(const json& response) {
    std::vector<FileRoot> roots;

    const json* list = nullptr;
    if (response.is_array()) {
        list = &response;
    } else {
        list = helix::json_util::find_array(response, "result");
    }
    if (!list)
        return roots;

    helix::json_util::for_each_element(*list, [&roots](const json& entry) {
        if (!entry.is_object())
            return;
        FileRoot r;
        r.name = helix::json_util::read_field<std::string>(entry, "name").value_or(r.name);
        r.path = helix::json_util::read_field<std::string>(entry, "path").value_or(r.path);
        r.permissions =
            helix::json_util::read_field<std::string>(entry, "permissions").value_or(r.permissions);
        // A root with no name cannot be asked for, and one with no path cannot be
        // compared against a config path. Either way it tells us nothing.
        if (r.name.empty() || r.path.empty())
            return;
        roots.push_back(std::move(r));
    });
    return roots;
}

} // namespace helix

// ============================================================================
// MoonrakerFileAPI Implementation
// ============================================================================

MoonrakerFileAPI::MoonrakerFileAPI(helix::IMoonrakerClient& client) : client_(client) {}

// ============================================================================
// File Management Operations
// ============================================================================

void MoonrakerFileAPI::get_file_roots(FileRootsCallback on_success, ErrorCallback on_error) {
    client_.send_jsonrpc(
        "server.files.roots", helix::json_util::ObjectBuilder().build(),
        [on_success](const json& response) {
            // parse_file_roots() never throws — an unexpected shape yields an empty
            // list, which callers already have to handle (older forks omit the call).
            on_success(helix::parse_file_roots(response));
        },
        on_error);
}

void MoonrakerFileAPI::list_files(const std::string& root, const std::string& path, bool recursive,
                                  FileListCallback on_success, ErrorCallback on_error) {
    // Validate root parameter
    if (reject_invalid_file_root(root, "list_files", on_error))
        return;

    // Validate path if provided
    if (!path.empty() && reject_invalid_path(path, "list_files", on_error))
        return;

    helix::json_util::ObjectBuilder params_builder;
    params_builder.add("root", root);

    if (!path.empty()) {
        params_builder.add("path", path);
    }

    if (recursive) {
        params_builder.add("extended", true);
    }
    const json params = params_builder.build();

    spdlog::debug("[FileAPI] Listing files in {}/{}", root, path);

    client_.send_jsonrpc(
        "server.files.list", params,
        [this, on_success, on_error](const json& response) {
            std::optional<std::vector<FileInfo>> files = parse_file_list(response);
            if (!files) {
                moonraker_internal::report_error(on_error, MoonrakerErrorType::UNKNOWN,
                                                 "list_files", "not enough memory for the listing");
                return;
            }
            spdlog::trace("[FileAPI] Found {} files", files->size());
            on_success(*files);
        },
        on_error);
}

void MoonrakerFileAPI::get_directory(const std::string& root, const std::string& path,
                                     FileListCallback on_success, ErrorCallback on_error) {
    // Validate root
    if (reject_invalid_file_root(root, "get_directory", on_error))
        return;

    // Validate path if provided
    if (!path.empty() && reject_invalid_path(path, "get_directory", on_error))
        return;

    // Build the full path for the request
    std::string full_path = root;
    if (!path.empty()) {
        full_path += "/" + path;
    }

    const json params = helix::json_util::ObjectBuilder().add("path", full_path).build();

    spdlog::debug("[FileAPI] Sending server.files.get_directory for path='{}'", full_path);

    client_.send_jsonrpc(
        "server.files.get_directory", params,
        [this, full_path, on_success, on_error](const json& response) {
            std::optional<std::vector<FileInfo>> files = parse_file_list(response);
            if (!files) {
                moonraker_internal::report_error(on_error, MoonrakerErrorType::UNKNOWN,
                                                 "get_directory",
                                                 "not enough memory for the listing");
                return;
            }
            spdlog::debug("[FileAPI] get_directory response for '{}': {} items", full_path,
                          files->size());
            on_success(*files);
        },
        [full_path, on_error](const MoonrakerError& error) {
            if (moonraker_directory_missing(error)) {
                spdlog::debug("[FileAPI] get_directory: '{}' does not exist", full_path);
            } else {
                spdlog::error("[FileAPI] get_directory FAILED for '{}': {} ({})", full_path,
                              error.message, error.get_type_string());
            }
            if (on_error) {
                on_error(error);
            }
        });
}

void MoonrakerFileAPI::get_file_metadata(const std::string& filename,
                                         FileMetadataCallback on_success, ErrorCallback on_error,
                                         bool silent) {
    // Validate filename path
    if (reject_invalid_path(filename, "get_file_metadata", on_error, silent))
        return;

    const json params = helix::json_util::ObjectBuilder().add("filename", filename).build();

    spdlog::trace("[FileAPI] Getting metadata for file: {}", filename);

    client_.send_jsonrpc(
        "server.files.metadata", params,
        [this, on_success, on_error](const json& response) {
            FileMetadata metadata = parse_file_metadata(response);
            on_success(metadata);
        },
        on_error,
        0,     // timeout_ms: use default
        silent // silent: suppress RPC_ERROR events
    );
}

/// How long after a metascan completes (any outcome that reached Moonraker)
/// before the same file may be scanned again. Long enough that a file
/// Moonraker's parser keeps failing is not rescanned on every panel visit,
/// short enough that a Moonraker upgrade or re-slice recovers within a
/// session.
static constexpr auto kMetascanRescanCooldown = std::chrono::minutes(10);

void MoonrakerFileAPI::prune_expired_metascan_cooldown_locked(
    std::chrono::steady_clock::time_point now) {
    for (auto it = metascan_cooldown_until_.begin(); it != metascan_cooldown_until_.end();) {
        it = (it->second <= now) ? metascan_cooldown_until_.erase(it) : std::next(it);
    }
}

void MoonrakerFileAPI::get_archive_conversions(ArchiveConversionsCallback on_success,
                                               ErrorCallback on_error) {
    client_.send_jsonrpc(
        "server.helix.3mf_conversions", helix::json_util::ObjectBuilder().build(),
        [on_success](const json& response) {
            const auto* it = helix::json_util::find_member(response, "result");
            const auto conversions =
                helix::three_mf::parse_conversions(it != nullptr ? *it : json::object());
            if (on_success) {
                on_success(conversions);
            }
        },
        on_error,
        0,     // timeout_ms: use default
        true); // silent: a printer without the converter answers an error
}

void MoonrakerFileAPI::set_metascan_clock(MetascanClock clock) {
    std::lock_guard<std::mutex> lock(metascan_gate_mutex_);
    metascan_clock_ = clock;
}

std::chrono::steady_clock::time_point MoonrakerFileAPI::metascan_now_locked() const {
    return metascan_clock_ ? metascan_clock_() : std::chrono::steady_clock::now();
}

void MoonrakerFileAPI::metascan_file(const std::string& filename, FileMetadataCallback on_success,
                                     ErrorCallback on_error, bool silent) {
    // Validate filename path
    if (reject_invalid_path(filename, "metascan_file", on_error, silent))
        return;

    // One scan per file at a time; see metascan_gate_mutex_ in the header for
    // why duplicates must not reach Moonraker.
    const std::string& key = filename;
    bool suppressed = false;
    {
        std::lock_guard<std::mutex> lock(metascan_gate_mutex_);
        const auto now = metascan_now_locked();
        prune_expired_metascan_cooldown_locked(now);
        if (metascan_in_flight_.count(key) != 0) {
            spdlog::debug("[FileAPI] Metascan already in flight for {}, dropping duplicate",
                          filename);
            suppressed = true;
        } else if (auto it = metascan_cooldown_until_.find(key);
                   it != metascan_cooldown_until_.end() && now < it->second) {
            spdlog::debug("[FileAPI] Metascan for {} inside completion cooldown, skipping",
                          filename);
            suppressed = true;
        } else {
            metascan_in_flight_.insert(key);
        }
    }
    if (suppressed) {
        // Answer locally so the caller's error path still runs (the panel's
        // gcode-extraction fallback), rather than leaving its card waiting on
        // a callback that will never come.
        if (on_error) {
            on_error(MoonrakerError::not_ready(
                "server.files.metascan",
                "scan for this file already in flight or inside rescan cooldown"));
        }
        return;
    }

    // In-flight release, shared by every terminal path. The cooldown arm is
    // separate: a CONNECTION_LOST error means the request never reached
    // Moonraker (link down, queue full, send refused), and rescanning when
    // the link returns is exactly what should happen.
    auto clear_in_flight = [this, key]() {
        std::lock_guard<std::mutex> lock(metascan_gate_mutex_);
        metascan_in_flight_.erase(key);
    };
    auto finish = [this, key]() {
        std::lock_guard<std::mutex> lock(metascan_gate_mutex_);
        metascan_in_flight_.erase(key);
        metascan_cooldown_until_[key] = metascan_now_locked() + kMetascanRescanCooldown;
    };

    const json params = helix::json_util::ObjectBuilder().add("filename", filename).build();

    spdlog::debug("[FileAPI] Triggering metascan for file: {}", filename);

    const helix::RequestId id = client_.send_jsonrpc(
        "server.files.metascan", params,
        [this, on_success, filename, finish](const json& response) {
            finish();
            FileMetadata metadata = parse_file_metadata(response);
            spdlog::debug("[FileAPI] Metascan successful for: {}", filename);
            on_success(metadata);
        },
        [on_error, finish, clear_in_flight](const MoonrakerError& error) {
            if (error.type == MoonrakerErrorType::CONNECTION_LOST) {
                clear_in_flight();
            } else {
                finish();
            }
            on_error(error);
        },
        0,     // timeout_ms: use default
        silent // silent: suppress RPC_ERROR events (default true)
    );
    if (id == helix::kInvalidRequestId) {
        // The tracker's duplicate-id registration branch returns invalid
        // without invoking any callback; every other invalid return has
        // already delivered a CONNECTION_LOST error (and cleared above).
        // Either way nothing reached the wire, so release without cooldown.
        clear_in_flight();
    }
}

void MoonrakerFileAPI::delete_file(const std::string& filename, SuccessCallback on_success,
                                   ErrorCallback on_error) {
    // Validate filename path
    if (reject_invalid_path(filename, "delete_file", on_error))
        return;
    if (reject_supervised_config_write(on_error, "delete_file", "", filename))
        return;

    const json params = helix::json_util::ObjectBuilder().add("path", filename).build();

    spdlog::info("[FileAPI] Deleting file: {}", filename);

    client_.send_jsonrpc(
        "server.files.delete_file", params,
        [on_success](json) {
            spdlog::info("[FileAPI] File deleted successfully");
            on_success();
        },
        on_error);
}

void MoonrakerFileAPI::move_file(const std::string& source, const std::string& dest,
                                 SuccessCallback on_success, ErrorCallback on_error) {
    // Validate source path
    if (reject_invalid_path(source, "move_file", on_error))
        return;

    // Validate destination path
    if (reject_invalid_path(dest, "move_file", on_error))
        return;
    if (reject_supervised_config_write(on_error, "move_file", "", source) ||
        reject_supervised_config_write(on_error, "move_file", "", dest))
        return;

    spdlog::info("[FileAPI] Moving file from {} to {}", source, dest);

    const json params =
        helix::json_util::ObjectBuilder().add("source", source).add("dest", dest).build();

    client_.send_jsonrpc(
        "server.files.move", params,
        [on_success](json) {
            spdlog::info("[FileAPI] File moved successfully");
            on_success();
        },
        on_error);
}

void MoonrakerFileAPI::copy_file(const std::string& source, const std::string& dest,
                                 SuccessCallback on_success, ErrorCallback on_error) {
    // Validate source path
    if (reject_invalid_path(source, "copy_file", on_error))
        return;

    // Validate destination path
    if (reject_invalid_path(dest, "copy_file", on_error))
        return;
    if (reject_supervised_config_write(on_error, "copy_file", "", dest))
        return;

    spdlog::info("[FileAPI] Copying file from {} to {}", source, dest);

    const json params =
        helix::json_util::ObjectBuilder().add("source", source).add("dest", dest).build();

    client_.send_jsonrpc(
        "server.files.copy", params,
        [on_success](json) {
            spdlog::info("[FileAPI] File copied successfully");
            on_success();
        },
        on_error);
}

void MoonrakerFileAPI::create_directory(const std::string& path, SuccessCallback on_success,
                                        ErrorCallback on_error) {
    // Validate path
    if (reject_invalid_path(path, "create_directory", on_error))
        return;
    if (reject_supervised_config_write(on_error, "create_directory", "", path))
        return;

    spdlog::info("[FileAPI] Creating directory: {}", path);

    const json params = helix::json_util::ObjectBuilder().add("path", path).build();

    client_.send_jsonrpc(
        "server.files.post_directory", params,
        [on_success](json) {
            spdlog::info("[FileAPI] Directory created successfully");
            on_success();
        },
        on_error);
}

void MoonrakerFileAPI::delete_directory(const std::string& path, bool force,
                                        SuccessCallback on_success, ErrorCallback on_error) {
    // Validate path
    if (reject_invalid_path(path, "delete_directory", on_error))
        return;
    if (reject_supervised_config_write(on_error, "delete_directory", "", path))
        return;

    spdlog::info("[FileAPI] Deleting directory: {} (force: {})", path, force);

    const json params =
        helix::json_util::ObjectBuilder().add("path", path).add("force", force).build();

    client_.send_jsonrpc(
        "server.files.delete_directory", params,
        [on_success](json) {
            spdlog::info("[FileAPI] Directory deleted successfully");
            on_success();
        },
        on_error);
}

// ============================================================================
// File List/Metadata Parsing
// ============================================================================

std::optional<std::vector<FileInfo>> MoonrakerFileAPI::parse_file_list(const json& response) {
    std::vector<FileInfo> files;

    const json* reply = helix::json_util::find_member(response, "result");
    if (!reply) {
        return files;
    }

    const json& result = *reply;

    size_t entries = 0;
    if (result.is_array()) {
        entries = result.size();
    } else if (result.is_object()) {
        for (const char* key : {"dirs", "files"}) {
            if (const json* list = helix::json_util::find_array(result, key)) {
                entries += list->size();
            }
        }
    }
    if (!helix::try_reserve(files, entries)) {
        spdlog::error("[FileAPI] No memory for a {}-entry file listing", entries);
        return std::nullopt;
    }

    // Every field is read type-safely, as in parse_file_metadata below (Moonraker
    // returns null for missing metadata, and some forks send numbers as JSON
    // strings, prestonbrown/helixscreen#1713). Type-checking each field
    // matters more here than there: this loop builds the whole file browser, so a
    // single wrong-typed entry from a Moonraker fork would otherwise throw and
    // abort the entire listing rather than degrading that one row.
    auto get_string = [](const json& obj, const char* key) -> std::string {
        return helix::json_util::safe_string(obj, key);
    };

    // Moonraker returns a flat array of file/directory objects in "result"
    // Each object has: path, modified, size, permissions
    // Directories are NOT returned by server.files.list - only by server.files.get_directory
    if (result.is_array()) {
        helix::json_util::for_each_element(result, [&](const json& item) {
            if (!item.is_object()) {
                return; // a scalar in the array is not a file entry
            }
            FileInfo info;
            info.path = get_string(item, "path");
            if (!info.path.empty()) {
                // filename is the last component of the path
                info.filename = helix::gcode::get_filename_basename(info.path);
            } else {
                info.filename = get_string(item, "filename");
            }
            info.size = helix::json_util::safe_uint64(item, "size");
            info.modified = helix::json_util::safe_double(item, "modified");
            info.permissions = get_string(item, "permissions");
            info.is_dir = false; // server.files.list only returns files
            files.push_back(info);
        });
        return files;
    }

    // Legacy format: result is an object with "dirs" and "files" arrays
    // (may be used by server.files.get_directory or older Moonraker versions)
    if (const json* dirs = helix::json_util::find_array(result, "dirs")) {
        helix::json_util::for_each_element(*dirs, [&](const json& dir) {
            if (!dir.is_object()) {
                return;
            }
            FileInfo info;
            const std::string dirname = get_string(dir, "dirname");
            if (!dirname.empty()) {
                // FlashForge's Moonraker fork returns a root-relative path here
                // ("Feinkost/Gridfinity") where stock Moonraker returns a leaf;
                // normalize so the path navigator doesn't double the parent
                // segment ("Feinkost/Feinkost/Gridfinity", bundle TJVQDCZ6).
                info.filename = moonraker_path_leaf(dirname);
                info.is_dir = true;
            }
            info.modified = helix::json_util::safe_double(dir, "modified");
            info.permissions = get_string(dir, "permissions");
            files.push_back(info);
        });
    }

    if (const json* file_list = helix::json_util::find_array(result, "files")) {
        helix::json_util::for_each_element(*file_list, [&](const json& file) {
            if (!file.is_object()) {
                return;
            }
            FileInfo info;
            // See dirs branch above: FlashForge prefixes the folder path onto
            // this field; normalize to the leaf so the per-file path the panel
            // builds (current_path + "/" + filename) doesn't double.
            info.filename = moonraker_path_leaf(get_string(file, "filename"));
            info.path = get_string(file, "path");
            info.size = helix::json_util::safe_uint64(file, "size");
            info.modified = helix::json_util::safe_double(file, "modified");
            info.permissions = get_string(file, "permissions");
            info.is_dir = false;
            files.push_back(info);
        });
    }

    return files;
}

FileMetadata MoonrakerFileAPI::parse_file_metadata(const json& response) {
    FileMetadata metadata;

    const json* reply = helix::json_util::find_member(response, "result");
    if (!reply) {
        return metadata;
    }

    const json& result = *reply;

    // Helper lambdas to safely extract values (Moonraker returns null for missing metadata)
    auto get_string = [&result](const char* key) -> std::string {
        return helix::json_util::safe_string(result, key);
    };

    // Numbers go through json_util, which also coerces the JSON strings ("0.2")
    // some Moonraker forks send (prestonbrown/helixscreen#1713).

    // Basic file info
    metadata.filename = get_string("filename");
    metadata.size = helix::json_util::safe_uint64(result, "size");
    metadata.modified = helix::json_util::safe_double(result, "modified");

    // Slicer info
    metadata.slicer = get_string("slicer");
    metadata.slicer_version = get_string("slicer_version");

    // Print info
    metadata.print_start_time = helix::json_util::safe_double(result, "print_start_time");
    metadata.job_id = get_string("job_id");
    metadata.layer_count = moonraker_internal::json_count_or_zero(result, "layer_count");
    metadata.object_height = helix::json_util::safe_double(result, "object_height");
    metadata.estimated_time = helix::json_util::safe_double(result, "estimated_time");

    // Filament info
    metadata.filament_total = helix::json_util::safe_double(result, "filament_total");
    // A Cura file's weight total sums its spool weights, so it stays unset and the
    // weight comes from the length at the material's density.
    if (helix::weights_are_filament_used(result)) {
        metadata.filament_weight_total =
            helix::json_util::safe_double(result, "filament_weight_total");
    }

    // Per-tool filament weights / usage. Multi-format parser handles slicer
    // variance. Empty result means "unknown" — caller must NOT treat as all-zero.
    metadata.filament_weights = moonraker_internal::parse_filament_weights(result);
    if (!metadata.filament_weights.empty()) {
        spdlog::trace("[FileAPI] Parsed {} per-tool filament weights",
                      metadata.filament_weights.size());
    }

    // Normalize filament_type: may be semicolon string, JSON array, or stringified array
    metadata.filament_type = moonraker_internal::json_string_list_or(result, "filament_type");
    // Full filament name — use first entry only for display
    std::string all_names = moonraker_internal::json_string_list_or(result, "filament_name");
    if (!all_names.empty()) {
        size_t semicolon = all_names.find(';');
        metadata.filament_name =
            (semicolon != std::string::npos) ? all_names.substr(0, semicolon) : all_names;
    }
    // Layer height info
    metadata.layer_height = helix::json_util::safe_double(result, "layer_height");
    metadata.first_layer_height = helix::json_util::safe_double(result, "first_layer_height");

    // Filament colors (array of hex strings from slicer metadata)
    // Newer Moonraker versions return "filament_colors" as a JSON array.
    if (const json* colors = helix::json_util::find_array(result, "filament_colors")) {
        helix::json_util::for_each_element(*colors, [&metadata](const json& color) {
            if (color.is_string()) {
                metadata.filament_colors.push_back(color.get<std::string>());
            }
        });
        if (!metadata.filament_colors.empty()) {
            spdlog::trace("[FileAPI] Found {} filament colors (array)",
                          metadata.filament_colors.size());
        }
    }

    // Fallback: "filament_colour" as semicolon-separated string (e.g., "#FF0000;#00FF00")
    // Standard Moonraker returns this field name from slicer metadata comments.
    if (metadata.filament_colors.empty()) {
        std::string colour_str = get_string("filament_colour");
        if (!colour_str.empty()) {
            for (std::string_view token_sv : helix::text_io::lines(colour_str, ';')) {
                std::string token(token_sv);
                // Trim leading/trailing whitespace
                size_t start = token.find_first_not_of(" \t");
                size_t end = token.find_last_not_of(" \t");
                if (start != std::string::npos) {
                    metadata.filament_colors.push_back(token.substr(start, end - start + 1));
                }
            }
            if (!metadata.filament_colors.empty()) {
                spdlog::trace("[FileAPI] Found {} filament colors (filament_colour string)",
                              metadata.filament_colors.size());
            }
        }
    }

    // Temperature info
    metadata.first_layer_bed_temp = helix::json_util::safe_double(result, "first_layer_bed_temp");
    metadata.first_layer_extr_temp = helix::json_util::safe_double(result, "first_layer_extr_temp");
    metadata.nozzle_diameter = helix::json_util::safe_double(result, "nozzle_diameter");

    // Snapmaker's Moonraker fork lists each extruder's nozzle and each filament's
    // flow type. The diameters are all-or-nothing: the fit check compares every
    // one it holds, so a partly known list would compare against nothing.
    if (const json* sizes = helix::json_util::find_array(result, "nozzle_diameter_list")) {
        bool all_positive = true;
        helix::json_util::for_each_element(*sizes, [&](const json& d) {
            const double mm = helix::json_util::as_double(d);
            all_positive = all_positive && mm > 0.0;
            metadata.nozzle_diameter_list.push_back(mm);
        });
        if (!all_positive) {
            metadata.nozzle_diameter_list.clear();
        }
    }
    if (const json* types = helix::json_util::find_array(result, "filament_volume_type")) {
        helix::json_util::for_each_element(*types, [&metadata](const json& t) {
            metadata.filament_volume_types.push_back(t.is_string() ? t.get<std::string>()
                                                                   : std::string());
        });
    }
    // G-code info
    metadata.gcode_start_byte = helix::json_util::safe_uint64(result, "gcode_start_byte");
    metadata.gcode_end_byte = helix::json_util::safe_uint64(result, "gcode_end_byte");

    // UUID for history matching (slicer-generated unique identifier)
    metadata.uuid = get_string("uuid");

    // A .3mf's plates, from a Moonraker that starts the plate it is given.
    if (const json* plates = helix::json_util::find_member(result, "sliced_plates");
        plates != nullptr && plates->is_array()) {
        std::vector<int> listed;
        helix::json_util::for_each_element(*plates, [&listed](const json& p) {
            if (const int n = helix::json_util::as_int(p, 0); n > 0) {
                listed.push_back(n);
            }
        });
        metadata.sliced_plates = std::move(listed);
    }
    metadata.plate_index = std::max(helix::json_util::safe_int(result, "plate_index"), 0);

    // Thumbnails - parse with dimensions for selecting largest
    if (const json* thumbnails = helix::json_util::find_array(result, "thumbnails")) {
        helix::json_util::for_each_element(*thumbnails, [&metadata](const json& thumb) {
            if (auto relative_path =
                    helix::json_util::read_field<std::string>(thumb, "relative_path")) {
                ThumbnailInfo info;
                info.relative_path = std::move(*relative_path);
                info.width = helix::json_util::safe_int(thumb, "width");
                info.height = helix::json_util::safe_int(thumb, "height");
                metadata.thumbnails.push_back(info);
                spdlog::trace("[FileAPI] Found thumbnail {}x{}: {}", info.width, info.height,
                              info.relative_path);
            }
        });
    }

    return metadata;
}
