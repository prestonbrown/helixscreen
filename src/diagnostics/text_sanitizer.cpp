// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/text_sanitizer.h"

#include "core/log_redact.h"
#include "helix_regex.h"
#include "system/public_scrub_rules.h"

#include <spdlog/spdlog.h>

#include <cctype>
#include <vector>

namespace helix {

// Credential key names and Authorization schemes, as pattern fragments. The crash
// worker applies the same rules to older versions' bundles and must keep pace:
// server/crash-worker/src/bundle-scrub.ts.
#define HELIX_CREDENTIAL_NAMES                                                                     \
    "password|passwd|pwd|passphrase|psk|secret|api[_-]?key|pin_hash|userpass|lancode|"             \
    "printerserialnumber|(?:flash|polar)cloud(?:account|regcode|pincode|serialno)"
#define HELIX_AUTH_SCHEMES "(?:bearer|basic|digest|token|apikey|oauth|negotiate)"

namespace {

/// One array of public_scrub_rules.h, compiled.
class RuleSet {
  public:
    template <size_t N> explicit RuleSet(const scrub_rules::Rule (&rules)[N]) {
        for (const auto& rule : rules) {
            Compiled& c = rules_.emplace_back();
            c.re =
                helix::Regex(rule.pattern, rule.icase ? helix::Regex::ICase : helix::Regex::None);
            c.to = rule.to;
            std::string_view left = rule.triggers;
            while (!left.empty()) {
                const size_t nl = left.find('\n');
                c.triggers.push_back(left.substr(0, nl));
                left = nl == std::string_view::npos ? std::string_view{} : left.substr(nl + 1);
            }
        }
    }

    /// Rewrite @p line. False when a pattern gave up, so the line is unchecked.
    bool apply(std::string& line) const {
        std::string lower = line;
        for (char& c : lower)
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        bool checked = true;
        for (const Compiled& rule : rules_) {
            bool wanted = rule.triggers.empty();
            for (std::string_view trigger : rule.triggers)
                wanted = wanted || lower.find(trigger) != std::string::npos;
            if (!wanted)
                continue;
            bool aborted = false;
            line = helix::regex_replace(line, rule.re, rule.to, &aborted);
            checked = checked && !aborted;
        }
        return checked;
    }

  private:
    struct Compiled {
        std::vector<std::string_view> triggers;
        helix::Regex re;
        std::string_view to;
    };
    std::vector<Compiled> rules_;
};

/// Everything sanitize_value() removes except IP addresses, which the two
/// audiences treat differently.
std::string scrub_secrets(const std::string& value, bool free_text) {
    if (value.empty())
        return value;

    // Skip regex on very long strings to prevent ReDoS / performance issues
    if (value.size() > 4096) {
        return "[REDACTED_LONG_VALUE]";
    }

    // Check webhook URLs first (full replacement)
    for (const char* host : scrub_rules::kWebhookHosts) {
        if (value.find(host) != std::string::npos)
            return "[REDACTED_WEBHOOK]";
    }

    try {
        std::string result = value;
        // A pattern that gives up (the matcher's step limit) has not looked at
        // the rest of the line, so the line is withheld rather than shipped.
        bool gave_up = false;
        auto redact = [&](const helix::Regex& re, std::string_view fmt) {
            bool aborted = false;
            result = helix::regex_replace(result, re, fmt, &aborted);
            gave_up = gave_up || aborted;
        };

        static const RuleSet first_rules(scrub_rules::kFirstRules);
        gave_up = !first_rules.apply(result);

        // A password-hash record is its salt and derived key, enough for an
        // offline guess at what it hashes: `<kdf>$<iterations>$<salt>$<key>`
        // (the lock PIN's pbkdf2-sha512 record) and the crypt(3) family
        // (`$6$...`, `$2b$12$...`, `$argon2id$v=19$...`).
        static const helix::Regex kdf_record_re(
            R"(\b[a-z0-9][a-z0-9-]*\$\d+\$[0-9a-f]+\$[0-9a-f]+\b)", helix::Regex::ICase);
        redact(kdf_record_re, "[REDACTED_HASH]");
        static const helix::Regex crypt_record_re(R"(\$[a-z0-9-]{1,32}\$[^\s"'<>]{4,})",
                                                  helix::Regex::ICase);
        redact(crypt_record_re, "[REDACTED_HASH]");

        // Redact URL credentials: ://user:pass@ -> ://[REDACTED_CREDENTIALS]@
        // The password runs to the last @ before the path: it may hold one itself.
        static const helix::Regex cred_url_re(R"(://[^/:\s]*:[^/\s]+@)");
        redact(cred_url_re, "://[REDACTED_CREDENTIALS]@");

        // A notification URL (Apprise: tgram://, discord://, pover://,
        // mailto://...) carries its bot token, webhook key or login in the
        // part after "://". Web, websocket, local socket and file URLs keep a
        // host or path worth reading, and so does our LVGL drive (A://.cache/x.bin); any
        // other scheme keeps just its name, x:// (four Twitter keys) included.
        static const helix::Regex service_url_re(
            R"(\b(?!(?:https?|wss?|unix|file|a)://)([A-Za-z][A-Za-z0-9+.-]*)://[^\s"'<>]+)",
            helix::Regex::ICase);
        redact(service_url_re, "$1://[REDACTED]");

        // A webhook's id is its secret and sits in the path after /webhook/
        // (Home Assistant) or /webhooks/, on whatever host serves it.
        static const helix::Regex webhook_path_re(R"((/webhooks?/)[^\s?#"'<>]+)",
                                                  helix::Regex::ICase);
        redact(webhook_path_re, "$1[REDACTED]");

        // A query parameter's value ends at the next & or whitespace.
        static const helix::Regex query_re(
            R"(([?&](?:[\w-]*[_-])?(?:)" HELIX_CREDENTIAL_NAMES
            R"(|tokens?|auth(?:orization)?)=)(?!\[REDACTED)[^&\s#"']*)",
            helix::Regex::ICase);
        redact(query_re, "$1[REDACTED]");

        if (free_text) {
            // Prose names credentials without giving them ("the wifi password:
            // does not work"), so only one word mixing letters and digits goes.
            static const helix::Regex note_re(R"(((?:\b|[_.-])(?:)" HELIX_CREDENTIAL_NAMES
                                              R"(|tokens?|auth(?:orization)?))"
                                              R"(["']?\s*[:=]\s*(?:)" HELIX_AUTH_SCHEMES R"(\s+)?))"
                                              R"((?=\S*[A-Za-z])(?=\S*\d)[^\s\[]\S{5,})",
                                              helix::Regex::ICase);
            redact(note_re, "$1[REDACTED]");
            // These two are often digits only, and neither is a word of prose.
            static const helix::Regex note_digits_re(
                R"(((?:\b|[_.-])(?:lancode|pin_hash)["']?\s*[:=]\s*)["']?\d{4,}\S*)",
                helix::Regex::ICase);
            redact(note_digits_re, "$1[REDACTED]");
        } else {
            // An Authorization value is a scheme name and its credential, in
            // whatever shape the scheme takes (Digest is a k=v list): the scheme
            // stays, everything after it goes. A first word that is no scheme is
            // part of the credential, which key_value_re takes whole.
            static const helix::Regex auth_scheme_re(
                R"(((?:\b|[_.-])auth(?:orization)?["']?\s*[:=]\s*)" HELIX_AUTH_SCHEMES
                R"(\s+)(?!\[REDACTED)\S.*)",
                helix::Regex::ICase);
            redact(auth_scheme_re, "$1[REDACTED]");

            // Redact the value of a credential-named key, keeping the key so the
            // line still reads: Moonraker writes its config back to its log as
            // `key = value`, Python dicts print `'api_key': '...'`, wpa_supplicant
            // writes `psk="..."`. A quoted value ends at its closing quote when a
            // separator, another key or the end of the line follows. Any other runs
            // to the end of the line: a password may hold `&`, spaces or `word:`, so
            // nothing in the line proves it is over. Not a credential: a lone switch
            // word (`enable_api_key = True`) and a short count (`tokens: 12`, `token = 3`).
            static const helix::Regex key_value_re(
                R"(((?:\b|[_.-])(?:)" HELIX_CREDENTIAL_NAMES
                R"(|(?:token(?!["']?\s*[:=]\s*\d(?:$|[\s,;}\])]))|)"
                R"(tokens(?!["']?\s*[:=]\s*\d{1,6}(?:$|[\s,;}\])]))))"
                R"(|auth(?:orization)?(?!["']?\s*[:=]\s*)" HELIX_AUTH_SCHEMES R"(\s+\[REDACTED)))"
                R"(["']?\s*[:=]\s*)(?!["']?\[REDACTED))"
                R"((?!(?:true|false|yes|no|none|null|on|off)[\s}\])]*(?:$|[,;](?:\s|$))))"
                R"((?:(?:"(?:[^"\\]|\\.)*"|'(?:[^'\\]|\\.)*'))"
                R"((?=\s*(?:$|[,;&}\])])|\s+["']?[\w.-]+["']?\s*[:=])|\S.*))",
                helix::Regex::ICase);
            redact(key_value_re, "$1[REDACTED]");
        }

        // A Philips Hue bridge's login is the option `user` of Moonraker's [power]: a long
        // opaque key, where any other `user` or `username` is a name worth reading.
        static const helix::Regex opaque_user_re(
            R"((\buser["']?\s*[:=]\s*["']?)[A-Za-z0-9_-]{30,})", helix::Regex::ICase);
        redact(opaque_user_re, "$1[REDACTED]");

        static const RuleSet all_rules(scrub_rules::kAllRules);
        gave_up = !all_rules.apply(result) || gave_up;

        if (gave_up)
            return "[REDACTED]";

        return result;
    } catch (const std::exception& e) {
        spdlog::debug("[Sanitizer] sanitize_value failed: {}", e.what());
        return "[REDACTED]"; // A value that cannot be checked is not uploaded
    }
}

/// The rules for text a stranger can read, on top of scrub_secrets(). The crash
/// worker applies the same list to reports from every version, and both are held
/// to server/crash-worker/src/__tests__/public-scrub-cases.json.
std::string scrub_public_line(const std::string& line) {
    static const RuleSet public_rules(scrub_rules::kPublicRules);
    std::string result = scrub_secrets(line, false);
    return public_rules.apply(result) ? result : "[REDACTED]";
}

/// @p body with @p scrub applied to each of its lines.
template <typename Scrub> std::string each_line(const std::string& body, Scrub scrub) {
    std::string result;
    result.reserve(body.size());
    size_t pos = 0;
    while (pos <= body.size()) {
        size_t nl = body.find('\n', pos);
        if (nl == std::string::npos)
            nl = body.size();
        result += scrub(body.substr(pos, nl - pos));
        if (nl < body.size()) {
            result += '\n';
        }
        pos = nl + 1;
    }
    return result;
}

} // namespace

std::string sanitize_value(const std::string& value, bool free_text) {
    // Redact globally routable IP addresses, IPv4 and IPv6 alike. Private
    // ones are deliberately kept: 192.168.1.50 is the same address in
    // millions of houses and is exactly what "can the screen reach
    // Moonraker" needs, whereas a routable IPv6 is an ISP-allocated prefix
    // plus a stable interface ID and identifies a household. Runs last so
    // the MAC pass has already claimed six-group colon-hex strings. Shares
    // its implementation with the log call sites (include/core/log_redact.h).
    return helix::redact::ips_in_text(scrub_secrets(value, free_text));
}

// Sanitize a multi-line text block by sanitize_value()-ing each line. Avoids
// sanitize_value()'s 4 KB ReDoS guard kicking in on whole-file inputs (which
// would redact the entire content as [REDACTED_LONG_VALUE]).
std::string sanitize_text_block(const std::string& body) {
    return each_line(body, [](const std::string& line) { return sanitize_value(line); });
}

std::string sanitize_public_text(const std::string& body) {
    return each_line(body, scrub_public_line);
}

} // namespace helix
