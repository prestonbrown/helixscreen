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


def _plan(**kw):
    args = dict(enabled={"pa_gauge"}, objects=FORCE, installed={}, klipper_path=KLIPPER,
                klippy_error="", job_active=False)
    args.update(kw)
    return hc.plan_actions([GAUGE], **args)


def _plan_lane_pa(**kw):
    args = dict(enabled={"lane_pa"}, objects=["AFC", "extruder"], installed={},
                klipper_path=KLIPPER, klippy_error="", job_active=False)
    args.update(kw)
    return hc.plan_actions([LANE_PA], **args)


def test_enabled_companion_with_its_sensor_is_installed_and_waits_for_a_restart():
    actions = _plan()
    assert ("install", "helix_pa_gauge") in actions
    # A new module loads at the next Klipper restart, and that restart is
    # the user's to give.
    assert ("restart",) not in actions
    assert ("restart_pending", "helix_pa_gauge") in actions


def test_lane_pa_installs_for_a_lane_backend_and_both_files_are_linked():
    assert ("install", "helix_lane_pa") in _plan_lane_pa()
    assert LANE_PA.files == ("helix_lane_pa.py", "helix_lane_pa_providers.py")


def test_lane_pa_is_unavailable_without_a_lane_backend():
    assert _plan_lane_pa(objects=["extruder"]) == [
        ("unavailable", "helix_lane_pa", "no_lane_backend")]


def test_current_install_does_nothing():
    actions = _plan(installed={"helix_pa_gauge": {"files": True, "cfg": True, "current": True}})
    assert actions == []


def test_outdated_install_is_relinked():
    actions = _plan(installed={"helix_pa_gauge": {"files": True, "cfg": True, "current": False}})
    assert ("install", "helix_pa_gauge") in actions


def test_disabled_feature_removes_an_installed_companion():
    actions = _plan(enabled=set(),
                    installed={"helix_pa_gauge": {"files": True, "cfg": True, "current": True}})
    assert actions[0] == ("remove", "helix_pa_gauge")


def test_a_printer_without_the_sensor_gets_nothing_and_says_why():
    assert _plan(objects=["extruder", "toolhead"]) == [
        ("unavailable", "helix_pa_gauge", "no_force_sensor")]
    # Said whether or not the feature is switched on, so no screen offers it.
    assert _plan(enabled=set(), objects=["extruder"]) == [
        ("unavailable", "helix_pa_gauge", "no_force_sensor")]


def test_an_installed_companion_without_its_sensor_is_removed_then_reported():
    actions = _plan(objects=["extruder"],
                    installed={"helix_pa_gauge": {"files": True, "cfg": True, "current": True}})
    assert actions == [("remove", "helix_pa_gauge"), ("restart_pending", "helix_pa_gauge"),
                       ("unavailable", "helix_pa_gauge", "no_force_sensor")]


@pytest.mark.parametrize("sensor", ["load_cell", "load_cell_probe", "prtouch_v3"])
def test_every_force_sensor_kind_qualifies(sensor):
    assert ("install", "helix_pa_gauge") in _plan(objects=[sensor, "extruder"])


def test_unknown_object_list_changes_nothing():
    # Klippy not ready yet: no evidence either way, so leave files alone.
    installed = {"helix_pa_gauge": {"files": True, "cfg": True, "current": True}}
    assert _plan(objects=None, installed=installed) == []
    assert _plan(objects=None) == []


def test_unknown_klipper_path_reports_and_never_guesses():
    actions = _plan(klipper_path=None)
    assert actions == [("unavailable", "helix_pa_gauge", "klipper_path_unknown")]


def test_klipper_stopped_on_a_missing_companion_module_is_repaired_and_restarted():
    error = "Section 'helix_pa_gauge' is not a valid config section"
    actions = _plan(objects=None, klippy_error=error,
                    installed={"helix_pa_gauge": {"files": False, "cfg": True, "current": False}})
    assert actions == [("install", "helix_pa_gauge"), ("restart",)]


def test_other_klipper_errors_are_not_ours_to_restart():
    error = "Section 'cartographer' is not a valid config section"
    assert ("restart",) not in _plan(objects=None, klippy_error=error)


def test_no_restart_while_a_job_runs():
    error = "Section 'helix_pa_gauge' is not a valid config section"
    actions = _plan(objects=None, klippy_error=error, job_active=True,
                    installed={"helix_pa_gauge": {"files": False, "cfg": True, "current": False}})
    assert ("restart",) not in actions


# --- the executor's file order ----------------------------------------------

class FakeFs:
    def __init__(self, refuse_links=False):
        self.ops = []
        self.refuse_links = refuse_links

    def link(self, src, dst):
        if self.refuse_links:
            raise OSError("links not allowed here")
        self.ops.append(("link", Path(dst).name))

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


def test_a_refused_link_falls_back_to_a_copy():
    fs = FakeFs(refuse_links=True)
    hc.install(GAUGE, fs, plugin_dir="/p", klipper_path=KLIPPER, config_dir="/c")
    assert ("copy", "helix_pa_gauge.py") in fs.ops


def test_section_text_names_the_companion():
    assert hc.section_text(GAUGE).splitlines()[0].strip() == "[helix_pa_gauge]"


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


@pytest.mark.asyncio
async def test_sync_installs_on_a_printer_with_a_force_sensor(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    helix = FakeHelix(apis, {"pa_gauge"}, str(config))
    manager = hc.CompanionManager(helix, plugin_dir=str(plugin))
    await manager.sync()
    assert (klipper / "klippy" / "extras" / "helix_pa_gauge.py").exists()
    assert (config / "helix_companions" / "helix_pa_gauge.cfg").exists()
    status = manager.status()["helix_pa_gauge"]
    assert status["restart_pending"] and status["reason"] is None
    assert apis.gcode == []


@pytest.mark.asyncio
async def test_a_failed_install_asks_for_no_restart(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    shutil.rmtree(klipper / "klippy" / "extras")
    (klipper / "klippy" / "extras").write_text("not a directory")
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    manager = hc.CompanionManager(FakeHelix(apis, {"pa_gauge"}, str(config)),
                                  plugin_dir=str(plugin))
    await manager.sync()
    status = manager.status()["helix_pa_gauge"]
    assert status["reason"] and status["reason"].startswith("install_failed")
    assert status["restart_pending"] is False


@pytest.mark.asyncio
async def test_an_install_printer_cfg_cannot_include_asks_for_no_restart(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    helix = FakeHelix(apis, {"pa_gauge"}, str(config))
    helix.firmware_managed = True
    manager = hc.CompanionManager(helix, plugin_dir=str(plugin))
    await manager.sync()
    assert (config / "helix_companions" / "helix_pa_gauge.cfg").exists()
    assert manager.status()["helix_pa_gauge"]["restart_pending"] is False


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
    plugin, klipper, config = _tree(tmp_path)
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=["extruder"])
    helix = FakeHelix(apis, {"pa_gauge"}, str(config))
    manager = hc.CompanionManager(helix, plugin_dir=str(plugin))
    await manager.sync()
    assert manager.status()["helix_pa_gauge"]["reason"] == "no_force_sensor"
    assert not (config / "helix_companions").exists()
    # The sensor appears (a firmware swap, a config change): the reason goes.
    apis.objects = FORCE
    await manager.sync()
    assert manager.status()["helix_pa_gauge"]["reason"] is None


@pytest.mark.asyncio
async def test_sync_repairs_and_restarts_klipper_stopped_on_our_section(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    (config / "helix_companions").mkdir()
    (config / "helix_companions" / "helix_pa_gauge.cfg").write_text("[helix_pa_gauge]\n")
    apis = FakeApis({"klipper_path": str(klipper), "state": "error",
                     "state_message": "Section 'helix_pa_gauge' is not a valid config section"})
    helix = FakeHelix(apis, {"pa_gauge"}, str(config))
    await hc.CompanionManager(helix, plugin_dir=str(plugin)).sync()
    assert (klipper / "klippy" / "extras" / "helix_pa_gauge.py").exists()
    assert apis.gcode == ["RESTART"]


@pytest.mark.asyncio
async def test_sync_removes_when_the_feature_is_switched_off(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    helix = FakeHelix(apis, {"pa_gauge"}, str(config))
    manager = hc.CompanionManager(helix, plugin_dir=str(plugin))
    await manager.sync()
    helix._enabled = set()
    await manager.sync()
    assert not (config / "helix_companions" / "helix_pa_gauge.cfg").exists()
    assert not os.path.lexists(klipper / "klippy" / "extras" / "helix_pa_gauge.py")


@pytest.mark.asyncio
async def test_first_install_adds_the_include_to_printer_cfg_once(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    (config / "printer.cfg").write_text("[printer]\n")
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    manager = hc.CompanionManager(FakeHelix(apis, {"pa_gauge"}, str(config)),
                                  plugin_dir=str(plugin))
    await manager.sync()
    await manager.sync()
    text = (config / "printer.cfg").read_text()
    assert text.count(hc.INCLUDE_LINE) == 1
    assert (config / "printer.cfg.helixscreen-bak").read_text() == "[printer]\n"


@pytest.mark.asyncio
async def test_uninstall_takes_away_include_sections_and_modules(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    (config / "printer.cfg").write_text("[printer]\n")
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    await hc.CompanionManager(FakeHelix(apis, {"pa_gauge"}, str(config)),
                              plugin_dir=str(plugin)).sync()
    assert hc.uninstall_companions(config) is None
    assert (config / "printer.cfg").read_text() == "[printer]\n"
    assert not (config / "helix_companions").exists()
    assert not os.path.lexists(klipper / "klippy" / "extras" / "helix_pa_gauge.py")
    assert not os.path.lexists(klipper / "klippy" / "extras" / "helix_pa_fit.py")


def test_uninstall_with_nothing_installed_is_a_no_op(tmp_path):
    (tmp_path / "printer.cfg").write_text("[printer]\n")
    assert hc.uninstall_companions(tmp_path) is None
    assert (tmp_path / "printer.cfg").read_text() == "[printer]\n"


@pytest.mark.asyncio
async def test_a_switched_feature_syncs_when_the_status_is_next_read(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    helix = FakeHelix(apis, set(), str(config))
    manager = hc.CompanionManager(helix, plugin_dir=str(plugin))
    assert manager.note_opt_ins({}) is not None
    await asyncio.sleep(0)
    assert manager.note_opt_ins({"photos": True}) is None
    # The user switches the gauge on: the screen writes the opt-in, then
    # reads the status, and the companion goes in without a Klippy event.
    helix._enabled = {"pa_gauge"}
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
    plugin, klipper, config = _tree(tmp_path)
    cfg = config / "printer.cfg"
    cfg.write_text("[printer]\n")
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    manager = hc.CompanionManager(FakeHelix(apis, {"pa_gauge"}, str(config)),
                                  plugin_dir=str(plugin))
    await manager.sync()
    block = hc.INCLUDE_MARKER + "\n" + hc.INCLUDE_LINE + "\n"
    cfg.write_text("[printer]\n" + _SAVE + block)
    await manager.sync()
    assert cfg.read_text() == "[printer]\n" + block + _SAVE


@pytest.mark.asyncio
async def test_sync_leaves_a_correct_printer_cfg_byte_identical(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    cfg = config / "printer.cfg"
    cfg.write_text("[printer]\n" + _SAVE)
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    manager = hc.CompanionManager(FakeHelix(apis, {"pa_gauge"}, str(config)),
                                  plugin_dir=str(plugin))
    await manager.sync()
    first = cfg.read_bytes()
    backup = (config / "printer.cfg.helixscreen-bak").read_bytes()
    await manager.sync()
    assert cfg.read_bytes() == first
    assert (config / "printer.cfg.helixscreen-bak").read_bytes() == backup


_SPLIT = (_SAVE + hc.INCLUDE_MARKER + "\n" + hc.INCLUDE_LINE + "\n\n"
          "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
          "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
          "#*#\n#*# [probe]\n#*# z_offset = 2.0\n")


def _split_manager(tmp_path, print_state):
    plugin, klipper, config = _tree(tmp_path)
    cfg = config / "printer.cfg"
    cfg.write_text("[printer]\n")
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE,
                    print_state=print_state)
    manager = hc.CompanionManager(FakeHelix(apis, {"pa_gauge"}, str(config)),
                                  plugin_dir=str(plugin))
    return manager, cfg, config


@pytest.mark.asyncio
async def test_sync_merges_a_split_save_config_block_after_a_timestamped_backup(tmp_path):
    from klipper_autosave import read_autosave
    manager, cfg, config = _split_manager(tmp_path, "standby")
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


@pytest.mark.asyncio
async def test_sync_leaves_a_split_save_config_block_alone_while_printing(tmp_path):
    manager, cfg, config = _split_manager(tmp_path, "standby")
    await manager.sync()
    broken = "[printer]\n" + _SPLIT
    cfg.write_text(broken)
    manager.helix.klippy_apis.print_state = "printing"
    await manager.sync()
    assert cfg.read_text() == broken
    assert not (config / ".helix_backups").exists()
    manager.helix.klippy_apis.print_state = "standby"
    await manager.sync()
    assert cfg.read_text() != broken


@pytest.mark.asyncio
async def test_sync_after_a_block_edit_reports_restart_required(tmp_path):
    manager, cfg, config = _split_manager(tmp_path, "standby")
    await manager.sync()
    cfg.write_text("[printer]\n" + _SPLIT)
    await manager.sync()
    entry = manager.status()["helix_pa_gauge"]
    assert entry["restart_required"] is True
    assert "restarted before any SAVE_CONFIG" in entry["message"]


@pytest.mark.asyncio
async def test_sync_leaves_an_unreadable_save_config_block_alone(tmp_path):
    manager, cfg, config = _split_manager(tmp_path, "standby")
    await manager.sync()
    bad = "[printer]\n" + _SAVE + "\n" + _SAVE.replace("#*# [", "#*# stray line\n#*# [", 1)
    cfg.write_text(bad)
    await manager.sync()
    assert cfg.read_text() == bad
    assert "restart_required" not in manager.status()["helix_pa_gauge"]


@pytest.mark.asyncio
async def test_a_klippy_restart_clears_the_pending_and_required_flags(tmp_path):
    manager, cfg, config = _split_manager(tmp_path, "standby")
    await manager.sync()
    assert manager.status()["helix_pa_gauge"]["restart_pending"] is True
    cfg.write_text("[printer]\n" + _SPLIT)
    await manager.sync()
    assert manager.status()["helix_pa_gauge"]["restart_required"] is True
    # Another sync with no restart keeps both.
    await manager.sync()
    entry = manager.status()["helix_pa_gauge"]
    assert entry["restart_pending"] is True and entry["restart_required"] is True
    manager.helix.klippy_apis.config = {"stepper_z": {"position_endstop": "0.5"}, "probe": {"z_offset": "2.0"}}
    await manager._on_klippy_started()
    entry = manager.status()["helix_pa_gauge"]
    assert entry["restart_pending"] is False
    assert "restart_required" not in entry and "message" not in entry


@pytest.mark.asyncio
async def test_sync_leaves_the_block_alone_when_the_print_state_cannot_be_read(tmp_path):
    manager, cfg, config = _split_manager(tmp_path, "standby")
    await manager.sync()
    broken = "[printer]\n" + _SPLIT
    cfg.write_text(broken)
    manager.helix.klippy_apis.print_state = "unreadable"
    await manager.sync()
    assert cfg.read_text() == broken


@pytest.mark.asyncio
async def test_a_block_edit_in_a_sync_that_restarts_klipper_asks_for_no_second_restart(tmp_path):
    plugin, klipper, config = _tree(tmp_path)
    (config / "helix_companions").mkdir()
    (config / "helix_companions" / "helix_pa_gauge.cfg").write_text("[helix_pa_gauge]\n")
    cfg = config / "printer.cfg"
    cfg.write_text("[printer]\n" + _SPLIT)
    apis = FakeApis({"klipper_path": str(klipper), "state": "error",
                     "state_message": "Section 'helix_pa_gauge' is not a valid config section"})
    manager = hc.CompanionManager(FakeHelix(apis, {"pa_gauge"}, str(config)),
                                  plugin_dir=str(plugin))
    await manager.sync()
    assert apis.gcode == ["RESTART"]
    assert cfg.read_text().count("<--") == 1  # the block was merged
    assert "restart_required" not in manager.status()["helix_pa_gauge"]


@pytest.mark.asyncio
async def test_sync_during_klippy_startup_leaves_the_block_alone(tmp_path):
    # Klipper read printer.cfg before Moonraker reports it started: an edit now
    # is never read by that run, and the clear at klippy_started would hide it.
    manager, cfg, config = _split_manager(tmp_path, "standby")
    await manager.sync()
    broken = "[printer]\n" + _SPLIT
    cfg.write_text(broken)
    manager.helix.klippy_apis.info["state"] = "startup"
    await manager.sync()
    assert cfg.read_text() == broken
    manager.helix.klippy_apis.info["state"] = "ready"
    await manager.sync()
    assert cfg.read_text() != broken


@pytest.mark.asyncio
async def test_the_pending_restart_survives_a_moonraker_restart_until_klippy_starts(tmp_path):
    manager, cfg, config = _split_manager(tmp_path, "standby")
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
    plugin, klipper, config = _tree(tmp_path)
    cfg = config / "printer.cfg"
    cfg.write_text("[printer]\n")
    apis = FakeApis({"klipper_path": str(klipper), "state": "ready"}, objects=FORCE)
    helix = FakeHelix(apis, {"pa_gauge"}, str(config))
    helix.firmware_managed = True
    manager = hc.CompanionManager(helix, plugin_dir=str(plugin))
    await manager.sync()
    cfg.write_text("[printer]\n" + _SPLIT)
    await manager.sync()
    assert cfg.read_text() == "[printer]\n" + _SPLIT
    assert not (config / "printer.cfg.helixscreen-bak").exists()
    assert not (config / ".helix_backups").exists()


@pytest.mark.asyncio
async def test_klippy_started_keeps_the_pending_restart_until_klipper_holds_the_merged_block(
        tmp_path):
    manager, cfg, config = _split_manager(tmp_path, "standby")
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
    manager, cfg, config = _split_manager(tmp_path, "standby")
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
    manager, cfg, config = _split_manager(tmp_path, "standby")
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
