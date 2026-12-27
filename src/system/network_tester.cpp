// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "network_tester.h"

#include "ui_update_queue.h"

#include "helix_thread.h"
#include "safe_resolve.h"
#include "spdlog/spdlog.h"
#include "system/child_process.h"
#include "tcp_connect.h"
#include "text_io.h"

#ifdef __APPLE__
#include "system/run_capture.h"
#endif

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <initializer_list>
#include <sys/wait.h>
#include <unistd.h>

namespace tio = helix::text_io;

// ============================================================================
// Constructor / Destructor
// ============================================================================

NetworkTester::NetworkTester() {
    spdlog::debug("[NetworkTester] Initialized");
}

NetworkTester::~NetworkTester() {
    // NOTE: Don't use spdlog here - during exit(), spdlog may already be destroyed
    // which causes a crash. Just silently clean up.

    // Signal cancellation to any running test
    cancelled_ = true;

    // MUST join thread if joinable, regardless of running_ state.
    // A completed test (running_=false) still has a joinable thread.
    // Destroying a joinable std::thread without join() calls std::terminate()!
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
}

void NetworkTester::init_self_reference(std::shared_ptr<NetworkTester> self) {
    self_ = self;
    spdlog::debug("[NetworkTester] Self-reference initialized for async callback safety");
}

// ============================================================================
// Public API
// ============================================================================

void NetworkTester::start_test(Callback callback) {
    if (running_) {
        spdlog::warn("[NetworkTester] Test already running, ignoring start_test");
        return;
    }

    spdlog::info("[NetworkTester] Starting network connectivity test");

    // CRITICAL: Join any previous thread before starting new one.
    // If a previous test completed naturally, the thread is still joinable
    // even though running_ is false. Assigning to a joinable std::thread
    // causes std::terminate()!
    if (worker_thread_.joinable()) {
        spdlog::debug("[NetworkTester] Joining previous worker thread");
        worker_thread_.join();
    }

    callback_ = callback;
    running_ = true;
    cancelled_ = false;

    // Clear previous results
    result_ = TestResult{};

    // Spawn worker thread
    worker_thread_ = helix::make_thread(&NetworkTester::run_test, this);
}

void NetworkTester::cancel() {
    if (!running_) {
        return;
    }

    spdlog::debug("[NetworkTester] Cancelling test");
    cancelled_ = true;

    // Wait for thread to exit
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }

    running_ = false;
    spdlog::debug("[NetworkTester] Test cancelled");
}

bool NetworkTester::is_running() const {
    return running_;
}

// ============================================================================
// Worker Thread
// ============================================================================

void NetworkTester::run_test() {
    spdlog::debug("[NetworkTester] Worker thread started");

    Probes probes{
        [this] { return get_default_gateway(); },
        [this](const std::string& host, int timeout) { return ping_host(host, timeout); },
        [](const std::string& host, uint16_t port) -> std::optional<helix::ConnectFailureKind> {
            sockaddr_in addr{};
            if (helix::safe_resolve(host, port, addr) != 0) {
                return helix::ConnectFailureKind::Unknown;
            }
            const helix::TcpConnect connected = helix::tcp_connect(addr, std::chrono::seconds(2));
            if (connected.fd < 0) {
                return connected.failure;
            }
            ::close(connected.fd);
            return std::nullopt;
        }};
    result_ = run_sequence(
        probes,
        [this](TestState state, const TestResult& result) {
            result_ = result;
            report_state(state);
        },
        cancelled_);
    running_ = false;

    spdlog::debug("[NetworkTester] Worker thread finished");
}

NetworkTester::TestResult NetworkTester::run_sequence(const Probes& probes,
                                                      const Callback& on_state,
                                                      const std::atomic<bool>& cancelled) {
    TestResult result;

    // Step 1: gateway
    on_state(TestState::TESTING_GATEWAY, result);

    result.gateway_ip = probes.default_gateway();
    if (result.gateway_ip.empty()) {
        result.error_message = "No default gateway found";
        spdlog::warn("[NetworkTester] {}", result.error_message);
        on_state(TestState::FAILED, result);
        return result;
    }

    if (cancelled) {
        spdlog::debug("[NetworkTester] Test cancelled during gateway lookup");
        return result;
    }

    // Pings the host, and tries the TCP ports when ping cannot run.
    auto reach = [&probes, &cancelled](const std::string& host,
                                       std::initializer_list<uint16_t> ports,
                                       bool refusal_answers) {
        const PingReply reply = probes.ping(host, 2);
        if (reply != PingReply::COULD_NOT_PING) {
            return reply;
        }
        for (uint16_t port : ports) {
            if (cancelled) {
                break;
            }
            const auto failure = probes.tcp(host, port);
            if (!failure || (refusal_answers && *failure == helix::ConnectFailureKind::Refused)) {
                return PingReply::ANSWERED;
            }
        }
        return PingReply::COULD_NOT_PING;
    };

    spdlog::debug("[NetworkTester] Testing gateway: {}", result.gateway_ip);
    const PingReply gateway = reach(result.gateway_ip, {53, 80}, true);
    result.gateway_ok = gateway == PingReply::ANSWERED;
    result.gateway_unknown = gateway == PingReply::COULD_NOT_PING;
    if (!result.gateway_ok) {
        spdlog::warn("[NetworkTester] Gateway {} {}; testing the internet anyway",
                     result.gateway_ip,
                     result.gateway_unknown ? "could not be checked" : "did not answer ping");
    }

    if (cancelled) {
        spdlog::debug("[NetworkTester] Test cancelled after gateway test");
        return result;
    }

    // Step 2: internet. Google DNS first, Cloudflare as the fallback.
    on_state(TestState::TESTING_INTERNET, result);

    spdlog::debug("[NetworkTester] Testing internet: 8.8.8.8");
    result.internet_ok = reach("8.8.8.8", {53, 443}, false) == PingReply::ANSWERED;
    if (!result.internet_ok && !cancelled) {
        spdlog::debug("[NetworkTester] Testing internet: 1.1.1.1 (fallback)");
        result.internet_ok = reach("1.1.1.1", {53, 443}, false) == PingReply::ANSWERED;
    }

    if (cancelled) {
        spdlog::debug("[NetworkTester] Test cancelled during internet test");
        return result;
    }

    // Traffic that reached the internet went through the gateway.
    if (result.internet_ok && result.gateway_unknown) {
        result.gateway_ok = true;
        result.gateway_unknown = false;
    }

    if (!result.internet_ok) {
        result.error_message = result.gateway_ok ? "Internet unreachable (gateway OK)"
                               : result.gateway_unknown
                                   ? "No reply from the internet"
                                   : "No reply from the gateway or the internet";
        spdlog::warn("[NetworkTester] {}", result.error_message);
    } else {
        if (!result.gateway_ok) {
            result.warning_message = "The gateway does not answer ping, but the internet works";
        }
        spdlog::info("[NetworkTester] Network connectivity test passed{}",
                     result.gateway_ok ? "" : " (gateway does not answer ping)");
    }

    on_state(result.internet_ok ? TestState::COMPLETED : TestState::FAILED, result);
    return result;
}

void NetworkTester::report_state(TestState state) {
    if (!callback_) {
        spdlog::warn("[NetworkTester] No callback registered, ignoring state change");
        return;
    }

    // CRITICAL: This is called from worker thread - must dispatch to LVGL thread!
    spdlog::debug("[NetworkTester] Reporting state: {} (from worker thread)",
                  static_cast<int>(state));

    // Helper struct for async callback dispatch
    struct CallbackData {
        std::weak_ptr<NetworkTester> tester;
        TestState state;
        TestResult result;
    };

    // Use RAII-safe async callback wrapper
    helix::ui::queue_update<CallbackData>(
        std::make_unique<CallbackData>(CallbackData{self_, state, result_}),
        [](CallbackData* data) {
            spdlog::debug("[NetworkTester] Async callback executing in LVGL thread");

            // Safely check if tester still exists
            if (auto tester = data->tester.lock()) {
                if (tester->callback_) {
                    tester->callback_(data->state, data->result);
                } else {
                    spdlog::warn("[NetworkTester] Callback was cleared before async dispatch");
                }
            } else {
                spdlog::debug(
                    "[NetworkTester] Tester destroyed before async callback - safely ignored");
            }
        });
}

// ============================================================================
// Platform-Specific Helpers
// ============================================================================

std::string NetworkTester::get_default_gateway() {
#ifdef __APPLE__
    // macOS: Use 'route -n get default' and parse the 'gateway:' line
    int exit_code = -1;
    const std::string result = helix::run_capture("route -n get default 2>/dev/null", exit_code);
    if (exit_code != 0) {
        spdlog::warn("[NetworkTester] 'route' command failed with code {}", exit_code);
        return "";
    }

    // Parse output for "gateway: X.X.X.X"
    for (std::string_view line : tio::lines(result)) {
        if (line.find("gateway:") != std::string_view::npos) {
            // Extract IP after "gateway: "
            size_t pos = line.find(':');
            if (pos != std::string_view::npos) {
                std::string gateway(line.substr(pos + 1));
                // Trim whitespace
                gateway.erase(0, gateway.find_first_not_of(" \t\r\n"));
                gateway.erase(gateway.find_last_not_of(" \t\r\n") + 1);
                spdlog::debug("[NetworkTester] Found gateway: {}", gateway);
                return gateway;
            }
        }
    }

    spdlog::warn("[NetworkTester] No gateway found in route output");
    return "";

#else
    // Linux: Parse /proc/net/route for line with destination 00000000
    tio::LineReader route_file("/proc/net/route");
    if (!route_file) {
        spdlog::error("[NetworkTester] Failed to open /proc/net/route");
        return "";
    }

    std::string line;
    route_file.next(line); // Skip header

    while (route_file.next(line)) {
        auto tokens = tio::split_ws(line);
        if (tokens.size() < 3)
            continue;
        std::string destination(tokens[1]);
        std::string gateway(tokens[2]);

        // Default route has destination 00000000
        if (destination == "00000000") {
            // Gateway is in hex (little-endian), convert to IP
            if (gateway.length() == 8) {
                unsigned long gw_hex = std::strtoul(gateway.c_str(), nullptr, 16);
                char ip[16];
                snprintf(ip, sizeof(ip), "%lu.%lu.%lu.%lu", (gw_hex & 0xFF), (gw_hex >> 8) & 0xFF,
                         (gw_hex >> 16) & 0xFF, (gw_hex >> 24) & 0xFF);
                spdlog::debug("[NetworkTester] Found gateway: {}", ip);
                return ip;
            }
        }
    }

    spdlog::warn("[NetworkTester] No default gateway found in /proc/net/route");
    return "";
#endif
}

NetworkTester::PingReply NetworkTester::ping_host(const std::string& host, int timeout_sec) {
#if defined(ESP_PLATFORM)
    (void)host;
    (void)timeout_sec;
    return PingReply::COULD_NOT_PING; // the firmware has no processes
#else
#ifdef __APPLE__
    const char* timeout_flag = "-t";
#else
    const char* timeout_flag = "-W";
#endif

    std::string timeout_str = std::to_string(timeout_sec);

    spdlog::debug("[NetworkTester] Pinging {} (timeout={}s)", host, timeout_sec);

    // argv, never a shell: host could be user-influenced
    const char* argv[] = {"ping",       "-c",   "1", timeout_flag, timeout_str.c_str(),
                          host.c_str(), nullptr};
    int errors[2];
    if (::pipe(errors) != 0) {
        spdlog::warn("[NetworkTester] Ping {} failed: pipe(): {}", host, strerror(errno));
        return PingReply::COULD_NOT_PING;
    }
    helix::ChildIo io;
    io.stderr_fd = errors[1];
    helix::ChildOptions options;
    options.search_path = true;
    const pid_t pid = helix::spawn_child("ping", argv, nullptr, io, options);
    const int spawn_errno = errno;
    ::close(errors[1]);
    if (pid < 0) {
        ::close(errors[0]);
        spdlog::warn("[NetworkTester] Ping {} failed: ping did not start: {}", host,
                     strerror(spawn_errno));
        return PingReply::COULD_NOT_PING;
    }

    int status = 0;
    pid_t reaped = 0;
    do {
        reaped = ::waitpid(pid, &status, 0);
    } while (reaped < 0 && errno == EINTR);

    // ping's few lines fit the pipe, so they are read once it has exited; the
    // read never blocks on a descriptor another child inherited.
    std::string said;
    ::fcntl(errors[0], F_SETFL, O_NONBLOCK);
    char buf[256];
    ssize_t n = 0;
    while ((n = ::read(errors[0], buf, sizeof(buf))) > 0) {
        said.append(buf, static_cast<size_t>(n));
    }
    ::close(errors[0]);

    if (reaped < 0) {
        spdlog::error("[NetworkTester] waitpid() failed: {}", strerror(errno));
        return PingReply::COULD_NOT_PING;
    }

    const bool exited = WIFEXITED(status);
    if (exited && WEXITSTATUS(status) == 0) {
        spdlog::debug("[NetworkTester] Ping {} succeeded", host);
        return PingReply::ANSWERED;
    }
    if (exited) {
        spdlog::warn("[NetworkTester] Ping {} failed: exit status {} {}", host, WEXITSTATUS(status),
                     said);
    } else {
        spdlog::warn("[NetworkTester] Ping {} failed: child ended by signal {}", host,
                     WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    }
    // Silence is exit 1 with nothing on stderr. iputils exits 2 for its errors;
    // BusyBox exits 1 for those too, and says why on stderr.
    return exited && WEXITSTATUS(status) == 1 && said.empty() ? PingReply::NO_ANSWER
                                                              : PingReply::COULD_NOT_PING;
#endif
}
