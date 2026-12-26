// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"
#include "ams_backend_ad5x_ifs_internal.h"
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

/// zmod's own fallback colour, from `gcmd.get('HEX', '161616')` in
/// zmod_color.py's cmd_RUN_ZCOLOR.
constexpr const char* kZmodDefaultHex = "161616";

/// What the file holds as the type of a lane with none.
constexpr const char* kZmodNoType = "?";

/// Put @p fields into the file's FFMInfo.
void merge_ffm_fields(json& doc, const std::string& fields) {
    if (!json_util::find_object(doc, "FFMInfo")) {
        doc["FFMInfo"] = json::object();
    }
    doc["FFMInfo"].update(json::parse(fields, nullptr, false));
}

} // namespace

std::string ams_backend_ad5x_ifs_detail::ffm_fields_for_slot(int slot_index, const std::string& hex,
                                                             const std::string& material) {
    std::string color;
    if (!hex.empty()) {
        color = "#" + hex;
    } else if (!material.empty()) {
        color = std::string{"#"} + kZmodDefaultHex;
    }
    const std::string port =
        std::to_string(slot_index + 1); // DISPLAY_NUMBERING_OK: ffmColorN / ffmTypeN file key
    return json{{"ffmColor" + port, color},
                {"ffmType" + port, material.empty() ? std::string{kZmodNoType} : material}}
        .dump();
}

std::pair<std::string, std::string>
ams_backend_ad5x_ifs_detail::ffm_field_values(int slot_index, const std::string& fields) {
    const json doc = json::parse(fields, nullptr, false);
    const std::string port =
        std::to_string(slot_index + 1); // DISPLAY_NUMBERING_OK: ffmColorN / ffmTypeN file key
    std::string color = json_util::safe_string(doc, ("ffmColor" + port).c_str());
    std::string type = json_util::safe_string(doc, ("ffmType" + port).c_str());
    return {color.empty() ? color : color.substr(1), type == kZmodNoType ? std::string{} : type};
}

AmsError AmsBackendAd5xIfs::write_adventurer_json(int slot_index, const std::string& fields) {
    // On the printer itself, straight to the file: Moonraker's upload renames it across mount
    // points and corrupts it, and then Klipper does not start.
    if (!local_adventurer_json_path_.empty()) {
        return write_adventurer_json_local(slot_index, fields);
    }

    if (!api_) {
        return AmsErrorHelper::invalid_parameter("No API connection");
    }

    int port = slot_index + 1; // JSON uses 1-based slot numbering

    spdlog::info("{} Writing slot {} to Adventurer5M.json (native ZMOD)", backend_log_tag(), port);

    auto result = std::make_shared<AmsError>(AmsErrorHelper::success());
    auto done = std::make_shared<std::atomic<bool>>(false);
    auto token = lifetime_.token();

    api_->transfers().download_file(
        "config", "Adventurer5M.json",
        [this, token, port, fields, result, done](const std::string& content) {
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

            merge_ffm_fields(doc, fields);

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

    for (int i = 0; i < 100 && !done->load(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }

    if (!done->load()) {
        return AmsErrorHelper::command_failed("write_adventurer_json",
                                              "Timeout writing Adventurer5M.json");
    }

    return *result;
}

AmsError AmsBackendAd5xIfs::write_adventurer_json_local(int slot_index, const std::string& fields) {
    if (local_adventurer_json_path_.empty()) {
        return AmsErrorHelper::command_failed("write_adventurer_json_local",
                                              "Local path not resolved");
    }

    int port = slot_index + 1;

    // An unreadable file is started afresh, which repairs a printer that no longer boots.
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

    merge_ffm_fields(doc, fields);

    const std::string updated = helix::json_util::safe_dump(doc, 4);

    // A rename within one directory is atomic.
    if (!helix::text_io::write_file_atomic(local_adventurer_json_path_, updated)) {
        return AmsErrorHelper::command_failed("write_adventurer_json_local",
                                              std::string("write failed: ") + std::strerror(errno));
    }

    spdlog::info("{} Wrote slot {} to Adventurer5M.json (direct fs path: {})", backend_log_tag(),
                 port, local_adventurer_json_path_);
    return AmsErrorHelper::success();
}

void AmsBackendAd5xIfs::detect_local_adventurer_json_path() {
    std::string moonraker_host;
    helix::Config* cfg = helix::Config::get_instance();
    moonraker_host = cfg->get<std::string>(cfg->df() + "moonraker_host", "localhost");

    if (!helix::is_moonraker_on_same_host(moonraker_host)) {
        spdlog::debug("{} Moonraker is remote ({}); leaving Adventurer5M.json on upload path",
                      backend_log_tag(), moonraker_host);
        return;
    }

    // Stock Z-Mod, then Z-Mod on Forge-X.
    static constexpr std::array<const char*, 2> candidates = {
        "/usr/prog/config/Adventurer5M.json",
        "/opt/config/Adventurer5M.json",
    };

    for (const auto* candidate : candidates) {
        if (!hfs::exists(candidate)) {
            continue;
        }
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
            auto names = ad5x::parse_user_cfg_filament_types(content);
            if (names.empty()) {
                spdlog::debug("[AMS AD5X-IFS] user.cfg parsed: no [zmod_ifs] filament_* "
                              "entries");
                return;
            }

            token.defer("Ad5xIfsBackend::user_cfg_apply",
                        [this, names = std::move(names)]() mutable {
                            // After the plugin's own types, without repeating one.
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
            spdlog::trace("[AMS AD5X-IFS] Downloaded Adventurer5M.json ({} bytes)", content.size());
            token.defer("Ad5xIfsBackend::read_json_apply", [this, content]() mutable {
                // So the next poll does not take this for a change.
                (void)note_json_content(content);
                parse_adventurer_json(content);
            });
        },
        [this, token](const MoonrakerError& err) {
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
            spdlog::trace("[AMS AD5X-IFS] Downloaded filament.json ({} bytes)", content.size());
            token.defer("Ad5xIfsBackend::filament_json_apply",
                        [this, content]() mutable { parse_filament_json(content); });
        },
        [this, token](const MoonrakerError& err) {
            // Only Z-Mod has this file.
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
    // The module pushes the file's changes and the seated lane (#1344).
    if (ifs_module_live_.load())
        return;
    if (!api_ || !json_poll_supported_.load())
        return;
    if (json_poll_in_flight_.exchange(true)) {
        return; // Previous poll still running — coalesce.
    }

    auto token = lifetime_.token();
    auto on_content = [this, token](const std::string& content) {
        token.defer("Ad5xIfsBackend::poll_json_apply", [this, content]() mutable {
            json_poll_in_flight_.store(false);
            apply_json_content(content, "json_poll");
        });
    };
    auto on_error = [this, token](const MoonrakerError& err) {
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
    // The ESP32 can only fetch with a size limit; a file over it counts as a failed read.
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

        for (int port = 1; port <= port_count(); ++port) {
            const auto& entry = file->ports[static_cast<size_t>(port - 1)];
            if (!entry)
                continue;
            const std::string& hex = entry->hex;
            const std::string& type = entry->type;
            const bool has_filament_data = entry->has_color;

            int idx = port - 1;
            // Once the firmware has reported its lanes live, the file is an old copy that keeps the
            // colors of ejected lanes, so a loaded lane does not take them.
            // zcolor_silent_confirmed_, not zcolor_silent_supported_, which is true before anything
            // was asked.
            const bool live_owns =
                (zcolor_silent_confirmed_.load() || ifs_status_ports_seen_.load()) &&
                port_presence_[static_cast<size_t>(idx)];
            if (!live_owns) {
                colors_[static_cast<size_t>(idx)] = hex;
                materials_[static_cast<size_t>(idx)] = type;
            }

            signature.append(std::to_string(idx));
            signature.push_back(':');
            signature.append(hex);
            signature.push_back('/');
            signature.append(type);
            signature.push_back(';');

            // Colors stand for presence only on a Z-Mod with neither GET_ZCOLOR SILENT nor
            // IFS_STATUS Ports: the file keeps the color of an ejected lane (#981;
            // FILAMENT_BACKEND_AD5X_IFS.md, "Presence ownership rule").
            if (!has_per_port_sensors_ && !zcolor_silent_supported_.load() &&
                !ifs_status_ports_seen_.load()) {
                auto& presence = port_presence_[static_cast<size_t>(idx)];
                const bool was_present = presence;
                if (has_filament_data) {
                    presence = true;
                } else if (presence && system_info_.action == AmsAction::IDLE) {
                    // The record stays: the same spool put back keeps its assignment (#1071).
                    spdlog::info("{} Slot {} eject detected (empty color in "
                                 "Adventurer5M.json, pre-SILENT zmod) — retaining "
                                 "the Spoolman link (#1071)",
                                 backend_log_tag(), idx);
                    presence = false;
                    needs_ifs_vars_push = true;
                }
                // Our own edit writes the file too, so this is no sign of a new spool.
                note_presence_transition_locked(idx, was_present, presence,
                                                /*sensor_edge=*/false);
            }

            update_slot_from_state(idx);
            ++parsed_count;
        }

        // The firmware's record of the seated lane, read here so a file change shows without
        // waiting for IFS_STATUS.
        ffm_file_read_ = true;
        if (!file->channel) {
            ffm_file_channel_.reset();
        }
        if (file->channel) {
            const int prev_current_slot = system_info_.current_slot;
            const int fw_chan = *file->channel;
            ffm_channel_ = valid_port(fw_chan) ? fw_chan : 0;
            ffm_file_channel_ = ffm_channel_;
            // It outlives an eject, so a head switch that reads empty overrules it (#1065).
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

            // The loop above still marked the old lane as loaded.
            if (system_info_.current_slot != prev_current_slot) {
                for (int i = 0; i < port_count(); ++i) {
                    update_slot_from_state(i);
                }
            }
        }

        // The plugins do not listen for changes and would pick a backup lane or skip a purge by old
        // colors.
        needs_ifs_vars_push = needs_ifs_vars_push || (external_sync_count_ > pre_sync_count) ||
                              std::exchange(ifs_vars_push_owed_, false);
        if (needs_ifs_vars_push && has_ifs_vars_) {
            ifs_colors_payload = build_color_list_value();
            ifs_types_payload = build_type_list_value();
            ifs_var_prefix_snapshot = var_prefix_;
        }

        slots_changed = (signature != last_parsed_signature_);
        last_parsed_signature_ = signature;
    } // release lock before emit_event + write_ifs_var (both take mutex_)

    if (needs_ifs_vars_push && has_ifs_vars_) {
        // bambufy takes SHOW=0 to keep the answer out of the console; lessWaste does not.
        const std::string suffix = (ifs_var_prefix_snapshot == "bambufy") ? " SHOW=0" : "";
        push_ifs_vars(ifs_colors_payload, ifs_types_payload, suffix);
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
