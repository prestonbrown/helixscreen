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

/// This frame's presence reading for 1-based @p port, nullopt when the frame
/// carries no Ports array or the array stops short of the port.
[[nodiscard]] std::optional<bool> frame_port_present(const ad5x::ZColorSilentResult& result,
                                                     int port) {
    if (!result.ifs_ports || port < 1 || static_cast<size_t>(port) > result.ifs_ports->size()) {
        return std::nullopt;
    }
    return (*result.ifs_ports)[static_cast<size_t>(port - 1)];
}

} // namespace

bool AmsBackendAd5xIfs::on_gcode_response_line(const std::string& line) {
    // Lines arriving while our own GET_ZCOLOR is in flight belong to that
    // response — buffer them and DO NOT treat as external triggers. zmod's
    // GET_ZCOLOR macro body itself echoes RUN_ZCOLOR/CHANGE_ZCOLOR tokens;
    // without this guard the listener self-feeds another schedule_zcolor_query
    // on every response, producing a 2-4 Hz spam loop on the gcode console.
    if (zcolor_query_active_.load()) {
        std::lock_guard<std::mutex> lock(zcolor_buffer_mutex_);
        zcolor_response_buffer_.push_back(line);
        return true;
    }

    // Phase-tracker corroboration (SECONDARY — never load-bearing). The
    // firmware emits exact phase markers we parse for the heat target and the
    // op direction *early*, before the extruder/sensor signals confirm them.
    // The temp+sensor path alone drives the full sequence; these strings only
    // refine the target number and disambiguate direction. English wording
    // varies across forks, so a miss is harmless.
    //
    // NOTE: register_zcolor_listener()'s bg-side pre-filter must admit these
    // tokens too (keep in sync — see the comment block there).
    bool phase_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_tracker_.active) {
            static const helix::Regex heat_re(R"(Heating the nozzle to\s+(\d+))");
            helix::RegexMatch m;
            if (helix::regex_search(line, m, heat_re)) {
                int degrees = std::atoi(m[1].str().c_str());
                if (degrees > 0) {
                    set_phase_heat_target_locked(helix::temperature_rules::degrees_to_deci(degrees),
                                                 last_extruder_temp_deci_);
                    spdlog::debug("{} Phase: RESPOND heat target {}°C", backend_log_tag(), degrees);
                    phase_changed = apply_phase_action_locked();
                }
            } else if (line.find("Unloading filament") != std::string::npos) {
                // In a swap this is the first half of the load it was sent as,
                // and that load's own answer has to end it.
                if (!phase_tracker_.swap_expected) {
                    phase_tracker_.is_unload = true;
                    phase_changed = apply_phase_action_locked();
                }
            } else if (line.find("Loading filament") != std::string::npos) {
                phase_tracker_.is_unload = false;
                phase_changed = apply_phase_action_locked();
            }
        }
    }
    // Lock released — publish the synthesized phase transition so the UI's
    // ams_action subject + step tracker advance immediately (lock contract:
    // emit_event must run with mutex_ NOT held).
    if (phase_changed) {
        emit_event(EVENT_STATE_CHANGED);
    }

    // External-unload presence resurrection. When the user unloads (or loads)
    // a lane via zmod's OWN color macro (AD5X LCD / Mainsail), the console
    // stream carries NO RUN_ZCOLOR / CHANGE_ZCOLOR token, so the branch below
    // never fires and the emptied lane keeps showing loaded. zmod's
    // _SET_EXTRUDER_SLOT (zmod_color.py cmd_SET_EXTRUDER_SLOT) emits a bare
    //     Extruder: <N>
    // via respond_raw at the channel-commit step near the END of the
    // operation — the captured live sequence ends with
    // "Extruder: 3" / "Setting active filament T99" / "Enable IFS". We key off
    // that line to schedule one GET_ZCOLOR refresh so the now-empty lane
    // updates.
    //
    // Why THIS token and not the others in the sequence:
    //   - "Setting active filament T", "Enable IFS", "Filament ABSENT in
    //     extruder" are all LOCALIZED by zmod (ru: "Включаю IFS", "Указываю
    //     активный пруток T", "Пруток ОТСУСТВУЕТ в экструдере") — a ru user
    //     would never hit them.
    //   - "Extruder: <N>" is an un-localized f-string and is the channel-commit
    //     marker, so it doubles as a clean terminal signal.
    //   - The literal IN_ZCOLOR token only appears in the dialog button
    //     DEFINITION echo ("action:prompt_button Unload|IN_ZCOLOR ...") at
    //     prompt-render time, NOT when the unload runs — watching it would
    //     false-fire on dialog-open and still miss the real unload.
    //
    // The match is STRICT — bare "Extruder: <int>" only. Both the GET_ZCOLOR
    // SILENT header ("Extruder: ... | IFS: True") and the interactive prompt
    // ("action:prompt_text Extruder: ... | IFS:") carry a " | IFS:" suffix, and
    // per-slot rows look like "3: PLA/HEX"; none match the bare form. Combined
    // with the zcolor_query_active_ early-return guard above (which buffers our
    // own in-flight query echoes), this keeps the self-feedback spam
    // loop closed: GET_ZCOLOR never emits a bare "Extruder: N", so a re-read
    // can't re-trigger itself.
    //
    // Self-trigger note: HelixScreen's own SET_EXTRUDER_SLOT (set_active_tool)
    // also produces a bare "Extruder: N". Re-reading after a Helix-initiated
    // tool change is harmless and desirable (fresh state); schedule_zcolor_query
    // is debounced + idempotent, so it collapses to one query either way.
    static const helix::Regex extruder_commit_re(R"(^\s*(?://\s*)?Extruder:\s*\d+\s*$)");
    if (helix::regex_search(line, extruder_commit_re)) {
        spdlog::debug("{} Detected external channel commit ('{}') in gcode stream — "
                      "scheduling GET_ZCOLOR to resurrect presence",
                      backend_log_tag(), line);
        schedule_zcolor_query("external_extruder_commit");
        return false;
    }

    // NOTE: register_zcolor_listener() has a bg-side pre-filter that drops
    // every line not containing one of these tokens (and not buffering for
    // an active query). If you add a new trigger here, update that filter
    // too — otherwise the new token will be silently dropped before it
    // reaches this function on heavy-print response streams.
    if (line.find("RUN_ZCOLOR") != std::string::npos ||
        line.find("CHANGE_ZCOLOR") != std::string::npos) {
        // Menu-definition echo vs. executed command (#1065).
        // zmod renders every COLOR dialog by echoing its buttons down the
        // console as `// action:prompt_button <label>|<gcode>|<hex>`, or in the
        // older form `<label>|<gcode>|<style>|<hex>`.
        // Those payloads are the menu's OFFER LIST, not a record of anything
        // the firmware did — the "Select color" grid alone carries 24 distinct
        // CHANGE_ZCOLOR candidates. Running them through the extractor below
        // applies all 24 in sequence, so the slot ends up on the LAST swatch
        // (#161616) and the last material in the whitelist (PETG-CF) until the
        // confirming GET_ZCOLOR corrects it ~1s later: a visible flicker,
        // a false external-edit delta, and a lane_data write per
        // phantom apply (25 server.database.post_item requests queued in 300ms
        // on a 473MB MIPS AD5X). 87 echoed buttons produced 162 phantom applies
        // in a two-minute session.
        //
        // A real edit — the AD5X LCD, Mainsail, zmod's own macro, or the native
        // screen's RESPOND MSG="…" re-echo — never carries the action:prompt_
        // prefix, so the synchronous extraction is untouched.
        if (line.find("action:prompt_") != std::string::npos) {
            // One shape IS load-bearing: the root menu's per-slot rows are a
            // four-slot firmware snapshot, and the freshest one in the stream.
            apply_color_menu_slot_row(line);
            ++menu_render_burst_count_;
            schedule_json_reread();
            schedule_zcolor_query("color_menu_render");
            return false;
        }

        // A CHANGE_ZCOLOR in the gcode stream is always a DELIBERATE external
        // edit: HelixScreen persists colors by writing Adventurer5M.json directly
        // and never emits CHANGE_ZCOLOR, so this command can only originate from
        // the AD5X LCD, Mainsail, or zmod's COLOR/material macro. The firmware
        // holds colour and type, so the edit is the lane's new truth (#981): it
        // lands in colors_/materials_ below and the record follows it.
        //
        // TYPE=/HEX= extraction (#1065): the
        // CHANGE_ZCOLOR token carries the user's intent at emission time:
        //   CHANGE_ZCOLOR SLOT=N [TYPE=<material>] [HEX=<rgb>]
        // Both parameters are OPTIONAL — zmod's "Change color" menu button omits
        // HEX= (keeps current color, sets TYPE) and vice versa. The follow-up
        // GET_ZCOLOR SILENT=1 query is otherwise the only path to refresh
        // colors_/materials_, but it queues on Klipper's serial gcode line
        // behind any running IFS op (INSERT_PRUTOK_IFS, IFS_F11 eject, even
        // unrelated long macros) and can take 1-3 minutes to return — or hit
        // the 60s RPC timeout and miss entirely. A user reads that lag as
        // "Failed to update material type".
        // Extracting TYPE=/HEX= directly from the gcode makes the refresh
        // synchronous and lets GET_ZCOLOR degrade to a confirming no-op.
        if (line.find("CHANGE_ZCOLOR") != std::string::npos) {
            static const helix::Regex slot_re(R"(SLOT=(\d+))");
            // Match TYPE= up to the next whitespace, a '|', or end of string.
            // zmod's stock whitelist is single-token (PLA, PLA-CF, PETG, PETG-CF,
            // SILK, ABS, TPU), and custom [zmod_ifs] filament_<NAME> entries are
            // single-word by construction. No quoted/multiword form exists.
            //
            // The '|' stop is load-bearing: zmod's prompt-render macro echoes the
            // per-slot buttons as RESPOND action:prompt_button lines whose payload
            // is `label|gcode|color|hex`, e.g.
            //   action:prompt_button Change color|CHANGE_ZCOLOR SLOT=4 TYPE=SILK|primary|F72224
            // Those lines contain the CHANGE_ZCOLOR substring, so they reach this
            // extractor, and a greedy `TYPE=(\S+)` captures `SILK|primary|F72224`,
            // poisoning materials_/last_firmware_material_ with the button
            // descriptor. The later clean GET_ZCOLOR read then sees a
            // `SILK|primary|F72224 -> SILK` delta and fires a spurious
            // sync_override_to_firmware_locked that pins a stale color into a
            // fresh auto-mirror override (#1065).
            // HEX= is already `{6}`-bounded so it stops at the '|' on its own.
            static const helix::Regex type_re(R"(TYPE=([^\s|]+))");
            // HEX= is exactly 6 hex digits in zmod output. Tolerate lowercase
            // (Mainsail console typing) — canonicalized to upper below.
            static const helix::Regex hex_re(R"(HEX=([0-9A-Fa-f]{6}))");
            helix::RegexMatch m;
            if (helix::regex_search(line, m, slot_re)) {
                // zmod SLOT is 1-based; overrides_ is 0-based.
                int slot0 = std::atoi(m[1].str().c_str()) - 1;

                // Extract optional TYPE= / HEX= payloads BEFORE taking the lock
                // (regex_search is the expensive part; do it once on the local
                // line string). empty optional == "not present in this gcode".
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
                    // Canonicalize to upper-case so the follow-up GET_ZCOLOR
                    // response (which parse_zcolor_silent also receives as
                    // upper-case) compares equal — avoiding a spurious
                    // "color changed" re-sync when the query finally returns.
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
                        // Apply the user's intent directly to the firmware-truth
                        // arrays. Baselines MUST advance too, so the next
                        // check_external_*_change observation (e.g. from a
                        // GET_ZCOLOR response or a parse_adventurer_json poll)
                        // compares equal and doesn't fire a redundant
                        // sync_override_to_firmware_locked round-trip.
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
                            // Don't advance the baseline on the off-chance the
                            // parse failed — the next GET_ZCOLOR poll will
                            // recover.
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
                        // The baselines moved above, so no later reading
                        // syncs the record: copy the edit into it here. Only a
                        // record that ALREADY exists: zmod floods the stream
                        // with echoed CHANGE_ZCOLOR button-definition lines on
                        // every prompt render, and creating a record on each
                        // would fabricate lane_data for slots nobody edited.
                        // Skip when no real firmware color baseline exists yet,
                        // so we don't pin black (0x000000) onto the record.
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
        // Count the detection rather than logging per line — zmod re-emits
        // CHANGE_ZCOLOR on every edit, so one user action floods the stream with
        // trigger lines (24 in a 3s window). schedule_*()
        // already coalesce the actual work; reread_apply logs a single
        // consolidated line carrying this count when the debounced re-read fires.
        ++external_change_burst_count_;
        schedule_json_reread();
        schedule_zcolor_query("external_change_zcolor");
        return false;
    }

    // Self-heal: Klipper/Kalico answer unrecognised commands with
    // `// Unknown command:"X"` (via gcode.cmd_default → respond_info). If
    // our own _IFS_VARS mirror writes come back rejected, the
    // lessWaste/bambufy macro isn't actually loaded even though
    // has_ifs_vars_ said it was — demote and latch missing so the rest of
    // the session takes the native-ZMOD path and stops echoing rejected
    // gcodes on every Adventurer5M.json poll.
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
    // Shape (zmod _ZCOLOR_MENU render, one per slot):
    //   // action:prompt_button 1: SILK|RUN_ZCOLOR SLOT=1 HEX=F330F9 TYPE=SILK|primary|F330F9
    // The `<n>: ` label prefix is what separates a slot row from the action
    // submenu's buttons (Load|IN_ZCOLOR …, Change color|CHANGE_ZCOLOR …), and
    // RUN_ZCOLOR is display-only — it never mutates firmware state, so a row
    // can be read as a snapshot with no risk of confusing it for a command.
    static const helix::Regex slot_row_re(
        R"(action:prompt_button\s+(\d+)\s*:[^|]*\|\s*RUN_ZCOLOR\b)");
    helix::RegexMatch rm;
    if (!helix::regex_search(line, rm, slot_row_re))
        return false;

    // Same token grammar as the CHANGE_ZCOLOR extractor: TYPE stops at the '|'
    // that begins the button's style/hex suffix, HEX is 6 digits.
    static const helix::Regex slot_re(R"(SLOT=(\d+))");
    static const helix::Regex type_re(R"(TYPE=([^\s|]+))");
    static const helix::Regex hex_re(R"(HEX=([0-9A-Fa-f]{6}))");
    helix::RegexMatch sm;
    if (!helix::regex_search(line, sm, slot_re))
        return false;
    // The label index and SLOT= must agree, or this isn't the row we think it
    // is (a localized or restyled menu, a future zmod layout). Bail rather than
    // write firmware-truth arrays from a line we don't actually understand.
    if (rm[1].str() != sm[1].str())
        return false;

    const int slot0 = std::atoi(sm[1].str().c_str()) - 1; // zmod SLOT is 1-based
    if (!valid_slot(slot0))
        return false;

    helix::RegexMatch tm;
    helix::RegexMatch hm;
    // TYPE=? names no material, so the row carries no type reading.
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

        // Deliberately does NOT pre-advance last_firmware_* the way the
        // CHANGE_ZCOLOR path does: this is a firmware READING, so it must flow
        // through check_external_*_change exactly as a GET_ZCOLOR response
        // would, refreshing the lane_data record. It is the same data the
        // debounced query returns, only ~500ms sooner.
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
            // BG THREAD: extract the line from the JSON envelope into a local;
            // no `this` access here.
            std::string line;
            if (const std::string* first = helix::first_gcode_response_param(msg)) {
                line = *first;
            } else if (msg.is_array() && !msg.empty() && msg[0].is_string()) {
                line = msg[0].get<std::string>();
            } else {
                return;
            }

            // BG-side pre-filter (queue-pressure economy): notify_gcode_response
            // fires for EVERY gcode console line — hundreds/sec on a busy print
            // with macros echoing. on_gcode_response_line only acts in two
            // cases: (a) `zcolor_query_active_` is set, in which case the line
            // is buffered as part of a GET_ZCOLOR SILENT=1 response, or (b) the
            // line contains the RUN_ZCOLOR / CHANGE_ZCOLOR token that signals
            // an externally-driven color change. Every other line is dropped on
            // the main thread. Move that filter to bg so non-matching lines
            // never hit the UpdateQueue.
            //
            // Race analysis: zcolor_query_active_ is std::atomic<bool>, set via
            // exchange(true) BEFORE api_->execute_gcode("GET_ZCOLOR SILENT=1")
            // is called (see query_zcolor_silent). Klipper guarantees gcode-
            // response ordering, so any response line emitted by the GET_ZCOLOR
            // macro body necessarily arrives on the WS thread AFTER the bg load
            // sees zcolor_query_active_ == true. Lines emitted before the macro
            // started can't be query-response lines and are correctly dropped
            // (matches main-thread behaviour: load() would also be false there
            // because the deferred lambda preserves arrival order via the
            // FIFO UpdateQueue).
            const bool query_active = zcolor_query_active_.load(std::memory_order_acquire);
            const bool is_zcolor_token = (line.find("RUN_ZCOLOR") != std::string::npos ||
                                          line.find("CHANGE_ZCOLOR") != std::string::npos);
            // External-unload presence resurrection: zmod's _SET_EXTRUDER_SLOT
            // emits a bare "Extruder: <N>" at the channel-commit step (no
            // RUN_ZCOLOR/CHANGE_ZCOLOR in the stream). Cheap substring admit
            // here; on_gcode_response_line applies the STRICT bare-form regex
            // so SILENT-response "Extruder: ... | IFS:" headers and per-slot
            // rows don't actually schedule. Keep this admit in sync with the
            // extruder_commit_re branch in on_gcode_response_line.
            const bool is_extruder_commit = (line.find("Extruder:") != std::string::npos);
            // Self-heal: if our _IFS_VARS mirror writes come back as
            // "Unknown command", the lessWaste/bambufy macro isn't actually
            // loaded — demote has_ifs_vars_ so we stop spamming the console.
            // The substring match (no leading `// `) handles both Klipper's
            // and Kalico's response framing.
            const bool is_unknown_ifs_vars =
                (line.find("Unknown command:\"_IFS_VARS\"") != std::string::npos);
            // Phase-tracker corroboration tokens (target temp + op direction).
            // String .find() on the LOCAL line only — no member access on the
            // bg thread. Must mirror the parse triggers in
            // on_gcode_response_line.
            const bool is_phase_token = (line.find("Heating the nozzle to") != std::string::npos ||
                                         line.find("Unloading filament") != std::string::npos ||
                                         line.find("Loading filament") != std::string::npos);
            if (!query_active && !is_zcolor_token && !is_unknown_ifs_vars && !is_phase_token &&
                !is_extruder_commit) {
                return;
            }

            // MAIN THREAD: on_gcode_response_line touches several member fields
            // (zcolor_query_active_, zcolor_buffer_mutex_, schedule_*).
            token.defer("Ad5xIfsBackend::zcolor_listener_apply",
                        [this, line = std::move(line)]() mutable { on_gcode_response_line(line); });
        });
}

void AmsBackendAd5xIfs::register_klippy_ready_listener() {
    if (!client_)
        return;

    // notify_klippy_ready fires on every klippy startup->ready transition (cold
    // boot once klippy finishes initialising, and after FIRMWARE_RESTART). This
    // is the point at which zmod has actually come online and GET_ZCOLOR
    // SILENT=1 can return per-slot state.
    static const std::string handler_name = "ifs_klippy_ready_watcher";
    auto token = lifetime_.token();

    client_->register_method_callback(
        "notify_klippy_ready", handler_name, [this, token](const json& /*msg*/) {
            // MAIN THREAD: schedule_* helpers spawn HttpExecutor work that
            // re-reads via api_; both rely on `this` being alive.
            token.defer("Ad5xIfsBackend::klippy_ready_apply", [this]() {
                spdlog::info("{} notify_klippy_ready — scheduling GET_ZCOLOR SILENT=1",
                             backend_log_tag());
                // Re-check macro existence: FIRMWARE_RESTART can change which
                // gcode_macros are loaded (e.g. user uninstalls lessWaste and
                // restarts Klipper while helixscreen is still running). Without
                // this, has_ifs_vars_ stays cached true and we keep firing
                // _IFS_VARS writes that Klipper rejects as "Unknown
                // command:".
                recheck_ifs_vars_macro();
                // Re-read the JSON cache too — firmware may have persisted new
                // colors during boot, and the stream may have missed
                // RUN_ZCOLOR notifications that happened before we reconnected.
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
            // BG THREAD: extract macro_exists; no `this` access.
            // Same detection rule as on_started: key presence isn't enough
            // (Klipper returns `{}` for missing objects), require a non-empty
            // variables dict.
            bool macro_exists = false;
            json macro_status;
            if (const json* status = json_util::find_path(response, "result", "status")) {
                const json* ifs_vars = json_util::find_object(*status, "gcode_macro _ifs_vars");
                macro_exists = ifs_vars && !ifs_vars->empty();
                // Keep the dict, not just the existence bool: `gcode_macro
                // _ifs_vars` is NOT in the standing objects.subscribe set, so the
                // initial on_started() query and this recheck are the only two
                // places variable_backup ever reaches us (#1250).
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

    // Bounded worker pool — bare std::thread on AD5M can hit EAGAIN under
    // thread exhaustion (feedback_no_bare_threads_arm.md).
    helix::http::HttpExecutor::fast().submit([this, token, cancel = debounce_cancel_]() {
        // BG THREAD: only the debounce sleep — no member touch.
        if (!debounce_wait(cancel, std::chrono::seconds(2)))
            return;

        // MAIN THREAD: clear the gate atomic and chain into read_adventurer_json,
        // which itself touches api_ and member state.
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
                // Reread scheduled by a non-stream trigger (klippy_ready, etc.).
                spdlog::debug("{} Re-reading Adventurer5M.json after external change",
                              backend_log_tag());
            }
            read_adventurer_json();
        });
    });
}

void AmsBackendAd5xIfs::schedule_zcolor_query(const char* reason) {
    // Standalone module: GET_ZCOLOR / IFS_STATUS do not exist as commands on
    // that firmware, and presence/seated state arrive by subscription. Sending
    // the query would just draw an "Unknown command" from the console.
    if (ifs_module_live_.load()) {
        return;
    }
    if (!zcolor_silent_supported_.load() && !ifs_status_ports_seen_.load()) {
        // GET_ZCOLOR SILENT is unsupported AND we have never seen IFS_STATUS
        // Ports — nothing clean to query, fall to JSON polling. Once IFS_STATUS
        // Ports has been seen, keep scheduling so IFS_STATUS (clean JSON, no
        // prompt) refreshes presence even after a SILENT demotion (#981).
        return;
    }
    zcolor_schedule_count_.fetch_add(1, std::memory_order_relaxed);
    // Diagnostic-only: record which operation wants this refresh. Last-writer-
    // wins when bursts coalesce into a single query — fine for field diagnostics.
    zcolor_query_reason_pending_ = reason;
    // Semantics of zcolor_query_pending_: "a refresh is wanted". Set here and
    // re-set by query_zcolor_silent() when it can't run (active in flight).
    // Cleared on claim by the first worker to wake OR by finalize_zcolor_response.
    zcolor_query_pending_.store(true);

    // Coalesce: only ONE debounce worker is ever in flight. A burst of
    // CHANGE_ZCOLOR lines (zmod re-pops the color prompt on every edit) would
    // submit one fast()-pool worker each (20+ in a 40ms window),
    // every one sleeping out 500ms on a pool slot while a single query
    // actually fired. The pending flag above already carries the intent, so once
    // a worker is armed, later callers just set it and return. (Mirror of the
    // reread_pending_ gate in schedule_json_reread().)
    if (zcolor_schedule_armed_.exchange(true)) {
        return;
    }
    zcolor_worker_submit_count_.fetch_add(1, std::memory_order_relaxed);

    auto token = lifetime_.token();
    helix::http::HttpExecutor::fast().submit([this, token, cancel = debounce_cancel_]() {
        // BG THREAD: just the debounce sleep — no member touch.
        // Short debounce — coalesce bursts from port-sensor changes, the
        // gcode stream, and unload-complete triggers.
        if (!debounce_wait(cancel, std::chrono::milliseconds(500)))
            return;

        // MAIN THREAD: disarm so a trigger arriving after this point arms a fresh
        // worker, then claim the pending flag and run the query. Both touch
        // members (zcolor_query_pending_, api_ via query_zcolor_silent).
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
    // Standalone module: same stand-down as schedule_zcolor_query() — the
    // commands do not exist on that firmware. Belt-and-braces for any caller
    // that reaches here without going through the scheduler.
    if (ifs_module_live_.load())
        return;
    if (!api_)
        return;
    const bool silent = zcolor_silent_supported_.load();
    // After a SILENT demotion we still want IFS_STATUS (clean JSON, no prompt) to
    // keep presence live — but only if the device actually speaks it. With
    // neither path available, fall to JSON polling.
    if (!silent && !ifs_status_ports_seen_.load())
        return;
    if (zcolor_query_active_.exchange(true)) {
        // Already in flight — mark pending so finalize will re-schedule.
        zcolor_query_pending_.store(true);
        spdlog::debug("{} GET_ZCOLOR SILENT=1 already in flight, deferring", backend_log_tag());
        return;
    }

    // Real fire path: promote the pending trigger reason so it rides this query
    // through to the IFS_STATUS Chan diagnostic log (diagnostic-only).
    zcolor_query_reason_active_ = zcolor_query_reason_pending_;

    {
        std::lock_guard<std::mutex> lock(zcolor_buffer_mutex_);
        zcolor_response_buffer_.clear();
    }

    auto token = lifetime_.token();

    // Always fire IFS_STATUS (fire-and-forget): its respond_info JSON carries the
    // seated channel ("Chan") and per-port presence ("Ports"). Chan persists at
    // the loaded port while idle — unlike GET_ZCOLOR's "Extruder:" feed view that
    // reads "None" when loaded-idle. zcolor_query_active_ is already set, so the
    // JSON line lands in zcolor_response_buffer_ and is parsed by
    // parse_zcolor_silent. Clean JSON (not a prompt dialog), so it works even on
    // old zmod where GET_ZCOLOR degrades to a prompt-fallback. Routed through the
    // backend's fire-and-forget execute_gcode() rather than the callback-taking
    // IMoonrakerAPI overload.
    execute_gcode("IFS_STATUS");

    if (!silent) {
        // SILENT demoted — IFS_STATUS is the only query this turn. Nothing
        // drives finalize, so schedule it ourselves after the same collection
        // window the GET_ZCOLOR callback uses, so the IFS_STATUS response in the
        // buffer gets parsed + applied (Ports presence stays live, #981).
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
    // silent=true: this is a background color-state poll. Klipper runs gcode
    // serially, so when a physical IFS operation stalls (e.g. "Purging old
    // filament timed out"), this poll queues behind it on the printer and hits
    // the 60s RPC timeout — which would otherwise raise a scary user-facing
    // "Printer command 'printer.gcode.script' timed out" toast on top of the
    // real filament-error modal the user is already seeing.
    // The error callback below still logs + clears the in-flight flag
    // so the next trigger re-arms the poll. Mirrors get_sensors() / EXCLUDE_OBJECT.
    api_->execute_gcode(
        "GET_ZCOLOR SILENT=1",
        [this, token, cancel = debounce_cancel_]() {
            // BG THREAD: HttpExecutor::fast() is a static accessor and the
            // cancel handle was captured on the main thread — no `this` touch
            // — so we can submit the debounce worker without a guard.
            // Response lines arrive via notify_gcode_response listener;
            // schedule finalization after a short collection window.
            helix::http::HttpExecutor::fast().submit([this, token, cancel]() {
                // BG THREAD: just the debounce sleep.
                if (!debounce_wait(cancel, std::chrono::milliseconds(500)))
                    return;
                // MAIN THREAD: finalize touches mutex_, atomics, and chains
                // into apply_zcolor_result + possibly query_zcolor_silent.
                token.defer("Ad5xIfsBackend::zcolor_finalize_apply",
                            [this]() { finalize_zcolor_response(); });
            });
        },
        [this, token](const MoonrakerError& err) {
            // MAIN THREAD: log + clear the active flag together so no member
            // touch happens on the bg execute_gcode error thread.
            token.defer("Ad5xIfsBackend::zcolor_query_err", [this, msg = err.message]() {
                spdlog::warn("{} GET_ZCOLOR SILENT=1 failed: {}", backend_log_tag(), msg);
                zcolor_query_active_.store(false);
            });
        },
        /*timeout_ms=*/0, /*silent=*/true, /*on_queued=*/nullptr,
        // The error callback logs and re-arms the poll; it shows the user
        // nothing. Recording it for dedup would mute GcodeErrorRouter's `!!`
        // copy of a real GET_ZCOLOR rejection. See include/rpc_error_policy.h.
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
            // Diagnostic: the seated channel + presence view, so a field
            // bundle shows Chan's loaded-idle behaviour.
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

    // If a trigger arrived during the active window, query again directly —
    // we just finished a query, no need to debounce further.
    if (zcolor_query_pending_.exchange(false)) {
        spdlog::debug("{} Re-querying GET_ZCOLOR SILENT=1 (trigger fired during last query)",
                      backend_log_tag());
        // Diagnostic-only: mark the re-fire so its IFS_STATUS log is
        // distinguishable from the original trigger.
        zcolor_query_reason_pending_ = "requeue_pending";
        query_zcolor_silent();
    }
}

void AmsBackendAd5xIfs::apply_zcolor_result(const ZColorSilentResult& result) {
    // An offline IFS keeps publishing the Ports and Chan it read before the
    // link dropped. Neither is evidence of anything now.
    if (!ifs_available_.load() && (result.ifs_ports || result.ifs_chan)) {
        ZColorSilentResult live = result;
        live.ifs_ports.reset();
        live.ifs_chan.reset();
        apply_zcolor_result(live);
        return;
    }
    // The first port reading after the IFS came back: the lanes are live
    // again once it has been applied.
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
    // The port count comes first: every reading below is indexed by it.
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

    // IFS_STATUS "Chan" is the seated-channel authority and rides the same
    // response buffer as clean JSON (respond_info, not a prompt dialog). Apply
    // it BEFORE the prompt-fallback / no-content early-returns so an old-zmod
    // GET_ZCOLOR dialog can't discard the seated-slot signal. Also drives the
    // unload/load phase finalize, which on old zmod has no other clean terminal
    // signal (GET_ZCOLOR's extruder_slot is unavailable behind the prompt).
    if (result.ifs_chan.has_value()) {
        bool chan_changed = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            const int chan = *result.ifs_chan; // 1-based, 0 = none

            // IFS_STATUS "Chan" reports the LAST channel the switching mechanism
            // engaged, which includes a cold-lane eject (IFS_F11): after ejecting
            // an idle lane, Chan points at that now-EMPTY port. Observed directly
            // (#1065): `Chan:1` with `Ports:[false,..]` right
            // after ejecting cold lane 1 while lane 2 stayed seated at the head.
            // Adopting that as the seated channel moves "seated" onto an empty lane
            // and reclassifies the genuinely-seated lane as a cold eject, grinding
            // its un-cut filament (#1065). The same IFS_STATUS frame carries
            // the silk-sensor Ports presence, so reject a non-zero Chan that THIS
            // frame shows as an empty lane. Chan==0 (nothing engaged) and frames
            // without a Ports reading apply unchanged — the seated channel only
            // moves onto a lane the simultaneous presence snapshot confirms has
            // filament.
            // Presence of a 0-based lane, preferring THIS frame's IFS_STATUS Ports
            // (the simultaneous silk-sensor snapshot) over the last-known per-port
            // presence. Used to corroborate both the eject-stale-Chan rejection and
            // the cold-boot restore below.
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

            // Same corroboration for FFMInfo.channel. It is sticky (only the ~5s
            // JSON poll refreshes it, only an eject clears it), so right after a
            // load into a DIFFERENT lane it still names the PREVIOUS lane. If that
            // lane reads empty in THIS frame's Ports snapshot, the pointer is
            // stale — do not adopt it as seated, or the load-complete frame flashes
            // the previously-seated lane as loaded and repaints its retained
            // override (#1065). Only trust THIS frame's Ports (never lagging
            // port_presence_), mirroring chan_lane_empty; on a Ports-less frame
            // the pointer is adopted as it stands.
            const bool ffm_lane_empty =
                !tail_at_head &&
                (valid_port(ffm_channel_) && frame_port_present(result, ffm_channel_) == false);

            // Adventurer5M.json's FFMInfo.channel is the firmware's own persistent
            // record of the lane currently at the toolhead — the SAME field its
            // _IFS_REMOVE_CURRENT_PRUTOK unload macro resolves from. It stays put
            // while idle, unlike IFS_STATUS "Chan", which tracks the LAST lane the
            // switching mechanism referenced — including a zmod COLOR-menu slot
            // SELECTION that moves no filament (#1065: editing lane 3's
            // colour makes Chan=3 while FFMInfo.channel stays 2, and adopting
            // Chan would wrongly move current_slot onto lane 3). So a
            // known FFMInfo.channel is the seated authority and a divergent Chan is
            // ignored; Chan is only consulted when FFMInfo.channel is absent (0 —
            // nothing seated yet, or the firmware forgot it across a reboot, where
            // the persisted-lane floor below takes over).
            // Head-gate (#1065): FFMInfo.channel is sticky — the firmware
            // does NOT blank it on eject/unload (same as ffmColor/ffmType). After
            // ejecting a cold lane whose FFMInfo.channel still points at it, an
            // un-gated adoption re-seats that now-empty lane and keeps offering
            // Unload ("shows loaded"). Reject the sticky channel ONLY when the
            // toolhead SWITCH sensor authoritatively reads empty — never on the
            // ifs_motion_sensor's loaded-idle false-negative — so a genuinely
            // seated lane is never dropped. On motion-only firmware (no switch
            // published) head_switch_seen_ stays false and FFMInfo.channel is
            // adopted ungated.
            const bool head_empty_authoritative = head_switch_seen_ && !head_switch_present_;
            // The standalone module's `ifs_loaded` is its own success-confirmed,
            // restart-surviving record of the lane in the nozzle. It outranks
            // active_channel (which also tracks cold ejects) and makes the
            // remembered-lane floor below unnecessary: on the module, Chan=0 with
            // a loaded head is the normal idle state, not post-reboot amnesia
            // (prestonbrown/helixscreen#1897).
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
                // Power-cycle floor (#1065): the firmware forgets the seated channel
                // across a reboot — IFS_STATUS returns Chan=0 even with a lane
                // physically at the head. The head sensor proves a
                // lane is loaded and the remembered lane is still present, so restore
                // it as the seated channel rather than dropping to "nothing seated"
                // (which would label every lane Unloadable). A real Chan>0, or a
                // load/unload, supersedes it on a later frame.
                const int restored = *persisted_seated_slot_ + 1;
                if (seated_chan_ != restored) {
                    spdlog::info("{} Cold-boot: Chan=0 with head loaded; restoring remembered "
                                 "seated lane (slot {})",
                                 backend_log_tag(), *persisted_seated_slot_);
                }
                seated_chan_ = restored;
            } else {
                // Record the physically seated port — the unload router reads this
                // directly so the seated channel is recognised even on the plugin
                // path, where the tool_map_-derived current_slot is owned by
                // save_variables and can disagree with the seated port.
                seated_chan_ = chan;
            }

            // A known present-lane FFMInfo.channel, a real seated channel (Chan>0),
            // or a confirmed-empty head resolves the seated state, so any later idle
            // Chan==0 is a genuine clear rather than post-reboot amnesia — close the
            // cold-boot restore window. A stale FFMInfo.channel pointing at an empty
            // lane (#1065) does NOT resolve on its own — it isn't real seated truth.
            if ((ffm_channel_ > 0 && !ffm_lane_empty) || (chan > 0 && !chan_lane_empty) ||
                (chan == 0 && !head_filament_)) {
                seated_resolved_since_boot_ = true;
            }

            // Remember/forget the seated lane so a future power cycle can recover it.
            // seated_chan_ now holds the corroborated seated channel (live or
            // cold-boot-restored). On a confirmed unload (Chan=0 with the head
            // empty) drop the memory so a later boot doesn't resurrect a lane that
            // is no longer loaded. Writes are deduped so idle status frames don't
            // re-post the DB key every ~1.4 s. On the module the remembered lane
            // mirrors ifs_loaded instead.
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
                // Forget the remembered lane on a confirmed-empty head — either a
                // clean idle Chan==0 clear, or the switch authoritatively empty
                // while a sticky FFMInfo.channel was just rejected (#1065) —
                // so a later boot doesn't resurrect a lane that is no longer loaded.
                persisted_seated_slot_.reset();
                persist_seated_slot_locked(-1);
            }

            log_seated_state_locked("apply_zcolor");

            // IFS_STATUS "Ports" is the RS-485 silk-sensor presence truth and is
            // the presence authority on native ZMOD. Apply it here — before the
            // prompt-fallback / slot-line paths — so presence is correct even
            // when GET_ZCOLOR SILENT degraded to a prompt this turn. Once seen,
            // it permanently retires the Adventurer5M.json ffmColor inference
            // (ifs_status_ports_seen_), which is what resurrects emptied
            // channels from their persisted colour after a SILENT demotion
            // (#981). Plugin users keep their own per-port
            // sensors as authority (has_per_port_sensors_), so skip them.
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
                    // present->absent: the lane went empty (eject / runout /
                    // unload). #1071: KEEP the lane->Spoolman override so a
                    // re-inserted same spool keeps its assignment — matching the
                    // AFC and Happy Hare backends, which never clear the link on
                    // empty. Only presence drops here; update_slot_from_state
                    // below recomputes status to EMPTY and re-applies the
                    // retained override (mirrors the GET_ZCOLOR path below).
                    if (was_present && !ports[idx]) {
                        spdlog::info("{} Slot {} went empty (IFS_STATUS Ports) — "
                                     "retaining the Spoolman link (#1071)",
                                     backend_log_tag(), i);
                    }
                }
            }

            // ifs_chan takes precedence over extruder_slot for active_tool_
            // derivation (gated on !has_ifs_vars_, matching the extruder_slot
            // path below: lessWaste/bambufy own active_tool_ via save_variables).
            if (!has_ifs_vars_) {
                // Derive from the (guarded) seated channel, not the raw Chan: an
                // eject-engaged empty lane was rejected above, so active_tool_ and
                // current_slot must follow seated_chan_, not the stale reading.
                int new_active_tool =
                    (seated_chan_ > 0) ? find_first_tool_for_port(seated_chan_) : -1;
                if (active_tool_ != new_active_tool) {
                    active_tool_ = new_active_tool;
                    chan_changed = true;
                }
                // Recompute the seated slot immediately so the UI's
                // Unload/Eject gating updates without waiting for the next
                // status frame.
                int prev_slot = system_info_.current_slot;
                recompute_current_slot_locked();
                if (system_info_.current_slot != prev_slot) {
                    chan_changed = true;
                }
            }

            // Phase finalize from Chan: Chan==0 confirms an unload reached the
            // empty state; Chan>0 confirms a load seated a channel. Same
            // progressed-gate as the extruder_slot path so the early
            // post-dispatch query can't finalize before the op physically ran.
            if (phase_tracker_.active) {
                const bool progressed = phase_tracker_.is_unload ? phase_tracker_.seen_head_drop
                                                                 : phase_tracker_.seen_head_rise;
                // Until a swap feeds its own lane, Chan names the outgoing one.
                const bool reached_end = phase_tracker_.is_unload ? (chan == 0)
                                         : phase_tracker_.swap_port > 0
                                             ? chan == phase_tracker_.swap_port
                                             : chan > 0;
                if (progressed && reached_end) {
                    spdlog::info("{} Phase: IFS_STATUS Chan={} confirms {} complete -> IDLE",
                                 backend_log_tag(), chan,
                                 phase_tracker_.is_unload ? "unload" : "load");
                    system_info_.action = AmsAction::IDLE;
                    if (phase_tracker_.is_unload) {
                        clear_head_loaded_after_unload_locked();
                    }
                    end_phase_tracking_locked();
                    set_operation_detail_locked("");
                    chan_changed = true;
                }
            }

            // Belt-and-suspenders head-loaded derivation. Run it HERE in
            // Phase 1 — after seated_chan_/port_presence_ were updated above but
            // before the slot-state refresh below — so a frame carrying BOTH the
            // IFS_STATUS Chan and the GET_ZCOLOR Extruder summary doesn't first
            // emit a slot update with a stale head_filament_ and only correct it
            // in Phase 2, which briefly shows a spurious LOADED to sync observers.
            // For a frame with no Extruder summary this is a no-op; the Phase 2
            // call covers GET_ZCOLOR-only frames.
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

    // Confirm SILENT works the first time it returns genuine GET_ZCOLOR content
    // (a summary or slot line, not just the IFS_STATUS JSON). After that, a
    // prompt is the user's own zmod colour menu colliding with our query, not
    // our query degrading — so it must not demote a capable device (#981).
    if (!result.is_prompt_fallback && result.saw_silent_content) {
        zcolor_silent_confirmed_.store(true);
    }

    if (result.is_prompt_fallback) {
        // Only treat the prompt as "GET_ZCOLOR SILENT unsupported" if we have
        // never seen SILENT actually work. A confirmed device keeps SILENT (and
        // its presence authority) instead of falling to the resurrection-prone
        // JSON-inference path (#981 false latch).
        if (!zcolor_silent_confirmed_.load() && zcolor_silent_supported_.exchange(false)) {
            spdlog::warn("{} zmod returned a prompt dialog for GET_ZCOLOR SILENT=1 — "
                         "old zmod, falling back to Adventurer5M.json polling",
                         backend_log_tag());
        }
        // Ports presence (if any) was already applied above (it rides the same
        // clean-JSON response). The prompt itself carries no slot lines, so
        // there is nothing more to process this turn.
        return;
    }

    if (!result.saw_valid_response) {
        // Response arrived but contained no summary or slot lines we recognise
        // (transient timing, malformed response, etc.). Don't wipe presence
        // on what might be incomplete data — wait for the next trigger.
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

            // Live per-port sensors (lessWaste/bambufy) are authoritative for
            // presence — don't let zmod's view race against them. Native ZMOD
            // has no exposed per-port sensor, so we use zmod's view — unless this
            // same response carried IFS_STATUS Ports, which is the sensor-backed
            // authority and already set presence above; don't let the SILENT slot
            // lines fight it.
            // Also skip once IFS_STATUS Ports has ever been the presence authority
            // (ifs_status_ports_seen_): zmod's GET_ZCOLOR color latch survives an
            // eject, so on a Ports-capable device it would resurrect an emptied
            // lane from its retained color on a frame that happened to carry no
            // Ports reading (#1065, mirrors the JSON-poll guard below).
            if (!has_per_port_sensors_ && !result.ifs_ports.has_value() &&
                !ifs_status_ports_seen_.load() && !eject_holds_reading_locked(idx, loaded) &&
                port_presence_[idx] != loaded) {
                const bool was_present = port_presence_[idx];
                // This view keeps an ejected lane's color, so it proves no leftover.
                const bool sensor_edge = eject_hold_[idx] == EjectHold::None;
                port_presence_[idx] = loaded;
                note_presence_transition_locked(i, was_present, loaded, sensor_edge);
                changed = true;

                // present->absent: the spool was physically removed. #1071:
                // KEEP the user override (brand/spool_name/spoolman_id/color/
                // material) so a re-inserted same spool keeps its assignment —
                // matching the AFC and Happy Hare backends, which never clear the
                // link on empty. The emptied slot still renders removed because
                // presence dropped above; update_slot_from_state below recomputes
                // status to EMPTY and re-applies the retained override.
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

        // Active tool: GET_ZCOLOR's "Extruder:" line is zmod's live view of
        // which slot is in the extruder. lessWaste/bambufy users get this
        // from save_variables (<prefix>_current_tool), so leave them alone.
        // Stock-ZMOD users have no other source — without this, active_tool_
        // is permanently stuck at -1 and the UI never shows which lane is
        // loaded.
        //
        // IFS_STATUS "Chan" takes precedence: when ifs_chan is present it
        // already drove active_tool_/current_slot above (it persists at the
        // seated port, while "Extruder:" reads "None" loaded-idle), so skip the
        // extruder_slot derivation to avoid clobbering it with the stale view.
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

        // Phase-tracker quick-finish: GET_ZCOLOR's extruder_slot is zmod's
        // fork-independent view of the toolhead — ABSENT after a successful
        // unload, SET after a successful load. When a tracked op has physically
        // progressed past the cut/feed (a head transition was seen) and this
        // query confirms the end state, finalize to IDLE immediately rather than
        // waiting for the 90s timeout backstop. The progressed-gate prevents the
        // early post-dispatch query (unload_filament schedules one immediately)
        // from finalizing before the op has even run. (When ifs_chan is present
        // the finalize already ran above; phase_tracker_.active is now false so
        // this is a no-op — guarded anyway for clarity.)
        if (phase_tracker_.active && result.saw_valid_response && !result.ifs_chan.has_value()) {
            const bool progressed = phase_tracker_.is_unload ? phase_tracker_.seen_head_drop
                                                             : phase_tracker_.seen_head_rise;
            const bool reached_end =
                phase_tracker_.is_unload
                    ? !result.extruder_slot.has_value()
                    : result.extruder_slot.has_value() &&
                          (phase_tracker_.swap_port == 0 ||
                           *result.extruder_slot + 1 == phase_tracker_.swap_port);
            if (progressed && reached_end) {
                spdlog::info("{} Phase: zcolor confirms {} complete -> IDLE", backend_log_tag(),
                             phase_tracker_.is_unload ? "unload" : "load");
                system_info_.action = AmsAction::IDLE;
                if (phase_tracker_.is_unload) {
                    clear_head_loaded_after_unload_locked();
                }
                end_phase_tracking_locked();
                set_operation_detail_locked("");
                changed = true;
            }
        }

        // Head-loaded state from GET_ZCOLOR's "Extruder:" summary. For
        // frames that also carried IFS_STATUS Chan this already ran in Phase 1
        // (so it is a no-op here); this call covers GET_ZCOLOR-only frames. The
        // C1/C2 presence corroboration lives in the helper.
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
    // Native Z-Mod's head switch/motion sensors don't reliably push under the
    // stock filament_*_sensor sections, so head_filament_ can be unwritten even
    // with filament at the toolhead (#1065). GET_ZCOLOR's "Extruder: N"
    // summary is zmod's live at-extruder view and the belt-and-suspenders head
    // signal. Gated on saw_extruder_summary so a frame without the summary line
    // (IFS_STATUS-only, or slot-lines-only) can't act on a coincidentally-absent
    // extruder_slot.
    if (!result.saw_extruder_summary) {
        return false;
    }

    if (result.extruder_slot.has_value()) {
        // "Extruder: N" — positive, authoritative evidence of filament at the
        // extruder. Assert loaded. This also self-heals a transient clobber from
        // the motion sensor, which (device-confirmed 2026-06-28) reads
        // filament_detected=false while idle even with filament loaded — see the
        // parse_head_sensor() conflation NOTE in the header.
        if (!head_filament_) {
            head_filament_ = true;
            system_info_.filament_loaded = true;
            return true;
        }
        return false;
    }

    // "Extruder: None" is AMBIGUOUS: it appears both after a genuine unload AND,
    // on some firmware, while filament is still seated at the head post-runout/
    // print-end (#995 — the case can_unload_from_toolhead's `head_filament_ &&
    // current_slot<0` fallback exists for). Only clear an established loaded
    // state when physical presence corroborates an empty head — i.e. the seated
    // lane's port has gone absent. Keeping it loaded while the lane is still
    // present avoids stranding unremovable filament and wrongly re-enabling Load
    // (-> cold grind), and prevents an Extruder:None frame from clobbering a real
    // head switch sensor on lessWaste/older variants whose seated lane still
    // reads present (C1/C2). A genuine unload/eject drops the lane's port, which
    // re-permits the clear; the real head switch sensor (parse_head_sensor) is
    // the primary clear path and is unaffected.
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
