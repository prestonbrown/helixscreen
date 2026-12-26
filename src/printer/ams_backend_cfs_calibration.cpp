// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#if HELIX_HAS_CFS

// AmsBackendCfs calibration commands for the K2 and the send they share with the
// K1 cutter sweep. A K2 has none of the K1's BOX_* calibration commands; its
// cutter and belt buttons send the printer's own CALIBRATE_CUT_POS and
// BELT_TENSION commands. The cutter button exists when the firmware offers
// CALIBRATE_CUT_POS (calibration_routines.h), the belt button when the printer
// defines the BELT_TENSION macro and has the K2's motorized tensioners (#2059).

#include "ams_backend_cfs.h"
#include "calibration_routines.h"
#include "filament_variants.h"
#include "i_moonraker_api.h"
#include "lvgl.h"
#include "macro_param_cache.h"
#include "moonraker_error.h"
#include "printer_discovery.h"
#include "printer_state.h"
#include "toolhead_homing.h"
#include "translation_loader.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "hv/json.hpp"

namespace helix::printer {

namespace {
constexpr const char* kK2CutterMacro = "CALIBRATE_CUT_POS";
constexpr const char* kK2BeltTensionMacro = "BELT_TENSION";
// Klipper object prefix of the K2's motorized belt tensioners (mdlx, mdly).
constexpr std::string_view kK2BeltMotorPrefix = "belt_mdl ";
} // namespace

void AmsBackendCfs::set_discovery(const helix::PrinterDiscovery& discovery) {
    const auto& objects = discovery.printer_objects();
    has_belt_motors_ = std::any_of(objects.begin(), objects.end(), [](const std::string& name) {
        return name.rfind(kK2BeltMotorPrefix, 0) == 0;
    });
    has_k2_cutter_calibration_ = helix::calibration::k2_cutter_calibration_available(discovery);
    has_extended_zone_transform_ =
        std::find(objects.begin(), objects.end(), "extended_zone_transform") != objects.end();
    spdlog::debug("[AMS CFS] Motorized belt tensioners: {}, K2 cutter calibration: {}",
                  has_belt_motors_, has_k2_cutter_calibration_);
}

std::string AmsBackendCfs::cutter_calibration_gcode() const {
    if (macro_variant_ == CfsMacroVariant::K1) {
        return "BOX_FIND_CUT_POS";
    }
    return has_k2_cutter_calibration_ ? std::string(kK2CutterMacro) : std::string();
}

bool AmsBackendCfs::cutter_calibration_takes_a_minute() const {
    return macro_variant_ == CfsMacroVariant::K1;
}

bool AmsBackendCfs::can_tension_belts() const {
    return macro_variant_ != CfsMacroVariant::K1 && has_belt_motors_ &&
           helix::MacroParamCache::instance().has_macro(kK2BeltTensionMacro);
}

AmsError AmsBackendCfs::run_calibration_command(
    const std::string& gcode, std::function<void(bool ok, const std::string& detail)> on_done) {
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    if (calibration_in_flight_) {
        return AmsErrorHelper::busy("calibration");
    }
    auto token = lifetime_.token();
    auto on_complete = [this, on_done]() {
        calibration_in_flight_ = false;
        if (on_done) {
            on_done(true, {});
        }
    };
    auto on_error = [this, token, on_done](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::calibration_err", [this, on_done, err]() {
            calibration_in_flight_ = false;
            if (on_done) {
                on_done(false, err.message);
            }
        });
    };
    // Held before the send: a completion that answers synchronously must find
    // the lock taken so that it can release it.
    calibration_in_flight_ = true;
    const AmsError err = execute_gcode(gcode, std::move(on_complete), std::move(on_error));
    if (!err.success()) {
        calibration_in_flight_ = false;
    }
    spdlog::info("[AMS CFS] Calibration {} {}", gcode, err.success() ? "sent" : "refused");
    return err;
}

AmsError
AmsBackendCfs::tension_belts(std::function<void(bool ok, const std::string& detail)> on_result) {
    if (!can_tension_belts()) {
        return AmsErrorHelper::not_supported("Belt tensioning");
    }
    return run_calibration_command(kK2BeltTensionMacro, std::move(on_result));
}

namespace {

// What BOX_FIND_CUT_POS printed. Shared, so the WebSocket thread's handler outlives the backend.
struct CutterWatch {
    std::string found_line; // "Found cut position <axis>: <value>"
    std::string saved_line; // "SAVE_BOX_CFG ok: cut_pos_y=<value>"
};

std::atomic<int> s_gcode_watch_seq{0};

} // namespace

// Calibration. The K1 flows are the stock screen's own, checked on a K1 Max with fw 2.3.5.33
// (#1282).

AmsError
AmsBackendCfs::calibrate_cutter(std::function<void(bool ok, const std::string& line)> on_result) {
    const std::string gcode = cutter_calibration_gcode();
    if (gcode.empty()) {
        return AmsErrorHelper::not_supported("Cutter calibration");
    }

    // The result comes on the response stream, not in the script's answer. The handler touches only
    // the shared watch, so it is safe on the WebSocket thread and after the backend is gone.
    auto watch = std::make_shared<CutterWatch>();
    std::string handler;
    if (client_) {
        handler = "helix_cfs_cutcal_" + std::to_string(++s_gcode_watch_seq);
        client_->register_method_callback(
            "notify_gcode_response", handler, [watch](const nlohmann::json& msg) {
                const auto params = msg.find("params");
                if (params == msg.end() || !params->is_array() || params->empty()) {
                    return;
                }
                const auto& first = (*params)[0];
                if (!first.is_string()) {
                    return;
                }
                const std::string line = first.get<std::string>();
                if (line.rfind("Found cut position", 0) == 0) {
                    watch->found_line = line;
                } else if (line.rfind("SAVE_BOX_CFG ok:", 0) == 0) {
                    watch->saved_line = line;
                }
            });
    }
    auto unregister = [client = client_, handler]() {
        if (client && !handler.empty()) {
            client->unregister_method_callback("notify_gcode_response", handler);
        }
    };

    const AmsError err = run_calibration_command(
        gcode, [on_result, watch, unregister](bool ok, const std::string& detail) {
            unregister();
            const std::string& line =
                !ok ? detail : (!watch->found_line.empty() ? watch->found_line : watch->saved_line);
            if (on_result) {
                on_result(ok, line);
            }
        });
    if (!err.success()) {
        // The send was refused outright; on_done will not fire to drop the
        // watch, so remove it here rather than leaking the handler.
        unregister();
    }
    return err;
}

AmsError
AmsBackendCfs::start_chute_calibration(std::function<void()> on_ready, ChuteStepFailed on_failed,
                                       std::shared_ptr<std::atomic<bool>> cancel_requested) {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute calibration is K1-stock only");
    }
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    if (calibration_in_flight_) {
        return AmsErrorHelper::busy("calibration");
    }
    auto token = lifetime_.token();
    // PREPARE having run is what makes leaving the flow require a re-park:
    // every failure leg re-sends Y_SAFE exactly when this is set.
    auto prepare_ran = std::make_shared<bool>(false);
    auto fail = [this, token, on_failed, prepare_ran, cancel_requested](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::chute_failed",
                    [this, token, on_failed, prepare_ran, cancel_requested, err]() {
                        calibration_in_flight_ = false;
                        if (*prepare_ran) {
                            repark_chute();
                        }
                        // A caller that has left has nothing to report into, and a later
                        // session on the same overlay must not read this as its own.
                        if (on_failed && !(cancel_requested && cancel_requested->load())) {
                            on_failed(err);
                        }
                    });
    };
    // A print can start during either step, from another client. It owns the
    // machine from then on, so the chain ends without another move.
    auto print_took_over = [this, fail]() {
        const AmsError refusal = refuse_motion_if_printing();
        if (refusal.success()) {
            return false;
        }
        MoonrakerError err;
        err.message = refusal.user_msg;
        fail(err);
        return true;
    };
    // A full home of about 55 s, then PREPARE, which parks Y and extrudes. Each step checks whether
    // the user has left.
    const AmsError err = execute_gcode(
        "BOX_CUSTOM_COMMAND CMD=XYZ_ZERO",
        [this, on_ready = std::move(on_ready), cancel_requested, prepare_ran, fail,
         print_took_over]() {
            if (cancel_requested && cancel_requested->load()) {
                // Cancelled during the home: the head sits at the homed origin
                // and PREPARE never ran, so there is nothing to unwind.
                calibration_in_flight_ = false;
                return;
            }
            if (print_took_over()) {
                return;
            }
            *prepare_ran = true;
            execute_gcode(
                "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_PREPARE",
                [this, on_ready, cancel_requested, print_took_over]() {
                    if (cancel_requested && cancel_requested->load()) {
                        // Cancelled while PREPARE ran: the caller is gone, so
                        // the backend re-parks itself.
                        calibration_in_flight_ = false;
                        repark_chute();
                        return;
                    }
                    if (print_took_over()) {
                        return;
                    }
                    calibration_in_flight_ = false;
                    if (on_ready) {
                        on_ready();
                    }
                },
                fail);
        },
        fail);
    if (err.success()) {
        calibration_in_flight_ = true;
    }
    return err;
}

AmsError AmsBackendCfs::jog_chute_axis(char axis, float delta_mm) {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute jog is K1-stock only");
    }
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    // The stock screen's own form. M400 makes the answer wait for the move.
    const std::string script =
        fmt::format("SAVE_GCODE_STATE NAME=myMoveState\n G91\n G0 {}{:.3f} F3000\n M400\n"
                    " RESTORE_GCODE_STATE NAME=myMoveState",
                    axis, delta_mm);
    return execute_gcode(script);
}

AmsError AmsBackendCfs::jog_chute_x(float delta_mm) {
    return jog_chute_axis('X', delta_mm);
}

AmsError AmsBackendCfs::jog_chute_y(float delta_mm) {
    return jog_chute_axis('Y', delta_mm);
}

AmsError AmsBackendCfs::save_chute_position(std::function<void()> on_saved,
                                            ChuteSaveFailed on_failed) {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute save is K1-stock only");
    }
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    // SAVE_POS writes the live position whatever it is, and one read without
    // homing (idle timeout, M84) means nothing as a chute position.
    const PrinterState& printer = api_->printer_state();
    if (!helix::axis_is_homed(printer, helix::Axis::X) ||
        !helix::axis_is_homed(printer, helix::Axis::Y)) {
        return AmsError(AmsResult::WRONG_STATE, "Chute save refused: toolhead not homed",
                        lv_tr("Toolhead lost homing"), lv_tr("Start the calibration again"));
    }
    // The firmware reports the pair it wrote on the response stream; watched as in
    // calibrate_cutter().
    auto watch = std::make_shared<std::string>();
    std::string handler;
    if (client_) {
        handler = "helix_cfs_chutesave_" + std::to_string(++s_gcode_watch_seq);
        client_->register_method_callback(
            "notify_gcode_response", handler, [watch](const nlohmann::json& msg) {
                const auto params = msg.find("params");
                if (params == msg.end() || !params->is_array() || params->empty()) {
                    return;
                }
                const auto& first = (*params)[0];
                if (!first.is_string()) {
                    return;
                }
                const std::string line = first.get<std::string>();
                if (line.rfind("cmd_save_extrude_pos", 0) == 0 ||
                    line.rfind("SAVE_BOX_CFG ok: extrude_pos", 0) == 0) {
                    *watch = line;
                }
            });
    }
    auto unregister = [client = client_, handler]() {
        if (client && !handler.empty()) {
            client->unregister_method_callback("notify_gcode_response", handler);
        }
    };

    auto token = lifetime_.token();
    // The park after a save: its failure is reported without another attempt.
    // The save itself went through, so the pair it wrote is still the answer.
    auto park_failed = [this, token, on_failed, watch, unregister](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::chute_park_failed",
                    [this, on_failed, watch, unregister, err]() {
                        unregister();
                        last_chute_save_line_ = *watch;
                        if (on_failed) {
                            on_failed(err, /*position_saved=*/true);
                        }
                    });
    };
    // The firmware saves the live position; no coordinate is sent. Only ever after PREPARE, so a
    // failure re-parks too.
    auto fail = [this, token, on_failed = std::move(on_failed),
                 unregister](const MoonrakerError& err) {
        token.defer("AmsBackendCfs::chute_save_failed",
                    [this, token, on_failed, unregister, err]() {
                        unregister();
                        repark_chute();
                        if (on_failed) {
                            on_failed(err, /*position_saved=*/false);
                        }
                    });
    };
    const AmsError err = execute_gcode(
        "BOX_CUSTOM_COMMAND CMD=COORDINATES_ADJUST_SAVE_POS",
        [this, on_saved = std::move(on_saved), watch, unregister, park_failed]() {
            auto finish = [this, on_saved, watch, unregister]() {
                unregister();
                last_chute_save_line_ = *watch;
                if (on_saved)
                    on_saved();
            };
            if (!refuse_motion_if_printing().success()) {
                finish();
                return;
            }
            execute_gcode("BOX_CUSTOM_COMMAND CMD=Y_SAFE", finish, park_failed);
        },
        fail);
    if (!err.success()) {
        // The send was refused outright; nothing will fire the callbacks that
        // own the watch, so drop it here rather than leaking the handler.
        unregister();
    }
    return err;
}

bool AmsBackendCfs::last_chute_saved_position(double& x_mm, double& y_mm) const {
    return parse_chute_save_line(last_chute_save_line_, x_mm, y_mm);
}

AmsError AmsBackendCfs::exit_chute_calibration() {
    if (macro_variant_ != CfsMacroVariant::K1) {
        return AmsErrorHelper::not_supported("Purge chute exit is K1-stock only");
    }
    // The cancel/back path from PREPARE onward. Before PREPARE the toolhead
    // is either unhomed or still parked, so the caller sends nothing.
    return repark_chute();
}

AmsError AmsBackendCfs::repark_chute() {
    if (auto e = refuse_motion_if_printing(); !e.success()) {
        return e;
    }
    return execute_gcode("BOX_CUSTOM_COMMAND CMD=Y_SAFE");
}

} // namespace helix::printer

#endif // HELIX_HAS_CFS
