// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
//
// Bind and auth policy for the remote-control HTTP transport.
//
// The endpoint exposes the full ctl command set and carries no authentication
// of its own, so a listener reachable from off-box may only come up when a
// token is configured to gate it. Both rules are pure functions so the policy
// is exercised without opening a socket.

#include "remote_control_server.h"

#include "../catch_amalgamated.hpp"

using helix::decide_http_bind;
using helix::http_token_matches;
using helix::HttpBindDecision;

namespace {
// 32 hex chars - the shape `openssl rand -hex 16` produces.
constexpr const char* kStrong = "9f2c41ab7e0d6835c1a4be97f30d5e62";
} // namespace

// --- bind policy --------------------------------------------------------

TEST_CASE("http bind: the host and token decide whether a listener may come up",
          "[remote][ctl][http]") {
    using D = HttpBindDecision;
    struct Row {
        const char* host;
        const char* token;
        D verdict;
    };
    const Row rows[] = {
        // The whole 127/8 is loopback, not just .0.0.1.
        {"127.0.0.1", "", D::Allow},
        {"127.255.255.254", "", D::Allow},
        {"127.0.0.1", "hunter2", D::Allow},
        {"0.0.0.0", "", D::TokenRequired},
        {"192.168.1.50", "", D::TokenRequired},
        {"192.168.1.50", kStrong, D::Allow},
        {"0.0.0.0", "hunter2", D::TokenTooWeak},
        // 16 bytes is the floor.
        {"0.0.0.0", "0123456789abcde", D::TokenTooWeak},
        {"0.0.0.0", "0123456789abcdef", D::Allow},
        // create_listener() feeds the host to inet_pton, which resolves nothing.
        {"localhost", "", D::InvalidHost},
        {"", "", D::InvalidHost},
        {"999.1.1.1", "", D::InvalidHost},
        {"::1", kStrong, D::InvalidHost},
    };
    for (const auto& r : rows) {
        CAPTURE(r.host, r.token);
        CHECK(decide_http_bind(r.host, r.token) == r.verdict);
    }
}

// --- request auth -------------------------------------------------------

TEST_CASE("http auth: the configured bearer token is accepted", "[remote][ctl][http]") {
    REQUIRE(http_token_matches(kStrong, std::string("Bearer ") + kStrong));
    // RFC 7235 auth schemes are case-insensitive.
    REQUIRE(http_token_matches(kStrong, std::string("bearer ") + kStrong));
    REQUIRE(http_token_matches(kStrong, std::string("BEARER ") + kStrong));
}

TEST_CASE("http auth: anything else is rejected", "[remote][ctl][http]") {
    REQUIRE_FALSE(http_token_matches(kStrong, ""));
    REQUIRE_FALSE(http_token_matches(kStrong, "Bearer wrong"));
    // A correct token with no scheme is still not a bearer credential.
    REQUIRE_FALSE(http_token_matches(kStrong, kStrong));
    REQUIRE_FALSE(http_token_matches(kStrong, std::string("Basic ") + kStrong));
    // A prefix of the token must not pass.
    REQUIRE_FALSE(http_token_matches(kStrong, "Bearer 9f2c41ab"));
}

TEST_CASE("http auth: an unconfigured token fails closed", "[remote][ctl][http]") {
    // serve_client() skips the check when no token is set; if it ever stops
    // skipping, an empty expectation must not match an empty header.
    REQUIRE_FALSE(http_token_matches("", ""));
    REQUIRE_FALSE(http_token_matches("", "Bearer "));
}
