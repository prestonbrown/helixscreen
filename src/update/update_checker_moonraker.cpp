// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "app_constants.h"
#include "app_globals.h"
#include "board_identity.h"
#include "core/file_io.h"
#include "core/observer_factory.h"
#include "core/update_queue.h"
#include "firmware_update_check.h"
#include "helix_version.h"
#include "host_identity.h"
#include "i_moonraker_api.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "klipper_config_includes.h"
#include "lvgl.h"
#include "moonraker_config_manager.h"
#include "notice.h"
#include "platform_info.h"
#include "platform_table.h"
#include "print_lifecycle_state.h"
#include "printer_print_state.h"
#include "printer_state.h"
#include "replace_method_callback.h"
#include "spdlog/spdlog.h"
#include "system/helix_paths.h"
#include "system/moonraker_local_probe.h"
#include "system/update_checker.h"
#include "system/update_rollback.h"
#include "update_manager_status.h"
#include "utils/network_validation.h"
#include "version.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <unistd.h>

#include "hv/json.hpp"

using namespace helix;

using json = nlohmann::json;

namespace {

/// A sentinel younger than this may still be answering helixscreen-update.service's
/// sentinel check, ten seconds after the tree changed.
constexpr int kFreshSentinelSeconds = 30;

} // namespace

std::string UpdateChecker::platform_asset_name() {
    // Unversioned zip matches the release.yml upload layout and the name
    // Moonraker Update Manager looks up via release_info.json's asset_name.
    //
    // Static and single-sourced on purpose (#993): repair_release_info() must
    // compare against the same expression the rest of the code means by
    // "our asset", not a copy of it.
    // A build packaged per board (armv7) was installed from its board's zip, so that is
    // the name; a board with no package of its own has none.
    const std::string key =
        helix::platform::package_asset_key(helix::platform::current_key(), helix::board::current());
    return key.empty() ? std::string() : "helixscreen-" + key + ".zip";
}

std::string UpdateChecker::get_platform_asset_name() const {
    return platform_asset_name();
}

UpdateChecker::ReleaseInfoRepair
UpdateChecker::repair_release_info(const std::string& install_root) {
    if (install_root.empty()) {
        return ReleaseInfoRepair::Absent;
    }

    const std::string path = install_root + "/release_info.json";
    const std::string want = platform_asset_name();
    if (want.empty()) {
        // No package of its own to name: rewriting would only lose the one that is there.
        spdlog::debug("[UpdateChecker] This board has no release asset; {} left as it is", path);
        return ReleaseInfoRepair::NotNeeded;
    }

    // Parse defensively: this is on-disk, user-facing JSON that may be absent,
    // empty, truncated, or not an object.
    json existing = json::object();
    bool have_file = false;
    {
        std::ifstream in(path);
        if (in.is_open()) {
            have_file = true;
            json parsed = json::parse(in, nullptr, /*allow_exceptions=*/false);
            if (parsed.is_discarded()) {
                spdlog::info("[UpdateChecker] {} is not valid JSON — rewriting", path);
            } else if (!parsed.is_object()) {
                spdlog::info("[UpdateChecker] {} is not a JSON object — rewriting", path);
            } else {
                existing = std::move(parsed);
            }
        }
    }

    if (!have_file) {
        // A dev build resolves its install root to the source checkout (the
        // resolver accepts .../build/bin too), so creating the file whenever it
        // is missing would drop an untracked release_info.json into the repo.
        // Only a deployed layout — binary directly under <root>/bin — gets one.
        if (!is_deployed_layout(install_root)) {
            spdlog::debug("[UpdateChecker] No release_info.json at {} and no deployed "
                          "install layout — nothing to repair",
                          path);
            return ReleaseInfoRepair::Absent;
        }
    }

    std::string current;
    if (const auto it = helix::json_util::read_field<std::string>(existing, "asset_name")) {
        current = *it;
    }
    if (current == want) {
        // Already correct — do not touch the file. No boot-time disk churn, and
        // it keeps the repair log line below meaningful when it does appear.
        spdlog::debug("[UpdateChecker] release_info.json asset_name is correct ({})", want);
        return ReleaseInfoRepair::NotNeeded;
    }

    // Preserve every other key (Moonraker tolerates extras), replacing only the
    // fields that are missing or unusable.
    auto sane_field = [&existing](const char* key, const std::string& fallback) {
        const std::string v = helix::json_util::safe_string(existing, key, fallback);
        return v.empty() ? fallback : v;
    };
    json repaired = existing;
    repaired["project_name"] = sane_field("project_name", "helixscreen");
    repaired["project_owner"] = sane_field("project_owner", "prestonbrown");
    repaired["version"] = sane_field("version", std::string("v") + HELIX_VERSION);
    repaired["asset_name"] = want;

    spdlog::info("[UpdateChecker] Repairing release_info.json asset_name: '{}' -> '{}' ({})",
                 current.empty() ? "<missing>" : current, want, path);

    // Resolve symlinks BEFORE renaming. The installer symlinks install-dir files
    // out to printer_data, and rename(2) onto a symlink replaces the symlink
    // itself rather than writing through it (prestonbrown/helixscreen#1176).
    const std::string target_path = helix::paths::write_target(path);

    // Fsync so a power cut on flash-backed storage cannot leave a zero-length
    // file (#943). A read-only rootfs or root-owned install dir is never fatal:
    // the app boots fine, self-update just stays broken until the installer runs.
    if (!helix::text_io::write_file_atomic(target_path,
                                           helix::json_util::safe_dump(repaired) + "\n",
                                           helix::text_io::Durability::Fsync)) {
        spdlog::warn("[UpdateChecker] Cannot repair release_info.json: write {} failed: {}",
                     target_path, strerror(errno));
        return ReleaseInfoRepair::Failed;
    }

    spdlog::info("[UpdateChecker] Repaired release_info.json at {}", target_path);
    return ReleaseInfoRepair::Repaired;
}

// External update detection (Moonraker notify_update_response)

void UpdateChecker::handle_external_update_complete() {
    spdlog::info("[UpdateChecker] Moonraker completed external update of HelixScreen — restarting");

    // Write sentinel so helixscreen-update.service (systemd path watcher) skips
    // its restart — we're handling it here.  Same sentinel as self-update path.
    write_self_restart_sentinel();
    { std::ofstream ofs_legacy(app_constants::update::legacy_self_restart_sentinel()); }

    // Write restart marker so watchdog knows this exit is expected
    {
        std::string marker = app_constants::update::update_restart_marker_path();
        std::ofstream ofs(marker);
        if (ofs) {
            spdlog::info("[UpdateChecker] Wrote update restart marker: {}", marker);
        } else {
            spdlog::warn("[UpdateChecker] Failed to write update restart marker: {}", marker);
        }
    }

    // Restart strategy: same as do_install() but simpler — Moonraker already
    // replaced the binary on disk, we just need to restart the process.
    bool supervised = getenv("INVOCATION_ID") || getenv("HELIX_SUPERVISED");

    if (!supervised) {
        // No watchdog/systemd — fork+exec the new binary before exiting.
        // app_get_install_root() works from the executable path stored at
        // startup, so the binary Moonraker replaced does not change its answer.
        char** argv = app_get_stored_argv();
        std::string install_root = app_get_install_root();
        std::string bin_path = install_root.empty() ? "" : install_root + "/bin/helix-screen";

        if (!bin_path.empty() && argv) {
            spdlog::info("[UpdateChecker] Not supervised — fork+exec restart: {}", bin_path);
            spdlog::default_logger()->flush();

            pid_t pid = fork();
            if (pid < 0) {
                spdlog::error("[UpdateChecker] Fork failed: {} — falling back to _exit(0)",
                              strerror(errno));
                spdlog::default_logger()->flush();
            } else if (pid == 0) {
                usleep(200000); // 200ms for parent to exit
                execv(bin_path.c_str(), argv);
                ::_exit(127);
            }
        }
    }

    spdlog::info("[UpdateChecker] Restarting to apply external update (supervised={})", supervised);
    spdlog::default_logger()->flush();
    ::_exit(0);
}

// Static helpers

std::vector<std::string>
UpdateChecker::self_restart_sentinel_dirs(const std::string& install_root) {
    std::vector<std::string> dirs;
    const auto slash = install_root.find_last_of('/');
    if (!install_root.empty() && slash != std::string::npos) {
        dirs.push_back(install_root.substr(0, slash) + "/.helixscreen");
    }
    const std::string fallback = app_constants::update::backup_fallback_dir();
    if (dirs.empty() || dirs.front() != fallback) {
        dirs.push_back(fallback);
    }
    return dirs;
}

namespace {
std::vector<std::string> self_restart_sentinels() {
    const std::string& override_root = helix::update::detail::sentinel_install_root_ref();
    std::vector<std::string> paths;
    for (const auto& dir : UpdateChecker::self_restart_sentinel_dirs(
             override_root.empty() ? app_get_install_root() : override_root)) {
        paths.push_back(dir + "/self_restart_sentinel");
    }
    return paths;
}
} // namespace

bool UpdateChecker::write_self_restart_sentinel(int installer_pid) {
    bool wrote = false;
    for (const auto& sentinel : self_restart_sentinels()) {
        const std::string dir = std::filesystem::path(sentinel).parent_path().string();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            spdlog::warn("[UpdateChecker] Failed to create {}: {}", dir, ec.message());
        }
        std::ofstream ofs(sentinel, std::ios::trunc);
        if (!ofs) {
            spdlog::warn("[UpdateChecker] Failed to write sentinel: {}", sentinel);
            continue;
        }
        if (installer_pid > 0) {
            ofs << installer_pid << "\n";
        }
        spdlog::info("[UpdateChecker] Wrote self-restart sentinel: {}", sentinel);
        wrote = true;
    }
    return wrote;
}

bool UpdateChecker::sentinel_installer_running() {
    for (const auto& sentinel : self_restart_sentinels()) {
        std::ifstream in(sentinel);
        long pid = 0;
        if (!(in >> pid) || pid <= 0) {
            continue; // no file, or written without an installer (a restart is underway)
        }
        // A live pid is only the installer while it still runs install.sh: a
        // reused pid belongs to something else.
        std::ifstream cmdline("/proc/" + std::to_string(pid) + "/cmdline");
        std::string args((std::istreambuf_iterator<char>(cmdline)),
                         std::istreambuf_iterator<char>());
        if (args.find("install.sh") != std::string::npos) {
            return true;
        }
    }
    return false;
}

void UpdateChecker::settle_self_restart_sentinel(bool installed) {
    if (installed) {
        return;
    }
    // Nothing was installed, so no restart follows: a sentinel left behind would
    // make helixscreen-update.service skip the restart after a later Moonraker update.
    for (const auto& sentinel : self_restart_sentinels()) {
        std::error_code ec;
        std::filesystem::remove(sentinel, ec);
    }
}

// Channel setting and Moonraker's update entry

bool UpdateChecker::stanza_file_editable(const std::string& file, bool mod_host) {
    if (!mod_host)
        return true;
    const size_t slash = file.find_last_of('/');
    return (slash == std::string::npos ? file : file.substr(slash + 1)) == "user.moonraker.conf";
}

void UpdateChecker::sync_moonraker_channel() {
    sync_moonraker_channel_for(app_get_install_root());
}

namespace {

constexpr const char* kMoonrakerConf = "moonraker.conf";
constexpr const char* kHelixStanza = "update_manager helixscreen";
/// The only channel the stanza ever names (update_manager_web_channel in the installer).
constexpr const char* kStanzaChannel = "stable";
/// The stanza's name in machine.update.status's version_info.
constexpr const char* kHelixEntry = "helixscreen";

/// Both name the same directory once `.`, `..`, symlinks and trailing slashes are
/// resolved. Empty never matches: an unknown directory proves nothing.
bool same_directory(const std::string& a, const std::string& b) {
    if (a.empty() || b.empty())
        return false;
    namespace fs = std::filesystem;
    std::error_code ec_a, ec_b;
    const fs::path pa = fs::weakly_canonical(helix::paths::strip_trailing_slash(a), ec_a);
    const fs::path pb = fs::weakly_canonical(helix::paths::strip_trailing_slash(b), ec_b);
    return !ec_a && !ec_b && pa == pb;
}

} // namespace

void UpdateChecker::defer_moonraker_sync_until_job_ends(const std::string& install_root) {
    moonraker_sync_root_ = install_root;
    if (moonraker_sync_after_job_)
        return;
    spdlog::info("[UpdateChecker] A job holds the machine; HelixScreen's Moonraker update entry "
                 "is synced when it ends");
    auto& print = get_printer_state().print_state();
    moonraker_sync_after_job_ = helix::ui::observe_print_lifecycle(
        print.get_print_lifecycle_subject(), this,
        [](UpdateChecker* self, PrintState state) {
            if (job_holds_machine(state))
                return;
            // Not from inside the observer that is being dropped.
            self->async_lifetime_.token().defer(
                "UpdateChecker::sync_moonraker_after_job", [self]() {
                    if (!self->moonraker_sync_after_job_)
                        return;
                    self->moonraker_sync_after_job_.reset();
                    spdlog::info("[UpdateChecker] The job ended; "
                                 "syncing the Moonraker update "
                                 "entry");
                    self->sync_moonraker_channel_for(self->moonraker_sync_root_);
                });
        },
        print.get_static_subjects_lifetime());
}

void UpdateChecker::sync_moonraker_channel_with(IMoonrakerAPI* api,
                                                const std::string& install_root) {
    // Firmware that supervises HelixScreen owns moonraker.conf and decides whether
    // Moonraker's update manager tracks HelixScreen at all (#2154).
    if (!api || helix::firmware_supervised())
        return;
    // Whatever updates HelixScreen instead of the app (HELIX_DISABLE_AUTO_UPDATES: a
    // vendor's updater, as FLSUN_Updater is on the FLSUN T1) owns HelixScreen's entry in
    // Moonraker's update manager too, and may be the only way this install updates.
    if (externally_managed_ ? externally_managed_() : updates_externally_managed()) {
        spdlog::debug("[UpdateChecker] Updates are managed outside the app; leaving "
                      "Moonraker's HelixScreen update entry to whatever manages them");
        return;
    }
    moonraker_sync_root_ = install_root;

    // The stanza belongs to whichever HelixScreen the installer put on that machine.
    // A remote screen, or a second instance on another channel, would otherwise
    // impose its channel there, and two of them would restart Moonraker in turn.
    std::string host;
    uint16_t port = helix::kDefaultMoonrakerPort;
    if (!helix::diag::split_host_port(api->get_http_base_url(), host, port) ||
        !helix::is_moonraker_on_same_host(host)) {
        spdlog::debug("[UpdateChecker] Moonraker is not on this host; leaving its update "
                      "channel alone");
        return;
    }

    // Switching the entry needs a Moonraker restart, which drops Klipper's API
    // clients: nothing is written while a job holds the machine, and the sync
    // runs again when it ends.
    if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
        defer_moonraker_sync_until_job_ends(install_root);
        return;
    }

    // Moonraker offers whatever differs from the running version, so on a prerelease
    // the newest stable release would show as an update that is really a downgrade.
    const auto running = helix::version::parse_version(running_version_);
    const bool want_listed =
        get_channel() == UpdateChannel::Stable && running && running->prerelease.empty();
    const bool mod_host = helix::firmware_mod_owns_moonraker_conf();
    // The newest sync wins, and detach() (every printer teardown) also bumps the
    // generation: a new API can reuse the old one's address, so the generation, not
    // the pointer, says this sync is still current.
    const uint64_t gen = ++moonraker_sync_generation_;
    // Taken here on the main thread; the transfer callbacks run on background threads.
    auto tok = async_lifetime_.token();

    // A superseded sync (a newer one, or detach() at printer teardown) stops
    // reading includes as well as writing.
    helix::system::ConfigDownloadFn download =
        helix::system::api_config_download(*api, [this, tok, gen]() {
            return !tok.expired() && gen == moonraker_sync_generation_.load();
        });

    // The stanza may sit in a file moonraker.conf pulls in with [include], as
    // mainsail.conf does on some firmware; it is rewritten where Moonraker reads it.
    helix::system::download_config_include_graph(
        *api, kMoonrakerConf, "",
        [this, tok, api, want_listed, mod_host, gen, install_root](
            const std::set<std::string>&, const std::map<std::string, std::string>& files) {
            using helix::MoonrakerConfigManager;
            // A listed stanza first; else one the installer switched off.
            std::string file =
                MoonrakerConfigManager::find_section_file(files, kMoonrakerConf, kHelixStanza);
            const bool listed = !file.empty();
            if (!listed) {
                for (const auto& [name, text] : files) {
                    if (MoonrakerConfigManager::has_switched_off_section(text, kHelixStanza)) {
                        file = name;
                        break;
                    }
                }
            }
            if (file.empty()) {
                // A "#~" header that is not a whole switched-off block was commented
                // or damaged by hand; it is left alone, as the installer leaves it.
                const std::string loose = std::string(MoonrakerConfigManager::kSwitchedOffPrefix) +
                                          "[" + kHelixStanza + "]";
                for (const auto& [name, text] : files) {
                    if (text.rfind(loose, 0) == 0 || text.find("\n" + loose) != std::string::npos) {
                        spdlog::warn("[UpdateChecker] {} has a commented-out [{}] HelixScreen did "
                                     "not write whole; leaving it alone. Delete or restore it and "
                                     "re-run the installer to list HelixScreen in Mainsail/Fluidd",
                                     name, kHelixStanza);
                    }
                }
                spdlog::debug("[UpdateChecker] No [{}] in moonraker.conf or its includes; "
                              "nothing to list or unlist",
                              kHelixStanza);
                return;
            }
            if (!stanza_file_editable(file, mod_host)) {
                spdlog::debug("[UpdateChecker] [{}] is in {}, which the firmware mod owns; "
                              "leaving it alone",
                              kHelixStanza, file);
                return;
            }
            const std::string& content = files.at(file);
            const std::string live =
                listed ? content : MoonrakerConfigManager::switch_section_on(content, kHelixStanza);
            // Moonraker expands a home reference with its own user's home, which is
            // this app's: the installer runs both as the Klipper user.
            const std::string path = helix::paths::expand_home(
                MoonrakerConfigManager::get_section_value(live, kHelixStanza, "path"),
                helix::paths::home());
            if (!same_directory(path, install_root)) {
                spdlog::debug("[UpdateChecker] {}'s helixscreen stanza is for '{}', not this "
                              "install ({}); leaving it alone",
                              file, path, install_root);
                return;
            }
            const std::string held = MoonrakerConfigManager::set_existing_value(
                live, kHelixStanza, "channel", kStanzaChannel);
            std::string updated = content; // already switched off on beta or dev
            if (want_listed) {
                updated = held;
            } else if (listed) {
                updated = MoonrakerConfigManager::switch_section_off(held, kHelixStanza);
            }
            // A restart can change what Moonraker lists only when this file is the one
            // copy of the stanza it reads; another copy (a mod's file, a second
            // include) wins whatever this one says, and restarting would loop.
            bool sole_copy = true;
            for (const auto& [name, text] : files) {
                if (name != file && MoonrakerConfigManager::has_section(text, kHelixStanza)) {
                    sole_copy = false;
                    break;
                }
            }
            // What a restart is made for: the file as it will stand and the state
            // wanted. Empty when a restart cannot help.
            const std::string restart_key =
                sole_copy ? file + '\n' + (want_listed ? "listed" : "off") + '\n' + updated
                          : std::string();
            if (updated == content) {
                // The file matches; Moonraker may still have the other state loaded
                // (a restart that was skipped, failed, or lost with an app restart).
                tok.defer("UpdateChecker::sync_moonraker_channel_loaded",
                          [this, api, gen, want_listed, restart_key]() {
                              if (gen == moonraker_sync_generation_.load())
                                  restart_moonraker_for_channel(*api, gen, want_listed,
                                                                restart_key);
                          });
                return;
            }
            const std::string want = want_listed ? "listed" : "switched off";
            tok.defer("UpdateChecker::sync_moonraker_channel", [this, tok, api, want, want_listed,
                                                                gen, file, updated, install_root,
                                                                restart_key]() {
                if (gen != moonraker_sync_generation_.load())
                    return;
                // The download took round-trips a print may have started in.
                if (job_holds_machine(get_printer_state().print_state().get_print_lifecycle())) {
                    defer_moonraker_sync_until_job_ends(install_root);
                    return;
                }
                spdlog::info("[UpdateChecker] HelixScreen's Moonraker update entry in {}: {}", file,
                             want);
                api->transfers().upload_file(
                    "config", file, updated,
                    [this, tok, api, gen, want_listed, restart_key]() {
                        tok.defer("UpdateChecker::sync_moonraker_channel_restart",
                                  [this, api, gen, want_listed, restart_key]() {
                                      if (gen != moonraker_sync_generation_.load())
                                          return;
                                      restart_moonraker_for_channel(*api, gen, want_listed,
                                                                    restart_key);
                                  });
                    },
                    [file](const MoonrakerError& err) {
                        spdlog::warn("[UpdateChecker] Could not write {}: {}", file, err.message);
                    });
            });
        },
        [](const std::string& err) {
            // A newer sync, or detach(), superseding this one is routine.
            if (err.find(helix::system::kConfigDownloadNotWanted) != std::string::npos) {
                spdlog::debug("[UpdateChecker] Superseded channel sync stopped: {}", err);
                return;
            }
            spdlog::info("[UpdateChecker] Could not read moonraker.conf to sync the update "
                         "channel: {}",
                         err);
        },
        std::move(download));
}

bool UpdateChecker::moonraker_entry_matches(const json& status_result, bool want_listed) {
    const json* info = helix::json_util::find_member(status_result, "version_info");
    const json* entry =
        info && info->is_object() ? helix::json_util::find_member(*info, kHelixEntry) : nullptr;
    if (!entry)
        return !want_listed;
    if (!want_listed)
        return false;
    // A loaded entry following another channel is stale too; one that reports no
    // channel is taken as current.
    const std::string channel = helix::json_util::safe_string(*entry, "channel", kStanzaChannel);
    return channel == kStanzaChannel;
}

void UpdateChecker::restart_moonraker_for_channel(IMoonrakerAPI& api, uint64_t gen,
                                                  bool want_listed,
                                                  const std::string& restart_key) {
    // Restarting Moonraker drops Klipper's API clients mid-job. Checked again after
    // the status round-trip, during which a print can start; the sync then runs
    // again when the job ends.
    auto job_blocks_restart = [this]() {
        if (!job_holds_machine(get_printer_state().print_state().get_print_lifecycle()))
            return false;
        defer_moonraker_sync_until_job_ends(moonraker_sync_root_);
        return true;
    };
    if (job_blocks_restart())
        return;
    auto tok = async_lifetime_.token();
    // Moonraker's own view decides: it reads its config only at startup, so the
    // entry it has loaded, not the file, says whether a restart is needed. Every
    // path that skips one (busy, status unavailable, a failed restart, an app
    // restart in between) meets the same check at the next sync. Nor mid-update:
    // right after Moonraker updates this app, "Update All" may still be updating
    // Klipper or the OS. An unknown state counts as busy.
    IMoonrakerAPI* api_ptr = &api;
    api.get_client().send_jsonrpc(
        "machine.update.status", json::object(),
        [this, tok, api_ptr, gen, want_listed, restart_key,
         job_blocks_restart](const json& response) {
            const json* result = helix::json_util::find_member(response, "result");
            const bool busy = !result || helix::json_util::safe_bool(*result, "busy", /*def=*/true);
            const bool matches = result && moonraker_entry_matches(*result, want_listed);
            tok.defer(
                "UpdateChecker::restart_moonraker_for_channel",
                [this, api_ptr, gen, busy, matches, restart_key, job_blocks_restart]() {
                    if (gen != moonraker_sync_generation_.load() || job_blocks_restart())
                        return;
                    if (matches) {
                        spdlog::debug("[UpdateChecker] Moonraker's loaded update entry already "
                                      "matches; no restart");
                        return;
                    }
                    if (busy) {
                        spdlog::info("[UpdateChecker] Update entry takes effect at Moonraker's "
                                     "next restart (update_manager is busy)");
                        return;
                    }
                    // A restart that cannot change the outcome is never made, and one
                    // already made for this exact file and wish is not repeated: the
                    // mismatch is logged once and left.
                    if (restart_key.empty() || restart_key == moonraker_restarted_for_) {
                        const std::string seen = restart_key.empty() ? "\n" : restart_key;
                        if (moonraker_mismatch_logged_ != seen) {
                            moonraker_mismatch_logged_ = seen;
                            spdlog::warn("[UpdateChecker] Moonraker's update entry for "
                                         "HelixScreen disagrees with the app's channel, and {}; "
                                         "not restarting Moonraker for it",
                                         restart_key.empty()
                                             ? "another copy of the stanza decides it"
                                             : "a restart for this file already happened");
                        }
                        return;
                    }
                    moonraker_restarted_for_ = restart_key;
                    // The app's websocket drops with it and reconnects on its own; that
                    // rediscovery syncs again, finds Moonraker matching, and stops.
                    helix::publish_ui_request({helix::UiRequestKind::ExpectMoonrakerRestart});
                    api_ptr->restart_moonraker(
                        []() {
                            spdlog::info(
                                "[UpdateChecker] Restarting Moonraker to apply the update entry");
                        },
                        [](const MoonrakerError& err) {
                            spdlog::warn(
                                "[UpdateChecker] Moonraker restart for the update entry failed: {}",
                                err.message);
                        });
                });
        },
        [](const MoonrakerError& err) {
            spdlog::info("[UpdateChecker] Update entry takes effect at Moonraker's next "
                         "restart (update status unavailable: {})",
                         err.message);
        },
        0, /*silent=*/true);
}

namespace {
constexpr const char* kUpdateResponseMethod = "notify_update_response";
constexpr const char* kExternalUpdateHandler = "external_update_restart";

// notify_update_response params: [{"application":"helixscreen",
//   "proc_id":N, "message":"...", "complete":true/false}]
// Method callbacks always receive the full JSON-RPC message.
void handle_update_response(const json& msg) {
    const auto response = helix::fwupdate::parse_update_response(msg);
    if (!response || response->application != helix::fwupdate::kHelixScreenEntry)
        return;
    if (!response->complete) {
        spdlog::debug("[UpdateChecker] Moonraker updating helixscreen: {}", response->message);
        return;
    }
    // Defer to main thread — _exit(0) from a WebSocket callback
    // would skip flush and leave the display frozen.
    helix::ui::queue_update("update_checker::handle_update_response",
                            []() { UpdateChecker::handle_external_update_complete(); });
}
} // namespace

void helix::request_update_manager_refresh(helix::IMoonrakerClient& client,
                                           const std::string& name) {
    client.send_jsonrpc(
        "machine.update.refresh", json{{"name", name}},
        [name](const json&) {
            spdlog::info("[UpdateChecker] Moonraker refreshed its update status for {}", name);
        },
        [name](const MoonrakerError& err) {
            spdlog::debug("[UpdateChecker] Moonraker update refresh of {} declined: {}", name,
                          err.message);
        },
        0, /*silent=*/true);
}

void UpdateChecker::settle_sentinel_after_connect(helix::IMoonrakerClient& client) {
    namespace fs = std::filesystem;
    const std::vector<std::string> sentinels = self_restart_sentinels();
    if (install_state_->installing.load() || sentinel_installer_running()) {
        spdlog::info("[UpdateChecker] Keeping the self-restart sentinel: install.sh is running");
        return;
    }
    // helixscreen-update.service checks for the sentinel ten seconds after the
    // tree changes. A sentinel written moments ago (a rollback's restore) is
    // still answering that check, so it is removed once that has passed.
    for (const auto& sentinel : sentinels) {
        std::error_code ec;
        const auto written = fs::last_write_time(sentinel, ec);
        if (ec) {
            continue;
        }
        const auto age = fs::file_time_type::clock::now() - written;
        const auto fresh = std::chrono::seconds(kFreshSentinelSeconds);
        // A sentinel dated in the future survived a reboot onto a clock that is
        // behind (no RTC, no NTP yet): it is stale, not fresh.
        if (age >= decltype(age)::zero() && age < fresh) {
            const auto wait =
                std::chrono::duration_cast<std::chrono::milliseconds>(fresh - age).count() + 1000;
            spdlog::info("[UpdateChecker] Keeping the fresh self-restart sentinel for {} ms", wait);
            if (sentinel_cleanup_timer_ == nullptr && lv_is_initialized()) {
                sentinel_cleanup_timer_ = lv_timer_create(
                    [](lv_timer_t*) {
                        auto& self = UpdateChecker::instance();
                        self.sentinel_cleanup_timer_ = nullptr;
                        if (auto* c = get_moonraker_client()) {
                            self.settle_sentinel_after_connect(*c);
                        }
                    },
                    static_cast<uint32_t>(wait), nullptr);
                lv_timer_set_repeat_count(sentinel_cleanup_timer_, 1);
            }
            return;
        }
    }
    // The sentinel goes now, so a recheck still pending has nothing left to do.
    cancel_sentinel_cleanup_timer();
    bool removed = false;
    for (const auto& sentinel : sentinels) {
        std::error_code ec;
        removed = fs::remove(sentinel, ec) || removed;
    }
    if (removed) {
        spdlog::info("[UpdateChecker] Cleaned up self-restart sentinel");
        // Moonraker re-reads release_info.json only on a refresh, and its
        // own schedule can be a week apart, so Mainsail keeps showing the
        // version we just replaced. "helixscreen" is the update_manager
        // section the installer writes.
        helix::request_update_manager_refresh(client, "helixscreen");
    }
}

void UpdateChecker::on_connected(helix::IMoonrakerClient& client) {
    {
        settle_sentinel_after_connect(client);
        // Legacy: best-effort under PrivateTmp (sees private /tmp,
        // not real /tmp — stale real sentinels cleaned on reboot)
        std::error_code ec;
        std::filesystem::remove(app_constants::update::legacy_self_restart_sentinel(), ec);
    }

    // Detect when Moonraker finishes updating HelixScreen (e.g. via Mainsail).
    // On SysV platforms (AD5X, AD5M, K1) there is no systemd path watcher,
    // so this WebSocket-based detection is the only restart trigger.
    replace_method_callback(client, kUpdateResponseMethod, kExternalUpdateHandler,
                            handle_update_response);
}

void UpdateChecker::detach(helix::IMoonrakerClient& client) {
    ++moonraker_sync_generation_;
    // A sync waiting on this printer's job ends with it, as does what was
    // restarted or logged for this printer's Moonraker.
    moonraker_sync_after_job_.reset();
    moonraker_restarted_for_.clear();
    moonraker_mismatch_logged_.clear();
    // The recheck reconnects to whichever client is current; the next
    // on_connected schedules its own.
    cancel_sentinel_cleanup_timer();
    client.unregister_method_callback(kUpdateResponseMethod, kExternalUpdateHandler);
}
