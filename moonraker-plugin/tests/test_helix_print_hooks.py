# SPDX-License-Identifier: GPL-3.0-or-later
"""
Print-start hooks (helix_print_hooks.py): the screen's standing options record
sent once at the start of a job no HelixScreen path started.

Run with: pytest tests/test_helix_print_hooks.py -v
"""

import asyncio
from pathlib import Path

import pytest

import sys
sys.path.insert(0, str(Path(__file__).parent.parent))
sys.path.insert(0, str(Path(__file__).parent))

import helix_print_hooks
from helix_print import HELIX_JOB_KINDS, HELIX_SCREEN_NAMESPACE, PLUGIN_FEATURES_KEY
from helix_print_hooks import PRINT_HOOKS_FEATURE, STANDING_OPTIONS_KEY, standing_gcode
from moonraker_fakes import MockWebRequest

T0 = 1700000000.25

GCODE = "SET_PRINT_PREFERENCES END_UNLOAD_FILAMENT=[1,0,1,0] FORCE=1"


def _record(gcode=GCODE, version=1):
    return {"version": version, "gcode": gcode}


def _added(filename, job_id, start_time=T0):
    return {
        "action": "added",
        "job": {"job_id": job_id, "filename": filename, "start_time": start_time},
    }


def _printing(mock_server, filename, state="printing"):
    mock_server.components["klippy_apis"].query_objects.return_value = {
        "print_stats": {"state": state, "filename": filename}}


async def _history(mock_server, payload, running=True):
    """Every history handler in registration order, as Moonraker gathers them.
    With `running`, Klipper reports the added job printing."""
    job = payload.get("job") if isinstance(payload, dict) else None
    if running and payload.get("action") == "added" and isinstance(job, dict):
        _printing(mock_server, job.get("filename", ""))
    await asyncio.gather(
        *(h(payload) for h in mock_server.event_handlers["history:history_changed"])
    )


async def _setup(component, opt_in=True, record=None):
    await component.component_init()
    db = component.database
    if opt_in is not None:
        await db.insert_item(HELIX_SCREEN_NAMESPACE, PLUGIN_FEATURES_KEY,
                             {PRINT_HOOKS_FEATURE: opt_in})
    if record is not None:
        await db.insert_item(HELIX_SCREEN_NAMESPACE, STANDING_OPTIONS_KEY, record)


def _sent(component):
    return [c.args[0] for c in component.klippy_apis.run_gcode.call_args_list]


# ============================================================================
# Pure rules
# ============================================================================

class TestStandingGcode:

    def test_reads_the_gcode_of_a_current_record(self):
        assert standing_gcode(_record()) == GCODE

    def test_strips_surrounding_whitespace(self):
        assert standing_gcode(_record("\n  M117 hi \n")) == "M117 hi"

    @pytest.mark.parametrize("record", [
        None,
        "M117 hi",
        {},
        {"gcode": GCODE},
        _record(version=2),
        _record(gcode=""),
        _record(gcode="  \n"),
        _record(gcode=["M117"]),
    ])
    def test_nothing_to_send(self, record):
        assert standing_gcode(record) is None


# ============================================================================
# Component
# ============================================================================

class TestHookFires:

    @pytest.mark.asyncio
    async def test_each_job_start_sends_the_record_once_as_it_stands(
            self, helix_print_component, mock_server):
        await _setup(helix_print_component, record=_record("M117 old"))

        await _history(mock_server, _added("benchy.gcode", "00002A"))
        await _history(mock_server, _added("benchy.gcode", "00002A"))
        await helix_print_component.database.insert_item(
            HELIX_SCREEN_NAMESPACE, STANDING_OPTIONS_KEY, _record("M117 new"))
        # Moonraker's job queue starts its next job itself: no marker, no screen.
        await _history(mock_server, _added("queued/part_2.gcode", "00002B", T0 + 100))

        assert _sent(helix_print_component) == ["M117 old", "M117 new"]

    @pytest.mark.asyncio
    async def test_other_history_actions_send_nothing(self, helix_print_component, mock_server):
        await _setup(helix_print_component, record=_record())

        await _history(mock_server, {"action": "finished",
                                     "job": {"job_id": "00002A", "filename": "a.gcode"}})
        await _history(mock_server, {"action": "added"})

        assert _sent(helix_print_component) == []

    @pytest.mark.asyncio
    async def test_a_failed_send_is_contained(self, helix_print_component, mock_server):
        await _setup(helix_print_component, record=_record())
        helix_print_component.klippy_apis.run_gcode.side_effect = RuntimeError("klippy gone")

        await _history(mock_server, _added("benchy.gcode", "00002A"))

        assert _sent(helix_print_component) == [GCODE]


class TestHookStaysQuiet:

    @pytest.mark.asyncio
    @pytest.mark.parametrize("state,filename", [
        ("standby", "benchy.gcode"),
        ("cancelled", "benchy.gcode"),
        ("error", "benchy.gcode"),
        ("printing", "cube.gcode"),
    ])
    async def test_not_once_the_job_stopped_or_another_runs(
            self, helix_print_component, mock_server, state, filename):
        """The send comes after awaits; by then the job may be gone, and the
        standing gcode must never reach an idle printer or another job."""
        await _setup(helix_print_component, record=_record())
        _printing(mock_server, filename, state)

        await _history(mock_server, _added("benchy.gcode", "00002A"), running=False)

        assert _sent(helix_print_component) == []

    @pytest.mark.asyncio
    async def test_a_withdrawn_screen_start_no_longer_shadows_a_foreign_one(
            self, helix_print_component, mock_server):
        await _setup(helix_print_component, record=_record())
        endpoint = mock_server.endpoints["/server/helix/print_hooks/screen_start"]
        await endpoint(MockWebRequest({"filename": "benchy.gcode"}))
        await endpoint(MockWebRequest({"filename": "benchy.gcode", "withdraw": True}))

        await _history(mock_server, _added("benchy.gcode", "00002A"))

        assert _sent(helix_print_component) == [GCODE]

    # SDCARD_PRINT_FILE waits behind Klipper's gcode queue, so history can add
    # the job long after the announcement, but not past the binding window.
    @pytest.mark.asyncio
    @pytest.mark.parametrize("later, sent", [
        (30, []), (helix_print_hooks.SCREEN_START_TTL_S + 1, [GCODE]),
    ], ids=["held_up_behind_the_queue", "past_the_window"])
    async def test_a_screen_start_lasts_only_the_binding_window(
            self, helix_print_component, mock_server, later, sent):
        await _setup(helix_print_component, record=_record())
        markers = helix_print_component.print_hooks.screen_starts
        now = [1000.0]
        markers._clock = lambda: now[0]
        await mock_server.endpoints["/server/helix/print_hooks/screen_start"](
            MockWebRequest({"filename": "benchy.gcode"}))
        now[0] += later

        await _history(mock_server, _added("benchy.gcode", "00002A"))

        assert _sent(helix_print_component) == sent

    @pytest.mark.asyncio
    @pytest.mark.parametrize("kind", HELIX_JOB_KINDS)
    async def test_not_for_a_helix_initiated_job(self, helix_print_component, mock_server, kind):
        await _setup(helix_print_component, record=_record())
        helix_print_component.mark_helix_initiated("benchy.gcode", kind)

        await _history(mock_server, _added("benchy.gcode", "00002A"))

        assert _sent(helix_print_component) == []

    @pytest.mark.asyncio
    async def test_not_for_a_start_the_screen_announced(self, helix_print_component, mock_server):
        await _setup(helix_print_component, record=_record())
        await mock_server.endpoints["/server/helix/print_hooks/screen_start"](
            MockWebRequest({"filename": "benchy.gcode"}))

        await _history(mock_server, _added("benchy.gcode", "00002A"))
        # The announcement covers that one start only.
        await _history(mock_server, _added("benchy.gcode", "00002B", T0 + 100))

        assert _sent(helix_print_component) == [GCODE]

    @pytest.mark.asyncio
    @pytest.mark.parametrize("why", ["never_opted_in", "opted_out", "no_record",
                                     "klipper_cannot_say"])
    async def test_nothing_is_sent(self, helix_print_component, mock_server, why):
        await _setup(helix_print_component,
                     opt_in={"never_opted_in": None, "opted_out": False}.get(why, True),
                     record=None if why == "no_record" else _record())
        running = why != "klipper_cannot_say"
        if not running:
            mock_server.components["klippy_apis"].query_objects.side_effect = RuntimeError("gone")

        await _history(mock_server, _added("benchy.gcode", "00002A"), running=running)

        assert _sent(helix_print_component) == []
