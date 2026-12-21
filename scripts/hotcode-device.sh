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
#   refault             snap; clear_refs, page the text out and drop it from page
#                       cache; text RSS at +1 s, +8 s, +120 s; snap. The steady state
#   trace SECS OUT      page the text out and drop the binary from page cache,
#                       idle SECS, write the text segment's pagemap to OUT. Run it
#                       on a process started with read_ahead_kb=0 (ra-set), or
#                       readahead fills the window and every page looks touched
#   ra-get / ra-set KB  the boot device's read_ahead_kb
#   faults              one timestamped line of major faults and text RSS, for a
#                       long idle run sampled every few minutes
#
# Paging out uses process_madvise(MADV_PAGEOUT) where the kernel has it (5.10+). MIPS
# kernels without it (the K1 series, 4.4) need HOTCODE_PTRACE=1: madvise(MADV_DONTNEED)
# then runs inside the app under ptrace, which stops every thread for a few milliseconds
# and rewrites the main thread's registers for one syscall. Never during a print: that
# path refuses unless Moonraker (HOTCODE_MOONRAKER, default http://127.0.0.1:7125)
# answers with a print_stats state other than printing or paused.
#
# Nothing here moves, heats or talks to Klipper. It changes our own process's page
# residency and read_ahead_kb (which `ra-set` puts back when the caller asks), and the
# ptrace path briefly stops and edits the running helix-screen.

ts() { date '+%Y-%m-%dT%H:%M:%S%z'; }
BLK=${HOTCODE_BLOCK_DEV:-mmcblk0}
# read_ahead_kb is set before the app starts: a running app keeps the value it opened with.
case "$1" in
  ra-get) cat /sys/block/"$BLK"/queue/read_ahead_kb; exit ;;
  ra-set) echo "$2" > /sys/block/"$BLK"/queue/read_ahead_kb && echo "$(ts) read_ahead_kb=$(cat /sys/block/"$BLK"/queue/read_ahead_kb)"; exit ;;
esac
P=$(pidof helix-screen | tr ' ' '\n' | head -n 1)
[ -n "$P" ] || { echo "$(ts) no helix-screen running" >&2; exit 1; }
SEG=$(grep -m1 ' r-xp .*helix-screen' /proc/"$P"/maps | cut -d' ' -f1)
A=${SEG%-*}; B=${SEG#*-}
KB=$(( (0x$B - 0x$A) / 1024 ))

# Kernels without CONFIG_PROC_PAGE_MONITOR (the Creator 5 Pro) have no smaps: text is "-"
# there, and RssFile in `faults` is the nearest figure (the binary is the only big file map).
textrss() { [ -r /proc/"$P"/smaps ] || { echo -; return; }; awk -v s="$A" '$1 ~ "^"s"-" {f=1; next} f && /^Rss:/ {print $2; exit}' /proc/"$P"/smaps; }
majflt() { p=$(pgrep -f "$1" | head -n 1); [ -n "$p" ] && cut -d' ' -f12 /proc/"$p"/stat || echo -; }

# Page the text out and drop the binary's unmapped pages from page cache.
pageout() {
  python3 - "$P" "$A" "$KB" <<'EOF'
import ctypes, os, signal, sys
pid, start, kb = int(sys.argv[1]), int(sys.argv[2], 16), int(sys.argv[3])
libc = ctypes.CDLL(None, use_errno=True)
mips = os.uname().machine.startswith('mips')
base = 4000 if mips else 0                             # o32 numbers start at 4000
def drop():
    fd = os.open('/proc/%d/exe' % pid, os.O_RDONLY)
    os.posix_fadvise(fd, 0, 0, os.POSIX_FADV_DONTNEED)
    os.close(fd)
fd = libc.syscall(base + 434, pid, 0)                  # pidfd_open
if fd >= 0:
    class Iov(ctypes.Structure):
        _fields_ = [('b', ctypes.c_void_p), ('l', ctypes.c_size_t)]
    v = Iov(start, kb * 1024)
    r = libc.syscall(base + 440, fd, ctypes.byref(v), 1, 21, 0)  # process_madvise(MADV_PAGEOUT)
    e = ctypes.get_errno()
    if r >= 0:
        drop()
        print('process_madvise', r)
        sys.exit(0)
    # MIPS kernels 5.3-5.9 have pidfd_open but no process_madvise: those take the ptrace path.
    if not (mips and e == 38):                         # ENOSYS
        sys.exit('process_madvise failed: errno %d' % e)
elif not mips:
    sys.exit('pidfd_open errno %d' % ctypes.get_errno())
if os.environ.get('HOTCODE_PTRACE') != '1':
    sys.exit('no process_madvise on this kernel; HOTCODE_PTRACE=1 pages out under ptrace '
             '(stops helix-screen for milliseconds; never during a print)')
import json, urllib.request
url = os.environ.get('HOTCODE_MOONRAKER', 'http://127.0.0.1:7125')
try:
    with urllib.request.urlopen(url + '/printer/objects/query?print_stats=state', timeout=5) as r:
        state = json.load(r)['result']['status']['print_stats']['state']
except Exception as e:
    sys.exit('ptrace refused: print state unknown (%s)' % e)
if state in ('printing', 'paused'):
    sys.exit('ptrace refused: the printer is %s' % state)
# Kernels before 5.10 (the K1 series runs 4.4) have no process_madvise. Once one of the
# main thread's syscalls returns, every other thread is stopped under ptrace, that syscall
# instruction runs again as madvise(MADV_DONTNEED) on the text, and every register goes
# back. The page cache drop happens while all threads are still stopped, so nothing maps
# a page back (with its fault-around neighbors) in between. The other threads are attached
# only then: one stopped early could hold a lock the main thread waits on, and the main
# thread would never reach a syscall exit.
#
# A deadline and SIGHUP/SIGTERM/SIGPIPE/SIGINT end the session through the cleanup below;
# the shell resumes the app with SIGCONT after python exits, however it exits.
libc.ptrace.restype = ctypes.c_long
libc.ptrace.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p]
PEEKTEXT, PEEKUSER, POKEUSER, CONT, ATTACH, DETACH, SYSCALL, SETOPTIONS = 1, 3, 6, 7, 16, 17, 24, 0x4200
PC = 64
REGS = [i for i in range(1, 32) if i not in (26, 27)] + [PC, 67, 68]   # GPRs, pc, hi, lo
DEADLINE_S, CLEANUP_S = 20, 5
class Abort(Exception):
    pass
def on_signal(signum, frame):
    raise Abort('signal %d' % signum)
for s in (signal.SIGALRM, signal.SIGHUP, signal.SIGTERM, signal.SIGPIPE, signal.SIGINT):
    signal.signal(s, on_signal)
def pt(req, tid, addr=0, data=0):
    ctypes.set_errno(0)
    r = libc.ptrace(req, tid, addr, data)
    e = ctypes.get_errno()
    if e and (r == -1 or req in (PEEKTEXT, PEEKUSER)):
        raise OSError(e, 'ptrace %d: %s' % (req, os.strerror(e)))
    return r & 0xffffffff
held, saved, syscall_stop, inside, running = [], None, signal.SIGTRAP | 0x80, False, False
injected = False
def go(req, data=0):
    global running
    pt(req, pid, 0, data)
    running = True
def stop(tid):
    global running
    st = os.waitpid(tid, 0x40000000)[1]                # __WALL
    if not os.WIFSTOPPED(st):
        sys.exit('helix-screen thread %d left during ptrace: status %#x' % (tid, st))
    if tid == pid:
        running = False
    return os.WSTOPSIG(st)
def next_syscall_stop(deliver=0):
    """Run the main thread to its next syscall entry or exit stop, passing on any signal."""
    global inside
    while True:
        go(SYSCALL, deliver)
        sig = stop(pid)
        if sig == syscall_stop:
            inside = not inside
            return
        deliver = 0 if sig == signal.SIGSTOP else sig  # our attach and cleanup stops end here
def attach(t):
    try:
        pt(ATTACH, t)
    except OSError:
        return                                         # the thread ended
    held.append(t)
    sig = stop(t)
    while t != pid and sig != signal.SIGSTOP:          # deliver what came first, wait for our stop
        pt(CONT, t, 0, sig)
        sig = stop(t)
    return sig
rc = 1
signal.alarm(DEADLINE_S)
try:
    first = attach(pid)
    if first is None:
        sys.exit('helix-screen is gone')
    pt(SETOPTIONS, pid, 0, 1)                          # PTRACE_O_TRACESYSGOOD
    deliver = 0 if first == signal.SIGSTOP else first
    for _ in range(2000):
        next_syscall_stop(deliver)
        deliver = 0
        if inside:
            continue
        pc = pt(PEEKUSER, pid, PC)
        if pt(PEEKUSER, pid, 7) and pt(PEEKUSER, pid, 2) in (512, 513, 514, 516):
            continue                                   # -ERESTART*: the kernel reruns it
        if pt(PEEKTEXT, pid, pc - 4) & 0xfc00003f != 0x0c:  # the instruction before pc is syscall
            continue
        saved = {r: pt(PEEKUSER, pid, r) for r in REGS}
        break
    if saved is None:
        sys.exit('ptrace: no syscall returned')
    for t in sorted(int(t) for t in os.listdir('/proc/%d/task' % pid) if int(t) != pid):
        attach(t)
    for r, v in ((2, base + 218), (4, start), (5, kb * 1024), (6, 4), (7, 0), (PC, pc - 4)):
        pt(POKEUSER, pid, r, v)                        # madvise(start, len, MADV_DONTNEED)
    injected = True
    next_syscall_stop()                                # madvise's entry
    next_syscall_stop()                                # and its exit
    res, err = pt(PEEKUSER, pid, 2), pt(PEEKUSER, pid, 7)
    drop()
    print('ptrace madvise', res, 'error' if err else 'ok', 'threads stopped', len(held))
    rc = 1 if err else 0
except Abort as e:
    print('ptrace session ended early:', e, file=sys.stderr)
finally:
    signal.alarm(CLEANUP_S)
    try:
        if running and pid in held:                    # stop the main thread again to restore it
            libc.syscall(base + 266, pid, pid, signal.SIGSTOP)   # tgkill
            if stop(pid) == syscall_stop:              # it reached a syscall stop first
                inside = not inside
        # Registers restored at madvise's entry stop would rerun it with the app's own
        # arguments: finish it first (it only drops our text), then restore at its exit.
        while injected and inside:
            next_syscall_stop()
        for r, v in (saved or {}).items():
            pt(POKEUSER, pid, r, v)
    except (Abort, OSError) as e:
        print('ptrace: registers not restored:', e, file=sys.stderr)
        rc = 1
    for t in held:
        try:
            pt(DETACH, t)
        except (Abort, OSError):
            pass
    signal.alarm(0)
sys.exit(rc)
EOF
  rc=$?
  # A tracer that dies while attached leaves threads in the SIGSTOP the attach sent.
  kill -CONT "$P" 2>/dev/null
  return $rc
}

# Twice: whatever the app maps again while the first round runs, the second drops.
# A failed pageout ends the command: a trace of text still mapped reads as all touched.
coldtext() {
  for round in 1 2; do
    out=$(pageout) || { echo "$(ts) pageout failed (round $round): $out" >&2; exit 1; }
    echo "$(ts) $out"
  done
}

snap() {
  echo "### $(ts) pid=$P etime=$(( $(cut -d' ' -f1 /proc/uptime | cut -d. -f1) - $(cut -d' ' -f22 /proc/"$P"/stat) / 100 ))s exe_md5=$(md5sum /proc/"$P"/exe | cut -c1-12)"
  grep -E '^(VmRSS|RssAnon|RssFile|RssShmem|VmSwap|VmHWM|Threads):' /proc/"$P"/status | tr -s ' \t' ' ' | tr '\n' ';'; echo
  [ -r /proc/"$P"/smaps_rollup ] && { grep -E '^(Rss|Pss|Referenced|Anonymous|Swap):' /proc/"$P"/smaps_rollup | tr -s ' \t' ' ' | tr '\n' ';'; echo; }
  echo "text: $SEG rss=$(textrss)"
  grep -E '^(MemTotal|MemFree|MemAvailable|Cached|SwapFree|AnonPages|Mapped):' /proc/meminfo | tr -s ' ' | tr '\n' ';'; echo
  echo "majflt: klippy=$(majflt klippy) moonraker=$(majflt moonraker) helix=$(cut -d' ' -f12 /proc/"$P"/stat)"
}

case "$1" in
  snap) snap ;;
  refault)
    snap
    echo 1 > /proc/"$P"/clear_refs
    coldtext
    echo "$(ts) after pageout: text=$(textrss)"
    sleep 1;   echo "$(ts) +1s: text=$(textrss)"
    sleep 7;   echo "$(ts) +8s: text=$(textrss)"
    sleep 112; echo "$(ts) +120s: text=$(textrss)"
    snap ;;
  trace)
    SECS=$2; OUT=$3
    if [ -z "$SECS" ] || [ -z "$OUT" ]; then echo "usage: trace SECS OUT" >&2; exit 2; fi
    echo "$(ts) read_ahead_kb=$(cat /sys/block/"$BLK"/queue/read_ahead_kb) text=$(textrss)"
    coldtext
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
  faults)
    echo "$(ts) majflt klippy=$(majflt klippy) moonraker=$(majflt moonraker) helix=$(cut -d' ' -f12 /proc/"$P"/stat) text=$(textrss) $(grep -E '^(RssAnon|RssFile):' /proc/"$P"/status | tr -s ' \t' ' ' | tr '\n' ' ')$(grep -E '^(pgmajfault|pswpin|workingset_refault_file) ' /proc/vmstat | tr '\n' ' ')$(grep MemAvailable /proc/meminfo | tr -s ' ')" ;;
  *) echo "usage: $0 snap|refault|trace SECS OUT|ra-get|ra-set KB|faults" >&2; exit 2 ;;
esac
