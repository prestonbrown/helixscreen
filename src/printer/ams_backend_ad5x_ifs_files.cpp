// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"
#include "config.h"
#include "core/file_io.h"
#include "core/text_io.h"
#include "helix_fs.h"
#include "host_identity.h"
#include "i_moonraker_api.h"
#include "json_utils.h"

#include <spdlog/spdlog.h>

#include <array>
#include <cerrno>
#include <cstring>
#include <thread>

namespace helix {

namespace hfs = fs;

using json = nlohmann::json;

namespace {

/// The ffmColor / ffmType pair to persist into Adventurer5M.json for one slot.
struct FfmSlotFields {
    std::string color; ///< ffmColorN value ("" or "#RRGGBB")
    std::string type;  ///< ffmTypeN value ("?" or a material name)
};

/// zmod's own fallback colour, from `gcmd.get('HEX', '161616')` in
/// zmod_color.py's cmd_RUN_ZCOLOR.
constexpr const char* kZmodDefaultHex = "161616";

/// Map an in-memory slot (hex colour, material) onto the ffmColor/ffmType pair
/// stock ZMOD expects in Adventurer5M.json.
///
/// An unset entry keeps the firmware-native sentinels: live stock ZMOD FFMInfo
/// uses ffmColor='' and ffmType='?' for "no filament". Our in-memory "no colour"
/// placeholder is 808080 (parse_adventurer_json maps an empty ffmColor to it),
/// so both an empty hex and the placeholder mean "no colour".
///
/// A slot that HAS a material never gets an empty ffmColor, because zmod's
/// cmd_RUN_ZCOLOR (zmod_color.py) builds its "Change type" prompt button as
/// `CHANGE_ZCOLOR SLOT=n HEX={ffmColor}` with no TYPE= param. An empty ffmColor
/// makes that literal gcode `CHANGE_ZCOLOR SLOT=n HEX=`, and cmd_CHANGE_ZCOLOR
/// emits `action:prompt_end` BEFORE it validates, then raises because HEX and
/// TYPE are both empty - so the dialog closes and nothing reopens. Writing
/// zmod's own default colour instead of "" sidesteps it. Drop this branch if
/// zmod ever validates before closing the prompt.
[[nodiscard]] FfmSlotFields ffm_fields_for_slot(const std::string& hex,
                                                const std::string& material) {
    const bool no_color = hex.empty() || hex == "808080";
    const bool no_material = material.empty();
    std::string color;
    if (!no_color) {
        color = "#" + hex;
    } else if (!no_material) {
        color = std::string{"#"} + kZmodDefaultHex;
    }
    return {std::move(color), no_material ? std::string{"?"} : material};
}

} // namespace

AmsError AmsBackendAd5xIfs::write_adventurer_json(int slot_index, const std::string& hex,
                                                  const std::string& material) {
    // Same-host fast path: write the file via direct filesystem access.
    // Avoids Moonraker's HTTP upload, which on AD5X stock-ZMOD does an
    // os.rename across mount points (/root/printer_data/tmp →
    // /usr/prog/config via symlink) and corrupts the file with EXDEV.
    // This exact failure mode leaves Klipper bricked at boot.
    if (!local_adventurer_json_path_.empty()) {
        return write_adventurer_json_local(slot_index, hex, material);
    }

    if (!api_) {
        return AmsErrorHelper::invalid_parameter("No API connection");
    }

    int port = slot_index + 1; // JSON uses 1-based slot numbering

    auto fields = ffm_fields_for_slot(hex, material);
    const std::string color_field = std::move(fields.color);
    const std::string type_field = std::move(fields.type);

    spdlog::info("{} Writing slot {} to Adventurer5M.json (native ZMOD)", backend_log_tag(), port);

    auto result = std::make_shared<AmsError>(AmsErrorHelper::success());
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto token = lifetime_.token();

    api_->transfers().download_file(
        "config", "Adventurer5M.json",
        [this, token, port, color_field, type_field, result, done](const std::string& content) {
            if (token.expired()) { // L081_OK: sync wait wrapper called from main; defer would
                                   // deadlock against caller
                *result =
                    AmsErrorHelper::command_failed("write_adventurer_json", "Connection lost");
                done->store(true);
                return;
            }

            json doc = json::parse(content, nullptr, false);
            if (doc.is_discarded()) {
                spdlog::warn("{} Failed to parse Adventurer5M.json for write", backend_log_tag());
                *result =
                    AmsErrorHelper::command_failed("write_adventurer_json", "JSON parse error");
                done->store(true);
                return;
            }

            if (!doc.contains("FFMInfo")) {
                doc["FFMInfo"] = json::object();
            }

            doc["FFMInfo"]["ffmColor" + std::to_string(port)] = color_field;
            doc["FFMInfo"]["ffmType" + std::to_string(port)] = type_field;

            // Serialize with indentation to match zmod's format
            std::string updated = helix::json_util::safe_dump(doc, 4);

            api_->transfers().upload_file(
                "config", "Adventurer5M.json", updated,
                [this, done, port]() {
                    spdlog::info("{} Wrote slot {} to Adventurer5M.json", backend_log_tag(), port);
                    done->store(true);
                },
                [this, result, done, port](const MoonrakerError& err) {
                    spdlog::warn("{} Failed to upload Adventurer5M.json for slot {}: {}",
                                 backend_log_tag(), port, err.message);
                    *result = AmsErrorHelper::command_failed("write_adventurer_json", err.message);
                    done->store(true);
                });
        },
        [this, result, done](const MoonrakerError& err) {
            spdlog::warn("{} Failed to download Adventurer5M.json for write: {}", backend_log_tag(),
                         err.message);
            *result = AmsErrorHelper::command_failed("write_adventurer_json", err.message);
            done->store(true);
        });

    // Wait for async operation to complete (this is called from a sync API)
    // The existing write_ifs_var / execute_gcode also blocks, so this is consistent.
    for (int i = 0; i < 100 && !done->load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (!done->load()) {
        return AmsErrorHelper::command_failed("write_adventurer_json",
                                              "Timeout writing Adventurer5M.json");
    }

    return *result;
}

AmsError AmsBackendAd5xIfs::write_adventurer_json_local(int slot_index, const std::string& hex,
                                                        const std::string& material) {
    if (local_adventurer_json_path_.empty()) {
        return AmsErrorHelper::command_failed("write_adventurer_json_local",
                                              "Local path not resolved");
    }

    int port = slot_index + 1;

    auto fields = ffm_fields_for_slot(hex, material);
    const std::string color_field = std::move(fields.color);
    const std::string type_field = std::move(fields.type);

    // Read-modify-write. An empty / unparseable existing file is treated as
    // "fresh start with empty FFMInfo" so we auto-repair the bricked-printer
    // case (corrupted Adventurer5M.json from a prior EXDEV upload — the very
    // failure mode this code path exists to fix).
    json doc;
    {
        const std::string content =
            helix::text_io::read_file(local_adventurer_json_path_).value_or("");
        if (content.empty()) {
            doc = json::object();
        } else {
            doc = json::parse(content, nullptr, false);
            if (doc.is_discarded()) {
                spdlog::warn("{} Adventurer5M.json at {} is unparseable; rewriting from scratch",
                             backend_log_tag(), local_adventurer_json_path_);
                doc = json::object();
            }
        }
    }

    if (!helix::json_util::find_object(doc, "FFMInfo")) {
        doc["FFMInfo"] = json::object();
    }
    doc["FFMInfo"]["ffmColor" + std::to_string(port)] = color_field;
    doc["FFMInfo"]["ffmType" + std::to_string(port)] = type_field;

    const std::string updated = helix::json_util::safe_dump(doc, 4);

    // Atomic write: stage to <path>.tmp in the same directory, then rename().
    // POSIX rename() is atomic when src+dst are on the same filesystem — that's
    // guaranteed here because both live in the same directory. Critically, we
    // do NOT cross filesystems the way Moonraker's upload does.
    if (!helix::text_io::write_file_atomic(local_adventurer_json_path_, updated)) {
        return AmsErrorHelper::command_failed("write_adventurer_json_local",
                                              std::string("write failed: ") + std::strerror(errno));
    }

    spdlog::info("{} Wrote slot {} to Adventurer5M.json (direct fs path: {})", backend_log_tag(),
                 port, local_adventurer_json_path_);
    return AmsErrorHelper::success();
}

void AmsBackendAd5xIfs::detect_local_adventurer_json_path() {
    // Only meaningful when Moonraker runs on the same host — otherwise
    // /usr/prog/config/ is on a remote filesystem we can't touch.
    std::string moonraker_host;
    helix::Config* cfg = helix::Config::get_instance();
    moonraker_host = cfg->get<std::string>(cfg->df() + "moonraker_host", "localhost");

    if (!helix::is_moonraker_on_same_host(moonraker_host)) {
        spdlog::debug("{} Moonraker is remote ({}); leaving Adventurer5M.json on upload path",
                      backend_log_tag(), moonraker_host);
        return;
    }

    // Candidate paths in priority order. /usr/prog/config is the AD5X stock-ZMOD
    // canonical install. /opt/config/Adventurer5M.json is where ZMOD-on-ForgeX
    // stages it. Both are the EXDEV-prone destinations on AD5X stock — that's
    // the entire reason we want direct write.
    static constexpr std::array<const char*, 2> candidates = {
        "/usr/prog/config/Adventurer5M.json",
        "/opt/config/Adventurer5M.json",
    };

    for (const auto* candidate : candidates) {
        if (!hfs::exists(candidate)) {
            continue;
        }
        // Must be a regular file (or a symlink resolving to one) and writable.
        if (!hfs::is_regular_file(candidate)) {
            continue;
        }
        if (::access(candidate, W_OK) != 0) {
            spdlog::debug("{} {} exists but is not writable (errno={}); skipping",
                          backend_log_tag(), candidate, errno);
            continue;
        }
        local_adventurer_json_path_ = candidate;
        spdlog::info("{} Resolved Adventurer5M.json local path: {} "
                     "(bypasses Moonraker upload to avoid EXDEV on /usr/prog/config symlink)",
                     backend_log_tag(), candidate);
        return;
    }

    spdlog::debug("{} No local Adventurer5M.json candidate found; staying on Moonraker upload path",
                  backend_log_tag());
}

void AmsBackendAd5xIfs::fetch_user_cfg_materials() {
    if (!api_)
        return;

    auto token = lifetime_.token();
    api_->transfers().download_file(
        "config", "mod_data/user.cfg",
        [this, token](const std::string& content) {
            // BG THREAD: the parse is pure, no this access.
            auto names = ad5x::parse_user_cfg_filament_types(content);
            if (names.empty()) {
                spdlog::debug("[AMS AD5X-IFS] user.cfg parsed: no [zmod_ifs] filament_* "
                              "entries");
                return;
            }

            // MAIN THREAD: merge into custom_material_types_ under member mutex.
            token.defer("Ad5xIfsBackend::user_cfg_apply",
                        [this, names = std::move(names)]() mutable {
                            // Append new names, preserving existing
                            // bambufy_custom_types order and de-duplicating
                            // case-insensitively.
                            auto lower = [](const std::string& s) {
                                std::string out = s;
                                out = helix::text_io::to_lower(out);
                                return out;
                            };
                            size_t total;
                            {
                                std::lock_guard<std::mutex> lock(custom_types_mutex_);
                                for (const auto& n : names) {
                                    std::string n_lc = lower(n);
                                    bool exists = false;
                                    for (const auto& existing : custom_material_types_) {
                                        if (lower(existing) == n_lc) {
                                            exists = true;
                                            break;
                                        }
                                    }
                                    if (!exists) {
                                        custom_material_types_.push_back(n);
                                    }
                                }
                                total = custom_material_types_.size();
                            }
                            spdlog::info("{} user.cfg: loaded {} user-defined filament type(s); "
                                         "total custom types {}",
                                         backend_log_tag(), names.size(), total);
                        });
        },
        [token](const MoonrakerError& err) {
            // BG THREAD: log only — no member access required, so no defer.
            // (token captured to keep the lambda's call signature consistent
            // with other download_file error paths.)
            (void)token;
            if (err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.code == 404) {
                spdlog::debug("[AMS AD5X-IFS] user.cfg not present (404) — no user-defined "
                              "types to merge");
            } else {
                spdlog::debug("[AMS AD5X-IFS] user.cfg fetch failed: {}", err.message);
            }
        });
}

void AmsBackendAd5xIfs::read_adventurer_json() {
    if (!api_)
        return;

    auto token = lifetime_.token();
    api_->transfers().download_file(
        "config", "Adventurer5M.json",
        [this, token](const std::string& content) {
            // BG THREAD: log size from local-only data (tag string is constexpr).
            // At trace level (#981): this fires on every ~5s poll.
            spdlog::trace("[AMS AD5X-IFS] Downloaded Adventurer5M.json ({} bytes)", content.size());
            // MAIN THREAD: note_json_content takes mutex_ and parse_adventurer_json
            // mutates extensive member state.
            token.defer("Ad5xIfsBackend::read_json_apply", [this, content]() mutable {
                // Baseline the poll cache so the next periodic poll
                // doesn't see this content as "changed" and
                // double-fire GET_ZCOLOR.
                (void)note_json_content(content);
                parse_adventurer_json(content);
            });
        },
        [this, token](const MoonrakerError& err) {
            // BG THREAD: log error from local-only data; defer the atomic
            // store + 404 logging as it touches a member atomic.
            if (err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.code == 404) {
                token.defer("Ad5xIfsBackend::read_json_404", [this]() {
                    json_poll_supported_.store(false);
                    spdlog::info("{} Adventurer5M.json not found — not a native ZMOD AD5X",
                                 backend_log_tag());
                });
            } else {
                spdlog::warn("[AMS AD5X-IFS] Failed to download Adventurer5M.json: {}",
                             err.message);
            }
        });
}

void AmsBackendAd5xIfs::fetch_filament_json() {
    if (!api_ || !filament_json_supported_.load())
        return;

    auto token = lifetime_.token();
    api_->transfers().download_file(
        "config", "mod_data/filament.json",
        [this, token](const std::string& content) {
            // BG THREAD: no member access here — parse_filament_json takes
            // mutex_ and mutates the cache, so defer it to the main thread.
            spdlog::trace("[AMS AD5X-IFS] Downloaded filament.json ({} bytes)", content.size());
            token.defer("Ad5xIfsBackend::filament_json_apply",
                        [this, content]() mutable { parse_filament_json(content); });
        },
        [this, token](const MoonrakerError& err) {
            // BG THREAD: defer the atomic store + 404 logging (touches a member
            // atomic). filament.json is zmod-specific; absence is expected on
            // non-zmod printers and must not retry.
            if (err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.code == 404) {
                token.defer("Ad5xIfsBackend::filament_json_404", [this]() {
                    filament_json_supported_.store(false);
                    spdlog::info("{} filament.json not found — using default eject LEN/SPEED",
                                 backend_log_tag());
                });
            } else {
                spdlog::debug("[AMS AD5X-IFS] filament.json fetch failed: {}", err.message);
            }
        });
}

void AmsBackendAd5xIfs::parse_filament_json(const std::string& content) {
    auto table = ad5x::parse_filament_json(content);
    if (!table) {
        spdlog::warn("[AMS AD5X-IFS] filament.json is not a JSON object — ignoring");
        return;
    }
    const auto [default_len, default_speed] = table->default_params;

    size_t cached_count;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        filament_eject_default_ = table->default_params;
        filament_eject_params_ = std::move(table->materials);
        cached_count = filament_eject_params_.size();
    }
    spdlog::info("{} filament.json: cached eject LEN/SPEED for {} material(s); default {}/{}",
                 backend_log_tag(), cached_count, default_len, default_speed);
}

bool AmsBackendAd5xIfs::note_json_content(const std::string& content) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (content == last_json_content_) {
        return false;
    }
    last_json_content_ = content;
    return true;
}

bool AmsBackendAd5xIfs::apply_json_content(const std::string& content, const char* reason) {
    if (!note_json_content(content)) {
        spdlog::trace("{} Adventurer5M.json unchanged ({} bytes, {}), skipping GET_ZCOLOR",
                      backend_log_tag(), content.size(), reason);
        return false;
    }
    spdlog::debug("{} Adventurer5M.json changed ({} bytes, {}), parsing + scheduling GET_ZCOLOR",
                  backend_log_tag(), content.size(), reason);
    parse_adventurer_json(content);
    schedule_zcolor_query(reason);
    return true;
}

void AmsBackendAd5xIfs::poll_adventurer_json() {
    // Standalone module: ifs_materials re-reads Adventurer5M.json when its
    // mtime changes and pushes the diff by subscription, so the loopback HTTP
    // poll buys nothing on a 2-core board that is also feeding the MCU step
    // queue. Standing down is possible here (#1344) because the module also
    // carries the seated lane
    // (ifs_loaded); zmod's objects have no equivalent for FFMInfo.channel.
    if (ifs_module_live_.load())
        return;
    if (!api_ || !json_poll_supported_.load())
        return;
    if (json_poll_in_flight_.exchange(true)) {
        return; // Previous poll still running — coalesce.
    }

    auto token = lifetime_.token();
    auto on_content = [this, token](const std::string& content) {
        // MAIN THREAD: clear in-flight gate AND apply the parse together
        // so we never touch member state on the bg thread. The gate may
        // stay "true" for one extra UpdateQueue tick — harmless coalescing.
        token.defer("Ad5xIfsBackend::poll_json_apply", [this, content]() mutable {
            json_poll_in_flight_.store(false);
            apply_json_content(content, "json_poll");
        });
    };
    auto on_error = [this, token](const MoonrakerError& err) {
        // MAIN THREAD: clearing the gate + atomic + log lives in the defer
        // so no member access happens on the bg thread.
        if (err.type == MoonrakerErrorType::FILE_NOT_FOUND || err.code == 404) {
            token.defer("Ad5xIfsBackend::poll_json_404", [this]() {
                json_poll_in_flight_.store(false);
                json_poll_supported_.store(false);
                spdlog::info("{} Adventurer5M.json poll: file not found, disabling poll",
                             backend_log_tag());
            });
        } else {
            token.defer("Ad5xIfsBackend::poll_json_err", [this, msg = err.message]() {
                json_poll_in_flight_.store(false);
                spdlog::debug("{} Adventurer5M.json poll failed (will retry): {}",
                              backend_log_tag(), msg);
            });
        }
    };

#if defined(ESP_PLATFORM)
    // The backend runs on ESP32 only with CONFIG_HELIX_AMS_HTTP_POLL_BACKENDS.
    // There download_file() is a hard stub (the HTTP lane only supports
    // bounded fetches — see esp_rest_api.cpp). Adventurer5M.json is a small
    // generated config; kAdventurerJsonPollCapBytes is generous enough a real
    // file rarely hits it, and download_file_partial fails loud on an
    // over-cap response rather than silently truncating (see
    // esp_http_lane.cpp) — same graceful degrade as any other poll failure
    // handled by on_error above.
    static constexpr size_t kAdventurerJsonPollCapBytes = 32 * 1024;
    api_->transfers().download_file_partial("config", "Adventurer5M.json",
                                            kAdventurerJsonPollCapBytes, on_content, on_error);
#else
    api_->transfers().download_file("config", "Adventurer5M.json", on_content, on_error);
#endif
}

void AmsBackendAd5xIfs::parse_adventurer_json(const std::string& content) {
    const auto file = ad5x::parse_adventurer_json(content);
    if (!file) {
        spdlog::warn("{} Failed to parse Adventurer5M.json", backend_log_tag());
        return;
    }
    if (!file->has_ffm) {
        spdlog::debug("{} No FFMInfo section in Adventurer5M.json", backend_log_tag());
        std::lock_guard<std::mutex> lock(mutex_);
        ffm_file_read_ = true;
        ffm_file_channel_.reset();
        return;
    }

    int parsed_count = 0;
    bool needs_ifs_vars_push = false;
    std::string ifs_colors_payload;
    std::string ifs_types_payload;
    std::string ifs_var_prefix_snapshot;
    std::string signature;
    bool slots_changed = false;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t pre_sync_count = external_sync_count_;

        // Port N in the JSON is slot N-1
        for (int port = 1; port <= port_count(); ++port) {
            const auto& entry = file->ports[static_cast<size_t>(port - 1)];
            if (!entry)
                continue;
            const std::string& hex = entry->hex;
            const std::string& type = entry->type;
            // Non-empty color means filament was loaded into this port (only used
            // as a presence signal on pre-SILENT zmod — see the gated block below).
            const bool has_filament_data = entry->has_color;

            int idx = port - 1;
            // Once the live RS-485 authority is established (a GET_ZCOLOR SILENT
            // response actually confirmed, or IFS_STATUS Ports seen), zmod's
            // persisted ffmColor/ffmType are a stale cache it never blanks on
            // eject/swap. For a slot the live source owns (present), let GET_ZCOLOR
            // be the colour/material authority; the JSON cache otherwise resurrects
            // an old type/colour between live queries ("menu shows
            // silk/orange after PLA swap into the same slot"). Pre-SILENT /
            // JSON-only zmod keeps seeding from JSON (no live source competes).
            //
            // NOTE: gates on zcolor_silent_confirmed_ (latched only after a genuine
            // SILENT reply), NOT the optimistic-by-default zcolor_silent_supported_
            // — the latter is true before any query has run, which would wrongly
            // suppress the JSON seed on a fresh backend that has no live truth yet.
            const bool live_owns =
                (zcolor_silent_confirmed_.load() || ifs_status_ports_seen_.load()) &&
                port_presence_[static_cast<size_t>(idx)];
            if (!live_owns) {
                colors_[static_cast<size_t>(idx)] = hex;
                materials_[static_cast<size_t>(idx)] = type;
            }

            // Build a per-slot signature (count + color + material) so the
            // "Loaded N slots" line below logs at INFO only when the parsed
            // set actually changed since the last read. Unchanged ~5s polls
            // are demoted to TRACE to keep the log tail clean.
            signature.append(std::to_string(idx));
            signature.push_back(':');
            signature.append(hex);
            signature.push_back('/');
            signature.append(type);
            signature.push_back(';');

            // Presence ownership depends on whether GET_ZCOLOR SILENT=1 works:
            //
            //   * Modern zmod (SILENT supported): presence is owned SOLELY by
            //     GET_ZCOLOR (apply_zcolor_result, the RS-485 silk sensor). We must
            //     NOT infer it from ffmColorN here — zmod persists the
            //     colour/material assignment across unload/eject and never blanks
            //     the colour, so "non-empty colour == present" would resurrect a
            //     previously-emptied channel on every content-changed poll (the
            //     external-unload-not-reflected / one-edit-resurrects-another bug).
            //     Every JSON change schedules a GET_ZCOLOR right after this parse,
            //     so silk-truth presence re-establishes immediately. A
            //     present->absent transition there only drops presence; the
            //     lane->Spoolman override is retained across empty (#1071).
            //
            //   * Pre-SILENT zmod (GET_ZCOLOR returns a prompt dialog →
            //     zcolor_silent_supported_ latched false): there is NO silk-truth
            //     query at all, so Adventurer5M.json is the only presence source we
            //     have. Fall back to the legacy inference (non-empty colour ==
            //     present; empty colour while IDLE == eject — presence drops, the
            //     override is retained, #1071). The resurrection bug can't bite
            //     here because no GET_ZCOLOR ever competes for ownership.
            //   * IFS_STATUS Ports seen (ifs_status_ports_seen_): the RS-485
            //     silk sensors are the presence authority and already own
            //     port_presence_. The persisted ffmColor must NEVER override
            //     them — that is the resurrection (#981): a
            //     SILENT demotion would otherwise let a stale colour repopulate
            //     an emptied channel. Refresh colours/materials only (above);
            //     never touch presence here.
            if (!has_per_port_sensors_ && !zcolor_silent_supported_.load() &&
                !ifs_status_ports_seen_.load()) {
                auto& presence = port_presence_[static_cast<size_t>(idx)];
                const bool was_present = presence;
                if (has_filament_data) {
                    presence = true;
                } else if (presence && system_info_.action == AmsAction::IDLE) {
                    // present->absent eject (pre-SILENT zmod, JSON-inferred).
                    // #1071: KEEP the lane->Spoolman override so a re-inserted
                    // same spool keeps its assignment — matching the AFC and
                    // Happy Hare backends, which never clear the link on empty.
                    // Only presence drops; update_slot_from_state below recomputes
                    // status to EMPTY and re-applies the retained override.
                    spdlog::info("{} Slot {} eject detected (empty color in "
                                 "Adventurer5M.json, pre-SILENT zmod) — retaining "
                                 "the Spoolman link (#1071)",
                                 backend_log_tag(), idx);
                    presence = false;
                    needs_ifs_vars_push = true;
                }
                // The file latches identity across an eject and our own edit
                // writes it, so a rising edge inferred from it is not
                // evidence a spool went in: bookkeeping only, no notice.
                note_presence_transition_locked(idx, was_present, presence,
                                                /*sensor_edge=*/false);
            }

            update_slot_from_state(idx);
            ++parsed_count;
        }

        // FFMInfo.channel is the firmware's own record of the seated toolhead lane
        // (1-based; 0 = none). It is the seated-lane authority (#1065) — see
        // the override in apply_zcolor_result, where it beats a dialog-tracked
        // IFS_STATUS Chan. Read it here so a file poll updates the seated lane
        // promptly (and remembers it for the post-reboot floor) without waiting for
        // the next IFS_STATUS frame.
        ffm_file_read_ = true;
        if (!file->channel) {
            ffm_file_channel_.reset();
        }
        if (file->channel) {
            const int prev_current_slot = system_info_.current_slot;
            const int fw_chan = *file->channel;
            ffm_channel_ = valid_port(fw_chan) ? fw_chan : 0;
            ffm_file_channel_ = ffm_channel_;
            // Head-gate (#1065): the file's FFMInfo.channel is sticky and
            // survives an eject, so a plain poll re-reads a stale channel. Adopt it
            // as seated ONLY when the toolhead SWITCH sensor corroborates filament
            // at the head; when the switch authoritatively reads empty, treat the
            // channel as stale and clear the seated lane instead. Motion-only
            // firmware (head_switch_seen_ == false) falls back to adopting it, since
            // the motion sensor false-negatives while loaded-idle.
            const bool head_empty_authoritative = head_switch_seen_ && !head_switch_present_;
            if (ffm_channel_ > 0 && head_empty_authoritative) {
                if (seated_chan_ != 0) {
                    spdlog::info("{} FFMInfo.channel={} rejected as seated (toolhead switch empty, "
                                 "#1065 row 28); clearing seated_chan_ (was {})",
                                 backend_log_tag(), ffm_channel_, seated_chan_);
                    seated_chan_ = 0;
                    seated_resolved_since_boot_ = true;
                    recompute_current_slot_locked();
                    if (persisted_seated_slot_.has_value()) {
                        persisted_seated_slot_.reset();
                        persist_seated_slot_locked(-1);
                    }
                }
                log_seated_state_locked("adventurer_json");
            } else if (ffm_channel_ > 0 && seated_chan_ != ffm_channel_) {
                spdlog::info("{} Seated lane from FFMInfo.channel: slot {} (was seated_chan_={})",
                             backend_log_tag(), ffm_channel_ - 1, seated_chan_);
                seated_chan_ = ffm_channel_;
                seated_resolved_since_boot_ = true;
                recompute_current_slot_locked();
                const int seated_slot0 = ffm_channel_ - 1;
                if (persisted_seated_slot_ != std::optional<int>(seated_slot0)) {
                    persisted_seated_slot_ = seated_slot0;
                    persist_seated_slot_locked(seated_slot0);
                }
                log_seated_state_locked("adventurer_json");
            }

            // The per-slot loop above ran BEFORE this block moved the seated
            // lane, so every slot's LOADED stamp is now keyed on the old
            // current_slot. Re-derive them here rather than waiting for the next
            // status frame: the stamp is what slot_is_actively_loaded() reads,
            // and a stale one paints the highlight on the lane we just left.
            if (system_info_.current_slot != prev_current_slot) {
                for (int i = 0; i < port_count(); ++i) {
                    update_slot_from_state(i);
                }
            }
        }

        // sync_override_to_firmware_locked (called via update_slot_from_state →
        // check_external_color_change) bumps external_sync_count_ on every
        // accepted external edit. If anything synced or anything ejected,
        // mirror the new colors_/materials_ snapshot into the
        // lessWaste/bambufy plugin's _IFS_VARS save_variables — those don't
        // self-sync against zmod's truth (neither
        // Hrybmo/lesswaste nor function3d/bambufy listens for CHANGE_ZCOLOR).
        // Without this push, the plugin's runout-recovery alternate-port
        // lookup, smart-purge skip decision, and color-assign dialog all run
        // against stale data and silently print the wrong color or skip the
        // wrong purge.
        needs_ifs_vars_push = needs_ifs_vars_push || (external_sync_count_ > pre_sync_count) ||
                              std::exchange(ifs_vars_push_owed_, false);
        if (needs_ifs_vars_push && has_ifs_vars_) {
            ifs_colors_payload = build_color_list_value();
            ifs_types_payload = build_type_list_value();
            ifs_var_prefix_snapshot = var_prefix_;
        }

        // Change-detection (#981): demote the "Loaded N slots" line below to
        // trace when the parsed set is identical to the previous poll, so the
        // ~5s polling loop doesn't spam the log.
        slots_changed = (signature != last_parsed_signature_);
        last_parsed_signature_ = signature;
    } // release lock before emit_event + write_ifs_var (both take mutex_)

    if (needs_ifs_vars_push && has_ifs_vars_) {
        // Suppress the noisy `// Colors : [...]` / `// Types : [...]` echo on
        // bambufy (bambufy's _IFS_VARS macro accepts SHOW=0 to skip the
        // RESPOND line; lessWaste does not). Echo on lessWaste is debounced
        // by kJsonPollInterval (5s).
        const std::string suffix = (ifs_var_prefix_snapshot == "bambufy") ? " SHOW=0" : "";
        auto colors_err = execute_gcode("_IFS_VARS colors=" + ifs_colors_payload + suffix);
        if (!colors_err.success()) {
            spdlog::warn("{} _IFS_VARS colors mirror failed: {}", backend_log_tag(),
                         colors_err.technical_msg);
        }
        auto types_err = execute_gcode("_IFS_VARS types=" + ifs_types_payload + suffix);
        if (!types_err.success()) {
            spdlog::warn("{} _IFS_VARS types mirror failed: {}", backend_log_tag(),
                         types_err.technical_msg);
        }
    }

    if (parsed_count > 0) {
        if (slots_changed) {
            spdlog::info("{} Loaded {} slots from Adventurer5M.json (native ZMOD)",
                         backend_log_tag(), parsed_count);
        } else {
            spdlog::trace("{} Loaded {} slots from Adventurer5M.json (native ZMOD, unchanged)",
                          backend_log_tag(), parsed_count);
        }
        emit_event(EVENT_STATE_CHANGED);
    } else {
        spdlog::debug("{} No slot data found in Adventurer5M.json", backend_log_tag());
    }
}

} // namespace helix

#endif // HELIX_HAS_IFS
