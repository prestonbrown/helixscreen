// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_web_setup_layout.cpp
 * @brief Web Setup's layout API: the schema, body validation, the placement diff,
 * the apply/revert endpoint on a real PanelWidgetConfig, and the server routes.
 */

#include "../test_helpers/config_test_access.h"
#include "../test_helpers/raw_http_client.h"
#include "config.h"
#include "panel_widget_config.h"
#include "panel_widget_registry.h"
#include "remote_screen_control.h"
#include "remote_screen_http_server.h"
#include "remote_screen_server_sink.h"
#include "web_setup_layout.h"

#include <arpa/inet.h>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using namespace helix;
using namespace helix::web_setup;
using helix::test::raw_http;
using json = nlohmann::json;

namespace {

json widget(const std::string& id, int col, int row, int colspan, int rowspan,
            bool enabled = true) {
    return {{"id", id},   {"enabled", enabled}, {"col", col},
            {"row", row}, {"colspan", colspan}, {"rowspan", rowspan}};
}

json page(const std::string& id, std::vector<json> widgets) {
    return {{"id", id}, {"widgets", json(widgets)}};
}

const json* find_widget(const json& list, const std::string& id) {
    for (const auto& w : list) {
        if (w.value("id", "") == id) {
            return &w;
        }
    }
    return nullptr;
}

/// A 12x8 body holding a printer widget and a screen-scoped one.
json apply_body(int clock_col = 4) {
    return {{"grid", {{"cols", 12}, {"rows", 8}}},
            {"main_page_index", 0},
            {"pages", json::array({page("main", {widget("temperature", 0, 0, 2, 2),
                                                 widget("clock", clock_col, 0, 4, 2)})})}};
}

} // namespace

// ---------------------------------------------------------------------------
// Pure parts
// ---------------------------------------------------------------------------

TEST_CASE("web_setup: schema carries the catalog in tracks, availability and the pages as given",
          "[web_setup]") {
    SchemaInputs in;
    in.app_version = "9.9.9";
    in.screen = {800, 480, 102, 8, 690, 464, 94};
    in.cols = 12;
    in.rows = 8;
    in.can_revert = true;
    in.published_pages = {{"pages", json::array({page("main", {widget("clock", 0, 0, 4, 2)})})},
                          {"main_page_index", 0},
                          {"next_page_id", 3}};
    in.gated = [](const PanelWidgetDef& def) { return std::string(def.id) == "led"; };

    const json s = build_schema(in);
    CHECK(s["schema"] == home_layout::kSchema);
    CHECK(s["app_version"] == "9.9.9");
    CHECK(s["screen"] == json{{"w", 800},
                              {"h", 480},
                              {"content", {{"x", 102}, {"y", 8}, {"w", 690}, {"h", 464}}},
                              {"nav_w", 94}});
    CHECK(s["grid"] == json{{"cols", 12}, {"rows", 8}});
    CHECK(s["can_revert"] == true);
    CHECK(s["apply_pending"] == false);
    CHECK(s["widgets"].size() == get_all_widget_defs().size());
    CHECK(s["categories"].size() == get_widget_categories().size());
    CHECK(s["categories"][0]["id"] == "print_status");

    const PanelWidgetDef* preheat = find_widget_def("preheat");
    REQUIRE(preheat != nullptr);
    const json* w = find_widget(s["widgets"], "preheat");
    REQUIRE(w != nullptr);
    CHECK((*w)["colspan"] == preheat->colspan);
    CHECK((*w)["min_colspan"] == preheat->effective_min_colspan());
    CHECK((*w)["max_rowspan"] == preheat->effective_max_rowspan());
    CHECK((*w)["col_step"] == widget_snap_steps("preheat").first);
    CHECK((*w)["row_step"] == widget_snap_steps("preheat").second);
    CHECK((*w)["category"] == "temperature");
    CHECK((*w)["available"] == true);
    CHECK((*w)["unavailable_hint"] == "");
    CHECK_FALSE((*w)["codepoint"].get<std::string>().empty());

    const json* led = find_widget(s["widgets"], "led");
    REQUIRE(led != nullptr);
    CHECK((*led)["available"] == false);
    CHECK((*led)["unavailable_hint"] == find_widget_def("led")->hardware_gate_hint);

    const json* clock = find_widget(s["widgets"], "clock");
    REQUIRE(clock != nullptr);
    CHECK((*clock)["scope"] == "screen");

    CHECK(s["layout"]["main_page_index"] == 0);
    CHECK(s["layout"]["pages"] == in.published_pages["pages"]);
    CHECK_FALSE(s["layout"].contains("next_page_id"));
}

TEST_CASE("web_setup: an apply body keeps screen-scoped widgets", "[web_setup]") {
    std::string error;
    const auto parsed = parse_apply_body(apply_body().dump(), error);
    REQUIRE(parsed.has_value());
    CHECK(error.empty());
    CHECK(parsed->cols == 12);
    CHECK(parsed->rows == 8);
    CHECK(find_widget(parsed->pages_payload["pages"][0]["widgets"], "clock") != nullptr);
}

TEST_CASE("web_setup: malformed apply bodies are refused", "[web_setup]") {
    auto with = [](const char* key, json v) {
        json j = apply_body();
        if (v.is_discarded()) {
            j.erase(key);
        } else {
            j[key] = std::move(v);
        }
        return j.dump();
    };
    json bad_entry = apply_body();
    bad_entry["pages"][0]["widgets"][0]["col"] = "3";
    json no_enabled = apply_body();
    no_enabled["pages"][0]["widgets"][0].erase("enabled");
    json too_many = apply_body();
    for (int i = 0; i < 9; ++i) {
        too_many["pages"].push_back(page("p" + std::to_string(i), {}));
    }
    json crowded = apply_body();
    for (size_t i = 0; i <= kMaxWidgetsPerPage; ++i) {
        crowded["pages"][0]["widgets"].push_back(widget("fan:" + std::to_string(i), -1, -1, 2, 2));
    }
    json long_id = apply_body();
    long_id["pages"][0]["widgets"][0]["id"] = std::string(kMaxIdChars + 1, 'a');
    json odd_id = apply_body();
    odd_id["pages"][0]["widgets"][0]["id"] = "temp<script>";
    json far = apply_body();
    far["pages"][0]["widgets"][0]["col"] = 65;
    json below = apply_body();
    below["pages"][0]["widgets"][0]["rowspan"] = -2;
    json long_page = apply_body();
    long_page["pages"][0]["id"] = std::string(kMaxIdChars + 1, 'p');

    const std::vector<std::string> bodies = {
        "not json",
        "[]",
        with("grid", json::value_t::discarded),
        with("grid", "12x8"),
        with("grid", {{"cols", 0}, {"rows", 8}}),
        with("grid", {{"cols", 12}, {"rows", 65}}),
        with("grid", {{"cols", 12.5}, {"rows", 8}}),
        with("pages", json::array()),
        with("pages", "x"),
        with("pages", json::array({json{{"id", "main"}}})),
        with("main_page_index", 1),
        with("main_page_index", "0"),
        bad_entry.dump(),
        no_enabled.dump(),
        too_many.dump(),
        crowded.dump(),
        long_id.dump(),
        odd_id.dump(),
        far.dump(),
        below.dump(),
        long_page.dump(),
    };
    for (const auto& body : bodies) {
        INFO(body);
        std::string error;
        CHECK_FALSE(parse_apply_body(body, error).has_value());
        CHECK_FALSE(error.empty());
    }
}

TEST_CASE("web_setup: the placement diff lists moved, resized and dropped widgets once",
          "[web_setup]") {
    const json requested = json::array(
        {page("a", {widget("same", 0, 0, 2, 2), widget("moved", 2, 0, 2, 2),
                    widget("resized", 4, 0, 2, 2), widget("dropped", 6, 0, 2, 2),
                    widget("unplaced", -1, -1, 2, 2), widget("off", 8, 0, 2, 2, false)}),
         page("b", {widget("paged", 0, 0, 2, 2), widget("moved", 2, 0, 2, 2)})});
    const json result =
        json::array({page("a", {widget("same", 0, 0, 2, 2), widget("moved", 2, 2, 2, 2),
                                widget("resized", 4, 0, 2, 1), widget("dropped", -1, -1, 2, 2)}),
                     page("b", {}), page("c", {widget("paged", 0, 0, 2, 2)})});

    const PlacementDiff d = diff_placements(requested, result);
    CHECK(d.moved == std::vector<std::string>{"moved", "paged"});
    CHECK(d.resized == std::vector<std::string>{"resized"});
    CHECK(d.dropped == std::vector<std::string>{"dropped"});
}

TEST_CASE("web_setup: only plain page file names are served", "[web_setup]") {
    CHECK(std::string(static_content_type("index.html")).rfind("text/html", 0) == 0);
    CHECK(std::string(static_content_type("app.js")).rfind("text/javascript", 0) == 0);
    CHECK(std::string(static_content_type("style.css")).rfind("text/css", 0) == 0);
    CHECK(std::string(static_content_type("logo.svg")) == "image/svg+xml");
    for (const char* bad : {"", "..", "...js", "../index.html", "a/b.js", "a\\b.js", "x.exe", ".js",
                            "index.html.bak", "%2e%2e", "a b.css"}) {
        INFO(bad);
        CHECK(static_content_type(bad) == nullptr);
    }
}

// ---------------------------------------------------------------------------
// LayoutEndpoint on a real PanelWidgetConfig
// ---------------------------------------------------------------------------

namespace {

struct EndpointFixture {
    Config config;
    std::unique_ptr<PanelWidgetConfig> wc;
    bool busy = false;
    int rebuilds = 0;
    std::unique_ptr<LayoutEndpoint> endpoint;

    EndpointFixture() {
        ConfigTestAccess::data(config) = json::object();
        wc = std::make_unique<PanelWidgetConfig>("home", config);
        wc->load();
        wc->apply_pending_anchors(12, 8);
        REQUIRE(wc->stamped_grid() == std::pair<int, int>{12, 8});

        LayoutEndpoint::Env env;
        // Loaded on every access, as cached_panel_widget_config() hands it out.
        env.home_config = [this] {
            wc->load();
            return wc.get();
        };
        env.settings = [this] { return &config; };
        env.would_close_ui = [this] { return busy; };
        env.rebuild = [this] { ++rebuilds; };
        env.printing = [] { return true; };
        env.screen = [] { return ScreenGeometry{800, 480, 0, 0, 800, 480, 0}; };
        env.app_version = "9.9.9";
        endpoint = std::make_unique<LayoutEndpoint>(std::move(env));
    }

    json call(SetupRoute route, const std::string& body, int& status) {
        const SetupReply r = endpoint->handle(route, body);
        status = r.status;
        return r.body.empty() ? json() : json::parse(r.body, nullptr, false);
    }

    json layout() {
        int status = 0;
        json j = call(SetupRoute::GetLayout, "", status);
        REQUIRE(status == 200);
        return j;
    }

    const PanelWidgetEntry* entry(const std::string& id) {
        for (const auto& p : wc->pages()) {
            for (const auto& e : p.widgets) {
                if (e.id == id) {
                    return &e;
                }
            }
        }
        return nullptr;
    }
};

} // namespace

TEST_CASE("web_setup: apply installs the layout with its screen widgets and reports the result",
          "[web_setup][endpoint]") {
    EndpointFixture fx;
    CHECK(fx.layout()["can_revert"] == false);
    CHECK(fx.layout()["printing"] == true);

    int status = 0;
    json r = fx.call(SetupRoute::ApplyLayout, apply_body().dump(), status);
    REQUIRE(status == 200);
    CHECK(r["applied"] == true);
    CHECK(fx.rebuilds == 1);
    CHECK(r["moved"].empty());
    CHECK(r["resized"].empty());
    CHECK(r["dropped"].empty());

    const PanelWidgetEntry* clock = fx.entry("clock");
    REQUIRE(clock != nullptr);
    CHECK(clock->is_placed());
    CHECK(clock->col == 4);
    CHECK(fx.layout()["can_revert"] == true);
    CHECK(find_widget(r["layout"]["pages"][0]["widgets"], "clock") != nullptr);
}

TEST_CASE("web_setup: revert restores the replaced layout once", "[web_setup][endpoint]") {
    EndpointFixture fx;
    const json before = fx.layout()["layout"];

    int status = 0;
    fx.call(SetupRoute::RevertLayout, "", status);
    CHECK(status == 404);

    fx.call(SetupRoute::ApplyLayout, apply_body(6).dump(), status);
    REQUIRE(status == 200);
    REQUIRE(fx.layout()["layout"] != before);

    json r = fx.call(SetupRoute::RevertLayout, "", status);
    REQUIRE(status == 200);
    CHECK(r["layout"] == before);
    CHECK(fx.layout()["layout"] == before);
    CHECK(fx.layout()["can_revert"] == false);

    fx.call(SetupRoute::RevertLayout, "", status);
    CHECK(status == 404);
}

TEST_CASE("web_setup: apply keeps the device's widget config and stores only contract fields",
          "[web_setup][endpoint]") {
    EndpointFixture fx;
    fx.wc->set_widget_config("temperature", {{"mode", "device"}});
    json body = apply_body();
    body["pages"][0]["widgets"][0]["config"] = {{"mode", "browser"}};
    body["pages"][0]["widgets"][0]["evil"] = "payload";
    json unknown = widget("plugin_absent", 6, 0, 2, 2);
    unknown["blob"] = std::string(100, 'x');
    unknown["config"] = {{"k", 1}};
    body["pages"][0]["widgets"].push_back(unknown);
    body["pages"][0]["junk"] = 1;
    int status = 0;
    fx.call(SetupRoute::ApplyLayout, body.dump(), status);
    REQUIRE(status == 200);

    const PanelWidgetEntry* temp = fx.entry("temperature");
    REQUIRE(temp != nullptr);
    CHECK(temp->config == json{{"mode", "device"}});
    const std::string stored =
        fx.config.get<json>(fx.config.df() + "panel_widgets/home", json()).dump();
    CHECK(stored.find("evil") == std::string::npos);
    CHECK(stored.find("blob") == std::string::npos);
    CHECK(stored.find("browser") == std::string::npos);
    CHECK(stored.find("junk") == std::string::npos);
    CHECK(stored.find("plugin_absent") != std::string::npos);
}

TEST_CASE("web_setup: revert restores the stored home node byte for byte",
          "[web_setup][endpoint]") {
    EndpointFixture fx;
    // A parked grid is part of the node a revert must bring back.
    fx.wc->switch_to_grid(16, 10);
    fx.wc->switch_to_grid(12, 8);
    fx.wc->save();
    const std::string path = fx.config.df() + "panel_widgets/home";
    const std::string before = fx.config.get<json>(path, json()).dump();
    REQUIRE(before.find("parked_grids") != std::string::npos);

    int status = 0;
    fx.call(SetupRoute::ApplyLayout, apply_body(6).dump(), status);
    REQUIRE(status == 200);
    REQUIRE(fx.config.get<json>(path, json()).dump() != before);
    fx.call(SetupRoute::RevertLayout, "", status);
    REQUIRE(status == 200);
    CHECK(fx.config.get<json>(path, json()).dump() == before);
}

TEST_CASE("web_setup: apply is refused while the screen's editor is open",
          "[web_setup][endpoint]") {
    EndpointFixture fx;
    fx.wc->set_edit_session_open(true);
    int status = 0;
    json r = fx.call(SetupRoute::ApplyLayout, apply_body().dump(), status);
    CHECK(status == 409);
    CHECK(r["reason"] == "editing");
    CHECK(fx.rebuilds == 0);
    CHECK(fx.layout()["edit_session_open"] == true);
}

TEST_CASE("web_setup: a malformed or unplaceable apply is 400 and changes nothing",
          "[web_setup][endpoint]") {
    EndpointFixture fx;
    const json before = fx.layout()["layout"];
    int status = 0;
    fx.call(SetupRoute::ApplyLayout, "{", status);
    CHECK(status == 400);
    json unknown = apply_body();
    unknown["pages"] = json::array({page("main", {widget("no_such_widget", 0, 0, 2, 2)})});
    fx.call(SetupRoute::ApplyLayout, unknown.dump(), status);
    CHECK(status == 400);
    CHECK(fx.layout()["layout"] == before);
    CHECK(fx.layout()["can_revert"] == false);
    CHECK(fx.rebuilds == 0);
}

TEST_CASE("web_setup: an apply waits while a dialog is open, then runs", "[web_setup][endpoint]") {
    EndpointFixture fx;
    fx.busy = true;
    int status = 0;
    json r = fx.call(SetupRoute::ApplyLayout, apply_body(6).dump(), status);
    CHECK(status == 202);
    CHECK(r["pending"] == true);
    CHECK(fx.layout()["apply_pending"] == true);

    fx.endpoint->tick();
    CHECK(fx.rebuilds == 0);

    fx.busy = false;
    fx.endpoint->tick();
    CHECK(fx.rebuilds == 1);
    CHECK(fx.layout()["apply_pending"] == false);
    REQUIRE(fx.entry("clock") != nullptr);
    CHECK(fx.entry("clock")->col == 6);
}

TEST_CASE("web_setup: a held apply is dropped when the printer changes first",
          "[web_setup][endpoint]") {
    EndpointFixture fx;
    fx.busy = true;
    int status = 0;
    fx.call(SetupRoute::ApplyLayout, apply_body(6).dump(), status);
    REQUIRE(status == 202);
    ConfigTestAccess::active_printer_id(fx.config) = "another_printer";
    fx.busy = false;
    fx.endpoint->tick();
    CHECK(fx.rebuilds == 0);
    CHECK_FALSE(fx.endpoint->pending());
}

TEST_CASE("web_setup: a layout from another grid reports only what the port could not keep",
          "[web_setup][endpoint]") {
    EndpointFixture fx;
    json body = apply_body();
    body["grid"] = {{"cols", 16}, {"rows", 10}};
    body["pages"] = json::array(
        {page("main", {widget("temperature", 0, 0, 2, 2), widget("clock", 8, 2, 4, 2)})});
    int status = 0;
    json r = fx.call(SetupRoute::ApplyLayout, body.dump(), status);
    REQUIRE(status == 200);
    const PanelWidgetEntry* clock = fx.entry("clock");
    REQUIRE(clock != nullptr);
    REQUIRE(clock->is_placed());
    CHECK(r["moved"].empty());
    CHECK(r["resized"].empty());
    CHECK(r["dropped"].empty());
}

TEST_CASE("web_setup: a request given up before the UI thread starts it never runs",
          "[web_setup][handoff]") {
    RequestHandoff h;
    CHECK_FALSE(h.wait([] { return true; }, [] { return false; }, std::chrono::milliseconds(1))
                    .has_value());
    CHECK_FALSE(h.begin());
}

TEST_CASE("web_setup: a server stop ends the wait even after the UI thread started",
          "[web_setup][handoff][slow]") {
    RequestHandoff h;
    REQUIRE(h.begin());
    // Never finished in time: the stop is the only way out, as when the work itself
    // stops the server and joins the waiting thread.
    auto waited = std::async(std::launch::async, [&h] {
        return h.wait([] { return false; }, [] { return true; }, std::chrono::milliseconds(1));
    });
    const bool returned = waited.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
    h.finish({200, "late"}); // lands on the shared handoff; unblocks a wait that missed the stop
    CHECK(returned);
    CHECK_FALSE(waited.get().has_value());
}

TEST_CASE("web_setup: a request the UI thread has started is waited for past the deadline",
          "[web_setup][handoff][slow]") {
    RequestHandoff h;
    REQUIRE(h.begin());
    std::thread ui([&h] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        h.finish({200, "done"});
    });
    const auto reply =
        h.wait([] { return true; }, [] { return false; }, std::chrono::milliseconds(1));
    ui.join();
    REQUIRE(reply.has_value());
    CHECK(reply->status == 200);
    CHECK(reply->body == "done");
}

TEST_CASE("web_setup: a held apply is dropped when the editor opens first",
          "[web_setup][endpoint]") {
    EndpointFixture fx;
    fx.busy = true;
    int status = 0;
    fx.call(SetupRoute::ApplyLayout, apply_body(6).dump(), status);
    REQUIRE(status == 202);
    fx.wc->set_edit_session_open(true);
    fx.busy = false;
    fx.endpoint->tick();
    CHECK(fx.rebuilds == 0);
    CHECK(fx.layout()["apply_pending"] == false);
}

// ---------------------------------------------------------------------------
// Server routes
// ---------------------------------------------------------------------------

namespace {

struct SetupServerFixture {
    std::shared_ptr<ScreenFrameStore> store = std::make_shared<ScreenFrameStore>();
    std::shared_ptr<PairingStore> pairing;
    std::mutex mutex;
    std::vector<std::pair<SetupRoute, std::string>> calls;
    std::vector<std::string> tokens; ///< The pair token each call carried

    std::unique_ptr<ScreenHttpServer> server;
    std::string dir;

    explicit SetupServerFixture(bool lan_mode) {
        dir = (std::filesystem::temp_directory_path() /
               ("helix_web_setup_test_" + std::to_string(::getpid())))
                  .string();
        std::filesystem::create_directories(dir);
        std::ofstream(dir + "/index.html") << "<html>setup</html>";
        std::ofstream(dir + "/app.js") << "js";
        std::ofstream(dir + "/secret.txt") << "no";
        std::ofstream(dir + "/icons.ttf") << "ttf";
        pairing = std::make_shared<PairingStore>("123456", std::vector<std::string>{"tok"},
                                                 PairingStore::Persist{});
        ScreenServerHooks hooks;
        hooks.request_full_redraw = [] {};
        hooks.is_printing = [] { return false; };
        hooks.pairing = pairing;
        hooks.web_setup = [this](SetupRoute route, const std::string& body,
                                 const std::string& token, const std::string&) {
            std::lock_guard<std::mutex> lock(mutex);
            calls.emplace_back(route, body);
            tokens.push_back(token);
            return SetupReply{200, R"({"ok":true})"};
        };
        server = std::make_unique<ScreenHttpServer>(store, hooks);
        ScreenServerConfig cfg;
        cfg.bind_host = "127.0.0.1";
        cfg.port = 0;
        cfg.control_allowed = false; // Web Setup needs no remote control
        cfg.lan_mode = lan_mode;
        cfg.setup_dir = dir;
        REQUIRE(server->start(cfg));
    }

    ~SetupServerFixture() {
        server->stop();
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }

    helix::test::RawHttpReply post(const std::string& path, const std::string& token = "",
                                   const std::string& origin = "", bool header = true) {
        std::vector<std::pair<std::string, std::string>> h = {{"Content-Type", "application/json"}};
        if (header) {
            h.push_back({"X-Helix-Touch", "1"});
        }
        if (!token.empty()) {
            h.push_back({kPairHeaderName, token});
        }
        if (!origin.empty()) {
            h.push_back({"Origin", origin});
        }
        return raw_http(server->port(), "POST", path, h, "{}");
    }

    size_t call_count() {
        std::lock_guard<std::mutex> lock(mutex);
        return calls.size();
    }
};

} // namespace

TEST_CASE("web_setup http: the API needs a paired browser on the LAN",
          "[web_setup][http][remote_screen]") {
    SetupServerFixture fx(true);
    CHECK(raw_http(fx.server->port(), "GET", "/setup/api/layout").status == 401);
    CHECK(fx.post("/setup/api/layout").status == 401);
    CHECK(fx.post("/setup/api/layout/revert", "wrong").status == 401);
    CHECK(fx.call_count() == 0);

    auto get = raw_http(fx.server->port(), "GET", "/setup/api/layout", {{kPairHeaderName, "tok"}});
    CHECK(get.status == 200);
    CHECK(get.body == R"({"ok":true})");
    CHECK(get.has_header("cache-control: no-store"));
    REQUIRE(fx.call_count() == 1);
    CHECK(fx.calls[0].first == SetupRoute::GetLayout);
}

TEST_CASE("web_setup http: behind nginx the API still needs a paired browser",
          "[web_setup][http][remote_screen]") {
    SetupServerFixture fx(false);
    CHECK(raw_http(fx.server->port(), "GET", "/setup/api/layout").status == 401);
    CHECK(fx.post("/setup/api/layout").status == 401);
    CHECK(fx.call_count() == 0);
    CHECK(raw_http(fx.server->port(), "GET", "/setup/api/layout", {{kPairHeaderName, "tok"}})
              .status == 200);
}

namespace {

struct HeadersOnlyReply {
    std::string bytes;
    bool closed = false; ///< The server closed; false when 2 s passed with it still waiting.
};

/// Send @p head (request line and headers, no body) and read until the server closes
/// or 2 s pass.
HeadersOnlyReply send_headers_only(int port, const std::string& head) {
    const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(static_cast<uint16_t>(port));
    HeadersOnlyReply got;
    if (fd < 0 || ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        if (fd >= 0) {
            ::close(fd);
        }
        return got;
    }
    timeval tv{2, 0};
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    ::send(fd, head.data(), head.size(), 0);
    char buf[512];
    ssize_t n = 0;
    while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
        got.bytes.append(buf, static_cast<size_t>(n));
    }
    got.closed = n == 0;
    ::close(fd);
    return got;
}

} // namespace

TEST_CASE("web_setup: a request body is allowed only with a stated length under the cap",
          "[web_setup][remote_screen]") {
    const std::string cap = std::to_string(kMaxRequestBodyBytes);
    const std::string over = std::to_string(kMaxRequestBodyBytes + 1);
    CHECK(request_body_allowed(true, "2", ""));
    CHECK(request_body_allowed(true, cap, ""));
    CHECK(request_body_allowed(false, "", ""));
    CHECK(request_body_allowed(false, "2", ""));
    CHECK_FALSE(request_body_allowed(false, "100000000", "")); // a PUT, any route
    CHECK_FALSE(request_body_allowed(false, "", "chunked"));   // a chunked GET
    CHECK_FALSE(request_body_allowed(true, over, ""));
    CHECK_FALSE(request_body_allowed(true, "", ""));
    CHECK_FALSE(request_body_allowed(true, "2", "chunked"));
    CHECK_FALSE(request_body_allowed(true, "-1", ""));
    CHECK_FALSE(request_body_allowed(true, "99999999999999999999999", ""));
    CHECK_FALSE(request_body_allowed(true, "12abc", ""));
}

TEST_CASE("web_setup http: an oversized body is refused at its headers, body never sent",
          "[web_setup][http][remote_screen][slow]") {
    SetupServerFixture fx(true);
    const int port = fx.server->port();
    const std::string rest = " HTTP/1.1\r\nHost: 127.0.0.1:" + std::to_string(port) +
                             "\r\nContent-Type: application/json\r\nX-Helix-Touch: 1\r\n" +
                             std::string(kPairHeaderName) + ": tok\r\n";
    const std::string post = "POST /setup/api/layout" + rest;
    const std::string huge = "Content-Length: 100000000\r\n";
    // Any method: a PUT, on a route or not, would be buffered before its 405 or 404.
    for (const std::string& head :
         {post + huge, post + "Transfer-Encoding: chunked\r\n", post,
          "PUT /setup/api/layout" + rest + huge, "PUT /nowhere" + rest + huge}) {
        INFO(head);
        // Refused before any body: the server closes (or answers 413) without waiting
        // for 100 MB that never comes.
        const HeadersOnlyReply reply = send_headers_only(port, head + "\r\n");
        CHECK(reply.closed);
        CHECK((reply.bytes.empty() || reply.bytes.find(" 413 ") != std::string::npos));
    }
    CHECK(fx.call_count() == 0);
    // The server is still serving.
    CHECK(raw_http(port, "GET", "/setup/api/layout", {{kPairHeaderName, "tok"}}).status == 200);
}

TEST_CASE("web_setup http: state changes pass touch's cross-site rules, without control",
          "[web_setup][http][remote_screen]") {
    SetupServerFixture fx(true);
    CHECK(fx.post("/setup/api/layout", "tok", "http://evil.example").status == 403);
    CHECK(fx.post("/setup/api/layout", "tok", "", false).status == 403);
    CHECK(fx.call_count() == 0);

    CHECK(fx.post("/setup/api/layout", "tok").status == 200);
    CHECK(fx.post("/setup/api/layout/revert", "tok").status == 200);
    REQUIRE(fx.call_count() == 2);
    CHECK(fx.calls[0].first == SetupRoute::ApplyLayout);
    CHECK(fx.calls[0].second == "{}");
    CHECK(fx.calls[1].first == SetupRoute::RevertLayout);
}

TEST_CASE("web_setup http: the page and its files are served, nothing outside them",
          "[web_setup][http][remote_screen]") {
    SetupServerFixture fx(false);
    const int port = fx.server->port();

    auto index = raw_http(port, "GET", "/setup/");
    CHECK(index.status == 200);
    CHECK(index.body == "<html>setup</html>");
    CHECK(index.has_header("content-type: text/html"));
    CHECK(raw_http(port, "GET", "/setup/app.js").body == "js");

    auto font = raw_http(port, "GET", "/setup/fonts/icons.ttf");
    CHECK(font.status == 200);
    CHECK(font.body == "ttf");
    CHECK(font.has_header("content-type: font/ttf"));

    auto bare = raw_http(port, "GET", "/setup");
    CHECK(bare.status == 302);
    CHECK(bare.has_header("location: setup/"));

    for (const char* path :
         {"/setup/secret.txt", "/setup/icons.ttf", "/setup/fonts/mdi.ttf", "/setup/..",
          "/setup/../setup/index.html", "/setup/..%2fsecret.txt", "/setup/missing.js"}) {
        INFO(path);
        auto r = raw_http(port, "GET", path);
        // libhv itself answers 400 to a path that climbs out of the root.
        CHECK((r.status == 404 || r.status == 400));
        CHECK(r.body.find("setup</html>") == std::string::npos);
    }
}

TEST_CASE("web_setup http: the PIN unlock is a paired, same-site POST that carries its token",
          "[web_setup][http][remote_screen][web_pin]") {
    SetupServerFixture fx(false);
    CHECK(fx.post("/setup/api/unlock").status == 401);
    CHECK(fx.post("/setup/api/unlock", "tok", "", false).status == 403);
    CHECK(fx.call_count() == 0);
    CHECK(fx.post("/setup/api/unlock", "tok").status == 200);
    std::lock_guard<std::mutex> lock(fx.mutex);
    REQUIRE(fx.calls.size() == 1);
    CHECK(fx.calls[0].first == SetupRoute::Unlock);
    CHECK(fx.tokens[0] == "tok");
}
