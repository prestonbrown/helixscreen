// SPDX-License-Identifier: GPL-3.0-or-later

#include "macro_edit_ui.h"

#include "app_globals.h"
#include "filament_op_heater.h"
#include "i_moonraker_api.h"
#include "klipper_config_includes.h"
#include "moonraker_types.h"
#include "platform_info.h"
#include "print_job_state.h"
#include "printer_discovery.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "translation_loader.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <map>
#include <memory>
#include <mutex>
#include <set>

#include "hv/json.hpp"

namespace helix::ui {

using nlohmann::json;

namespace {

/// Where in its macro @p edit's line goes.
std::string add_place(const macro_edit::MacroEdit& edit) {
    if (edit.at_start) {
        return fmt::format(fmt::runtime(lv_tr("{}, add at the start:")), edit.macro);
    }
    if (edit.at_end) {
        return fmt::format(fmt::runtime(lv_tr("{}, add at the end:")), edit.macro);
    }
    return fmt::format(fmt::runtime(lv_tr("{}, add after the line \"{}\":")), edit.macro,
                       edit.previous);
}

} // namespace

void add_text_block(std::string& text, const std::string& head,
                    const std::vector<std::string>& lines) {
    if (!text.empty()) {
        text += "\n\n";
    }
    text += head;
    for (const auto& line : lines) {
        text += "\n    " + line;
    }
}

void add_macro_edit_text(std::string& text, const macro_edit::MacroEdit& edit) {
    if (edit.removed) {
        add_text_block(text, fmt::format(fmt::runtime(lv_tr("{}, remove:")), edit.macro),
                       {edit.line});
    } else if (!edit.replaces.empty()) {
        add_text_block(text, fmt::format(fmt::runtime(lv_tr("{}, replace:")), edit.macro),
                       {edit.replaces});
        text += std::string("\n") + lv_tr("with:") + "\n    " + edit.line;
    } else {
        add_text_block(text, add_place(edit), {edit.line});
    }
}

const char* unsaved_results_text() {
    return lv_tr("Calibration results are waiting to be saved, and a restart would drop "
                 "them. Run SAVE_CONFIG, then try again.");
}

void read_printer_config(PrinterState& state, AsyncLifetimeGuard& lifetime, const char* tag,
                         std::function<void(std::optional<macro_edit::PrinterConfig>)> done) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || !printer_reachable(state)) {
        done(std::nullopt);
        return;
    }
    struct ReadOnly {
        std::mutex mutex;
        std::set<std::string> paths;
    };
    auto read_only = std::make_shared<ReadOnly>();
    auto seen = [read_only](const std::string& path, const FileInfo& info) {
        // A listing that says nothing about permissions locks nothing.
        if (!info.permissions.empty() && info.permissions.find('w') == std::string::npos) {
            std::lock_guard<std::mutex> lock(read_only->mutex);
            read_only->paths.insert(path);
        }
    };
    const std::string label = tag;
    auto loaded = lifetime.bg_cb(
        "MacroEditUi::files",
        [&state, &lifetime, api, read_only, done,
         label](const std::set<std::string>&, const std::map<std::string, std::string>& files) {
            if (get_moonraker_api() != api) {
                done(std::nullopt);
                return;
            }
            macro_edit::PrinterConfig config;
            config.files = files;
            config.write_refused = firmware_supervised();
            {
                std::lock_guard<std::mutex> lock(read_only->mutex);
                config.read_only = read_only->paths;
            }
            const auto& macros = state.get_discovery().macros();
            config.loaded_macros.assign(macros.begin(), macros.end());
            api->advanced().get_save_config_pending_items(
                lifetime.bg_cb("MacroEditUi::pending",
                               [done, config](const json& items) {
                                   auto complete = config;
                                   complete.save_config_pending =
                                       items.is_object() && !items.empty();
                                   done(std::move(complete));
                               }),
                lifetime.bg_cb(
                    "MacroEditUi::pending_failed", [done, label](const MoonrakerError& err) {
                        spdlog::warn("[{}] Staged values unknown: {}", label, err.message);
                        done(std::nullopt);
                    }));
        });
    auto failed =
        lifetime.bg_cb("MacroEditUi::read_failed", [done, label](const std::string& error) {
            spdlog::warn("[{}] Could not read the config: {}", label, error);
            done(std::nullopt);
        });
    system::walk_include_graph("printer.cfg", system::api_config_list(*api, ".cfg", seen),
                               system::api_config_download(*api), loaded, failed);
}

void when_restart_is_safe(PrinterState& state, AsyncLifetimeGuard& lifetime, const char* tag,
                          std::function<void(IMoonrakerAPI&)> go,
                          std::function<void(const std::string& why)> refuse) {
    IMoonrakerAPI* api = get_moonraker_api();
    if (!api || !printer_reachable(state)) {
        refuse(lv_tr("No connection to the printer."));
        return;
    }
    if (job_holds_machine(state.print_state().get_print_lifecycle())) {
        refuse(lv_tr("A print is running. Try again when it ends."));
        return;
    }
    const std::string label = tag;
    api->advanced().get_save_config_pending_items(
        lifetime.bg_cb("MacroEditUi::apply",
                       [api, go, refuse](const json& items) {
                           if (get_moonraker_api() != api) {
                               refuse(lv_tr("The printer changed."));
                               return;
                           }
                           if (items.is_object() && !items.empty()) {
                               refuse(unsaved_results_text());
                               return;
                           }
                           go(*api);
                       }),
        lifetime.bg_cb("MacroEditUi::apply_failed", [refuse, label](const MoonrakerError& err) {
            spdlog::warn("[{}] Staged values unknown: {}", label, err.message);
            refuse(lv_tr("Could not check for unsaved calibration results. Try again."));
        }));
}

} // namespace helix::ui
