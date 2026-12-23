// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file test_lan_client_authorization.cpp
 * @brief Tests for firmware-brokered LAN client authorization.
 *
 * Some firmwares ask the printer's own touchscreen to approve a slicer or
 * phone app before letting it in. helix::lan_auth owns which firmwares those
 * are, what they name the notification, and what the answer looks like; the
 * router asks those questions and never names a vendor. These tests exercise
 * the capability API and are the guard on that boundary.
 *
 * They also pin the two shapes that are quietly dangerous to get wrong: a
 * request with no client id must be dropped rather than answered (Moonraker
 * stringifies whatever it receives, so a null would authorize a client
 * literally named "None"), and the request id has to survive arriving as a
 * JSON number, which is how the stock screen sends it back.
 */

#include "../lvgl_test_fixture.h"
#include "lan_client_auth_router.h"
#include "lan_client_authorization.h"

#include <string>
#include <unordered_map>

#include "../catch_amalgamated.hpp"
#include "hv/json.hpp"

using helix::lan_auth::PendingRequest;
using nlohmann::json;

namespace {

constexpr const char* kSnapmakerNotify = "notify_client_access";

/// A notification frame as Moonraker puts it on the wire: the component's
/// event payload wrapped in the params array.
json frame(const json& payload) {
    return json{
        {"jsonrpc", "2.0"}, {"method", kSnapmakerNotify}, {"params", json::array({payload})}};
}

} // namespace

// Parsing

TEST_CASE("lan auth: a request parses into what an answer needs", "[lanauth]") {
    struct Row {
        const char* payload;
        const char* client_id;
        const char* app_id;
        const char* request_id;
        const char* requester;
    };
    // Nothing but the client id prefix says who is asking, and the prompt asks the user to
    // trust it: an unrecognized one is left unnamed, not guessed.
    const Row rows[] = {
        {R"({"id":"0","clientid":"orca-abc","app_id":"orca-1787643423061664"})", "orca-abc",
         "orca-1787643423061664", "0", "Snapmaker Orca"},
        // The stock screen sends the id back unquoted, so a number is legal.
        {R"({"id":7,"clientid":"app-eb2b366a","app_id":"a"})", "app-eb2b366a", "a", "7",
         "Snapmaker App"},
        // Only the client id is load-bearing: the rest missing still gets an answer.
        {R"({"clientid":"weird-1"})", "weird-1", "", "", ""},
    };
    for (const Row& row : rows) {
        CAPTURE(row.payload);
        auto req = helix::lan_auth::parse_request(kSnapmakerNotify,
                                                  frame(json::parse(row.payload, nullptr, false)));
        REQUIRE(req);
        CHECK(req->provider == "Snapmaker");
        CHECK(req->client_id == row.client_id);
        CHECK(req->app_id == row.app_id);
        CHECK(req->request_id == row.request_id);
        CHECK(req->requester == row.requester);
    }
}

TEST_CASE("lan auth: what cannot be answered is dropped", "[lanauth]") {
    struct Row {
        const char* method;
        const char* message;
    };
    // Moonraker's get_str is str(val), so answering a null clientid would authorize a client
    // literally named "None".
    const Row rows[] = {
        {"notify_status_update", R"({"params":[{"clientid":"orca-abc"}]})"},
        {kSnapmakerNotify, R"({"params":[{"id":"0"}]})"},
        {kSnapmakerNotify, R"({"params":[{"clientid":null}]})"},
        {kSnapmakerNotify, R"({"params":[{"clientid":""}]})"},
        {kSnapmakerNotify, R"({})"},
        {kSnapmakerNotify, R"({"params":[]})"},
        {kSnapmakerNotify, R"({"params":"not-an-array"})"},
        {kSnapmakerNotify, R"({"params":["not-an-object"]})"},
        {kSnapmakerNotify, R"("not-an-object")"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.method, row.message);
        CHECK_FALSE(
            helix::lan_auth::parse_request(row.method, json::parse(row.message, nullptr, false)));
    }
}

// Building the answer

TEST_CASE("lan auth: the answer mirrors the stock screen's own request", "[lanauth]") {
    struct Row {
        const char* payload;
        bool approve;
        const char* params;
    };
    // userid/username belong to the cloud-account path and are never sent. An unknown id is
    // omitted: the component runs it through int(), which fails the approval on "".
    const Row rows[] = {
        {R"({"id":"0","clientid":"orca-abc","app_id":"a1"})", true,
         R"({"id":"0","clientid":"orca-abc","app_id":"a1","approve":1})"},
        // A denial goes on the wire too: silence leaves the client waiting 70 seconds.
        {R"({"id":"0","clientid":"orca-abc","app_id":"a1"})", false,
         R"({"id":"0","clientid":"orca-abc","app_id":"a1","approve":0})"},
        {R"({"clientid":"orca-abc"})", true, R"({"clientid":"orca-abc","app_id":"","approve":1})"},
    };
    for (const Row& row : rows) {
        CAPTURE(row.payload, row.approve);
        auto req = helix::lan_auth::parse_request(kSnapmakerNotify,
                                                  frame(json::parse(row.payload, nullptr, false)));
        REQUIRE(req);
        auto decision = helix::lan_auth::build_decision(*req, row.approve);
        REQUIRE(decision);
        CHECK(decision->method == "server.client_manager.approve");
        CHECK(decision->params == json::parse(row.params, nullptr, false));
    }

    PendingRequest orphan; // names no provider, so cannot be answered
    orphan.client_id = "orca-abc";
    CHECK_FALSE(helix::lan_auth::build_decision(orphan, true));
}

// Prompt wording

TEST_CASE_METHOD(LVGLTestFixture, "lan auth: an unnamed client gets a truthful prompt",
                 "[lanauth]") {
    // The user is being asked to trust this thing — the fallback must not
    // invent a product name, and must not render an empty placeholder.
    PendingRequest req;
    req.client_id = "weird-1";

    std::string message = helix::LanClientAuthRouter::describe_request(req);

    CHECK_FALSE(message.empty());
    CHECK(message.find("Snapmaker") == std::string::npos);
}

// Reading the firmware's answer

TEST_CASE("lan auth: only the firmware's own success counts as paired", "[lanauth]") {
    // The RPC completing means the component received the decision, not that
    // it acted on it — it answers {"state": "error"} for one it rejected, and
    // reporting that as a paired device is how a silent pairing failure looks
    // like a success on screen.
    using helix::LanClientAuthRouter;

    CHECK(LanClientAuthRouter::decision_succeeded(json{{"result", {{"state", "success"}}}}));

    CHECK_FALSE(LanClientAuthRouter::decision_succeeded(json{{"result", {{"state", "error"}}}}));
    // A reply that says nothing about the outcome is not a success.
    CHECK_FALSE(LanClientAuthRouter::decision_succeeded(json{{"result", json::object()}}));
    CHECK_FALSE(LanClientAuthRouter::decision_succeeded(json::object()));
    CHECK_FALSE(LanClientAuthRouter::decision_succeeded(json{{"result", "not-an-object"}}));
    // Non-string state must not be coerced into one.
    CHECK_FALSE(LanClientAuthRouter::decision_succeeded(json{{"result", {{"state", 1}}}}));
}

// Denial suppression (prestonbrown/helixscreen#1376)

TEST_CASE("lan auth: a denial suppresses that client alone, for one window", "[lanauth][1376]") {
    using helix::lan_auth::suppressed_by_denial;
    using std::chrono::seconds;
    const auto t0 = std::chrono::steady_clock::time_point{seconds{1000}};
    const std::unordered_map<std::string, std::chrono::steady_clock::time_point> denied = {
        {"orca-1", t0}, {"app-2", t0 + seconds{20}}};

    struct Row {
        const char* client;
        seconds after;
        bool suppressed;
    };
    const Row rows[] = {
        {"orca-1", seconds{30}, true}, // a later denial of another client leaves it held
        {"app-2", seconds{30}, true},
        {"orca-1", seconds{59}, true},
        // Exclusive, so a mistaken Deny costs one minute and not a restart.
        {"orca-1", seconds{60}, false},
        {"orca-1", seconds{3600}, false},
        {"app-3", seconds{10}, false},
    };
    for (const Row& row : rows) {
        CAPTURE(row.client, row.after.count());
        CHECK(suppressed_by_denial(row.client, denied, t0 + row.after) == row.suppressed);
    }
    CHECK(helix::lan_auth::denial_suppression_window == seconds{60});
    CHECK_FALSE(suppressed_by_denial("orca-1", {}, t0));
}
