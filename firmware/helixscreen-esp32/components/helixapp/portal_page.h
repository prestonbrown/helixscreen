// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// The setup portal's page: the HTML a phone gets at http://4.3.2.1. Free of ESP-IDF so the host
// suite tests it; provisioning_esp.cpp supplies the scan results and the saved host. Server
// rendered, inline CSS, no external files. An SSID is text from the air: it reaches the page only
// through html_escape(), as element text and a double-quoted data- attribute, never inside script.

#include <algorithm>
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

/// A host that names the display itself. The K-Touch runs no Moonraker, so one is never a real
/// printer there.
inline bool is_loopback_host(const std::string& host) {
    std::string h;
    for (char c : host) {
        h += (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
    }
    return h == "localhost" || h == "::1" || h == "[::1]" || h.rfind("127.", 0) == 0;
}

/// What the host field starts with: the saved host, or nothing when none is saved or it is
/// loopback.
inline std::string host_prefill(const std::string& saved_host) {
    return is_loopback_host(saved_host) ? std::string() : saved_host;
}

/// Where the join the page started stands. Idle: none started since the portal opened.
enum class JoinPhase { Idle, Pending, Connected, Failed };

/// Why a join failed, as far as the radio can tell.
enum class JoinFailure { BadCredentials, NetworkNotFound, Other };

/// A join that is still pending after this long failed: the WiFi manager's own watchdog is 45 s,
/// so this only catches a join whose result never arrived.
constexpr int kJoinGiveUpMs = 60000;

inline bool join_gave_up(JoinPhase phase, int pending_ms) {
    return phase == JoinPhase::Pending && pending_ms >= kJoinGiveUpMs;
}

/// What the page says about a failed join. A timeout and a handshake failure read the same: on a
/// network that answers, both mean the name or password is wrong.
inline const char* failure_message(JoinFailure why) {
    return why == JoinFailure::NetworkNotFound ? "Could not find that network. Check the name."
                                               : "Could not connect. Check the name and password.";
}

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

/// The body of GET /state and of a refused /save: {"state":..., "error":...}.
inline std::string state_json(JoinPhase phase, const std::string& error = "") {
    const char* name = phase == JoinPhase::Pending     ? "pending"
                       : phase == JoinPhase::Connected ? "connected"
                       : phase == JoinPhase::Failed    ? "failed"
                                                       : "idle";
    return std::string("{\"state\":\"") + name + "\",\"error\":" + json_string(error) + "}";
}

inline std::string render_form_page(const std::string& ap_ssid, const std::vector<Network>& scanned,
                                    const std::string& saved_host, int port) {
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
        ".row{display:flex;gap:10px}.row>*{flex:1;min-width:0}.row>.port{flex:0 0 7.5em}"
        ".msg{min-height:1.4em;margin:10px 0 0;color:var(--muted);font-size:.92em}"
        ".err{color:var(--err)}"
        ".chk{display:flex;align-items:center;gap:10px;margin:10px 0 0;color:var(--muted)}"
        ".chk input{width:20px;min-height:20px;margin:0;accent-color:var(--accent)}"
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
        "<input id=ssid name=ssid required autocapitalize=off autocomplete=off>"
        "<label for=password>Password</label>"
        "<input id=password name=password type=password autocapitalize=off autocomplete=off>"
        "<label class=chk><input type=checkbox id=showpw>Show password</label></section>"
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
        "d.getElementById('showpw').onclick=function(){"
        "d.getElementById('password').type=this.checked?'text':'password';};"
        // Submit by fetch: the page says "Connecting..." at once and polls /state, because
        // the join moves the SoftAP's channel and can drop the phone for a few seconds.
        "var m=d.getElementById('cmsg'),go=d.getElementById('go'),f=d.getElementById('f');"
        "function say(t,bad){m.textContent=t;m.className='msg'+(bad?' err':'')}"
        "function fail(t){say(t,1);go.disabled=false}"
        "function poll(n,lost){fetch('/state').then(function(r){return r.json()})"
        ".then(function(s){if(s.state=='connected'){say('Connected. The panel is on your "
        "network now. Reconnect your phone to your WiFi.');return}"
        "if(s.state=='failed'||s.state=='idle'){fail(s.error||'The panel did not get that. "
        "Try again.');return}setTimeout(function(){poll(n+1,0)},1000)})"
        ".catch(function(){if(lost>=15){fail('Lost the panel. Rejoin '+"
        "d.querySelector('main').getAttribute('data-ap')+' and reload.');return}"
        "setTimeout(function(){poll(n+1,lost+1)},2000)})}"
        "f.onsubmit=function(e){e.preventDefault();go.disabled=true;say('Connecting...');"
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
