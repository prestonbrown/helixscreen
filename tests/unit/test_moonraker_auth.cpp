// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_moonraker_auth.cpp
 * @brief The Moonraker API key reaches the printer it belongs to, over HTTP and
 *        the WebSocket upgrade, and nothing else.
 *
 * Run with: ./build/bin/helix-tests "[moonraker-auth]"
 */

#include "../mocks/mock_websocket_server.h"
#include "../test_helpers/loopback_http_server.h"
#include "config.h"
#include "host_identity.h"
#include "hv/EventLoopThread.h"
#include "hv/requests.h"
#include "moonraker_auth.h"
#include "moonraker_auth_http.h"
#include "moonraker_client.h"
#include "printer_retarget.h"
#include "utils/network_validation.h"

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

#include "../catch_amalgamated.hpp"

using namespace helix;
using namespace helix::moonraker_auth;

namespace {

/// Leaves no credential behind for the next test.
struct CredentialGuard {
    ~CredentialGuard() {
        set_credential({});
    }
};

} // namespace

TEST_CASE("moonraker auth: the key goes only to its own printer", "[moonraker-auth]") {
    CredentialGuard guard;
    set_credential({"Printer.LAN", 7125, "k"});

    CHECK(key_for("printer.lan", 7125) == "k");
    CHECK(key_for("printer.lan", 7126).empty());
    CHECK(key_for("other.lan", 7125).empty());

    CHECK(key_for_url("ws://printer.lan:7125/websocket") == "k");
    CHECK(key_for_url("http://printer.lan:7125/server/info?x=1") == "k");
    CHECK(key_for_url("http://printer.lan/server/info").empty());
    CHECK(key_for_url("http://printer.lan:80/server/info").empty());

    set_credential({"::1", 7125, "v6"});
    CHECK(key_for_url("ws://[::1]:7125/websocket") == "v6");
    CHECK(key_for_url("ws://[::1]/websocket").empty());

    set_credential({"printer.lan", 7125, ""});
    CHECK(key_for("printer.lan", 7125).empty());
}

TEST_CASE("moonraker auth: a printer reached over loopback keeps its key at its saved name",
          "[moonraker-auth]") {
    CredentialGuard guard;
    set_credential({"127.0.0.1", 7125, "k", "Printer.LAN"});

    CHECK(key_for("127.0.0.1", 7125) == "k");
    CHECK(key_for("printer.lan", 7125) == "k");
    CHECK(key_for("printer.lan", 7126).empty());
    CHECK(key_for("other.lan", 7125).empty());
    CHECK(header_action("printer.lan", 7125, "").action == HeaderAction::Set);
}

TEST_CASE("moonraker auth: a refused login over loopback goes back to the saved address",
          "[moonraker-auth]") {
    const Credential mapped{"127.0.0.1", 7125, "", "192.168.1.5"};
    CHECK(should_leave_loopback(mapped, LoopbackRefusal::Login, {}));
    CHECK(should_leave_loopback(mapped, LoopbackRefusal::Login, {"0.0.0.0:7125"}));
    // Only a connection that was mapped to loopback has a saved address to go back to.
    CHECK_FALSE(should_leave_loopback({"127.0.0.1", 7125, "", ""}, LoopbackRefusal::Login, {}));
    CHECK_FALSE(
        should_leave_loopback({"192.168.1.5", 7125, "", "printer"}, LoopbackRefusal::Login, {}));
}

TEST_CASE("moonraker auth: a refused connect over loopback goes back only to a LAN-bound Moonraker",
          "[moonraker-auth]") {
    const Credential mapped{"127.0.0.1", 7125, "", "192.168.1.5"};
    CHECK(should_leave_loopback(mapped, LoopbackRefusal::Connect, {"192.168.1.5:7125"}));
    // Nothing listening yet, or listening where loopback reaches: starting or restarting.
    CHECK_FALSE(should_leave_loopback(mapped, LoopbackRefusal::Connect, {}));
    CHECK_FALSE(should_leave_loopback(mapped, LoopbackRefusal::Connect, {"0.0.0.0:7125"}));
    CHECK_FALSE(should_leave_loopback({"127.0.0.1", 7125, "", ""}, LoopbackRefusal::Connect,
                                      {"192.168.1.5:7125"}));
}

TEST_CASE("moonraker auth: what a request does with its header", "[moonraker-auth]") {
    CredentialGuard guard;
    set_credential({"printer.lan", 7125, "k"});

    const HeaderDecision set = header_action("printer.lan", 7125, "");
    CHECK(set.action == HeaderAction::Set);
    CHECK(set.key == "k");
    CHECK(header_action("printer.lan", 7125, "stale").action == HeaderAction::Set);
    CHECK(header_action("printer.lan", 7125, "k").action == HeaderAction::Leave);
    CHECK(header_action("webcam.lan", 80, "").action == HeaderAction::Leave);
    // Another service's key belongs to the caller that set it.
    CHECK(header_action("telemetry.example", 443, "other").action == HeaderAction::Leave);
    // Ours, carried to a host it does not belong to (a redirect), comes off.
    CHECK(header_action("elsewhere.example", 443, "k").action == HeaderAction::Remove);
}

TEST_CASE("moonraker auth: every libhv request to the printer carries the key",
          "[moonraker-auth]") {
    CredentialGuard guard;
    install_http_request_hook();

    std::mutex m;
    std::string seen;
    test::LoopbackHttpServer server;
    server.service().GET("/server/info", [&](HttpRequest* req, HttpResponse* resp) {
        std::lock_guard<std::mutex> lock(m);
        seen = req->GetHeader(kApiKeyHeader);
        return resp->String("{}");
    });
    REQUIRE(server.start());
    const std::string url = server.url("/server/info");
    const int port = std::stoi(url.substr(url.rfind(':') + 1));

    auto get_and_read = [&](const http_headers& headers = {}) {
        {
            std::lock_guard<std::mutex> lock(m);
            seen = "<none>";
        }
        auto resp = requests::get(url.c_str(), headers);
        REQUIRE(resp);
        REQUIRE(resp->status_code == HTTP_STATUS_OK);
        std::lock_guard<std::mutex> lock(m);
        return seen;
    };

    set_credential({"127.0.0.1", port, "secret"});
    CHECK(get_and_read() == "secret");

    // Another port is another server: it gets no key.
    set_credential({"127.0.0.1", port + 1, "secret"});
    CHECK(get_and_read().empty());

    // A key the caller set for that server stays as the caller set it.
    CHECK(get_and_read({{kApiKeyHeader, "callers-own"}}) == "callers-own");
}

TEST_CASE("moonraker auth: the WebSocket upgrade carries the key",
          "[moonraker-auth][moonraker][client]") {
    CredentialGuard guard;
    MockWebSocketServer server;
    REQUIRE(server.start(0) > 0);
    set_credential({"127.0.0.1", server.port(), "ws-secret"});

    auto loop = std::make_shared<hv::EventLoopThread>();
    loop->start();
    auto client = std::make_unique<MoonrakerClient>(loop->loop());
    client->connect(server.url().c_str(), []() {}, []() {});

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline && server.connection_count() == 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    REQUIRE(server.connection_count() > 0);
    CHECK(server.last_upgrade_header(kApiKeyHeader) == "ws-secret");

    SECTION("once connected, an observer fires at once and a request is answered") {
        const auto up_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < up_by &&
               client->get_connection_state() != helix::ConnectionState::CONNECTED) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        std::atomic<int> observed{0};
        client->add_connected_observer("test", [&observed] { ++observed; });
        CHECK(observed == 1);
        CHECK(client->remove_connected_observer("test"));
        CHECK_FALSE(client->remove_connected_observer("test"));

        server.on_method("printer.info", [](const json&) { return json{{"state", "ready"}}; });
        std::atomic<bool> answered{false};
        CHECK(client->send_jsonrpc("printer.info", json(), [&answered](const json&) {
            answered = true;
        }) != helix::kInvalidRequestId);
        const auto reply_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < reply_by && !answered) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        CHECK(answered);
    }

    SECTION("a reconnect to a printer with no key sends none") {
        client->disconnect();
        const auto closed_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < closed_by && server.connection_count() > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(server.connection_count() == 0);

        set_credential({"127.0.0.1", server.port() + 1, "other-printers"});
        client->connect(server.url().c_str(), []() {}, []() {});
        const auto open_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < open_by && server.connection_count() == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        REQUIRE(server.connection_count() > 0);
        CHECK(server.last_upgrade_header(kApiKeyHeader).empty());
    }

    client->disconnect();
    loop->stop();
    loop->join();
    client.reset();
}

TEST_CASE("moonraker auth: the active printer's saved key", "[moonraker-auth]") {
    Config* config = Config::get_instance();
    const std::string df = config->df();
    nlohmann::json& printer = config->get_json(df.substr(0, df.size() - 1));
    const nlohmann::json saved = printer;

    printer["moonraker_host"] = "printer.lan";
    printer.erase("moonraker_port");

    SECTION("a string key is trimmed, at the address the URL uses") {
        printer["moonraker_api_key"] = "  from-settings  ";
        const Credential c = active_printer_credential();
        CHECK(c.api_key == "from-settings");
        CHECK(c.host == "printer.lan");
        // No saved port: the default the connection URL also falls back to.
        CHECK(c.port == helix::kDefaultMoonrakerPort);
        CHECK(active_printer_ws_url() ==
              "ws://printer.lan:" + std::to_string(helix::kDefaultMoonrakerPort) + "/websocket");
    }
    SECTION("this machine saved by its own name connects over loopback; its key goes to both") {
        char own[256] = {};
        REQUIRE(gethostname(own, sizeof(own) - 1) == 0);
        printer["moonraker_host"] = own;
        // No listener on this port: a Moonraker still starting, on its default wildcard.
        printer["moonraker_port"] = 1;
        printer["moonraker_api_key"] = "k";
        const Credential c = active_printer_credential();
        CHECK(c.host == "127.0.0.1");
        CHECK(c.saved_host == own);
        CHECK(active_printer_ws_url() == "ws://127.0.0.1:1/websocket");
        CHECK(active_printer_http_url() == "http://127.0.0.1:1");
        CredentialGuard guard;
        set_credential(c);
        CHECK(key_for(own, 1) == "k");
        CHECK(key_for("127.0.0.1", 1) == "k");
    }
    SECTION("a refused login keeps this machine at its saved name for the session") {
        char own[256] = {};
        REQUIRE(gethostname(own, sizeof(own) - 1) == 0);
        printer["moonraker_host"] = own;
        printer["moonraker_port"] = 1;
        CredentialGuard guard;
        set_credential(active_printer_credential());
        REQUIRE(recorded_credential().host == "127.0.0.1");

        CHECK(leave_loopback_if_refused(LoopbackRefusal::Login));
        CHECK(active_printer_credential().host == own);
        CHECK(active_printer_ws_url() == "ws://" + std::string(own) + ":1/websocket");
        forget_loopback_refusals();
        CHECK(active_printer_credential().host == "127.0.0.1");
    }
    SECTION("a refused connect leaves loopback only for a Moonraker bound to the LAN address") {
        char own[256] = {};
        REQUIRE(gethostname(own, sizeof(own) - 1) == 0);
        const std::string lan = select_lan_ipv4(local_interface_ips());
        if (lan.empty()) {
            SKIP("no LAN address to bind a listener to");
        }
        const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
        REQUIRE(fd >= 0);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        REQUIRE(inet_pton(AF_INET, lan.c_str(), &addr.sin_addr) == 1);
        REQUIRE(::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
        socklen_t len = sizeof(addr);
        REQUIRE(::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len) == 0);
        const int port = ntohs(addr.sin_port);
        printer["moonraker_host"] = own;
        printer["moonraker_port"] = port;
        CredentialGuard guard;
        // Recorded before Moonraker listened: nothing on the port, so loopback.
        set_credential(active_printer_credential());
        REQUIRE(recorded_credential().host == "127.0.0.1");
        CHECK_FALSE(leave_loopback_if_refused(LoopbackRefusal::Connect));

        REQUIRE(::listen(fd, 1) == 0);
        CHECK(leave_loopback_if_refused(LoopbackRefusal::Connect));
        ::close(fd);
        // Remembered: with nothing listening again, it still is not mapped.
        CHECK(active_printer_credential().host == own);
        forget_loopback_refusals();
    }
    SECTION("another machine's address is connected to as saved") {
        printer["moonraker_host"] = "192.0.2.1";
        const Credential c = active_printer_credential();
        CHECK(c.host == "192.0.2.1");
        CHECK(c.saved_host.empty());
        CHECK(active_printer_ws_url() ==
              "ws://192.0.2.1:" + std::to_string(helix::kDefaultMoonrakerPort) + "/websocket");
    }
    SECTION("false, absent and blank all mean no key") {
        printer["moonraker_api_key"] = false;
        CHECK(active_printer_credential().api_key.empty());
        printer.erase("moonraker_api_key");
        CHECK(active_printer_credential().api_key.empty());
        printer["moonraker_api_key"] = "   ";
        CHECK(active_printer_credential().api_key.empty());
    }

    printer = saved;
}

TEST_CASE("moonraker auth: a plausible key is 32 hex digits", "[moonraker-auth][api-key]") {
    CHECK(is_plausible_api_key("0123456789abcdef0123456789abcdef"));
    CHECK(is_plausible_api_key("0123456789ABCDEF0123456789ABCDEF"));
    CHECK_FALSE(is_plausible_api_key(""));
    CHECK_FALSE(is_plausible_api_key("0123456789abcdef0123456789abcde"));
    CHECK_FALSE(is_plausible_api_key("0123456789abcdef0123456789abcdef0"));
    CHECK_FALSE(is_plausible_api_key("0123456789abcdef0123456789abcdeg"));
    CHECK_FALSE(is_plausible_api_key(" 123456789abcdef0123456789abcdef"));
}

TEST_CASE("moonraker auth: a refused login is recognized and reported once per credential",
          "[moonraker-auth][api-key]") {
    CredentialGuard guard;
    CHECK(is_unauthorized_error(401, ""));
    CHECK(is_unauthorized_error(0, "Unauthorized"));
    CHECK(is_unauthorized_error(-32000, "unauthorized"));
    CHECK_FALSE(is_unauthorized_error(403, "Forbidden"));
    CHECK_FALSE(is_unauthorized_error(-32601, "Method not found"));

    set_credential({"printer.lan", 7125, ""});
    CHECK_FALSE(unauthorized());
    CHECK(mark_unauthorized());
    CHECK(unauthorized());
    // A reconnect with the same credential is refused the same way; one report covers it.
    CHECK_FALSE(mark_unauthorized());

    // The next connect attempt has not been refused yet.
    set_credential({"printer.lan", 7125, "0123456789abcdef0123456789abcdef"});
    CHECK_FALSE(unauthorized());
    CHECK(mark_unauthorized());
}

TEST_CASE("moonraker auth: the key is set on the active printer's entry only",
          "[moonraker-auth][api-key]") {
    Config* config = Config::get_instance();
    const std::string df = config->df();
    nlohmann::json& printer = config->get_json(df.substr(0, df.size() - 1));
    const nlohmann::json saved = printer;

    set_active_printer_api_key("  0123456789abcdef0123456789abcdef ");
    CHECK(printer["moonraker_api_key"] == "0123456789abcdef0123456789abcdef");
    CHECK(active_printer_credential().api_key == "0123456789abcdef0123456789abcdef");

    set_active_printer_api_key("   ");
    CHECK(printer["moonraker_api_key"] == false);
    CHECK(active_printer_credential().api_key.empty());

    printer = saved;
}
