// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "wifi_backend_wpa_supplicant.h"

#if !defined(__APPLE__) && !defined(__ANDROID__)

#include "core/error_reporting.h"
#include "core/log_redact.h"
#include "core/text_io.h"
#include "lvgl.h"
#include "spdlog/spdlog.h"
#include "wifi_backend_wpa_supplicant_internal.h"
#include "wifi_saved_config.h"
#include "wifi_ui_utils.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <optional>
#include <string_view>

using helix::wifi_backend_wpa_supplicant_detail::describe_conf_access;
using helix::wifi_backend_wpa_supplicant_detail::detect_wpa_conf_path_from_proc;

WifiBackendWpaSupplicant::WpaConfSnapshot WifiBackendWpaSupplicant::read_wpa_conf_after_save() {
    const auto iface = resolved_interface();
    WpaConfSnapshot snap;
    snap.path =
        (iface && !iface->conf_path.empty()) ? iface->conf_path : detect_wpa_conf_path_from_proc();
    if (!snap.path.empty()) {
        std::ifstream conf(snap.path, std::ios::binary);
        if (conf.is_open()) {
            snap.contents.assign(std::istreambuf_iterator<char>(conf),
                                 std::istreambuf_iterator<char>());
            // bad() and not fail(): the stream reaches EOF normally here, so
            // failbit is expected. badbit is a real read error (EIO on a dying
            // eMMC), and a truncated read must not pass as authoritative.
            snap.readable = !conf.bad();
        }
    }
    return snap;
}

void WifiBackendWpaSupplicant::mirror_if_volatile(const std::string& conf_path) {
    // Verified present (or verified absent) is not the same as verified
    // durable: wpa_supplicant writes its config with a temp file + rename(),
    // and that rename replaces a persistence symlink with a regular file. On
    // such a platform the state we just confirmed on the volatile path is
    // sitting in RAM, not on the storage the printer actually boots from.
    if (helix::wifi::detail::is_volatile_path(conf_path) &&
        !helix::wifi::persistent_target().empty()) {
        helix::wifi::mirror_to_persistent(conf_path);
    }
}

void WifiBackendWpaSupplicant::reconcile_saved_networks() {
    IdScope ids(*this);
    // A join SELECT_NETWORK started and nothing resolved (power cut, crash, a
    // build that never re-enabled) leaves every other saved network disabled
    // in the config, with no fallback when the selected one disappears.
    std::string list_reply = send_command("LIST_NETWORKS");
    // An entry still marked unproven is what a join left behind when the
    // process died mid-join, and the others are still disabled behind it.
    const bool interrupted_join = remove_unproven_entries(list_reply);
    if (interrupted_join) {
        list_reply = send_command("LIST_NETWORKS");
    }
    if (interrupted_join || helix::wifi::detail::networks_left_selected(list_reply)) {
        spdlog::info("[WifiBackend] Reconcile: re-enabling saved networks left disabled");
        if (enable_others_unless_superseded({})) {
            send_command("SAVE_CONFIG");
            const auto conf = read_wpa_conf_after_save();
            if (!conf.path.empty()) {
                mirror_if_volatile(conf.path);
            }
        }
    }

    const auto saved = helix::wifi::store::load();
    if (saved.empty())
        return;

    size_t restored = 0;
    size_t already_present = 0;
    size_t skipped = 0;

    for (const auto& net : saved) {
        if (!helix::wifi::detail::find_network_id(list_reply, net.ssid).empty()) {
            ++already_present;
            continue;
        }

        // The store is a plain file on disk. The SSID is bounded here and sent
        // quoted or hex by wpa_ssid_value(); the PSK is spliced into a quoted
        // value, so it must pass the PSK character rules.
        const std::string clean_ssid = helix::wifi::detail::validate_ssid(net.ssid);
        if (clean_ssid.empty()) {
            spdlog::warn("[WifiBackend] Reconcile: skipping a stored network with an invalid SSID");
            ++skipped;
            continue;
        }
        // An open network's empty PSK is fine; a non-empty-but-invalid one is
        // not — same distinction connect_network() applies to the live
        // password argument. Validated via the non-logging predicate, never
        // validate_wpa_string(): that function logs the offending byte on
        // failure, and this value is a secret read back from disk, not a
        // fresh value the user just typed.
        std::string clean_psk;
        if (!net.psk.empty()) {
            if (!helix::wifi::detail::wpa_string_is_valid(net.psk)) {
                spdlog::warn("[WifiBackend] Reconcile: skipping '{}' — stored PSK failed "
                             "validation",
                             helix::redact::ssid(net.ssid));
                ++skipped;
                continue;
            }
            clean_psk = net.psk;
        }

        std::string add_result = send_command("ADD_NETWORK");
        if (add_result.empty() || add_result == "FAIL\n") {
            spdlog::warn("[WifiBackend] Reconcile: ADD_NETWORK failed for a stored network");
            ++skipped;
            continue;
        }
        std::string network_id = add_result;
        if (!network_id.empty() && network_id.back() == '\n')
            network_id.pop_back();
        if (network_id.empty() || !std::all_of(network_id.begin(), network_id.end(),
                                               [](unsigned char c) { return std::isdigit(c); })) {
            spdlog::warn("[WifiBackend] Reconcile: unexpected ADD_NETWORK reply for a stored "
                         "network");
            ++skipped;
            continue;
        }

        bool ok = send_command("SET_NETWORK " + network_id + " ssid " +
                               helix::wifi::detail::wpa_ssid_value(clean_ssid)) == "OK\n";
        if (ok) {
            ok = clean_psk.empty()
                     ? send_command("SET_NETWORK " + network_id + " key_mgmt NONE") == "OK\n"
                     : send_command("SET_NETWORK " + network_id + " psk \"" + clean_psk + "\"") ==
                           "OK\n";
        }
        if (ok)
            ok = send_command("ENABLE_NETWORK " + network_id) == "OK\n";

        if (!ok) {
            spdlog::warn("[WifiBackend] Reconcile: failed to restore a stored network — removing "
                         "the partial entry");
            send_command("REMOVE_NETWORK " + network_id);
            ++skipped;
            continue;
        }

        ++restored;
    }

    if (restored > 0) {
        send_command("SAVE_CONFIG");
        spdlog::info("[WifiBackend] Reconcile: restored {} network(s) from HelixScreen's store "
                     "into wpa_supplicant ({} already present, {} skipped, {} total stored)",
                     restored, already_present, skipped, saved.size());
    } else if (skipped > 0) {
        spdlog::warn("[WifiBackend] Reconcile: {} stored network(s) already present, {} could not "
                     "be restored ({} total stored)",
                     already_present, skipped, saved.size());
    } else {
        spdlog::debug("[WifiBackend] Reconcile: {} stored network(s), all already present in "
                      "wpa_supplicant",
                      saved.size());
    }
}

WiFiError WifiBackendWpaSupplicant::connect_network(const std::string& ssid,
                                                    const std::string& password, bool is_hidden) {
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    // The SSID reaches the supplicant quoted or hex (wpa_ssid_value), so any
    // bytes are safe; the password is spliced into a quoted value and must pass
    // the PSK character rules.
    std::string clean_ssid = helix::wifi::detail::validate_ssid(ssid);
    if (clean_ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "SSID is empty or longer than 32 bytes",
                         "Invalid network name", "Check that the network name is correct");
    }

    std::string clean_password = helix::wifi::detail::validate_wpa_string(password, "password");
    if (!password.empty() && clean_password.empty()) {
        return WiFiErrorHelper::authentication_failed(ssid +
                                                      " (password contains invalid characters)");
    }

    spdlog::info("[WifiBackend] Connecting to network '{}'", helix::redact::ssid(clean_ssid));

    // From the first command to the SELECT that records it, this join's entry
    // is marked unproven and belongs to no pending join.
    struct BuildingJoin {
        std::atomic<int>& count;
        explicit BuildingJoin(std::atomic<int>& c) : count(c) {
            ++count;
        }
        ~BuildingJoin() {
            --count;
        }
    } building(joins_building_);
    IdScope ids(*this);

    // The join runs on an entry of its own. A saved entry for the same SSID
    // keeps its key until this one is proven: success removes it (one entry
    // per SSID, so nothing duplicate is left to roam between), failure removes
    // the new one. Nothing is saved to disk before the join resolves.
    const std::string saved_id = saved_entry_id(send_command("LIST_NETWORKS"), clean_ssid);

    std::string network_id = send_command("ADD_NETWORK");
    if (network_id.empty() || network_id == "FAIL\n") {
        NOTIFY_ERROR("{}", lv_tr("Failed to save WiFi network"));
        return WiFiErrorHelper::connection_failed("Failed to add network to wpa_supplicant");
    }
    if (network_id.back() == '\n') {
        network_id.pop_back();
    }
    // SECURITY: the id is spliced into every later command.
    if (network_id.empty() || !std::all_of(network_id.begin(), network_id.end(), [](char c) {
            return std::isdigit(static_cast<unsigned char>(c));
        })) {
        return WiFiError(WiFiResult::BACKEND_ERROR,
                         "wpa_supplicant returned invalid network ID: " + network_id,
                         "Internal WiFi error", "Try restarting WiFi services");
    }
    spdlog::debug("[WifiBackend] Joining through new network id {}", network_id);

    // Every failure below drops the entry this call added; a saved one is untouched.
    auto abandon = [&](const std::string& technical) {
        send_command("REMOVE_NETWORK " + network_id);
        NOTIFY_ERROR("{}", lv_tr("Failed to save WiFi network"));
        return WiFiErrorHelper::connection_failed(technical);
    };

    if (send_command("SET_NETWORK " + network_id + " ssid " +
                     helix::wifi::detail::wpa_ssid_value(clean_ssid)) != "OK\n") {
        return abandon("Failed to configure network SSID");
    }

    // A new key for a saved network keeps that network's security settings
    // (an SAE-only router stays SAE). The entry is marked unproven until it
    // connects, so a start after a crash mid-join removes it.
    const std::string replaced_id_str =
        saved_id.empty() ? std::string()
                         : copy_entry_settings(saved_id, network_id, !clean_password.empty());
    if (send_command("SET_NETWORK " + network_id + " id_str \"" + kUnprovenIdStr + "\"") !=
        "OK\n") {
        return abandon("Failed to mark the new network entry");
    }

    // A hidden AP broadcasts no SSID, so it never appears in scan results;
    // scan_ssid=1 makes the supplicant direct-probe for it instead of
    // matching beacons only.
    if (is_hidden && send_command("SET_NETWORK " + network_id + " scan_ssid 1") != "OK\n") {
        return abandon("Failed to configure hidden network scan");
    }

    if (clean_password.empty()) {
        if (send_command("SET_NETWORK " + network_id + " key_mgmt NONE") != "OK\n") {
            return abandon("Failed to configure open network security");
        }
    } else if (send_command("SET_NETWORK " + network_id + " psk \"" + clean_password + "\"") !=
               "OK\n") {
        // Don't log the reply: it may echo the password.
        send_command("REMOVE_NETWORK " + network_id);
        NOTIFY_ERROR(lv_tr("Failed to connect to '{}'. Check password."),
                     helix::redact::ssid(clean_ssid));
        return WiFiErrorHelper::authentication_failed(ssid);
    }

    if (send_command("ENABLE_NETWORK " + network_id) != "OK\n") {
        return abandon("Failed to enable network configuration");
    }

    PendingJoin join;
    join.id = network_id;
    join.ssid = clean_ssid;
    join.password = clean_password;
    join.replaces = saved_id;
    join.added = true;
    join.id_str = replaced_id_str;
    const std::string select_result = select_and_track(std::move(join));
    if (select_result != "OK\n") {
        LOG_ERROR_INTERNAL("Failed to select network: {}", select_result);
        send_command("REMOVE_NETWORK " + network_id);
        NOTIFY_ERROR(lv_tr("Failed to connect to '{}'"), helix::redact::ssid(clean_ssid));
        return WiFiErrorHelper::connection_failed("Failed to select network for connection");
    }

    spdlog::info("[WifiBackend] Network configuration complete, connecting to '{}'",
                 helix::redact::ssid(ssid));
    return WiFiErrorHelper::success();
}

void WifiBackendWpaSupplicant::persist_credentials(const Credentials& join,
                                                   const std::string& save_result,
                                                   const WpaConfSnapshot& conf) {
    // The reply is not trusted: the U1's wpa_supplicant answers OK and never
    // writes the file, so the credentials would live only in daemon memory and
    // die at the next power-off. The re-read config must name the SSID.
    if (helix::wifi::detail::classify_save_result(save_result, conf.contents, join.ssid) ==
        helix::wifi::detail::SavePersistence::Persisted) {
        spdlog::debug("[WifiBackend] Credentials verified on disk at {}", conf.path);
        mirror_if_volatile(conf.path);
    } else if (conf.path.empty()) {
        spdlog::warn("[WifiBackend] Cannot verify credential persistence: no -c config path "
                     "found for the running wpa_supplicant (SAVE_CONFIG replied '{}')",
                     save_result);
        helix::wifi::store::save({join.ssid, join.password});
    } else if (!conf.readable) {
        // Unreadable is not the same claim as "did not record it": wpa may
        // have written the file perfectly well where we cannot look. Our store
        // is the fallback either way; only the message differs.
        spdlog::warn("[WifiBackend] Cannot verify credential persistence: {} is not readable by "
                     "this process ({}) (SAVE_CONFIG replied '{}'), saved to HelixScreen's own "
                     "store instead",
                     conf.path, describe_conf_access(conf.path), save_result);
        helix::wifi::store::save({join.ssid, join.password});
    } else {
        spdlog::warn("[WifiBackend] {} did not record this network (SAVE_CONFIG replied '{}'), "
                     "saved to HelixScreen's own store instead",
                     conf.path, save_result);
        helix::wifi::store::save({join.ssid, join.password});
    }
}

WiFiError WifiBackendWpaSupplicant::connect_saved_network(const std::string& ssid) {
    IdScope ids(*this);
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }
    const std::string clean_ssid = helix::wifi::detail::validate_ssid(ssid);
    if (clean_ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "SSID is empty or longer than 32 bytes",
                         "Invalid network name", "Check that the network name is correct");
    }

    // The saved entry is used exactly as stored: no SET_NETWORK of any kind,
    // so its key is never rewritten.
    const std::string network_id = saved_entry_id(send_command("LIST_NETWORKS"), clean_ssid);
    if (network_id.empty()) {
        return WiFiError(WiFiResult::NOT_SAVED, "No saved wpa_supplicant entry for the network",
                         "This network is not saved", "Enter the network password");
    }

    spdlog::info("[WifiBackend] Connecting to saved network '{}' (id {})",
                 helix::redact::ssid(clean_ssid), network_id);

    // Selecting the network already joined makes the supplicant do nothing, so
    // no CONNECTED would ever answer this join: answer it from STATUS.
    if (helix::wifi::detail::status_joined_network_id(send_command("STATUS")) == network_id) {
        if (event_loop_active() && loop()) {
            loop()->runInLoop([this, clean_ssid]() {
                dispatch_event("CONNECTED", helix::wifi::wifi_connected_event_data(clean_ssid));
            });
        }
        return WiFiErrorHelper::success();
    }

    const std::string enable_result = send_command("ENABLE_NETWORK " + network_id);
    if (enable_result != "OK\n") {
        LOG_ERROR_INTERNAL("Failed to enable saved network: {}", enable_result);
        return WiFiErrorHelper::connection_failed("Failed to enable saved network");
    }
    PendingJoin join;
    join.id = network_id;
    join.ssid = clean_ssid;
    const std::string select_result = select_and_track(std::move(join));
    if (select_result != "OK\n") {
        LOG_ERROR_INTERNAL("Failed to select saved network: {}", select_result);
        return WiFiErrorHelper::connection_failed("Failed to select network for connection");
    }
    return WiFiErrorHelper::success();
}

std::string WifiBackendWpaSupplicant::select_and_track(PendingJoin join) {
    uint64_t generation = 0;
    std::string result;
    {
        // SELECT and its record are one step for enable_others_unless_superseded():
        // re-enabling cannot land between a newer join's SELECT and its record.
        std::lock_guard<std::mutex> lock(join_mutex_);
        result = send_command("SELECT_NETWORK " + join.id);
        if (result != "OK\n") {
            return result;
        }
        if (pending_join_) {
            // The superseded join's unproven entry would otherwise stay
            // enabled and be saved by the next finish, beside the real one.
            if (pending_join_->added && pending_join_->id != join.id) {
                IdScope superseded(*this, pending_join_->epoch);
                send_command("REMOVE_NETWORK " + pending_join_->id);
            }
            for (auto& cred : pending_join_->carried) {
                join.carried.push_back(std::move(cred));
            }
        }
        generation = ++join_generation_;
        join.generation = generation;
        if (IdScope* scope = id_scope(); scope != nullptr && scope->epoch) {
            join.epoch = *scope->epoch;
        } else {
            std::lock_guard<std::mutex> cmd_lock(cmd_mutex_);
            join.epoch = ctrl_epoch_;
        }
        pending_join_ = std::move(join);
    }
    // Timer ids are loop-thread state, as for the scan watchdog.
    if (event_loop_active() && loop()) {
        loop()->runInLoop(
            [this, generation]() { arm_join_watchdog(generation, join_watchdog_ms_); });
    }
    return result;
}

void WifiBackendWpaSupplicant::arm_join_watchdog(uint64_t generation, int timeout_ms) {
    if (join_watchdog_timer_ != kNoTimer) {
        loop()->killTimer(join_watchdog_timer_);
        join_watchdog_timer_ = kNoTimer;
    }
    join_watchdog_timer_ = loop()->setTimeout(timeout_ms, [this, generation](hv::TimerID) {
        join_watchdog_timer_ = kNoTimer;
        const auto join = take_pending_join(generation);
        if (!join) {
            return;
        }
        spdlog::info("[WifiBackend] Join did not complete, re-enabling the other saved networks");
        finish_join(*join, /*joined=*/false);
    });
}

std::optional<WifiBackendWpaSupplicant::PendingJoin>
WifiBackendWpaSupplicant::take_pending_join(std::optional<uint64_t> generation) {
    std::lock_guard<std::mutex> lock(join_mutex_);
    if (!pending_join_ || (generation && *generation != pending_join_->generation)) {
        return std::nullopt;
    }
    std::optional<PendingJoin> join = std::move(pending_join_);
    pending_join_.reset();
    return join;
}

void WifiBackendWpaSupplicant::on_connected_event(const std::string& event) {
    const std::string joined = helix::wifi::detail::event_network_id(event);
    std::optional<PendingJoin> join;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        // While the join is in flight every other network is disabled, so an
        // event without an id can only be the selected one.
        if (!pending_join_ || (!joined.empty() && joined != pending_join_->id)) {
            return;
        }
        join = std::move(pending_join_);
        pending_join_.reset();
    }
    if (join_watchdog_timer_ != kNoTimer) {
        loop()->killTimer(join_watchdog_timer_);
        join_watchdog_timer_ = kNoTimer;
    }
    finish_join(*join, /*joined=*/true);
}

void WifiBackendWpaSupplicant::on_auth_failed_event(const std::string& event) {
    const std::string rejected = helix::wifi::detail::event_network_id(event);
    uint64_t generation = 0;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (!pending_join_ || (!rejected.empty() && rejected != pending_join_->id)) {
            return;
        }
        generation = pending_join_->generation;
    }
    // A rejected key ends the join soon, not at the join watchdog. Not at once:
    // some adapters report WRONG_KEY mid-handshake and then connect (#1050), so
    // the resolution waits out WiFiManager's grace for that CONNECTED.
    if (auth_fail_armed_generation_ == generation) {
        return;
    }
    auth_fail_armed_generation_ = generation;
    arm_join_watchdog(generation, auth_fail_resolve_ms_);
}

void WifiBackendWpaSupplicant::finish_join(const PendingJoin& join, bool joined) {
    IdScope ids(*this, join.epoch);
    const std::string list = send_command("LIST_NETWORKS");
    if (joined) {
        // The proven key replaces the entry it was typed for.
        if (!join.replaces.empty() && join.replaces != join.id) {
            send_command("REMOVE_NETWORK " + join.replaces);
        }
        if (join.added) {
            send_command("SET_NETWORK " + join.id + " id_str " +
                         (join.id_str.empty() ? std::string("\"\"") : join.id_str));
        }
        std::vector<std::pair<std::string, int>> priorities;
        for (const auto& id : helix::wifi::detail::list_network_ids(list)) {
            if (id == join.replaces && id != join.id)
                continue;
            priorities.emplace_back(id, network_priority(id));
        }
        if (const auto lead = helix::wifi::detail::priority_to_lead(priorities, join.id)) {
            send_command("SET_NETWORK " + join.id + " priority " + std::to_string(*lead));
        }
    } else if (join.added) {
        // A key that never connected is dropped; the saved entry it was typed
        // for still holds the old one.
        send_command("REMOVE_NETWORK " + join.id);
    }

    std::vector<Credentials> to_persist = join.carried;
    if (joined && join.added) {
        to_persist.push_back({join.ssid, join.password});
    }
    if (!enable_others_unless_superseded(to_persist)) {
        return;
    }

    const std::string save_result = send_command("SAVE_CONFIG");
    const auto conf = read_wpa_conf_after_save();
    for (const auto& cred : to_persist) {
        persist_credentials(cred, save_result, conf);
    }
    if (to_persist.empty() && !conf.path.empty()) {
        mirror_if_volatile(conf.path);
    }
}

bool WifiBackendWpaSupplicant::enable_others_unless_superseded(
    const std::vector<Credentials>& to_persist) {
    if (before_enable_others_for_test_) {
        before_enable_others_for_test_();
    }
    std::lock_guard<std::mutex> lock(join_mutex_);
    if (pending_join_) {
        spdlog::debug("[WifiBackend] A newer join is in flight; leaving the others to it");
        pending_join_->carried.insert(pending_join_->carried.end(), to_persist.begin(),
                                      to_persist.end());
        return false;
    }
    const std::string enabled = send_command("ENABLE_NETWORK all");
    if (enabled.compare(0, 2, "OK") != 0) {
        LOG_WARN_INTERNAL("ENABLE_NETWORK all returned: {}", enabled);
    }
    return true;
}

namespace {
// A GET_NETWORK reply that carries a value: not empty and not FAIL.
std::optional<std::string> network_value(std::string reply) {
    while (!reply.empty() && (reply.back() == '\n' || reply.back() == '\r'))
        reply.pop_back();
    if (reply.empty() || reply.compare(0, 4, "FAIL") == 0 || reply.find('\n') != std::string::npos)
        return std::nullopt;
    return reply;
}
} // namespace

std::string WifiBackendWpaSupplicant::copy_entry_settings(const std::string& from,
                                                          const std::string& to, bool keyed) {
    static constexpr const char* kSettings[] = {"key_mgmt", "ieee80211w", "scan_ssid", "proto",
                                                "pairwise", "group",      "bssid",     "freq_list"};
    for (const char* field : kSettings) {
        const auto value = network_value(send_command("GET_NETWORK " + from + " " + field));
        if (!value) {
            continue;
        }
        // A typed key keeps only a key type it can be: a stale key_mgmt=NONE
        // on a secured network would never match the router.
        if (std::string_view(field) == "key_mgmt" &&
            (!keyed || (value->find("PSK") == std::string::npos &&
                        value->find("SAE") == std::string::npos))) {
            continue;
        }
        send_command("SET_NETWORK " + to + " " + field + " " + *value);
    }
    const auto id_str = network_value(send_command("GET_NETWORK " + from + " id_str"));
    if (!id_str || is_unproven_id_str(*id_str)) {
        return std::string();
    }
    return *id_str;
}

bool WifiBackendWpaSupplicant::is_unproven_id_str(const std::string& id_str) {
    return id_str == std::string("\"") + kUnprovenIdStr + "\"" || id_str == kUnprovenIdStr;
}

std::string WifiBackendWpaSupplicant::saved_entry_id(const std::string& list_networks_reply,
                                                     const std::string& ssid) {
    std::string pending_added;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (pending_join_ && pending_join_->added) {
            pending_added = pending_join_->id;
        }
    }
    // A join's own unproven entry is not a saved network: replacing it, or
    // joining it as saved, would keep its marker on a network the user joined.
    for (const auto& id : helix::wifi::detail::find_network_ids(list_networks_reply, ssid)) {
        if (id == pending_added) {
            continue;
        }
        const auto id_str = network_value(send_command("GET_NETWORK " + id + " id_str"));
        if (id_str && is_unproven_id_str(*id_str)) {
            continue;
        }
        return id;
    }
    return std::string();
}

void WifiBackendWpaSupplicant::persist_carried(const PendingJoin& join) {
    if (join.carried.empty()) {
        return;
    }
    const std::string save_result = send_command("SAVE_CONFIG");
    const auto conf = read_wpa_conf_after_save();
    for (const auto& cred : join.carried) {
        persist_credentials(cred, save_result, conf);
    }
}

bool WifiBackendWpaSupplicant::remove_unproven_entries(const std::string& list_networks_reply) {
    // A join being built has marked its entry but is not recorded yet. Its
    // entry is in @p list_networks_reply only if the join began before that
    // LIST, so a check made after it covers every such entry.
    if (joins_building_.load() > 0) {
        spdlog::debug("[WifiBackend] A join is being built; leaving unproven entries to it");
        return false;
    }
    std::string in_flight;
    {
        std::lock_guard<std::mutex> lock(join_mutex_);
        if (pending_join_ && pending_join_->added)
            in_flight = pending_join_->id;
    }
    bool removed = false;
    for (const auto& id : helix::wifi::detail::list_network_ids(list_networks_reply)) {
        if (id == in_flight)
            continue;
        const auto id_str = network_value(send_command("GET_NETWORK " + id + " id_str"));
        if (id_str && is_unproven_id_str(*id_str)) {
            spdlog::info("[WifiBackend] Removing network id {} left by a join that never finished",
                         id);
            send_command("REMOVE_NETWORK " + id);
            removed = true;
        }
    }
    return removed;
}

int WifiBackendWpaSupplicant::network_priority(const std::string& id) {
    const auto value = network_value(send_command("GET_NETWORK " + id + " priority"));
    return value ? helix::text_io::parse_leading<int>(*value).value_or(0) : 0;
}

WiFiError WifiBackendWpaSupplicant::forget_network(const std::string& ssid) {
    IdScope ids(*this);
    if (!is_running()) {
        return WiFiError(WiFiResult::NOT_INITIALIZED, "Backend not started",
                         "WiFi system not ready");
    }

    std::string clean_ssid = helix::wifi::detail::validate_ssid(ssid);
    if (clean_ssid.empty()) {
        return WiFiError(WiFiResult::INVALID_PARAMETERS, "SSID is empty or longer than 32 bytes",
                         "Invalid network name", "Check that the network name is correct");
    }

    const std::string network_id =
        helix::wifi::detail::find_network_id(send_command("LIST_NETWORKS"), clean_ssid);

    // A credential can live ONLY in HelixScreen's own store when SAVE_CONFIG
    // never reached the vendor's config (see wifi_saved_config.h) — check
    // both places before declaring "nothing to forget".
    const auto stored = helix::wifi::store::load();
    const bool had_store_entry = std::any_of(stored.begin(), stored.end(),
                                             [&](const auto& n) { return n.ssid == clean_ssid; });

    if (network_id.empty() && !had_store_entry) {
        spdlog::debug("[WifiBackend] forget_network: no saved entry for '{}'",
                      helix::redact::ssid(clean_ssid));
        return WiFiErrorHelper::network_not_found(ssid);
    }

    if (!network_id.empty()) {
        // Forgetting the joined network ends the join; another saved one does not.
        // By id: STATUS prints the SSID escaped, which the name given here is not.
        const bool forgets_joined =
            helix::wifi::detail::status_field(send_command("STATUS"), "id") == network_id;
        const std::string remove_result = send_command("REMOVE_NETWORK " + network_id);
        if (remove_result != "OK\n") {
            LOG_ERROR_INTERNAL("Failed to remove network {}: {}", network_id, remove_result);
            return WiFiError(WiFiResult::BACKEND_ERROR,
                             "wpa_supplicant REMOVE_NETWORK failed: " + remove_result,
                             "Failed to forget network");
        }
        if (forgets_joined) {
            end_join_by_user();
        }

        // Same persistence problem connect_network() works around: SAVE_CONFIG's
        // reply is not proof of anything, and even a genuine write can land on
        // a volatile path whose persistence symlink a PRIOR SAVE_CONFIG already
        // replaced (see wifi_saved_config.h — device-verified on a Snapmaker
        // U1). Without re-checking and mirroring here, a forget on such a
        // device clears the daemon's live state and the volatile file, while
        // the persistent file the boot process actually reads still lists the
        // network — it comes back at the next power cycle, the exact
        // resurrection bug this whole feature exists to eliminate, reached by
        // a different route.
        //
        // Opposite polarity from connect_network()'s classify_save_result():
        // there, "OK" means the SSID should now be PRESENT on disk.
        // classify_save_result() is built around that direction (its
        // Persisted/NotPersisted pair both describe "is the SSID present"),
        // so it is the wrong shape to reuse here — a successful forget wants
        // the SSID ABSENT. wpa_config_has_network() is called directly
        // instead, on the same re-read config content read_wpa_conf_after_save()
        // fetches for connect_network() too.
        const std::string save_result = send_command("SAVE_CONFIG");
        const auto conf = read_wpa_conf_after_save();

        switch (helix::wifi::detail::classify_removal_result(!conf.path.empty(), conf.readable,
                                                             conf.contents, clean_ssid)) {
        case helix::wifi::detail::RemovalPersistence::Verified:
            spdlog::debug("[WifiBackend] Removal verified on disk at {}", conf.path);
            mirror_if_volatile(conf.path);
            break;

        case helix::wifi::detail::RemovalPersistence::StillListed:
            spdlog::warn("[WifiBackend] {} still lists '{}' after REMOVE_NETWORK + SAVE_CONFIG "
                         "(reply '{}') — the daemon dropped it from memory but the on-disk "
                         "config was not updated; it may reappear at the next boot",
                         conf.path, helix::redact::ssid(clean_ssid), save_result);
            break;

        case helix::wifi::detail::RemovalPersistence::Unverifiable:
            // Do NOT mirror, and do not claim a verified removal. An unreadable
            // config is empty here, which is indistinguishable from "the SSID is
            // gone" — and reading it as the latter is what let the forgotten
            // network come back at the next boot while the log said the removal
            // had been verified.
            if (conf.path.empty()) {
                spdlog::warn("[WifiBackend] Cannot verify removal persisted: no -c config path "
                             "found for the running wpa_supplicant (SAVE_CONFIG replied '{}')",
                             save_result);
            } else {
                spdlog::warn("[WifiBackend] Cannot verify removal persisted: {} is not readable "
                             "by this process ({}) (SAVE_CONFIG replied '{}') — if the vendor "
                             "config still lists it, the network returns at the next boot",
                             conf.path, describe_conf_access(conf.path), save_result);
            }
            break;
        }

        // Independent of the file: ask the daemon whether it still knows the
        // network. This works even where the config is unreadable, so it is the
        // one removal signal that is always available — and if REMOVE_NETWORK
        // replied OK while the entry survives, the config file was never the
        // problem in the first place.
        if (!helix::wifi::detail::find_network_id(send_command("LIST_NETWORKS"), clean_ssid)
                 .empty()) {
            spdlog::warn("[WifiBackend] wpa_supplicant still lists '{}' after REMOVE_NETWORK "
                         "replied OK — the daemon did not drop it",
                         helix::redact::ssid(clean_ssid));
        }
    }

    // Drop from HelixScreen's own store too, regardless of whether wpa_supplicant
    // had an entry — reconcile_saved_networks() re-adds anything left in the
    // store at the next backend init (every boot), which would silently undo
    // this forget the moment the printer power-cycles.
    helix::wifi::store::remove(clean_ssid);

    spdlog::info("[WifiBackend] Forgot network '{}'", helix::redact::ssid(clean_ssid));
    return WiFiErrorHelper::success();
}

#endif // !__APPLE__ && !__ANDROID__
