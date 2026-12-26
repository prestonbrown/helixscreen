// SPDX-License-Identifier: GPL-3.0-or-later
//
// GENERATED from server/crash-worker/src/public-scrub-rules.json by
// scripts/gen_scrub_rules.py: do not edit. `make regen-scrub-rules` rewrites it.

#pragma once

// clang-format off
namespace helix::scrub_rules {

struct Rule {
    const char* triggers; ///< One per line, lowercase; empty: try every line.
    const char* pattern;
    bool icase;
    const char* to;
};

/// A line that names one of these goes whole.
inline constexpr const char* kWebhookHosts[] = {
    R"re(discord.com/api/webhooks)re",
    R"re(hooks.slack.com)re",
    R"re(api.telegram.org/bot)re",
    R"re(api.pushover.net)re",
    R"re(ntfy.sh/)re",
    R"re(maker.ifttt.com)re",
};

inline constexpr Rule kFirstRules[] = {
    // opaque_line
    {R"re()re", R"re(^(?![0-9a-f]{40}$)(?!/(?:home|root|usr|opt|mnt|etc|var|data|tmp|oem|userdata|user-resource)/)(?!/Users/)(?![a-z]+(?:_[a-z]+)+$)[A-Za-z0-9+/=_-]{36,}$)re", false, R"re([REDACTED_TOKEN])re"},
};

inline constexpr Rule kAllRules[] = {
    // email
    {R"re(@)re", R"re(\b[\w.+-]{1,64}@[\w-]{1,63}(?:\.[\w-]{1,63}){0,8}\.(?!(?:service|slice|scope|socket|target|timer|mount|automount|path|device|swap)\b)[A-Za-z]{2,24}\b)re", false, R"re([REDACTED_EMAIL])re"},
    // vendor_token
    {R"re(ghp_
gho_
ghu_
ghs_
ghr_
github_pat_
glpat-
xox)re", R"re(\b(?:gh[pousr]_|github_pat_|glpat-|xox[abeprs]-)[A-Za-z0-9_-]{16,})re", false, R"re([REDACTED_TOKEN])re"},
    // mac
    {R"re()re", R"re(\b(?:[0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}\b)re", false, R"re([REDACTED_MAC])re"},
};

inline constexpr Rule kPublicRules[] = {
    // net_token
    {R"re(net#)re", R"re(\bnet#[0-9a-f]{6}\b)re", false, R"re([REDACTED_SSID])re"},
    // ssid_double_quoted
    {R"re(ssid
access point)re", R"re(((?:^|[^\w])(?:ssid|access point)(?: from config)?["']?[ \t]{0,8}[=:]?[ \t]{0,8}")(?!\[REDACTED)(?:[^"\\\r\n]|\\.){1,128})re", true, R"re($1[REDACTED_SSID])re"},
    // ssid_escaped_json
    {R"re(ssid\)re", R"re((\bssid\\{1,3}"[ \t]{0,2}:[ \t]{0,2}\\{1,3}")(?!\[REDACTED)[^"\\\r\n]{1,128})re", true, R"re($1[REDACTED_SSID])re"},
    // ssid_single_quoted
    {R"re(ssid
access point)re", R"re(((?:^|[^\w])(?:ssid|access point)(?: from config)?["']?[ \t]{0,8}[=:]?[ \t]{0,8}')(?!\[REDACTED)(?:[^'\r\n]|(?!'(?:$|['",;:.)\]}]|[ \t]{1,4}(?:[\w.-]{1,32}=|\(|(?:failed|timed|not|could|with|is|has|was|found|for|from|and|via|on|in|at|arrived|to)\b)))'){1,128})re", true, R"re($1[REDACTED_SSID])re"},
    // ssid_bare
    {R"re(ssid)re", R"re(((?:^|[^\w])ssid(?: from config)?[ \t]{0,4}[=:][ \t]{0,4})(?!["'\s\\]|\[REDACTED)(?:(?!,?[ \t]{1,4}[\w.-]{1,24}=|[ \t]\()[^\r\n]){1,128})re", true, R"re($1[REDACTED_SSID])re"},
    // wifi_log_quoted
    {R"re(wifi
wi-fi
network)re", R"re((\[[^\]\[]{0,24}(?:wi-?fi|network)[^\]\[]{0,24}\].{0,160}?\b(?:to|from|network|connection|remove|save|(?:connect callback registered|thread started|profile|result|entry) for|NM:)[ \t]')(?!\[REDACTED)(?:[^'\r\n]|(?!'(?:$|['",;:.)\]}]|[ \t]{1,4}(?:[\w.-]{1,32}=|\(|(?:failed|timed|not|could|with|is|has|was|found|for|from|and|via|on|in|at|arrived|to)\b)))'){1,128})re", true, R"re($1[REDACTED_SSID])re"},
    // wifi_phrase_quoted
    {R"re(connect
network
verbindung zu
conectar a
connexion à
connettersi a
подключиться к
无法连接到)re", R"re(((?:\bconnect(?:ed|ing|ion)?(?: to)?(?: (?:saved|hidden|secured))?(?: wi-?fi)?(?: network)?|\bnetwork|\bverbindung zu|\bconectar a|\bconnexion à|\bconnettersi a|подключиться к|无法连接到)[ \t]'{1,2})(?!\[REDACTED)(?:[^'\r\n]|(?!'(?:$|['",;:.)\]}]|[ \t]{1,4}(?:[\w.-]{1,32}=|\(|(?:failed|timed|not|could|with|is|has|was|found|for|from|and|via|on|in|at|arrived|to)\b)))'){1,128})re", true, R"re($1[REDACTED_SSID])re"},
    // wifi_phrase_ja
    {R"re(への接続)re", R"re('[^'\r\n]{1,128}(?:'[^'\r\n]{1,64}){0,2}(?='{1,2} への接続))re", false, R"re('[REDACTED_SSID])re"},
    // wifi_log_bare
    {R"re(wifi
wi-fi
network)re", R"re((\[[^\]\[]{0,24}(?:wi-?fi|network)[^\]\[]{0,24}\].{0,160}?\b(?:(?:network|wi-?fi connected|network clicked|to|for|not found): |(?:connected|connecting) to (?!(?:\w{1,8} )?(?:network|wpa_supplicant)\b)))(?!'|\[REDACTED)(?:(?![ \t]\((?:\d{1,3}%|sec|open|\)|[\d.]{7,15}\)|[\da-f:]{3,45}\))|[ \t]with password|\.\.\.$)[^\r\n]){1,128})re", true, R"re($1[REDACTED_SSID])re"},
    // wifi_connection_paren
    {R"re(wifi connection (
wi-fi connection ()re", R"re((\bwi-?fi connection \()(?!\[REDACTED)(?:(?!\)[ \t]{0,4}$)[^\r\n]){1,128})re", true, R"re($1[REDACTED_SSID])re"},
    // home_dir
    {R"re(/home/
/users/)re", R"re((/(?:home|Users)/)(?!(?:pi|mks|biqu|klipper|printer|sovol|qidi|lava|linaro|creality)(?![\w.-]))[^/\s"':,;()\[\]`]+)re", false, R"re($1[REDACTED_USER])re"},
    // mac_name
    {R"re(wlx
enx
dev_)re", R"re(\b(wlx|enx|dev_)(?:[0-9a-fA-F]{12}|(?:[0-9A-F]{2}_){5}[0-9A-F]{2})\b)re", false, R"re($1[REDACTED_MAC])re"},
    // url_login
    {R"re(://)re", R"re((://)(?!\[REDACTED)[^/\s@"'<>]{1,256}(?=@))re", false, R"re($1[REDACTED_CREDENTIALS])re"},
    // url_host
    {R"re(://)re", R"re(((?:https?|wss?)://(?:\[REDACTED_CREDENTIALS\]@)?)(?!(?:localhost|(?:[\w-]{1,63}\.){0,8}(?:helixscreen\.org|github\.com|githubusercontent\.com))(?![\w.-]))(?=[\d.-]{0,64}[A-Za-z_])[\w-]{1,63}(?:\.[\w-]{1,63}){0,8})re", true, R"re($1[REDACTED_HOST])re"},
    // lan_host
    {R"re(.local
.lan
.fritz.box
.home.arpa
.internal
.ts.net)re", R"re(\b[A-Za-z0-9_][\w-]{0,62}(?:\.[\w-]{1,63}){0,8}\.(?:local|lan|localdomain|fritz\.box|home\.arpa|internal|ts\.net)(?![\w(-]|\.\w))re", true, R"re([REDACTED_HOST])re"},
    // host_quoted
    {R"re(hostname
host value
host from
host=
host:
host '
host"
host ")re", R"re((\bhost(?:name)?(?: value| from config)?["']?[ \t]{0,4}[=:]?[ \t]{0,4}["'])(?!\[REDACTED|localhost["']|127\.)[^"'\r\n]{1,253})re", true, R"re($1[REDACTED_HOST])re"},
    // host_named
    {R"re(hostname
refused: host
mdns
dns resolve
redirect
bytes from
certificate for
context for
moonraker is remote
moonraker refused
moonraker at )re", R"re((\bhostname(?: value)?[ \t]{0,4}[=:][ \t]{0,4}|\btouch refused: Host |\bDNS resolve failed for |\bBrowsing mDNS for |\bmDNS finds '|\bFollowing redirect to |\bbody over \d{1,12} bytes from |\bplain http \(|\b(?:certificate|context) for '|\bMoonraker is remote \('?|\bMoonraker refused the (?:login|connection) over |; connecting to |\bMoonraker at [^\s()]{1,253} \((?!no hostname))(?!(?:localhost|(?:[\w-]{1,63}\.){0,8}(?:helixscreen\.org|github\.com|githubusercontent\.com))(?![\w.-]))(?=[\d.-]{0,64}[A-Za-z_])[\w-]{1,63}(?:\.[\w-]{1,63}){0,8})re", true, R"re($1[REDACTED_HOST])re"},
    // host_port
    {R"re()re", R"re(((?:\b(?:to|at|from|on|for|over|reach|applying|host|host:)|\]|->|printer:)[ \t]|\bmoonraker=|\()(?![\w./-]{1,128}\.(?:cpp|cc|c|h|hpp|mm|py|cfg|gcode|xml|json):)(?!(?:localhost|(?:[\w-]{1,63}\.){0,8}(?:helixscreen\.org|github\.com|githubusercontent\.com))(?![\w.-]))(?=[\d.-]{0,64}[A-Za-z_])[\w-]{1,63}(?:\.[\w-]{1,63}){0,8}(?=:(?:80|443|631|\d{4,5})(?!\d)))re", true, R"re($1[REDACTED_HOST])re"},
    // host_is_local
    {R"re(is this machine)re", R"re((\[PrinterRetarget\] )(?!(?:localhost|(?:[\w-]{1,63}\.){0,8}(?:helixscreen\.org|github\.com|githubusercontent\.com))(?![\w.-]))(?=[\d.-]{0,64}[A-Za-z_])[\w-]{1,63}(?:\.[\w-]{1,63}){0,8}(?= is this machine\b))re", true, R"re($1[REDACTED_HOST])re"},
    // syslog_host
    {R"re(jan 
feb 
mar 
apr 
may 
jun 
jul 
aug 
sep 
oct 
nov 
dec )re", R"re(^([A-Z][a-z]{2} [ \d]\d \d\d:\d\d:\d\d )[A-Za-z0-9_][\w.-]*(?= ))re", false, R"re($1[REDACTED_HOST])re"},
    // syslog_iso_host
    {R"re(]: 
kernel: )re", R"re(^(\d{4}-\d\d-\d\dT[\d:.,]{8,16}(?:Z|[+-]\d\d:?\d\d)? )[A-Za-z0-9_][\w.-]{0,252}(?= [\w./@-]{1,64}(?:\[\d{1,8}\])?: ))re", false, R"re($1[REDACTED_HOST])re"},
    // ipv6_short
    {R"re(::)re", R"re((^|[^\w.:]|[g-z]:)(?!::1?(?![\w:]))(?=[0-9A-Fa-f:]{0,45}\d)(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?::(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?(?![\w:]|\.\d))re", false, R"re($1[REDACTED_IP])re"},
    // ipv6_full
    {R"re()re", R"re((^|[^\w.:])(?:[0-9A-Fa-f]{1,4}:){7}[0-9A-Fa-f]{1,4}(?![\w:]))re", false, R"re($1[REDACTED_IP])re"},
    // ipv4
    {R"re()re", R"re((^|[^A-Za-z0-9.])(?!(?:127|0|255)\.|\d\.\d\.\d\.\d(?!\.?\d))(?:(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)\.){3}(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)(?!\.?\d))re", false, R"re($1[REDACTED_IP])re"},
};

} // namespace helix::scrub_rules
// clang-format on
