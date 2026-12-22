# SPDX-License-Identifier: GPL-3.0-or-later
"""
The ACE vendor push (helix_vendor_ace.py): the REST bridge read in-process
through the endpoints it registered, on every Moonraker generation, and
broadcast once per change; unavailable where there is no bridge or the ACE
objects carry the slots themselves.

Run with: pytest tests/test_helix_vendor_ace.py -v
"""

import sys
import types
from pathlib import Path
from types import SimpleNamespace

import pytest
import pytest_asyncio

sys.path.insert(0, str(Path(__file__).parent.parent))
sys.path.insert(0, str(Path(__file__).parent))

from helix_vendor_ace import (
    ACE_FEATURE, ACE_SLOTS_ENDPOINT, ACE_STATUS_ENDPOINT, ACE_VENDOR, NO_BRIDGE_REASON,
    OBJECTS_REASON, UNREADABLE_REASON, find_endpoint, objects_carry_slots,
)
from helix_vendor_push import MAX_READ_FAILURES, VENDOR_STATE_EVENT
from moonraker_fakes import MockWebRequest

STATUS = {"status": "ready", "model": "ACE", "slots": [{"index": 0, "status": "ready"}],
          "ace_manager": {"current_index": 0}}
SLOTS = {"slots": [{"index": 0, "status": "ready", "color": [255, 0, 0]}]}


class Bridge:
    """An ace_status component as Moonraker sees it: two GET handlers that
    record the arguments they were asked with. An exception set as an answer
    is raised."""

    def __init__(self):
        self.status = dict(STATUS)
        self.slots = dict(SLOTS)
        self.asked = []

    def _answer(self, name, answer, request):
        self.asked.append((name, request.get_str("instance", None)))
        if isinstance(answer, Exception):
            raise answer
        return answer

    async def handle_status(self, request):
        return self._answer("status", self.status, request)

    async def handle_slots(self, request):
        return self._answer("slots", self.slots, request)


def application(bridge):
    """A pre-0.9 application: its cache holds definitions with a callback only."""
    return SimpleNamespace(api_cache={
        ACE_STATUS_ENDPOINT: SimpleNamespace(callback=bridge.handle_status),
        ACE_SLOTS_ENDPOINT: SimpleNamespace(callback=bridge.handle_slots),
    })


@pytest_asyncio.fixture
async def ace(helix_print_component, mock_server):
    """The component started with an ACE bridge registered."""
    sent = []
    mock_server.send_event = lambda event, *args: sent.append((event, args))
    bridge = Bridge()
    mock_server.components["application"] = application(bridge)
    await helix_print_component.component_init()
    vendor = next(v for v in helix_print_component.vendor_pushes if v.push.vendor == ACE_VENDOR)
    vendor.sent = sent
    vendor.bridge = bridge
    # Klipper ready, with ACE objects that carry no slots: the bridge is the source
    await vendor.on_klippy_ready()
    return vendor


def pushes(vendor):
    return [args[0] for event, args in vendor.sent if event == VENDOR_STATE_EVENT]


async def feature(mock_server):
    reply = await mock_server.endpoints["/server/helix/status"](MockWebRequest({}))
    return reply["features"][ACE_FEATURE]


class TestDecisions:
    def test_objects_carry_slots_only_with_a_non_empty_list(self):
        assert objects_carry_slots({"ace": {"slots": [{"index": 0}]}})
        assert objects_carry_slots({"ace_instance_0": {"slots": [{}]}})
        assert objects_carry_slots({"filament_hub": {"slots": [{}]}})
        assert not objects_carry_slots({"ace": {"current_index": 0, "ace_instances": 1}})
        assert not objects_carry_slots({"ace": {"slots": []}})
        assert not objects_carry_slots({"other": {"slots": [{}]}})
        assert not objects_carry_slots(None)

class TestEndpointLookup:
    @pytest.mark.asyncio
    async def test_reads_an_application_api_cache(self, mock_server):
        bridge = Bridge()
        mock_server.components["application"] = application(bridge)

        call = find_endpoint(mock_server, ACE_STATUS_ENDPOINT)
        assert await call({"instance": "0"}) == STATUS
        assert bridge.asked == [("status", "0")]
        assert find_endpoint(mock_server, "/server/nothing") is None

    @pytest.mark.asyncio
    async def test_prefers_the_definition_cache_and_its_own_request(self, mock_server,
                                                                    monkeypatch):
        requested = []

        class ApiDef:
            def request(self, args, request_type):
                requested.append((args, request_type))

                async def answer():
                    return {"slots": []}
                return answer()

        class APIDefinition:
            @classmethod
            def get_cache(cls):
                return {ACE_SLOTS_ENDPOINT: ApiDef()}

        class RequestType:
            GET = "GET-type"

        common = types.ModuleType("moonraker.common")
        common.APIDefinition = APIDefinition
        common.RequestType = RequestType
        monkeypatch.setitem(sys.modules, "moonraker.common", common)

        call = find_endpoint(mock_server, ACE_SLOTS_ENDPOINT)
        assert await call({"instance": "0"}) == {"slots": []}
        assert requested == [({"instance": "0"}, "GET-type")]


class TestAce:
    @pytest.mark.asyncio
    async def test_unavailable_without_a_bridge(self, helix_print_component, mock_server):
        await helix_print_component.component_init()
        entry = await feature(mock_server)
        assert entry["available"] is False
        assert entry["enabled"] is False
        assert entry["reason"] == NO_BRIDGE_REASON

    @pytest.mark.asyncio
    async def test_failed_reads_reach_the_app_and_make_it_unavailable(self, ace, mock_server):
        await ace.check()
        ace.sent.clear()
        unavailable = {"error": "unavailable"}
        for n in range(1, MAX_READ_FAILURES + 1):
            # A raising bridge first, then one that answers with an error
            answer = RuntimeError("klippy gone") if n == 1 else unavailable
            seen = {"error": "unreadable"} if n == 1 else unavailable
            ace.bridge.status = ace.bridge.slots = answer
            assert (await feature(mock_server))["available"] is True
            await ace.check()
            assert pushes(ace)[-1]["payload"] == {"status": seen, "slots": seen, "failures": n}
        assert len(pushes(ace)) == MAX_READ_FAILURES
        entry = await feature(mock_server)
        assert (entry["available"], entry["reason"]) == (False, UNREADABLE_REASON)

        ace.bridge.status, ace.bridge.slots = dict(STATUS), dict(SLOTS)
        await ace.check()
        assert (await feature(mock_server))["available"] is True

    @pytest.mark.asyncio
    async def test_pushes_both_answers_once_per_change(self, ace):
        await ace.check()
        await ace.check()
        assert pushes(ace) == [
            {"vendor": ACE_VENDOR, "payload": {"status": STATUS, "slots": SLOTS}}
        ]
        assert ("status", "0") in ace.bridge.asked
        assert ("slots", "0") in ace.bridge.asked

        ace.bridge.slots = {"slots": [{"index": 0, "status": "empty"}]}
        await ace.check()
        assert len(pushes(ace)) == 2
        assert pushes(ace)[-1]["payload"]["slots"] == ace.bridge.slots

    @pytest.mark.asyncio
    async def test_stands_down_where_the_objects_carry_slots(self, ace, mock_server):
        ace.helix.klippy_apis.query_objects.return_value = {
            "ace": {"slots": [{"index": 0}]}}
        await ace.on_klippy_ready()

        await ace.check()
        assert pushes(ace) == []
        entry = await feature(mock_server)
        assert entry["available"] is False
        assert entry["reason"] == OBJECTS_REASON

        ace.helix.klippy_apis.query_objects.return_value = {"ace": {"current_index": 0}}
        await ace.on_klippy_ready()
        await ace.check()
        assert len(pushes(ace)) == 1

    @pytest.mark.asyncio
    async def test_reads_nothing_before_klipper_says_which_printer(self, helix_print_component,
                                                                   mock_server):
        bridge = Bridge()
        mock_server.components["application"] = application(bridge)
        await helix_print_component.component_init()
        vendor = next(v for v in helix_print_component.vendor_pushes
                      if v.push.vendor == ACE_VENDOR)
        await vendor.check()
        assert bridge.asked == []

    @pytest.mark.asyncio
    async def test_reads_nothing_while_no_client_is_connected(self, ace, mock_server):
        count = [0]
        mock_server.components["websockets"] = SimpleNamespace(get_count=lambda: count[0])
        await ace.check()
        assert ace.bridge.asked == []

        count[0] = 1
        await ace.check()
        assert len(pushes(ace)) == 1
