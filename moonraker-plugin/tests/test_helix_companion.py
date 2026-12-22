# SPDX-License-Identifier: GPL-3.0-or-later
"""
Companion status (helix_companion.py): the app's print status held as the last
copy and rebroadcast as notify_helix_companion_status once per change.

Run with: pytest tests/test_helix_companion.py -v
"""

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))
sys.path.insert(0, str(Path(__file__).parent))

from helix_companion import (
    COMPANION_EVENT, ENDPOINT, MAX_AGE_S, REBROADCAST_S, MAX_STATUS_BYTES, validate_status,
)
from moonraker_fakes import MockWebRequest

STATUS = {
    "version": 1, "phase": "HEATING_BED", "phase_progress": 40,
    "phase_message": "Heating bed", "preprint_remaining_s": 90,
    "progress": 12, "eta_s": 3600, "layer": None, "layers": None,
}


class Server:
    """Records broadcasts and notification registrations."""

    def __init__(self, mock_server):
        self.sent = []
        self.registered = []
        mock_server.send_event = lambda event, *args: self.sent.append((event, args))
        mock_server.register_notification = self.registered.append


@pytest.fixture
def companion(helix_print_component, mock_server):
    server = Server(mock_server)

    async def start():
        await helix_print_component.component_init()
        return helix_print_component.companion

    return start, server


async def post(mock_server, status):
    return await mock_server.endpoints[ENDPOINT](MockWebRequest({"status": status}))


async def read(mock_server):
    return await mock_server.endpoints[ENDPOINT](MockWebRequest({}))


def broadcasts(server):
    return [args[0] for event, args in server.sent if event == COMPANION_EVENT]


IDLE = dict(STATUS, phase=None, preprint_remaining_s=None, eta_s=None, layer=None, layers=None)
REJECTED = [
    None, [], "x", 1, {}, {"version": 2}, {"version": "1"}, {"version": True}, {"version": 1.0},
] + [dict(STATUS, **change) for change in (
    {"progress": "12"}, {"progress": 101}, {"progress": None}, {"phase_progress": -1},
    {"phase_progress": True}, {"phase": 3}, {"phase_message": None}, {"eta_s": "1"},
    {"eta_s": 1.5}, {"layer": [1]}, {"extra": 1}, {"phase_message": "x" * MAX_STATUS_BYTES},
)] + [{k: v for k, v in STATUS.items() if k != key} for key in STATUS if key != "version"]


class TestValidate:
    @pytest.mark.parametrize("status", [STATUS, IDLE], ids=["printing", "nulls_where_allowed"])
    def test_accepts(self, status):
        assert validate_status(status) is None

    @pytest.mark.parametrize("bad", REJECTED)
    def test_rejects(self, bad):
        assert validate_status(bad) is not None


class TestEndpoint:
    @pytest.mark.asyncio
    async def test_posted_status_is_stored_and_read_back(self, companion, mock_server):
        start, server = companion
        await start()
        assert await read(mock_server) == {"status": None}
        assert await post(mock_server, STATUS) == {"status": STATUS}
        assert await read(mock_server) == {"status": STATUS}

    @pytest.mark.asyncio
    async def test_broadcasts_each_distinct_status_once_and_expires_it(self, companion,
                                                                      mock_server):
        start, server = companion
        companion_obj = await start()
        now = [100.0]
        companion_obj._clock = lambda: now[0]
        await post(mock_server, STATUS)
        await post(mock_server, dict(reversed(list(STATUS.items()))))
        now[0] += REBROADCAST_S - 0.5
        await post(mock_server, STATUS)
        assert broadcasts(server) == [STATUS]
        # An equal status goes out again after the interval, and only then
        now[0] += 0.5
        await post(mock_server, STATUS)
        assert broadcasts(server) == [STATUS, STATUS]
        now[0] += 1
        await post(mock_server, STATUS)
        assert broadcasts(server) == [STATUS, STATUS]
        changed = dict(STATUS, progress=13)
        await post(mock_server, changed)
        assert broadcasts(server) == [STATUS, STATUS, changed]

        now[0] += MAX_AGE_S
        assert await read(mock_server) == {"status": changed}
        now[0] += 0.5
        assert await read(mock_server) == {"status": None}
        await post(mock_server, STATUS)
        assert await read(mock_server) == {"status": STATUS}

    @pytest.mark.asyncio
    async def test_an_invalid_post_is_refused_and_changes_nothing(self, companion, mock_server):
        start, server = companion
        await start()
        await post(mock_server, STATUS)
        with pytest.raises(Exception, match="400"):
            await post(mock_server, {"version": 2})
        assert await read(mock_server) == {"status": STATUS}
        assert len(broadcasts(server)) == 1
