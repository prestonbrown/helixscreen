// SPDX-License-Identifier: GPL-3.0-or-later

/**
 * @file system/text_sanitizer.h
 * @brief Removes personal data and credentials from text that leaves the device.
 */

#pragma once

#include <string>

namespace helix {

/// Sanitize a string value for PII patterns (emails, credentials, webhooks, tokens, MACs).
/// @p free_text marks prose a person typed, where a credential's name is usually just a word.
std::string sanitize_value(const std::string& value, bool free_text = false);

/**
 * @brief Run sanitize_value() over each line of a multi-line body.
 *
 * Applied to every text section of a debug bundle. Line-at-a-time so
 * sanitize_value()'s 4 KB ReDoS guard does not redact a whole log as one
 * oversized value.
 *
 * Catches MACs, tokens, credentials and emails. It cannot catch an SSID -
 * that is an arbitrary user-chosen string with no pattern - so SSIDs are
 * kept out of the logs at the call site instead (include/core/log_redact.h).
 */
std::string sanitize_text_block(const std::string& body);

/**
 * @brief sanitize_text_block() for text anyone can read, such as a public issue.
 *
 * Also removes login names in home paths (stock image accounts stay), private
 * IP addresses, host names and network names.
 */
std::string sanitize_public_text(const std::string& body);

} // namespace helix
