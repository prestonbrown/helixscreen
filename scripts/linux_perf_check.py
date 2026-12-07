#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Main-thread instruction counts and binary size of a Linux build, against a baseline
(prestonbrown/helixscreen#2217).

CPU percent on a printer is the number users feel, but it is noisy and needs the printer.
Instructions retired by the main thread, where LVGL runs, over a fixed window of a
scripted mock scenario are stable to a few percent run to run, so a nightly can watch
them. Each scenario starts a fresh headless `--test` instance with its own config dir and
socket, waits for it to settle, confirms the screen it is meant to sit on, and counts:

  print-status        mock print (HELIX_MOCK_AUTO_PRINT) on Print Status, animations off
  print-status-anim   the same with animations on
  home-idle           no print, on Home, animations on

Counters:
  perf       hardware `instructions:u` per thread through perf_event_open, with no
             slowdown. Needs a PMU the kernel exposes and perf_event_paranoid <= 2.
  callgrind  valgrind's callgrind, instrumenting only the window. Deterministic per
             instruction but tens of times slower, so the work in a window is only the
             same as a native run while the instrumented process keeps up; each result
             records the process CPU share and the frames drawn so a saturated run is
             visible as one.
  auto       perf when a counter opens, else callgrind.

Sizes: text+data (as `size` counts them) of each --size ELF binary, and the plain byte
count of each --file-size file (a release zip), as TARGET=PATH, against the baseline's
per-target bytes.

Run by .github/workflows/nightly.yml (perf-size job), and by hand:
  scripts/linux_perf_check.py --binary build/bin/helix-screen --scenario print-status
  scripts/linux_perf_check.py --binary build/bin/helix-screen --scenario all --runs 3 \\
      --size native=build/bin/helix-screen --out /tmp/perf.json

The baseline is tests/perf/linux_baseline.json. In "warn" mode a result over its
tolerance prints a warning and exits 0; in "enforce" mode it exits 1 naming the scenario.
Exit 2 when a scenario cannot be measured (the app died, the screen never appeared, no
counter works). Raise a baseline in the commit that justifies the growth.
"""
from __future__ import annotations

import argparse
import ctypes
import glob
import json
import os
import platform
import re
import shutil
import signal
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
DEFAULT_BASELINE = REPO / "tests" / "perf" / "linux_baseline.json"
GCODE = REPO / "assets" / "test_gcodes" / "3DBenchy.gcode"
# A file name longer than its label starts the scroll animation, the cost the
# animations-on case exists to include.
GCODE_NAME = "Delta_filament_barrel_base_Hyper_PLA_49m_overflowing_name.gcode"

SCENARIOS = {
    "print-status": {"print": True, "animations": False, "overlay": "print_status_panel"},
    "print-status-anim": {"print": True, "animations": True, "overlay": "print_status_panel"},
    "home-idle": {"print": False, "animations": True, "panel": "home"},
}
PRESET = "ad5m"
RESOLUTION = "800x480"
SIM_SPEED = "3"
SATURATED_CPU_PCT = 85

# perf_event_open ABI: syscall numbers and the leading perf_event_attr fields.
PERF_SYSCALL = {"x86_64": 298, "aarch64": 241, "armv7l": 364, "riscv64": 241}
PERF_TYPE_HARDWARE = 0
PERF_COUNT_HW_INSTRUCTIONS = 1
PERF_ATTR_SIZE = 128
ATTR_DISABLED = 1 << 0
ATTR_EXCLUDE_KERNEL = 1 << 5
ATTR_EXCLUDE_HV = 1 << 6
PERF_EVENT_IOC_ENABLE = 0x2400


def log(msg: str) -> None:
    print(f"{time.strftime('%H:%M:%S')} {msg}", file=sys.stderr, flush=True)


# --------------------------------------------------------------------------- counters

class PerfCounters:
    """User-space instruction counters on every current thread of one process."""

    def __init__(self, pid: int):
        self.pid = pid
        self.fds: dict[int, int] = {}
        libc = ctypes.CDLL(None, use_errno=True)
        self._syscall = libc.syscall
        self._ioctl = libc.ioctl
        nr = PERF_SYSCALL.get(platform.machine())
        if nr is None:
            raise OSError(f"no perf_event_open syscall number for {platform.machine()}")
        for tid in sorted(int(t) for t in os.listdir(f"/proc/{pid}/task")):
            fd = self._open(nr, tid)
            if fd >= 0:
                self.fds[tid] = fd
        if pid not in self.fds:
            self.close()
            raise OSError(f"perf_event_open on the main thread failed (errno {ctypes.get_errno()})")

    def _open(self, nr: int, tid: int) -> int:
        attr = bytearray(PERF_ATTR_SIZE)
        attr[0:4] = PERF_TYPE_HARDWARE.to_bytes(4, "little")
        attr[4:8] = PERF_ATTR_SIZE.to_bytes(4, "little")
        attr[8:16] = PERF_COUNT_HW_INSTRUCTIONS.to_bytes(8, "little")
        flags = ATTR_DISABLED | ATTR_EXCLUDE_KERNEL | ATTR_EXCLUDE_HV
        attr[40:48] = flags.to_bytes(8, "little")
        buf = (ctypes.c_char * PERF_ATTR_SIZE).from_buffer(attr)
        return self._syscall(nr, buf, tid, -1, -1, ctypes.c_ulong(0))

    def start(self) -> None:
        for fd in self.fds.values():
            self._ioctl(fd, PERF_EVENT_IOC_ENABLE, 0)

    def read(self) -> dict[int, int]:
        out = {}
        for tid, fd in self.fds.items():
            raw = os.read(fd, 8)
            out[tid] = int.from_bytes(raw, "little") if len(raw) == 8 else 0
        return out

    def close(self) -> None:
        for fd in self.fds.values():
            os.close(fd)
        self.fds = {}


def perf_available() -> bool:
    """Whether a hardware instruction counter opens on this process."""
    try:
        PerfCounters(os.getpid()).close()
        return True
    except OSError:
        return False


def parse_callgrind_totals(path: str) -> int:
    """Instructions (Ir, the first event) from a callgrind dump's totals or summary line."""
    total = None
    with open(path, errors="replace") as fh:
        for line in fh:
            m = re.match(r"^(totals|summary):\s+(\d+)", line)
            if m:
                total = int(m.group(2))
    if total is None:
        raise ValueError(f"{path}: no totals line")
    return total


def callgrind_thread_totals(files: list[str]) -> dict[int, int]:
    """Instructions per valgrind thread number (1 is the main thread) across dump files.

    With --separate-threads=yes each thread's dump ends in -NN; a dump without the
    suffix is the whole process and is filed under thread 0.
    """
    out: dict[int, int] = {}
    for path in files:
        m = re.search(r"-(\d+)$", path)
        tid = int(m.group(1)) if m else 0
        out[tid] = out.get(tid, 0) + parse_callgrind_totals(path)
    return out


# --------------------------------------------------------------------------- the app

def ctl(binary: str, sock: str, *args: str, timeout: float = 30) -> str:
    try:
        r = subprocess.run([binary, "ctl", "-s", sock, *args], capture_output=True,
                           text=True, timeout=timeout)
        return r.stdout
    except subprocess.TimeoutExpired:
        return ""


def ctl_json(binary: str, sock: str, *args: str) -> dict:
    out = ctl(binary, sock, *args)
    try:
        return json.loads(out)
    except ValueError:
        return {}


def on_expected_screen(current: dict, spec: dict) -> bool:
    if "overlay" in spec:
        return spec["overlay"] in (current.get("overlays") or [])
    return current.get("panel") == spec["panel"] and not current.get("overlays")


def stop(proc: subprocess.Popen, grace: float = 15) -> None:
    if proc.poll() is not None:
        return
    proc.send_signal(signal.SIGTERM)
    try:
        proc.wait(timeout=grace)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def merge(dst: dict, src: dict) -> None:
    for k, v in src.items():
        if isinstance(v, dict) and isinstance(dst.get(k), dict):
            merge(dst[k], v)
        else:
            dst[k] = v


def apply_settings(path: Path, preset: str, animations: bool) -> None:
    """Fold a preset and the animation preference into the settings the first boot wrote."""
    data = json.loads(path.read_text())
    printer = data.setdefault("printers", {}).setdefault("default", {})
    if preset:
        p = json.loads((REPO / "assets" / "config" / "presets" / f"{preset}.json").read_text())
        merge(printer, p.get("printer", {}))
        merge(data.setdefault("display", {}), p.get("display", {}))
        printer["preset"] = preset
    data.setdefault("display", {})["animations_enabled"] = animations
    path.write_text(json.dumps(data, indent=2))


def app_env(cfg: Path) -> dict:
    env = dict(os.environ)
    env.update(HELIX_HEADLESS="1", SDL_VIDEODRIVER="dummy", HELIX_HOT_RELOAD="0",
               HELIX_CONFIG_DIR=str(cfg))
    env.pop("HELIX_MOCK_AUTO_PRINT", None)
    return env


def app_root(binary: str, root: str | None) -> Path:
    """The tree the app runs from: it loads ui_xml/ and assets/ relative to its cwd."""
    if root:
        return Path(root)
    guess = Path(binary).resolve().parents[2]
    return guess if (guess / "ui_xml").is_dir() else REPO


def first_boot(binary: str, work: Path, cfg: Path, cwd: Path) -> Path:
    """Boot once natively so the app writes its own settings file, then stop it."""
    sock = str(work / "boot.sock")
    with open(work / "boot.log", "w") as logf:
        proc = subprocess.Popen([binary, "--test", "-s", RESOLUTION, "--remote-socket", sock,
                                 "--log-level=warn"], env=app_env(cfg), stdout=logf, cwd=cwd,
                                stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
    deadline = time.monotonic() + 60
    while time.monotonic() < deadline and proc.poll() is None:
        if ctl_json(binary, sock, "current").get("panel"):
            break
        time.sleep(1)
    stop(proc)
    found = sorted(cfg.glob("settings*.json"))
    if not found:
        raise RuntimeError(f"first boot wrote no settings file in {cfg}")
    return found[0]


def early_exit_report(scenario: str, code: int, log_path: Path, lines: int = 12) -> str:
    """Why a scenario could not be measured, ending with the app's last log lines: on a CI
    runner the log is gone with the run, so the message is all that explains it."""
    try:
        tail = log_path.read_text(errors="replace").splitlines()[-lines:]
    except OSError:
        tail = []
    msg = f"{scenario}: the app exited {code} before the window"
    if tail:
        msg += f"; {log_path.name} ends:\n" + "\n".join(f"  {line}" for line in tail)
    return msg


def proc_cpu_ticks(pid: int) -> int:
    with open(f"/proc/{pid}/stat") as fh:
        fields = fh.read().rsplit(")", 1)[1].split()
    return int(fields[11]) + int(fields[12])


def measure_once(binary: str, scenario: str, counter: str, settle: float, window: float,
                 work: Path, cwd: Path) -> dict:
    spec = SCENARIOS[scenario]
    cfg = work / "cfg"
    cfg.mkdir(parents=True)
    binary = str(Path(binary).resolve())
    settings = first_boot(binary, work, cfg, cwd)
    apply_settings(settings, PRESET, spec["animations"])
    sock = str(work / "app.sock")
    args = ["--test", "-s", RESOLUTION, "--sim-speed", SIM_SPEED, "--remote-socket", sock,
            "--log-level=warn"]
    env = app_env(cfg)
    if spec["print"]:
        gdir = work / "gc"
        gdir.mkdir()
        (gdir / GCODE_NAME).symlink_to(GCODE)
        args += ["--gcode-file", str(gdir / GCODE_NAME)]
        env["HELIX_MOCK_AUTO_PRINT"] = "1"
    cmd = [binary, *args]
    cg_out = work / "cg.out"
    if counter == "callgrind":
        cmd = ["valgrind", "--tool=callgrind", "--instr-atstart=no", "--separate-threads=yes",
               f"--callgrind-out-file={cg_out}", "--dump-line=no", "--dump-instr=no",
               "--vgdb=yes", *cmd]
    with open(work / "app.log", "w") as logf:
        proc = subprocess.Popen(cmd, env=env, stdout=logf, cwd=cwd, stderr=subprocess.STDOUT,
                                stdin=subprocess.DEVNULL, start_new_session=True)
    log(f"{scenario}: pid {proc.pid} ({counter}), settling {settle:.0f} s")
    try:
        time.sleep(settle)
        if proc.poll() is not None:
            raise RuntimeError(early_exit_report(scenario, proc.returncode, work / "app.log"))
        current = ctl_json(binary, sock, "current")
        if not on_expected_screen(current, spec):
            raise RuntimeError(f"{scenario}: not on the expected screen: {current}")
        perf0 = ctl_json(binary, sock, "perf").get("frames", {})
        ticks0 = proc_cpu_ticks(proc.pid)
        t0 = time.monotonic()
        if counter == "perf":
            counters = PerfCounters(proc.pid)
            counters.start()
            time.sleep(window)
            per_thread = counters.read()
            counters.close()
            main = per_thread.get(proc.pid, 0)
        else:
            subprocess.run(["callgrind_control", "-i", "on", str(proc.pid)],
                           capture_output=True, timeout=120, check=True)
            time.sleep(window)
            subprocess.run(["callgrind_control", "-d", str(proc.pid)],
                           capture_output=True, timeout=300, check=True)
            dumps = [p for p in glob.glob(f"{cg_out}*") if re.search(r"\.\d+-\d+$", p)]
            per_thread = callgrind_thread_totals(dumps)
            main = per_thread.get(1, 0)
        elapsed = time.monotonic() - t0
        ticks1 = proc_cpu_ticks(proc.pid)
        perf1 = ctl_json(binary, sock, "perf").get("frames", {})
    finally:
        stop(proc)
    if not main:
        raise RuntimeError(f"{scenario}: no main-thread count ({counter})")
    hz = os.sysconf("SC_CLK_TCK")
    frames = perf1.get("drawn", 0) - perf0.get("drawn", 0)
    cpu_pct = round((ticks1 - ticks0) / hz / elapsed * 100, 1)
    # Valgrind runs every thread on one core: near 100% it was falling behind the
    # wall-clock work, and the window holds less of it than a native run would.
    if counter == "callgrind" and cpu_pct > SATURATED_CPU_PCT:
        log(f"{scenario}: WARNING callgrind process at {cpu_pct}% of a core; the count is low")
    return {
        "main_instructions": main,
        "process_instructions": sum(per_thread.values()),
        "frames_drawn": frames,
        "cpu_pct": cpu_pct,
        "window_s": round(elapsed, 1),
    }


def measure(binary: str, scenario: str, counter: str, runs: int, settle: float,
            window: float, keep: bool, cwd: Path) -> dict:
    samples = []
    for i in range(runs):
        work = Path(tempfile.mkdtemp(prefix=f"helix-perf-{scenario}-"))
        try:
            s = measure_once(binary, scenario, counter, settle, window, work, cwd)
        finally:
            if not keep:
                shutil.rmtree(work, ignore_errors=True)
            else:
                log(f"{scenario}: run {i + 1} files kept in {work}")
        log(f"{scenario}: run {i + 1}/{runs} main {s['main_instructions'] / 1e6:.1f}M "
            f"process {s['process_instructions'] / 1e6:.1f}M frames {s['frames_drawn']} "
            f"cpu {s['cpu_pct']}%")
        samples.append(s)
    mains = [s["main_instructions"] for s in samples]
    return {
        "counter": counter,
        "median": int(statistics.median(mains)),
        "spread_pct": round((max(mains) - min(mains)) / statistics.median(mains) * 100, 1)
        if statistics.median(mains) else 0.0,
        "samples": samples,
    }


SHF_WRITE = 0x1
SHF_ALLOC = 0x2
SHT_NOBITS = 8


def text_data_bytes(binary: str) -> int:
    """text + data as `size` (Berkeley format) counts them, read from the ELF section headers.

    Every allocated section that is not writable is text (code and read-only data); every
    allocated, writable section with file contents is data; .bss and other NOBITS sections
    are neither. Parsing the headers here reads a MIPS or ARM binary on any host, where the
    host's `size` may not know the target.
    """
    import struct
    with open(binary, "rb") as fh:
        ident = fh.read(16)
        if ident[:4] != b"\x7fELF":
            raise ValueError(f"{binary}: not an ELF file")
        is64 = ident[4] == 2
        end = "<" if ident[5] == 1 else ">"
        if is64:
            fh.seek(0x28)
            shoff, = struct.unpack(end + "Q", fh.read(8))
            fh.seek(0x3A)
        else:
            fh.seek(0x20)
            shoff, = struct.unpack(end + "I", fh.read(4))
            fh.seek(0x2E)
        shentsize, shnum = struct.unpack(end + "HH", fh.read(4))
        total = 0
        for i in range(shnum):
            fh.seek(shoff + i * shentsize)
            raw = fh.read(shentsize)
            if is64:
                _, sh_type, flags, _, _, size = struct.unpack(end + "IIQQQQ", raw[:40])
            else:
                _, sh_type, flags, _, _, size = struct.unpack(end + "IIIIII", raw[:24])
            if not flags & SHF_ALLOC:
                continue
            if flags & SHF_WRITE and sh_type == SHT_NOBITS:
                continue
            total += size
    return total


# --------------------------------------------------------------------------- the verdict

def compare(results: dict, baseline: dict) -> list[dict]:
    """Each measured number against its baseline: status ok, over or unbaselined."""
    findings = []
    instr = baseline.get("instructions", {})
    tol = float(instr.get("tolerance_pct", 10))
    for name, r in results.get("scenarios", {}).items():
        entry = instr.get("scenarios", {}).get(name, {})
        base = entry.get(r["counter"])
        limit = float(entry.get("tolerance_pct", tol))
        f = {"kind": "instructions", "name": name, "counter": r["counter"],
             "value": r["median"], "baseline": base}
        if not base:
            f["status"] = "unbaselined"
        else:
            f["delta_pct"] = round((r["median"] - base) / base * 100, 1)
            f["status"] = "over" if f["delta_pct"] > limit else "ok"
            f["limit"] = f"+{limit:g}%"
        findings.append(f)
    size = baseline.get("size", {})
    tol_kb = int(size.get("tolerance_kb", 256))
    for target, value in results.get("sizes", {}).items():
        base = size.get("targets", {}).get(target)
        f = {"kind": "size", "name": target, "value": value, "baseline": base}
        if not base:
            f["status"] = "unbaselined"
        else:
            f["delta_kb"] = round((value - base) / 1024, 1)
            f["status"] = "over" if f["delta_kb"] > tol_kb else "ok"
            f["limit"] = f"+{tol_kb} KB"
        findings.append(f)
    return findings


def describe(f: dict) -> str:
    if f["kind"] == "instructions":
        what = f"{f['name']} main-thread instructions ({f['counter']}) {f['value'] / 1e6:.1f}M"
        base = f"baseline {f['baseline'] / 1e6:.1f}M, {f['delta_pct']:+.1f}%" \
            if f["baseline"] else "no baseline"
    else:
        what = f"{f['name']} size {f['value'] / 1024:.0f} KB"
        base = f"baseline {f['baseline'] / 1024:.0f} KB, {f['delta_kb']:+.1f} KB" \
            if f["baseline"] else "no baseline"
    limit = f", limit {f['limit']}" if f.get("limit") else ""
    return f"{f['status'].upper():11s} {what} ({base}{limit})"


def markdown(findings: list[dict], mode: str) -> str:
    lines = [f"### Linux perf and size ({mode} mode)", "", "| Status | Result |", "|---|---|"]
    lines += [f"| {f['status']} | {describe(f)[12:]} |" for f in findings]
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--binary", help="helix-screen to run (needs ctl and --test)")
    ap.add_argument("--scenario", action="append", default=[],
                    help=f"{', '.join(SCENARIOS)} or all; repeatable")
    ap.add_argument("--counter", choices=["auto", "perf", "callgrind"], default="auto")
    ap.add_argument("--runs", type=int, default=1)
    ap.add_argument("--settle", type=float, default=None,
                    help="seconds before the window (40 native, 120 under callgrind)")
    ap.add_argument("--window", type=float, default=30.0)
    ap.add_argument("--size", action="append", default=[], metavar="TARGET=PATH",
                    help="a binary whose text+data is checked against the baseline target")
    ap.add_argument("--file-size", action="append", default=[], metavar="TARGET=PATH",
                    help="a file (a release zip) whose byte count is checked the same way")
    ap.add_argument("--baseline", default=str(DEFAULT_BASELINE))
    ap.add_argument("--out", help="write the results and findings as JSON here")
    ap.add_argument("--markdown", help="append a results table here (a job summary)")
    ap.add_argument("--root", help="tree the app runs from (default: the binary's, else this one)")
    ap.add_argument("--keep", action="store_true", help="keep each run's config and logs")
    args = ap.parse_args(argv)

    scenarios = list(SCENARIOS) if "all" in args.scenario else args.scenario
    for s in scenarios:
        if s not in SCENARIOS:
            ap.error(f"unknown scenario {s}")
    if scenarios and not args.binary:
        ap.error("--scenario needs --binary")

    results: dict = {"scenarios": {}, "sizes": {}, "preset": PRESET,
                     "resolution": RESOLUTION, "sim_speed": SIM_SPEED}
    for specs, read in ((args.size, text_data_bytes), (args.file_size, os.path.getsize)):
        for spec in specs:
            target, _, path = spec.partition("=")
            if not path:
                ap.error(f"wants TARGET=PATH, got {spec}")
            try:
                results["sizes"][target] = read(path)
            except (OSError, ValueError) as e:
                log(f"cannot size {target}: {e}")
                return 2

    counter = args.counter
    if scenarios and counter == "auto":
        counter = "perf" if perf_available() else "callgrind"
        log(f"counter: {counter}")
    if scenarios and counter == "callgrind" and not shutil.which("callgrind_control"):
        log("callgrind_control not found: install valgrind")
        return 2
    settle = args.settle if args.settle is not None else (40 if counter == "perf" else 120)
    try:
        for s in scenarios:
            results["scenarios"][s] = measure(args.binary, s, counter, args.runs, settle,
                                              args.window, args.keep, app_root(args.binary, args.root))
    except (RuntimeError, OSError, ValueError, subprocess.SubprocessError) as e:
        log(f"cannot measure: {e}")
        return 2

    baseline = json.loads(Path(args.baseline).read_text())
    mode = baseline.get("mode", "warn")
    findings = compare(results, baseline)
    for f in findings:
        print(describe(f))
        if f["status"] == "over":
            level = "error" if mode == "enforce" else "warning"
            print(f"::{level}::{describe(f)}")
    if args.out:
        Path(args.out).write_text(json.dumps({"results": results, "findings": findings,
                                              "mode": mode}, indent=2) + "\n")
    if args.markdown:
        with open(args.markdown, "a") as fh:
            fh.write(markdown(findings, mode))
    over = any(f["status"] == "over" for f in findings)
    return 1 if over and mode == "enforce" else 0


if __name__ == "__main__":
    sys.exit(main())
