// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "remote_screen_http_server.h"

#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/// Web Setup's Z offset by material (docs/devel/WEB_SETUP.md,
/// "Z offset by material"): the screen's rows, saved through the screen's own queue to the printer.
namespace helix::web_setup {

/**
 * @brief The Z offset routes, run on the UI thread (same handoff as the other routes).
 *
 * A save writes the printer (save_variables, or a line of its config), one at a time
 * through the state's queue, so a POST answers 202 and the page polls GET until
 * `pending` is 0; `results` then holds each save's message. All values are checked before
 * any is queued. One-deep revert per printer: each offset written back the same way.
 */
class ZOffsetEndpoint {
  public:
    using Done = std::function<void(bool ok, const std::string& message)>;
    struct Env {
        std::function<std::optional<std::string>(const std::string& stem)> read_xml;
        std::function<std::string(const std::string&)> translate;
        /// 0 no storage, 1 the helper macros need an update, 2 ready
        /// (material_zoffset::Status).
        std::function<int()> status;
        /// The printer's table has been read since it (re)connected: before that an
        /// empty table means "not read yet".
        std::function<bool()> table_loaded;
        /// Firmware that supervises HelixScreen provides the macros itself.
        std::function<bool()> firmware_supervised;
        /// The later setup steps still to do, as the page shows them
        /// (material_zoffset::setup_steps).
        struct LaterSteps {
            bool print_start = false; ///< the line in PRINT_START
            bool slicer = false;      ///< the material in the slicer's start line
            bool managed = false;     ///< one slicer line where the firmware keeps PRINT_START
        };
        std::function<LaterSteps()> later_steps;
        std::string macro_line;
        std::string slicer_line;
        std::string managed_line;
        /// The rows' materials as the screen lists them now, "DEFAULT" first.
        std::function<std::vector<std::string>()> materials;
        std::function<std::optional<int>(const std::string& material)> stored_microns;
        std::function<std::string(const std::string& material)> note;
        /// What a row's keypad confirm runs.
        std::function<void(const std::string& material, double mm, Done done)> save;
        std::function<bool()> enabled;
        std::function<void(bool)> set_enabled;
        std::function<bool()> pa_ready;
        std::function<bool()> pa_enabled;
        std::function<void(bool)> set_pa_enabled;
        std::function<std::string()> printer_id;
        double max_mm = 1.0;
        int decimals = 3;
    };

    explicit ZOffsetEndpoint(Env env);

    SetupReply handle(SetupRoute route, const std::string& body);
    bool can_revert() const {
        return revert_.has_value();
    }
    /// Drops the pending revert and forgets saves in flight: the server stopped, the
    /// printer changed, or every paired browser was forgotten.
    void forget();

  private:
    SetupReply get() const;
    SetupReply apply(const std::string& body);
    SetupReply revert();

    /// The saves a request queued: shared with their callbacks, which outlive nothing
    /// they do not hold.
    struct Flight {
        int pending = 0;
        std::vector<std::tuple<std::string, bool, std::string>> results;
    };
    /// Queues @p offsets through Env::save into a new flight.
    void queue(const std::vector<std::pair<std::string, double>>& offsets);

    struct Revert {
        std::string printer;
        std::map<std::string, std::optional<int>> microns; ///< nullopt: it had no entry
        std::map<std::string, int> wrote;                  ///< What the POST stored, in microns
        std::optional<bool> enabled;
        std::optional<bool> pa_enabled;
    };

    Env env_;
    std::shared_ptr<Flight> flight_ = std::make_shared<Flight>();
    std::optional<Revert> revert_;
};

/// The endpoint's Env in the app: MaterialZOffsetState and the Settings page's functions.
ZOffsetEndpoint::Env app_zoffset_env();

} // namespace helix::web_setup
