# SPDX-License-Identifier: GPL-3.0-or-later
"""
The on-load rename of legacy marker blocks to the hidden signal macro names
(helix_signal_migration.py, #2006).

Run with: pytest tests/test_helix_signal_migration.py -v
"""

import asyncio
import os
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))
sys.path.insert(0, str(Path(__file__).parent))

import helix_signal_migration as migration  # noqa: E402
from moonraker_fakes import MockDatabase, MockKlippyApis, MockServer, MockWebRequest

BEGIN = "# <<< HELIX_TRACKING v2 >>>"
END = "# <<< /HELIX_TRACKING >>>"

INSTRUMENTED = (
    "[gcode_macro PRINT_START]\n"
    "gcode:\n"
    "    G28\n"
    f"    {BEGIN}\n"
    "    HELIX_PHASE_HOMING\n"
    f"    {END}\n"
    "    M109 S{EXTRUDER_TEMP}\n"
    f"    {BEGIN}\n"
    "    HELIX_READY\n"
    f"    {END}\n"
)
RENAMED = INSTRUMENTED.replace("    HELIX_", "    _HELIX_")

NEEDED = ("_HELIX_PHASE_HOMING", "_HELIX_READY")


def settings_with(*names):
    return {f"gcode_macro {name.lower()}": {"gcode": "\nRESPOND"} for name in names}


class ConfigFileManager:
    def __init__(self, config_dir):
        self.config_dir = str(config_dir)

    def get_directory(self, name):
        return self.config_dir if name == "config" else ""


class FakeHelix:
    """The slice of HelixPrint the migration uses."""

    def __init__(self, config_dir, settings=None):
        self.server = MockServer()
        self.klippy_apis = MockKlippyApis()
        self.klippy_apis.query_objects.return_value = {
            "configfile": {"settings": settings if settings is not None else {}}
        }
        self.database = MockDatabase()
        self.file_manager = ConfigFileManager(config_dir)
        self.features_changed = 0

    def notify_features_changed(self):
        self.features_changed += 1


@pytest.fixture
def config_dir(tmp_path):
    path = tmp_path / "config"
    path.mkdir()
    (path / "printer.cfg").write_text(INSTRUMENTED)
    return path


# The real check; the fixture below stands in for it everywhere else.
FIRMWARE_MANAGED = migration.firmware_managed


@pytest.fixture(autouse=True)
def not_firmware_managed(monkeypatch):
    monkeypatch.setattr(migration, "firmware_managed", lambda root="": False)


def backups(config_dir):
    return sorted(config_dir.glob("printer.cfg.bak.*"))


def make(config_dir, settings=None, enabled=True):
    helix = FakeHelix(config_dir, settings)
    return helix, migration.HelixSignalMigration(helix, enabled)


# ============================================================================
# The gate
# ============================================================================


class TestMissingHiddenNames:
    # loaded macros (None: the settings cannot be read), wanted -> missing
    @pytest.mark.parametrize("loaded, wanted, missing", [
        (["_HELIX_READY", "_HELIX_PHASE_HOMING"], NEEDED, []),
        (["_HELIX_READY"], ["_HELIX_READY", "_HELIX_PHASE_QGL", "_HELIX_PHASE_HOMING"],
         ["_HELIX_PHASE_HOMING", "_HELIX_PHASE_QGL"]),
        (["HELIX_READY"], ["_HELIX_READY"], ["_HELIX_READY"]),
        (None, NEEDED, sorted(NEEDED)),
    ], ids=["keys_are_lowercased", "missing_sorted", "visible_name_is_not_it", "unreadable"])
    def test_missing_names(self, loaded, wanted, missing):
        settings = None if loaded is None else settings_with(*loaded)

        assert migration.missing_hidden_names(settings, wanted) == missing


# ============================================================================
# run_once
# ============================================================================


class TestFirmwareManaged:
    """Each firmware that owns the HelixScreen install, by the markers the
    installer detects it with; a printer with none of them is not managed."""

    @pytest.mark.parametrize("marker, is_dir", [
        # Z-Mod: its marker file, and its chroot seen from the host
        ("ZMOD", False),
        ("usr/data/.mod/.zmod/usr/bin", True),
        # Forge-X: either spelling of its mod tree's descriptor, its AD5M
        # overlay, and its chroot seen from the host
        ("usr/data/config/mod/.shell/common.sh", False),
        ("usr/data/config/mod/.shell/platform.sh", False),
        ("opt/config/mod/.shell/common.sh", False),
        ("opt/config/mod/.shell/platform.sh", False),
        ("opt/config/mod/.root", True),
        ("usr/data/.mod/.forge-x/usr/bin", True),
        ("data/.mod/.forge-x/usr/bin", True),
    ])
    def test_marker_makes_the_install_firmware_managed(self, tmp_path, marker, is_dir):
        path = tmp_path / marker
        if is_dir:
            path.mkdir(parents=True)
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("")
        assert FIRMWARE_MANAGED(str(tmp_path))

    @staticmethod
    def _paxx(root, gui, package=True):
        hook = root / "etc/hooks/lmd.d/30-helixscreen.sh"
        hook.parent.mkdir(parents=True)
        hook.write_text("")
        if package:
            binary = root / "oem/apps/helixscreen/latest/bin/helix-screen"
            binary.parent.mkdir(parents=True)
            binary.write_text("")
            binary.chmod(0o755)
        if gui is not None:
            cfg = root / "oem/printer_data/config/extended/extended2.cfg"
            cfg.parent.mkdir(parents=True)
            cfg.write_text(f"[web]\nfrontend: fluidd\n\n[components]\ngui: {gui}\n")

    def test_paxx_running_its_package_is_firmware_managed(self, tmp_path):
        self._paxx(tmp_path, "helixscreen")
        assert migration.firmware_owner(str(tmp_path)) == "paxx"

    @pytest.mark.parametrize("gui", ["snapmaker", None])
    def test_paxx_on_its_stock_ui_does_not_own_our_install(self, tmp_path, gui):
        # paxx ships the lmd hook whatever gui selects, and the package runs
        # only through it.
        self._paxx(tmp_path, gui)
        assert not FIRMWARE_MANAGED(str(tmp_path))

    def test_paxx_with_no_package_to_bind_does_not_own_our_install(self, tmp_path):
        self._paxx(tmp_path, "helixscreen", package=False)
        assert not FIRMWARE_MANAGED(str(tmp_path))

    def test_paxx_config_that_does_not_parse_fails_closed(self, tmp_path):
        self._paxx(tmp_path, None)
        cfg = tmp_path / "oem/printer_data/config/extended/extended2.cfg"
        cfg.parent.mkdir(parents=True)
        cfg.write_text("gui: snapmaker\n")
        assert migration.firmware_owner(str(tmp_path)) == "paxx"

    def test_paxx_config_only_under_home_lava_is_not_read(self, tmp_path):
        # The lmd hook reads only the /oem path.
        self._paxx(tmp_path, None)
        cfg = tmp_path / "home/lava/printer_data/config/extended/extended2.cfg"
        cfg.parent.mkdir(parents=True)
        cfg.write_text("[components]\ngui: helixscreen\n")
        assert not FIRMWARE_MANAGED(str(tmp_path))

    def test_no_marker_is_not_firmware_managed(self, tmp_path):
        (tmp_path / "usr/data/config").mkdir(parents=True)
        (tmp_path / "opt/config/mod").mkdir(parents=True)
        assert not FIRMWARE_MANAGED(str(tmp_path))


class TestRunOnce:
    @pytest.mark.asyncio
    @pytest.mark.parametrize("why, state, fields", [
        ("names_missing", "waiting_for_pack", {"missing": sorted(NEEDED)}),
        ("query_fails", "waiting_for_pack", {}),
        ("switched_off", "disabled", {"planned": [{"path": "printer.cfg", "blocks": 2}]}),
        ("firmware_managed", "firmware_managed", {}),
    ])
    async def test_leaves_printer_cfg_alone(self, config_dir, monkeypatch, why, state, fields):
        loaded = ("HELIX_READY", "HELIX_PHASE_HOMING") if why == "names_missing" else NEEDED
        helix, mig = make(config_dir, settings_with(*loaded), enabled=why != "switched_off")
        if why == "query_fails":
            helix.klippy_apis.query_objects.side_effect = RuntimeError("klippy down")
        if why == "firmware_managed":
            monkeypatch.setattr(migration, "firmware_managed", lambda root="": True)

        report = await mig.run_once()

        assert report["state"] == state
        assert {k: report[k] for k in fields} == fields
        assert (config_dir / "printer.cfg").read_text() == INSTRUMENTED
        assert backups(config_dir) == []

    @pytest.mark.asyncio
    async def test_renames_once_with_a_backup_and_keeps_serving_the_report(self, config_dir):
        helix, mig = make(config_dir, settings_with(*NEEDED))
        mig.start()

        report = await mig.run_once()

        assert report["state"] == "done"
        assert (config_dir / "printer.cfg").read_text() == RENAMED
        [backup] = backups(config_dir)
        assert backup.read_text() == INSTRUMENTED
        assert report["edited"] == [{"path": "printer.cfg", "backup": str(backup), "blocks": 2}]
        assert report["missing"] == []
        assert isinstance(report["at"], float)
        assert helix.database.namespaces[migration.DB_NAMESPACE][migration.DB_KEY] == report
        assert helix.features_changed == 1

        assert (await mig.run_once())["state"] == "nothing"
        assert len(backups(config_dir)) == 1
        assert mig.report() == report
        assert helix.database.namespaces[migration.DB_NAMESPACE][migration.DB_KEY] == report

        served = await helix.server.endpoints["/server/helix/signal_migration"](
            MockWebRequest({})
        )
        assert served == report
        assert mig.on_klippy_ready in helix.server.event_handlers["server:klippy_ready"]

        restarted = migration.HelixSignalMigration(helix, True)
        await restarted.load()
        assert restarted.report() == report

    @pytest.mark.asyncio
    async def test_two_klippy_ready_at_once_edit_once(self, config_dir):
        _, mig = make(config_dir, settings_with(*NEEDED))

        await asyncio.gather(mig.on_klippy_ready(), mig.on_klippy_ready())

        assert (config_dir / "printer.cfg").read_text() == RENAMED
        assert len(backups(config_dir)) == 1

    @pytest.mark.asyncio
    async def test_a_concurrent_write_skips_the_file_until_the_next_run(
        self, config_dir, monkeypatch
    ):
        cfg = config_dir / "printer.cfg"
        _, mig = make(config_dir, settings_with(*NEEDED))
        concurrent = INSTRUMENTED + "; saved by Fluidd\n"
        real_chmod = os.chmod
        raced = {"done": False}

        def chmod_then_race(path, mode, *args, **kwargs):
            if ".helix-tracking-strip-" in str(path) and not raced["done"]:
                raced["done"] = True
                cfg.write_text(concurrent)
            return real_chmod(path, mode, *args, **kwargs)

        monkeypatch.setattr(os, "chmod", chmod_then_race)

        first = await mig.run_once()

        assert first["state"] == "needs_attention"
        assert [entry["path"] for entry in first["skipped"]] == ["printer.cfg"]
        assert cfg.read_text() == concurrent

        second = await mig.run_once()

        assert second["state"] == "done"
        assert cfg.read_text() == RENAMED + "; saved by Fluidd\n"

    @pytest.mark.asyncio
    async def test_an_anomaly_alone_needs_attention(self, tmp_path):
        broken = f"[gcode_macro X]\ngcode:\n    {BEGIN}\n    HELIX_READY\n"
        (tmp_path / "printer.cfg").write_text(broken)
        _, mig = make(tmp_path, settings_with(*NEEDED))

        report = await mig.run_once()

        assert report["state"] == "needs_attention"
        assert report["skipped"][0]["path"] == "printer.cfg"
        assert (tmp_path / "printer.cfg").read_text() == broken


# ============================================================================
# The feature entry
# ============================================================================
