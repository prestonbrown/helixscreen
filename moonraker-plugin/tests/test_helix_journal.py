# SPDX-License-Identifier: GPL-3.0-or-later
"""
The printer event journal (helix_journal.py): each event kind recorded once
with the active job, the count and age bounds, the endpoint, and the store
surviving a plugin restart.

Run with: pytest tests/test_helix_journal.py -v
"""

import json
import sys
from pathlib import Path

import pytest
import pytest_asyncio

sys.path.insert(0, str(Path(__file__).parent.parent))
sys.path.insert(0, str(Path(__file__).parent))

import helix_journal
from helix_journal import (
    JOURNAL_EVENT, JOURNAL_NAMESPACE, JournalStore, classify_error, entry_key, is_mcu_disconnect,
    pause_cause, pause_descriptor, runout_sensors, runout_trips,
)
from helix_print import load_component
from moonraker_fakes import (
    MockConfigHelper,
    MockDatabase,
    MockFileManager,
    MockHistory,
    MockKlippyApis,
    Moonraker093Database,
)

FIXTURE = (
    Path(__file__).resolve().parents[2] / "tests" / "fixtures" / "journal"
    / "error_line_classes.json"
)
# Shared with tests/unit/test_printer_event_journal.cpp
REPEATS = FIXTURE.parent / "repeats.json"
REPEAT_CASES = json.loads(REPEATS.read_text())["cases"]

T0 = 1700000000.0


class Clock:
    def __init__(self, now=T0):
        self.now = now

    def __call__(self):
        return self.now


class Request:
    def __init__(self, **params):
        self.params = params

    def get_int(self, key, default=None):
        return int(self.params.get(key, default))


class KlippyState:
    """Moonraker's KlippyState enum member as klippy_started passes it."""

    def __init__(self, name, message=""):
        self.name = name.upper()
        self.message = message


def _added(job_id="00000A", filename="benchy.gcode"):
    return {"action": "added", "job": {"job_id": job_id, "filename": filename,
                                       "status": "in_progress"}}


def _finished(status, job_id="00000A", filename="benchy.gcode"):
    return {"action": "finished", "job": {"job_id": job_id, "filename": filename,
                                          "status": status}}


@pytest_asyncio.fixture
async def journal(helix_print_component, mock_server):
    sent = []
    mock_server.send_event = lambda event, *args: sent.append((event, args))
    await helix_print_component.component_init()
    j = helix_print_component.journal
    j.clock = Clock()
    j.sent = sent
    return j


def _kinds(j):
    return [e["kind"] for e in j.store.entries]


# ============================================================================
# Classification, pinned with the app by one fixture
# ============================================================================

class TestClassifier:

    def test_matches_the_shared_fixture(self):
        cases = json.loads(FIXTURE.read_text())["cases"]
        assert len(cases) > 20
        for case in cases:
            assert classify_error(case["line"]) == case["class"], case["line"]
            assert is_mcu_disconnect(case["line"]) == case["mcu_disconnect"], case["line"]

    def test_pause_cause_prefers_the_most_specific_recent_event(self):
        now = T0 + 100
        runout = {"kind": "runout", "time": now - 3}
        error = {"kind": "gcode_error", "time": now - 3}
        stale = {"kind": "runout", "time": now - 60}
        assert pause_cause([error, runout], [], now) == "runout"
        assert pause_cause([error], [], now) == "error"
        assert pause_cause([stale], [(now - 2, "pause")], now) == "command"
        assert pause_cause([stale], [(now - 60, "PAUSE")], now) == "unknown"
        assert pause_cause([], [(now - 1, "PAUSE_AT_LAYER LAYER=3")], now) == "unknown"

    def test_runout_trips_only_on_present_to_absent_while_enabled(self):
        name = "filament_switch_sensor runout"
        sensors = {name: {"detected": True, "enabled": True}}
        assert runout_trips(sensors, {name: {"filament_detected": True, "enabled": True}}) == []
        assert runout_trips(sensors, {name: {"filament_detected": False}}) == [name]
        assert runout_trips(sensors, {name: {"filament_detected": False}}) == []
        runout_trips(sensors, {name: {"filament_detected": True, "enabled": False}})
        assert runout_trips(sensors, {name: {"filament_detected": False}}) == []
        assert runout_trips(sensors, {"toolhead": {"filament_detected": False}}) == []

    def test_runout_sensors_are_the_config_defined_ones_that_pause(self):
        objects = [
            "toolhead",
            "filament_switch_sensor Runout",            # in printer.cfg, default pause
            "filament_motion_sensor encoder",           # in printer.cfg, pause on
            "filament_switch_sensor door",              # in printer.cfg, pause off
            "filament_switch_sensor spool",             # in printer.cfg, M600 instead
            "filament_switch_sensor filament_tension",  # Happy Hare's, runtime-made
        ]
        settings = {
            "filament_switch_sensor runout": {"switch_pin": "PA1"},
            "filament_motion_sensor encoder": {"pause_on_runout": True},
            "filament_switch_sensor door": {"pause_on_runout": False, "runout_gcode": "  "},
            "filament_switch_sensor spool": {"pause_on_runout": False, "runout_gcode": "M600"},
        }
        assert runout_sensors(objects, settings) == [
            "filament_switch_sensor Runout", "filament_motion_sensor encoder",
            "filament_switch_sensor spool"]
        assert runout_sensors(objects, None) == []


# ============================================================================
# Store bounds
# ============================================================================

class TestStore:

    def test_age_bound_evicts_the_oldest(self):
        store = JournalStore(max_entries=100, max_age_s=60)
        store.append("klippy_ready", T0)
        store.append("klippy_ready", T0 + 30)
        _, evicted = store.append("klippy_ready", T0 + 70)
        assert evicted == [1]
        assert [e["time"] for e in store.entries] == [T0 + 30, T0 + 70]

# ============================================================================
# Each event kind, recorded once with the job attached
# ============================================================================

class TestRecording:

    # what Moonraker reports -> the kinds recorded, then the first entry's fields
    @pytest.mark.asyncio
    @pytest.mark.parametrize("event, message, kinds, first", [
        ("shutdown", "MCU 'mcu' shutdown: Timer too close\n", ["klippy_shutdown"],
         {"text": "MCU 'mcu' shutdown: Timer too close", "class": "mcu", "time": T0,
          "job": {"job_id": "00000A", "filename": "benchy.gcode"}}),
        ("shutdown", "Lost communication with MCU 'mcu'", ["mcu_disconnect"], {"job": None}),
        ("started", None, ["mcu_disconnect"], {}),
        ("disconnect_and_ready", None, ["klippy_disconnect", "klippy_ready"], {}),
        ("client_commands", None, ["firmware_restart"], {}),
    ], ids=["shutdown", "lost_mcu", "startup_unreachable_mcu", "disconnect_and_ready",
            "firmware_restart"])
    async def test_what_moonraker_reports(self, journal, event, message, kinds, first):
        if first.get("job"):
            await journal.on_history_changed(_added())
        if event == "shutdown":
            journal.helix.klippy_apis.query_objects.return_value = {
                "webhooks": {"state_message": message}}
            await journal.on_klippy_shutdown()
        elif event == "started":
            await journal.on_klippy_started(KlippyState("error", "mcu 'mcu': Unable to connect"))
            await journal.on_klippy_started(KlippyState("error", "Option 'foo' is not valid"))
            await journal.on_klippy_started(KlippyState("ready"))
        elif event == "disconnect_and_ready":
            await journal.on_klippy_disconnect()
            await journal.on_klippy_ready()
        else:
            await journal.on_gcode_received("G28")
            await journal.on_gcode_received("firmware_restart")

        assert _kinds(journal) == kinds
        entry = journal.store.entries[0]
        assert {k: entry[k] for k in first} == first

    @pytest.mark.asyncio
    async def test_bang_lines_are_classified_and_others_ignored(self, journal):
        await journal.on_history_changed(_added())
        await journal.on_gcode_response("// Klipper state: Ready")
        await journal.on_gcode_response("ok")
        await journal.on_gcode_response("!! Must home axis first: 0 0 0")

        assert _kinds(journal) == ["gcode_error"]
        entry = journal.store.entries[0]
        assert entry["text"] == "Must home axis first: 0 0 0"
        assert entry["class"] == "homing"
        assert entry["job"]["job_id"] == "00000A"

    @pytest.mark.asyncio
    async def test_pause_records_its_cause(self, journal):
        await journal.on_history_changed(_added())
        await journal.on_gcode_received("PAUSE")
        await journal.on_job_state_changed(
            None, {"state": "printing"}, {"state": "paused"})
        await journal.on_job_state_changed(
            None, {"state": "paused"}, {"state": "paused"})

        assert _kinds(journal) == ["pause"]
        assert journal.store.entries[0]["detail"] == "command"
        assert journal.store.entries[0]["job"]["filename"] == "benchy.gcode"

    # the frame's exception field (None: the frame lacks the key), what Klipper
    # holds -> the descriptor recorded. Only a frame without the key asks.
    @pytest.mark.asyncio
    @pytest.mark.parametrize("frame, held, recorded", [
        ({"id": 523, "index": 1, "code": 0, "message": "no filament", "level": 2}, {},
         {"id": 523, "index": 1, "code": 0, "message": "no filament", "level": 2}),
        (None, {"exception": {"id": 523, "index": 0, "code": 0}},
         {"id": 523, "index": 0, "code": 0}),
        ({}, {}, None),
        (None, {}, None),
    ], ids=["in_the_frame", "only_in_klipper", "empty_in_the_frame", "nowhere"])
    async def test_a_pause_records_the_firmwares_descriptor(self, journal, frame, held, recorded):
        apis = journal.helix.klippy_apis
        apis.query_objects.reset_mock()
        apis.query_objects.return_value = {"print_stats": held}
        state = {"state": "paused"}
        if frame is not None:
            state["exception"] = frame
        await journal.on_job_state_changed(None, {"state": "printing"}, state)

        entry = journal.store.entries[0]
        assert entry["detail"] == "unknown"
        assert entry.get("exception") == recorded
        assert apis.query_objects.call_count == (frame is None)

    def test_descriptor_helper_reads_only_a_populated_object(self):
        assert pause_descriptor({"exception": {}}) is None
        assert pause_descriptor({"exception": "x"}) is None
        assert pause_descriptor({"exception": {"id": 1}}) == {"id": 1}

    @pytest.mark.asyncio
    async def test_pause_keeps_the_job_it_had_before_the_query(self, journal):
        await journal.on_history_changed(_added())

        async def finish_job(*_):
            await journal.on_history_changed(_finished("completed"))
            return {}
        journal.helix.klippy_apis.query_objects.side_effect = finish_job
        await journal.on_job_state_changed(
            None, {"state": "printing"}, {"state": "paused"})

        pause = [e for e in journal.store.entries if e["kind"] == "pause"][0]
        assert pause["job"]["filename"] == "benchy.gcode"

    @pytest.mark.asyncio
    async def test_runout_trip_during_a_job(self, journal):
        apis = journal.helix.klippy_apis
        apis.get_object_list.return_value = [
            "toolhead", "filament_motion_sensor encoder", "filament_switch_sensor filament_tension"]
        apis.query_objects.return_value = {"configfile": {"settings": {
            "filament_motion_sensor encoder": {"pause_on_runout": True}}}}
        apis.subscribe_objects.return_value = {
            "filament_motion_sensor encoder": {"filament_detected": True, "enabled": True}}
        await journal.on_klippy_ready()
        subscribed = apis.subscribe_objects.call_args[0][0]
        assert subscribed == {"filament_motion_sensor encoder": ["filament_detected", "enabled"]}

        update = {"filament_motion_sensor encoder": {"filament_detected": False}}
        await journal.on_status_update(update)  # idle: nothing printing
        await journal.on_status_update({"filament_motion_sensor encoder":
                                        {"filament_detected": True}})
        await journal.on_history_changed(_added())
        await journal.on_status_update(update)
        tension = "filament_switch_sensor filament_tension"
        await journal.on_status_update({tension: {"filament_detected": True}})
        await journal.on_status_update({tension: {"filament_detected": False}})

        assert _kinds(journal) == ["klippy_ready", "runout"]
        assert journal.store.entries[1]["detail"] == "encoder"
        assert journal.store.entries[1]["job"]["job_id"] == "00000A"

    @pytest.mark.asyncio
    async def test_job_end_carries_status_and_clears_the_job(self, journal):
        await journal.on_history_changed(_added())
        await journal.on_history_changed(_finished("cancelled"))
        await journal.on_gcode_response("!! Move out of range: 1 2 3")

        assert _kinds(journal) == ["job_end", "gcode_error"]
        assert journal.store.entries[0]["detail"] == "cancelled"
        assert journal.store.entries[0]["job"] == {"job_id": "00000A",
                                                   "filename": "benchy.gcode"}
        assert journal.store.entries[1]["job"] is None

# ============================================================================
# Bounds against the database, endpoint, restart
# ============================================================================

class TestErrorFloods:

    def test_the_fixture_set_is_there(self):
        # An empty case list would pass the parametrized test by running none.
        assert len(REPEAT_CASES) >= 7

    @pytest.mark.parametrize("case", REPEAT_CASES, ids=[c["name"] for c in REPEAT_CASES])
    def test_the_shared_repeat_cases(self, case):
        store = JournalStore()
        for a in case["appends"]:
            store.append(a["kind"], T0 + a["time"], a["text"], a["job"], a["class"],
                         a.get("detail"))
        got = []
        for e in store.entries:
            row = {"time": e["time"] - T0, "text": e["text"], "count": e.get("count", 1)}
            if "last_time" in e:
                row["last_time"] = e["last_time"] - T0
            got.append(row)
        assert got == case["expected"]

    @pytest.mark.asyncio
    async def test_a_flood_is_stored_and_broadcast_once_and_its_count_reaches_the_db(
            self, journal):
        db = journal.helix.database
        writes = []
        real_insert = db.insert_item

        async def counting_insert(namespace, key, value):
            if namespace == JOURNAL_NAMESPACE:
                writes.append(dict(value))
            await real_insert(namespace, key, value)

        db.insert_item = counting_insert
        for i in range(200):
            journal.clock.now = T0 + i * 0.01
            await journal.on_gcode_response("!! Move out of range: 1 2 3")
        assert len(journal.store.entries) == 1
        assert journal.store.entries[0]["count"] == 200
        assert len(writes) <= 2
        assert len(journal.sent) == 1

        journal.clock.now = T0 + 5
        await journal.on_klippy_ready()
        flood_id = journal.store.entries[0]["id"]
        assert [w.get("count") for w in writes if w["id"] == flood_id][-1] == 200


class TestPersistence:

    @pytest.mark.asyncio
    async def test_an_append_is_persisted_and_broadcast_and_eviction_leaves_the_database(
            self, journal):
        journal.store.max_entries = 2
        await journal.on_klippy_ready()
        entry = journal.store.entries[0]
        stored = journal.helix.database.namespaces[JOURNAL_NAMESPACE]
        assert stored == {entry_key(entry["id"]): entry}
        assert journal.sent == [(JOURNAL_EVENT, (entry,))]
        for _ in range(2):
            await journal.on_klippy_ready()
        assert sorted(journal.helix.database.namespaces[JOURNAL_NAMESPACE]) == [
            entry_key(2), entry_key(3)]

    @pytest.mark.asyncio
    async def test_endpoint_reads_since_and_limit(self, journal, mock_server):
        for _ in range(4):
            await journal.on_klippy_ready()
        handler = mock_server.endpoints["/server/helix/journal"]

        result = await handler(Request(since=1, limit=2))

        assert [e["id"] for e in result["entries"]] == [3, 4]
        assert result["truncated"] is True
        assert result["enabled"] is True

    @pytest.mark.asyncio
    @pytest.mark.parametrize("db_class", [MockDatabase, Moonraker093Database])
    async def test_survives_a_plugin_restart(self, mock_server, temp_gcodes_dir, db_class):
        db = db_class()
        mock_server.components["file_manager"] = MockFileManager(temp_gcodes_dir)
        mock_server.components["database"] = db
        mock_server.components["klippy_apis"] = MockKlippyApis()
        mock_server.components["history"] = MockHistory()
        config = MockConfigHelper(mock_server, {"cleanup_delay": 3600, "enabled": True})

        first = load_component(config)
        await first.component_init()
        first.journal.clock = Clock(helix_journal.time.time())
        await first.journal.on_klippy_disconnect()
        await first.journal.on_klippy_ready()
        # An entry past the age bound and one that is not an entry at all
        await db.insert_item(JOURNAL_NAMESPACE, [entry_key(0)], {
            "id": 0, "time": 1.0, "kind": "klippy_ready", "text": ""})
        await db.insert_item(JOURNAL_NAMESPACE, ["junk"], {"kind": "nonsense"})

        second = load_component(config)
        await second.component_init()

        assert [e["kind"] for e in second.journal.store.entries] == [
            "klippy_disconnect", "klippy_ready"]
        await second.journal.on_klippy_ready()
        assert second.journal.store.entries[-1]["id"] == 3
        remaining = (db.namespaces if hasattr(db, "namespaces") else db.ns)[JOURNAL_NAMESPACE]
        assert sorted(remaining) == [entry_key(1), entry_key(2), entry_key(3)]

    @pytest.mark.asyncio
    async def test_a_restart_mid_print_picks_up_the_open_job(self, helix_print_component):
        history = helix_print_component.server.components["history"]

        class Job:
            filename = "benchy.gcode"
            status = "in_progress"

        history.current_job = Job()
        history.current_job_id = "00000B"
        await helix_print_component.component_init()

        assert helix_print_component.journal.job == {"job_id": "00000B",
                                                     "filename": "benchy.gcode"}
