#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Give the remote-screen nginx route's auth subrequest the browser's Host
# header (prestonbrown/helixscreen#2453). Moonraker refuses a trusted client
# whose Host is not one of its own names, and nginx sends the upstream's name
# unless told otherwise.
#
# An in-app update runs the installer under NoNewPrivileges, which cannot write
# /etc/nginx. config/refresh-service-units.sh runs as root on every update and
# service start, so it calls this. The edit mirrors _remote_screen_filter in
# scripts/lib/installer/remote_screen.sh: one `proxy_set_header Host
# $http_host;` line after the X-Real-IP line of each tagged auth block that
# lacks one, and no other Host line beside it: Moonraker answers a request with
# two Host headers 400, which auth_request turns into a 500 for every browser.
# nginx -t gates it; a rejected file is put back as it was.
# HELIX_NGINX_CONF and HELIX_NGINX_SITES_DIR point at other configs (tests).
#
# Usage: refresh-remote-screen-route.sh      Always exits 0.

TAG="helix-managed-remote-screen"
CONF="${HELIX_NGINX_CONF:-/etc/nginx/nginx.conf}"
SITES="${HELIX_NGINX_SITES_DIR:-/etc/nginx/sites-enabled}"

NGINX="$(command -v nginx 2>/dev/null)"
[ -n "$NGINX" ] || exit 0

add_host() {
    awk -v tag="$TAG" '
        function flush(   i) {
            for (i = 1; i <= n; i++) {
                if (hand[i] && (has_host || xr)) continue
                print buf[i]
                if (!has_host && i == xr) {
                    print ind "proxy_set_header Host $http_host; # " tag
                }
            }
            split("", hand); n = 0; xr = 0; has_host = 0; in_auth = 0
        }
        index($0, "location = /helixscreen/screen-auth {") { in_auth = 1 }
        in_auth {
            buf[++n] = $0
            if ($0 ~ /^[ \t]*proxy_set_header[ \t]+Host[ \t]/) {
                if (index($0, tag)) has_host = 1
                else hand[n] = 1
            }
            if (index($0, tag) && $0 ~ /proxy_set_header[ \t]+X-Real-IP[ \t]/) {
                xr = n; ind = $0; sub(/[^ \t].*$/, "", ind)
            }
            if ($0 ~ /^[ \t]*}/) flush()
            next
        }
        { print }
        END { flush() }
    ' "$1"
}

for f in "$CONF" "$SITES"/*; do
    [ -f "$f" ] && grep -q "$TAG" "$f" 2>/dev/null || continue
    new="$(mktemp 2>/dev/null)" && bak="$(mktemp 2>/dev/null)" || continue
    if add_host "$f" > "$new" && ! cmp -s "$new" "$f" && cp "$f" "$bak"; then
        # A copy cut short by a full disk can still be valid nginx syntax.
        if cp "$new" "$f" && cmp -s "$new" "$f" && "$NGINX" -t >/dev/null 2>&1; then
            "$NGINX" -s reload >/dev/null 2>&1 || true
        else
            cp "$bak" "$f"
        fi
    fi
    rm -f "$new" "$bak"
done
exit 0
