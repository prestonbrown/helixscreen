// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_IFS

#include "ams_backend_ad5x_ifs.h"
#include "core/http_executor.h"
#include "core/text_io.h"
#include "gcode_response_lines.h"
#include "helix_regex.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "temperature_rules.h"
#include "zmod_color_status.h"

#include <spdlog/spdlog.h>

#include <algorithm>

namespace helix {

using json = nlohmann::json;

namespace {

/// nullopt when the frame has no Ports, or too few.
[[nodiscard]] std::optional<bool> frame_port_present(const ad5x::ZColorSilentResult& result,
                                                     int port) {
    if (!result.ifs_ports || port < 1 || static_cast<size_t>(port) > result.ifs_ports->size()) {
        return std::nullopt;
    }
    return (*result.ifs_ports)[static_cast<size_t>(port - 1)];
}

} // namespace

bool AmsBackendAd5xIfs::on_gcode_response_line(const std::string& line) {
    if (zcolor_query_active_.load()) {
        std::lock_guard<std::mutex> lock(zcolor_buffer_mutex_);
        zcolor_response_buffer_.push_back(line);
        return true;
    }

    // The macros name the target and the direction before the sensors show them. A missed line
    // costs nothing: the wording differs between forks. register_zcolor_listener() has to let these
    // words through.
    bool phase_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (job_.running()) {
            const AmsAction before = system_info_.action;
            static const helix::Regex heat_re(R"(Heating the nozzle to\s+(\d+))");
            helix::RegexMatch m;
            if (helix::regex_search(line, m, heat_re)) {
                int degrees = std::atoi(m[1].str().c_str());
                if (degrees > 0) {
                    set_phase_heat_target_locked(helix::temperature_rules::degrees_to_deci(degrees),
                                                 last_extruder_temp_deci_);
                    spdlog::debug("{} Phase: RESPOND heat target {}°C", backend_log_tag(), degrees);
                }
            } else if (line.find("Unloading filament") != std::string::npos) {
                if (!phase_tracker_.swap) {
                    phase_tracker_.is_unload = true;
                }
            } else if (line.find("Loading filament") != std::string::npos) {
                phase_tracker_.is_unload = false;
            }
            show_action_locked();
            phase_changed = system_info_.action != before;
        }
    }
    if (phase_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }

    // Z-Mod ends a load or unload from its own menu with this line and no other we could use: the
    // rest is translated. Bare only: GET_ZCOLOR's answer has the same word with " | IFS:" after it
    // (FILAMENT_BACKEND_AD5X_IFS.md, "External-change triggers").
    static const helix::Regex extruder_commit_re(R"(^\s*(?://\s*)?Extruder:\s*\d+\s*$)");
    if (helix::regex_search(line, extruder_commit_re)) {
        spdlog::debug("{} Detected external channel commit ('{}') in gcode stream — "
                      "scheduling GET_ZCOLOR to resurrect presence",
                      backend_log_tag(), line);
        schedule_zcolor_query("external_extruder_commit");
        return false;
    }

    // register_zcolor_listener() drops every other line, so a new trigger goes there too.
    if (line.find("RUN_ZCOLOR") != std::string::npos ||
        line.find("CHANGE_ZCOLOR") != std::string::npos) {
        // A dialog button names a command nobody has run: the color grid alone lists 24 (#1065).
        if (line.find("action:prompt_") != std::string::npos) {
            // The main menu's rows state each lane's current color and type.
            apply_color_menu_slot_row(line);
            ++menu_render_burst_count_;
            schedule_json_reread();
            schedule_zcolor_query("color_menu_render");
            return false;
        }

        // HelixScreen never sends CHANGE_ZCOLOR, so this is someone else's edit (#981). Either
        // parameter may be missing. Read from the line, because the answer to GET_ZCOLOR can wait
        // minutes behind a running IFS command.
        if (line.find("CHANGE_ZCOLOR") != std::string::npos) {
            static const helix::Regex slot_re(R"(SLOT=(\d+))");
            // The '|' ends the type in a button's text; types are single words.
            static const helix::Regex type_re(R"(TYPE=([^\s|]+))");
            static const helix::Regex hex_re(R"(HEX=([0-9A-Fa-f]{6}))");
            helix::RegexMatch m;
            if (helix::regex_search(line, m, slot_re)) {
                int slot0 = std::atoi(m[1].str().c_str()) - 1;

                std::optional<std::string> parsed_type;
                helix::RegexMatch tm;
                if (helix::regex_search(line, tm, type_re) &&
                    !helix::zmod_color::is_unset_type(tm[1].str())) {
                    parsed_type = tm[1].str();
                }
                std::optional<std::string> parsed_hex;
                helix::RegexMatch hm;
                if (helix::regex_search(line, hm, hex_re)) {
                    parsed_hex = hm[1].str();
                    // As GET_ZCOLOR writes it, so its answer is no change.
                    for (auto& c : *parsed_hex) {
                        c = static_cast<char>(toupper(c));
                    }
                }

                const bool slot_valid = valid_slot(slot0);
                const bool has_params = parsed_type.has_value() || parsed_hex.has_value();

                bool mutated = false;
                if (slot_valid) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (has_params) {
                        // The baselines move too, so the next reading is no change.
                        const auto idx = static_cast<size_t>(slot0);
                        if (parsed_type) {
                            materials_[idx] = *parsed_type;
                            last_firmware_material_[slot0] = *parsed_type;
                            spdlog::info("{} External CHANGE_ZCOLOR applied TYPE='{}' to slot {} "
                                         "(#1065 gcode-path extraction)",
                                         backend_log_tag(), *parsed_type, slot0);
                            mutated = true;
                        }
                        if (parsed_hex) {
                            colors_[idx] = *parsed_hex;
                            const auto color_value =
                                helix::text_io::parse_leading<unsigned long>(*parsed_hex, 16);
                            if (color_value) {
                                last_firmware_color_[slot0] = static_cast<uint32_t>(*color_value);
                                spdlog::info(
                                    "{} External CHANGE_ZCOLOR applied HEX='{}' to slot {} "
                                    "(#1065 gcode-path extraction)",
                                    backend_log_tag(), *parsed_hex, slot0);
                                mutated = true;
                            }
                        }
                        // No later reading will copy it into the record. Only one that exists, and
                        // only with a color read: black must not be made up.
                        if (mutated) {
                            auto ovr_it = overrides_.find(slot0);
                            auto color_it = last_firmware_color_.find(slot0);
                            if (ovr_it != overrides_.end() &&
                                color_it != last_firmware_color_.end()) {
                                sync_override_to_firmware_locked(slot0, color_it->second,
                                                                 materials_[idx]);
                            }
                        }
                    }

                    if (mutated) {
                        update_slot_from_state(slot0);
                    }
                }
                if (mutated) {
                    emit_event(kEventSlotChanged, std::to_string(slot0));
                }
            }
        }
        // One edit repeats this line two dozen times; the reread logs the count.
        ++external_change_burst_count_;
        schedule_json_reread();
        schedule_zcolor_query("external_change_zcolor");
        return false;
    }

    // The plugin's macro is gone: stop writing to it.
    if (line.find("Unknown command:\"_IFS_VARS\"") != std::string::npos) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (has_ifs_vars_ || !ifs_macro_confirmed_missing_) {
            spdlog::warn("{} Klipper rejected _IFS_VARS as unknown command — "
                         "disabling has_ifs_vars_ for the session "
                         "(plugin macro not loaded)",
                         backend_log_tag());
            demote_ifs_vars_locked();
            ifs_macro_confirmed_missing_ = true;
        }
        return false;
    }
    return false;
}

bool AmsBackendAd5xIfs::apply_color_menu_slot_row(const std::string& line) {
    // The number in front sets a lane's row apart from the other buttons. RUN_ZCOLOR only shows, so
    // the row is a reading and not a command.
    static const helix::Regex slot_row_re(
        R"(action:prompt_button\s+(\d+)\s*:[^|]*\|\s*RUN_ZCOLOR\b)");
    helix::RegexMatch rm;
    if (!helix::regex_search(line, rm, slot_row_re))
        return false;

    static const helix::Regex slot_re(R"(SLOT=(\d+))");
    static const helix::Regex type_re(R"(TYPE=([^\s|]+))");
    static const helix::Regex hex_re(R"(HEX=([0-9A-Fa-f]{6}))");
    helix::RegexMatch sm;
    if (!helix::regex_search(line, sm, slot_re))
        return false;
    // They have to agree, or this is a menu we do not know.
    if (rm[1].str() != sm[1].str())
        return false;

    const int slot0 = std::atoi(sm[1].str().c_str()) - 1; // zmod SLOT is 1-based
    if (!valid_slot(slot0))
        return false;

    helix::RegexMatch tm;
    helix::RegexMatch hm;
    // TYPE=? names no material.
    const bool has_type =
        helix::regex_search(line, tm, type_re) && !helix::zmod_color::is_unset_type(tm[1].str());
    const bool has_hex = helix::regex_search(line, hm, hex_re);
    if (!has_type && !has_hex)
        return false;

    std::string hex;
    if (has_hex) {
        hex = hm[1].str();
        for (auto& c : hex) {
            c = static_cast<char>(toupper(c));
        }
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto idx = static_cast<size_t>(slot0);
        const bool same =
            (!has_type || materials_[idx] == tm[1].str()) && (!has_hex || colors_[idx] == hex);
        if (same)
            return false; // Nothing moved — the common case on a re-render.

        if (has_type)
            materials_[idx] = tm[1].str();
        if (has_hex)
            colors_[idx] = hex;

        spdlog::info("{} Slot {} refreshed from COLOR-menu row (material='{}' color='{}')",
                     backend_log_tag(), slot0, materials_[idx], colors_[idx]);

        // A reading: the baselines are left to the change checks, which update the record.
        update_slot_from_state(slot0);
    }
    emit_event(kEventSlotChanged, std::to_string(slot0));
    return true;
}

void AmsBackendAd5xIfs::register_zcolor_listener() {
    if (!client_)
        return;

    static const std::string handler_name = "ifs_zcolor_watcher";
    auto token = lifetime_.token();

    client_->register_method_callback(
        "notify_gcode_response", handler_name, [this, token](const json& msg) {
            std::string line;
            if (const std::string* first = helix::first_gcode_response_param(msg)) {
                line = *first;
            } else if (msg.is_array() && !msg.empty() && msg[0].is_string()) {
                line = msg[0].get<std::string>();
            } else {
                return;
            }

            // Filtered here because this fires for every console line, hundreds a second in a busy
            // print. zcolor_query_active_ is set before our query is sent, so no line of its answer
            // is missed.
            const bool query_active = zcolor_query_active_.load(std::memory_order_acquire);
            const bool is_zcolor_token = (line.find("RUN_ZCOLOR") != std::string::npos ||
                                          line.find("CHANGE_ZCOLOR") != std::string::npos);
            const bool is_extruder_commit = (line.find("Extruder:") != std::string::npos);
            const bool is_unknown_ifs_vars =
                (line.find("Unknown command:\"_IFS_VARS\"") != std::string::npos);
            const bool is_phase_token = (line.find("Heating the nozzle to") != std::string::npos ||
                                         line.find("Unloading filament") != std::string::npos ||
                                         line.find("Loading filament") != std::string::npos);
            if (!query_active && !is_zcolor_token && !is_unknown_ifs_vars && !is_phase_token &&
                !is_extruder_commit) {
                return;
            }

            token.defer("Ad5xIfsBackend::zcolor_listener_apply",
                        [this, line = std::move(line)]() mutable { on_gcode_response_line(line); });
        });
}

void AmsBackendAd5xIfs::register_klippy_ready_listener() {
    if (!client_)
        return;

    // Only now can Z-Mod answer GET_ZCOLOR.
    static const std::string handler_name = "ifs_klippy_ready_watcher";
    auto token = lifetime_.token();

    client_->register_method_callback(
        "notify_klippy_ready", handler_name, [this, token](const json& /*msg*/) {
            token.defer("Ad5xIfsBackend::klippy_ready_apply", [this]() {
                spdlog::info("{} notify_klippy_ready — scheduling GET_ZCOLOR SILENT=1",
                             backend_log_tag());
                // The plugin may have come or gone with the restart.
                recheck_ifs_vars_macro();
                schedule_json_reread();
                schedule_zcolor_query("reconnect_macro_check");
            });
        });
}

void AmsBackendAd5xIfs::recheck_ifs_vars_macro() {
    if (!client_)
        return;

    auto token = lifetime_.token();
    client_->send_jsonrpc(
        "printer.objects.query",
        json_util::objects_params(json_util::null_object({"gcode_macro _ifs_vars"})),
        [this, token](const json& response) {
            // An empty dict is Klipper's answer for a missing object.
            bool macro_exists = false;
            json macro_status;
            if (const json* status = json_util::find_path(response, "result", "status")) {
                const json* ifs_vars = json_util::find_object(*status, "gcode_macro _ifs_vars");
                macro_exists = ifs_vars && !ifs_vars->empty();
                // Not subscribed to, so this and the first query are the only reads of its settings
                // (#1250).
                if (macro_exists) {
                    macro_status = *ifs_vars;
                }
            }
            token.defer("Ad5xIfsBackend::recheck_macro_apply",
                        [this, macro_exists, macro_status = std::move(macro_status)]() {
                            const auto macro = ad5x::parse_ifs_vars_macro(macro_status);
                            std::lock_guard<std::mutex> lock(mutex_);
                            if (macro_exists) {
                                if (macro) {
                                    apply_ifs_vars_macro_locked(*macro);
                                }
                                if (ifs_macro_confirmed_missing_) {
                                    spdlog::info(
                                        "{} _IFS_VARS macro now present (post FIRMWARE_RESTART) — "
                                        "re-enabling save_variables tool-mapping reads",
                                        backend_log_tag());
                                    ifs_macro_confirmed_missing_ = false;
                                }
                            } else {
                                apply_ifs_vars_macro_absent_locked();
                            }
                        });
        });
}

void AmsBackendAd5xIfs::unregister_moonraker_listeners() {
    if (!client_)
        return;
    client_->unregister_method_callback("notify_gcode_response", "ifs_zcolor_watcher");
    client_->unregister_method_callback("notify_klippy_ready", "ifs_klippy_ready_watcher");
    client_->unregister_method_callback("notify_klippy_ready", kLaneWriterReadyHandler);
    helix::unsubscribe_vendor_state(*client_, "ifs_vendor_state");
}

void AmsBackendAd5xIfs::schedule_json_reread() {
    if (reread_pending_.exchange(true))
        return;

    auto token = lifetime_.token();

    helix::http::HttpExecutor::fast().submit([this, token, cancel = debounce_cancel_]() {
        if (!debounce_wait(cancel, std::chrono::seconds(2)))
            return;

        token.defer("Ad5xIfsBackend::reread_apply", [this]() {
            reread_pending_.store(false);
            const int edits = external_change_burst_count_;
            const int renders = menu_render_burst_count_;
            external_change_burst_count_ = 0;
            menu_render_burst_count_ = 0;
            if (edits > 0 || renders > 0) {
                spdlog::debug("{} Re-reading Adventurer5M.json + querying zcolor after {} "
                              "external colour edit(s) and {} colour-menu render line(s)",
                              backend_log_tag(), edits, renders);
            } else {
                spdlog::debug("{} Re-reading Adventurer5M.json after external change",
                              backend_log_tag());
            }
            read_adventurer_json();
        });
    });
}

void AmsBackendAd5xIfs::schedule_zcolor_query(const char* reason) {
    // The module has neither command.
    if (ifs_module_live_.load()) {
        return;
    }
    if (!zcolor_silent_supported_.load() && !ifs_status_ports_seen_.load()) {
        // Ports come with IFS_STATUS, so that goes on even without GET_ZCOLOR SILENT (#981).
        return;
    }
    zcolor_schedule_count_.fetch_add(1, std::memory_order_relaxed);
    zcolor_query_reason_pending_ = reason;
    // A refresh is wanted.
    zcolor_query_pending_.store(true);

    if (zcolor_schedule_armed_.exchange(true)) {
        return;
    }
    zcolor_worker_submit_count_.fetch_add(1, std::memory_order_relaxed);

    auto token = lifetime_.token();
    helix::http::HttpExecutor::fast().submit([this, token, cancel = debounce_cancel_]() {
        if (!debounce_wait(cancel, std::chrono::milliseconds(500)))
            return;

        // First, so a trigger from here on starts another.
        token.defer("Ad5xIfsBackend::zcolor_debounce_apply", [this]() {
            zcolor_schedule_armed_.store(false);
            if (!zcolor_query_pending_.exchange(false)) {
                return; // Another worker (or finalize) already claimed this refresh.
            }
            query_zcolor_silent();
        });
    });
}

void AmsBackendAd5xIfs::query_zcolor_silent() {
    if (ifs_module_live_.load())
        return;
    if (!api_)
        return;
    const bool silent = zcolor_silent_supported_.load();
    if (!silent && !ifs_status_ports_seen_.load())
        return;
    if (zcolor_query_active_.exchange(true)) {
        // Asked again when this one is finished.
        zcolor_query_pending_.store(true);
        spdlog::debug("{} GET_ZCOLOR SILENT=1 already in flight, deferring", backend_log_tag());
        return;
    }

    zcolor_query_reason_active_ = zcolor_query_reason_pending_;

    {
        std::lock_guard<std::mutex> lock(zcolor_buffer_mutex_);
        zcolor_response_buffer_.clear();
    }

    auto token = lifetime_.token();

    // Its answer is JSON in the same buffer: the seated lane, also while idle, and each port. It
    // works on a Z-Mod whose GET_ZCOLOR opens a dialog.
    execute_gcode("IFS_STATUS");

    if (!silent) {
        // No callback will end this one.
        spdlog::debug("{} Querying IFS_STATUS only (SILENT demoted)", backend_log_tag());
        helix::http::HttpExecutor::fast().submit([this, token, cancel = debounce_cancel_]() {
            if (!debounce_wait(cancel, std::chrono::milliseconds(500)))
                return;
            token.defer("Ad5xIfsBackend::ifs_status_finalize_apply",
                        [this]() { finalize_zcolor_response(); });
        });
        return;
    }

    spdlog::debug("{} Querying GET_ZCOLOR SILENT=1", backend_log_tag());
    // Silent: behind a stalled IFS command this times out, and the user already has that command's
    // own error.
    api_->execute_gcode(
        "GET_ZCOLOR SILENT=1",
        [this, token, cancel = debounce_cancel_]() {
            // The answer's lines come through the listener, so they get a moment to arrive.
            helix::http::HttpExecutor::fast().submit([this, token, cancel]() {
                if (!debounce_wait(cancel, std::chrono::milliseconds(500)))
                    return;
                token.defer("Ad5xIfsBackend::zcolor_finalize_apply",
                            [this]() { finalize_zcolor_response(); });
            });
        },
        [this, token](const MoonrakerError& err) {
            token.defer("Ad5xIfsBackend::zcolor_query_err", [this, msg = err.message]() {
                spdlog::warn("{} GET_ZCOLOR SILENT=1 failed: {}", backend_log_tag(), msg);
                zcolor_query_active_.store(false);
            });
        },
        /*timeout_ms=*/0, /*silent=*/true, /*on_queued=*/nullptr,
        // Nothing is shown here, so the console copy of a real refusal must be
        // (rpc_error_policy.h).
        /*caller_surfaces_errors=*/false);
}

void AmsBackendAd5xIfs::finalize_zcolor_response() {
    std::vector<std::string> lines;
    {
        std::lock_guard<std::mutex> lock(zcolor_buffer_mutex_);
        lines.swap(zcolor_response_buffer_);
    }
    zcolor_query_active_.store(false);

    if (!lines.empty()) {
        auto result = ad5x::parse_zcolor_silent(lines);
        if (result.ifs_available) {
            note_ifs_available(*result.ifs_available);
        }
        if (result.ifs_chan.has_value()) {
            std::string ports_str;
            if (result.ifs_ports) {
                for (bool p : *result.ifs_ports) {
                    ports_str += ports_str.empty() ? "[" : ", ";
                    ports_str += p ? "true" : "false";
                }
                ports_str += "]";
            }
            spdlog::info("{} IFS_STATUS trigger={} Chan={} State={} Ports={}", backend_log_tag(),
                         zcolor_query_reason_active_, *result.ifs_chan,
                         result.ifs_state.value_or(-1), ports_str);
        }
        apply_zcolor_result(result);
    } else {
        spdlog::debug("{} GET_ZCOLOR SILENT=1 returned no lines", backend_log_tag());
    }

    if (zcolor_query_pending_.exchange(false)) {
        spdlog::debug("{} Re-querying GET_ZCOLOR SILENT=1 (trigger fired during last query)",
                      backend_log_tag());
        zcolor_query_reason_pending_ = "requeue_pending";
        query_zcolor_silent();
    }
}

void AmsBackendAd5xIfs::apply_zcolor_result(const ZColorSilentResult& result) {
    // An offline IFS repeats what it read before the link dropped.
    if (!ifs_available_.load() && (result.ifs_ports || result.ifs_chan)) {
        ZColorSilentResult live = result;
        live.ifs_ports.reset();
        live.ifs_chan.reset();
        apply_zcolor_result(live);
        return;
    }
    if (result.ifs_ports && ifs_ports_stale_.exchange(false)) {
        apply_zcolor_result(result);
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (int i = 0; i < port_count_.load(); ++i) {
                update_slot_from_state(i);
            }
        }
        spdlog::info("{} IFS port reading landed after the outage: lanes live again",
                     backend_log_tag());
        emit_event(EVENT_STATE_CHANGED);
        return;
    }
    // First: everything below is indexed by it.
    if (result.port_count) {
        bool regrouped = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            regrouped = apply_port_count_locked(*result.port_count);
        }
        if (regrouped) {
            emit_event(EVENT_STATE_CHANGED);
        }
    }

    // Before the returns below, which a GET_ZCOLOR dialog takes.
    if (result.ifs_chan.has_value()) {
        bool chan_changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const int chan = *result.ifs_chan; // 1-based, 0 = none

            // Chan also names a lane that was only ejected or picked in the menu, and taking that
            // for seated would let the real one be ejected cold and ground (#1065). So a lane this
            // same frame reads empty is not believed. Only this frame's Ports count: port_presence_
            // lags a fresh load.
            // One exception: the lane both pointers name, with the head switch loaded, stays
            // seated. The tail of its spool has passed the port and still prints.
            const auto lane_present = [&](int slot0) -> bool {
                if (!valid_slot(slot0))
                    return false;
                if (result.ifs_ports.has_value())
                    return frame_port_present(result, slot0 + 1).value_or(false);
                return port_presence_[static_cast<size_t>(slot0)];
            };

            // Eject-stale rejection (#1065) trusts ONLY this frame's Ports
            // snapshot — never the last-known port_presence_, which lags and would
            // wrongly reject a freshly-seated Chan on a frame that carried no Ports
            // reading (the plugin path applies Chan without Ports).
            // The one lane both pointers name, with the head switch reading filament, is the
            // seated lane even when its port reads empty: the tail of a spool has cleared the
            // port sensor and still sits in the toolhead, and the lane prints. It only keeps a
            // lane already seated (or remembered across a reboot): a cold-ejected lane the
            // sticky FFMInfo.channel still names must not take the seat.
            const bool tail_at_head =
                chan > 0 && chan == ffm_channel_ && head_switch_seen_ && head_switch_present_ &&
                (seated_chan_ == chan || persisted_seated_slot_ == std::optional<int>(chan - 1));
            const bool chan_lane_empty =
                !tail_at_head && valid_port(chan) &&
                (frame_port_present(result, chan) == false ||
                 eject_hold_[static_cast<size_t>(chan - 1)] == EjectHold::Running);

            // FFMInfo.channel is read every few seconds, so just after a load it still names the
            // lane before.
            const bool ffm_lane_empty =
                !tail_at_head &&
                (valid_port(ffm_channel_) && frame_port_present(result, ffm_channel_) == false);

            // FFMInfo.channel is the firmware's own record of the lane at the toolhead and outranks
            // Chan. It outlives an eject, so a head switch that reads empty overrules it; the
            // motion sensor may not, since it reads empty on a loaded idle lane (#1065).
            const bool head_empty_authoritative = head_switch_seen_ && !head_switch_present_;
            // The module keeps its own record across restarts, and Chan 0 with a loaded head is its
            // normal idle state (#1897).
            const bool module_record = module_owns_seated_lane_locked();
            if (module_record) {
                if (seated_chan_ != *module_loaded_) {
                    spdlog::debug("{} Seated lane from module ifs_loaded={} (active_channel={})",
                                  backend_log_tag(), *module_loaded_, chan);
                }
                seated_chan_ = *module_loaded_;
            } else if (ffm_channel_ > 0 && head_empty_authoritative) {
                if (seated_chan_ != 0) {
                    spdlog::debug("{} FFMInfo.channel={} rejected as seated: toolhead switch "
                                  "reads empty (sticky/stale channel, #1065 row 28); clearing "
                                  "seated_chan_ (was {})",
                                  backend_log_tag(), ffm_channel_, seated_chan_);
                }
                seated_chan_ = 0;
            } else if (ffm_channel_ > 0 && !ffm_lane_empty) {
                if (seated_chan_ != ffm_channel_ || chan != ffm_channel_) {
                    spdlog::debug("{} Seated lane from FFMInfo.channel={} (IFS_STATUS Chan={} {})",
                                  backend_log_tag(), ffm_channel_, chan,
                                  chan == ffm_channel_ ? "agrees" : "diverges — Chan ignored");
                }
                seated_chan_ = ffm_channel_;
            } else if (chan_lane_empty) {
                spdlog::debug("{} IFS_STATUS Chan={} ignored as seated: lane empty this "
                              "frame (eject-engaged stale channel); keeping seated_chan_={}",
                              backend_log_tag(), chan, seated_chan_);
            } else if (chan == 0 && !seated_resolved_since_boot_ && head_filament_ &&
                       persisted_seated_slot_.has_value() &&
                       lane_present(*persisted_seated_slot_)) {
                // After a power cycle the firmware names no lane (#1065). The head is loaded and
                // the remembered lane still holds filament, so it is that one.
                const int restored = *persisted_seated_slot_ + 1;
                if (seated_chan_ != restored) {
                    spdlog::info("{} Cold-boot: Chan=0 with head loaded; restoring remembered "
                                 "seated lane (slot {})",
                                 backend_log_tag(), *persisted_seated_slot_);
                }
                seated_chan_ = restored;
            } else {
                seated_chan_ = chan;
            }

            // From here on a Chan of 0 means nothing is seated. A stale FFMInfo.channel does not
            // settle that.
            if ((ffm_channel_ > 0 && !ffm_lane_empty) || (chan > 0 && !chan_lane_empty) ||
                (chan == 0 && !head_filament_)) {
                seated_resolved_since_boot_ = true;
            }

            // Written only when it changes: this runs with every status frame.
            if (module_record) {
                sync_remembered_lane_to_module_locked();
            } else if (seated_chan_ > 0) {
                const int seated_slot0 = seated_chan_ - 1;
                if (persisted_seated_slot_ != std::optional<int>(seated_slot0)) {
                    persisted_seated_slot_ = seated_slot0;
                    persist_seated_slot_locked(seated_slot0);
                }
            } else if (((chan == 0 && !head_filament_) || head_empty_authoritative) &&
                       persisted_seated_slot_.has_value()) {
                persisted_seated_slot_.reset();
                persist_seated_slot_locked(-1);
            }

            log_seated_state_locked("apply_zcolor");

            // The IFS's own sensors, the authority on presence except where the plugin publishes
            // them one by one (#981).
            if (result.ifs_ports.has_value() && !has_per_port_sensors_) {
                ifs_status_ports_seen_.store(true);
                const auto& ports = *result.ifs_ports;
                const int reported = std::min(port_count(), static_cast<int>(ports.size()));
                for (int i = 0; i < reported; ++i) {
                    const auto idx = static_cast<size_t>(i);
                    if (eject_holds_reading_locked(idx, ports[idx]) ||
                        port_presence_[idx] == ports[idx]) {
                        continue;
                    }
                    const bool was_present = port_presence_[idx];
                    port_presence_[idx] = ports[idx];
                    note_presence_transition_locked(i, was_present, ports[idx]);
                    chan_changed = true;
                    // The record stays: the same spool put back keeps its assignment (#1071).
                    if (was_present && !ports[idx]) {
                        spdlog::info("{} Slot {} went empty (IFS_STATUS Ports) — "
                                     "retaining the Spoolman link (#1071)",
                                     backend_log_tag(), i);
                    }
                }
            }

            if (!has_ifs_vars_) {
                // seated_chan_, not the raw Chan, which was checked above.
                int new_active_tool =
                    (seated_chan_ > 0) ? find_first_tool_for_port(seated_chan_) : -1;
                if (active_tool_ != new_active_tool) {
                    active_tool_ = new_active_tool;
                    chan_changed = true;
                }
                int prev_slot = system_info_.current_slot;
                recompute_current_slot_locked();
                if (system_info_.current_slot != prev_slot) {
                    chan_changed = true;
                }
            }

            // Before the slots are updated, so none shows loaded for a moment.
            if (derive_head_loaded_from_summary_locked(result)) {
                chan_changed = true;
            }

            if (chan_changed) {
                for (int i = 0; i < port_count(); ++i) {
                    update_slot_from_state(i);
                }
            }
        } // release lock before emit_event (which also takes mutex_)

        if (chan_changed) {
            emit_event(EVENT_STATE_CHANGED);
        }
    }

    if (!result.is_prompt_fallback && result.saw_silent_content) {
        zcolor_silent_confirmed_.store(true);
    }

    if (result.is_prompt_fallback) {
        // Once a silent answer has been seen, a dialog is the user's own menu (#981).
        if (!zcolor_silent_confirmed_.load() && zcolor_silent_supported_.exchange(false)) {
            spdlog::warn("{} zmod returned a prompt dialog for GET_ZCOLOR SILENT=1 — "
                         "old zmod, falling back to Adventurer5M.json polling",
                         backend_log_tag());
        }
        return;
    }

    if (!result.saw_valid_response) {
        // Perhaps an incomplete answer: presence stays.
        spdlog::debug("{} GET_ZCOLOR SILENT=1 yielded no recognisable content, "
                      "skipping apply",
                      backend_log_tag());
        return;
    }

    if (result.is_old_format) {
        spdlog::debug("{} GET_ZCOLOR SILENT=1 returned no /HEX segments "
                      "(pre-ad2802ab zmod) — presence only, colors from JSON",
                      backend_log_tag());
    }

    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (int i = 0; i < port_count(); ++i) {
            const auto idx = static_cast<size_t>(i);
            const auto& parsed = result.slots[idx];
            const bool loaded = parsed.has_value();

            // This list goes by the lanes' colors, which outlive an eject, so any real port reading
            // outranks it (#1065).
            if (!has_per_port_sensors_ && !result.ifs_ports.has_value() &&
                !ifs_status_ports_seen_.load() && !eject_holds_reading_locked(idx, loaded) &&
                port_presence_[idx] != loaded) {
                const bool was_present = port_presence_[idx];
                // This view keeps an ejected lane's color, so it proves no leftover.
                const bool sensor_edge = eject_hold_[idx] == EjectHold::None;
                port_presence_[idx] = loaded;
                note_presence_transition_locked(i, was_present, loaded, sensor_edge);
                changed = true;

                if (was_present && !loaded) {
                    spdlog::info("{} Slot {} went empty (GET_ZCOLOR present->absent) "
                                 "— retaining the Spoolman link (#1071)",
                                 backend_log_tag(), i);
                }
            }

            if (!loaded || result.is_old_format) {
                continue;
            }
            if (!parsed->hex.empty() && colors_[idx] != parsed->hex) {
                colors_[idx] = parsed->hex;
                changed = true;
            } else if (parsed->no_color && !colors_[idx].empty() && colors_[idx] != "808080") {
                // A color taken back; a slot never read stays unread.
                colors_[idx] = "808080";
                changed = true;
            }
            if (!parsed->material.empty() && materials_[idx] != parsed->material) {
                materials_[idx] = parsed->material;
                changed = true;
            }
        }

        // Chan, where there is one, has already set this: it stays on the seated lane while this
        // line says None. A plugin states the tool itself.
        if (!has_ifs_vars_ && !result.ifs_chan.has_value()) {
            int new_active_tool = -1;
            if (result.extruder_slot.has_value()) {
                int port = *result.extruder_slot + 1;
                new_active_tool = find_first_tool_for_port(port);
            }
            if (active_tool_ != new_active_tool) {
                active_tool_ = new_active_tool;
                recompute_current_slot_locked();
                changed = true;
            }
        }

        // For an answer without Chan.
        if (derive_head_loaded_from_summary_locked(result)) {
            changed = true;
        }

        if (changed) {
            for (int i = 0; i < port_count(); ++i) {
                update_slot_from_state(i);
            }
        }
    } // release lock before emit_event (which also takes mutex_)

    if (changed) {
        emit_event(EVENT_STATE_CHANGED);
    }
}

void AmsBackendAd5xIfs::clear_head_loaded_after_unload_locked() {
    if (head_filament_) {
        head_filament_ = false;
        system_info_.filament_loaded = false;
    }
}

bool AmsBackendAd5xIfs::derive_head_loaded_from_summary_locked(const ZColorSilentResult& result) {
    if (!result.saw_extruder_summary) {
        return false;
    }

    if (result.extruder_slot.has_value()) {
        // Also corrects the motion sensor, which reads empty on a loaded idle lane.
        if (!head_filament_) {
            head_filament_ = true;
            system_info_.filament_loaded = true;
            return true;
        }
        return false;
    }

    // Said after an unload, but on some firmware also after a runout or a print's end with filament
    // still in the head (#995). Clearing it then would leave the filament with no Unload and offer
    // a Load onto it.
    if (!head_filament_) {
        return false;
    }
    const bool seated_port_present =
        valid_port(seated_chan_) && port_presence_[static_cast<size_t>(seated_chan_ - 1)];
    if (seated_port_present) {
        spdlog::debug("{} Extruder:None with seated lane {} still present — keeping "
                      "head-loaded (post-runout/seated; deferring to the head sensor) (#995)",
                      backend_log_tag(), seated_chan_);
        return false;
    }
    head_filament_ = false;
    system_info_.filament_loaded = false;
    return true;
}

} // namespace helix

#endif // HELIX_HAS_IFS
