// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The setup portal's page: the HTML a phone gets at http://4.3.2.1. Free of ESP-IDF so the host
// suite tests it; provisioning_esp.cpp supplies the scan results and the saved host. Server
// rendered, inline CSS, no external files. An SSID is text from the air: it reaches the page only
// through html_escape(), as element text and a double-quoted data- attribute, never inside script.

#include "host_identity.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace helix::esp::portal_page {

/// One scanned network. @p signal_pct is 0-100.
struct Network {
    std::string ssid;
    int signal_pct = 0;
    bool secured = true;
};

inline std::string html_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) {
        switch (c) {
        case '&':
            out += "&amp;";
            break;
        case '<':
            out += "&lt;";
            break;
        case '>':
            out += "&gt;";
            break;
        case '"':
            out += "&quot;";
            break;
        case '\'':
            out += "&#39;";
            break;
        default:
            out += c;
        }
    }
    return out;
}

/// Strongest first, one entry per name, no hidden (empty) names.
inline std::vector<Network> tidy_scan(std::vector<Network> scanned) {
    std::stable_sort(scanned.begin(), scanned.end(), [](const Network& a, const Network& b) {
        return a.signal_pct > b.signal_pct;
    });
    std::vector<Network> out;
    for (auto& n : scanned) {
        if (n.ssid.empty() || std::any_of(out.begin(), out.end(),
                                          [&](const Network& o) { return o.ssid == n.ssid; })) {
            continue;
        }
        out.push_back(std::move(n));
    }
    return out;
}

/// The label under a network's name. The cutoffs are -60 and -72 dBm (80 and 56 percent).
inline const char* strength_label(int signal_pct) {
    return signal_pct > 80 ? "strong" : signal_pct > 56 ? "good" : "weak";
}

/// What the host field starts with: the saved host, or nothing when none is saved or it is
/// loopback.
inline std::string host_prefill(const std::string& saved_host) {
    return helix::is_loopback_host(saved_host) ? std::string() : saved_host;
}

/// Where the join the page started stands. Idle: none started since the portal opened.
enum class JoinPhase { Idle, Pending, Connected, Failed };

/// A join that is still pending after this long failed: the WiFi manager's own watchdog is 45 s,
/// so this only catches a join whose result never arrived.
constexpr int kJoinGiveUpMs = 60000;

inline bool join_gave_up(JoinPhase phase, int pending_ms) {
    return phase == JoinPhase::Pending && pending_ms >= kJoinGiveUpMs;
}

/// What the page says about a failed join. On a network that answers, a timeout and a
/// handshake failure both mean the name or password is wrong.
inline constexpr const char* kJoinFailedText = "Could not connect. Check the name and password.";

inline std::string json_string(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (static_cast<unsigned char>(c) < 0x20) {
            out += ' ';
        } else {
            out += c;
        }
    }
    return out + "\"";
}

/// The body of GET /state and of a refused /save: {"state":..., "error":...}, plus a "warning"
/// when there is one.
inline std::string state_json(JoinPhase phase, const std::string& error = "",
                              const std::string& warning = "") {
    const char* name = phase == JoinPhase::Pending     ? "pending"
                       : phase == JoinPhase::Connected ? "connected"
                       : phase == JoinPhase::Failed    ? "failed"
                                                       : "idle";
    std::string out = std::string("{\"state\":\"") + name + "\",\"error\":" + json_string(error);
    if (!warning.empty()) {
        out += ",\"warning\":" + json_string(warning);
    }
    return out + "}";
}

/// The body of GET /state: a failed join carries the text the page shows, a successful one the
/// warning about the saved printer address, if any.
inline std::string join_state_json(JoinPhase phase, const std::string& warning = "") {
    return state_json(phase, phase == JoinPhase::Failed ? kJoinFailedText : "",
                      phase == JoinPhase::Connected ? warning : "");
}

/// A strict dotted-quad IPv4 literal, as a host-order number. False for anything else
/// (hostnames, short forms, octets over 255, stray characters).
inline bool parse_ipv4(const std::string& text, uint32_t& out) {
    uint32_t value = 0;
    int octets = 0;
    size_t i = 0;
    while (octets < 4) {
        size_t digits = 0;
        uint32_t octet = 0;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9' && digits < 4) {
            octet = octet * 10 + static_cast<uint32_t>(text[i] - '0');
            ++i;
            ++digits;
        }
        if (digits == 0 || digits > 3 || octet > 255) {
            return false;
        }
        value = (value << 8) | octet;
        ++octets;
        if (octets < 4) {
            if (i >= text.size() || text[i] != '.') {
                return false;
            }
            ++i;
        }
    }
    if (i != text.size()) {
        return false;
    }
    out = value;
    return true;
}

/// True when @p host is an IPv4 literal outside the subnet of the station address @p ip under
/// @p mask (both host order). A hostname, an empty host, or a station without an address or mask
/// is never outside: there is nothing to compare.
inline bool host_outside_subnet(const std::string& host, uint32_t ip, uint32_t mask) {
    uint32_t addr = 0;
    if (ip == 0 || mask == 0 || !parse_ipv4(host, addr)) {
        return false;
    }
    return (addr & mask) != (ip & mask);
}

/// The subnet as the page names it: "192.168.1.x" for a /8, /16 or /24, else "192.168.1.0/22".
inline std::string subnet_label(uint32_t ip, uint32_t mask) {
    const uint32_t net = ip & mask;
    auto octet = [&](int shift) { return std::to_string((net >> shift) & 0xFF); };
    switch (mask) {
    case 0xFF000000u:
        return octet(24) + ".x.x.x";
    case 0xFFFF0000u:
        return octet(24) + "." + octet(16) + ".x.x";
    case 0xFFFFFF00u:
        return octet(24) + "." + octet(16) + "." + octet(8) + ".x";
    default:
        break;
    }
    int prefix = 0;
    for (uint32_t m = mask; m & 0x80000000u; m <<= 1) {
        ++prefix;
    }
    return octet(24) + "." + octet(16) + "." + octet(8) + "." + octet(0) + "/" +
           std::to_string(prefix);
}

/// The note under "Connected" when the saved printer address cannot be on the station's network;
/// "" when it can, or when there is nothing to compare.
inline std::string host_subnet_warning(const std::string& host, uint32_t ip, uint32_t mask) {
    if (!host_outside_subnet(host, ip, mask)) {
        return "";
    }
    return "The printer address " + host + " is not on this network (" + subnet_label(ip, mask) +
           "); check it.";
}

/// A join result belongs to the attempt that started it; one from an earlier attempt is dropped.
inline bool join_result_is_current(uint32_t started_generation, uint32_t current_generation) {
    return started_generation == current_generation;
}

/// Whether the station may take a connect request. While a portal join is armed, only the
/// credentials the page last sent are taken, and none once a rollback has cleared them: a
/// request still queued from an abandoned attempt must not rewrite what the rollback erased.
inline bool join_request_allowed(bool portal_armed, bool armed_has_credentials,
                                 const std::string& armed_ssid, const std::string& armed_psk,
                                 const std::string& ssid, const std::string& psk) {
    return !portal_armed || (armed_has_credentials && ssid == armed_ssid && psk == armed_psk);
}

/// What the portal loop does about the join, each pass.
enum class LoopStep { Continue, Close, GiveUp };

/// How long the portal stays up after the join succeeds, for the page to hear it: until it was
/// told (plus a moment for the answer to leave), or at the cap.
constexpr uint64_t kToldLingerUs = 1'500'000;
constexpr uint64_t kConnectedShowCapUs = 8'000'000;

/// @p station_connected: the radio holds an IP. @p joined_seen_us / @p told_us: when the loop
/// first saw the station connected / when the page was told it worked (0 = not yet).
/// The WiFi manager reports a success a tick after the radio has it, so a pending join on a
/// connected station is a success on its way and lingers like one. A join the page did not start
/// (Idle), or one already failed, closes the portal at once: the panel is on WiFi.
inline LoopStep portal_loop_step(JoinPhase phase, bool station_connected, uint64_t now_us,
                                 uint64_t joined_seen_us, uint64_t told_us,
                                 uint64_t join_started_us) {
    const bool linger = (phase == JoinPhase::Pending || phase == JoinPhase::Connected);
    if (station_connected || phase == JoinPhase::Connected) {
        if (!linger) {
            return LoopStep::Close;
        }
        if (told_us != 0 && now_us - told_us >= kToldLingerUs) {
            return LoopStep::Close;
        }
        if (joined_seen_us != 0 && now_us - joined_seen_us >= kConnectedShowCapUs) {
            return LoopStep::Close;
        }
        return LoopStep::Continue;
    }
    if (join_gave_up(phase, static_cast<int>((now_us - join_started_us) / 1000))) {
        return LoopStep::GiveUp;
    }
    return LoopStep::Continue;
}

inline std::string render_form_page(const std::string& ap_ssid, const std::vector<Network>& scanned,
                                    const std::string& saved_host, int port,
                                    const std::string& saved_ssid = "") {
    std::string rows;
    const auto nets = tidy_scan(scanned);
    for (const auto& n : nets) {
        const std::string esc = html_escape(n.ssid);
        rows += "<div class=pick data-ssid=\"" + esc + "\"><span>" + esc + "</span><small>" +
                strength_label(n.signal_pct) +
                (n.secured ? " &middot; secured" : " &middot; open") + "</small></div>";
    }
    const std::string wmsg =
        nets.empty() ? "No networks found. Type the name below." : "Tap your network:";

    std::string html;
    html +=
        std::string() +
        "<!doctype html><html><head><meta charset=utf-8>"
        "<meta name=viewport content=\"width=device-width,initial-scale=1\">"
        "<title>HelixScreen Setup</title><style>"
        ":root{--bg:#19191c;--card:#202023;--line:#36363c;--field:#27272b;--fg:#e8e8ec;"
        "--muted:#a3a3ab;--accent:#3a7cc8;--accent-ink:#fff;--err:#d94848;--sel:#1e2c3d;"
        "--r:14px}"
        "*{box-sizing:border-box}html{-webkit-text-size-adjust:100%}"
        "body{margin:0;background:var(--bg);color:var(--fg);"
        "font:16px/1.45 system-ui,-apple-system,\"Segoe UI\",Roboto,sans-serif}"
        ".wrap{max-width:560px;margin:0 auto;padding:18px 16px 40px}"
        ".card{background:var(--card);border:1px solid var(--line);border-radius:var(--r);"
        "padding:18px 18px 20px;margin-top:16px}"
        ".card h2{margin:0 0 4px;font-size:.78em;letter-spacing:.09em;text-transform:uppercase;"
        "color:var(--muted);font-weight:600}"
        ".card .lead{margin:0 0 12px;color:var(--muted);font-size:.92em}"
        "h1{font-size:1.4em;margin:6px 0 16px}"
        "label{display:block;margin:14px 0 6px;font-size:.9em;color:var(--muted)}"
        "input,button{font:inherit;font-size:16px;width:100%;min-height:44px;padding:10px 12px;"
        "border-radius:10px;border:1px solid var(--line);background:var(--field);color:inherit}"
        "input:focus{outline:2px solid var(--accent);outline-offset:1px;border-color:transparent}"
        "button{background:var(--accent);color:var(--accent-ink);border:0;font-weight:650;"
        "cursor:pointer;margin-top:14px}"
        "button:focus-visible{outline:2px solid var(--fg);outline-offset:2px}"
        "button:disabled{opacity:.55;cursor:default}"
        ".row{display:flex;gap:10px}.row>*{flex:1;min-width:0}.row>.port{flex:0 0 7.5em}"
        ".msg{min-height:1.4em;margin:10px 0 0;color:var(--muted);font-size:.92em}"
        ".err{color:var(--err)}"
        ".pw{position:relative}.pw input{padding-right:52px}"
        ".eye{position:absolute;top:0;right:0;width:48px;min-height:44px;height:100%;margin:0;"
        "padding:0;border:0;background:none;color:var(--muted);display:flex;"
        "align-items:center;justify-content:center}"
        ".eye svg{width:22px;height:22px;fill:none;stroke:currentColor;stroke-width:2;"
        "stroke-linecap:round;stroke-linejoin:round}"
        ".eye .off{display:none}.eye[aria-pressed=true] .on{display:none}"
        ".eye[aria-pressed=true] .off{display:block}"
        ".pick{display:flex;justify-content:space-between;align-items:center;gap:10px;"
        "padding:11px 14px;border:1px solid var(--line);border-radius:10px;margin:8px 0;"
        "cursor:pointer;background:var(--field)}"
        ".pick:hover{border-color:var(--muted)}"
        ".pick small{color:var(--muted);font-size:.85em;white-space:nowrap}"
        ".pick.sel{border-color:var(--accent);background:var(--sel)}"
        ".list{max-height:320px;overflow:auto}"
        "</style></head><body><main class=wrap data-ap=\"" +
        html_escape(ap_ssid) +
        "\"><h1>Set up your display</h1>"
        "<form id=f method=\"POST\" action=\"/save\">"
        "<section class=card><h2>WiFi</h2>"
        "<p class=lead>Pick the network your printer is on.</p>"
        "<div id=wmsg class=msg>" +
        wmsg + "</div><div id=nets class=list>" + rows +
        "</div>"
        "<label for=ssid>Network name</label>"
        "<input id=ssid name=ssid required autocapitalize=off autocomplete=off" +
        (saved_ssid.empty() ? std::string() : " value=\"" + html_escape(saved_ssid) + "\"") +
        ">"
        "<label for=password>Password</label>"
        "<div class=pw><input id=password name=password type=password autocapitalize=off "
        "autocomplete=off><button type=button class=eye id=showpw aria-label=\"Show password\" "
        "aria-pressed=false><svg class=on viewBox=\"0 0 24 24\"><path d=\"M2 12s3.6-7 10-7 "
        "10 7 10 7-3.6 7-10 7S2 12 2 12z\"/><circle cx=12 cy=12 r=3 /></svg>"
        "<svg class=off viewBox=\"0 0 24 24\"><path d=\"M3 3l18 18M10.6 5.1A10.6 10.6 0 0 1 "
        "12 5c6.4 0 10 7 10 7a17 17 0 0 1-3.2 4.1M6.6 6.6A17 17 0 0 0 2 12s3.6 7 10 7a9.7 9.7 "
        "0 0 0 5.4-1.6M9.9 9.9a3 3 0 0 0 4.2 4.2\"/></svg></button></div></section>"
        "<section class=card><h2>Printer</h2>"
        "<p class=lead>Optional. Leave the host blank to pick your printer on the screen "
        "afterward (Settings, Connection).</p>"
        "<div class=row><div><label for=host>Moonraker host</label>"
        "<input id=host name=host autocapitalize=off autocomplete=off "
        "placeholder=\"e.g. 192.168.1.50\" value=\"" +
        html_escape(host_prefill(saved_host)) +
        "\"></div><div class=port><label for=port>Port</label>"
        "<input id=port name=port type=number inputmode=numeric value=\"" +
        std::to_string(port) +
        "\"></div></div></section>"
        "<input type=hidden id=tz name=tz><input type=hidden id=tz_jan name=tz_jan>"
        "<input type=hidden id=tz_jul name=tz_jul>"
        "<div id=cmsg class=msg></div><button type=submit id=go>Connect</button></form></main>"
        // Tapping a network fills the name and moves to the password. The board has no
        // timezone of its own; the phone's sets it, as offsets in minutes east of UTC.
        "<script>var d=document;"
        "d.getElementById('nets').onclick=function(e){var p=e.target.closest('.pick');"
        "if(!p)return;var a=this.querySelectorAll('.pick');"
        "for(var i=0;i<a.length;i++)a[i].classList.remove('sel');p.classList.add('sel');"
        "d.getElementById('ssid').value=p.getAttribute('data-ssid');"
        "d.getElementById('password').focus();};"
        "d.getElementById('showpw').onclick=function(){var p=d.getElementById('password'),"
        "v=p.type=='password';p.type=v?'text':'password';"
        "this.setAttribute('aria-pressed',v);"
        "this.setAttribute('aria-label',v?'Hide password':'Show password');p.focus();};"
        // Submit by fetch: the page says "Connecting..." at once and polls /state, because
        // the join moves the SoftAP's channel and can drop the phone for a few seconds.
        "var m=d.getElementById('cmsg'),go=d.getElementById('go'),f=d.getElementById('f');"
        "function say(t,bad){m.textContent=t;m.className='msg'+(bad?' err':'')}"
        "function busy(b){go.disabled=b;go.textContent=b?'Connecting...':'Connect'}"
        "function fail(t){say(t,1);busy(false)}"
        "function poll(n,lost){fetch('/state').then(function(r){return r.json()})"
        ".then(function(s){if(s.state=='connected'){say('Connected. The panel is on your "
        "network now. Reconnect your phone to your WiFi.'+(s.warning?' '+s.warning:''),"
        "!!s.warning);return}"
        "if(s.state=='failed'||s.state=='idle'){fail(s.error||'The panel did not get that. "
        "Try again.');return}setTimeout(function(){poll(n+1,0)},1000)})"
        ".catch(function(){if(lost>=15){fail('The panel may have joined your network: check its "
        "screen. If it still shows setup, rejoin '+"
        "d.querySelector('main').getAttribute('data-ap')+' and reload.');return}"
        "setTimeout(function(){poll(n+1,lost+1)},2000)})}"
        "f.onsubmit=function(e){e.preventDefault();busy(true);say('Connecting...');"
        "fetch('/save',{method:'POST',headers:{'Content-Type':"
        "'application/x-www-form-urlencoded','X-Portal':'1'},"
        "body:new URLSearchParams(new FormData(f)).toString()})"
        ".then(function(r){return r.json()}).then(function(s){"
        "if(s.state=='failed'){fail(s.error)}else poll(0,0)})"
        ".catch(function(){poll(0,0)})};"
        "try{var y=new Date().getFullYear();"
        "d.getElementById('tz_jan').value=-new Date(y,0,1).getTimezoneOffset();"
        "d.getElementById('tz_jul').value=-new Date(y,6,1).getTimezoneOffset();"
        "d.getElementById('tz').value=Intl.DateTimeFormat().resolvedOptions().timeZone||'';"
        "}catch(e){}</script></body></html>";
    return html;
}

} // namespace helix::esp::portal_page
