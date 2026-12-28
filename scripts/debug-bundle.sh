#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-3.0-or-later
# Fetch and display debug bundles from crash.helixscreen.org
#
# Retrieve a single bundle:
#   ./scripts/debug-bundle.sh <share_code>          # Pretty-print bundle
#   ./scripts/debug-bundle.sh <share_code> --raw     # Raw JSON output
#   ./scripts/debug-bundle.sh <share_code> --save     # Save to file
#   ./scripts/debug-bundle.sh <share_code> --summary  # One-line summary
#
# List bundles (admin only):
#   ./scripts/debug-bundle.sh --list                              # Last 20 bundles
#   ./scripts/debug-bundle.sh --list --since 2026-02-27           # Since date
#   ./scripts/debug-bundle.sh --list --until 2026-02-26           # Until date
#   ./scripts/debug-bundle.sh --list --match "0.13.8"             # Match version/model/platform
#   ./scripts/debug-bundle.sh --list --match "pi" --limit 10      # Combined filters
#   ./scripts/debug-bundle.sh --codes                             # Every share code, one per line
#
# Auth: Set HELIX_ADMIN_KEY env var, or create .env.telemetry with HELIX_TELEMETRY_ADMIN_KEY=...

set -euo pipefail

CRASH_URL="https://crash.helixscreen.org/v1/debug-bundle"

# Find admin key from .env.telemetry
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
ENV_FILE="$PROJECT_ROOT/.env.telemetry"

if [[ -z "${HELIX_ADMIN_KEY:-}" ]]; then
    if [[ -f "$ENV_FILE" ]]; then
        HELIX_ADMIN_KEY=$(grep -E '^HELIX_TELEMETRY_ADMIN_KEY=' "$ENV_FILE" | cut -d= -f2 || true)
    fi
fi

if [[ -z "${HELIX_ADMIN_KEY:-}" ]]; then
    echo "Error: No admin key found." >&2
    echo "Set HELIX_ADMIN_KEY or create $ENV_FILE with HELIX_TELEMETRY_ADMIN_KEY=..." >&2
    exit 1
fi

usage() {
    echo "Usage: $(basename "$0") <share_code> [--raw|--save|--summary]"
    echo "       $(basename "$0") --list [--since DATE] [--until DATE] [--match PATTERN] [--limit N]"
    echo "       $(basename "$0") --codes"
    echo ""
    echo "Options:"
    echo "  --raw       Output raw JSON (for piping to jq, etc.)"
    echo "  --save      Save JSON to debug-bundle-<code>.json in the current dir (run from /tmp, not the repo)"
    echo "  --summary   Print one-line summary"
    echo ""
    echo "List options:"
    echo "  --list      List debug bundles"
    echo "  --since     Filter bundles uploaded on or after DATE (YYYY-MM-DD)"
    echo "  --until     Filter bundles uploaded on or before DATE (YYYY-MM-DD)"
    echo "  --match     Filter by version, printer model, or platform (substring)"
    echo "  --limit     Max bundles to return (default 20, max 100)"
    echo ""
    echo "Examples:"
    echo "  $(basename "$0") ZYZCAT4L"
    echo "  $(basename "$0") ZYZCAT4L --summary"
    echo "  $(basename "$0") ZYZCAT4L --raw | jq '.printer'"
    echo "  $(basename "$0") --list"
    echo "  $(basename "$0") --list --since 2026-02-27"
    echo "  $(basename "$0") --list --match pi --limit 10"
    exit 1
}

# --- Every share code ---
# Unfiltered pages follow the server's cursor to the end; --list reads one page.
if [[ "${1:-}" == "--codes" ]]; then
    CURSOR=""
    while :; do
        PAGE=$(curl -sf -G \
            -H "X-Admin-Key: $HELIX_ADMIN_KEY" \
            --data-urlencode "limit=100" \
            ${CURSOR:+--data-urlencode "cursor=$CURSOR"} \
            "$CRASH_URL") || { echo "Error: listing failed" >&2; exit 1; }
        jq -r '.bundles[].share_code' <<<"$PAGE"
        CURSOR=$(jq -r '.cursor // empty' <<<"$PAGE")
        [[ -n "$CURSOR" ]] || exit 0
    done
fi

# --- List mode ---
if [[ "${1:-}" == "--list" ]]; then
    shift
    # Any date filter makes the server sort the whole store newest first; without
    # one it answers a page in share-code order.
    LIST_SINCE="2000-01-01"
    LIST_UNTIL=""
    LIST_MATCH=""
    LIST_LIMIT=""
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --since) LIST_SINCE="$2"; shift 2 ;;
            --until) LIST_UNTIL="$2"; shift 2 ;;
            --match) LIST_MATCH="$2"; shift 2 ;;
            --limit) LIST_LIMIT="$2"; shift 2 ;;
            *) echo "Unknown list option: $1" >&2; usage ;;
        esac
    done

    # Build query string
    QUERY=""
    [[ -n "$LIST_SINCE" ]] && QUERY="${QUERY}&since=${LIST_SINCE}"
    [[ -n "$LIST_UNTIL" ]] && QUERY="${QUERY}&until=${LIST_UNTIL}"
    [[ -n "$LIST_MATCH" ]] && QUERY="${QUERY}&match=${LIST_MATCH}"
    [[ -n "$LIST_LIMIT" ]] && QUERY="${QUERY}&limit=${LIST_LIMIT}"
    # Remove leading &
    QUERY="${QUERY#&}"
    [[ -n "$QUERY" ]] && QUERY="?${QUERY}"

    TMPFILE=$(mktemp)
    trap 'rm -f "$TMPFILE"' EXIT

    HTTP_CODE=$(curl -s \
        -H "X-Admin-Key: $HELIX_ADMIN_KEY" \
        -o "$TMPFILE" \
        -w "%{http_code}" \
        "${CRASH_URL}${QUERY}")

    BODY=$(cat "$TMPFILE")

    if [[ "$HTTP_CODE" != "200" ]]; then
        echo "Error: HTTP $HTTP_CODE" >&2
        echo "$BODY" >&2
        exit 1
    fi

    echo "$BODY" | python3 -c "
import json, sys

data = json.load(sys.stdin)
bundles = data.get('bundles', [])

if not bundles:
    print('No bundles found.')
    sys.exit(0)

# Header
fmt = '{:<12s} {:>8s}   {:<22s} {:>9s}   {:<16s} {:>8s}'
print(fmt.format('Share Code', 'Size', 'Uploaded', 'Version', 'Printer', 'Platform'))
print('-' * 85)

for b in bundles:
    code = b['share_code']
    size_kb = b['size'] / 1024
    if size_kb >= 1024:
        size_str = f'{size_kb/1024:.1f} MB'
    else:
        size_str = f'{size_kb:.0f} KB'
    uploaded = b.get('uploaded', '')[:19].replace('T', ' ')
    if uploaded:
        uploaded += ' UTC'
    meta = b.get('metadata', {})
    version = meta.get('version', '') or ''
    printer = meta.get('printer_model', '') or ''
    platform = meta.get('platform', '') or ''
    # Truncate long printer names
    if len(printer) > 16:
        printer = printer[:15] + '…'
    line = fmt.format(code, size_str, uploaded, version, printer, platform)
    if b.get('scrub'):
        line += '  [scrub ' + b['scrub'] + ']'
    note = meta.get('user_note', '') or ''
    if note:
        note_preview = note[:60] + ('…' if len(note) > 60 else '')
        line += f'  \U0001f4dd {note_preview}'
    print(line)

if data.get('truncated'):
    print(f'\\n... more results available (use --limit to increase)')
"
    exit 0
fi

if [[ $# -lt 1 ]]; then
    usage
fi

CODE="$1"
MODE="${2:---pretty}"

# Fetch the bundle
TMPFILE=$(mktemp)
TMPJSON=$(mktemp)
trap 'rm -f "$TMPFILE" "$TMPJSON"' EXIT

HTTP_CODE=$(curl -s \
    -H "X-Admin-Key: $HELIX_ADMIN_KEY" \
    -o "$TMPFILE" \
    -w "%{http_code}" \
    "$CRASH_URL/$CODE")

# Decompress if gzipped, otherwise use as-is
if file "$TMPFILE" | grep -q gzip; then
    gunzip -c "$TMPFILE" > "$TMPJSON"
else
    cp "$TMPFILE" "$TMPJSON"
fi

BODY=$(cat "$TMPJSON")

if [[ "$HTTP_CODE" != "200" ]]; then
    echo "Error: HTTP $HTTP_CODE" >&2
    echo "$BODY" >&2
    exit 1
fi

# The commit a bundle's binary was built from, printed only when this clone
# does not have it, which marks a build from someone's fork (#2131). Read from
# the bundle's git_hash field, or else from the startup line
# "HelixScreen <version> (<hash>)" in its log tail or launcher log.
bundle_fork_hash() {
    local hash
    hash=$(python3 -c "
import json, re, sys
d = json.load(open(sys.argv[1]))
h = d.get('git_hash') or ''
if not h:
    log = ''
    for key in ('log_tail', 'launcher_log'):
        part = d.get(key) or ''
        if isinstance(part, list):
            part = '\\n'.join(str(x) for x in part)
        log += str(part) + '\\n'
    m = re.search(r'HelixScreen \\S+ \\(([0-9a-f]{7,40})\\)', log)
    h = m.group(1) if m else ''
print(h if re.fullmatch(r'[0-9a-f]{7,40}', h) else '')
" "$1" 2>/dev/null) || return 0
    [[ -n "$hash" ]] || return 0
    git -C "$PROJECT_ROOT" cat-file -e "${hash}^{commit}" 2>/dev/null && return 0
    echo "$hash"
}

BUNDLE_FORK_HASH="$(bundle_fork_hash "$TMPJSON")"
export BUNDLE_FORK_HASH

case "$MODE" in
    --raw)
        echo "$BODY"
        ;;
    --save)
        OUTFILE="debug-bundle-${CODE}.json"
        echo "$BODY" | python3 -m json.tool > "$OUTFILE"
        echo "Saved to $OUTFILE"
        ;;
    --summary)
        export BUNDLE_CODE="$CODE"
        echo "$BODY" | python3 -c "
import json, sys, os
code = os.environ.get('BUNDLE_CODE', '?')
d = json.load(sys.stdin)
p = d.get('printer', {})
s = d.get('system', {})
v = d.get('version', '?')
ts = d.get('timestamp', '?')
model = p.get('model', '?')
state = p.get('klippy_state', '?')
plat = s.get('platform', '?')
ram = s.get('total_ram_mb', '?')
lang = d.get('settings', {}).get('language', '?')
uptime_h = round(s.get('uptime_seconds', 0) / 3600, 1)
note = d.get('user_note', '')
summary = f'[{code}] {ts} | v{v} | {model} | {plat} {ram}MB | klippy={state} | lang={lang} | uptime={uptime_h}h'
fork = os.environ.get('BUNDLE_FORK_HASH', '')
if fork:
    summary += f' | FORK BUILD: commit {fork} is not in our repo'
if note:
    summary += f' | note={note[:80]}'
print(summary)
"
        ;;
    --pretty|*)
        echo "$BODY" | python3 -c "
import json, os, sys

d = json.load(sys.stdin)
p = d.get('printer', {})
s = d.get('system', {})
st = d.get('settings', {})
v = d.get('version', '?')
ts = d.get('timestamp', '?')

uptime_h = round(s.get('uptime_seconds', 0) / 3600, 1)
uptime_d = round(uptime_h / 24, 1)

print(f'=== Debug Bundle: $CODE ===')
print(f'Timestamp:  {ts}')
print(f'Version:    {v}')
fork = os.environ.get('BUNDLE_FORK_HASH', '')
if fork:
    print(f'FORK BUILD: commit {fork} is not in our repo (git fetch first if it may be newer than this clone)')
note = d.get('user_note', '')
if note:
    print(f'User Note:  {note}')
print()
print(f'--- System ---')
print(f'Platform:   {s.get(\"platform\", \"?\")}')
print(f'CPU cores:  {s.get(\"cpu_cores\", \"?\")}')
print(f'RAM:        {s.get(\"total_ram_mb\", \"?\")} MB')
print(f'Uptime:     {uptime_h}h ({uptime_d}d)')
print()
print(f'--- Printer ---')
print(f'Model:      {p.get(\"model\", \"?\")}')
print(f'Name:       {st.get(\"printer\", {}).get(\"name\", \"?\")}')
print(f'Klipper:    {p.get(\"klipper_version\", \"?\")}')
print(f'State:      {p.get(\"connection_state\", \"?\")}/{p.get(\"klippy_state\", \"?\")}')
print()
print(f'--- Settings ---')
print(f'Language:   {st.get(\"language\", \"?\")}')
print(f'Dark mode:  {st.get(\"dark_mode\", \"?\")}')
print(f'Theme:      preset {st.get(\"theme\", {}).get(\"preset\", \"?\")}')
print(f'Telemetry:  {st.get(\"telemetry_enabled\", \"?\")}')
print(f'Wizard:     {\"completed\" if st.get(\"wizard_completed\") else \"not completed\"}')

# Display settings
disp = st.get('display', {})
if disp:
    print(f'Display:    dim={disp.get(\"dim_sec\",\"?\")}s sleep={disp.get(\"sleep_sec\",\"?\")}s rotate={disp.get(\"rotate\",\"?\")}°')
    gcode_mode = disp.get(\"gcode_render_mode\", 0)
    mode_names = {0: \"Auto\", 1: \"3D View\", 2: \"2D Layers\", 3: \"Thumbnail Only\"}
    print(f'G-code:     {mode_names.get(gcode_mode, \"Unknown\")} (mode={gcode_mode})')

# Touch calibration: a stored touch range (input.touch_range) maps the panel on its
# own, with or without a residual affine (input.calibration).
inp = st.get('input', {})
cal = inp.get('calibration', {})
touch_range = inp.get('touch_range', {})
if cal or touch_range:
    if cal.get('valid'):
        touch_cal = 'valid'
    elif touch_range.get('valid'):
        touch_cal = 'range calibrated'
    else:
        touch_cal = 'NOT calibrated'
    print(f'Touch cal:  {touch_cal}')

# Fans
fans = st.get('printer', {}).get('fans', {})
if fans:
    fan_list = [f'{k}={v}' for k, v in fans.items() if v]
    print(f'Fans:       {\"  \".join(fan_list)}')

# Filament sensors
fs = st.get('printer', {}).get('filament_sensors', {})
sensors = fs.get('sensors', [])
if sensors:
    sensor_names = [f'{s.get(\"klipper_name\",\"?\")} ({s.get(\"type\",\"?\")}/{s.get(\"role\",\"?\")})' for s in sensors]
    print(f'Fil sens:   {\", \".join(sensor_names)}')

# Hardware snapshot
hw = st.get('printer', {}).get('hardware', {}).get('last_snapshot', {})
if hw:
    print()
    print('--- Hardware ---')
    for cat in ['heaters', 'fans', 'sensors', 'leds', 'filament_sensors']:
        items = hw.get(cat, [])
        if items:
            print(f'{cat:16s} {\"  \".join(items)}')

# Logs
if d.get('log_tail'):
    print()
    print('--- Log Tail ---')
    log = d['log_tail']
    if isinstance(log, list):
        for line in log[-20:]:
            print(f'  {line}')
    else:
        for line in str(log).strip().split('\\n')[-20:]:
            print(f'  {line}')

if d.get('crash_txt'):
    print()
    print('--- Crash Info ---')
    print(d['crash_txt'])
"
        python3 - "$TMPJSON" <<'OOM_PY'
import json
import math
import re
import sys

with open(sys.argv[1], 'r', encoding='utf-8', errors='replace') as fh:
    d = json.load(fh)

klog = d.get('kernel_log') or {}
sysinfo = d.get('system') or {}
reports = klog.get('oom_reports') or []
klines = klog.get('lines') or []
buddyinfo = sysinfo.get('buddyinfo') or ''
pagetypeinfo = sysinfo.get('pagetypeinfo') or ''

if not (reports or klines or buddyinfo or pagetypeinfo or d.get('kill_oom_report')):
    sys.exit(0)


def fmt_kb(kb):
    if kb >= 1024 * 1024:
        return f'{kb / (1024 * 1024):.1f} GB ({kb} kB)'
    if kb >= 1024:
        return f'{kb / 1024:.1f} MB ({kb} kB)'
    return f'{kb} kB'


def strip_stamp(line):
    return re.sub(r'^\[\s*\d+\.\d+\]\s*', '', line).strip()


def parse_buddyinfo(text):
    zones = []
    for raw in text.splitlines():
        m = re.match(r'^(Node\s+\d+,\s+zone\s+\S+)\s+([\d\s]+)$', raw.strip())
        if not m:
            continue
        label = re.sub(r'\s+', ' ', m.group(1))
        counts = [int(x) for x in m.group(2).split()]
        orders = {i: c for i, c in enumerate(counts)}
        zones.append((label, orders))
    return zones


def parse_meminfo_zones(lines):
    zones = []
    for raw in lines:
        body = strip_stamp(raw)
        # show_free_areas prints "Node 0 Normal: 31*4kB (UME) ..." on NUMA
        # kernels and "Normal: 8*4kB (U) ..." on !CONFIG_NUMA ARM32/MIPS.
        m = re.match(r'^((?:Node\s+\d+,?\s+)?(?:zone\s+)?[A-Za-z][A-Za-z0-9_ ]*?):\s*(.+)$', body)
        if not m:
            continue
        pairs = re.findall(r'(\d+)\*(\d+)kB', m.group(2))
        if not pairs:
            continue
        label = re.sub(r'\s+', ' ', m.group(1)).strip()
        orders = {}
        for cnt_s, sz_s in pairs:
            sz = int(sz_s)
            if sz < 4 or (sz & (sz - 1)) != 0:
                continue
            order = int(round(math.log2(sz // 4)))
            orders[order] = orders.get(order, 0) + int(cnt_s)
        if orders:
            zones.append((label, orders))
    return zones


def render_zones(zones, req_orders):
    for label, orders in zones:
        total_kb = sum(cnt * (4 << o) for o, cnt in orders.items())
        nonzero = [o for o, cnt in orders.items() if cnt > 0]
        if nonzero:
            hi = max(nonzero)
            largest = f'{4 << hi} kB [order {hi}]'
        else:
            largest = '0 kB'
        print(f'  Zone: {label} (total free: {fmt_kb(total_kb)}, largest block: {largest})')
        max_o = max(list(orders.keys()) + list(req_orders) + [0])
        print('    order   block    blocks        free')
        for o in range(max_o + 1):
            cnt = orders.get(o, 0)
            blk = 4 << o
            free = cnt * blk
            mark = '  <-- requested' if o in req_orders else ''
            print(f'    {o:5d}  {blk:5d}kB  {cnt:8d}  {free:8d} kB{mark}')
        for ro in sorted(req_orders):
            ge_kb = sum(cnt * (4 << o) for o, cnt in orders.items() if o >= ro)
            lt_kb = total_kb - ge_kb
            pct = (100.0 * lt_kb / total_kb) if total_kb > 0 else 0.0
            print(
                f'    order={ro} ({4 << ro} kB): {ge_kb} kB free in >=order-{ro} '
                f'vs {lt_kb} kB in smaller blocks ({pct:.0f}% below)'
            )


print()
print('--- Kernel OOM / Memory Fragmentation ---')
src = klog.get('source', '?')
if src and src != '?':
    print(f'Kernel log source: {src}')

all_req_orders = set()

def render_report(rep):
    invoker = strip_stamp(rep[0]) if rep else ''
    req = set()
    for m in re.finditer(r'order=(\d+)', invoker):
        o = int(m.group(1))
        req.add(o)
        all_req_orders.add(o)
    print(f'  Invoker: {invoker}')

    # Call trace frames + kernel modules mentioned. Covers arm64/x86/MIPS
    # ("Call trace:"/"Call Trace:") and ARM32 ("Backtrace:" or bare
    # "[<addr>] (func) from [<addr>] ..." lines after Hardware name).
    trace = []
    modules = []
    in_trace = False
    before_meminfo = True
    for line in rep[1:]:
        body = strip_stamp(line)
        if body.startswith('Mem-Info:') or body.startswith('Tasks state'):
            in_trace = False
            before_meminfo = False
            continue
        if re.match(r'^(?:Call [Tt]race|Backtrace):', body):
            in_trace = True
            continue
        is_arm32_frame = before_meminfo and re.match(r'^\[<[0-9a-fA-F]+>\]', body)
        if in_trace or is_arm32_frame:
            if not body:
                in_trace = False
                continue
            trace.append(body)
            for mm in re.findall(r'\[([A-Za-z0-9_.-]+)\]', body):
                if mm not in modules:
                    modules.append(mm)
    if trace:
        mod_note = f' (modules: {", ".join(modules)})' if modules else ''
        print(f'  Call trace{mod_note}:')
        for frame in trace[:20]:
            print(f'    {frame}')
    else:
        print('  Call trace: (none found in report)')

    zones = parse_meminfo_zones(rep)
    if zones:
        print('  Free lists at OOM:')
        render_zones(zones, req)

    # Task table: "[  pid  ]  uid  tgid  total_vm  rss ... name"
    tasks = []
    for line in rep:
        body = strip_stamp(line)
        m = re.match(r'^\[\s*(\d+)\]\s+(.+)$', body)
        if not m:
            continue
        parts = m.group(2).split()
        if len(parts) < 5 or not parts[3].isdigit():
            continue
        tasks.append((int(parts[3]), int(m.group(1)), parts[-1]))
    if tasks:
        tasks.sort(key=lambda t: t[0], reverse=True)
        print('  Top processes by RSS:')
        for rss_pages, pid, name in tasks[:8]:
            rss_mb = rss_pages * 4.0 / 1024.0
            print(f'    pid={pid:<6d}  {rss_mb:6.1f} MB ({rss_pages} pages)  {name}')

    closers = []
    for line in rep[1:]:
        body = strip_stamp(line)
        low = body.lower()
        if (
            body.startswith('[helix] ')
            or 'oom-kill:' in low
            or 'killed process' in low
            or 'out of memory:' in low
            or 'out of memory and no killable' in low
            or 'skip killing the task' in low
            or 'is already exiting' in low
        ):
            closers.append(body)
    if closers:
        print('  Outcome:')
        for c in closers:
            print(f'    {c}')


saved = d.get('kill_oom_report') or []

if saved:
    print('OOM report saved by the watchdog at the kill (survives a reboot):')
    print()
    render_report(saved)
    print()

if reports:
    rm = klog.get('reports_matched', len(reports))
    rt = klog.get('reports_truncated', False)
    print(f'OOM Reports: {len(reports)} (matched={rm}, truncated={rt})')
    for idx, rep in enumerate(reports, 1):
        print()
        print(f'  [Report {idx}/{len(reports)}]')
        render_report(rep)
elif klines:
    print(f'Kernel kill/fault lines ({len(klines)}):')
    for line in klines[-15:]:
        print(f'  {line}')

if buddyinfo:
    print()
    print('  --- /proc/buddyinfo (at bundle time) ---')
    bzones = parse_buddyinfo(buddyinfo)
    if bzones:
        render_zones(bzones, all_req_orders)
    else:
        for line in buddyinfo.splitlines():
            print(f'  {line}')

if pagetypeinfo:
    print()
    if pagetypeinfo.startswith('skipped:'):
        print(f'Pagetypeinfo: {pagetypeinfo}')
    else:
        print('  --- /proc/pagetypeinfo ---')
        pt_lines = pagetypeinfo.splitlines()
        for line in pt_lines[:40]:
            print(f'  {line}')
        if len(pt_lines) > 40:
            print(f'  ... ({len(pt_lines) - 40} more lines)')
OOM_PY
        ;;
esac
