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
    COMPANION_EVENT,
    COMPANION_FEATURE,
    ENDPOINT,
    MAX_AGE_S,
    REBROADCAST_S,
    MAX_STATUS_BYTES,
    validate_status,
)
from test_helix_print import (  # noqa: F401  (fixtures are used by name)
    MockWebRequest,
    helix_print_component,
    mock_server,
    temp_gcodes_dir,
)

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


class TestValidate:
    def test_accepts_a_version_1_object(self):
        assert validate_status(STATUS) is None

    @pytest.mark.parametrize("bad", [
        None, [], "x", 1, {}, {"version": 2}, {"version": "1"}, {"version": True},
        {"version": 1.0},
    ])
    def test_rejects_anything_else(self, bad):
        assert validate_status(bad) is not None

    @pytest.mark.parametrize("change", [
        {"progress": "12"}, {"progress": 101}, {"progress": None}, {"phase_progress": -1},
        {"phase_progress": True}, {"phase": 3}, {"phase_message": None}, {"eta_s": "1"},
        {"eta_s": 1.5}, {"layer": [1]}, {"extra": 1},
    ])
    def test_rejects_a_wrong_type_or_an_extra_key(self, change):
        assert validate_status(dict(STATUS, **change)) is not None

    @pytest.mark.parametrize("key", [k for k in STATUS if k != "version"])
    def test_rejects_a_missing_key(self, key):
        status = dict(STATUS)
        del status[key]
        assert validate_status(status) is not None

    def test_accepts_null_where_the_contract_allows_it(self):
        idle = dict(STATUS, phase=None, preprint_remaining_s=None, eta_s=None,
                    layer=None, layers=None)
        assert validate_status(idle) is None

    def test_rejects_an_oversized_object(self):
        big = dict(STATUS, phase_message="x" * MAX_STATUS_BYTES)
        assert validate_status(big) is not None


class TestEndpoint:
    @pytest.mark.asyncio
    async def test_posted_status_is_stored_and_read_back(self, companion, mock_server):
        start, server = companion
        await start()
        assert await read(mock_server) == {"status": None}
        assert await post(mock_server, STATUS) == {"status": STATUS}
        assert await read(mock_server) == {"status": STATUS}

    @pytest.mark.asyncio
    async def test_an_equal_status_is_rebroadcast_after_the_interval(self, companion, mock_server):
        start, server = companion
        companion_obj = await start()
        now = [100.0]
        companion_obj._clock = lambda: now[0]
        await post(mock_server, STATUS)
        now[0] += REBROADCAST_S - 0.5
        await post(mock_server, STATUS)
        assert broadcasts(server) == [STATUS]
        now[0] += 0.5
        await post(mock_server, STATUS)
        assert broadcasts(server) == [STATUS, STATUS]
        now[0] += 1
        await post(mock_server, STATUS)
        assert broadcasts(server) == [STATUS, STATUS]

    @pytest.mark.asyncio
    async def test_a_read_returns_null_once_the_copy_is_stale(self, companion, mock_server):
        start, server = companion
        companion_obj = await start()
        now = [100.0]
        companion_obj._clock = lambda: now[0]
        await post(mock_server, STATUS)
        now[0] += MAX_AGE_S
        assert await read(mock_server) == {"status": STATUS}
        now[0] += 0.5
        assert await read(mock_server) == {"status": None}
        await post(mock_server, STATUS)
        assert await read(mock_server) == {"status": STATUS}

    @pytest.mark.asyncio
    async def test_broadcasts_each_distinct_status_once(self, companion, mock_server):
        start, server = companion
        await start()
        await post(mock_server, STATUS)
        await post(mock_server, dict(reversed(list(STATUS.items()))))
        await post(mock_server, dict(STATUS, progress=13))
        assert broadcasts(server) == [STATUS, dict(STATUS, progress=13)]

    @pytest.mark.asyncio
    async def test_an_invalid_post_is_refused_and_changes_nothing(self, companion, mock_server):
        start, server = companion
        await start()
        await post(mock_server, STATUS)
        with pytest.raises(Exception, match="400"):
            await post(mock_server, {"version": 2})
        assert await read(mock_server) == {"status": STATUS}
        assert len(broadcasts(server)) == 1

    @pytest.mark.asyncio
    async def test_the_broadcast_is_registered_once(self, companion, mock_server):
        start, server = companion
        obj = await start()
        obj.start()
        assert server.registered.count(COMPANION_EVENT) == 1


class TestFeature:
    @pytest.mark.asyncio
    async def test_reported_ready_with_no_switch(self, companion, mock_server):
        start, server = companion
        await start()
        status = await mock_server.endpoints["/server/helix/status"](MockWebRequest({}))
        entry = status["features"][COMPANION_FEATURE]
        assert entry["available"] is True
        assert entry["enabled"] is True
