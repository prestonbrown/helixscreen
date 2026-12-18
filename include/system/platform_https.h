// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "platform_build.h"

#ifdef HELIX_SANDBOXED_APP_BUILD

#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace helix::platform_https {

/// HTTPS through the operating system's own stack: Java's HttpURLConnection on
/// Android, NSURLSession on iOS. The app builds compile libhv without SSL, so
/// update checks, telemetry and https camera snapshots go through here instead.

/// The status https_get() returns for a body, declared or received, over its max_bytes.
constexpr int kBodyTooLarge = -1;

/// Returns {status_code, body_or_error}. status_code == 0 means the
/// request never reached the server (network, DNS, JNI, or TLS failure), and
/// kBodyTooLarge that its body was over @p max_bytes; the second element then
/// carries a short error message instead of a body.
std::pair<int, std::string> https_get(const std::string& url, const std::string& user_agent,
                                      const std::string& accept, int timeout_sec, size_t max_bytes);

/// HTTP(S) POST with a raw binary body through the platform stack.
/// Used by the telemetry and debug-bundle uploads, which send gzip-compressed
/// bytes that no text string can carry. Returns {status_code, body_or_error}
/// with the same contract as https_get.
std::pair<int, std::string>
https_post_binary(const std::string& url, const std::vector<unsigned char>& body,
                  const std::string& content_type, const std::string& content_encoding,
                  const std::string& user_agent, const std::string& api_key, int timeout_sec);

/// HTTP(S) GET of a binary body (a camera snapshot) through the platform stack.
/// @p timeout_sec bounds the whole request, connect and TLS handshake included, so it blocks no
/// longer than that. Fills @p body and returns true only for a 2xx answer of at most @p max_bytes;
/// any other status, a larger body, the deadline or a transport failure returns false.
bool https_get_bytes(const std::string& url, const std::string& user_agent, int timeout_sec,
                     size_t max_bytes, std::string& body);

} // namespace helix::platform_https

#endif // HELIX_SANDBOXED_APP_BUILD
