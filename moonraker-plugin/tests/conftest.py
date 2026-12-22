# SPDX-License-Identifier: GPL-3.0-or-later
"""A per-test watchdog for the plugin suite.

A test whose setup, call and teardown together run past
HELIX_PLUGIN_TEST_TIMEOUT_S (default 300, 0 turns it off) ends the run: the watchdog prints the test's id
and every thread's stack, then exits 1. A hang in the event loop's teardown
leaves the last line of -v output naming the test before it, so the id
printed here is the one to read. pytest-timeout does the same, but is not in
every venv the gate runs from.
"""

import os
import sys
import tempfile
import threading
import time
import traceback
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))

import helix_gcode_reader as reader  # noqa: E402
from helix_print import load_component  # noqa: E402
from moonraker_fakes import (  # noqa: E402
    MockConfigHelper, MockDatabase, MockFileManager, MockHistory, MockKlippy,
    MockKlippyApis, MockServer,
)

TIMEOUT_ENV = "HELIX_PLUGIN_TEST_TIMEOUT_S"
DEFAULT_TIMEOUT_S = 300.0


def _limit() -> float:
    try:
        return float(os.environ.get(TIMEOUT_ENV, DEFAULT_TIMEOUT_S))
    except ValueError:
        return DEFAULT_TIMEOUT_S


def _expire(item: pytest.Item, limit: float) -> None:
    capman = item.config.pluginmanager.getplugin("capturemanager")
    if capman is not None:
        capman.suspend_global_capture(in_=True)
    out = sys.stdout
    out.write("\n%s TIMEOUT: %s ran past %.0f s (%s); stacks:\n"
              % (time.strftime("%H:%M:%S"), item.nodeid, limit, TIMEOUT_ENV))
    names = {t.ident: t.name for t in threading.enumerate()}
    for ident, frame in sys._current_frames().items():
        out.write("\n--- thread %s ---\n" % names.get(ident, ident))
        out.write("".join(traceback.format_stack(frame)))
    out.flush()
    os._exit(1)


@pytest.hookimpl(hookwrapper=True)
def pytest_runtest_protocol(item: pytest.Item, nextitem: object):
    limit = _limit()
    if limit <= 0:
        yield
        return
    timer = threading.Timer(limit, _expire, (item, limit))
    timer.daemon = True
    timer.start()
    try:
        yield
    finally:
        timer.cancel()


_FULL_PRIORITY_BOOTSTRAP = (
    "import os, runpy, sys; os.nice = lambda increment: 0; sys.argv = sys.argv[1:]; "
    "sys.path[0] = os.path.dirname(sys.argv[0]); "
    "runpy.run_path(sys.argv[0], run_name='__main__')")


@pytest.fixture(autouse=True)
def full_priority_background_work(monkeypatch):
    """Background work runs at the suite's own priority here.

    On a printer the plugin's background threads are niced and its worker
    processes run at nice 19 under `ionice -c 3`, so Klipper keeps the CPU and
    the disk. On a build host that priority queues every fsync the suite makes
    behind the build's own writes (BFQ serves the idle class only when nothing
    else waits), and a test that takes a second alone runs for minutes. The
    tests of lower_thread_priority import it by name, so they still exercise
    the real one.
    """
    def script_args(script, args):
        # The worker nices itself first thing (worker_nice); the bootstrap
        # makes that a no-op in the child and then runs the script as __main__.
        return [sys.executable or "python3", "-c", _FULL_PRIORITY_BOOTSTRAP,
                os.path.abspath(script)] + list(args)

    monkeypatch.setattr(reader, "lower_thread_priority",
                        lambda increment=reader.BACKGROUND_NICE: True)
    monkeypatch.setattr(reader, "worker_argv", script_args)


@pytest.fixture
def temp_gcodes_dir():
    """Create a temporary directory for G-code files."""
    with tempfile.TemporaryDirectory() as tmpdir:
        yield tmpdir


@pytest.fixture
def mock_server():
    """Create a mock Moonraker server."""
    return MockServer()


@pytest.fixture
def helix_print_component(mock_server, temp_gcodes_dir):
    """Create a HelixPrint component instance for testing."""
    # Set up mock components
    mock_server.components["file_manager"] = MockFileManager(temp_gcodes_dir)
    mock_server.components["database"] = MockDatabase()
    mock_server.components["klippy_connection"] = MockKlippy()
    mock_server.components["klippy_apis"] = MockKlippyApis()
    mock_server.components["history"] = MockHistory()

    # Create config
    config = MockConfigHelper(mock_server, {
        "temp_dir": ".helix_temp",
        "symlink_dir": ".helix_print",
        "cleanup_delay": 3600,
        "enabled": True,
    })

    # Create component
    component = load_component(config)
    return component
