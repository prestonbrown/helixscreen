// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_pin.h"

#include "json_utils.h"
#include "lock_manager.h"
#include "remote_screen_control.h"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>

#include "hv/json.hpp"

namespace helix::web_setup {

namespace {

SetupReply reply(int status, const nlohmann::json& body) {
    return {status, json_util::safe_dump(body)};
}

} // namespace

PinGate::PinGate(Env env) : env_(std::move(env)) {}

std::optional<SetupReply> PinGate::check(const std::string& token) {
    if (!env_.has_pin()) {
        return std::nullopt;
    }
    const auto it = unlocks_.find(token);
    if (it != unlocks_.end()) {
        const Clock::time_point now = env_.now();
        Unlock& u = it->second;
        if (u.epoch == env_.pin_epoch() && now - u.last_used < kUnlockIdle &&
            now - u.granted < kUnlockMax) {
            u.last_used = now;
            return std::nullopt;
        }
        unlocks_.erase(it);
    }
    return reply(401, {{"reason", "pin_required"}});
}

SetupReply PinGate::unlock(const std::string& token, const std::string& body) {
    const nlohmann::json j = nlohmann::json::parse(body, nullptr, false);
    const auto found = j.is_object() ? j.find("pin") : j.end();
    if (found == j.end() || !found->is_string()) {
        return reply(400, {{"reason", "body needs a pin string"}});
    }
    const std::string pin = found->get<std::string>();
    if (pin.empty() || pin.size() > kMaxPinChars ||
        !std::all_of(pin.begin(), pin.end(), [](unsigned char c) { return std::isdigit(c); })) {
        return reply(400, {{"reason", "a PIN is digits only"}});
    }
    if (!env_.has_pin()) {
        return reply(200, {{"unlocked", true}});
    }
    prune();
    const PinAttempt attempt = env_.attempt_pin(pin);
    if (attempt.result == PinAttempt::Result::Refused) {
        spdlog::info("[WebSetup] PIN refused unchecked: the device is waiting out wrong tries");
        return reply(429, {{"reason", "too_many_tries"}, {"retry_after", attempt.wait_seconds}});
    }
    if (attempt.result == PinAttempt::Result::Wrong) {
        // A count starts at a token's first wrong PIN, never at a refused try.
        if (++wrong_by_token_[token] >= kMaxWrongPinsBeforeUnpair) {
            // Guessing that outlasts every wait ends at the screen: pairing again
            // needs the code, read off the display.
            wrong_by_token_.erase(token);
            unlocks_.erase(token);
            env_.unpair(token);
            spdlog::warn("[WebSetup] A paired browser was unpaired after {} wrong lock PINs",
                         kMaxWrongPinsBeforeUnpair);
            return reply(401, {{"reason", "unpaired"}});
        }
        spdlog::info("[WebSetup] Wrong lock PIN from a paired browser");
        return reply(401, {{"reason", "wrong_pin"}});
    }
    wrong_by_token_.erase(token);
    const Clock::time_point now = env_.now();
    unlocks_[token] = Unlock{env_.pin_epoch(), now, now};
    spdlog::info("[WebSetup] A paired browser unlocked Web Setup with the lock PIN");
    return reply(200, {{"unlocked", true}});
}

void PinGate::prune() {
    for (auto it = wrong_by_token_.begin(); it != wrong_by_token_.end();) {
        it = env_.still_paired(it->first) ? std::next(it) : wrong_by_token_.erase(it);
    }
    for (auto it = unlocks_.begin(); it != unlocks_.end();) {
        it = env_.still_paired(it->first) ? std::next(it) : unlocks_.erase(it);
    }
}

void PinGate::forget() {
    unlocks_.clear();
    wrong_by_token_.clear();
}

PinGate::Env app_pin_env(std::shared_ptr<PairingStore> pairing) {
    PinGate::Env env;
    env.still_paired = [pairing](const std::string& token) {
        return pairing && pairing->holds(token);
    };
    env.unpair = [pairing](const std::string& token) {
        if (pairing) {
            pairing->revoke(token);
        }
    };
    env.has_pin = [] { return LockManager::instance().has_pin(); };
    env.attempt_pin = [](const std::string& pin) {
        return LockManager::instance().attempt_pin(pin, PinSource::Remote);
    };
    env.pin_epoch = [] { return LockManager::instance().pin_epoch(); };
    env.now = [] { return std::chrono::steady_clock::now(); };
    return env;
}

} // namespace helix::web_setup
