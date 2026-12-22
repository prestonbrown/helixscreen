# SPDX-License-Identifier: GPL-3.0-or-later

"""Fixtures for the helixctl-driven UI tests."""

from __future__ import annotations

import json
import os
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent))  # make `helix` importable

from helix.app import HelixApp, _TEST_SEED_SETTINGS  # noqa: E402

REPO_ROOT = Path(__file__).resolve().parents[2]
BINARY = Path(os.environ.get("HELIX_UI_BINARY", str(REPO_ROOT / "build" / "bin" / "helix-screen")))

@pytest.fixture(scope="session", autouse=True)
def require_binary():
    """This suite drives the built app, so without one every test fails."""
    if not BINARY.exists():
        pytest.fail(f"{BINARY} not built: run `make -j`", pytrace=False)


@pytest.fixture(scope="session")
def helix_app(tmp_path_factory):
    """One app instance shared by the whole session.

    Session scope because a boot costs ~2s and a full corpus run is hundreds of
    tests. Tests that dirty global state should request `fresh_helix_app`.
    """
    workdir = tmp_path_factory.mktemp("helix-session")
    with HelixApp(binary=BINARY, socket_path=workdir / "control.sock",
                  log_path=workdir / "app.log") as app:
        yield app


@pytest.fixture
def boot_app(tmp_path):
    """boot_app(size, *args, home=layout, **env): a private app, stopped at teardown.

    `home` replaces the home page layout through a seeded config dir.
    """
    apps = []

    def _boot(size=None, *args, home=None, **env):
        if size:
            env["HELIX_SCREEN_SIZE"] = size
        if home is not None:
            config = tmp_path / "helix-config"
            config.mkdir()
            seed = dict(_TEST_SEED_SETTINGS)
            seed["printers"] = {"default": {"type": "generic",
                                            "panel_widgets": {"home": home}}}
            (config / "settings-test.json").write_text(json.dumps(seed, indent=2))
            env["HELIX_CONFIG_DIR"] = str(config)
        app = HelixApp(binary=BINARY, socket_path=tmp_path / "control.sock",
                       log_path=tmp_path / "app.log", extra_args=list(args), extra_env=env)
        apps.append(app.start())
        return app

    _boot.apps = apps
    yield _boot
    for app in apps:
        app.stop()


@pytest.fixture
def fresh_helix_app(boot_app):
    """A private instance for a single test. Use when a test dirties global state."""
    return boot_app()


@pytest.fixture(autouse=True)
def clean_screen(request):
    """Reset to a known screen before each test that uses the shared instance.

    Autouse so a test that navigates somewhere cannot leak that state into the
    next one. Tests using `fresh_helix_app` get a new process and skip this.
    """
    if "helix_app" not in request.fixturenames:
        return
    app = request.getfixturevalue("helix_app")
    app.reset()
    app.wait_idle()


ARTIFACT_ROOT = Path(os.environ.get("HELIX_UI_ARTIFACTS", "ui-artifacts"))


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_makereport(item, call):
    """A failed test leaves its app's screenshot, log and state in ARTIFACT_ROOT."""
    report = (yield).get_result()
    app = next((v for v in item.funcargs.values() if isinstance(v, HelixApp)), None)
    app = app or next(iter(getattr(item.funcargs.get("boot_app"), "apps", [])), None)
    if report.when != "call" or not report.failed or app is None:
        return
    target = (ARTIFACT_ROOT / item.name.replace("/", "_")).resolve()
    target.mkdir(parents=True, exist_ok=True)
    # A dead app cannot answer, so each step stands alone and the log is a file read.
    for name, dump in (
        ("app.log", lambda p: p.write_text(app._log_tail_from_file(200))),
        ("screen.png", lambda p: app.screenshot(str(p))),
        ("state.txt", lambda p: p.write_text(f"current: {app.current()}\nls: {app.ls()}")),
    ):
        try:
            dump(target / name)
        except Exception as exc:  # noqa: BLE001 - never mask the test's own failure
            (target / f"{name}.error").write_text(str(exc))


def pytest_configure(config):
    config.addinivalue_line(
        "markers", "slow: minutes-long; deselected in PR CI, run nightly and by make test-ui-pytest")
