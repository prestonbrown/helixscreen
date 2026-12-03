// SPDX-License-Identifier: GPL-3.0-or-later

// AFC's tip forming as the screen tunes it: [AFC_form_tip] values read from
// configfile.settings, tried with SET_TIP_FORMING, switched on for unloads with
// AFC_TOGGLE_MACRO FORM_TIP, kept by writing AFC/AFC.cfg. AFC has no save of its own
// for these values: SET_TIP_FORMING changes only the running copy.

#include "ams_backend_afc.h"
#include "core/text_io.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "moonraker_error.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <algorithm>
#include <memory>

namespace {

constexpr const char* kTipSection = "AFC_form_tip";
constexpr const char* kAfcConfigFile = "AFC/AFC.cfg";

/// The tip forming section as @p parser holds it, read as AFC reads it: a key it leaves
/// out is the firmware's default. A key whose value AFC could not read (empty, not a
/// number) is listed in @p unreadable, so a save writes it whatever it reads as here.
helix::tip::TipFormValues file_section_values(const KlipperConfigParser& parser,
                                              std::vector<std::string>& unreadable) {
    nlohmann::json section = nlohmann::json::object();
    for (const auto& key : parser.get_keys(kTipSection)) {
        std::string raw = parser.get(kTipSection, key);
        while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t')) {
            raw.pop_back();
        }
        while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t')) {
            raw.erase(raw.begin());
        }
        if (key == "use_skinnydip") {
            const std::string low = helix::text_io::to_lower(raw);
            if (low == "true" || low == "yes" || low == "1") {
                section[key] = true;
            } else if (low == "false" || low == "no" || low == "0") {
                section[key] = false;
            } else {
                unreadable.push_back(key);
            }
        } else if (key == "cooling_moves") {
            if (const auto n = helix::text_io::parse_int<int>(raw)) {
                section[key] = *n;
            } else {
                unreadable.push_back(key);
            }
        } else if (const auto d = helix::text_io::parse_double(raw)) {
            section[key] = *d;
        } else {
            unreadable.push_back(key);
        }
    }
    return helix::tip::values_from_settings(section);
}

/// @p done wrapped so it answers once, whichever of the send's paths reports.
std::function<void(bool, const std::string&)> answer_once(helix::ITipForming::Done done) {
    auto once = std::make_shared<helix::ITipForming::Done>(std::move(done));
    return [once](bool ok, const std::string& error) {
        if (*once) {
            helix::ITipForming::Done d = std::move(*once);
            *once = nullptr;
            d(ok, error);
        }
    };
}

/// The section as the user would type it, for a save the screen cannot make.
std::string manual_lines(const helix::tip::TipFormValues& v,
                         const helix::tip::TipFormValues& loaded) {
    std::string out = fmt::format("[{}]", kTipSection);
    for (const auto& [key, value] : helix::tip::config_lines(v, loaded)) {
        out += fmt::format("\n{}: {}", key, value);
    }
    return out;
}

} // namespace

namespace helix {

std::string AmsBackendAfc::tip_forming_unavailable_reason() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!configfile_answered_) {
        return lv_tr("Waiting for the AFC configuration");
    }
    if (!tip_form_values_) {
        return lv_tr("AFC has no tip forming section in its config");
    }
    // AFC runs its own routine only for form_tip_cmd: AFC. Left out, the option reads
    // None and TOOL_UNLOAD runs no tip forming that can be tuned.
    if (form_tip_cmd_.empty()) {
        return lv_tr("AFC has no tip forming routine set (form_tip_cmd)");
    }
    if (form_tip_cmd_ != "AFC") {
        return lv_tr("Tip forming runs a custom macro, which this tuner cannot change");
    }
    return {};
}

bool AmsBackendAfc::tip_forming_cutter_on() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return unload_tip_steps_locked().tool_cut;
}

bool AmsBackendAfc::tip_forming_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return unload_tip_steps_locked().form_tip;
}

bool AmsBackendAfc::tip_forming_enabled_in_config() const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (afc_form_tip_setting_) {
        return *afc_form_tip_setting_;
    }
    return tip_config_ && tip_config_->form_tip;
}

void AmsBackendAfc::refresh_tip_forming(std::function<void()> done) {
    query_afc_configfile_topology(std::move(done));
}

void AmsBackendAfc::on_klippy_ready() {
    // A restart dropped every runtime switch; the config may have changed with it.
    {
        std::lock_guard<std::mutex> lock(mutex_);
        form_tip_runtime_.reset();
    }
    query_afc_configfile_topology();
}

std::string AmsBackendAfc::tip_forming_system_name() const {
    return "AFC";
}

std::string AmsBackendAfc::tip_forming_config_file() const {
    return "AFC.cfg";
}

helix::tip::TipFormValues AmsBackendAfc::tip_forming_values() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tip_form_values_.value_or(helix::tip::TipFormValues{});
}

void AmsBackendAfc::send_tip_forming_command(const std::string& cmd, Done done) {
    auto finish = answer_once(std::move(done));
    // ERROR_OWNERSHIP_OK: this execute_gcode() overload sends with
    // caller_surfaces_errors=false, so GcodeErrorRouter still shows Klipper's error.
    // The refusal also goes to done(): a trial's stops the pass on screen, a restore's
    // is only logged.
    AmsError sent = execute_gcode(
        cmd, [finish]() { finish(true, {}); },
        [finish, cmd](const MoonrakerError& err) {
            spdlog::error("[AMS AFC] {} refused: {}", cmd, err.message);
            finish(false, err.message);
        });
    if (!sent) {
        finish(false, sent.user_msg.empty() ? sent.technical_msg : sent.user_msg);
    }
}

void AmsBackendAfc::apply_tip_forming(const helix::tip::TipFormValues& v, Done done) {
    const std::string cmd = helix::tip::set_command(v);
    spdlog::info("[AMS AFC] Tip forming: {}", cmd);
    send_tip_forming_command(cmd, std::move(done));
}

void AmsBackendAfc::set_tip_forming_enabled(bool on, Done done) {
    spdlog::info("[AMS AFC] Tip forming on unloads: {}", on);
    send_tip_forming_command(fmt::format("AFC_TOGGLE_MACRO FORM_TIP={}", on ? 1 : 0),
                             std::move(done));
    {
        std::lock_guard<std::mutex> lock(mutex_);
        form_tip_runtime_ = on;
        TipConfig cfg = tip_config_.value_or(TipConfig{});
        cfg.form_tip = on;
        tip_config_ = cfg;
        refresh_tip_method_locked();
    }
    emit_event(EVENT_STATE_CHANGED);
}

void AmsBackendAfc::run_tip_forming_step(Step step, int slot_index, Done done) {
    std::string lane;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        lane = slots_.name_of(slot_index);
    }
    if (lane.empty()) {
        if (done) {
            done(false, lv_tr("That lane is not known"));
        }
        return;
    }
    // The same commands the backend's own load, unload and eject send.
    std::string cmd;
    switch (step) {
    case Step::Load:
        cmd = "CHANGE_TOOL LANE=" + lane;
        break;
    case Step::Unload:
        cmd = "TOOL_UNLOAD LANE=" + lane;
        break;
    case Step::Eject:
        cmd = "LANE_UNLOAD LANE=" + lane;
        break;
    }
    spdlog::info("[AMS AFC] Tip forming step: {}", cmd);
    auto finish = answer_once(std::move(done));
    auto ok = [finish]() { finish(true, {}); };
    auto fail = [finish](const MoonrakerError& err) { finish(false, err.message); };
    // An eject moves no toolhead; a load and an unload may park and purge.
    AmsError sent = step == Step::Eject ? execute_gcode(cmd, std::move(ok), std::move(fail))
                                        : ensure_homed_then(cmd, std::move(ok), std::move(fail),
                                                            IMoonrakerAPI::kAmsOperationTimeoutMs,
                                                            /*skip_homing=*/false, /*silent=*/true,
                                                            /*caller_surfaces_errors=*/false);
    if (!sent) {
        finish(false, sent.user_msg.empty() ? sent.technical_msg : sent.user_msg);
    }
}

void AmsBackendAfc::save_tip_forming(const helix::tip::TipFormValues& v, bool turn_on, Done done) {
    auto finish = answer_once(std::move(done));
    const std::string by_hand = fmt::format(
        "{}\n{}", lv_tr("AFC.cfg could not be changed. Add these lines to your AFC config:"),
        manual_lines(v, helix::tip::TipFormValues{}));
    if (!api_) {
        finish(false, by_hand);
        return;
    }
    // The file as it is now, not as it was at connect: edits made in a web editor since
    // stay, and nothing the screen has staged elsewhere goes with this write.
    auto token = lifetime_.token();
    api_->transfers().download_file(
        "config", kAfcConfigFile,
        [this, token, v, turn_on, finish, by_hand](const std::string& content) {
            // L081 Mechanism C: the edit and the upload touch members on the main thread.
            token.defer("AmsBackendAfc::save_tip_forming_read", [this, token, content, v, turn_on,
                                                                 finish, by_hand]() {
                KlipperConfigParser parser;
                if (!parser.parse(content) || !parser.has_section(kTipSection)) {
                    finish(false, by_hand);
                    return;
                }
                // Against the file as it is now: a value edited there since connect is
                // written over when the tested value differs from it, however Klipper read it.
                std::vector<std::string> unreadable;
                auto lines = helix::tip::config_lines(v, file_section_values(parser, unreadable));
                for (const auto& key : unreadable) {
                    const std::string text = helix::tip::config_text(v, key);
                    const bool listed =
                        std::any_of(lines.begin(), lines.end(),
                                    [&key](const auto& l) { return l.first == key; });
                    if (!listed && !text.empty()) {
                        lines.emplace_back(key, text);
                    }
                }
                for (const auto& [key, value] : lines) {
                    parser.set(kTipSection, key, value);
                }
                if (turn_on) {
                    parser.set("AFC", "form_tip", "True");
                }
                const std::string edited = parser.serialize();
                api_->transfers().upload_file(
                    "config", kAfcConfigFile, edited,
                    [this, token, v, lines, turn_on, edited, finish]() {
                        token.defer("AmsBackendAfc::save_tip_forming_done",
                                    [this, v, lines, turn_on, edited, finish]() {
                                        spdlog::info("[AMS AFC] Tip forming saved to {}",
                                                     kAfcConfigFile);
                                        tip_forming_saved(v, lines, turn_on, edited);
                                        finish(true, {});
                                    });
                    },
                    [token, finish](const MoonrakerError& err) {
                        token.defer("AmsBackendAfc::save_tip_forming_upload_error",
                                    [finish, msg = err.message]() {
                                        spdlog::error("[AMS AFC] Tip forming save failed: {}", msg);
                                        finish(false, msg);
                                    });
                    });
            });
        },
        [token, finish](const MoonrakerError& err) {
            token.defer("AmsBackendAfc::save_tip_forming_read_error",
                        [finish, msg = err.message]() {
                            spdlog::error("[AMS AFC] Tip forming save: reading {} failed: {}",
                                          kAfcConfigFile, msg);
                            finish(false, msg);
                        });
        });
}

void AmsBackendAfc::tip_forming_saved(const helix::tip::TipFormValues& v,
                                      const std::vector<std::pair<std::string, std::string>>& lines,
                                      bool turn_on, const std::string& written) {
    // The backend's own copy of AFC.cfg follows the file, so its next save keeps these
    // lines; edits it holds unsaved get the same lines rather than being dropped.
    if (afc_config_ && afc_config_->is_loaded()) {
        if (afc_config_->has_unsaved_changes()) {
            for (const auto& [key, value] : lines) {
                afc_config_->parser().set(kTipSection, key, value);
            }
            if (turn_on) {
                afc_config_->parser().set("AFC", "form_tip", "True");
            }
        } else {
            afc_config_->load_from_string(written, kAfcConfigFile);
        }
    }
    std::lock_guard<std::mutex> lock(mutex_);
    tip_form_values_ = v;
    if (turn_on) {
        afc_form_tip_setting_ = true;
        TipConfig cfg = tip_config_.value_or(TipConfig{});
        cfg.form_tip = true;
        tip_config_ = cfg;
        refresh_tip_method_locked();
    }
}

} // namespace helix
