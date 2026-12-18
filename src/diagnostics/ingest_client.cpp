// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/ingest_client.h"

#include "helix_version.h"
#include "platform_build.h"

#ifdef HELIX_SANDBOXED_APP_BUILD
#include "system/platform_https.h"

#include <vector>
#else
#include "system/tls_trust.h"
#endif

namespace helix::ingest {

bool transport_available() {
#ifdef HELIX_SANDBOXED_APP_BUILD
    return true;
#else
    return !helix::tls::find_ca_store().empty();
#endif
}

std::pair<int, std::string> post(const std::string& url, const std::string& body, int timeout_sec,
                                 const std::string& content_encoding) {
#ifdef HELIX_SANDBOXED_APP_BUILD
    const std::vector<unsigned char> bytes(body.begin(), body.end());
    return helix::platform_https::https_post_binary(
        url, bytes, "application/json", content_encoding, HELIX_USER_AGENT, kApiKey, timeout_sec);
#else
    auto req = std::make_shared<HttpRequest>();
    req->method = HTTP_POST;
    req->url = url;
    req->timeout = timeout_sec;
    req->headers["Content-Type"] = "application/json";
    if (!content_encoding.empty()) {
        req->headers["Content-Encoding"] = content_encoding;
    }
    req->headers["User-Agent"] = HELIX_USER_AGENT;
    req->headers["X-API-Key"] = kApiKey;
    req->body = body;

    auto resp = helix::tls::trusted_request(req);
    if (!resp) {
        return {0, ""};
    }
    return {static_cast<int>(resp->status_code), resp->body};
#endif
}

} // namespace helix::ingest
