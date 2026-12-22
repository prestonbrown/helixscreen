# SPDX-License-Identifier: GPL-3.0-or-later

"""Drive a live HelixScreen instance through `helix-screen ctl --json`.

The C++ ctl client is the only JSON-RPC implementation in the tree. This module
shells out to it rather than speaking the protocol directly, so there is nothing
to keep in sync when the server changes.
"""

from __future__ import annotations

import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path
from typing import Any

# A unix socket path is capped by sockaddr_un.sun_path (104 bytes on macOS, 108
# on Linux) and helix-screen refuses to bind past it. pytest's tmp dirs on macOS
# are longer than that, so such a socket moves somewhere short; config and logs
# stay in the caller's directory.
_SUN_PATH_MAX = 104 if sys.platform == "darwin" else 108

# Not tempfile's default: TMPDIR on macOS is the long path being avoided.
_SHORT_TMP = "/tmp"


def _short_socket_path(path: Path) -> tuple[Path, str | None]:
    """(socket path, temp dir to clean up) — relocated only if it must be."""
    if len(str(path).encode()) < _SUN_PATH_MAX:
        return path, None
    short_dir = tempfile.mkdtemp(prefix="hx-", dir=_SHORT_TMP)
    return Path(short_dir) / "c.sock", short_dir

# Seed written to "<HELIX_CONFIG_DIR>/settings-test.json" at boot. It is a
# literal, not a copy of the gitignored config/settings-test.json, whose values
# differ per machine. Only keys the goldens are sensitive to; the rest comes from
# the app's compiled-in defaults.
_TEST_SEED_SETTINGS: dict = {
    # Desktop defaults animations on, so a capture lands mid-transition.
    "display": {
        "animations_enabled": False,
        # Theme and dark_mode repaint every golden, so both are pinned.
        "theme": "helixscreen",
    },
    "dark_mode": True,
    "sounds_enabled": False,
}


class HelixCtlError(RuntimeError):
    """A command the server rejected."""

    def __init__(self, message: str, code: int, command: list[str]):
        super().__init__(f"{message} (code {code}) while running: {' '.join(command)}")
        self.message = message
        self.code = code
        self.command = command


class HelixAppError(RuntimeError):
    """The app failed to start, or died while we were driving it."""


class HelixApp:
    """A running helix-screen instance on a private control socket."""

    #: Seconds to wait for the control socket to appear and answer ping.
    BOOT_TIMEOUT = 30.0

    def __init__(self, binary: Path, socket_path: Path, log_path: Path,
                 extra_args: list[str] | None = None,
                 extra_env: dict[str, str] | None = None):
        self.binary = Path(binary)
        # The instance's own directory, for config and anything else that
        # wants to sit beside the caller's files — kept even when the socket
        # itself has to move somewhere shorter (see _short_socket_path).
        self.workdir = Path(socket_path).parent
        self.socket_path, self._socket_tmpdir = _short_socket_path(Path(socket_path))
        self.log_path = Path(log_path)
        self.extra_args = list(extra_args or [])
        # Mock scenario knobs (HELIX_MOCK_*) for a test that needs printer state
        # the default mock does not produce. Applied over the inherited
        # environment at start(), so it stays scoped to this instance instead of
        # leaking into a session-scoped app spawned by another test.
        self.extra_env = dict(extra_env or {})
        self.proc: subprocess.Popen | None = None

    # -- lifecycle ---------------------------------------------------------

    def start(self) -> "HelixApp":
        env = os.environ.copy()
        env.update(self.extra_env)
        # Headless by default: a visible window steals the developer's focus and
        # keystrokes. =dummy and =wayland are respected; any other value becomes
        # wayland under a Wayland session, where XWayland's GLX path crashes.
        # Exporting SDL_VIDEODRIVER at all moves off the renderer the goldens
        # were captured with, so unset it before running them.
        if not env.get("SDL_VIDEODRIVER"):
            env["SDL_VIDEODRIVER"] = "dummy"
        headless = env["SDL_VIDEODRIVER"] == "dummy"
        if not headless and env.get("WAYLAND_DISPLAY"):
            env["SDL_VIDEODRIVER"] = "wayland"
        display_index = "0" if env.get("WAYLAND_DISPLAY") else "1"

        # Silent too. The SDL driver only covers SDL audio; sounds_enabled in the
        # seed covers the other backends.
        if not env.get("SDL_AUDIODRIVER"):
            env["SDL_AUDIODRIVER"] = "dummy"

        # The app flocks a lock file in HELIX_CONFIG_DIR even under --test, so
        # each instance needs its own directory, and it must already exist.
        # workdir rather than socket_path.parent: the socket may have moved.
        if not env.get("HELIX_CONFIG_DIR"):
            config_dir = self.workdir / "helix-config"
            config_dir.mkdir(parents=True, exist_ok=True)
            env["HELIX_CONFIG_DIR"] = str(config_dir)

            (config_dir / "settings-test.json").write_text(
                json.dumps(_TEST_SEED_SETTINGS, indent=2))
        else:
            # A caller's own directory gets no seed and no lock isolation; say
            # so, because a shared one shows up only as a boot timeout.
            print(f"[HelixApp] note: HELIX_CONFIG_DIR={env['HELIX_CONFIG_DIR']!r} set "
                  f"by caller — no lock isolation from other instances and no "
                  f"settings-test.json seeding; a hang at boot likely means this "
                  f"directory is already locked by another running instance")

        # A shared thumbnail cache lets another instance delete art this one is
        # loading; a private one also gives every boot the same cold start.
        if not env.get("HELIX_CACHE_DIR"):
            cache_dir = self.workdir / "helix-cache"
            cache_dir.mkdir(parents=True, exist_ok=True)
            env["HELIX_CACHE_DIR"] = str(cache_dir)

        args = [
            str(self.binary),
            "--test", "--skip-wizard", "--skip-splash",
            "--remote", "--remote-socket", str(self.socket_path),
            "--display", display_index,
            *self.extra_args,
        ]
        self.log_file = self.log_path.open("w")
        self.proc = subprocess.Popen(args, stdout=self.log_file,
                                     stderr=subprocess.STDOUT, env=env)
        try:
            self._await_ready()
        except Exception:
            # __enter__ raising skips __exit__, so a boot that never answers
            # ping would otherwise leak this process — kill it ourselves.
            if self.proc is not None and self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait(timeout=5)
            self._discard_socket_tmpdir()
            raise
        return self

    def _bind_refusal(self) -> str | None:
        """The transport's own reason for having no socket, if it logged one."""
        try:
            text = self.log_path.read_text(errors="replace")
        except OSError:
            return None
        for line in text.splitlines():
            if "[RemoteControl]" in line and (
                    "Socket path too long" in line or "Failed to bind" in line):
                return line.strip()
        return None

    def _await_ready(self) -> None:
        deadline = time.monotonic() + self.BOOT_TIMEOUT
        while time.monotonic() < deadline:
            if self.proc.poll() is not None:
                raise HelixAppError(
                    f"helix-screen exited with {self.proc.returncode} during boot\n"
                    f"{self._log_tail_from_file()}"
                )
            if self.socket_path.exists():
                try:
                    if self.ctl("ping") == "pong":
                        return
                except (HelixCtlError, HelixAppError):
                    pass  # server thread not up yet
            # A refused bind never produces a socket, so waiting out the full
            # timeout only buries the one log line that says why. Surface it.
            refusal = self._bind_refusal()
            if refusal:
                raise HelixAppError(
                    f"helix-screen refused to bind its control socket: {refusal}")
            time.sleep(0.1)
        raise HelixAppError(
            f"helix-screen never answered ping within {self.BOOT_TIMEOUT}s\n"
            f"{self._log_tail_from_file()}"
        )

    def _raise_if_crashed(self) -> None:
        """Raise if the process's own exit code indicates a crash.

        Only call this on a path where nothing WE did caused the process to
        exit — a graceful `ctl shutdown` response, or finding it already gone.
        Mirrors scripts/smoke-headless.sh's distinction: a segfault or abort
        during shutdown cleanup is just as real a bug as one during normal
        operation, but SIGTERM/SIGKILL that *we* send to force a stuck
        process makes the exit code look "abnormal" (negative, signal-shaped)
        on purpose — that must never be reported as a crash.
        """
        code = self.proc.returncode
        if code == 0:
            return
        if code is not None and code < 0:
            sig = -code
            try:
                name = signal.Signals(sig).name
            except ValueError:
                name = f"signal {sig}"
            raise HelixAppError(
                f"helix-screen crashed during shutdown ({name}, exit code {code})\n"
                f"{self._log_tail_from_file()}"
            )
        raise HelixAppError(
            f"helix-screen exited abnormally during shutdown (status {code})\n"
            f"{self._log_tail_from_file()}"
        )

    def stop(self) -> None:
        if self.proc is None:
            return
        if self.proc.poll() is not None:
            # Already gone before we asked it to stop — nothing we did
            # caused this exit, so an abnormal code here is a genuine crash,
            # not shutdown-signal noise.
            try:
                self._raise_if_crashed()
            finally:
                if hasattr(self, "log_file"):
                    self.log_file.close()
                self._discard_socket_tmpdir()
            return
        try:
            self.ctl("shutdown")
        except (HelixCtlError, HelixAppError):
            pass
        try:
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                # It didn't respond to the graceful request in time. From
                # here on every exit is caused by a signal we send ourselves
                # — SIGTERM/SIGKILL make the code negative/"abnormal" on
                # purpose, so it must not be flagged as a crash.
                self.proc.send_signal(signal.SIGTERM)
                try:
                    self.proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait(timeout=5)
            else:
                # Exited on its own after the graceful `ctl shutdown`
                # request — nothing forced it, so a nonzero/signal exit
                # code here is exactly the shutdown-cleanup crash this
                # check exists to catch.
                self._raise_if_crashed()
        finally:
            if hasattr(self, "log_file"):
                self.log_file.close()
            self._discard_socket_tmpdir()

    def _discard_socket_tmpdir(self) -> None:
        """pytest cleans up its own tmp dirs; a relocated socket sits outside
        them, so it is ours to remove. Idempotent — every exit path calls it."""
        if self._socket_tmpdir:
            shutil.rmtree(self._socket_tmpdir, ignore_errors=True)
            self._socket_tmpdir = None

    def __enter__(self) -> "HelixApp":
        return self.start()

    def __exit__(self, *exc_info) -> None:
        self.stop()

    def _log_tail_from_file(self, n: int = 30) -> str:
        """Read the app's stdout log directly — used when the RPC channel is dead."""
        try:
            lines = self.log_path.read_text(errors="replace").splitlines()
        except OSError:
            return "(no log available)"
        return "\n".join(lines[-n:])

    # -- raw command -------------------------------------------------------

    def ctl(self, *args: Any) -> Any:
        """Run one `ctl --json` command; return the parsed result."""
        command = [str(self.binary), "ctl", "-s", str(self.socket_path), "--json",
                   *[str(a) for a in args]]
        completed = subprocess.run(command, capture_output=True, text=True, timeout=180)

        if completed.returncode != 0:
            stderr = completed.stderr.strip()
            try:
                err = json.loads(stderr)
            except json.JSONDecodeError:
                err = None

            if err is not None:
                raise HelixCtlError(err.get("message", stderr),
                                    int(err.get("code", -1)), command)

            # Client-side usage error, or the app died. Distinguish them,
            # because "no instance at socket" and "you typo'd" need
            # different reactions from whoever reads the failure.
            if self.proc is not None and self.proc.poll() is not None:
                raise HelixAppError(
                    f"helix-screen died (exit {self.proc.returncode})\n"
                    f"{self._log_tail_from_file()}"
                )
            raise HelixCtlError(stderr or "ctl failed", -1, command)

        out = completed.stdout.strip()
        return json.loads(out) if out else None

    # -- typed wrappers ----------------------------------------------------

    def navigate(self, target: str) -> dict:
        return self.ctl("navigate", target)

    def go_back(self) -> dict:
        return self.ctl("go_back")

    def click(self, target: str) -> dict:
        return self.ctl("click", target)

    def ls(self, target: str | None = None) -> dict:
        return self.ctl("ls", target) if target else self.ctl("ls")

    def geom(self, target: str, depth: int = 0) -> dict:
        return self.ctl("geom", target, depth) if depth else self.ctl("geom", target)

    def widget(self, target: str) -> dict:
        """The first geom record for `target`. Fails if it is not on screen."""
        widgets = self.geom(target).get("widgets")
        assert widgets, f"{target}: no geom record"
        return widgets[0]

    def text(self, target: str) -> str:
        """Read a widget's text. Raises if the widget carries no text at all."""
        return self.ctl("text", target)["text"]

    def state(self, target: str) -> dict:
        """Read a widget's LVGL states/flags (checked, disabled, hidden, ...)."""
        return self.ctl("state", target)

    def get(self, subject: str) -> Any:
        return self.ctl("get", subject)

    def set(self, subject: str, value: Any) -> dict:
        return self.ctl("set", subject, value)

    def wait_for(self, subject: str, value: Any, timeout: float = 30.0) -> dict:
        """Block until a subject's value equals `value` (exact match), or raise on timeout.

        Event-driven: the server attaches an LVGL subject observer rather than
        polling, so this returns the instant the value changes to match —
        faster than a fixed sleep in the common case, and immune to the flake
        a fixed margin has under load.
        """
        return self.ctl("wait_for", subject, value, "--timeout", timeout)

    def wait_idle(self, timeout: float = 10.0) -> dict:
        """Block until the UI has settled.

        Best-effort: raw lv_async_call work, the gcode-viewer and per-object
        thumbnail render threads, and the mock backends' own threads are
        invisible to this. See the design spec's determinism section.
        """
        return self.ctl("wait_idle", "--timeout", timeout)

    def freeze(self) -> dict:
        """Stop animations and pause periodic timers for deterministic capture.

        Skips the UpdateQueue processor and display-refresh timers so the
        control channel keeps working and screenshots still render — see
        docs/devel/HELIXCTL.md "Diagnostics & lifecycle".
        """
        return self.ctl("freeze")

    def unfreeze(self) -> dict:
        """Reverse freeze(): resume the timers it paused, re-enable animations."""
        return self.ctl("unfreeze")

    def current(self) -> dict:
        # CLI token is `current`; `get_current` is the wire method name.
        return self.ctl("current")

    def reset(self) -> dict:
        """Return to home with no overlays or modals. Cheaper than a reboot."""
        return self.ctl("reset")

    def log(self, n: int = 50) -> list[str]:
        result = self.ctl("log", "-n", n)
        return result.get("lines", []) if isinstance(result, dict) else []

    def screenshot(self, path: str, target: str | None = None,
                   stable: bool = False) -> str:
        args = ["screenshot", path]
        if target:
            args += ["--target", target]
        if stable:
            args += ["--stable"]
        return self.ctl(*args)["path"]

    def capture(self, target: str | None = None, stable: bool = True):
        """Capture to a temp PNG and return it as a Pillow image.

        `stable` defaults to True here (unlike the raw `screenshot` command)
        because this is the golden/pixel-comparison entry point — a caller
        reaching for an in-memory image almost always wants the frame-hash
        gate, not a best-effort snapshot that might land mid-repaint.
        """
        from PIL import Image

        with tempfile.NamedTemporaryFile(suffix=".png", delete=False) as tmp:
            path = tmp.name
        try:
            self.screenshot(path, target=target, stable=stable)
            with Image.open(path) as img:
                return img.convert("RGBA").copy()
        finally:
            os.unlink(path)

    def shutdown(self) -> None:
        self.stop()
