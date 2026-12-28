// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bundle_console_command.h"

#include "core/http_executor.h"
#include "gcode_response_lines.h"
#include "i_moonraker_client.h"
#include "json_utils.h"
#include "moonraker_error.h"
#include "system/debug_bundle_collector.h"

#include <spdlog/fmt/fmt.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>

using json = nlohmann::json;

namespace helix {

namespace bundle_console {

bool is_request(std::string_view line) {
    // Creality's K1 Klipper answers with this envelope, its missing quote included.
    static const std::string kUnknown = fmt::format("// Unknown command:\"{}\"", kCommand);
    static const std::string kUnknownK1 = fmt::format(
        "// {{\"code\":\"key61, \"msg\":\"Unknown command:{0}\", \"values\": [\"{0}\"]}}",
        kCommand);
    static const std::string kEchoed = fmt::format("// {}", kEchoCommand);
    return line == kUnknown || line == kMacroLine || line == kEchoed || line == kUnknownK1;
}

std::string plain_text(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text) {
        const bool plain = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                           (c >= '0' && c <= '9') ||
                           std::string_view(" .,:()/_-").find(c) != std::string_view::npos;
        if (plain) {
            out += c;
        }
    }
    return out;
}

std::string reply_gcode(std::string_view text, bool has_respond) {
    return has_respond
               ? fmt::format("RESPOND TYPE=command MSG=\"HelixScreen: {}\"", plain_text(text))
               : fmt::format("ECHO HELIXSCREEN=\"{}\"", plain_text(text));
}

} // namespace bundle_console

struct BundleConsoleCommand::Link {
    std::mutex mutex;
    IMoonrakerClient* client = nullptr; ///< null once the printer's scope is over

    /// When the last refusal was answered, so a flood of requests is not answered by
    /// a flood of replies. Seconds on the steady clock.
    std::atomic<int64_t> refused_at_s{0};
};

namespace {

using Link = BundleConsoleCommand::Link;

constexpr const char* kHandlerName = "bundle_console_command";
/// How long one request to Klipper is waited for.
constexpr std::chrono::seconds kRpcWait{5};
/// The code is worth waiting for: Moonraker or Klipper may be restarting just then.
constexpr int kFinalReplyTries = 15;
constexpr std::chrono::seconds kRetryPause{4};
constexpr int64_t kRefusalSpacingS = 10;

int64_t steady_s() {
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct RpcAnswer {
    std::mutex mutex;
    std::condition_variable arrived;
    bool done = false;
    bool ok = false;
    json response;

    void settle(bool success, const json& body) {
        std::lock_guard<std::mutex> lock(mutex);
        done = true;
        ok = success;
        response = body;
        arrived.notify_all();
    }
};

enum class RpcOutcome { Ok, Failed, Pending };

/// One request to the printer, waited for on this worker. Pending: it was sent and has
/// not been answered yet. The answers arrive on the WebSocket thread.
RpcOutcome ask(Link& link, const std::string& method, const json& params, json* response) {
    auto answer = std::make_shared<RpcAnswer>();
    {
        std::lock_guard<std::mutex> lock(link.mutex);
        if (!link.client) {
            return RpcOutcome::Failed;
        }
        link.client->send_jsonrpc(
            method, params, [answer](const json& body) { answer->settle(true, body); },
            [answer](const MoonrakerError&) { answer->settle(false, json()); },
            /*timeout_ms=*/0, /*silent=*/true);
    }
    std::unique_lock<std::mutex> lock(answer->mutex);
    if (!answer->arrived.wait_for(lock, kRpcWait, [&answer] { return answer->done; })) {
        return RpcOutcome::Pending;
    }
    if (answer->ok && response) {
        *response = answer->response;
    }
    return answer->ok ? RpcOutcome::Ok : RpcOutcome::Failed;
}

/// Prints @p text in the printer's console. False when Klipper did not take it. A line
/// waiting behind a long command in Klipper's queue counts as taken.
bool say(Link& link, const std::string& text) {
    // Asked every time: Klipper's configuration changes with a restart.
    json help;
    ask(link, "printer.gcode.help", json::object(), &help);
    const json* commands = json_util::find_object(help, "result");
    const bool has_respond = commands && commands->contains("RESPOND");
    const json params = {{"script", bundle_console::reply_gcode(text, has_respond)}};
    return ask(link, "printer.gcode.script", params, nullptr) != RpcOutcome::Failed;
}

/// say(), again and again while Klipper is away.
void say_for_sure(Link& link, const std::string& text) {
    for (int i = 0; i < kFinalReplyTries; ++i) {
        if (say(link, text)) {
            return;
        }
        {
            std::lock_guard<std::mutex> lock(link.mutex);
            if (!link.client) {
                break;
            }
        }
        std::this_thread::sleep_for(kRetryPause);
    }
    spdlog::warn("[BundleConsole] Klipper did not take the answer: {}", text);
}

std::string outcome_text(const BundleResult& result) {
    if (result.success) {
        return result.share_code.empty()
                   ? std::string("Debug bundle sent, but the server gave no share code.")
                   : fmt::format("Debug bundle sent. Share code: {}", result.share_code);
    }
    if (result.uploads_disabled) {
        return "This build of HelixScreen does not send debug bundles.";
    }
    if (result.busy) {
        return "A debug bundle is already being made. Wait for its share code.";
    }
    if (result.retry_after_s > 0) {
        return result.previous_code.empty()
                   ? fmt::format("The last try failed moments ago. Try again in {} seconds.",
                                 result.retry_after_s)
                   : fmt::format("A debug bundle was sent moments ago. Share code: {}. The next "
                                 "one can be sent in {} seconds.",
                                 result.previous_code, result.retry_after_s);
    }
    if (result.http_status > 0) {
        return fmt::format("The debug bundle was not sent: the server answered HTTP {}.",
                           result.http_status);
    }
    return "The debug bundle was not sent: no answer from crash.helixscreen.org. Check the "
           "printer's internet connection.";
}

/// Runs @p work off the UI and WebSocket threads. The slow lane has one worker, which a
/// long transfer can hold for an hour; a request from the console does not wait for it.
void run_on_worker(std::function<void()> work) {
    auto& slow = http::HttpExecutor::slow();
    auto& lane = slow.inflight() == 0 ? slow : http::HttpExecutor::fast();
    lane.submit(std::move(work));
}

/// WebSocket thread.
void on_request(const std::shared_ptr<Link>& link) {
    uint64_t ticket = 0;
    if (const auto refused = DebugBundleCollector::refuse_send(ticket)) {
        const int64_t now = steady_s();
        const int64_t last = link->refused_at_s.load();
        if (last != 0 && now - last < kRefusalSpacingS) {
            return;
        }
        link->refused_at_s.store(now);
        run_on_worker([link, text = outcome_text(*refused)] { say(*link, text); });
        return;
    }
    spdlog::info("[BundleConsole] Debug bundle asked for in the printer's console");
    run_on_worker([link, ticket] {
        say(*link, "Making a debug bundle. This can take a minute or two.");
        BundleOptions options;
        options.include_klipper_logs = true;
        options.include_moonraker_logs = true;
        say_for_sure(*link,
                     outcome_text(DebugBundleCollector::upload_from_worker(options, ticket)));
    });
}

} // namespace

BundleConsoleCommand::BundleConsoleCommand(IMoonrakerClient* client)
    : link_(std::make_shared<Link>()) {
    if (!client) {
        return;
    }
    link_->client = client;
    // The handler holds the link and never this object, so one still running on the
    // WebSocket thread while the scope ends touches nothing that is gone.
    client->register_method_callback(
        "notify_gcode_response", kHandlerName, [link = link_](const json& msg) {
            for_each_gcode_response_line(msg, [&link](const std::string& line) {
                if (bundle_console::is_request(line)) {
                    on_request(link);
                }
            });
        });
}

BundleConsoleCommand::~BundleConsoleCommand() {
    if (link_->client) {
        link_->client->unregister_method_callback("notify_gcode_response", kHandlerName);
    }
    std::lock_guard<std::mutex> lock(link_->mutex);
    link_->client = nullptr;
}

} // namespace helix
