// SPDX-License-Identifier: GPL-3.0-or-later

// AFC's tip forming as the screen tunes it: [AFC_form_tip] values read from
// configfile.settings, tried with SET_TIP_FORMING, switched on for unloads with
// AFC_TOGGLE_MACRO FORM_TIP, kept by writing AFC/AFC.cfg. AFC has no save of its own
// for these values: SET_TIP_FORMING changes only the running copy.

#include "ams_backend_afc.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "moonraker_error.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <memory>

namespace {

constexpr const char* kTipSection = "AFC_form_tip";
constexpr const char* kAfcConfigFile = "AFC/AFC.cfg";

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
    if (!form_tip_cmd_.empty() && form_tip_cmd_ != "AFC") {
        return lv_tr("Tip forming runs a custom macro, which this tuner cannot change");
    }
    return {};
}

bool AmsBackendAfc::tip_forming_cutter_on() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tip_config_ && tip_config_->tool_cut;
}

bool AmsBackendAfc::tip_forming_enabled() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tip_config_ && tip_config_->form_tip;
}

helix::tip::TipFormValues AmsBackendAfc::tip_forming_values() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return tip_form_values_.value_or(helix::tip::TipFormValues{});
}

void AmsBackendAfc::apply_tip_forming(const helix::tip::TipFormValues& v) {
    const std::string cmd = helix::tip::set_command(v);
    spdlog::info("[AMS AFC] Tip forming: {}", cmd);
    (void)execute_gcode(cmd);
}

void AmsBackendAfc::set_tip_forming_enabled(bool on) {
    spdlog::info("[AMS AFC] Tip forming on unloads: {}", on);
    (void)execute_gcode(fmt::format("AFC_TOGGLE_MACRO FORM_TIP={}", on ? 1 : 0));
    {
        std::lock_guard<std::mutex> lock(mutex_);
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
    // One answer only: a send refused before it leaves may report through both paths.
    auto once = std::make_shared<Done>(std::move(done));
    auto finish = [once](bool ok, const std::string& error) {
        if (*once) {
            Done d = std::move(*once);
            *once = nullptr;
            d(ok, error);
        }
    };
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
    helix::tip::TipFormValues loaded;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        loaded = tip_form_values_.value_or(helix::tip::TipFormValues{});
    }
    if (!afc_config_ || !afc_config_->is_loaded() ||
        !afc_config_->parser().has_section(kTipSection)) {
        const std::string text = fmt::format(
            "{}\n{}", lv_tr("AFC.cfg could not be changed. Add these lines to your AFC config:"),
            manual_lines(v, helix::tip::TipFormValues{}));
        if (done) {
            done(false, text);
        }
        return;
    }
    auto& parser = afc_config_->parser();
    // The values that differ from what Klipper read; the rest the file already says.
    for (const auto& [key, value] : helix::tip::config_lines(v, loaded)) {
        parser.set(kTipSection, key, value);
    }
    if (turn_on) {
        parser.set("AFC", "form_tip", "True");
    }
    afc_config_->mark_dirty();
    // The manager carries this backend's lifetime token and answers on the main thread,
    // so the answer never outlives the backend.
    afc_config_->save(kAfcConfigFile, [this, v, turn_on, done](bool ok, const std::string& err) {
        if (ok) {
            spdlog::info("[AMS AFC] Tip forming saved to {}", kAfcConfigFile);
            std::lock_guard<std::mutex> lock(mutex_);
            tip_form_values_ = v;
            if (turn_on) {
                TipConfig cfg = tip_config_.value_or(TipConfig{});
                cfg.form_tip = true;
                tip_config_ = cfg;
                refresh_tip_method_locked();
            }
        } else {
            spdlog::error("[AMS AFC] Tip forming save failed: {}", err);
        }
        if (done) {
            done(ok, err);
        }
    });
}

} // namespace helix
