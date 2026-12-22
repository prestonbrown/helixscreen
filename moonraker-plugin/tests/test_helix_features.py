# SPDX-License-Identifier: GPL-3.0-or-later
"""
The plugin's feature framework: the status `features` map with its opt-in and
own-switch rules, and the helix-initiated job marker.

Run with: pytest tests/test_helix_features.py -v
"""

import asyncio
import json
import logging
import subprocess
import time
from pathlib import Path

import pytest

import sys
sys.path.insert(0, str(Path(__file__).parent.parent))
sys.path.insert(0, str(Path(__file__).parent))

import helix_print
from helix_print import (
    HELIX_BINDING_MAX_AGE_S,
    HELIX_JOB_KINDS,
    HELIX_JOBS_NAMESPACE,
    HELIX_MARKER_TTL_S,
    HELIX_SCREEN_NAMESPACE,
    PLUGIN_FEATURES_KEY,
    SIBLING_LOAD_ERRORS,
    HelixJobMarkers,
    JobBinding,
    load_component,
)
from moonraker_fakes import (
    MockConfigHelper, MockDatabase, MockFileManager, MockHistory, MockKlippyApis, MockWebRequest,
    Moonraker093Database,
)


async def _status(component, mock_server):
    return await mock_server.endpoints["/server/helix/status"](MockWebRequest({}))


async def _opt_in(component, record):
    await component.database.insert_item(
        HELIX_SCREEN_NAMESPACE, PLUGIN_FEATURES_KEY, record
    )


# A history job's start_time
T0 = 1700000000.25


def _job_config(mock_server, gcodes_dir, database, **options):
    mock_server.components["file_manager"] = MockFileManager(gcodes_dir)
    mock_server.components["database"] = database
    mock_server.components["klippy_apis"] = MockKlippyApis()
    mock_server.components["history"] = MockHistory()
    return MockConfigHelper(mock_server, dict(
        {"cleanup_delay": 3600, "enabled": True}, **options))


class FakeClock:
    def __init__(self):
        self.now = 1000.0

    def __call__(self):
        return self.now


# ============================================================================
# Features map
# ============================================================================

class TestFeaturesMap:

    @pytest.mark.asyncio
    @pytest.mark.parametrize("register, opt_in, broken_store, expected", [
        ({"acts": False}, None, False, (True, True, None)),
        ({"acts": True}, None, False, (True, False, None)),
        ({"acts": False}, False, False, (True, False, None)),
        ({"acts": True}, True, False, (True, True, None)),
        ({"acts": True}, "yes", False, (True, False, None)),
        ({"acts": True, "switch": "raises"}, None, False, (True, False, None)),
        ({"acts": False, "available": False, "reason": "moonraker<0.9"}, True, False,
         (False, False, "moonraker<0.9")),
        ({"acts": False}, None, True, (True, True, None)),
        ({"acts": True}, None, True, (True, False, None)),
        (None, True, False, None),
    ], ids=["observer_default", "actor_default", "observer_opted_out", "actor_opted_in",
            "non_bool_opt_in", "switch_raises", "unavailable", "unreadable_store_observer",
            "unreadable_store_actor", "unknown_feature"])
    async def test_what_the_map_says_and_whether_it_is_enabled(
        self, helix_print_component, mock_server, register, opt_in, broken_store, expected
    ):
        await helix_print_component.component_init()

        async def raises(*args, **kwargs):
            raise RuntimeError("store unreadable")

        if register is not None:
            kwargs = dict(register)
            if kwargs.get("switch"):
                kwargs["switch"] = raises
            helix_print_component.register_feature("demo", 3, **kwargs)
        if opt_in is not None:
            await _opt_in(helix_print_component, {"demo": opt_in})
        if broken_store:
            helix_print_component.database.get_item = raises

        result = await _status(helix_print_component, mock_server)

        assert result["api"] == 2
        entry = result["features"].get("demo")
        assert entry == (None if expected is None else dict(
            zip(("available", "enabled", "reason"), expected), version=3))
        enabled = expected is not None and expected[1]
        assert await helix_print_component.feature_enabled("demo") is enabled

    @pytest.mark.asyncio
    async def test_an_owned_switch_ignores_plugin_features(self, helix_print_component,
                                                           mock_server):
        await helix_print_component.component_init()
        switch_value = {"on": False}

        async def switch():
            return switch_value["on"]

        helix_print_component.register_feature("plr", 1, acts=True, switch=switch)
        await _opt_in(helix_print_component, {"plr": True})

        features = (await _status(helix_print_component, mock_server))["features"]
        assert features["plr"]["enabled"] is False
        assert await helix_print_component.feature_enabled("plr") is False

        switch_value["on"] = True
        await _opt_in(helix_print_component, {"plr": False})

        features = (await _status(helix_print_component, mock_server))["features"]
        assert features["plr"]["enabled"] is True
        assert await helix_print_component.feature_enabled("plr") is True

    @pytest.mark.asyncio
    async def test_a_switch_that_raises_reads_off(self, helix_print_component):
        await helix_print_component.component_init()
        async def switch():
            raise RuntimeError("store unreadable")

        helix_print_component.register_feature("plr", 1, acts=True, switch=switch)

        assert await helix_print_component.feature_enabled("plr") is False

    @pytest.mark.asyncio
    async def test_an_unknown_feature_is_off_and_not_reported(
        self, helix_print_component, mock_server
    ):
        await helix_print_component.component_init()
        await _opt_in(helix_print_component, {"no_such_feature": True})

        features = (await _status(helix_print_component, mock_server))["features"]

        assert "no_such_feature" not in features
        assert await helix_print_component.feature_enabled("no_such_feature") is False

    @pytest.mark.asyncio
    async def test_an_unavailable_feature_is_never_enabled(self, helix_print_component,
                                                           mock_server):
        await helix_print_component.component_init()
        helix_print_component.register_feature(
            "event_journal", 1, acts=False, available=False, reason="moonraker<0.9"
        )
        await _opt_in(helix_print_component, {"event_journal": True})

        entry = (await _status(helix_print_component, mock_server))["features"][
            "event_journal"
        ]

        assert entry == {
            "version": 1, "available": False, "enabled": False, "reason": "moonraker<0.9",
        }
        assert await helix_print_component.feature_enabled("event_journal") is False

    @pytest.mark.asyncio
    async def test_an_unreadable_settings_store_reads_as_defaults(
        self, helix_print_component, mock_server
    ):
        await helix_print_component.component_init()
        async def broken_get_item(*args, **kwargs):
            raise RuntimeError("database locked")

        helix_print_component.register_feature("journal", 1, acts=False)
        helix_print_component.register_feature("print_hooks", 1, acts=True)
        helix_print_component.database.get_item = broken_get_item

        features = (await _status(helix_print_component, mock_server))["features"]

        assert features["journal"]["enabled"] is True
        assert features["print_hooks"]["enabled"] is False


class TestModuleFeatures:
    """A sibling module that fails disables only the feature built on it."""

    def test_a_sibling_that_raises_on_import_records_why(self, tmp_path, monkeypatch):
        (tmp_path / "helix_broken.py").write_text("raise ImportError('needs 3.12')\n")
        (tmp_path / "helix_fine.py").write_text("VALUE = 7\n")
        monkeypatch.setattr(helix_print, "__file__", str(tmp_path / "helix_print.py"))

        broken = helix_print._load_sibling("helix_broken")
        fine = helix_print._load_sibling("helix_fine")
        missing = helix_print._load_sibling("helix_absent")

        assert broken is None
        assert "needs 3.12" in SIBLING_LOAD_ERRORS["helix_broken"]
        assert fine is not None and fine.VALUE == 7
        assert "helix_fine" not in SIBLING_LOAD_ERRORS
        assert missing is None
        assert SIBLING_LOAD_ERRORS["helix_absent"] == "module_missing"

    @pytest.mark.asyncio
    async def test_a_failed_converter_module_reports_unavailable(
        self, helix_print_component, mock_server, monkeypatch
    ):
        monkeypatch.setattr(helix_print, "helix_3mf", None)
        monkeypatch.setitem(SIBLING_LOAD_ERRORS, "helix_3mf", "load_failed: SyntaxError")
        helix_print_component.register_feature("journal", 1, acts=False)
        await helix_print_component.component_init()

        features = (await _status(helix_print_component, mock_server))["features"]

        assert features["convert_3mf"]["available"] is False
        assert features["convert_3mf"]["enabled"] is False
        assert features["convert_3mf"]["reason"] == "load_failed: SyntaxError"
        assert features["journal"]["enabled"] is True

# ============================================================================
# Helix-initiated job marker
# ============================================================================

# Each row is what happens to one HelixJobMarkers, in order. ("bind", file,
# job id, kind) and ("ask", job id, file, kind) expect that kind, or None.
_MARKER_STEPS = {
    **{kind: [("mark", "benchy.gcode", kind), ("bind", "benchy.gcode", "00001A", kind),
              ("ask", "00001A", "benchy.gcode", kind)] for kind in HELIX_JOB_KINDS},
    "a_foreign_job_leaves_the_marker_waiting": [
        ("mark", "benchy.gcode", "plr_resume"), ("bind", "other.gcode", "00001B", None),
        ("ask", "00001B", "other.gcode", None),
        ("bind", "benchy.gcode", "00001C", "plr_resume")],
    "expired": [
        ("mark", "benchy.gcode", "print_modified"), ("wait", HELIX_MARKER_TTL_S + 0.1),
        ("bind", "benchy.gcode", "00001A", None), ("ask", "00001A", "benchy.gcode", None)],
    "binds_once": [
        ("mark", "benchy.gcode", "print_modified"),
        ("bind", "benchy.gcode", "00001A", "print_modified"),
        ("bind", "benchy.gcode", "00001B", None)],
    "oldest_binds_first": [
        ("mark", "benchy.gcode", "print_modified"), ("wait", 1),
        ("mark", "benchy.gcode", "plr_resume"),
        ("bind", "benchy.gcode", "00001A", "print_modified"),
        ("bind", "benchy.gcode", "00001B", "plr_resume")],
    "int_job_id": [
        ("mark", "benchy.gcode", "plr_resume"), ("bind", "benchy.gcode", 0x1A, "plr_resume"),
        ("ask", "00001A", "benchy.gcode", "plr_resume")],
    "unmark_withdraws_the_newest": [
        ("mark", "benchy.gcode", "print_modified"), ("wait", 1),
        ("mark", "benchy.gcode", "plr_resume"), ("unmark", "benchy.gcode", True),
        ("bind", "benchy.gcode", "00001A", "print_modified"),
        ("unmark", "benchy.gcode", False)],
    "both_names_of_a_renamed_job": [
        ("mark", "link.gcode", "plr_resume", "benchy.gcode"),
        ("bind", "link.gcode", "00001A", "plr_resume"),
        ("ask", "00001A", "benchy.gcode", "plr_resume"),
        ("ask", "00001A", "link.gcode", "plr_resume"), ("ask", "00001A", "cube.gcode", None)],
}


@pytest.mark.parametrize("row", _MARKER_STEPS)
def test_job_markers(row):
    clock = FakeClock()
    markers = HelixJobMarkers(clock)
    for number, (step, *args) in enumerate(_MARKER_STEPS[row]):
        where = f"{row} step {number}: {step} {args}"
        if step == "mark":
            markers.mark(*args)
        elif step == "wait":
            clock.now += args[0]
        elif step == "bind":
            binding = markers.bind(args[0], args[1], T0)
            assert getattr(binding, "kind", None) == args[2], where
        elif step == "ask":
            assert markers.kind_of(args[0], args[1], T0) == args[2], where
        else:
            assert markers.unmark(args[0]) is args[1], where


def test_an_unknown_kind_is_refused():
    with pytest.raises(ValueError):
        HelixJobMarkers(FakeClock()).mark("benchy.gcode", "print_started")


def _stage_modified(gcodes: Path) -> MockWebRequest:
    (gcodes / "benchy.gcode").write_text("G28\n")
    (gcodes / ".helix_temp").mkdir(exist_ok=True)
    (gcodes / ".helix_temp" / "modified_1_benchy.gcode").write_text("G28\nG1\n")
    return MockWebRequest({
        "original_filename": "benchy.gcode",
        "temp_file_path": ".helix_temp/modified_1_benchy.gcode",
        "modifications": [],
    })


def _added(filename, job_id, start_time=None):
    return {
        "action": "added",
        "job": {
            "filename": filename,
            "job_id": job_id,
            "start_time": T0 if start_time is None else start_time,
        },
    }


class TestJobMarkerWiring:

    @pytest.mark.asyncio
    async def test_print_modified_marks_its_job(self, helix_print_component,
                                                mock_server, temp_gcodes_dir):
        await helix_print_component.component_init()
        result = await mock_server.endpoints["/server/helix/print_modified"](
            _stage_modified(Path(temp_gcodes_dir))
        )

        await helix_print_component._on_history_changed(
            _added(result["print_filename"], "00002A")
        )

        assert helix_print_component.helix_initiated(
            "00002A", result["print_filename"], T0
        ) == "print_modified"
        stored = helix_print_component.database.namespaces[HELIX_JOBS_NAMESPACE]
        assert stored["00002A"]["kind"] == "print_modified"

    @pytest.mark.asyncio
    async def test_a_job_another_client_started_is_not_helix_initiated(
        self, helix_print_component
    ):
        await helix_print_component.component_init()
        helix_print_component.mark_helix_initiated("benchy.gcode", "plr_resume")

        await helix_print_component._on_history_changed(_added("other.gcode", "00002B"))

        assert helix_print_component.helix_initiated("00002B", "other.gcode", T0) is None
        assert HELIX_JOBS_NAMESPACE not in helix_print_component.database.namespaces

    @pytest.mark.asyncio
    async def test_a_binding_survives_a_restart_and_old_ones_are_dropped(
        self, mock_server, temp_gcodes_dir
    ):
        db = Moonraker093Database()
        config = _job_config(mock_server, temp_gcodes_dir, db)

        first = load_component(config)
        await first.component_init()
        first.mark_helix_initiated("benchy.gcode", "plr_resume")
        await first._on_history_changed(_added("benchy.gcode", "00003A"))
        now = time.time()
        good = {"kind": "plr_resume", "filenames": ["a.gcode"], "start_time": T0,
                "bound_at": now}
        dropped = [
            dict(good, bound_at=now - HELIX_BINDING_MAX_AGE_S - 10),
            {k: v for k, v in good.items() if k != "bound_at"},
            {k: v for k, v in good.items() if k != "filenames"},
            {k: v for k, v in good.items() if k != "start_time"},
            dict(good, filenames=[]),
            dict(good, start_time="x"),
            {"kind": "plr_resume", "filename": "a.gcode", "bound_at": now},
        ]
        for number, record in enumerate(dropped):
            await db.insert_item(HELIX_JOBS_NAMESPACE, [f"00000{number}"], record)

        second = load_component(config)
        await second.component_init()

        assert second.helix_initiated("00003A", "benchy.gcode", T0) == "plr_resume"
        assert set(db.ns[HELIX_JOBS_NAMESPACE]) == {"00003A"}


class TestJobIdReuse:
    """History reuses job ids, so a binding must not outlive its job."""

    @pytest.fixture
    def db(self):
        return Moonraker093Database()

    @pytest.fixture
    def config(self, mock_server, temp_gcodes_dir, db):
        return _job_config(mock_server, temp_gcodes_dir, db)

    @pytest.mark.asyncio
    @pytest.mark.parametrize("how, filename, start_time, kind", [
        ("bound_this_run", "benchy.gcode", T0, "plr_resume"),
        ("bound_this_run", "cube.gcode", T0, None),
        # History cleared: another client's print gets the same id.
        ("id_added_again", "benchy.gcode", T0, None),
        # Stored by an earlier run, whose added event for a reused id was missed.
        ("stored", "benchy.gcode", T0, "plr_resume"),
        ("stored", "cube.gcode", T0, None),
        ("stored", "benchy.gcode", T0 + 3600, None),
    ])
    async def test_a_binding_answers_only_for_its_own_job(
        self, config, db, how, filename, start_time, kind
    ):
        if how == "stored":
            await db.insert_item(
                HELIX_JOBS_NAMESPACE, ["00002A"],
                {"kind": "plr_resume", "filenames": ["benchy.gcode"], "start_time": T0,
                 "bound_at": time.time()},
            )
        component = load_component(config)
        await component.component_init()
        if how != "stored":
            component.mark_helix_initiated("benchy.gcode", "plr_resume")
            await component._on_history_changed(_added("benchy.gcode", "00002A"))
        if how == "id_added_again":
            await component._on_history_changed(_added("benchy.gcode", "00002A"))
            assert "00002A" not in db.ns.get(HELIX_JOBS_NAMESPACE, {})

        assert component.helix_initiated("00002A", filename, start_time) == kind

    @pytest.mark.asyncio
    async def test_a_failed_drop_of_a_reused_ids_binding_warns(self, config, db, caplog):
        component = load_component(config)
        await component.component_init()
        component.mark_helix_initiated("benchy.gcode", "plr_resume")
        await component._on_history_changed(_added("benchy.gcode", "00002A"))

        async def broken_delete(*args, **kwargs):
            raise RuntimeError("database locked")

        db.delete_item = broken_delete
        with caplog.at_level(logging.DEBUG):
            await component._on_history_changed(_added("benchy.gcode", "00002A", T0 + 1))

        warnings = [r for r in caplog.records if r.levelno == logging.WARNING]
        assert any("00002A" in r.getMessage() for r in warnings)

    @pytest.mark.asyncio
    async def test_old_bindings_are_pruned_on_each_bind(self, config, db):
        component = load_component(config)
        await component.component_init()
        component.job_markers.restore(
            "000001",
            JobBinding("plr_resume", ["old.gcode"], T0,
                       time.time() - HELIX_BINDING_MAX_AGE_S - 1),
        )
        await db.insert_item(HELIX_JOBS_NAMESPACE, ["000001"], {"kind": "plr_resume"})

        await component._on_history_changed(_added("other.gcode", "00002B"))

        assert component.helix_initiated("000001", "old.gcode", T0) is None
        assert "000001" not in db.ns[HELIX_JOBS_NAMESPACE]


class TestUnmark:

    @pytest.mark.asyncio
    async def test_a_failed_print_modified_start_leaves_no_marker(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        await helix_print_component.component_init()
        helix_print_component.klippy_apis.run_gcode.side_effect = RuntimeError("klippy down")

        with pytest.raises(Exception):
            await mock_server.endpoints["/server/helix/print_modified"](
                _stage_modified(Path(temp_gcodes_dir))
            )

        assert helix_print_component.job_markers.pending_count() == 0



class TestFinishRename:
    """_patch_history_entry renames a finished print_modified job to the
    original file; the job still answers to that name."""

    @pytest.mark.asyncio
    async def test_a_print_modified_job_reads_helix_initiated_after_the_rename(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        history = mock_server.components["history"]
        await helix_print_component.component_init()
        result = await mock_server.endpoints["/server/helix/print_modified"](
            _stage_modified(Path(temp_gcodes_dir))
        )
        link = result["print_filename"]
        history.add_job("00002A", filename=link, start_time=T0)
        await helix_print_component._on_history_changed(_added(link, "00002A"))

        await helix_print_component._on_job_state_changed(
            None, {"state": "printing", "filename": link},
            {"state": "complete", "filename": link},
        )

        job, _job_id = history.save_job_calls[-1]
        assert job.filename == "benchy.gcode"
        assert helix_print_component.helix_initiated(
            "00002A", job.filename, job.start_time
        ) == "print_modified"
        assert helix_print_component.helix_initiated("00002A", link, T0) == "print_modified"

def test_a_raising_extra_leaves_the_features_entry_whole(helix_print_component):
    async def boom():
        raise RuntimeError("probe failed")

    helix_print_component.register_feature("broken", 1, acts=False, extra=boom)
    features = asyncio.run(helix_print_component._features_status())
    assert features["broken"] == {"version": 1, "available": True, "enabled": True,
                                  "reason": None}


# ============================================================================
# [helix_print] enabled: False, and a feature that fails to start
# ============================================================================

FEATURE_MODULE_NAMES = ("plr", "file_analysis", "event_journal", "config_edit",
                        "server_edits", "print_hooks", "convert_3mf",
                        "fit_check_blocks_autostart")


@pytest.fixture
def disabled_component(mock_server, temp_gcodes_dir):
    return load_component(_job_config(
        mock_server, temp_gcodes_dir, MockDatabase(), enabled=False))


class TestPluginDisabled:

    @pytest.mark.asyncio
    async def test_every_feature_reads_plugin_disabled(self, disabled_component, mock_server):
        await disabled_component.component_init()
        features = (await _status(disabled_component, mock_server))["features"]
        assert set(FEATURE_MODULE_NAMES) <= set(features)
        for name, entry in features.items():
            assert (entry["available"], entry["enabled"], entry["reason"]) == \
                (False, False, "plugin_disabled"), name
            assert await disabled_component.feature_enabled(name) is False

    @pytest.mark.asyncio
    async def test_no_feature_module_starts(self, disabled_component, mock_server):
        """Nothing a module registers exists, so nothing can send gcode, write
        a config file, record an event or run a worker."""
        await disabled_component.component_init()
        assert disabled_component.print_hooks is None
        assert disabled_component.fit_check is None
        assert disabled_component.journal is None
        assert disabled_component.analysis is None
        assert disabled_component.plr is None
        for path in ("/server/helix/config_edit", "/server/helix/config",
                     "/server/helix/print_edited", "/server/helix/journal",
                     "/server/helix/analysis", "/server/helix/print_hooks/screen_start"):
            assert path not in mock_server.endpoints, path
        assert "/server/helix/status" in mock_server.endpoints

class TestFeatureStartIsolation:

    @pytest.mark.asyncio
    @pytest.mark.parametrize("failing, feature, reason", [
        ("load", "event_journal", "start_failed: RuntimeError: store unreadable"),
        ("constructor", "config_edit", "start_failed: ValueError: bad"),
    ])
    async def test_a_feature_that_fails_to_start_disables_only_itself(
        self, helix_print_component, mock_server, monkeypatch, failing, feature, reason
    ):
        import helix_config
        import helix_journal

        class Broken(helix_journal.HelixJournal):
            async def load(self):
                raise RuntimeError("store unreadable")

        def broken(helix):
            raise ValueError("bad")

        if failing == "load":
            monkeypatch.setattr(helix_journal, "HelixJournal", Broken)
        else:
            monkeypatch.setattr(helix_config, "HelixConfig", broken)
        # A listed printer, so plr can run.
        await mock_server.components["database"].insert_item(
            HELIX_SCREEN_NAMESPACE, "plr_profile", {"tier": 1})
        await helix_print_component.component_init()

        features = (await _status(helix_print_component, mock_server))["features"]
        assert features[feature]["available"] is False
        assert features[feature]["reason"] == reason
        others = {"config_edit", "server_edits", "file_analysis", "plr", "print_hooks",
                  "event_journal"} - {feature}
        for name in others:
            assert features[name]["available"] is True, name
        assert "/server/helix/print_modified" in mock_server.endpoints


@pytest.mark.asyncio
async def test_analysis_starts_only_after_recovery_knows_its_job(
    helix_print_component, monkeypatch
):
    """Analysis prunes layer indexes as it starts; recovery's job names the
    ones it must keep, so that job is loaded first."""
    order = []
    loop = helix_print_component.eventloop
    monkeypatch.setattr(loop, "register_callback",
                        lambda cb, *a: order.append(getattr(cb, "__qualname__", cb)),
                        raising=False)
    import helix_plr
    real_load = helix_plr.HelixPlr.load_job

    async def load_job(self):
        order.append("load_job")
        return await real_load(self)

    monkeypatch.setattr(helix_plr.HelixPlr, "load_job", load_job)
    await helix_print_component.component_init()
    assert "HelixAnalysis.start" in order
    assert order.index("load_job") < order.index("HelixAnalysis.start")


def test_moonraker_import_shape_loads_every_sibling():
    """Moonraker path-loads the component with the plugin dir NOT on sys.path,
    so a sibling's `from X import ...` only resolves when helix_print.py loads
    X first (prestonbrown/helixscreen#1885: helix_storage imports helix_photos).
    These tests put the plugin dir on sys.path, which is why the bug never
    showed here: this case runs the import in a bare subprocess instead,
    isolated (-I) so a PYTHONPATH naming the plugin dir cannot hide it."""
    code = (
        "import importlib.util, json, sys\n"
        "spec = importlib.util.spec_from_file_location('helix_print', sys.argv[1])\n"
        "module = importlib.util.module_from_spec(spec)\n"
        "sys.modules['helix_print'] = module\n"
        "spec.loader.exec_module(module)\n"
        "print(json.dumps(sorted(module.SIBLING_LOAD_ERRORS)))\n"
    )
    plugin = Path(__file__).resolve().parent.parent / "helix_print.py"
    out = subprocess.run(
        [sys.executable, "-I", "-c", code, str(plugin)],
        capture_output=True, text=True, cwd="/", check=True,
    )
    assert json.loads(out.stdout) == []
