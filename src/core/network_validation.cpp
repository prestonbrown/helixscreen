// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "utils/network_validation.h"

#include "core/text_io.h"
#include "translation_loader.h"

#include <algorithm>
#include <cctype>
#include <cerrno>

bool is_valid_ip_or_hostname(const std::string& host_raw) {
    std::string host(helix::text_io::trim(host_raw));

    if (host.empty()) {
        return false;
    }

    // RFC 1035: Total hostname max 253 characters
    if (host.length() > 253) {
        return false;
    }

    // Determine if this looks like an IP address pattern (digits, dots, and possibly
    // invalid chars like '-' that would make it an invalid IP)
    bool has_letter = false;
    bool has_underscore = false;
    int dot_count = 0;
    for (char c : host) {
        if (std::isalpha(static_cast<unsigned char>(c))) {
            has_letter = true;
        } else if (c == '_') {
            has_underscore = true;
        } else if (c == '.') {
            dot_count++;
        }
    }

    // If it has no letters and no underscores, treat it as an IP address attempt
    // This prevents "192.168.-1.1" from being treated as a hostname
    bool is_ip_attempt = !has_letter && !has_underscore;

    if (is_ip_attempt) {
        if (dot_count != 3) {
            return false;
        }

        if (host[0] == '.' || host.back() == '.') {
            return false;
        }

        size_t segment_start = 0;
        int octet_count = 0;
        for (size_t i = 0; i <= host.length(); i++) {
            if (i == host.length() || host[i] == '.') {
                std::string segment = host.substr(segment_start, i - segment_start);

                // Empty segment (e.g., "192..1.1")
                if (segment.empty()) {
                    return false;
                }

                for (char c : segment) {
                    if (!std::isdigit(static_cast<unsigned char>(c))) {
                        return false;
                    }
                }

                if (segment.length() > 3) {
                    return false;
                }

                const auto num = helix::text_io::parse_leading<int>(segment);
                if (!num || *num < 0 || *num > 255) {
                    return false;
                }

                octet_count++;
                segment_start = i + 1;
            }
        }

        return octet_count == 4;
    }

    // RFC 1035: Must start with alphanumeric
    if (!std::isalnum(static_cast<unsigned char>(host[0]))) {
        return false;
    }

    if (host.back() == '-' || host.back() == '.') {
        return false;
    }

    // Validate each label (segment between dots)
    size_t label_start = 0;
    for (size_t i = 0; i <= host.length(); i++) {
        if (i == host.length() || host[i] == '.') {
            size_t label_len = i - label_start;

            // RFC 1035: Each label max 63 characters, min 1 character
            if (label_len > 63 || label_len == 0) {
                return false;
            }

            if (host[label_start] == '-') {
                return false;
            }

            if (i > 0 && host[i - 1] == '-') {
                return false;
            }

            label_start = i + 1;
        } else {
            char c = host[i];
            // Alphanumeric, hyphen, and underscore allowed
            // (underscores not RFC-compliant but common in internal networks)
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '-' && c != '_') {
                return false;
            }
        }
    }

    return true;
}

std::string sanitize_port(const char* str) {
    std::string result;
    if (str) {
        for (const char* p = str; *p; ++p) {
            if (std::isdigit(static_cast<unsigned char>(*p))) {
                result += *p;
            }
        }
    }
    return result;
}

std::string sanitize_port(const std::string& str) {
    return sanitize_port(str.c_str());
}

bool is_valid_port(const std::string& port_str_raw) {
    std::string port_str(helix::text_io::trim(port_str_raw));

    if (port_str.empty()) {
        return false;
    }

    for (char c : port_str) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            return false;
        }
    }

    // Reject leading zeros (could be confused with octal notation)
    // Exception: "0" alone is handled by range check below
    if (port_str.length() > 1 && port_str[0] == '0') {
        return false;
    }

    const auto port = helix::text_io::parse_leading<int>(port_str);
    return port && *port > 0 && *port <= 65535;
}

namespace helix {

std::string resolve_moonraker_host_default(const std::string& stored_host, bool is_app) {
    if (!helix::text_io::trim(stored_host).empty()) {
        return stored_host;
    }
    return is_app ? std::string() : std::string("127.0.0.1");
}

bool connect_failure_reads_socket_error(int io_error) {
    return io_error == ENOTCONN || io_error == EINVAL;
}

ConnectFailureKind classify_connect_failure(int io_error, int socket_error) {
    const int cause = (connect_failure_reads_socket_error(io_error) && socket_error != 0)
                          ? socket_error
                          : io_error;
    switch (cause) {
    case ECONNREFUSED:
        return ConnectFailureKind::Refused;
    case ETIMEDOUT:
    case EHOSTUNREACH:
    case ENETUNREACH:
#ifdef EHOSTDOWN
    case EHOSTDOWN:
#endif
        return ConnectFailureKind::Timeout;
    default:
        return ConnectFailureKind::Unknown;
    }
}

const char* connect_failure_hint(ConnectFailureKind kind, bool is_app, bool local_network_denied) {
    if (local_network_denied && kind != ConnectFailureKind::Refused) {
        return TR_NOOP("Local network access is off: allow HelixScreen's Nearby devices "
                       "permission in Android settings.");
    }
    switch (kind) {
    case ConnectFailureKind::Timeout:
        return is_app ? TR_NOOP("No answer: check the IP address and that this device is on "
                                "the printer's Wi-Fi, not mobile data.")
                      : TR_NOOP("No answer: check the IP address and that this device is on "
                                "the printer's network.");
    case ConnectFailureKind::Refused:
        return TR_NOOP("The printer refused that port: check the port (Moonraker is usually "
                       "7125).");
    case ConnectFailureKind::Unknown:
        break;
    }
    return TR_NOOP("Connection failed. Check IP/port and try again.");
}

std::vector<int> moonraker_ports_to_try(const std::string& port_text, PortOrigin origin) {
    const std::string trimmed(helix::text_io::trim(port_text));
    if (trimmed.empty()) {
        return {kDefaultMoonrakerPort, kFallbackMoonrakerPort};
    }
    if (!is_valid_port(trimmed)) {
        return {};
    }
    const int port = *helix::text_io::parse_leading<int>(trimmed);
    if (port == kDefaultMoonrakerPort && origin == PortOrigin::FilledIn) {
        return {kDefaultMoonrakerPort, kFallbackMoonrakerPort};
    }
    return {port};
}

} // namespace helix
