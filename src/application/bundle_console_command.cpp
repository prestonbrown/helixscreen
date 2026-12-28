// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "bundle_console_command.h"

#include "core/http_executor.h"
#include "core/text_io.h"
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

bool was_typed(const json& store) {
    const json* entries = json_util::find_member(store, "gcode_store");
    bool waiting = false;     // a command no answer has followed yet
    bool answers_one = false; // whether the newest answer followed a command
    if (entries) {
        json_util::for_each_element(*entries, [&](const json& entry) {
            const std::string message = json_util::safe_string(entry, "message");
            if (json_util::safe_string(entry, "type") == "command") {
                const std::string sent = text_io::to_upper(text_io::trim(message));
                waiting = waiting || sent == kCommand || sent == kEchoCommand;
            } else if (is_request(message)) {
                answers_one = waiting;
                waiting = false;
            }
        });
    }
    return waiting || answers_one;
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

    /// A request is being looked up: a print file full of them asks Moonraker once at a time.
    std::atomic<bool> checking{false};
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

/// Runs @p work off the UI and WebSocket threads. The slow lane has one worker, which a
/// long transfer can hold for an hour; a request from the console does not wait for it.
void run_on_worker(std::function<void()> work) {
    auto& slow = http::HttpExecutor::slow();
    auto& lane = slow.inflight() == 0 ? slow : http::HttpExecutor::fast();
    lane.submit(std::move(work));
}

/// On a worker.
void answer_request(const std::shared_ptr<Link>& link) {
    json store;
    // All of it: verbose output can stand between a command and its answer.
    ask(*link, "server.gcode_store", {{"count", 1000}}, &store);
    link->checking.store(false);
    const json* result = json_util::find_object(store, "result");
    if (!result || !bundle_console::was_typed(*result)) {
        spdlog::info("[BundleConsole] Request ignored: nobody typed it, it came from a file or "
                     "a macro");
        return;
    }
    uint64_t ticket = 0;
    if (const auto refused = DebugBundleCollector::refuse_send(ticket)) {
        const int64_t now = steady_s();
        const int64_t last = link->refused_at_s.load();
        if (last != 0 && now - last < kRefusalSpacingS) {
            return;
        }
        link->refused_at_s.store(now);
        say(*link, bundle_outcome_text(*refused));
        return;
    }
    spdlog::info("[BundleConsole] Debug bundle asked for in the printer's console");
    say(*link, "Making a debug bundle. This can take a minute or two.");
    BundleOptions options;
    options.include_klipper_logs = true;
    options.include_moonraker_logs = true;
    say_for_sure(*link,
                 bundle_outcome_text(DebugBundleCollector::upload_from_worker(options, ticket)));
}

/// WebSocket thread.
void on_request(const std::shared_ptr<Link>& link) {
    if (!link->checking.exchange(true)) {
        run_on_worker([link] { answer_request(link); });
    }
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
