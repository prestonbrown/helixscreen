// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file moonraker_rest_api.cpp
 * @brief Generic REST endpoint and WLED control operations for Moonraker extensions
 *
 * Provides HTTP GET/POST methods for communicating with Moonraker extension
 * plugins that expose REST APIs (e.g., ValgACE at /server/ace/).
 * Also provides WLED control operations via Moonraker's WLED bridge.
 *
 * Thread safety: Callbacks are invoked from background threads. Callers must
 * ensure their callback captures remain valid for the duration of the request.
 * A request holds no pointer to the API object, so it may outlive it.
 */

#include "moonraker_rest_api.h"

#include "json_utils.h"
#include "moonraker_error.h"
#include "moonraker_rest_submit.h"
#include "rest_response.h"
#include "spdlog/spdlog.h"

namespace {

/**
 * @brief Validate REST endpoint path for safety
 *
 * Rejects endpoints containing:
 * - Directory traversal (..)
 * - Control characters (newlines, carriage returns, null bytes)
 * - Empty strings
 *
 * @param endpoint Endpoint path to validate
 * @return true if safe, false otherwise
 */
bool is_safe_endpoint(const std::string& endpoint) {
    if (endpoint.empty()) {
        return false;
    }

    // Reject directory traversal
    if (endpoint.find("..") != std::string::npos) {
        return false;
    }

    // Reject control characters that could enable CRLF injection
    for (char c : endpoint) {
        if (c == '\n' || c == '\r' || c == '\0') {
            return false;
        }
    }

    return true;
}

/// call_rest_get() and call_rest_post(): @p body is sent as JSON on a POST.
void send_rest(const std::string& base_url, http_method method, const std::string& endpoint,
               std::string body, MoonrakerRestAPI::RestCallback on_complete) {
    const char* verb = method == HTTP_POST ? "POST" : "GET";
    auto refuse = [&on_complete](const char* why) {
        if (on_complete) {
            RestResponse resp;
            resp.success = false;
            resp.error = why;
            on_complete(resp);
        }
    };

    // Validate endpoint for injection attacks
    if (!is_safe_endpoint(endpoint)) {
        spdlog::error("[MoonrakerRestAPI] REST {}: invalid endpoint '{}'", verb, endpoint);
        refuse("Invalid endpoint - contains unsafe characters");
        return;
    }

    if (base_url.empty()) {
        spdlog::error("[MoonrakerRestAPI] REST {}: HTTP base URL not configured", verb);
        refuse("HTTP base URL not configured - call set_http_base_url first");
        return;
    }

    // Build URL - endpoint should start with /
    std::string url = base_url;
    if (endpoint[0] != '/') {
        url += "/";
    }
    url += endpoint;

    // Log without body content to avoid exposing sensitive data
    spdlog::debug("[MoonrakerRestAPI] REST {}: {} ({} bytes)", verb, url, body.size());

    auto req = std::make_shared<HttpRequest>();
    req->method = method;
    req->url = url;
    req->timeout = 30; // 30 second timeout
    if (method == HTTP_POST) {
        req->content_type = APPLICATION_JSON;
        req->body = std::move(body);
    }

    helix::submit_rest(std::move(req), [verb, url, endpoint, on_complete = std::move(on_complete)](
                                           const std::shared_ptr<HttpResponse>& resp,
                                           bool switched) {
        RestResponse result;

        if (!resp) {
            spdlog::error("[MoonrakerRestAPI] REST {} failed (no response): {}", verb, url);
            result.success = false;
            result.error = "HTTP request failed - no response";
            if (on_complete) {
                on_complete(result);
            }
            return;
        }

        result.status_code = static_cast<int>(resp->status_code);

        // Success is 2xx status code
        if (resp->status_code >= 200 && resp->status_code < 300) {
            if (switched) {
                result.status_code = 0;
                result.error = "the printer was switched";
                if (on_complete) {
                    on_complete(result);
                }
                return;
            }
            result.success = true;

            // Try to parse response body as JSON
            if (!resp->body.empty()) {
                try {
                    result.data = json::parse(resp->body);
                } catch (const json::parse_error& e) {
                    spdlog::trace("[MoonrakerRestAPI] REST {} response is not JSON: {}", verb,
                                  e.what());
                    result.data = json::object();
                    result.data["_raw_body"] = resp->body;
                }
            }

            spdlog::debug("[MoonrakerRestAPI] REST {} {} succeeded (HTTP {})", verb, endpoint,
                          result.status_code);
        } else {
            result.success = false;
            result.error =
                "HTTP " + std::to_string(result.status_code) + ": " + resp->status_message();

            // Try to extract error details from response body
            if (!resp->body.empty()) {
                try {
                    auto error_json = json::parse(resp->body);
                    if (auto error =
                            helix::json_util::read_field<std::string>(error_json, "error")) {
                        result.error = std::move(*error);
                    } else if (auto message = helix::json_util::read_field<std::string>(
                                   error_json, "message")) {
                        result.error = std::move(*message);
                    }
                } catch (const std::exception& e) {
                    spdlog::trace("[MoonrakerRestAPI] Error response parsing failed: {}", e.what());
                }
            }

            // 404 = feature not configured/available, not an error worth warning about
            if (result.status_code == 404) {
                spdlog::debug("[MoonrakerRestAPI] REST {} {} failed: {}", verb, endpoint,
                              result.error);
            } else {
                spdlog::warn("[MoonrakerRestAPI] REST {} {} failed: {}", verb, endpoint,
                             result.error);
            }
        }

        if (on_complete) {
            on_complete(result);
        }
    });
}

} // namespace

// MoonrakerRestAPI Implementation

MoonrakerRestAPI::MoonrakerRestAPI(helix::IMoonrakerClient& client,
                                   const std::string& http_base_url)
    : client_(client), http_base_url_(http_base_url) {}

MoonrakerRestAPI::~MoonrakerRestAPI() = default;

// Generic REST Endpoint Operations

void MoonrakerRestAPI::call_rest_get(const std::string& endpoint, RestCallback on_complete) {
    send_rest(http_base_url_, HTTP_GET, endpoint, {}, std::move(on_complete));
}

void MoonrakerRestAPI::call_rest_post(const std::string& endpoint, const json& params,
                                      RestCallback on_complete) {
    send_rest(http_base_url_, HTTP_POST, endpoint, helix::json_util::safe_dump(params),
              std::move(on_complete));
}

// WLED Control Operations

void MoonrakerRestAPI::wled_get_strips(RestCallback on_success, ErrorCallback on_error) {
    spdlog::debug("[MoonrakerRestAPI] Fetching WLED strips");

    call_rest_get("/machine/wled/strips", [on_success, on_error](const RestResponse& resp) {
        if (resp.success) {
            if (on_success) {
                on_success(resp);
            }
        } else {
            spdlog::debug("[MoonrakerRestAPI] WLED get_strips failed: {}", resp.error);
            if (on_error) {
                on_error(MoonrakerError::unknown(resp.error, "wled"));
            }
        }
    });
}

void MoonrakerRestAPI::get_server_config(RestCallback on_success, ErrorCallback on_error) {
    spdlog::debug("[MoonrakerRestAPI] Fetching server config");

    call_rest_get("/server/config", [on_success, on_error](const RestResponse& resp) {
        if (resp.success) {
            if (on_success) {
                on_success(resp);
            }
        } else {
            spdlog::warn("[MoonrakerRestAPI] get_server_config failed: {}", resp.error);
            if (on_error) {
                on_error(MoonrakerError::unknown(resp.error, "server_config"));
            }
        }
    });
}

void MoonrakerRestAPI::wled_set_strip(const std::string& strip, const std::string& action,
                                      int brightness, int preset, SuccessCallback on_success,
                                      ErrorCallback on_error) {
    json body;
    body["strip"] = strip;
    body["action"] = action;

    if (brightness >= 0) {
        body["brightness"] = brightness;
    }
    if (preset >= 0) {
        body["preset"] = preset;
    }

    spdlog::debug("[MoonrakerRestAPI] WLED set_strip: strip={} action={} brightness={} preset={}",
                  strip, action, brightness, preset);

    call_rest_post("/machine/wled/strip", body,
                   [on_success, on_error, strip](const RestResponse& resp) {
                       if (resp.success) {
                           if (on_success) {
                               on_success();
                           }
                       } else {
                           spdlog::warn("[MoonrakerRestAPI] WLED set_strip '{}' failed: {}", strip,
                                        resp.error);
                           if (on_error) {
                               on_error(MoonrakerError::unknown(resp.error, "wled"));
                           }
                       }
                   });
}
