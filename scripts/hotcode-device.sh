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
  trap '' HUP PIPE
  python3 - "$P" "$A" "$KB" <<'EOF'
import ctypes, os, signal, sys, time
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
# Kernels before 5.10 (the K1 series runs 4.4) have no process_madvise. PTRACE_ATTACH
# stops every thread the app has when the session lists them (one started later runs
# on); the main thread, usually interrupted in its sleep, runs one
# madvise(MADV_DONTNEED) over the text from the syscall instruction it stopped after,
# then gets its registers back set up the way the kernel restarts an interrupted call.
# The page cache drop happens while those threads are still stopped, so they map no
# page back (with its fault-around neighbors) in between.
#
# A tracer that dies outright leaves each thread as it stopped. At an attach stop that
# is harmless: the threads keep the SIGSTOP, and the SIGCONT the shell sends (and the
# guard it starts) resumes them. A thread left in a syscall stop gets no signal (the
# stop's code, 0x85 with TRACESYSGOOD, is no valid signal on MIPS; the K1C confirms it,
# with and without TRACESYSGOOD) and runs on with the registers it holds. Between the
# injecting SETREGS and the restoring one that means madvise runs and its 0 comes back
# as the interrupted call's result, with no restart. The injection only interrupts a
# sleep, poll, epoll wait or futex wait, where an early 0 reads as a timeout or a
# spurious wakeup the app already handles. SIGHUP/SIGTERM/SIGPIPE/SIGINT and a deadline
# end the session through the cleanup below at the next wait; only SIGKILL inside those
# few milliseconds can cut the interrupted call short.
libc.ptrace.restype = ctypes.c_long
libc.ptrace.argtypes = [ctypes.c_long, ctypes.c_long, ctypes.c_void_p, ctypes.c_void_p]
PEEKTEXT, CONT, ATTACH, DETACH, GETREGS, SETREGS, SYSCALL, SETOPTIONS = 1, 7, 16, 17, 12, 13, 24, 0x4200
V0, A0, A1, A2, A3, R26, EPC = 2, 4, 5, 6, 7, 26, 34   # indexes into struct user_pt_regs
RESTART_CODES = (512, 513, 514)                        # ERESTARTSYS, ERESTARTNOINTR, ERESTARTNOHAND
RESTART_BLOCK = 516                                    # ERESTART_RESTARTBLOCK
NR_MADVISE, NR_RESTART_SYSCALL, NR_TGKILL = base + 218, base + 253, base + 266
WAITS = {base + n for n in (166, 265,                  # nanosleep, clock_nanosleep
                            188, 302,                  # poll, ppoll
                            250, 313,                  # epoll_wait, epoll_pwait
                            238)}                      # futex
DEADLINE_S, CLEANUP_S, TRIES = 20, 5, 20
SYSCALL_STOP = signal.SIGTRAP | 0x80
GUARD_S = DEADLINE_S + CLEANUP_S + 5
# SIGCONT from outside this session too, once the session is surely over: a killed
# session (ssh drop, SIGKILL of the process group) never reaches the shell's kill -CONT.
# A running app ignores the SIGCONT; a thread still traced reports it as a stop and the
# tracer passes it on, so the guard is safe whenever it fires.
if os.fork() == 0:
    os.setsid()
    devnull = os.open(os.devnull, os.O_RDWR)
    for f in (0, 1, 2):
        os.dup2(devnull, f)
    os.execlp('sh', 'sh', '-c', 'sleep %d; kill -CONT %d' % (GUARD_S, pid))
# The abort signals stay blocked for the whole session and are read only where the
# tracer waits for a stop, so none can land between reaping a stop and recording it.
ABORT_SIGNALS = {signal.SIGHUP, signal.SIGTERM, signal.SIGINT, signal.SIGPIPE}
class Abort(Exception):
    pass
for s in ABORT_SIGNALS:
    signal.signal(s, lambda *_: None)                  # caught, not ignored: blocked, it stays pending
signal.pthread_sigmask(signal.SIG_BLOCK, ABORT_SIGNALS)
deadline, cleaning = time.monotonic() + DEADLINE_S, False
def wait_stop(tid):
    """Reap tid's next stop. Abort on a pending abort signal (not while cleaning up) or the deadline."""
    while True:
        t, st = os.waitpid(tid, 0x40000000 | os.WNOHANG)   # __WALL
        if t:
            if not os.WIFSTOPPED(st):
                sys.exit('helix-screen left during ptrace: status %#x' % st)
            return os.WSTOPSIG(st)
        pending = signal.sigpending() & ABORT_SIGNALS
        if pending and not cleaning:
            raise Abort('signal %s' % ', '.join(str(int(x)) for x in pending))
        if time.monotonic() > deadline:
            raise Abort('deadline')
        time.sleep(0.001)
def pt(req, tid, addr=0, data=0):
    ctypes.set_errno(0)
    r = libc.ptrace(req, tid, addr, data)
    e = ctypes.get_errno()
    if e and (r == -1 or req == PEEKTEXT):
        raise OSError(e, 'ptrace %d: %s' % (req, os.strerror(e)))
    return r & 0xffffffff
Regs = ctypes.c_uint64 * 38                            # regs[32], lo, hi, epc, badvaddr, status, cause
def getregs():
    r = Regs()
    pt(GETREGS, pid, 0, ctypes.addressof(r))
    return r
def setregs(r):
    pt(SETREGS, pid, 0, ctypes.addressof(r))
def with_regs(r, changes):
    n = Regs(*r)
    for i, v in changes:
        n[i] = v & 0xffffffff
    return n
held = []                                              # attached threads
running = False                                        # the main thread runs under us
at = None                                              # the main thread's stop: 'attach', 'handler', 'entry', 'exit', 'parked'
orig = back = None                                     # its registers at attach, and as they go back
def wait_main():
    """Wait for the main thread's next stop and return its signal."""
    global running
    sig = wait_stop(pid)
    running = False
    return sig
def resume(req, sig=0):
    global running
    pt(req, pid, 0, sig)
    running = True
def to_syscall_stop():
    """Run the main thread to its next syscall stop, passing any signal on."""
    global at
    resume(SYSCALL)
    sig = wait_main()
    while sig != SYSCALL_STOP:
        if sig != signal.SIGSTOP and at == 'attach':
            at = 'handler'                             # its handler runs before the injected call
        resume(SYSCALL, 0 if sig == signal.SIGSTOP else sig)
        sig = wait_main()
def to_madvise_entry(epc):
    """Run the main thread to the injected madvise's entry stop.

    A signal passed on before it runs a handler on the injected registers, and the
    handler's own syscalls stop first. The injected entry is the one stop with madvise's
    number in v0 at our syscall instruction: an exit stop there carries a return value."""
    global at
    to_syscall_stop()
    r = getregs()
    while (r[V0] & 0xffffffff, r[EPC] & 0xffffffff) != (NR_MADVISE, epc):
        at = 'handler'
        to_syscall_stop()
        r = getregs()
    at = 'entry'
def park():
    """Move the main thread from a syscall stop to a SIGSTOP stop, where losing us is harmless."""
    global at
    libc.syscall(NR_TGKILL, pid, pid, signal.SIGSTOP)
    resume(CONT)
    sig = wait_main()
    while sig != signal.SIGSTOP:
        resume(CONT, 0 if sig == SYSCALL_STOP else sig)
        sig = wait_main()
    at = 'parked'
def attach(t):
    try:
        pt(ATTACH, t)
    except OSError:
        return None                                    # the thread ended
    held.append(t)
    sig = wait_stop(t)
    while sig != signal.SIGSTOP:                       # deliver what came first, wait for our stop
        pt(CONT, t, 0, sig)
        sig = wait_stop(t)
    return sig
def detach_all():
    for t in reversed(held):
        try:
            pt(DETACH, t)
        except (Abort, OSError):
            pass
    del held[:]
rc = 1
try:
    for attempt in range(TRIES):
        if attach(pid) is None:
            sys.exit('helix-screen is gone')
        at, r = 'attach', getregs()
        epc = r[EPC] & 0xffffffff
        # Inject only where the thread stopped right after a syscall instruction, inside
        # a wait (usually its sleep) whose restart the kernel left to us.
        if r[0] & 0xffffffff in WAITS and pt(PEEKTEXT, pid, epc - 4) & 0xfc00003f == 0x0c:
            orig = r
            break
        detach_all()
        time.sleep(0.05)
    if orig is None:
        sys.exit('ptrace: the main thread never stopped inside a wait')
    pt(SETOPTIONS, pid, 0, 1)                          # PTRACE_O_TRACESYSGOOD
    for t in sorted(int(t) for t in os.listdir('/proc/%d/task' % pid) if int(t) != pid):
        attach(t)
    v0 = orig[V0] & 0xffffffff
    if v0 in RESTART_CODES:                            # what the kernel's do_signal would do
        back = with_regs(orig, ((0, 0), (V0, orig[0]), (A3, orig[R26]), (EPC, epc - 4)))
    elif v0 == RESTART_BLOCK:
        back = with_regs(orig, ((0, 0), (V0, NR_RESTART_SYSCALL), (A3, orig[R26]), (EPC, epc - 4)))
    else:
        back = with_regs(orig, ((0, 0),))
    setregs(with_regs(orig, ((0, 0), (V0, NR_MADVISE), (A0, start), (A1, kb * 1024),
                             (A2, 4), (A3, 0), (EPC, epc - 4))))   # madvise(start, len, MADV_DONTNEED)
    to_madvise_entry(epc)
    to_syscall_stop(); at = 'exit'
    res = getregs()
    setregs(back); back = None
    park()
    drop()
    err = res[A3] & 0xffffffff
    print('ptrace madvise', res[V0] & 0xffffffff, 'error' if err else 'ok', 'threads stopped', len(held))
    rc = 1 if err else 0
except Abort as e:
    print('ptrace session ended early:', e, file=sys.stderr)
finally:
    deadline, cleaning = time.monotonic() + CLEANUP_S, True
    try:
        if back is not None:                           # registers still rewritten: put them back
            if running:
                libc.syscall(NR_TGKILL, pid, pid, signal.SIGSTOP)
                if wait_main() == SYSCALL_STOP and at != 'handler':
                    at = 'exit' if at == 'entry' else 'entry'
            if at == 'handler':
                # The injected registers sit in the handler's signal frame. Left alone,
                # the handler returns into madvise, and the interrupted call returns 0.
                print('ptrace: a signal handler holds the injected call; madvise runs when it returns',
                      file=sys.stderr)
                rc = 1
            else:
                while at == 'entry':                   # restoring at madvise's entry reruns it on app values
                    to_syscall_stop(); at = 'exit'
                setregs(back)
    except (Abort, OSError) as e:
        print('ptrace: registers not restored:', e, file=sys.stderr)
        rc = 1
    detach_all()                                       # PTRACE_DETACH with no signal clears any stop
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
