# SPDX-License-Identifier: GPL-3.0-or-later
"""Klipper companions: Klipper-side modules the plugin installs.

Some features need code in Klipper's own process, which only a klippy extras
module can provide (an MCU's commands, the motion queue). The plugin ships
those modules under klippy/ and copies them into <klipper_path>/klippy/extras/,
with each one's config section in <config>/helix_companions/<name>.cfg. The
installer adds a single [include helix_companions/*.cfg] to printer.cfg; an
empty glob is legal in Klipper, so with no companions the printer boots as
before.

A copy, never a link into the install folder: an older HelixScreen installed
over this one, or a folder that is moved or deleted, would leave the link
dangling and Klipper refusing to start. A copy keeps loading, and does nothing
until the app sends it a command. A link found in its place is replaced.

A section naming a module that is missing stops Klipper from booting, so a
module goes in before its section and its section comes out before it. When
Klipper did stop on one of our sections (a firmware update can replace the
extras directory), the module is put back, or its section taken out when this
plugin folder does not ship the module, and Klipper restarted: the one restart
the plugin sends unasked, and never during a job.
"""

from __future__ import annotations

import asyncio
import json
import logging
import os
import re
import shutil
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Dict, Iterable, List, Optional, Sequence, Set, Tuple

import helix_config
import helix_gcode_reader
import helix_printer_cfg

COMPANIONS_FEATURE = "klipper_companions"
COMPANIONS_FEATURE_VERSION = 1
INCLUDE_DIR = "helix_companions"
INCLUDE_MARKER = "# Added by HelixScreen: loads the Klipper modules HelixPrint features install"
INCLUDE_LINE = "[include helix_companions/*.cfg]"
# The module files this plugin put into Klipper's extras, so an uninstall can
# take them away without knowing where Klipper lives. An older HelixScreen
# reads it too, so its name and shape stay.
LINKS_FILE = ".links.json"

Action = Tuple[str, ...]


@dataclass(frozen=True)
class Companion:
    name: str
    files: Tuple[str, ...]
    feature: str
    # Installed only on a printer with at least one of these Klipper objects.
    needs_any: Tuple[str, ...]
    # The feature's unavailability reason on a printer with none of them.
    missing_reason: str
    version: int


COMPANIONS: Tuple[Companion, ...] = (
    Companion(
        name="helix_pa_gauge",
        files=("helix_pa_gauge.py", "helix_pa_fit.py"),
        feature="pa_gauge",
        needs_any=("prtouch_v3", "load_cell", "load_cell_probe"),
        missing_reason="no_force_sensor",
        version=1,
    ),
    Companion(
        name="helix_lane_pa",
        files=("helix_lane_pa.py", "helix_lane_pa_providers.py"),
        feature="lane_pa",
        needs_any=("AFC", "mmu", "toolchanger", "box", "ace"),
        missing_reason="no_lane_backend",
        version=1,
    ),
)


def _ours_stopped_klipper(error: str, c: Companion) -> bool:
    """Whether Klipper stopped on this companion's section: the module is
    absent, or is there and cannot be imported (Kalico finds a dangling link by
    its name; any Klipper stops on a companion file missing beside another)."""
    if ("'%s'" % c.name) in error and "not a valid config section" in error:
        return True
    modules = "|".join(re.escape(os.path.splitext(f)[0]) for f in c.files)
    return re.search(r"No module named '(?:[\w.]+\.)?(?:%s)'" % modules, error) is not None


def plan_actions(
    companions: Iterable[Companion],
    *,
    enabled: Set[str],
    objects: Optional[Sequence[str]],
    installed: Dict[str, Dict[str, bool]],
    klipper_path: Optional[str],
    klippy_error: str,
    job_active: bool,
) -> List[Action]:
    """What to do now. `objects` is Klipper's object list, None while Klippy
    is not ready. `installed[name]` is installed_state's answer."""
    actions: List[Action] = []
    repaired = False
    for c in companions:
        state = installed.get(c.name, {})
        present = state.get("files") or state.get("cfg")
        if klipper_path is None:
            if c.feature in enabled:
                actions.append(("unavailable", c.name, "klipper_path_unknown"))
            continue
        bundled = state.get("bundled", True)
        if klippy_error and _ours_stopped_klipper(klippy_error, c):
            actions.append(("install" if bundled else "remove", c.name))
            repaired = True
            continue
        if not bundled and state.get("cfg") and not state.get("files"):
            # Klipper's next start would stop on this section.
            actions.append(("remove", c.name))
            continue
        # The same bytes in another form, so there is nothing for a restart to load.
        convert = bundled and state.get("linked") and state.get("cfg") and state.get("current")
        if objects is None:
            if convert:
                actions.append(("install", c.name))
            continue
        has_hardware = any(o in objects for o in c.needs_any)
        wanted = c.feature in enabled and has_hardware
        if wanted and not bundled:
            # A Moonraker still running this plugin after its folder was replaced
            # by a version without the module: what is installed keeps working.
            actions.append(("unavailable", c.name, "module_missing"))
        elif wanted and not (state.get("files") and state.get("cfg") and state.get("current")):
            actions += [("install", c.name), ("restart_pending", c.name)]
        elif wanted and convert:
            actions.append(("install", c.name))
        elif not wanted and present:
            actions += [("remove", c.name), ("restart_pending", c.name)]
        if not has_hardware:
            actions.append(("unavailable", c.name, c.missing_reason))
    if repaired and not job_active:
        actions.append(("restart",))
    return actions


# --- the files --------------------------------------------------------------

class RealFs:
    def copy(self, src: str, dst: str) -> None:
        """Whole or not at all, readable to a Klipper running as another user.
        A link at `dst` is replaced, never written through."""
        helix_gcode_reader.atomic_write_bytes(dst, Path(src).read_bytes(), mode=0o644)

    def write(self, path: str, text: str) -> None:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        tmp = path + ".helix-tmp"
        with open(tmp, "w") as f:
            f.write(text)
        os.replace(tmp, path)

    def remove(self, path: str) -> None:
        if os.path.lexists(path):
            os.remove(path)


def extras_dir(klipper_path: str) -> str:
    return os.path.join(klipper_path, "klippy", "extras")


def section_path(c: Companion, config_dir: str) -> str:
    return os.path.join(config_dir, INCLUDE_DIR, c.name + ".cfg")


def section_text(c: Companion) -> str:
    return "[%s]\n# Managed by the HelixPrint plugin (%s feature). Removed with it.\n" % (
        c.name, c.feature)


def install(c: Companion, fs: Any, *, plugin_dir: str, klipper_path: str, config_dir: str) -> None:
    """Module files first, then the section that loads them."""
    for name in c.files:
        fs.copy(os.path.join(plugin_dir, "klippy", name),
                os.path.join(extras_dir(klipper_path), name))
    fs.write(section_path(c, config_dir), section_text(c))


def remove(c: Companion, fs: Any, *, klipper_path: str, config_dir: str) -> None:
    """The section first, so Klipper never reads one whose module is gone."""
    fs.remove(section_path(c, config_dir))
    for name in c.files:
        fs.remove(os.path.join(extras_dir(klipper_path), name))


def ensure_include(config_dir: str, job_active: bool = False, now: Optional[float] = None,
                   firmware_managed: bool = False) -> Optional[helix_printer_cfg.IncludeAdd]:
    """Add the include to printer.cfg (backed up first). The change made, or
    None when nothing was written. A change that rewrites Klipper's SAVE_CONFIG
    block waits for the job to end (the next sync retries), keeps a
    timestamped backup, and is skipped when the block cannot be read; its
    `message()` says Klipper must restart before any SAVE_CONFIG. Under
    firmware management printer.cfg is never touched."""
    if firmware_managed:
        return None
    cfg = Path(config_dir) / "printer.cfg"
    text = read_text(cfg)
    added = helix_printer_cfg.plan_include(text, INCLUDE_MARKER, INCLUDE_LINE)
    if added.repair.error:
        logging.warning("HelixPrint: companion include skipped, SAVE_CONFIG block unreadable: %s",
                        added.repair.error)
        return None
    if added.text is None:
        return None
    if added.edits_block and job_active:
        logging.info("HelixPrint: companion include repair waits for the job to end")
        return None
    try:
        helix_printer_cfg.write_checked(cfg, text, added.text, added.edits_block,
                                        time.time() if now is None else now)
    except helix_printer_cfg.PrinterCfgMoved:
        logging.info("HelixPrint: printer.cfg moved during the companion include edit")
        return None
    return added


def lane_backend_objects(objects: List[str], status: Dict[str, Any]) -> List[str]:
    """`objects` without a `box` whose status never names the loaded lane: stock
    Creality firmware has a `box` too, and no lane companion can follow it."""
    box = status.get("box")
    if isinstance(box, dict) and "loaded_slot" not in box:
        return [o for o in objects if o != "box"]
    return objects


def include_present(config_dir: str) -> bool:
    """Whether printer.cfg already includes the companion sections."""
    try:
        text = read_text(Path(config_dir) / "printer.cfg")
    except (OSError, UnicodeDecodeError):
        return False
    added = helix_printer_cfg.plan_include(text, INCLUDE_MARKER, INCLUDE_LINE)
    return not added.repair.error and added.text is None


PENDING_MARKER = ".helix_restart_pending"


def _marker_path(config_dir: str) -> Path:
    return Path(config_dir) / PENDING_MARKER


def write_pending_marker(config_dir: str, message: str) -> None:
    """Record that Klipper holds an older SAVE_CONFIG block than printer.cfg
    until it restarts, where a Moonraker restart cannot lose it. A flag only:
    what Klipper must hold is read from printer.cfg when it is checked, so a
    hand edit or a SAVE_CONFIG before the restart cannot strand it."""
    helix_gcode_reader.atomic_write_text(str(_marker_path(config_dir)),
                                         json.dumps({"message": message}))


def read_pending_marker(config_dir: str) -> Optional[str]:
    """The message of a pending restart, or None."""
    try:
        record = json.loads(_marker_path(config_dir).read_text())
    except (OSError, ValueError):
        return None
    message = record.get("message") if isinstance(record, dict) else None
    return message if isinstance(message, str) and message else None


def block_loaded(expected: Dict[str, Dict[str, str]], config: Any) -> bool:
    """Whether Klipper's loaded config (configfile's `config`) carries every
    value of printer.cfg's SAVE_CONFIG block: it then read the file, not the
    block it held before."""
    if not isinstance(config, dict):
        return False
    for section, options in expected.items():
        loaded = config.get(section)
        if not isinstance(loaded, dict):
            return False
        for option, value in options.items():
            if str(loaded.get(option, "")).strip() != value:
                return False
    return True


def clear_pending_marker(config_dir: str) -> None:
    try:
        _marker_path(config_dir).unlink()
    except OSError:
        pass


def read_text(path: Path) -> str:
    with open(str(path), encoding="utf-8") as f:
        return f.read()


def _links_path(config_dir: str) -> Path:
    return Path(config_dir) / INCLUDE_DIR / LINKS_FILE


def record_links(config_dir: str, klipper_path: str, c: Companion, present: bool) -> None:
    path = _links_path(config_dir)
    try:
        links = json.loads(path.read_text())
    except (OSError, ValueError):
        links = {}
    files = set(links.get("files", []))
    paths = {os.path.join(extras_dir(klipper_path), name) for name in c.files}
    files = (files | paths) if present else (files - paths)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"files": sorted(files)}, indent=1))


def uninstall_companions(config_dir: Path) -> Optional[str]:
    """The uninstaller's whole companion step: the include out of printer.cfg,
    the sections' directory gone, then every module file the plugin put into
    Klipper. None on success, or the problem as a string."""
    config_dir = Path(config_dir)
    cfg = config_dir / "printer.cfg"
    try:
        if cfg.exists():
            text = read_text(cfg)
            new_text, removed = helix_printer_cfg.strip_include(text, INCLUDE_MARKER, INCLUDE_LINE)
            if removed:
                helix_printer_cfg.write_change(cfg, text, new_text)
        try:
            files = json.loads(_links_path(str(config_dir)).read_text()).get("files", [])
        except (OSError, ValueError):
            files = []
        if (config_dir / INCLUDE_DIR).is_dir():
            shutil.rmtree(str(config_dir / INCLUDE_DIR))
        for f in files:
            if os.path.lexists(f):
                os.remove(f)
    except (OSError, UnicodeDecodeError) as e:
        return str(e)
    return None


def installed_state(c: Companion, *, plugin_dir: str, klipper_path: str,
                    config_dir: str) -> Dict[str, bool]:
    """What is on disk now: `files` present (a dangling link is not), the
    section (`cfg`) present, every file `current` (matching the bundled one),
    any of them a link (`linked`), and every one `bundled` in this plugin
    folder."""
    current = True
    files = True
    linked = False
    bundled = True
    for name in c.files:
        dst = os.path.join(extras_dir(klipper_path), name)
        src = os.path.join(plugin_dir, "klippy", name)
        linked = linked or os.path.islink(dst)
        bundled = bundled and os.path.exists(src)
        if not os.path.exists(dst):
            files = current = False
            continue
        try:
            with open(dst, "rb") as a, open(src, "rb") as b:
                current = current and a.read() == b.read()
        except OSError:
            current = False
    return {"files": files, "cfg": os.path.exists(section_path(c, config_dir)),
            "current": current, "linked": linked, "bundled": bundled}


# --- Moonraker side ---------------------------------------------------------

class CompanionManager:
    """Keeps the installed companions matching the enabled features. Syncs at
    Klippy start and ready, and when a screen asks after the user switched a
    feature (opt-ins are read lazily, so nothing else announces the change)."""

    def __init__(self, helix: Any, plugin_dir: Optional[str] = None, fs: Any = None) -> None:
        self.helix = helix
        self.plugin_dir = plugin_dir or os.path.dirname(os.path.realpath(__file__))
        self.fs = fs or RealFs()
        self.state: Dict[str, Dict[str, Any]] = {}
        self._lock = asyncio.Lock()
        self._seen_opt_ins: Optional[Dict[str, Any]] = None
        self._klippy_restarted = False

    def start(self) -> None:
        server = self.helix.server
        server.register_event_handler("server:klippy_ready", self.sync)
        server.register_event_handler("server:klippy_started", self._on_klippy_started)
        server.register_endpoint("/server/helix/companions/sync", ["POST"], self._handle_sync)

    def _ensure_include(self, config_dir: str, job_active: bool) -> Optional[
            helix_printer_cfg.IncludeAdd]:
        return ensure_include(config_dir, job_active,
                              firmware_managed=getattr(self.helix, "firmware_managed",
                                                       False) is True)

    async def _block_loaded(self, config_dir: str) -> bool:
        """Whether Klipper has loaded printer.cfg's SAVE_CONFIG block (true with
        no restart pending). Moonraker reports klippy_started on every
        connection, a reconnect to a Klipper that never restarted included, so
        only what Klipper holds says the file was read. A failed query keeps
        the restart pending."""
        if read_pending_marker(config_dir) is None:
            return True
        try:
            text = read_text(Path(config_dir) / "printer.cfg")
        except (OSError, UnicodeDecodeError):
            return False
        expected = helix_config.autosave_values(
            text, helix_config.included_options(Path(config_dir), text))
        try:
            status = await self.helix.klippy_apis.query_objects({"configfile": ["config"]})
        except Exception:
            return False
        return block_loaded(expected, status.get("configfile", {}).get("config"))

    async def _on_klippy_started(self, *_: Any) -> None:
        """Klipper restarted, so it has read every file the plugin wrote: no
        restart is pending any more, and none is required to keep a
        SAVE_CONFIG block edit."""
        self._klippy_restarted = True
        await self.sync()

    async def _handle_sync(self, web_request: Any) -> Dict[str, Any]:
        await self.sync()
        return self.status()

    def note_opt_ins(self, opt_ins: Dict[str, Any]) -> Optional["asyncio.Task[None]"]:
        """The feature switches as a screen's status read found them. A screen
        reads the status right after it writes a switch, so a companion
        feature switched since the last read starts a sync here, and the
        module goes in or out without waiting for a Klippy event. Returns the
        sync's task, or None when nothing changed."""
        seen = {c.feature: opt_ins.get(c.feature) for c in COMPANIONS}
        if seen == self._seen_opt_ins:
            return None
        self._seen_opt_ins = seen
        return asyncio.get_event_loop().create_task(self.sync())

    def status(self) -> Dict[str, Any]:
        return {name: dict(entry) for name, entry in self.state.items()}

    async def _facts(self) -> Tuple[Optional[str], Optional[List[str]], str, bool]:
        apis = self.helix.klippy_apis
        try:
            info = await apis.get_klippy_info()
        except Exception:
            info = {}
        klipper_path = info.get("klipper_path") or None
        error = info.get("state_message", "") if info.get("state") == "error" else ""
        objects: Optional[List[str]] = None
        # Klipper reads printer.cfg while it starts, before Moonraker reports
        # it started: a block edit made then is never read by that run, and the
        # run's own copy of the old block would overwrite it. Edits wait for
        # ready, like they wait for a job.
        job_active = info.get("state") == "startup"
        if info.get("state") == "ready":
            try:
                objects = list(await apis.get_object_list())
                query: Dict[str, Any] = {"print_stats": ["state"]}
                if "box" in objects:
                    query["box"] = ["loaded_slot"]
                stats = await apis.query_objects(query)
                job_active = stats.get("print_stats", {}).get("state") in ("printing", "paused")
                objects = lane_backend_objects(objects, stats)
            except Exception:
                # An unread print state is not an idle one: block edits wait.
                objects = None
                job_active = True
        return klipper_path, objects, error, job_active

    async def sync(self, *_: Any) -> None:
        async with self._lock:
            await self._sync()

    async def _sync(self) -> None:
        klipper_path, objects, error, job_active = await self._facts()
        config_dir = self.helix.file_manager.get_directory("config")
        enabled = {c.feature for c in COMPANIONS if await self.helix.feature_enabled(c.feature)}
        installed = {}
        if klipper_path:
            installed = {c.name: installed_state(c, plugin_dir=self.plugin_dir,
                                                 klipper_path=klipper_path, config_dir=config_dir)
                         for c in COMPANIONS}
        actions = plan_actions(COMPANIONS, enabled=enabled, objects=objects, installed=installed,
                               klipper_path=klipper_path, klippy_error=error,
                               job_active=job_active)
        by_name = {c.name: c for c in COMPANIONS}
        before = self.status()
        if self._klippy_restarted:
            self._klippy_restarted = False
            loaded = await self._block_loaded(config_dir)
            for entry in self.state.values():
                entry["restart_pending"] = False
                if loaded:
                    entry.pop("restart_required", None)
                    entry.pop("message", None)
            if loaded:
                clear_pending_marker(config_dir)
        block_edit = None
        done: Dict[str, str] = {}
        for action in actions:
            kind = action[0]
            c = by_name.get(action[1]) if len(action) > 1 else None
            try:
                if kind == "install":
                    install(c, self.fs, plugin_dir=self.plugin_dir,
                            klipper_path=klipper_path, config_dir=config_dir)
                    record_links(config_dir, klipper_path, c, present=True)
                    block_edit = self._ensure_include(config_dir, job_active) or block_edit
                    self.state[c.name] = {"installed": True, "restart_pending": False,
                                          "reason": None}
                    done[c.name] = kind
                elif kind == "remove":
                    remove(c, self.fs, klipper_path=klipper_path, config_dir=config_dir)
                    record_links(config_dir, klipper_path, c, present=False)
                    self.state[c.name] = {"installed": False, "restart_pending": False,
                                          "reason": None}
                    done[c.name] = kind
                elif kind == "restart_pending":
                    # Only a change that landed has anything for a restart to load, and
                    # a module loads only through the include in printer.cfg.
                    if done.get(c.name) == "remove" or (
                            done.get(c.name) == "install" and include_present(config_dir)):
                        self.state[c.name]["restart_pending"] = True
                elif kind == "unavailable":
                    entry = self.state.setdefault(c.name, {"installed": False,
                                                           "restart_pending": False})
                    entry["reason"] = action[2]
                elif kind == "restart":
                    await self._restart()
            except OSError as e:
                logging.exception("HelixPrint: companion %s failed", action)
                if c is not None:
                    self.state[c.name] = {"installed": False, "restart_pending": False,
                                          "reason": "%s_failed: %s" % (kind, e)}
        # An include a past build left below the SAVE_CONFIG block is moved up;
        # a correct file is not written.
        if klipper_path and any(c.feature in enabled and self.state.get(
                c.name, {}).get("installed", installed.get(c.name, {}).get("cfg"))
                for c in COMPANIONS):
            try:
                block_edit = self._ensure_include(config_dir, job_active) or block_edit
            except OSError:
                logging.exception("HelixPrint: companion include repair failed")
        for c in COMPANIONS:
            self.state.setdefault(c.name, {"installed": bool(installed.get(c.name, {}).get("cfg")),
                                           "restart_pending": False, "reason": None})
            # Hardware that has appeared since clears its absence.
            if (objects is not None and self.state[c.name].get("reason") == c.missing_reason
                    and any(o in objects for o in c.needs_any)):
                self.state[c.name]["reason"] = None
        restarting = any(a[0] == "restart" for a in actions)
        if block_edit is not None and block_edit.message() and not restarting:
            try:
                write_pending_marker(config_dir, block_edit.message())
            except OSError:
                logging.exception("HelixPrint: could not record the pending Klipper restart")
        pending = read_pending_marker(config_dir)
        if pending is not None:
            # Klipper must restart before a SAVE_CONFIG, or the edit is lost;
            # the screen offers its own restart on this flag. A restart this
            # sync already sent needs no offer.
            for entry in self.state.values():
                entry["restart_required"] = True
                entry["message"] = pending
        if self.status() != before:
            self.helix.notify_features_changed()

    async def _restart(self) -> None:
        apis = self.helix.klippy_apis
        do_restart = getattr(apis, "do_restart", None)
        if do_restart is not None:
            await do_restart("RESTART")
        else:
            await apis.run_gcode("RESTART")
