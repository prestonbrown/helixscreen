// SPDX-License-Identifier: GPL-3.0-or-later

#include "maker_settings.h"

#include "app_globals.h"
#include "core/process_table.h"
#include "helix_fs.h"
#include "lvgl.h"
#include "runtime_config.h"
#include "system/process_runner.h"
#include "system_power.h"
#include "u1_stock_screen.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <utility>

namespace helix::maker_settings {

namespace {

using printer::DeviceAction;

/// The refusal both makers' rows give while Klipper's state is not known: a print may
/// be running.
std::string state_unknown_text() {
    return lv_tr("Waiting for the printer's status; try again once it is connected");
}

// ---------------------------------------------------------------------------
// Creality K1: the servers Creality Print and the Creality Cloud app talk to
// ---------------------------------------------------------------------------

/// Runs scripts/lib/installer/competing_uis.sh#apply_k1_creality_backend, the function the
/// installer and updates use, with one fixed word: on or off.
constexpr const char* kCrealityScript = "/scripts/k1-creality-services.sh";
/// The script's exit code for "the servers followed, but the choice was not saved".
constexpr int kCrealityExitNotSaved = 3;
/// The script stops each server with a second's grace and waits a few for one to start.
constexpr int kCrealityTimeoutSeconds = 30;
constexpr const char* kCrealityServers[] = {"master-server", "app-server", "web-server"};

/// Creality's own firmware, with or without the Helper Script. Simple AF removes the
/// stock start script and the servers with it.
bool is_creality_k1(const Host& h) {
    if (h.board != board::Board::K1) {
        return false;
    }
    return h.simulated || (fs::exists(h.root + "/etc/init.d/S99start_app") &&
                           fs::exists(h.root + "/usr/bin/master-server") &&
                           fs::exists(h.install_root + kCrealityScript));
}

/// Whether @p cmdline's program is one of the servers, wherever it was started from.
bool is_creality_server(const std::string& cmdline) {
    const std::string program = cmdline.substr(0, cmdline.find(' '));
    const std::string name = program.substr(program.rfind('/') + 1);
    return std::any_of(std::begin(kCrealityServers), std::end(kCrealityServers),
                       [&](const char* server) { return name == server; });
}

bool creality_servers_running(const std::string& root) {
    const auto processes = proc::read_process_table(root + "/proc");
    return std::any_of(processes.begin(), processes.end(),
                       [](const proc::ProcMatch& p) { return is_creality_server(p.cmdline); });
}

/// The simulated host's servers.
std::atomic<bool> s_simulated_on{true};

Setting creality_services(const Host& host) {
    Setting s;
    s.action = DeviceAction::toggle(
        "row_creality_services", "Creality Print and Cloud", "creality", {}, "lan",
        "Needed for Creality Print and the Creality Cloud app. Uses about 25 MB of memory.");
    // Three servers starting or stopping on two cores and 210 MB can starve Klipper.
    s.refusal = [unknown = state_unknown_text(),
                 busy = std::string(lv_tr("Not while printing: starting or stopping Creality's "
                                          "services could disturb the print"))](bool known,
                                                                                bool active) {
        return !known ? unknown : active ? busy : std::string();
    };
    s.read = [host] {
        return host.simulated ? s_simulated_on.load() : creality_servers_running(host.root);
    };
    s.apply = [host, read = s.read,
               starting = std::string(lv_tr("Starting Creality's services...")),
               stopping = std::string(lv_tr("Stopping Creality's services...")),
               not_saved = std::string(lv_tr("Changed for now, but the choice could not be "
                                             "saved and may not last")),
               start_failed = std::string(lv_tr("Creality's services did not start")),
               stop_failed = std::string(lv_tr("Creality's services did not stop"))](
                  bool on, const auto& progress) -> std::string {
        progress(on ? starting : stopping);
        bool ran = true;
        bool saved = true;
        if (host.simulated) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            s_simulated_on = on;
        } else {
            // Through sh: an update unpacked by Moonraker leaves scripts without their exec bit.
            const CommandResult result =
                run_process({"/bin/sh", host.install_root + kCrealityScript, on ? "on" : "off"},
                            kCrealityTimeoutSeconds);
            saved = result.exit_code != kCrealityExitNotSaved;
            ran = result.succeeded() || !saved;
            if (!result.succeeded()) {
                spdlog::error(
                    "[MakerSettings] {} {} failed (exit {}{}): {}", kCrealityScript,
                    on ? "on" : "off", result.exit_code, result.timed_out ? ", timed out" : "",
                    result.error.empty() ? last_output_line(result.output) : result.error);
            }
        }
        if (ran && read() == on) {
            return saved ? std::string() : not_saved;
        }
        return on ? start_failed : stop_failed;
    };
    return s;
}

// ---------------------------------------------------------------------------
// Snapmaker U1: back to the stock screen
// ---------------------------------------------------------------------------

/// The trigger file's path, or nullptr off stock firmware: the platform hook names it
/// there and nowhere else.
const char* restore_trigger(const Host& h) {
    if (h.simulated) {
        return h.board == board::Board::SnapmakerU1 ? "simulated" : nullptr;
    }
    return std::getenv(u1::kRestoreTriggerEnv);
}

bool is_snapmaker_u1_stock(const Host& h) {
    return u1::restore_stock_screen_offered(restore_trigger(h));
}

Setting snapmaker_restore_stock(const Host& host) {
    Setting s;
    s.action = DeviceAction::button("row_restore_stock_screen", "Restore Stock Screen", "snapmaker",
                                    "undo", "Switch back to the Snapmaker screen");
    const std::string failed = lv_tr("Could not restore the stock screen");
    s.refusal = [host, failed, unknown = state_unknown_text(),
                 busy = std::string(lv_tr("Cannot restore the stock screen while printing"))](
                    bool known, bool active) -> std::string {
        switch (u1::decide_restore_stock(restore_trigger(host), known, active)) {
        case u1::RestoreStockVerdict::Proceed:
            return {};
        case u1::RestoreStockVerdict::StateUnknown:
            return unknown;
        case u1::RestoreStockVerdict::JobActive:
            return busy;
        case u1::RestoreStockVerdict::NotOffered:
            break;
        }
        return failed;
    };
    s.confirm = Confirm{
        lv_tr("Restore Stock Screen"),
        lv_tr("The printer restarts with the Snapmaker screen, and HelixScreen no longer starts. "
              "Your HelixScreen settings stay on the printer; run the installer again to come "
              "back."),
        lv_tr("Restore")};
    s.apply = [host, failed, restarting = std::string(lv_tr("Restarting the printer...")),
               no_restart = std::string(
                   lv_tr("Could not restart the printer; the stock screen was not restored"))](
                  bool, const auto& progress) -> std::string {
        if (host.simulated) {
            progress(restarting);
            return {};
        }
        const char* path = restore_trigger(host);
        if (!u1::restore_stock_screen_offered(path) || !u1::write_restore_trigger(path)) {
            return failed;
        }
        progress(restarting);
        // The boot delegate restores the stock screen at the next boot. A trigger
        // left behind by a reboot that never happened would fire at some later,
        // unasked-for boot, so it goes when the reboot does not dispatch.
        if (SystemPower::reboot_local() != PowerResult::Dispatched) {
            std::remove(path);
            return no_restart;
        }
        return {};
    };
    return s;
}

/// One maker's firmware: how to recognize it, and what it offers.
struct Provider {
    const char* title; ///< the maker's name; a proper noun, never translated
    bool (*matches)(const Host&);
    std::vector<Setting (*)(const Host&)> settings;
};

const std::vector<Provider>& providers() {
    static const std::vector<Provider> table = {
        {"CREALITY", is_creality_k1, {creality_services}},
        {"SNAPMAKER", is_snapmaker_u1_stock, {snapmaker_restore_stock}},
    };
    return table;
}

} // namespace

Host current_host() {
    Host host;
#ifdef HELIX_ENABLE_MOCKS
    if (const std::string mocked = get_runtime_config()->mock_maker_host(); !mocked.empty()) {
        host.simulated = true;
        for (int i = 0; i < board::kBoardCount; ++i) {
            const auto board = static_cast<board::Board>(i);
            if (mocked == (board::info)(board).key) {
                host.board = board;
            }
        }
        return host;
    }
#endif
    host.board = board::current();
    host.install_root = app_get_install_root();
    return host;
}

std::optional<Section> section_for(const Host& host) {
    for (const Provider& p : providers()) {
        if (!p.matches(host)) {
            continue;
        }
        Section section;
        section.title = p.title;
        for (const auto& make : p.settings) {
            section.settings.push_back(make(host));
        }
        return section;
    }
    return std::nullopt;
}

} // namespace helix::maker_settings
