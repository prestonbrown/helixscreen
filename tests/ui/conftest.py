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

# The mock's file list reports each fixture's on-disk mtime and print-select
# sorts on it, while a checkout does not keep mtimes, so the order is pinned
# here, newest first. Adding or removing a file can change the print-select
# golden even when its card is off screen (the scrollbar thumb shrinks):
#   pytest 'tests/ui/test_screens.py::test_screen_matches_golden[print-select]' \
#       --accept-goldens
_TEST_GCODE_DIR = REPO_ROOT / "assets" / "test_gcodes"
_TEST_GCODE_MTIME_ORDER = [
    "xyz-10mm-calibration-cube.gcode",
    "vaso_voronoi_V2_abajo.gcode",
    "u1_4color_ring.gcode",
    "stand_s.gcode",
    "ssr_heat_sink_orca.gcode",
    "exclude_object_test.gcode",
    "calicat_calico.gcode",
    "Weighted Baseplate 3x2.gcode",
    "Torture_Calibration_Cube_New.gcode",
    "SimpleCuraTest.gcode",
    "Benchbin_MK4_MMU3.gcode",
    "3DBenchy.gcode",
    "Night Spirit_v1_2_og.gcode",
    "Low poly vase v1.1 flat top.gcode",
    "ECC_0.4_stand_PLA0.2_2h42m.gcode",
    # Extra mock gcode; no UI test opens any of these three by name (two unit
    # tests open pause_markers_demo.gcode directly, unaffected by mtime order).
    # Pinned oldest so they sort onto the last row rather than displacing the
    # cards the golden was captured under. Moving any up is a deliberate
    # golden update.
    "eiffel_final_PLA_2h42m.gcode",
    "2022-big-ben-by-miniworld3d_ABS_36m21s.gcode",
    "pause_markers_demo.gcode",
]


@pytest.fixture(scope="session", autouse=True)
def _pin_test_gcode_mtimes():
    """Normalize assets/test_gcodes/*.gcode mtimes before any test boots an app.

    Idempotent (sets a fixed timestamp, doesn't touch content) and runs once
    per session before the first app boots. The only side effect is these 15
    files' mtimes changing on disk — scripts/screenshot.sh and the doc
    pipeline also read this directory, but neither depends on a *specific*
    mtime (only content), so this is safe to run unconditionally rather than
    gating it on which test actually needs print-select.
    """
    # An unpinned .gcode keeps its checkout mtime, which is newer than every
    # pinned one, so it silently takes card 0 and print-select tests fail on a
    # card-identity assertion that says nothing about the real cause. Fail here
    # instead, naming the file and the fix.
    on_disk = {p.name for p in _TEST_GCODE_DIR.glob("*.gcode")}
    unpinned = sorted(on_disk - set(_TEST_GCODE_MTIME_ORDER))
    if unpinned:
        raise AssertionError(
            f"unpinned gcode fixture(s) in assets/test_gcodes: {unpinned}. "
            "Add each to _TEST_GCODE_MTIME_ORDER above - at the END to keep it out "
            "of print-select's visible top 10, or higher up as a deliberate golden "
            "update. Left unpinned it sorts newest and displaces card 0.")

    base = 1_700_000_000  # arbitrary fixed epoch; only the relative order matters
    for i, name in enumerate(reversed(_TEST_GCODE_MTIME_ORDER)):
        path = _TEST_GCODE_DIR / name
        if not path.exists():
            continue
        ts = base + i
        os.utime(path, (ts, ts))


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


GOLDENS_DIR = Path(__file__).parent / "goldens"


def pytest_configure(config):
    config.addinivalue_line(
        "markers", "slow: minutes-long; deselected in PR CI, run nightly and by make test-ui-pytest")


def pytest_addoption(parser):
    parser.addoption(
        "--accept-goldens", action="store_true", default=False,
        help="Overwrite golden images with the current rendering. Review the diff first.",
    )


@pytest.fixture
def golden(request):
    """Assert an image matches its golden. Name defaults to the test's name."""
    from helix.goldens import assert_golden

    accept = request.config.getoption("--accept-goldens")

    def _check(image, name: str | None = None) -> None:
        assert_golden(image, name or request.node.name,
                      goldens_dir=GOLDENS_DIR,
                      artifacts_dir=ARTIFACT_ROOT / request.node.name,
                      accept=accept)

    return _check
