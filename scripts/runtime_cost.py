#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""What the app costs to run, in counts that repeat, and whether that may grow
(prestonbrown/helixscreen#2464).

  runtime_cost.py gate                     measure on the test host, then judge (land-gate)
  runtime_cost.py measure [--out F]        measure the binary of this tree, here
  runtime_cost.py judge F                  hold numbers measured anywhere to the ceilings (nightly)
  runtime_cost.py why PHASE [--against B]  which functions a phase's work and memory go to,
                                           or what they cost more than in B, another tree's
                                           build/bin/helix-screen
  runtime_cost.py trend [-n 20] [ROW...]   the kept numbers, newest first

WHAT IS MEASURED

Two headless apps on the mock printer, each driven through one fixed script (PHASES):
start, a tour of the main screens, the same tour again, idle, a print's start, a print
under a file name long enough to scroll. Each runs RUNS times side by side and every
number is the median, so one disturbed run changes nothing.

  heap_kb        memory in use at the end of the phase
  peak_kb        the most in use during it
  allocs         calls that took memory
  ui_work        million instructions on the main thread: layout, bindings, screen logic
  other_work     the same on every other thread: LVGL's drawing thread, file parsing,
                 and the mock printer
  redraw         tenths of a screen handed to the display
  frames         frames drawn
  kept_kb        second tour only: memory the second tour kept. The first one fills
                 caches; the second opens the same screens, so what it keeps is a leak

Heap and allocations come from a small library preloaded into the app
(tests/perf/cost_probe.c), LVGL's included, since it allocates through malloc.
Instructions come from the processor's own counter; where that cannot be opened
(GitHub's runners) those two rows are left out. Resident memory is printed and never
judged: it varies by more than what is worth catching.

THE LIMITS (tests/perf/runtime_cost_limits.tsv)

Growth, against the nearest commit of main measured on the same kind of machine with the
same compiler: over the limit it fails, unless the commits since then say why and how much
(growth_gate.py): `Memory: +500 KB, <reason>` or `Memory: +20000 allocations, <reason>`,
`Speed: +200 M instructions, <reason>`, or the same in `tenths of a screen` or `frames`. A line
answers for every phase that grew by up to its amount. kept_kb has no growth limit, only its ceiling. A ceiling per row, on every
machine: nothing passes one, and only Preston raises it, in a commit with
`Memory-ceiling:` or `Speed-ceiling: approved by Preston, <reason>`.

THE KEPT NUMBERS

git notes, one "<machine>/<phase>/<metric> <value>" line per number on the commit they were
measured on, under refs/notes/runtime-cost-local, never pushed (growth_gate.py, shared with
the package size gate).

Exit 0 within the limits, 1 over one, 2 when it cannot measure.
"""
from __future__ import annotations

import argparse
import contextlib
import ctypes
import json
import mmap
import os
import platform
import re
import shlex
import shutil
import statistics
import struct
import subprocess
import sys
import tempfile
import time
from bisect import bisect_right
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path[:0] = [str(ROOT / "scripts"), str(ROOT / "tests" / "ui")]
import growth_gate as gg  # noqa: E402
from growth_gate import CannotMeasure  # noqa: E402
from helix.app import HelixApp, HelixAppError, HelixCtlError  # noqa: E402

LIMITS = "tests/perf/runtime_cost_limits.tsv"
NOTES = "refs/notes/runtime-cost-local"
RESULT = "RUNTIME_COST "  # begins the line `measure` prints its numbers on
BINARY = ROOT / "build/bin/helix-screen"
PROBE = ROOT / "tests/perf/cost_probe.c"
RUNS = 5
SIZE = "800x480"
GCODE = ROOT / "assets/test_gcodes/3DBenchy.gcode"
# Longer than its label on Print Status, so the name scrolls for the whole print.
GCODE_NAME = "Delta_filament_barrel_base_Hyper_PLA_49m_overflowing_name.gcode"

# The tour: each panel, and what is opened from it and closed again. Not Connection: it
# reads the machine's socket list, a megabyte on a busy desktop.
TOUR = (
    ("print-select", ()),
    ("controls", ("btn_motion", "btn_bed_mesh", "btn_nozzle_temp")),
    ("filament", ("btn_manage_slots",)),
    ("settings", ("row_display", "row_sound")),
    ("advanced", ("row_print_history", "row_console", "row_macros")),
    ("home", ()),
)
# What each phase is called, and the seconds it lasts. A phase that finishes its script
# early waits, so timers fire as often in every run.
PHASES = {
    "start": ("starting up to the home screen", 10),
    "tour": ("opening and closing the main screens", 16),
    "tour_again": ("opening and closing the same screens a second time", 16),
    "idle": ("sitting idle on the home screen", 10),
    "print_start": ("starting up into a print", 25),
    "print": ("printing, on the print status screen", 20),
}
METRICS = {  # what a sentence calls it, unit, the line that answers for its growth
    "heap_kb": ("memory in use", "KB", "Memory"),
    "peak_kb": ("peak memory", "KB", "Memory"),
    "kept_kb": ("memory never given back", "KB", "Memory"),
    "allocs": ("memory allocations", "allocations", "Memory"),
    "ui_work": ("work on the UI thread", "M instructions", "Speed"),
    "other_work": ("work on the other threads", "M instructions", "Speed"),
    "redraw": ("drawing", "tenths of a screen", "Speed"),
    "frames": ("frames drawn", "frames", "Speed"),
}

PICTURES = "helix-cache/printer_images"  # in an app's work directory (HelixApp)

SYS_PIDFD_OPEN, SYS_PIDFD_GETFD = 434, 438
# struct totals, and struct site and SITES, in cost_probe.c
TOTALS = struct.Struct("6q")
PEAK_AT = 8
SITE = struct.Struct("Qq32Q")
SITES = 1 << 17


def log(text: str) -> None:
    print(f"{time.strftime('%H:%M:%S')} {text}", file=sys.stderr, flush=True)


# measuring

def build_probe(where: Path) -> Path:
    out = where / "cost_probe.so"
    compiler = shlex.split(os.environ.get("CC", "cc"))
    r = subprocess.run([*compiler, "-O2", "-shared", "-fPIC", "-o", out, PROBE],
                       capture_output=True, text=True)
    if r.returncode:
        raise CannotMeasure(f"{PROBE.name} does not compile:\n{r.stderr}")
    return out


class CountedApp:
    """The app with the probe loaded, and its totals at the end of each phase."""

    def __init__(self, binary: Path, probe: Path, work: Path, args: list[str],
                 ended=lambda phase, app: None, **env: str):
        self.ended = ended
        cost, config = work / "cost", work / "config"
        cost.write_bytes(bytes(mmap.PAGESIZE))
        config.mkdir()
        # Animations are what owners see, and most of what a print costs.
        (config / "settings-test.json").write_text(json.dumps(
            {"display": {"animations_enabled": True, "theme": "helixscreen"},
             "dark_mode": True, "sounds_enabled": False}))
        with open(cost, "r+b") as f:
            self.shared = mmap.mmap(f.fileno(), mmap.PAGESIZE)
        self.app = HelixApp(binary, work / "ctl.sock", work / "app.log", ["-s", SIZE, "--log-level=warn", *args], {
            "LD_PRELOAD": str(probe), "HELIX_COST_FILE": str(cost), "HELIX_HEADLESS": "1",
            "SDL_VIDEODRIVER": "dummy", "HELIX_HOT_RELOAD": "0", "HELIX_CONFIG_DIR": str(config),
            **env})
        self.counters: list[int] = []
        self.last: dict[str, float] = {}
        self.rows: dict[str, float] = {}
        self.late: list[str] = []

    def __enter__(self) -> "CountedApp":
        self.began = time.monotonic()
        self.app.start()
        libc = ctypes.CDLL(None, use_errno=True)
        pidfd = libc.syscall(SYS_PIDFD_OPEN, self.app.proc.pid, 0)
        for fd in TOTALS.unpack_from(self.shared)[4:]:
            mine = libc.syscall(SYS_PIDFD_GETFD, pidfd, ctypes.c_int(fd), 0) if fd > 0 else -1
            if mine >= 0:
                self.counters.append(mine)
        os.close(pidfd)
        return self

    def __exit__(self, *exc) -> None:
        for fd in self.counters:
            os.close(fd)
        self.app.stop()

    def end(self, phase: str) -> None:
        """Wait out the phase's time, then keep what it cost."""
        left = PHASES[phase][1] - (time.monotonic() - self.began)
        if left < 0:
            log(f"{phase} took {-left:.1f} s longer than its {PHASES[phase][1]} s")
            self.late.append(phase)
        time.sleep(max(0, left))
        self.ended(phase, self)
        live, peak, allocs = TOTALS.unpack_from(self.shared)[:3]
        if not allocs:
            raise CannotMeasure("the probe counted nothing: the app was not started with it")
        frames = self.app.ctl("perf")["frames"]
        now = {"allocs": allocs, "redraw": frames["flushed_screens"] * 10,
               "frames": frames["drawn"]}
        if len(self.counters) == 2:
            main, every = (int.from_bytes(os.read(fd, 8), "little") / 1e6 for fd in self.counters)
            now |= {"ui_work": main, "other_work": every - main}
        row = {k: v - self.last.get(k, 0) for k, v in now.items()}
        row |= {"heap_kb": live / 1024, "peak_kb": peak / 1024}
        if phase == "tour_again":
            row["kept_kb"] = live / 1024 - self.rows["tour/heap_kb"]
        statm = Path(f"/proc/{self.app.proc.pid}/statm").read_text().split()
        row["rss_kb"] = int(statm[1]) * mmap.PAGESIZE / 1024
        self.rows |= {f"{phase}/{k}": v for k, v in row.items()}
        self.last = now
        struct.pack_into("q", self.shared, PEAK_AT, live)
        self.began = time.monotonic()

    def tour(self) -> None:
        for panel, overlays in TOUR:
            self.app.navigate(panel)
            self.settle()
            for button in overlays:
                self.app.click(button)
                self.settle()
                if not self.app.current()["overlays"]:
                    raise CannotMeasure(f"{button} on {panel} opened nothing: update TOUR in "
                                        "scripts/runtime_cost.py")
                self.app.go_back()
                self.settle()

    def settle(self) -> None:
        self.app.wait_idle()
        time.sleep(0.35)  # the slide in or out


def run_screens(binary: Path, probe: Path, work: Path, *ended, **env) -> CountedApp:
    with CountedApp(binary, probe, work, [], *ended, **env) as c:
        c.end("start")
        for phase in ("tour", "tour_again"):
            c.tour()
            c.end(phase)
        c.end("idle")
    return c


def printing_app(binary: Path, probe: Path, work: Path, *ended, **env) -> CountedApp:
    (work / "gcode").mkdir()
    gcode = work / "gcode" / GCODE_NAME
    gcode.symlink_to(GCODE)
    return CountedApp(binary, probe, work, ["--sim-speed", "6", "--gcode-file", str(gcode)],
                      *ended, HELIX_MOCK_AUTO_PRINT="1", **env)


def scaled_pictures(binary: Path, probe: Path, work: Path) -> Path:
    """The app's cache of scaled printer pictures, filled by a print start nobody measures.
    Without it each run races its first draws against the job that fills it, and a print
    start's drawing lands 10% apart."""
    work.mkdir()
    with printing_app(binary, probe, work) as c:
        c.end("print_start")
    return work / PICTURES


def run_print(binary: Path, probe: Path, work: Path, *ended, **env) -> CountedApp:
    with printing_app(binary, probe, work, *ended, **env) as c:
        c.end("print_start")
        c.end("print")
        if "print_status_panel" not in c.app.current()["overlays"]:
            raise CannotMeasure("the mock print is not on the print status screen")
    return c


def measure(binary: Path, runs: int) -> tuple[dict[str, int], list[dict[str, float]]]:
    """The median of each row, and each run's own rows."""
    os.chdir(ROOT)  # the app finds ui_xml/ and assets/ from its cwd
    top = Path(tempfile.mkdtemp(prefix="hx-cost-", dir="/tmp"))
    try:
        probe = build_probe(top)

        def one(job):
            i, script = job
            work = top / f"{script.__name__}{i}"
            work.mkdir()
            shutil.copytree(pictures, work / PICTURES)
            return i, script(binary, probe, work)

        jobs = [(i, s) for i in range(runs) for s in (run_screens, run_print)]
        each: list[dict[str, float]] = [{} for _ in range(runs)]
        late: Counter = Counter()
        # HelixApp's notes would run into the line the numbers are printed on.
        with contextlib.redirect_stdout(sys.stderr), ThreadPoolExecutor(len(jobs)) as pool:
            pictures = scaled_pictures(binary, probe, top / "pictures")
            for i, app in pool.map(one, jobs):
                each[i] |= app.rows
                late.update(app.late)
    except (HelixAppError, HelixCtlError, OSError) as e:
        raise CannotMeasure(str(e)) from e
    finally:
        shutil.rmtree(top, ignore_errors=True)
    slow = [phase for phase, n in late.items() if n > runs / 2]
    if slow:
        raise CannotMeasure(f"most runs outlasted the time of {', '.join(slow)}, so they cover more "
                            "than the kept numbers do: the machine is too busy. Run it again")
    return {k: round(statistics.median(r[k] for r in each)) for k in each[0]}, each


def machine_kind(binary: Path, counted: bool) -> str:
    """Numbers are compared only between machines that agree on this."""
    made = subprocess.run(["readelf", "-p", ".comment", binary], capture_output=True, text=True)
    compilers = sorted(set(re.findall(r"\]\s+((?!mold)\S.*)", made.stdout)))
    if not compilers:
        raise CannotMeasure(f"{binary} does not say which compiler made it")
    cpu = ""
    if counted:  # libc picks its memcpy by processor
        cpu = re.search(r"model name\s*:\s*(.*)", Path("/proc/cpuinfo").read_text())[1]
    return "; ".join(filter(None, [platform.machine(), "glibc " + platform.libc_ver()[1], cpu,
                                   *compilers])).replace("/", "_")


def cmd_measure(args) -> int:
    rows, each = measure(Path(args.binary).absolute(), args.runs)
    counted = any(k.endswith("/ui_work") for k in rows)
    if not counted:
        log("no instruction counter here: the two work rows are left out")
    for k, v in rows.items():
        seen = [r[k] for r in each]
        log(f"  {k:24s} {v:>10,}   {min(seen):,.1f} to {max(seen):,.1f}")
    out = {"kind": machine_kind(Path(args.binary), counted), "rows": rows}
    if args.each:
        out["each"] = each
    if args.out:
        out["commit"] = gg.git("rev-parse", "HEAD").strip()
        Path(args.out).write_text(json.dumps(out))
    print(RESULT + json.dumps(out))
    return 0


# the verdict

def load(path: str) -> tuple[str, dict[str, int], str]:
    """The machine, the numbers, and the commit when `measure --out` wrote them."""
    found = [line for line in Path(path).read_text().splitlines() if '"kind"' in line]
    if not found:
        raise CannotMeasure(f"{path} holds no numbers")
    out = json.loads(found[-1].partition(RESULT)[2] or found[-1])
    return out["kind"], out["rows"], out.get("commit", "")


def judge(limits: gg.Judge, base: str, now: dict[str, int], was: dict[str, int]) -> None:
    """Fail `limits` for every row of `now` over its ceiling, or grown past its limit since `was`."""
    unexplained: dict[tuple[str, str], int] = {}
    print(f"  {'':32s}{'now':>12}{'at most':>12}   since main")
    for phase, (doing, _) in PHASES.items():
        for metric, (what, unit, key) in METRICS.items():
            row = f"{phase}/{metric}"
            if row not in now:
                continue
            value, most, old = now[row], limits.of(f"ceiling/{row}"), was.get(row)
            grew = value - old if old is not None else 0
            share = f"{grew / old:+.1%}" if old and metric != "kept_kb" else ""
            print(f"  {row:32s}{value:12,}{most:12,}   {share}")
            sentence = f"{doing.capitalize()}: {what}"
            if value > most:
                since = f"; main at {base[:10]} had {old:,}" if old is not None else ""
                limits.fail(f"{sentence} is over its ceiling: {value:,} {unit}, at most {most:,}"
                           f"{since} (ceiling/{row} in {LIMITS}).\n"
                           f"    No {key}: line passes a ceiling. "
                           "Only Preston raises one: ask, never edit it on your own.\n"
                           f"    Find the cause: scripts/runtime_cost.py why {phase}")
                continue
            if metric == "kept_kb":
                continue
            least = limits.of(f"growth/{metric}/least")
            roomy = value + max(value * limits.of("ceiling/margin_percent") // 100, least)
            # The test host and a desktop differ by up to 40% on a row and share its ceiling.
            if most > roomy * 1.5:
                print(f"! ceiling/{row} is loose. Lower it to {roomy} so the room does not fill "
                      "up again.")
            own = f"growth/{row}/percent"
            percent = limits.of(own if own in limits.limit else f"growth/{metric}/percent")
            if old is None or grew <= max(old * percent / 100, least):
                continue
            detail = (f"{sentence} grew by {grew:,} {unit} ({share}) since main at {base[:10]}: "
                      f"{old:,} to {value:,}, and {percent}% is the most for one landing.")
            allowed, lines = limits.allowed(key, unit)
            if grew <= allowed:
                print(f"→ {detail}\n    Allowed: {'; '.join(lines)}")
                continue
            limits.fail(f"{detail}\n    Find the cause: scripts/runtime_cost.py why {phase} "
                       "--against <main's build/bin/helix-screen>")
            unexplained[key, unit] = max(grew, unexplained.get((key, unit), 0))
    if unexplained:
        print("  If it is worth it, say so in a commit of this batch, with:")
    for (key, unit), grew in sorted(unexplained.items()):
        print(limits.ask(key, grew, unit))
    if unexplained:
        print(limits.landings())


def cmd_judge(args) -> int:
    """The ceilings alone: these numbers may come from a machine nothing was kept for."""
    _, rows, commit = load(args.file)
    gg.same_commit(commit)
    j = gg.Judge(LIMITS, ("Memory", "Speed"))
    judge(j, "", rows, {})
    return finish(j)


def judge_landing(path: str) -> int:
    """The ceilings, and the growth since main was last measured on this kind of machine."""
    kind, rows, _ = load(path)
    if "start/ui_work" not in rows:
        raise CannotMeasure("no instruction counter: the container needs CAP_PERFMON, a desktop "
                            "kernel.perf_event_paranoid of 2 or less")
    base, was = gg.baseline(NOTES, f"{kind}/")
    j = gg.Judge(LIMITS, ("Memory", "Speed"), base)
    print(f"What the app costs to run, on {kind}" + (f", against main at {base[:10]}:" if base else ":"))
    judge(j, base, rows, {k.removeprefix(f"{kind}/"): v for k, v in was.items()})
    if not base:
        gg.no_baseline(False, "this kind of machine")
    if not j.failed and gg.tree_clean():
        gg.write_note(NOTES, "HEAD", {f"{kind}/{k}": v for k, v in rows.items()})
    return finish(j)


def finish(j: gg.Judge) -> int:
    print("Runtime cost: " + ("FAIL" if j.failed else "within the limits"))
    return 1 if j.failed else 0


def cmd_gate(args) -> int:
    """Measure where the land gate runs the C++ tests, and judge here, where git is."""
    head = gg.git("rev-parse", "HEAD").strip()
    if os.environ.get("SWEEP_WHERE", "local") == "remote":
        host = os.environ.get("TEST_HOST_RUN") or str(ROOT / "scripts/test-host-run.sh")
        steps = [[host, "exec", "--", "make", "--no-print-directory"], [host, "runtime-cost"]]
    else:
        steps = [[sys.executable, __file__, "measure"]]
    for step in steps:
        said = []
        with subprocess.Popen(step, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              text=True, errors="replace") as p:
            for line in p.stdout:
                said.append(line)
                print(line, end="", flush=True)
        if p.returncode:
            raise CannotMeasure(f"{' '.join(step)} exited {p.returncode}")
    gg.same_commit(head)
    out = ROOT / "build/runtime-cost.txt"
    out.write_text("".join(said))
    return judge_landing(str(out))


def cmd_trend(args) -> int:
    cols = args.row or ["start/ui_work", "start/heap_kb", "tour_again/heap_kb", "idle/ui_work",
                        "print/ui_work", "print/heap_kb"]
    print("  ".join([f"{'commit':22s}", *cols]))
    for commit in gg.noted(NOTES)[:args.n]:
        rows = gg.read_note(NOTES, commit)
        for kind in sorted({k.rsplit("/", 2)[0] for k in rows}):
            day = gg.git("show", "-s", "--format=%cs", commit).strip()
            print("  ".join([f"{commit[:10]}  {day}", *(
                f"{rows.get(f'{kind}/{c}', '-'):>{len(c)}}" for c in cols)]))
    return 0


# why a phase costs what it does

def symbols(binary: Path) -> tuple[list[int], list[str]]:
    nm = subprocess.run(["nm", "-nC", "--defined-only", binary], capture_output=True, text=True)
    at, names = [], []
    for line in nm.stdout.splitlines():
        m = re.match(r"([0-9a-f]+) [tTwWuU] (.*)", line)
        if m:
            at.append(int(m[1], 16))
            names.append(re.sub(r"\(.*", "", m[2])[:60])
    return at, names


# Frames that say how memory was taken, not who took it.
PLUMBING = re.compile(r"std::|__gnu|operator new|nlohmann|lv_malloc|lv_realloc|lv_calloc|lv_zalloc|fmt::|_start$|main$|took$|malloc$|calloc$|realloc$")


def callers(binary: Path, before: bytes, after: bytes, base: int) -> Counter:
    """{call chain, innermost first: how much more it holds after the phase than before it}"""
    at, names = symbols(binary)
    out: Counter = Counter()
    for i in range(SITES):
        _, held, *pcs = SITE.unpack_from(after, i * SITE.size)
        grew = held - SITE.unpack_from(before, i * SITE.size)[1]
        if grew:
            known = (names[bisect_right(at, pc - base) - 1] for pc in pcs
                     if at[0] <= pc - base <= at[-1])
            out[tuple(dict.fromkeys(n for n in known if not PLUMBING.match(n)))] += grew
    return out


def profile(binary: Path, phase: str, top: Path) -> tuple[Counter, Counter]:
    """(CPU milliseconds by function, KB by callers) of one phase, from a run of its own each."""
    os.chdir(binary.parents[2] if (binary.parents[2] / "ui_xml").is_dir() else ROOT)
    top.mkdir()
    probe = build_probe(top)
    script = run_print if phase.startswith("print") else run_screens
    pictures = scaled_pictures(binary, probe, top / "pictures")

    def run(env: str) -> Counter:
        work = top / env
        work.mkdir()
        shutil.copytree(pictures, work / PICTURES)
        table = work / "table"
        table.write_bytes(bytes(SITES * SITE.size))
        seen, base = [table.read_bytes()], 0

        def ended(done: str, c: CountedApp) -> None:
            nonlocal base
            seen.append(table.read_bytes())
            base = int(Path(f"/proc/{c.app.proc.pid}/maps").read_text().split("-")[0], 16)
            if done == phase:
                kept.extend(seen[-2:])
        kept: list[bytes] = []
        script(binary, probe, work, ended, **{env: str(table)})
        return callers(binary, *kept, base)

    with ThreadPoolExecutor(2) as pool:
        samples, sites = pool.map(run, ("HELIX_COST_SAMPLES", "HELIX_COST_SITES"))
    work: Counter = Counter()
    for chain, n in samples.items():
        for name in chain:
            work[name] += n
    memory: Counter = Counter()
    for chain, n in sites.items():
        memory[" < ".join(chain[:6]) or "(a system library)"] += n / 1024
    return work, memory


def cmd_why(args) -> int:
    binary = Path(args.binary).absolute()
    if not binary.is_file():
        raise CannotMeasure(f"{binary} is not built: run make")
    top = Path(tempfile.mkdtemp(prefix="hx-why-", dir="/tmp"))
    try:
        found = profile(binary, args.phase, top / "this")
        if args.against:
            other = profile(Path(args.against).absolute(), args.phase, top / "other")
            for mine, theirs in zip(found, other):
                mine.subtract(theirs)
    finally:
        shutil.rmtree(top, ignore_errors=True)
    more = " more than there" if args.against else ""
    print(f"\n{PHASES[args.phase][0].capitalize()}.")
    for title, table in ((f"CPU milliseconds{more}, by function, what it calls included:", found[0]),
                         (f"KB kept at the end{more}, by who asked for it (< called by):", found[1])):
        print(f"\n{title}")
        for name, n in table.most_common(25):
            if n >= 1:
                print(f"  {n:>8,.0f}  {name}")
    return 0


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0],
                                 formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("measure")
    p.add_argument("--binary", default=str(BINARY))
    p.add_argument("--runs", type=int, default=RUNS)
    p.add_argument("--each", action="store_true", help="keep every run's numbers in the output")
    p.add_argument("--out")
    p.set_defaults(run=cmd_measure)
    p = sub.add_parser("judge")
    p.add_argument("file")
    p.set_defaults(run=cmd_judge)
    sub.add_parser("gate").set_defaults(run=cmd_gate)
    p = sub.add_parser("why")
    p.add_argument("phase", choices=PHASES)
    p.add_argument("--binary", default=str(BINARY))
    p.add_argument("--against", metavar="BINARY")
    p.set_defaults(run=cmd_why)
    p = sub.add_parser("trend")
    p.add_argument("row", nargs="*")
    p.add_argument("-n", type=int, default=20)
    p.set_defaults(run=cmd_trend)
    args = ap.parse_args(argv)
    try:
        return args.run(args)
    except CannotMeasure as e:
        print(f"✗ cannot measure: {e}")
        return 2


if __name__ == "__main__":
    sys.exit(main())
