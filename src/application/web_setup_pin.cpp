// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "web_setup_pin.h"

#include "json_utils.h"
#include "lock_manager.h"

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

int64_t PinGate::blocked_for(Count& c, int limit, Clock::time_point now) const {
    if (now - c.since >= kWrongPinWindow) {
        c = Count{0, now};
    }
    if (c.wrong < limit) {
        return 0;
    }
    const auto left =
        std::chrono::duration_cast<std::chrono::seconds>(c.since + kWrongPinWindow - now).count();
    return std::max<int64_t>(left, 1);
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
    const Clock::time_point now = env_.now();
    Count& mine = wrong_by_token_.try_emplace(token, Count{0, now}).first->second;
    const int64_t wait = std::max(blocked_for(mine, kMaxWrongPinsPerToken, now),
                                  blocked_for(wrong_total_, kMaxWrongPinsTotal, now));
    if (wait > 0) {
        spdlog::info("[WebSetup] PIN refused unchecked: too many wrong tries");
        return reply(429, {{"reason", "too_many_tries"}, {"retry_after", wait}});
    }
    if (!env_.verify_pin(pin)) {
        ++mine.wrong;
        ++wrong_total_.wrong;
        spdlog::info("[WebSetup] Wrong lock PIN from a paired browser");
        return reply(401, {{"reason", "wrong_pin"}});
    }
    wrong_by_token_.erase(token);
    unlocks_[token] = Unlock{env_.pin_epoch(), now, now};
    spdlog::info("[WebSetup] A paired browser unlocked Web Setup with the lock PIN");
    return reply(200, {{"unlocked", true}});
}

void PinGate::forget() {
    unlocks_.clear();
    wrong_by_token_.clear();
    wrong_total_ = Count{};
}

PinGate::Env app_pin_env() {
    PinGate::Env env;
    env.has_pin = [] { return LockManager::instance().has_pin(); };
    env.verify_pin = [](const std::string& pin) { return LockManager::instance().verify_pin(pin); };
    env.pin_epoch = [] { return LockManager::instance().pin_epoch(); };
    env.now = [] { return std::chrono::steady_clock::now(); };
    return env;
}

} // namespace helix::web_setup
