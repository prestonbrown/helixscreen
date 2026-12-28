# SPDX-License-Identifier: GPL-3.0-or-later
"""
Klipper companions (helix_companions.py): which Klipper-side modules to
install, remove or restart for, and the order the files change in. A
companion's config section naming a module that is not there stops Klipper
from booting, so the order is the safety property.

Run with: pytest tests/test_helix_companions.py -v
"""

import asyncio
import os
import sys
from pathlib import Path

import shutil

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))

import helix_companions as hc

GAUGE = hc.COMPANIONS[0]
LANE_PA = next(c for c in hc.COMPANIONS if c.name == "helix_lane_pa")
KLIPPER = "/usr/share/klipper"
FORCE = ["prtouch_v3", "extruder", "toolhead"]


CURRENT = {"helix_pa_gauge": {"files": True, "cfg": True, "current": True}}
OUTDATED = {"helix_pa_gauge": {"files": True, "cfg": True, "current": False}}
STOPPED = "Section 'helix_pa_gauge' is not a valid config section"
INSTALL = [("install", "helix_pa_gauge"), ("restart_pending", "helix_pa_gauge")]


def _unavailable(name, reason):
    return [("unavailable", name, reason)]


# companion, what differs from a standby printer with a force sensor -> actions.
# None for objects means Klippy is not ready: no evidence, so files stay.
PLANS = {
    "lane_backend": (LANE_PA, {}, [("install", "helix_lane_pa"),
                                   ("restart_pending", "helix_lane_pa")]),
    "no_lane_backend": (LANE_PA, {"objects": ["extruder"]},
                        _unavailable("helix_lane_pa", "no_lane_backend")),
    "current": (GAUGE, {"installed": CURRENT}, []),
    "outdated": (GAUGE, {"installed": OUTDATED}, INSTALL),
    "sensor_gone": (GAUGE, {"objects": ["extruder"], "installed": CURRENT},
                    [("remove", "helix_pa_gauge"), ("restart_pending", "helix_pa_gauge")]
                    + _unavailable("helix_pa_gauge", "no_force_sensor")),
    "load_cell": (GAUGE, {"objects": ["load_cell", "extruder"]}, INSTALL),
    "load_cell_probe": (GAUGE, {"objects": ["load_cell_probe", "extruder"]}, INSTALL),
    "prtouch": (GAUGE, {"objects": ["prtouch_v3", "extruder"]}, INSTALL),
    "objects_unknown": (GAUGE, {"objects": None, "installed": CURRENT}, []),
    "objects_unknown_nothing_installed": (GAUGE, {"objects": None}, []),
    "klipper_path_unknown": (GAUGE, {"klipper_path": None},
                             _unavailable("helix_pa_gauge", "klipper_path_unknown")),
    "someone_elses_error": (GAUGE, {
        "objects": None,
        "klippy_error": "Section 'cartographer' is not a valid config section"}, []),
    # Kalico lists a dangling link, then fails to import it.
    "dangling_link_stopped_klipper": (LANE_PA, {
        "objects": None, "klippy_error": "Internal error during connect: "
        "No module named 'klippy.extras.helix_lane_pa'"},
        [("install", "helix_lane_pa"), ("restart",)]),
    "stopped_and_not_shipped_here": (GAUGE, {
        "objects": None, "klippy_error": STOPPED,
        "installed": {"helix_pa_gauge": {"cfg": True, "bundled": False}}},
        [("remove", "helix_pa_gauge"), ("restart",)]),
    "no_restart_during_a_job": (GAUGE, {
        "objects": None, "klippy_error": STOPPED, "job_active": True,
        "installed": {"helix_pa_gauge": {"files": False, "cfg": True, "current": False}}},
        None),
}


@pytest.mark.parametrize("row", PLANS)
def test_plan_actions(row):
    companion, differs, expected = PLANS[row]
    args = dict(enabled={companion.feature}, installed={}, klipper_path=KLIPPER,
                klippy_error="", job_active=False,
                objects=["AFC", "extruder"] if companion is LANE_PA else FORCE)
    args.update(differs)
    actions = hc.plan_actions([companion], **args)
    if expected is None:
        assert ("restart",) not in actions
    else:
        assert actions == expected


# --- the executor's file order ----------------------------------------------

class FakeFs:
    def __init__(self):
        self.ops = []

    def copy(self, src, dst):
        self.ops.append(("copy", Path(dst).name))

    def write(self, path, text):
        self.ops.append(("write", Path(path).name))

    def remove(self, path):
        self.ops.append(("remove", Path(path).name))


def test_install_puts_the_module_in_place_before_its_section():
    fs = FakeFs()
    hc.install(GAUGE, fs, plugin_dir="/p", klipper_path=KLIPPER, config_dir="/c")
    names = [name for _, name in fs.ops]
    assert names.index("helix_pa_gauge.cfg") > names.index("helix_pa_gauge.py")
    assert names.index("helix_pa_gauge.cfg") > names.index("helix_pa_fit.py")


def test_removal_takes_the_section_away_before_the_module():
    fs = FakeFs()
    hc.remove(GAUGE, fs, klipper_path=KLIPPER, config_dir="/c")
    names = [name for _, name in fs.ops]
    assert names[0] == "helix_pa_gauge.cfg"


# --- the manager, against a fake Moonraker -----------------------------------

class FakeApis:
    def __init__(self, info, objects=None, print_state="standby", box=None):
        self.info = info
        self.objects = objects
        self.print_state = print_state
        self.box = box
        self.config = {}
        self.gcode = []

    async def get_klippy_info(self):
        return self.info

    async def get_object_list(self):
        if self.objects is None:
            raise RuntimeError("Klippy not ready")
        return self.objects

    async def query_objects(self, objects):
        if self.print_state == "unreadable":
            raise RuntimeError("Klippy went away")
        reply = {"print_stats": {"state": self.print_state},
                 "configfile": {"config": self.config}}
        if "box" in objects and self.box is not None:
            reply["box"] = self.box
        return reply

    async def run_gcode(self, script):
        self.gcode.append(script)


class FakeHelix:
    def __init__(self, apis, enabled, config_dir):
        self.klippy_apis = apis
        self._enabled = enabled
        self.file_manager = type("FM", (), {"get_directory": lambda s, n: config_dir})()
        self.changed = 0

    async def feature_enabled(self, name):
        return name in self._enabled

    def notify_features_changed(self):
        self.changed += 1


def _tree(tmp_path):
    plugin = tmp_path / "plugin"
    (plugin / "klippy").mkdir(parents=True)
    for name in GAUGE.files:
        (plugin / "klippy" / name).write_text("# %s v1\n" % name)
    klipper = tmp_path / "klipper"
    (klipper / "klippy" / "extras").mkdir(parents=True)
    config = tmp_path / "config"
    config.mkdir()
    (config / "printer.cfg").write_text("[printer]\n")
    return plugin, klipper, config


def _manager(tmp_path, enabled=("pa_gauge",), print_state="standby", objects=FORCE,
             state_error=None, **helix_attrs):
    """A manager over a fresh tree. `state_error` is Klipper stopped on a
    config error, with no object list. Returns (manager, printer.cfg, config,
    klipper)."""
    plugin, klipper, config = _tree(tmp_path)
    info = {"klipper_path": str(klipper), "state": "ready"}
    if state_error:
        info.update(state="error", state_message=state_error)
        objects = None
    apis = FakeApis(info, objects=objects, print_state=print_state)
    helix = FakeHelix(apis, set(enabled), str(config))
    for name, value in helix_attrs.items():
        setattr(helix, name, value)
    manager = hc.CompanionManager(helix, plugin_dir=str(plugin))
    return manager, config / "printer.cfg", config, klipper


@pytest.mark.asyncio
async def test_sync_installs_on_a_printer_with_a_force_sensor(tmp_path):
    manager, cfg, config, klipper = _manager(tmp_path)
    await manager.sync()
    assert (klipper / "klippy" / "extras" / "helix_pa_gauge.py").exists()
    assert (config / "helix_companions" / "helix_pa_gauge.cfg").exists()
    status = manager.status()["helix_pa_gauge"]
    assert status["restart_pending"] and status["reason"] is None
    assert manager.helix.klippy_apis.gcode == []
    # The include goes in once, with a backup, and a second sync changes nothing.
    first = cfg.read_bytes()
    assert first.decode().count(hc.INCLUDE_LINE) == 1
    await manager.sync()
    assert cfg.read_bytes() == first
    assert (config / "printer.cfg.helixscreen-bak").read_text() == "[printer]\n"
    # Uninstall takes away the include, the sections and the modules.
    assert hc.uninstall_companions(config) is None
    assert cfg.read_text() == "[printer]\n"
    assert not (config / "helix_companions").exists()
    assert not os.path.lexists(klipper / "klippy" / "extras" / "helix_pa_gauge.py")
    assert not os.path.lexists(klipper / "klippy" / "extras" / "helix_pa_fit.py")


@pytest.mark.parametrize("found", ["nothing", "links"])
@pytest.mark.asyncio
async def test_klipper_still_loads_the_modules_after_a_version_without_them_replaces_the_plugin(
        tmp_path, found):
    manager, _, config, klipper = _manager(tmp_path)
    plugin, extras = Path(manager.plugin_dir), klipper / "klippy" / "extras"
    if found == "links":
        (config / "helix_companions").mkdir()
        (config / "helix_companions" / "helix_pa_gauge.cfg").write_text("[helix_pa_gauge]\n")
        for name in GAUGE.files:
            (extras / name).symlink_to(plugin / "klippy" / name)
    await manager.sync()
    # A link's replacement holds the same code, so it asks for no restart.
    assert manager.status()["helix_pa_gauge"]["restart_pending"] is (found == "nothing")
    shutil.rmtree(plugin / "klippy")
    # Moonraker still runs the old plugin code until it restarts.
    await manager.sync()
    assert [(extras / name).read_text() for name in GAUGE.files] == [
        "# %s v1\n" % name for name in GAUGE.files]
    assert (config / "helix_companions" / "helix_pa_gauge.cfg").exists()


@pytest.mark.asyncio
async def test_a_failed_install_asks_for_no_restart(tmp_path):
    manager, _, _, klipper = _manager(tmp_path)
    shutil.rmtree(klipper / "klippy" / "extras")
    (klipper / "klippy" / "extras").write_text("not a directory")
    await manager.sync()
    status = manager.status()["helix_pa_gauge"]
    assert status["reason"] and status["reason"].startswith("install_failed")
    assert status["restart_pending"] is False


@pytest.mark.asyncio
async def test_lane_pa_follows_a_box_that_names_its_loaded_lane_and_not_one_that_does_not(
        tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    for name in hc.COMPANIONS[1].files:
        (plugin / "klippy" / name).write_text("# %s v1\n" % name)
    lane = hc.COMPANIONS[1]
    assert lane.feature == "lane_pa"
    community = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=["box"],
                         box={"loaded_slot": None})
    manager = hc.CompanionManager(FakeHelix(community, {"lane_pa"}, str(config)),
                                  plugin_dir=str(plugin))
    await manager.sync()
    assert manager.status()[lane.name]["reason"] is None
    assert manager.status()[lane.name]["installed"] is True

    stock = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=["box"],
                     box={"state": "idle"})
    manager = hc.CompanionManager(FakeHelix(stock, {"lane_pa"}, str(config)),
                                  plugin_dir=str(plugin))
    await manager.sync()
    assert manager.status()[lane.name]["reason"] == lane.missing_reason


@pytest.mark.asyncio
async def test_sync_reports_a_printer_without_a_force_sensor(tmp_path):
    manager, _, config, _ = _manager(tmp_path, objects=["extruder"])
    await manager.sync()
    assert manager.status()["helix_pa_gauge"]["reason"] == "no_force_sensor"
    assert not (config / "helix_companions").exists()
    # The sensor appears (a firmware swap, a config change): the reason goes.
    manager.helix.klippy_apis.objects = FORCE
    await manager.sync()
    assert manager.status()["helix_pa_gauge"]["reason"] is None


@pytest.mark.asyncio
async def test_sync_repairs_and_restarts_klipper_stopped_on_our_section(tmp_path):
    manager, _, config, klipper = _manager(tmp_path, state_error=STOPPED)
    (config / "helix_companions").mkdir()
    (config / "helix_companions" / "helix_pa_gauge.cfg").write_text("[helix_pa_gauge]\n")
    await manager.sync()
    assert (klipper / "klippy" / "extras" / "helix_pa_gauge.py").exists()
    assert manager.helix.klippy_apis.gcode == ["RESTART"]


@pytest.mark.asyncio
async def test_sync_removes_when_the_feature_is_switched_off(tmp_path):
    manager, _, config, klipper = _manager(tmp_path)
    await manager.sync()
    manager.helix._enabled = set()
    await manager.sync()
    assert not (config / "helix_companions" / "helix_pa_gauge.cfg").exists()
    assert not os.path.lexists(klipper / "klippy" / "extras" / "helix_pa_gauge.py")


@pytest.mark.asyncio
async def test_a_switched_feature_syncs_when_the_status_is_next_read(tmp_path):
    manager, _, config, _ = _manager(tmp_path, enabled=())
    assert manager.note_opt_ins({}) is not None
    await asyncio.sleep(0)
    assert manager.note_opt_ins({"photos": True}) is None
    # The user switches the gauge on: the screen writes the opt-in, then
    # reads the status, and the companion goes in without a Klippy event.
    manager.helix._enabled = {"pa_gauge"}
    task = manager.note_opt_ins({"pa_gauge": True})
    assert task is not None
    await task
    assert (config / "helix_companions" / "helix_pa_gauge.cfg").exists()
    assert manager.note_opt_ins({"pa_gauge": True}) is None


_SAVE = ("\n#*# <---------------------- SAVE_CONFIG ---------------------->\n"
         "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
         "#*#\n#*# [stepper_z]\n#*# position_endstop = 0.5\n")


@pytest.mark.asyncio
async def test_sync_moves_an_include_left_below_the_save_config_block(tmp_path):
    manager, cfg, _, _ = _manager(tmp_path)
    await manager.sync()
    block = hc.INCLUDE_MARKER + "\n" + hc.INCLUDE_LINE + "\n"
    cfg.write_text("[printer]\n" + _SAVE + block)
    await manager.sync()
    assert cfg.read_text() == "[printer]\n" + block + _SAVE


_SPLIT = (_SAVE + hc.INCLUDE_MARKER + "\n" + hc.INCLUDE_LINE + "\n\n"
          "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
          "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
          "#*#\n#*# [probe]\n#*# z_offset = 2.0\n")


@pytest.mark.asyncio
async def test_sync_merges_a_split_save_config_block_after_a_timestamped_backup(tmp_path):
    from klipper_autosave import read_autosave
    manager, cfg, config, _ = _manager(tmp_path)
    await manager.sync()
    broken = "[printer]\n" + _SPLIT
    cfg.write_text(broken)
    assert read_autosave(broken) is None
    await manager.sync()
    assert read_autosave(cfg.read_text()) == {"stepper_z": {"position_endstop": "0.5"},
                                              "probe": {"z_offset": "2.0"}}
    assert cfg.read_text().count(hc.INCLUDE_LINE) == 1
    backups = list((config / ".helix_backups").glob("printer.cfg.helixbak-*"))
    assert [b.read_text() for b in backups] == [broken]


@pytest.mark.parametrize("why", ["printing", "state_unreadable", "klippy_starting",
                                 "block_unreadable"])
@pytest.mark.asyncio
async def test_sync_leaves_a_damaged_save_config_block_alone(tmp_path, why):
    manager, cfg, config, _ = _manager(tmp_path)
    await manager.sync()
    broken = "[printer]\n" + _SPLIT
    if why == "block_unreadable":
        broken = "[printer]\n" + _SAVE + "\n" + _SAVE.replace(
            "#*# [", "#*# stray line\n#*# [", 1)
    cfg.write_text(broken)
    apis = manager.helix.klippy_apis
    if why == "printing":
        apis.print_state = "printing"
    elif why == "state_unreadable":
        apis.print_state = "unreadable"
    elif why == "klippy_starting":
        # Klipper read printer.cfg before Moonraker reports it started: an edit
        # now is never read by that run, and the clear at klippy_started would
        # hide it.
        apis.info["state"] = "startup"
    await manager.sync()
    assert cfg.read_text() == broken
    assert not (config / ".helix_backups").exists()
    assert "restart_required" not in manager.status()["helix_pa_gauge"]
    if why != "block_unreadable":
        apis.print_state, apis.info["state"] = "standby", "ready"
        await manager.sync()
        assert cfg.read_text() != broken


@pytest.mark.asyncio
async def test_a_block_edit_in_a_sync_that_restarts_klipper_asks_for_no_second_restart(tmp_path):
    manager, cfg, config, _ = _manager(tmp_path, state_error=STOPPED)
    (config / "helix_companions").mkdir()
    (config / "helix_companions" / "helix_pa_gauge.cfg").write_text("[helix_pa_gauge]\n")
    cfg.write_text("[printer]\n" + _SPLIT)
    await manager.sync()
    assert manager.helix.klippy_apis.gcode == ["RESTART"]
    assert cfg.read_text().count("<--") == 1  # the block was merged
    assert "restart_required" not in manager.status()["helix_pa_gauge"]


@pytest.mark.asyncio
async def test_the_pending_restart_survives_a_moonraker_restart_until_klippy_starts(tmp_path):
    manager, cfg, config, _ = _manager(tmp_path)
    await manager.sync()
    cfg.write_text("[printer]\n" + _SPLIT)
    await manager.sync()
    assert manager.status()["helix_pa_gauge"]["restart_required"] is True
    # A new process: no memory of the edit, a repaired file.
    reborn = hc.CompanionManager(manager.helix, plugin_dir=manager.plugin_dir)
    await reborn.sync()
    assert reborn.status()["helix_pa_gauge"]["restart_required"] is True
    manager.helix.klippy_apis.config = {"stepper_z": {"position_endstop": "0.5"}, "probe": {"z_offset": "2.0"}}
    await reborn._on_klippy_started()
    assert "restart_required" not in reborn.status()["helix_pa_gauge"]
    again = hc.CompanionManager(manager.helix, plugin_dir=manager.plugin_dir)
    await again.sync()
    assert "restart_required" not in again.status()["helix_pa_gauge"]


@pytest.mark.asyncio
async def test_firmware_managed_installs_never_write_printer_cfg(tmp_path):
    manager, cfg, config, _ = _manager(tmp_path, firmware_managed=True)
    await manager.sync()
    assert (config / "helix_companions" / "helix_pa_gauge.cfg").exists()
    assert manager.status()["helix_pa_gauge"]["restart_pending"] is False
    cfg.write_text("[printer]\n" + _SPLIT)
    await manager.sync()
    assert cfg.read_text() == "[printer]\n" + _SPLIT
    assert not (config / "printer.cfg.helixscreen-bak").exists()
    assert not (config / ".helix_backups").exists()


@pytest.mark.asyncio
async def test_klippy_started_keeps_the_pending_restart_until_klipper_holds_the_merged_block(
        tmp_path):
    manager, cfg, config, _ = _manager(tmp_path)
    await manager.sync()
    cfg.write_text("[printer]\n" + _SPLIT)
    await manager.sync()
    apis = manager.helix.klippy_apis
    # A reconnect to a Klipper that never restarted: it still holds the old block.
    apis.config = {"stepper_z": {"position_endstop": "0.5"}}
    await manager._on_klippy_started()
    assert manager.status()["helix_pa_gauge"]["restart_required"] is True
    assert (config / hc.PENDING_MARKER).exists()
    # The query fails: still pending.
    async def broken(objects):
        raise RuntimeError("gone")
    apis.query_objects = broken
    await manager._on_klippy_started()
    assert manager.status()["helix_pa_gauge"]["restart_required"] is True
    # Klipper restarted and holds the merged values.
    async def loaded(objects):
        return {"print_stats": {"state": "standby"}, "configfile": {"config": {
            "stepper_z": {"position_endstop": "0.5"}, "probe": {"z_offset": "2.0"}}}}
    apis.query_objects = loaded
    await manager._on_klippy_started()
    assert "restart_required" not in manager.status()["helix_pa_gauge"]
    assert not (config / hc.PENDING_MARKER).exists()


def _loaded(config):
    async def query(objects):
        return {"print_stats": {"state": "standby"}, "configfile": {"config": config}}
    return query


@pytest.mark.asyncio
async def test_a_hand_edited_block_clears_the_pending_restart_after_klipper_restarts(tmp_path):
    manager, cfg, config, _ = _manager(tmp_path)
    await manager.sync()
    cfg.write_text("[printer]\n" + _SPLIT)
    await manager.sync()
    # Before the restart the user edits a value in the block (or a SAVE_CONFIG
    # rewrites it): Klipper still holds the old one.
    cfg.write_text(cfg.read_text().replace("z_offset = 2.0", "z_offset = 3.0"))
    apis = manager.helix.klippy_apis
    apis.config = {"stepper_z": {"position_endstop": "0.5"}, "probe": {"z_offset": "2.0"}}
    await manager._on_klippy_started()
    assert manager.status()["helix_pa_gauge"]["restart_required"] is True
    apis.query_objects = _loaded({"stepper_z": {"position_endstop": "0.5"},
                                  "probe": {"z_offset": "3.0"}})
    await manager._on_klippy_started()
    assert "restart_required" not in manager.status()["helix_pa_gauge"]


@pytest.mark.asyncio
async def test_an_option_an_included_file_defines_does_not_block_the_clear(tmp_path):
    manager, cfg, config, _ = _manager(tmp_path)
    await manager.sync()
    (config / "extra.cfg").write_text("[probe]\nz_offset: 9\n")
    cfg.write_text("[printer]\n[include extra.cfg]\n" + _SPLIT)
    await manager.sync()
    assert manager.status()["helix_pa_gauge"]["restart_required"] is True
    # Klipper holds the included value for probe.z_offset, never the block's.
    manager.helix.klippy_apis.query_objects = _loaded(
        {"stepper_z": {"position_endstop": "0.5"}, "probe": {"z_offset": "9"}})
    await manager._on_klippy_started()
    assert "restart_required" not in manager.status()["helix_pa_gauge"]
