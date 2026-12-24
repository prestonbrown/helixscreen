# SPDX-License-Identifier: GPL-3.0-or-later
"""
Unit tests for the helix_print Moonraker plugin.

These tests verify the plugin's core functionality without requiring
a running Moonraker instance. They use mocks to simulate Moonraker's
server, file manager, and history components.

Run with: pytest tests/test_helix_print.py -v
"""

import os
import time
from pathlib import Path
from unittest.mock import AsyncMock

import pytest

# Import the plugin (adjust path as needed)
import sys
sys.path.insert(0, str(Path(__file__).parent.parent))

from helix_print import DB_RECORD_MAX_AGE, HELIX_NAMESPACE, HelixPrint, PrintInfo, load_component
from moonraker_fakes import (
    MockConfigHelper, MockDatabase, MockFileManager, MockKlippy, MockKlippyApis, MockHistory,
    MockServer, MockWebRequest, Moonraker093Database,
)


# ============================================================================
# Component Initialization Tests
# ============================================================================

def _write(gcodes_dir, *names, text="G28\n"):
    for name in names:
        path = Path(gcodes_dir) / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text)


def _print_request(original="benchy.gcode", temp=".helix_temp/mod_benchy.gcode", **extra):
    params = {"original_filename": original, "temp_file_path": temp, "modifications": []}
    params.update(extra)
    return MockWebRequest(params)


def test_default_config(mock_server):
    component = load_component(MockConfigHelper(mock_server))

    assert component.temp_dir == ".helix_temp"
    assert component.symlink_dir == ".helix_print"
    assert component.cleanup_delay == 86400  # 24 hours
    assert component.enabled is True
    # A slicer's upload-and-print of a .gcode.3mf only works with this on.
    assert component.start_3mf_on_upload is True


class TestPrintModifiedAPI:
    """Tests for the /server/helix/print_modified endpoint (path-based API)."""

    @pytest.mark.asyncio
    async def test_prints_the_copy_through_a_link_over_an_old_one(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        """The link names the original's whole path, so a client recovers it
        from print_stats alone. The start goes through klippy_apis:
        klippy_connection has no run_gcode."""
        gcodes = Path(temp_gcodes_dir)
        _write(gcodes, "prints/2024/benchy.gcode")
        _write(gcodes, ".helix_temp/mod_benchy.gcode", text="G28\n; modified\n")
        link = ".helix_print/full/prints/2024/benchy.gcode"
        (gcodes / link).parent.mkdir(parents=True)
        (gcodes / link).symlink_to("/nonexistent")
        await helix_print_component.component_init()

        result = await mock_server.endpoints["/server/helix/print_modified"](
            _print_request("prints/2024/benchy.gcode", modifications=["test_mod"]))

        assert result["status"] == "printing"
        assert result["original_filename"] == "prints/2024/benchy.gcode"
        assert result["temp_filename"] == ".helix_temp/mod_benchy.gcode"
        assert result["print_filename"] == link
        assert (gcodes / link).is_symlink()
        assert (gcodes / link).read_text() == "G28\n; modified\n"
        mock_server.components["klippy_apis"].run_gcode.assert_awaited_once_with(
            f'SDCARD_PRINT_FILE FILENAME="{link}"')
        assert list(helix_print_component.active_prints) == [link]
        info = helix_print_component.active_prints[link]
        assert info.original_filename == "prints/2024/benchy.gcode"
        assert info.modifications == ["test_mod"]

    @pytest.mark.asyncio
    @pytest.mark.parametrize("enabled, original, message", [
        (True, "nonexistent.gcode", "not found"),
        (False, "benchy.gcode", "disabled"),
    ])
    async def test_a_refused_request_starts_nothing(
        self, helix_print_component, mock_server, temp_gcodes_dir, enabled, original, message
    ):
        _write(temp_gcodes_dir, "benchy.gcode", ".helix_temp/mod_benchy.gcode")
        await helix_print_component.component_init()
        helix_print_component.enabled = enabled

        with pytest.raises(Exception) as exc_info:
            await mock_server.endpoints["/server/helix/print_modified"](
                _print_request(original))

        assert message in str(exc_info.value).lower()
        mock_server.components["klippy_apis"].run_gcode.assert_not_awaited()


class TestPrintModifiedToolsMap:
    """#2038: a print the plugin starts carries the app's tool map to a
    Moonraker whose start_print takes one (Z-Mod's print_start_tools)."""

    @staticmethod
    def _stage(temp_gcodes_dir):
        _write(temp_gcodes_dir, "benchy.gcode", ".helix_temp/mod_benchy.gcode")

    @staticmethod
    def _tools_start_print(apis):
        calls = []

        async def start_print(filename, wait_klippy_started=False, user=None, tools=None):
            calls.append((filename, tools))

        apis.start_print = start_print
        return calls

    @pytest.mark.asyncio
    @pytest.mark.parametrize("takes_tools, tools, mapped, plain", [
        (True, "2,,1", [(".helix_print/full/benchy.gcode", "2,,1")], 0),
        (False, "2,1", [], 1),
        (True, None, [], 1),
    ])
    async def test_which_start_call_the_print_takes(
        self, helix_print_component, mock_server, temp_gcodes_dir,
        takes_tools, tools, mapped, plain
    ):
        self._stage(temp_gcodes_dir)
        await helix_print_component.component_init()
        apis = mock_server.components["klippy_apis"]
        calls = self._tools_start_print(apis)
        if not takes_tools:
            async def start_print(filename, wait_klippy_started=False, user=None):
                calls.append((filename, "stock start_print"))

            apis.start_print = start_print

        extra = {} if tools is None else {"tools": tools}
        result = await mock_server.endpoints["/server/helix/print_modified"](
            _print_request(**extra))

        assert result["status"] == "printing"
        assert calls == mapped
        assert [c.args[0] for c in apis.run_gcode.await_args_list] == [
            'SDCARD_PRINT_FILE FILENAME=".helix_print/full/benchy.gcode"'] * plain

    @pytest.mark.asyncio
    @pytest.mark.parametrize("tools", ["2;M112", "T0=2", "1, 2", "x" * 600])
    async def test_a_malformed_map_starts_nothing(
        self, helix_print_component, mock_server, temp_gcodes_dir, tools
    ):
        self._stage(temp_gcodes_dir)
        await helix_print_component.component_init()
        apis = mock_server.components["klippy_apis"]
        calls = self._tools_start_print(apis)

        handler = mock_server.endpoints["/server/helix/print_modified"]
        with pytest.raises(Exception, match="400"):
            await handler(_print_request(tools=tools))

        assert calls == []
        assert apis.run_gcode.await_count == 0
        assert (Path(temp_gcodes_dir) / ".helix_temp" / "mod_benchy.gcode").exists()

    @pytest.mark.asyncio
    async def test_status_says_whether_the_map_reaches_moonraker(
        self, helix_print_component, mock_server
    ):
        await helix_print_component.component_init()
        apis = mock_server.components["klippy_apis"]
        status = mock_server.endpoints["/server/helix/status"]

        self._tools_start_print(apis)
        entry = (await status(MockWebRequest({})))["features"]["print_start_tools"]
        assert entry["available"] is True
        assert entry["enabled"] is True

        async def start_print(filename, wait_klippy_started=False, user=None):
            pass

        apis.start_print = start_print
        entry = (await status(MockWebRequest({})))["features"]["print_start_tools"]
        assert entry["available"] is False
        assert entry["enabled"] is False
        assert entry["reason"] == "start_print_takes_no_tools"


class TestPathValidation:
    """Tests for path validation and security."""

    @pytest.mark.asyncio
    @pytest.mark.parametrize("original, temp, link_to, refused", [
        ("benchy.gcode", "benchy.gcode", None, "400"),
        ("benchy.gcode", "other.gcode", None, "400"),
        ("benchy.gcode", "prints/mod_benchy.gcode", None, "400"),
        ("benchy.gcode", ".helix_temp/nested/mod_benchy.gcode", None, "400"),
        ("benchy.gcode", ".helix_print/mod_benchy.gcode", None, "400"),
        ("benchy.gcode", ".helix_temp/mod_benchy.gcode", "benchy.gcode", "400"),
        (".helix_temp/mod_benchy.gcode", ".helix_temp/mod_benchy.gcode", None, "400.*original"),
        # Where the link dir is visible the app stages here, whatever temp_dir says.
        ("benchy.gcode", "helix_staging/modified_1_benchy.gcode", None, None),
    ])
    async def test_the_copy_must_be_its_own_file_in_a_staging_dir(
        self, helix_print_component, mock_server, temp_gcodes_dir,
        original, temp, link_to, refused
    ):
        """A failed start deletes the copy, so a copy path naming the original
        or another user file would delete that file."""
        gcodes = Path(temp_gcodes_dir)
        _write(gcodes, original)
        if link_to:
            (gcodes / temp).parent.mkdir(parents=True, exist_ok=True)
            (gcodes / temp).symlink_to(gcodes / link_to)
        else:
            _write(gcodes, temp)
        await helix_print_component.component_init()
        apis = mock_server.components["klippy_apis"]
        if refused:
            apis.run_gcode.side_effect = RuntimeError("klippy down")
        handler = mock_server.endpoints["/server/helix/print_modified"]
        request = _print_request(original, temp)

        if refused is None:
            assert (await handler(request))["status"] == "printing"
            return
        with pytest.raises(Exception, match=refused):
            await handler(request)
        assert (gcodes / original).read_text() == "G28\n"
        assert (gcodes / temp).read_text() == "G28\n"
        apis.run_gcode.assert_not_awaited()

    @staticmethod
    def _stage_nested(gcodes_dir):
        _write(gcodes_dir, "prints/2024/benchy.gcode", ".helix_temp/mod_benchy.gcode")
        return _print_request("prints/2024/benchy.gcode")

    @pytest.mark.asyncio
    @pytest.mark.parametrize("original,link", [
        ("prints/benchy.gcode.3mf", ".helix_print/full/prints/benchy.gcode"),
        ("prints/benchy.3MF", ".helix_print/full/prints/benchy.gcode"),
    ])
    async def test_a_3mf_original_links_under_a_gcode_name(
        self, helix_print_component, mock_server, temp_gcodes_dir, original, link
    ):
        """Klipper's virtual_sdcard opens only .gcode/.g/.gco names, so the
        link for a .3mf original carries the .gcode name it stands for, while
        the original keeps its own name for history."""
        gcodes = Path(temp_gcodes_dir)
        (gcodes / "prints").mkdir()
        (gcodes / original).write_bytes(b"PK\x03\x04")
        (gcodes / ".helix_temp").mkdir()
        (gcodes / ".helix_temp" / "plate.gcode").write_text("G28\n")
        await helix_print_component.component_init()

        result = await mock_server.endpoints["/server/helix/print_modified"](
            MockWebRequest({
                "original_filename": original,
                "temp_file_path": ".helix_temp/plate.gcode",
                "modifications": [],
            })
        )

        assert result["print_filename"] == link
        assert result["original_filename"] == original
        assert (gcodes / link).is_symlink()
        apis = mock_server.components["klippy_apis"]
        apis.run_gcode.assert_awaited_with(f'SDCARD_PRINT_FILE FILENAME="{link}"')

    @pytest.mark.asyncio
    async def test_rejects_a_symlink_path_that_escapes(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        """A directory under the symlink dir that links back into the user's
        files cannot carry the print symlink there, where it would replace the
        original itself."""
        request = self._stage_nested(temp_gcodes_dir)
        await helix_print_component.component_init()
        user_dir = Path(temp_gcodes_dir) / "prints"
        full_dir = Path(temp_gcodes_dir) / ".helix_print" / "full"
        full_dir.mkdir(parents=True, exist_ok=True)
        (full_dir / "prints").symlink_to(user_dir)

        with pytest.raises(Exception) as exc_info:
            await mock_server.endpoints["/server/helix/print_modified"](request)

        assert "traversal" in str(exc_info.value).lower()
        original = user_dir / "2024" / "benchy.gcode"
        assert not original.is_symlink()
        assert original.read_text() == "G28\n"

    @pytest.mark.asyncio
    async def test_cleanup_removes_the_empty_directories(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        request = self._stage_nested(temp_gcodes_dir)
        await helix_print_component.component_init()
        result = await mock_server.endpoints["/server/helix/print_modified"](request)
        symlink_root = Path(temp_gcodes_dir) / ".helix_print"
        full_dir = symlink_root / "full"
        # A sibling keeps its directory; only what empties goes.
        (full_dir / "prints" / "keep.gcode").write_text("")

        info = helix_print_component.active_prints[result["print_filename"]]
        await helix_print_component._schedule_cleanup(info)

        assert not (full_dir / "prints" / "2024").exists()
        assert (full_dir / "prints").is_dir()
        assert symlink_root.is_dir()

        (full_dir / "prints" / "keep.gcode").unlink()
        helix_print_component._remove_symlink(full_dir / "prints" / "gone.gcode")
        assert not (full_dir / "prints").exists()
        assert symlink_root.is_dir()

    @pytest.mark.asyncio
    async def test_failed_link_leaves_no_directories(
        self, helix_print_component, mock_server, temp_gcodes_dir, monkeypatch
    ):
        request = self._stage_nested(temp_gcodes_dir)
        await helix_print_component.component_init()

        def refuse(symlink_path, target_path):
            raise OSError("link refused")

        monkeypatch.setattr(helix_print_component, "_create_symlink_atomic", refuse)
        with pytest.raises(Exception):
            await mock_server.endpoints["/server/helix/print_modified"](request)

        symlink_root = Path(temp_gcodes_dir) / ".helix_print"
        assert symlink_root.is_dir()
        assert not (symlink_root / "full").exists()


# ============================================================================
# History Patching Tests
# ============================================================================

def _print_info(job_id="00001A", modifications=None):
    info = PrintInfo(
        original_filename="prints/benchy.gcode",
        temp_filename=".helix_temp/mod_benchy.gcode",
        symlink_filename=".helix_print/abcd_benchy.gcode",
        modifications=modifications if modifications is not None else ["pa_tuning"],
        start_time=100.0,
    )
    info.job_id = job_id
    return info


def _helix_entry(job):
    return [e for e in job.auxiliary_data if e.get("provider") == "helix_print"]


_SPOOLMAN = {"provider": "spoolman", "name": "spool_id", "value": 7}


class TestHistoryPatching:
    """Tests for rewriting the history entry after a modified print."""

    @pytest.mark.asyncio
    @pytest.mark.parametrize("job_id, saved_id, original, filename, aux, kept", [
        ("00001A", 0x1A, "prints/benchy.gcode", "prints/benchy.gcode", [], []),
        ("00001A", 0x1A, ".helix_print/benchy.gcode", "benchy.gcode", [], []),
        ("00001A", 0x1A, "prints/benchy.gcode", "prints/benchy.gcode", [_SPOOLMAN], [_SPOOLMAN]),
        ("00001A", 0x1A, "prints/benchy.gcode", "prints/benchy.gcode",
         [{"provider": "helix_print", "name": "modifications", "value": {}}], []),
        # A mapping, as before save_job existed, must not be walked into keys.
        ("00001A", 0x1A, "prints/benchy.gcode", "prints/benchy.gcode",
         {"spoolman_id": 7, "other": 1}, []),
        ("00FF01", 0xFF01, "prints/benchy.gcode", "prints/benchy.gcode", [], []),
        (26, 26, "prints/benchy.gcode", "prints/benchy.gcode", [], []),
    ])
    async def test_the_saved_row(
        self, helix_print_component, mock_server, job_id, saved_id, original, filename,
        aux, kept
    ):
        history = mock_server.components["history"]
        history.add_job(job_id, auxiliary_data=aux)
        await helix_print_component.component_init()
        info = _print_info(job_id=job_id)
        info.original_filename = original

        await helix_print_component._patch_history_entry(info, "complete")

        [(job, got_id)] = history.save_job_calls
        assert (got_id, job.filename) == (saved_id, filename)
        # Columns that are not ours survive the round trip
        assert (job.status, job.total_duration) == ("completed", 100.0)
        [ours] = _helix_entry(job)
        assert job.auxiliary_data == kept + [ours]
        assert ours["value"]["original"] == original
        assert ours["value"]["modifications"] == ["pa_tuning"]
        assert ours["value"]["temp_file"] == ".helix_temp/mod_benchy.gcode"

    @pytest.mark.asyncio
    @pytest.mark.parametrize("broken, logged", [
        ("no such job", ""),
        ("no job id", ""),
        ("no save_job", "History rewrite unavailable"),
        ("no PrinterJob", "no PrinterJob"),
        ("save_job raises", ""),
    ])
    async def test_nothing_is_saved_and_nothing_raises(
        self, helix_print_component, mock_server, caplog, monkeypatch, broken, logged
    ):
        history = mock_server.components["history"]
        if broken != "no such job":
            history.add_job("00001A")
        info = _print_info(job_id=None if broken == "no job id" else "00001A")
        if broken == "no save_job":
            class AncientHistory:
                async def get_job(self, job_id):
                    return {"job_id": job_id, "filename": "x.gcode"}

            mock_server.components["history"] = AncientHistory()
        await helix_print_component.component_init()
        if broken == "no PrinterJob":
            monkeypatch.delattr(sys.modules[MockHistory.__module__], "PrinterJob")
        if broken == "save_job raises":
            history.save_job = AsyncMock(side_effect=RuntimeError("database is locked"))

        await helix_print_component._patch_history_entry(info, "complete")

        assert history.save_job_calls == []
        assert logged in caplog.text


class TestHistoryIdCapture:
    """The history id arrives on history's own event, not in print_stats."""

    LINK = ".helix_print/abcd_benchy.gcode"

    @pytest.mark.asyncio
    @pytest.mark.parametrize("action, filename, job_id, kept", [
        ("added", LINK, "00001A", "00001A"),
        ("added", "prints/somebody_elses.gcode", "00001A", None),
        # Only "added" carries an id for a job still being staged.
        ("finished", LINK, "00001A", None),
        ("added", LINK, None, None),
        # print_stats from the job-state route, which never carries an id.
        ("job_state", LINK, "00BEEF", None),
    ])
    async def test_which_events_give_the_print_its_id(
        self, helix_print_component, mock_server, action, filename, job_id, kept
    ):
        history = mock_server.components["history"]
        history.add_job("00001A")
        await helix_print_component.component_init()
        assert "history:history_changed" in mock_server.event_handlers
        info = _print_info(job_id=None)
        info.symlink_filename = self.LINK
        helix_print_component.active_prints[self.LINK] = info

        if action == "job_state":
            await helix_print_component._on_job_state_changed(
                None, {"state": "standby", "filename": filename},
                {"state": "printing", "filename": filename, "job_id": job_id})
        else:
            job = {"filename": filename, "status": "in_progress"}
            if job_id is not None:
                job["job_id"] = job_id
            await helix_print_component._on_history_changed({"action": action, "job": job})

        assert info.job_id == kept
        # The id is what addresses the history row afterwards.
        await helix_print_component._patch_history_entry(info, "complete")
        assert [i for _, i in history.save_job_calls] == ([0x1A] if kept else [])


# ============================================================================
# Visible symlink directory
# ============================================================================

class TestVisibleSymlinkDir:
    """symlink_dir without a leading dot, as the installer sets it where
    Klipper's virtual_sdcard will not open a file under a hidden directory."""

    @pytest.fixture
    def component(self, mock_server, temp_gcodes_dir):
        mock_server.components["file_manager"] = MockFileManager(temp_gcodes_dir)
        mock_server.components["database"] = MockDatabase()
        mock_server.components["klippy_connection"] = MockKlippy()
        mock_server.components["klippy_apis"] = MockKlippyApis()
        mock_server.components["history"] = MockHistory()
        return load_component(MockConfigHelper(mock_server, {
            "temp_dir": ".helix_temp",
            "symlink_dir": "helix_print",
            "cleanup_delay": 3600,
            "enabled": True,
        }))

    @staticmethod
    def _stage(gcodes: Path) -> MockWebRequest:
        (gcodes / "parts").mkdir()
        (gcodes / "parts" / "benchy.gcode").write_text("G28\n")
        (gcodes / ".helix_temp").mkdir(exist_ok=True)
        (gcodes / ".helix_temp" / "mod_benchy.gcode").write_text("G28\nG1 X1\n")
        return MockWebRequest({
            "original_filename": "parts/benchy.gcode",
            "temp_file_path": ".helix_temp/mod_benchy.gcode",
            "modifications": [],
        })

    @pytest.mark.asyncio
    async def test_print_links_under_the_visible_directory(
        self, component, mock_server, temp_gcodes_dir
    ):
        gcodes = Path(temp_gcodes_dir)
        request = self._stage(gcodes)
        await component.component_init()
        assert (gcodes / "helix_print").is_dir()

        result = await mock_server.endpoints["/server/helix/print_modified"](request)

        link = "helix_print/full/parts/benchy.gcode"
        assert result["print_filename"] == link
        assert (gcodes / link).is_symlink()
        assert (gcodes / link).read_text() == "G28\nG1 X1\n"
        mock_server.components["klippy_apis"].run_gcode.assert_awaited_with(
            f'SDCARD_PRINT_FILE FILENAME="{link}"')

    @pytest.mark.asyncio
    async def test_finished_print_is_cleaned_up_and_attributed(
        self, component, mock_server, temp_gcodes_dir
    ):
        gcodes = Path(temp_gcodes_dir)
        request = self._stage(gcodes)
        await component.component_init()
        result = await mock_server.endpoints["/server/helix/print_modified"](request)
        link = result["print_filename"]

        await component._on_job_state_changed(
            None, {"state": "printing", "filename": link},
            {"state": "complete", "filename": link})

        assert link not in component.active_prints
        assert not (gcodes / link).is_symlink()
        assert not (gcodes / "helix_print" / "full").exists()
        assert (gcodes / "helix_print").is_dir()

    @pytest.mark.asyncio
    async def test_startup_removes_links_whose_file_is_gone(
        self, component, temp_gcodes_dir
    ):
        gcodes = Path(temp_gcodes_dir)
        await component.component_init()
        full = gcodes / "helix_print" / "full"
        (full / "a").mkdir(parents=True)
        (full / "keep").mkdir()
        live_target = gcodes / ".helix_temp" / "live.gcode"
        live_target.write_text("G28\n")
        (full / "a" / "stale.gcode").symlink_to(gcodes / ".helix_temp" / "gone.gcode")
        (full / "keep" / "live.gcode").symlink_to(live_target)

        await component._startup_cleanup()

        assert not (full / "a").exists()
        assert (full / "keep" / "live.gcode").is_symlink()
        assert (gcodes / "helix_print").is_dir()

    @pytest.mark.asyncio
    async def test_the_sweep_never_follows_a_linked_directory_out(
        self, component, temp_gcodes_dir
    ):
        gcodes = Path(temp_gcodes_dir)
        await component.component_init()
        outside = gcodes / "user"
        outside.mkdir()
        (outside / "dangling.gcode").symlink_to(gcodes / "nowhere.gcode")
        (gcodes / "helix_print" / "full").mkdir(parents=True)
        (gcodes / "helix_print" / "full" / "user").symlink_to(outside)

        await component._startup_cleanup()

        assert (outside / "dangling.gcode").is_symlink()


# ============================================================================
# Namespace persistence on Moonraker 0.9.3's database
# ============================================================================

class TestNamespacePersistence093:
    @pytest.fixture
    def db(self):
        return Moonraker093Database()

    @pytest.fixture
    def component(self, mock_server, temp_gcodes_dir, db):
        mock_server.components["file_manager"] = MockFileManager(temp_gcodes_dir)
        mock_server.components["database"] = db
        mock_server.components["klippy_connection"] = MockKlippy()
        mock_server.components["klippy_apis"] = MockKlippyApis()
        mock_server.components["history"] = MockHistory()
        return load_component(MockConfigHelper(mock_server, {
            "temp_dir": ".helix_temp", "symlink_dir": ".helix_print",
            "cleanup_delay": 3600, "enabled": True,
        }))

    @staticmethod
    def _stage(gcodes: Path) -> MockWebRequest:
        (gcodes / "benchy.gcode").write_text("G28\n")
        (gcodes / ".helix_temp").mkdir(exist_ok=True)
        (gcodes / ".helix_temp" / "modified_1_benchy.gcode").write_text("G28\nG1\n")
        return MockWebRequest({
            "original_filename": "benchy.gcode",
            "temp_file_path": ".helix_temp/modified_1_benchy.gcode",
            "modifications": [],
        })

    @pytest.mark.asyncio
    async def test_one_record_from_stored_to_cleaned(
        self, component, mock_server, temp_gcodes_dir, db
    ):
        gcodes = Path(temp_gcodes_dir)
        await component.component_init()
        assert component._use_namespace and not component._use_sqlite
        result = await mock_server.endpoints["/server/helix/print_modified"](
            self._stage(gcodes))

        # The dotted temp name is one key, not nested under its segments.
        record = db.ns[HELIX_NAMESPACE][".helix_temp/modified_1_benchy.gcode"]
        assert record["status"] == "active"
        assert record["symlink_filename"] == ".helix_print/full/benchy.gcode"

        await component._schedule_cleanup(component.active_prints[result["print_filename"]])
        record = db.ns[HELIX_NAMESPACE][".helix_temp/modified_1_benchy.gcode"]
        assert record["status"] == "pending_cleanup"
        record["cleanup_scheduled_at"] = time.time() - 1
        await component._startup_cleanup()

        assert not (gcodes / ".helix_temp" / "modified_1_benchy.gcode").exists()
        assert db.ns[HELIX_NAMESPACE][".helix_temp/modified_1_benchy.gcode"]["status"] == "cleaned"

    @pytest.mark.asyncio
    async def test_old_cleaned_records_are_purged(self, component, db):
        await component.component_init()
        old = time.time() - DB_RECORD_MAX_AGE - 10
        await db.insert_item(HELIX_NAMESPACE, [".helix_temp/a.gcode"], {
            "temp_filename": ".helix_temp/a.gcode", "symlink_filename": "x",
            "status": "cleaned", "created_at": old})
        await db.insert_item(HELIX_NAMESPACE, [".helix_temp/b.gcode"], {
            "temp_filename": ".helix_temp/b.gcode", "symlink_filename": "y",
            "status": "cleaned", "created_at": time.time()})

        await component._startup_cleanup()

        assert list(db.ns[HELIX_NAMESPACE]) == [".helix_temp/b.gcode"]

    @pytest.mark.asyncio
    async def test_a_record_left_nested_by_a_string_key_is_rekeyed_and_cleaned(
        self, component, mock_server, temp_gcodes_dir, db
    ):
        """A temp dir without a leading dot let a string key store: split on
        its dots, the record sits nested under the first segment."""
        # Built over the fixture's components, configured as that printer was
        dotless = load_component(MockConfigHelper(mock_server, {
            "temp_dir": "helix_temp", "symlink_dir": ".helix_print",
            "cleanup_delay": 3600, "enabled": True,
        }))
        gcodes = Path(temp_gcodes_dir)
        (gcodes / "helix_temp").mkdir()
        (gcodes / "helix_temp" / "modified_1_benchy.gcode").write_text("G28\n")
        record = {
            "temp_filename": "helix_temp/modified_1_benchy.gcode",
            "symlink_filename": ".helix_print/full/benchy.gcode",
            "status": "pending_cleanup", "cleanup_scheduled_at": time.time() - 1,
            "created_at": time.time() - 100,
        }
        await db.insert_item(HELIX_NAMESPACE, "helix_temp/modified_1_benchy.gcode", record)
        assert "helix_temp/modified_1_benchy" in db.ns[HELIX_NAMESPACE]
        await dotless.component_init()

        await dotless._startup_cleanup()

        store = db.ns[HELIX_NAMESPACE]
        assert "helix_temp/modified_1_benchy" not in store
        assert store["helix_temp/modified_1_benchy.gcode"]["status"] == "cleaned"
        assert not (gcodes / "helix_temp" / "modified_1_benchy.gcode").exists()

    @pytest.mark.asyncio
    async def test_unrelated_values_in_the_namespace_do_not_break_startup(
        self, component, db
    ):
        await db.insert_item(HELIX_NAMESPACE, ["junk"], "not a record")
        await db.insert_item(HELIX_NAMESPACE, ["nested"], {"a": {"b": 1}})
        await component.component_init()

        await component._startup_cleanup()

        assert db.ns[HELIX_NAMESPACE]["junk"] == "not a record"
        assert db.ns[HELIX_NAMESPACE]["nested"] == {"a": {"b": 1}}


# ============================================================================
# Dangling print links (#2298): Klipper stats every file under gcodes when a
# print starts, so one link to a deleted copy fails every later print.
# ============================================================================

class TestDanglingPrintLinks:
    @staticmethod
    def _restart(mock_server: MockServer) -> HelixPrint:
        """A second component over the same database and gcodes directory, as
        Moonraker builds after a restart."""
        server = MockServer()
        server.components = mock_server.components
        return load_component(MockConfigHelper(server, {
            "temp_dir": ".helix_temp", "symlink_dir": ".helix_print",
            "cleanup_delay": 3600, "enabled": True,
        }))

    @staticmethod
    def _stage(gcodes: Path, name: str = "benchy") -> MockWebRequest:
        (gcodes / f"{name}.gcode").write_text("G28\n")
        (gcodes / ".helix_temp").mkdir(exist_ok=True)
        (gcodes / ".helix_temp" / f"modified_1_{name}.gcode").write_text("G28\nG1\n")
        return MockWebRequest({
            "original_filename": f"{name}.gcode",
            "temp_file_path": f".helix_temp/modified_1_{name}.gcode",
            "modifications": ["remap"],
        })

    @staticmethod
    def _klipper_reports(mock_server: MockServer, filename: str, state: str) -> None:
        mock_server.components["klippy_apis"].query_objects.return_value = {
            "print_stats": {"filename": filename, "state": state}}

    @pytest.mark.asyncio
    @pytest.mark.parametrize("restart, ended_by, released", [
        (True, "job state", True),
        (True, "error", True),
        (True, "paused", False),
        (False, "standby", True),
        (False, "printing", False),
    ])
    async def test_a_link_goes_once_its_print_is_over(
        self, helix_print_component, mock_server, temp_gcodes_dir, restart, ended_by, released
    ):
        """`ended_by` is a job state event, or what Klipper reports when ready."""
        gcodes = Path(temp_gcodes_dir)
        component = helix_print_component
        await component.component_init()
        result = await mock_server.endpoints["/server/helix/print_modified"](
            self._stage(gcodes))
        link = result["print_filename"]
        if restart:
            component = self._restart(mock_server)
            await component.component_init()

        if ended_by == "job state":
            await component._on_job_state_changed(
                None, {"state": "printing", "filename": link},
                {"state": "complete", "filename": link})
        else:
            self._klipper_reports(mock_server, link, ended_by)
            await component._on_klippy_ready()

        assert (link in component.active_prints) is not released
        assert (gcodes / link).is_symlink() is not released
        db = mock_server.components["database"]
        record = db.namespaces[HELIX_NAMESPACE][".helix_temp/modified_1_benchy.gcode"]
        assert record["status"] == ("pending_cleanup" if released else "active")

    @pytest.mark.asyncio
    async def test_a_stored_record_outside_the_plugin_dirs_is_never_tracked(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        gcodes = Path(temp_gcodes_dir)
        (gcodes / "parts").mkdir()
        (gcodes / "parts" / "mine.gcode").write_text("G28\n")
        (gcodes / ".helix_print" / "full").mkdir(parents=True)
        (gcodes / ".helix_print" / "full" / "mine.gcode").symlink_to(
            gcodes / "parts" / "mine.gcode")
        (gcodes / "parts" / "link.gcode").symlink_to(gcodes / "parts" / "mine.gcode")
        db = mock_server.components["database"]
        for temp, link in ((".helix_temp/../parts/mine.gcode", ".helix_print/full/mine.gcode"),
                           ("parts/mine.gcode", ".helix_print/full/mine.gcode"),
                           (".helix_temp/a.gcode", "parts/link.gcode")):
            await db.insert_item(HELIX_NAMESPACE, [temp], {
                "original_filename": "mine.gcode", "temp_filename": temp,
                "symlink_filename": link, "modifications": [], "status": "active",
                "created_at": time.time()})

        await helix_print_component.component_init()

        assert helix_print_component.active_prints == {}

    @pytest.mark.asyncio
    @pytest.mark.parametrize("trigger, swept", [
        ("another print", True),
        (".helix_temp/modified_1_a.gcode", True),
        ("parts/x.gcode", False),
    ])
    async def test_what_sweeps_a_link_whose_copy_is_gone(
        self, helix_print_component, mock_server, temp_gcodes_dir, trigger, swept
    ):
        gcodes = Path(temp_gcodes_dir)
        await helix_print_component.component_init()
        print_modified = mock_server.endpoints["/server/helix/print_modified"]
        await print_modified(self._stage(gcodes, "a"))
        await print_modified(self._stage(gcodes, "b"))
        (gcodes / ".helix_temp" / "modified_1_a.gcode").unlink()

        if trigger == "another print":
            await print_modified(self._stage(gcodes, "c"))
        else:
            for handler in mock_server.event_handlers["file_manager:filelist_changed"]:
                await handler({"action": "delete_file",
                               "item": {"root": "gcodes", "path": trigger}})

        assert (gcodes / ".helix_print" / "full" / "a.gcode").is_symlink() is not swept
        assert (gcodes / ".helix_print" / "full" / "b.gcode").is_symlink()

    @pytest.mark.asyncio
    async def test_an_old_link_no_print_owns_is_removed_when_klipper_is_ready(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        gcodes = Path(temp_gcodes_dir)
        await helix_print_component.component_init()
        copy = gcodes / ".helix_temp" / "modified_0_x.gcode"
        copy.write_text("G28\n")
        full = gcodes / ".helix_print" / "full"
        full.mkdir(parents=True)
        old = time.time() - 2 * 3600
        links = {name: full / f"{name}.gcode" for name in ("stale", "young", "current")}
        for name, link in links.items():
            link.symlink_to(copy)
            if name != "young":
                os.utime(link, (old, old), follow_symlinks=False)
        self._klipper_reports(mock_server, ".helix_print/full/current.gcode", "printing")

        await helix_print_component._on_klippy_ready()

        assert not links["stale"].is_symlink()
        assert links["young"].is_symlink()
        assert links["current"].is_symlink()
        assert copy.exists()

    @pytest.mark.asyncio
    async def test_restore_tracks_only_the_record_its_link_points_at(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        gcodes = Path(temp_gcodes_dir)
        (gcodes / ".helix_temp").mkdir()
        for n in ("1", "2"):
            (gcodes / ".helix_temp" / f"modified_{n}_b.gcode").write_text("G28\n")
        (gcodes / ".helix_print" / "full").mkdir(parents=True)
        (gcodes / ".helix_print" / "full" / "b.gcode").symlink_to(
            gcodes / ".helix_temp" / "modified_2_b.gcode")
        db = mock_server.components["database"]
        for n in ("2", "1"):
            temp = f".helix_temp/modified_{n}_b.gcode"
            await db.insert_item(HELIX_NAMESPACE, [temp], {
                "original_filename": "b.gcode", "temp_filename": temp,
                "symlink_filename": ".helix_print/full/b.gcode", "modifications": [],
                "status": "active", "created_at": time.time()})

        await helix_print_component.component_init()

        info = helix_print_component.active_prints[".helix_print/full/b.gcode"]
        assert info.temp_filename == ".helix_temp/modified_2_b.gcode"

    @pytest.mark.asyncio
    async def test_startup_cleanup_deletes_nothing_outside_the_plugin_dirs(
        self, helix_print_component, mock_server, temp_gcodes_dir
    ):
        gcodes = Path(temp_gcodes_dir)
        (gcodes / "parts").mkdir()
        precious = [gcodes / "parts" / "a.gcode", gcodes / "parts" / "b.gcode"]
        for p in precious:
            p.write_text("G28\n")
        db = mock_server.components["database"]
        for temp in (str(precious[0]), ".helix_temp/../parts/b.gcode"):
            await db.insert_item(HELIX_NAMESPACE, [temp], {
                "temp_filename": temp, "symlink_filename": ".helix_print/full/a.gcode",
                "status": "pending_cleanup", "cleanup_scheduled_at": time.time() - 1,
                "created_at": time.time()})
        await helix_print_component.component_init()

        await helix_print_component._startup_cleanup()

        assert all(p.exists() for p in precious)
