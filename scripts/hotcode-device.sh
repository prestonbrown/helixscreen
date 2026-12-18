#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
#
# On-device half of hot-code ordering measurements (docs/devel/BUILD_SYSTEM.md,
# "Hot-code ordering"). Runs on the printer under BusyBox sh with python3, as root:
#
#   ssh root@printer 'sh -s <cmd> [args]' < scripts/hotcode-device.sh
#
#   snap                one record: helix-screen status, smaps_rollup, text RSS,
#                       meminfo, and klippy/moonraker major faults
#   refault             snap; clear_refs and MADV_PAGEOUT the text; text RSS at
#                       +1 s, +8 s, +120 s; snap. The steady-state number
#   trace SECS OUT      MADV_PAGEOUT the text and drop the binary from page cache,
#                       idle SECS, write the text segment's pagemap to OUT. Run it
#                       on a process started with read_ahead_kb=0 (ra-set), or
#                       readahead fills the window and every page looks touched
#   ra-get / ra-set KB  the boot device's read_ahead_kb
#   faults              one timestamped line of major faults and text RSS, for a
#                       long idle run sampled every few minutes
#
# Read-only for the printer: nothing here moves, heats or talks to Klipper; the
# only state it changes is our own process's page residency and read_ahead_kb,
# which `ra-set` puts back when the caller asks.

ts() { date '+%Y-%m-%dT%H:%M:%S%z'; }
P=$(pidof helix-screen | tr ' ' '\n' | head -n 1)
[ -n "$P" ] || { echo "$(ts) no helix-screen running" >&2; exit 1; }
SEG=$(grep -m1 ' r-xp .*helix-screen' /proc/"$P"/maps | cut -d' ' -f1)
A=${SEG%-*}; B=${SEG#*-}
KB=$(( (0x$B - 0x$A) / 1024 ))
BLK=${HOTCODE_BLOCK_DEV:-mmcblk0}

textrss() { awk -v s="$A" '$1 ~ "^"s"-" {f=1; next} f && /^Rss:/ {print $2; exit}' /proc/"$P"/smaps; }
majflt() { p=$(pgrep -f "$1" | head -n 1); [ -n "$p" ] && cut -d' ' -f12 /proc/"$p"/stat || echo -; }

pageout() {
  python3 - "$P" "$A" "$KB" <<'EOF'
import ctypes, sys
pid, start, kb = int(sys.argv[1]), int(sys.argv[2], 16), int(sys.argv[3])
libc = ctypes.CDLL(None, use_errno=True)
fd = libc.syscall(434, pid, 0)                       # pidfd_open
if fd < 0:
    sys.exit('pidfd_open errno %d' % ctypes.get_errno())
class Iov(ctypes.Structure):
    _fields_ = [('b', ctypes.c_void_p), ('l', ctypes.c_size_t)]
v = Iov(start, kb * 1024)
r = libc.syscall(440, fd, ctypes.byref(v), 1, 21, 0)  # process_madvise(MADV_PAGEOUT)
print('process_madvise', r, 'errno', ctypes.get_errno())
EOF
}

snap() {
  echo "### $(ts) pid=$P etime=$(( $(cut -d' ' -f1 /proc/uptime | cut -d. -f1) - $(cut -d' ' -f22 /proc/"$P"/stat) / 100 ))s exe_md5=$(md5sum /proc/"$P"/exe | cut -c1-12)"
  grep -E '^(VmRSS|RssAnon|RssFile|RssShmem|VmSwap|VmHWM|Threads):' /proc/"$P"/status | tr -s ' \t' ' ' | tr '\n' ';'; echo
  grep -E '^(Rss|Pss|Referenced|Anonymous|Swap):' /proc/"$P"/smaps_rollup | tr -s ' \t' ' ' | tr '\n' ';'; echo
  echo "text: $SEG rss=$(textrss)"
  grep -E '^(MemTotal|MemFree|MemAvailable|Cached|SwapFree|AnonPages|Mapped):' /proc/meminfo | tr -s ' ' | tr '\n' ';'; echo
  echo "majflt: klippy=$(majflt klippy) moonraker=$(majflt moonraker) helix=$(cut -d' ' -f12 /proc/"$P"/stat)"
}

case "$1" in
  snap) snap ;;
  refault)
    snap
    echo 1 > /proc/"$P"/clear_refs
    echo "$(ts) $(pageout)"
    echo "$(ts) after pageout: text=$(textrss)"
    sleep 1;   echo "$(ts) +1s: text=$(textrss)"
    sleep 7;   echo "$(ts) +8s: text=$(textrss)"
    sleep 112; echo "$(ts) +120s: text=$(textrss)"
    snap ;;
  trace)
    SECS=$2; OUT=$3
    if [ -z "$SECS" ] || [ -z "$OUT" ]; then echo "usage: trace SECS OUT" >&2; exit 2; fi
    echo "$(ts) read_ahead_kb=$(cat /sys/block/"$BLK"/queue/read_ahead_kb) text=$(textrss)"
    echo "$(ts) $(pageout)"
    python3 -c "import os, sys; fd = os.open(sys.argv[1], os.O_RDONLY); os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)" "/proc/$P/exe"
    echo "$(ts) dropped from page cache, text=$(textrss); idle $SECS s"
    sleep "$SECS"
    python3 - "$P" "$A" "$B" "$OUT" <<'EOF'
import struct, sys
pid, a, b, out = int(sys.argv[1]), int(sys.argv[2], 16), int(sys.argv[3], 16), sys.argv[4]
n = (b - a) // 4096
with open('/proc/%d/pagemap' % pid, 'rb') as f:
    f.seek((a >> 12) * 8)
    d = f.read(n * 8)
open(out, 'wb').write(d)
print('pages', n, 'present', sum(1 for i in range(n) if struct.unpack_from('<Q', d, i * 8)[0] >> 63),
      'seg_start', '%x' % a)
EOF
    echo "$(ts) text=$(textrss)" ;;
  ra-get) cat /sys/block/"$BLK"/queue/read_ahead_kb ;;
  ra-set) echo "$2" > /sys/block/"$BLK"/queue/read_ahead_kb && echo "$(ts) read_ahead_kb=$(cat /sys/block/"$BLK"/queue/read_ahead_kb)" ;;
  faults)
    echo "$(ts) majflt klippy=$(majflt klippy) moonraker=$(majflt moonraker) helix=$(cut -d' ' -f12 /proc/"$P"/stat) text=$(textrss) $(grep -E '^(pgmajfault|pswpin|workingset_refault_file) ' /proc/vmstat | tr '\n' ' ')$(grep MemAvailable /proc/meminfo | tr -s ' ')" ;;
  *) echo "usage: $0 snap|refault|trace SECS OUT|ra-get|ra-set KB|faults" >&2; exit 2 ;;
esac
