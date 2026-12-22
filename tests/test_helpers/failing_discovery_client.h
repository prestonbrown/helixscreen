// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mock_client_subclass.h"
#include "moonraker_client_mock.h"
#include "moonraker_error.h"

#include <map>
#include <string>

namespace helix::test {

/// Runs the real discovery sequence. The methods in `failing` are answered with that
/// error and the ones in `replies` with that result; the rest go to the mock.
class FailingDiscoveryClient : public helix::testing::MockClientSubclass {
  public:
    using MockClientSubclass::MockClientSubclass;

    RequestId
    send_jsonrpc(const std::string& method, const json& params,
                 helix::SharedCallback<void(const json&)> success_cb,
                 helix::SharedCallback<void(const MoonrakerError&)> error_cb,
                 uint32_t timeout_ms = 0, bool silent = false,
                 std::optional<rpc_error_policy::CallerIntent> intent = std::nullopt) override {
        ++requests[method];
        if (method == hold_method) {
            return 1;
        }
        if (const auto it = failing.find(method); it != failing.end()) {
            const bool quiet = intent ? intent->silent : silent;
            (quiet ? silent_failures : loud_failures[method]) += 1;
            const MoonrakerError err = it->second;
            if (error_cb) {
                error_cb(err);
            }
            return 1;
        }
        if (const auto it = replies.find(method); it != replies.end()) {
            const json reply = {{"jsonrpc", "2.0"}, {"result", it->second}};
            success_cb(reply);
            return 1;
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(success_cb),
                                                 std::move(error_cb), timeout_ms, silent, intent);
    }

    RequestId send_jsonrpc(const std::string& method, const json& params,
                           helix::SharedCallback<void(const json&)> cb) override {
        if (failing.count(method) != 0) {
            return send_jsonrpc(method, params, std::move(cb), nullptr);
        }
        return MoonrakerClientMock::send_jsonrpc(method, params, std::move(cb));
    }

    void discover(helix::SharedCallback<void()> on_complete,
                  helix::SharedCallback<void(const std::string&)> on_error = nullptr) {
        MoonrakerClient::discover_printer(std::move(on_complete), std::move(on_error));
    }

    void time_out(const std::string& method) {
        failing[method] = MoonrakerError::timeout(method, 60000);
    }

    std::map<std::string, MoonrakerError> failing;
    std::map<std::string, json> replies;
    std::map<std::string, int> requests;
    int silent_failures = 0;
    std::map<std::string, int> loud_failures; ///< Not silent, so each can raise a toast
    std::string hold_method;                  ///< Never answered
};

} // namespace helix::test
