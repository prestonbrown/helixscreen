// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "display_numbering.h"
#include "notice.h"

// config.cpp and config_storage_file.cpp parse this header in the splash
// build, whose include path reaches lib/lvgl but not lib/ — the lvgl/lvgl.h
// spelling does not resolve there.
#include "core/temperature_units.h"
#include "lvgl.h" // lv_tr()

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <string>

/**
 * @file ams_error.h
 * @brief Error types and helpers for AMS/MMU operations
 *
 * Provides structured error handling for multi-filament system operations,
 * including user-friendly messages suitable for UI display and technical
 * details for debugging.
 */

namespace helix {

/**
 * @brief AMS operation result codes
 *
 * Covers errors from both Happy Hare and AFC systems, as well as
 * general communication and state errors.
 */
enum class AmsResult {
    SUCCESS = 0, ///< Operation succeeded

    // Communication errors
    NOT_CONNECTED,   ///< No connection to Moonraker/printer
    TIMEOUT,         ///< Operation timed out
    CONNECTION_LOST, ///< Connection lost during operation
    COMMAND_FAILED,  ///< G-code command returned error

    // System state errors
    NOT_INITIALIZED, ///< AMS backend not initialized
    NO_AMS_DETECTED, ///< No AMS/MMU system found
    WRONG_STATE,     ///< Operation invalid in current state
    BUSY,            ///< Another operation in progress

    // Hardware/mechanical errors
    FILAMENT_JAM,  ///< Filament jammed in path
    SLOT_BLOCKED,  ///< Slot/lane blocked or inaccessible
    SENSOR_ERROR,  ///< Filament sensor malfunction
    ENCODER_ERROR, ///< Filament encoder malfunction
    HOMING_FAILED, ///< Selector homing failed
    EXTRUDER_COLD, ///< Extruder too cold for operation

    // Operation-specific errors
    LOAD_FAILED,        ///< Failed to load filament to extruder
    UNLOAD_FAILED,      ///< Failed to unload filament from extruder
    TOOL_CHANGE_FAILED, ///< Tool change operation failed
    TIP_FORMING_FAILED, ///< Filament tip forming failed
    SLOT_NOT_AVAILABLE, ///< Requested slot has no filament

    // Configuration errors
    INVALID_SLOT,  ///< Slot index out of range
    INVALID_TOOL,  ///< Tool index out of range
    MAPPING_ERROR, ///< Tool-to-slot mapping invalid

    // Spoolman errors
    SPOOLMAN_NOT_AVAILABLE, ///< Spoolman service not reachable
    SPOOL_NOT_FOUND,        ///< Requested spool ID not found

    // Feature not available
    NOT_SUPPORTED, ///< Feature not supported by this backend

    // Resume preparation control flow
    RESUME_REQUIRES_RESTART, ///< RESUME cannot proceed — virtual_sdcard inactive,
                             ///< caller must offer "restart from beginning" UX

    // Generic
    UNKNOWN_ERROR ///< Unexpected error condition
};

/**
 * @brief Get string representation of AMS result
 * @param result The result code
 * @return Human-readable string for the result
 */
inline const char* ams_result_to_string(AmsResult result) {
    switch (result) {
    case AmsResult::SUCCESS:
        return lv_tr("Success");
    case AmsResult::NOT_CONNECTED:
        return lv_tr("Not Connected");
    case AmsResult::TIMEOUT:
        return lv_tr("Timeout");
    case AmsResult::CONNECTION_LOST:
        return lv_tr("Connection Lost");
    case AmsResult::COMMAND_FAILED:
        return lv_tr("Command Failed");
    case AmsResult::NOT_INITIALIZED:
        return lv_tr("Not Initialized");
    case AmsResult::NO_AMS_DETECTED:
        return lv_tr("No AMS Detected");
    case AmsResult::WRONG_STATE:
        return lv_tr("Wrong State");
    case AmsResult::BUSY:
        return lv_tr("Busy");
    case AmsResult::FILAMENT_JAM:
        return lv_tr("Filament Jam");
    case AmsResult::SLOT_BLOCKED:
        return lv_tr("Slot Blocked");
    case AmsResult::SENSOR_ERROR:
        return lv_tr("Sensor Error");
    case AmsResult::ENCODER_ERROR:
        return lv_tr("Encoder Error");
    case AmsResult::HOMING_FAILED:
        return lv_tr("Homing Failed");
    case AmsResult::EXTRUDER_COLD:
        return lv_tr("Extruder Cold");
    case AmsResult::LOAD_FAILED:
        return lv_tr("Load Failed");
    case AmsResult::UNLOAD_FAILED:
        return lv_tr("Unload Failed");
    case AmsResult::TOOL_CHANGE_FAILED:
        return lv_tr("Tool Change Failed");
    case AmsResult::TIP_FORMING_FAILED:
        return lv_tr("Tip Forming Failed");
    case AmsResult::SLOT_NOT_AVAILABLE:
        return lv_tr("Slot Not Available");
    case AmsResult::INVALID_SLOT:
        return lv_tr("Invalid Slot");
    case AmsResult::INVALID_TOOL:
        return lv_tr("Invalid Tool");
    case AmsResult::MAPPING_ERROR:
        return lv_tr("Mapping Error");
    case AmsResult::SPOOLMAN_NOT_AVAILABLE:
        return lv_tr("Spoolman Not Available");
    case AmsResult::SPOOL_NOT_FOUND:
        return lv_tr("Spool Not Found");
    case AmsResult::NOT_SUPPORTED:
        return lv_tr("Not Supported");
    case AmsResult::RESUME_REQUIRES_RESTART:
        return lv_tr("Resume Requires Restart");
    default:
        return lv_tr("Unknown Error");
    }
}

/**
 * @brief Check if a result indicates a recoverable error
 *
 * Recoverable errors can potentially be resolved by user intervention
 * (clearing a jam, heating extruder, etc.)
 *
 * @param result The result code to check
 * @return true if the error may be recoverable
 */
[[nodiscard]] inline bool ams_result_is_recoverable(AmsResult result) {
    switch (result) {
    case AmsResult::FILAMENT_JAM:
    case AmsResult::SLOT_BLOCKED:
    case AmsResult::EXTRUDER_COLD:
    case AmsResult::LOAD_FAILED:
    case AmsResult::UNLOAD_FAILED:
    case AmsResult::TIP_FORMING_FAILED:
    case AmsResult::HOMING_FAILED:
        return true;
    default:
        return false;
    }
}

/**
 * @brief Detailed error information for AMS operations
 *
 * Combines a result code with human-readable messages suitable for
 * both logging and UI display.
 */
struct AmsError {
    AmsResult result;          ///< Primary error code
    std::string technical_msg; ///< Technical details for logging/debugging
    std::string user_msg;      ///< User-friendly message for UI display
    std::string suggestion;    ///< Suggested recovery action (optional)
    int slot_index = -1;       ///< Slot involved in error (-1 if N/A)
    /// The operation failed, but writes it made before failing reached the
    /// backend's stores and stand. A caller that records what the operation
    /// changed records those too, and still reports the failure.
    bool partially_applied = false;

    /**
     * @brief Construct an AmsError
     * @param r Result code (default SUCCESS)
     * @param tech Technical message for logging
     * @param user User-friendly message for UI
     * @param suggest Suggested action for recovery
     * @param slot Slot index if applicable
     */
    AmsError(AmsResult r = AmsResult::SUCCESS, const std::string& tech = "",
             const std::string& user = "", const std::string& suggest = "", int slot = -1)
        : result(r), technical_msg(tech), user_msg(user), suggestion(suggest), slot_index(slot) {}

    /**
     * @brief Check if operation succeeded
     * @return true if result is SUCCESS
     */
    [[nodiscard]] bool success() const {
        return result == AmsResult::SUCCESS;
    }

    /**
     * @brief Boolean conversion for convenient if-checks
     * @return true if operation succeeded
     */
    operator bool() const {
        return success();
    }

    /**
     * @brief Check if error is potentially recoverable
     * @return true if user intervention might resolve the error
     */
    [[nodiscard]] bool is_recoverable() const {
        return ams_result_is_recoverable(result);
    }

    /**
     * @brief Both user-facing halves flattened into one string.
     *
     * For boundaries that can only carry a single string — notification
     * history rows, and ToolState::request_tool_change()'s
     * `std::function<void(const std::string&)>` on_error. UI surfaces that can
     * lay out two lines should use helix::ui::notify_ams_error() instead, which
     * renders @c suggestion as a distinct, smaller line.
     *
     * Falls back to the result name when the backend populated neither field,
     * so a caller can never end up showing an empty toast.
     */
    [[nodiscard]] std::string display_text() const {
        if (user_msg.empty() && suggestion.empty()) {
            return ams_result_to_string(result);
        }
        if (suggestion.empty()) {
            return user_msg;
        }
        if (user_msg.empty()) {
            return suggestion;
        }
        return user_msg + " - " + suggestion;
    }
};

/**
 * @brief Utility class for creating user-friendly AMS error messages
 *
 * Provides factory methods for common error scenarios with consistent
 * messaging that can be displayed directly in the UI.
 */
class AmsErrorHelper {
  public:
    /**
     * @brief The position a user sees, in the backend's own word.
     *
     * 1-based, because this is a toast and not a log line. An index that is not
     * a position at all still names its raw value, so a sentinel reaching here
     * says what was asked for instead of leaving a gap in the sentence.
     */
    static std::string position_label(ui::LaneNoun noun, int slot) {
        const std::string label = ui::lane_label(noun, slot);
        return label.empty() ? ui::noun_text(noun) + " " + std::to_string(slot) : label;
    }

    /**
     * @brief Create a success result
     * @return AmsError with SUCCESS result
     */
    static AmsError success() {
        return AmsError(AmsResult::SUCCESS);
    }

    /**
     * @brief Create a not connected error
     * @param detail Technical detail about the connection failure
     * @return AmsError configured for UI display
     */
    static AmsError not_connected(const std::string& detail = "") {
        return AmsError(AmsResult::NOT_CONNECTED,
                        detail.empty() ? "No Moonraker connection" : detail,
                        lv_tr("Printer not connected"),
                        lv_tr("Check that the printer is powered on and connected to the network"));
    }

    /**
     * @brief Create an error for a filament unit the printer reports is not answering
     * @param detail Technical detail for the log
     * @return AmsError configured for UI display
     */
    static AmsError unit_offline(const std::string& detail) {
        return AmsError(AmsResult::NOT_CONNECTED, detail, lv_tr("Filament system not responding"),
                        lv_tr("Check its cable and power. Lane actions return once it answers."));
    }

    /**
     * @brief Create an error for a filament system switched off at the printer
     * @param detail Technical detail for the log
     * @return AmsError configured for UI display
     *
     * The firmware refuses every lane action until it is enabled again.
     */
    static AmsError system_disabled(const std::string& detail) {
        return AmsError(AmsResult::WRONG_STATE, detail, lv_tr("Filament system disabled"),
                        lv_tr("Enable it to use its lanes."));
    }

    /**
     * @brief Create a "nothing discovered yet" error for a backend with no slots
     * @param noun The backend's word for one position
     * @return AmsError configured for UI display
     *
     * The printer is online; the filament system has not reported its positions.
     */
    static AmsError no_slots_discovered(ui::LaneNoun noun) {
        const char* detail = "No slots discovered";
        switch (noun) {
        case ui::LaneNoun::Lane:
            detail = "No lanes discovered";
            break;
        case ui::LaneNoun::Gate:
            detail = "No gates discovered";
            break;
        case ui::LaneNoun::Tool:
            detail = "No tools discovered";
            break;
        case ui::LaneNoun::Feeder:
            detail = "No feeders discovered";
            break;
        case ui::LaneNoun::Toolhead:
            detail = "No toolheads discovered";
            break;
        case ui::LaneNoun::Slot:
            break;
        }
        return AmsError(AmsResult::NOT_CONNECTED, detail, lv_tr("Multi-filament system not ready"),
                        lv_tr("It has not reported its slots yet. Try again in a moment."));
    }

    /**
     * @brief Create a no AMS detected error
     * @return AmsError configured for UI display
     */
    static AmsError no_ams_detected() {
        return AmsError(AmsResult::NO_AMS_DETECTED, "No mmu or afc object found in printer state",
                        lv_tr("No multi-filament system detected"),
                        lv_tr("Ensure Happy Hare or AFC is installed and configured"));
    }

    /**
     * @brief Create a timeout error
     * @param operation Name of the operation that timed out
     * @return AmsError configured for UI display
     */
    static AmsError timeout(const std::string& operation) {
        return AmsError(
            AmsResult::TIMEOUT, operation + " operation timed out", lv_tr("Operation timed out"),
            lv_tr("Try the operation again. If it persists, check for mechanical issues."));
    }

    /**
     * @brief Create a busy error (operation in progress)
     * @param current_op Description of the current operation
     * @return AmsError configured for UI display
     */
    static AmsError busy(const std::string& current_op = "another operation") {
        return AmsError(AmsResult::BUSY, "Cannot start operation: " + current_op + " in progress",
                        lv_tr("AMS is busy"), lv_tr("Wait for the current operation to complete"));
    }

    /**
     * @brief Create a "print in progress" refusal for toolhead-motion ops.
     *
     * PRINTING is refused for every backend. PAUSED is refused only when the
     * backend's firmware macro homes itself (AmsBackend::filament_ops_self_home()
     * — AD5X IFS), because that buried G28 probes a loadcell-Z nozzle into the
     * part. See AmsSubscriptionBackend::refuse_if_printing().
     *
     * @param is_paused        The job is PAUSED rather than PRINTING.
     * @param pause_allows_ops This backend WOULD permit the op on a paused print,
     *                         so pausing is a recovery worth naming. Meaningless
     *                         when @p is_paused (pausing is already the state).
     * @return AmsError configured for UI display
     */
    static AmsError print_active(bool is_paused = false, bool pause_allows_ops = false) {
        // A paused print is the case that actually reaches a user: Klipper's
        // runout handler pauses and prints "load it and press RESUME", so the
        // obvious next move is the Load button. Saying "while printing" there
        // reads as a bug, and "finish or cancel the print" is the opposite of
        // what they want. Give the recovery that does work.
        //
        // Reaching this branch means the backend self-homes (AD5X IFS), so
        // the two recoveries named have to work on THAT machine. Both do: feeding
        // filament past the toolhead sensor by hand re-triggers head_switch_sensor
        // so RESUME continues the job, and cancelling returns the printer to
        // STANDBY where Load/Unload are permitted again.
        if (is_paused) {
            return AmsError(AmsResult::WRONG_STATE,
                            "Filament operation blocked: print paused mid-job and this printer's "
                            "filament macros home the toolhead themselves",
                            lv_tr("Can't move filament while the print is paused"),
                            lv_tr("Feed filament past the sensor by hand, then press Resume — or "
                                  "cancel the print to use Load/Unload"));
        }
        // PRINTING. On a backend that permits filament ops while paused, pausing
        // is the cheap recovery — naming "finish or cancel" there would push the
        // user to throw away a print they could have saved.
        return AmsError(AmsResult::WRONG_STATE, "Filament operation blocked: print in progress",
                        lv_tr("Cannot run filament operation while printing"),
                        pause_allows_ops
                            ? lv_tr("Pause the print first, then load, unload, or change filament")
                            : lv_tr("Finish or cancel the print before loading, unloading, or "
                                    "changing filament"));
    }

    /**
     * @brief Create a "not loaded" error (no filament/tool active)
     * @return AmsError configured for UI display
     */
    static AmsError not_loaded() {
        return AmsError(AmsResult::WRONG_STATE, "No filament or tool is currently loaded",
                        lv_tr("Nothing loaded"),
                        lv_tr("Load a filament first before trying to unload"));
    }

    /**
     * @brief Create a filament jam error
     * @param slot Slot index where jam occurred
     * @param location Description of jam location (e.g., "bowden tube", "extruder")
     * @return AmsError configured for UI display
     */
    static AmsError filament_jam(int slot, const std::string& location = "") {
        std::string loc_detail = location.empty() ? "" : " at " + location;
        return AmsError(AmsResult::FILAMENT_JAM, "Filament jam detected" + loc_detail,
                        lv_tr("Filament jam detected"),
                        lv_tr("Manually clear the jam and retry the operation"), slot);
    }

    /**
     * @brief Create an extruder cold error
     * @param current_temp Current extruder temperature
     * @param required_temp Required temperature for operation
     * @return AmsError configured for UI display
     */
    static AmsError extruder_cold(int current_temp, int required_temp) {
        return AmsError(AmsResult::EXTRUDER_COLD,
                        "Extruder at " + std::to_string(current_temp) + "°C, need " +
                            std::to_string(required_temp) + "°C",
                        lv_tr("Extruder too cold"),
                        fmt::format(lv_tr("Heat the extruder to at least {} before loading "
                                          "filament"),
                                    helix::units::format_display_temp(required_temp)));
    }

    /**
     * @brief Create an unload failed error
     * @param detail Technical detail about the failure
     * @return AmsError configured for UI display
     */
    static AmsError unload_failed(const std::string& detail = "") {
        return AmsError(
            AmsResult::UNLOAD_FAILED, detail.empty() ? "Unload operation failed" : detail,
            lv_tr("Failed to unload filament"),
            lv_tr("Check extruder temperature and try again. Manual removal may be required."));
    }

    /**
     * @brief Create a slot not available error
     * @param noun The backend's word for one position
     * @param slot Slot index that has no filament
     * @return AmsError configured for UI display
     */
    static AmsError slot_not_available(ui::LaneNoun noun, int slot) {
        // The position is a bare prefix, not part of the sentence: every locale
        // that inflects would otherwise have the predicate agree with a noun
        // that changes per backend.
        return AmsError(AmsResult::SLOT_NOT_AVAILABLE,
                        "Slot " + std::to_string(slot) + " has no filament loaded",
                        position_label(noun, slot) + ": " + lv_tr("No filament"),
                        lv_tr("Load filament first"), slot);
    }

    /**
     * @brief Create an error for a slot that cannot take this operation now
     * @param noun The backend's word for one position
     * @param slot Slot index asked about
     * @param reason filament_op_eligibility_reason() for the slot
     * @return AmsError configured for UI display
     */
    static AmsError slot_ineligible(ui::LaneNoun noun, int slot, const char* reason) {
        return AmsError(AmsResult::WRONG_STATE,
                        "Slot " + std::to_string(slot) + " cannot take the operation: " + reason,
                        position_label(noun, slot) + ": " + lv_tr(reason), "", slot);
    }

    /**
     * @brief Create an invalid slot error
     * @param noun The backend's word for one position
     * @param slot Invalid slot index
     * @param max_slot Maximum valid slot index, 0-based
     * @return AmsError configured for UI display
     */
    static AmsError invalid_slot(ui::LaneNoun noun, int slot, int max_slot) {
        // The bare word, not a composed label: this names the kind of thing the
        // index was supposed to be, not a position that exists. tool_out_of_range()
        // below reads the same way. Bare prefix before the colon for the same
        // reason as slot_not_available(): the frame cannot agree with a noun
        // that varies per backend, and the suggestion's noun is the body's.
        const std::string word = ui::noun_text(noun);
        // The span the labels show. A backend that has reported no positions has
        // no span to offer.
        const int highest = ui::lane_number(max_slot);
        const std::string suggestion =
            highest >= 0
                ? fmt::format(lv_tr("Select a valid number ({}-{})"), ui::lane_number(0), highest)
                : lv_tr("Select a valid number");
        return AmsError(AmsResult::INVALID_SLOT,
                        "Slot " + std::to_string(slot) + " out of range (0-" +
                            std::to_string(max_slot) + ")",
                        word + ": " + lv_tr("Invalid number"), suggestion, slot);
    }

    /**
     * @brief Create a tool number out of range error
     * @param tool_number Invalid gcode tool index
     * @return AmsError configured for UI display
     */
    static AmsError tool_out_of_range(int tool_number) {
        // tool_label() returns empty for a negative index; fall back to the raw
        // number there so the logged detail still names what was passed in.
        const std::string label = helix::ui::tool_label(tool_number);
        return AmsError(AmsResult::INVALID_TOOL,
                        "Tool " + (label.empty() ? std::to_string(tool_number) : label) +
                            " out of range",
                        lv_tr("Invalid tool number"), lv_tr("Select a valid tool"));
    }

    /**
     * @brief Create a wrong state error
     * @param current_state Description of current state
     * @param required_state Description of required state
     * @return AmsError configured for UI display
     */
    static AmsError wrong_state(const std::string& current_state,
                                const std::string& required_state) {
        return AmsError(AmsResult::WRONG_STATE,
                        "Cannot perform operation in state: " + current_state +
                            ", need: " + required_state,
                        lv_tr("Cannot perform this action now"),
                        lv_tr("Wait for the current operation to complete or cancel it first"));
    }

    /**
     * @brief Create a G-code command failed error
     * @param command The G-code command that failed
     * @param response Error response from Klipper
     * @return AmsError configured for UI display
     */
    static AmsError command_failed(const std::string& command, const std::string& response) {
        return AmsError(AmsResult::COMMAND_FAILED, "Command '" + command + "' failed: " + response,
                        lv_tr("Command failed"), lv_tr("Check Klipper console for details"));
    }

    /**
     * @brief Create a not supported error
     * @param feature Description of the unsupported feature
     * @return AmsError configured for UI display
     */
    static AmsError not_supported(const std::string& feature) {
        return AmsError(AmsResult::NOT_SUPPORTED, feature + " is not supported by this backend",
                        lv_tr("Feature not available"),
                        lv_tr("This feature requires different hardware or configuration"));
    }

    /**
     * @brief A device action that moves the printer, refused while a print holds it
     * @return AmsError configured for UI display
     */
    static AmsError busy_with_print() {
        return AmsError(AmsResult::WRONG_STATE, "Machine motion refused: a print holds the printer",
                        lv_tr("Printer is busy with a print"),
                        lv_tr("Finish or cancel the print first"));
    }

    /**
     * @brief Create an invalid parameter error
     * @param detail Description of the invalid parameter
     * @return AmsError configured for UI display
     */
    static AmsError invalid_parameter(const std::string& detail) {
        return AmsError(AmsResult::WRONG_STATE, detail, lv_tr("Invalid parameter"),
                        lv_tr("Check the provided value and try again"));
    }

    /**
     * @brief A material name IMoonrakerAPI::is_safe_material_param() refuses
     * @param material The refused name, for the log
     * @param rest_saved The edit's other writes went out without it, so the
     *        error is a partial success that says so. A backend whose command
     *        cannot go without a material sends nothing and passes false, and
     *        the message then says the whole edit was not saved, since the
     *        edit screen shows only user_msg.
     * @param one_word The firmware takes the material as one word (INDX's
     *        TYPE=), so a space is refused too and the advice says so.
     * @return AmsError configured for UI display
     */
    static AmsError material_not_sendable(const std::string& material, bool rest_saved,
                                          bool one_word = false) {
        if (one_word) {
            const std::string technical =
                "Material '" + material + "' cannot be sent as a one-word G-code parameter";
            AmsError err(AmsResult::COMMAND_FAILED, technical,
                         rest_saved ? lv_tr("Couldn't save the material name")
                                    : lv_tr("Nothing was saved. Rename the material as one word "
                                            "using letters, digits, and + - _ . ( ) /"),
                         rest_saved ? lv_tr("Everything else was saved. Rename the material as "
                                            "one word using letters, digits, and + - _ . ( ) /")
                                    : "");
            err.partially_applied = rest_saved;
            return err;
        }
        const std::string technical =
            "Material '" + material +
            "' contains characters that cannot be sent as a G-code parameter";
        if (!rest_saved) {
            return AmsError(AmsResult::COMMAND_FAILED, technical,
                            lv_tr("Nothing was saved. Rename the material using letters, "
                                  "digits, spaces, and + - _ . ( ) /"),
                            "");
        }
        AmsError err(AmsResult::COMMAND_FAILED, technical, lv_tr("Couldn't save the material name"),
                     lv_tr("Everything else was saved. Rename the material using "
                           "letters, digits, spaces, and + - _ . ( ) /"));
        err.partially_applied = true;
        return err;
    }

    /**
     * @brief Create a result that tells the resume dispatcher to surface a
     * restart-from-beginning modal instead of firing RESUME.
     *
     * Used when virtual_sdcard.is_active=false coexists with
     * print_stats.state="paused" — a state Snapmaker U1 enters after a
     * level-2 abort exception (dirty bed #532, sensor failures, etc.).
     * pause_resume.resume() runs to completion but has no SD context, so
     * the print is effectively terminated; the only recovery is
     * SDCARD_RESET_FILE + CANCEL_PRINT_BASE + a fresh print start.
     *
     * @param detail Optional technical detail (logged, not user-shown)
     * @param reason Optional authored explanation of why restart is required
     *               (e.g. "The bed was reported dirty, so this print cannot
     *               resume."), shown to the user in place of the raw firmware
     *               pause text. Empty means the backend has not authored one
     *               for this cause; the caller falls back to firmware text.
     */
    static AmsError resume_requires_restart(const std::string& detail = "",
                                            const std::string& reason = "") {
        return AmsError(AmsResult::RESUME_REQUIRES_RESTART,
                        detail.empty() ? "virtual_sdcard.is_active=false; RESUME would no-op"
                                       : detail,
                        reason, lv_tr("Restart from the beginning to recover"));
    }
};

} // namespace helix

// ============================================================================
// AMS errors — the one place an AmsError becomes user-visible
// ============================================================================

namespace helix::ui {

/**
 * @brief Compose the visible body of an AmsError toast.
 *
 * @p context is the operation name, and it is only worth passing when the
 * backend's own @c user_msg would not already say which operation failed.
 * Every load/unload/eject/tool-change factory in AmsErrorHelper writes a
 * complete sentence ("Failed to unload filament", "Slot 2 is empty"), so
 * prefixing those produced "Unload failed: Failed to unload filament" — pure
 * duplication that also ate a line of a 480x272 toast. The generic results
 * (COMMAND_FAILED -> "Command failed", WRONG_STATE -> "Cannot perform this
 * action now") name nothing, which is where a context word earns its place.
 */
[[nodiscard]] inline std::string ams_error_body(const AmsError& err, const char* context) {
    std::string body =
        err.user_msg.empty() ? std::string(ams_result_to_string(err.result)) : err.user_msg;
    if (context && *context) {
        body = std::string(context) + ": " + body;
    }
    return body;
}

/**
 * @brief Report an AmsError to the user, suggestion included.
 *
 * Every backend fills AmsError::suggestion, and it is the half that gets the
 * user unstuck: "Pause the print first, then load, unload, or change filament"
 * beside "Cannot run filament operation while printing". This is the one
 * renderer, so no call site open-codes `NOTIFY_ERROR(..., err.user_msg)` and
 * drops it.
 *
 * The technical message is logged, not shown.
 *
 * @param err     The failure. A successful AmsError is ignored.
 * @param context Optional operation name — see ams_error_body().
 */
inline void notify_ams_error(const AmsError& err, const char* context = nullptr) {
    if (err.success()) {
        return;
    }
    const std::string body = ams_error_body(err, context);
    spdlog::error("[USER] {} [{}] {}", body, ams_result_to_string(err.result), err.technical_msg);
    publish_detail_notification(NoticeSeverity::ERROR, body, err.suggestion);
}

/**
 * @brief Same, at warning severity — for a refusal the UI predicted itself.
 *
 * A pre-guard that declines before dispatching (the filament surfaces' print
 * gate) is not a failure the printer reported, so it does not deserve the error
 * tone or the error chime.
 */
inline void notify_ams_warning(const AmsError& err, const char* context = nullptr) {
    if (err.success()) {
        return;
    }
    const std::string body = ams_error_body(err, context);
    spdlog::warn("[USER] {} [{}] {}", body, ams_result_to_string(err.result), err.technical_msg);
    publish_detail_notification(NoticeSeverity::WARNING, body, err.suggestion);
}

} // namespace helix::ui
