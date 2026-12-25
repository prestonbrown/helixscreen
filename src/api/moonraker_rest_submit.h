// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/**
 * @file moonraker_rest_submit.h
 * @brief The one way the REST sub-APIs send a request and receive its reply
 */

#include "core/http_executor.h"
#include "helix_shared_callback.h"
#include "http_request_epoch.h"
#include "hv/requests.h"
#include "moonraker_error.h"
#include "spdlog/spdlog.h"

#include <functional>
#include <memory>
#include <string>
#include <utility>

namespace helix {

/// Runs @p req on the fast HTTP lane and calls @p done on that worker thread with the reply,
/// null when none came. @p switched says the printer was switched since the call, so a good
/// reply holds the previous printer's data and must not reach the caller as a success.
template <typename Done> void submit_rest(std::shared_ptr<HttpRequest> req, Done done) {
    const uint64_t started = helix::http_epoch::current();
    helix::http::HttpExecutor::fast().submit(
        [req = std::move(req), done = std::move(done), started]() {
            auto resp = requests::request(req);
            done(resp, helix::http_epoch::current() != started);
        });
}

/// submit_rest() for a request with no body whose only good answer is HTTP 200. Failures,
/// a switched printer among them, go to @p on_error; @p on_body gets the good reply's body.
/// @p what names the request in the log.
template <typename OnBody>
void submit_rest_ok(http_method method, const std::string& url, std::string op, std::string what,
                    helix::SharedCallback<void(const MoonrakerError&)> on_error, OnBody on_body) {
    auto req = std::make_shared<HttpRequest>();
    req->method = method;
    req->url = url;

    submit_rest(std::move(req), [op = std::move(op), what = std::move(what),
                                 on_error = std::move(on_error), on_body = std::move(on_body)](
                                    const std::shared_ptr<HttpResponse>& resp, bool switched) {
        if (!resp) {
            spdlog::error("{}: HTTP request failed", what);
            if (on_error) {
                on_error(MoonrakerError::connection_lost(op, "HTTP request failed"));
            }
            return;
        }
        if (resp->status_code != 200) {
            spdlog::error("{}: HTTP {}", what, static_cast<int>(resp->status_code));
            if (on_error) {
                on_error(
                    MoonrakerError::http_status_error(op, static_cast<int>(resp->status_code)));
            }
            return;
        }
        if (switched) {
            if (on_error) {
                on_error(MoonrakerError::connection_lost(op, "the printer was switched"));
            }
            return;
        }
        on_body(resp->body);
    });
}

} // namespace helix
