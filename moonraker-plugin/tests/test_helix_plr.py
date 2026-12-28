# SPDX-License-Identifier: GPL-3.0-or-later
"""
Power-loss recovery's save side (helix_plr.py): storage-safety verdict, the
PLR profile and switch, XY-homing safety, and the `plr` feature entry.

Run with: pytest tests/test_helix_plr.py -v
"""

import asyncio
import json
import os
import sys
import threading
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))
sys.path.insert(0, str(Path(__file__).parent))

import helix_plr
from helix_plr import (
    HomingCheck, PlrProfile, StorageVerdict, check_xy_homing, classify_block_device, parse_profile,
    unlisted_guard, saving_enabled, storage_verdict,
)


def run(coro):
    return asyncio.run(coro)


# --------------------------------------------------------------------------
# A fake /sys
# --------------------------------------------------------------------------


class FakeSys:
    """Builds /sys/dev/block/<maj>:<min> links into a fake /sys/devices tree."""

    def __init__(self, root: Path):
        self.root = root
        (root / "dev" / "block").mkdir(parents=True)
        self.devices = root / "devices"
        self.devices.mkdir()
        self._minor = 0

    def disk(self, name, files=None):
        disk = self.devices / "platform" / "block" / name
        disk.mkdir(parents=True)
        for rel, text in (files or {}).items():
            path = disk / rel
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(text + "\n")
        return disk

    def link(self, target, major=179):
        self._minor += 1
        dev = os.makedev(major, self._minor)
        (self.root / "dev" / "block" / ("%d:%d" % (major, self._minor))).symlink_to(target)
        return dev

    def partition(self, disk, name):
        part = disk / name
        part.mkdir()
        (part / "partition").write_text("1\n")
        return part


@pytest.fixture
def fake_sys(tmp_path):
    return FakeSys(tmp_path / "sys")


@pytest.mark.parametrize(
    "name, files, expected",
    [
        ("mmcblk0", {"device/type": "MMC"}, "emmc"),
        ("mmcblk1", {"device/type": "SD"}, "sd"),
        ("mmcblk2", {}, "unknown"),
        ("nvme0n1", {}, "ssd"),
        ("sda", {"removable": "0", "queue/rotational": "0"}, "ssd"),
        ("sdb", {"removable": "1", "queue/rotational": "0"}, "unknown"),
        ("sdc", {"removable": "0", "queue/rotational": "1"}, "unknown"),
        ("ubiblock0_1", {}, "nand"),
        ("mtdblock3", {}, "nand"),
        ("dm-0", {}, "unknown"),
    ],
)
def test_classify_block_device(fake_sys, name, files, expected):
    disk = fake_sys.disk(name, files)
    assert classify_block_device(fake_sys.root, fake_sys.link(disk)) == (expected, name)


def test_no_block_device_is_unknown(fake_sys):
    assert classify_block_device(fake_sys.root, os.makedev(0, 42)) == ("unknown", None)


def test_unreadable_type_is_unknown(fake_sys):
    disk = fake_sys.disk("mmcblk0", {})
    (disk / "device").mkdir()
    (disk / "device" / "type").mkdir()  # reading a directory fails
    assert classify_block_device(fake_sys.root, fake_sys.link(disk)) == ("unknown", "mmcblk0")


@pytest.mark.parametrize(
    "runtime, hint, expected",
    [
        ("emmc", "sd", StorageVerdict("emmc", True, "runtime", "dev")),
        ("sd", "emmc", StorageVerdict("sd", False, "runtime", "dev")),
        ("ssd", "unknown", StorageVerdict("ssd", True, "runtime", "dev")),
        ("unknown", "emmc", StorageVerdict("emmc", True, "printer_db", "dev")),
        ("unknown", "sd", StorageVerdict("sd", False, "printer_db", "dev")),
        ("nand", "nand", StorageVerdict("nand", True, "printer_db", "dev")),
        ("nand", "unknown", StorageVerdict("nand", False, "runtime", "dev")),
        ("unknown", "unknown", StorageVerdict("unknown", False, "none", "dev")),
        ("unknown", "bogus", StorageVerdict("unknown", False, "none", "dev")),
    ],
)
def test_storage_verdict(runtime, hint, expected):
    assert storage_verdict(runtime, "dev", hint) == expected


@pytest.mark.parametrize(
    "wear, tier, user, expected",
    [
        (True, 1, None, True),
        (True, 2, None, True),
        (True, 0, None, False),
        (False, 2, None, False),
        (False, 0, True, True),
        (True, 2, False, False),
    ],
)
def test_saving_enabled(wear, tier, user, expected):
    verdict = StorageVerdict("emmc" if wear else "sd", wear, "runtime", None)
    assert saving_enabled(verdict, tier, user) is expected


# --------------------------------------------------------------------------
# Profile and switch
# --------------------------------------------------------------------------


def test_profile_reads_every_key():
    profile = parse_profile({
        "tier": 2, "backend": "qidi_print_state", "storage_hint": "emmc",
        "z_holds_unpowered": True, "xy_home_gcode": "HOME_XY", "z_lift_mm": 3,
        "purge_gcode": "PURGE", "resume_skip_fraction": 0.25,
        "macro_vars": {"_STATE": ["a", "b", 3]}, "nozzle_standby_drop_c": 50,
    })
    assert profile == PlrProfile(2, "qidi_print_state", "emmc", True, "HOME_XY", 3.0,
                                 "PURGE", 0.25, {"_STATE": ("a", "b")}, 50.0)


def test_profile_bad_types_take_defaults():
    profile = parse_profile({
        "tier": "2", "backend": "marlin", "storage_hint": 4, "z_holds_unpowered": 1,
        "xy_home_gcode": "  ", "z_lift_mm": -1, "purge_gcode": "", "resume_skip_fraction": 2,
        "macro_vars": [], "nozzle_standby_drop_c": -5,
    })
    assert profile == PlrProfile()
    assert parse_profile({"tier": 9}).tier == 3
    assert parse_profile({}).resume_skip_fraction == 0.0      # re-trace
    assert parse_profile({"tier": True}).tier == 0


# --------------------------------------------------------------------------
# XY homing
# --------------------------------------------------------------------------


def homes(gcode, macros=None, **kw):
    return dict({"homing_override": dict(kw, gcode=gcode)},
                **{"gcode_macro " + name: {"gcode": text} for name, text in (macros or {}).items()})


# A sensorless Voron: G28 X Y runs the first two branches only.
SENSORLESS = """{% set home_all = 'X' not in params and 'Y' not in params and 'Z' not in params %}
{% if home_all or 'X' in params %}\n_HOME_X\n{% endif %}
{% if home_all or 'Y' in params %}\n_HOME_Y\n{% endif %}
{% if home_all or 'Z' in params %}\nG28 Z\nG1 Z10\n{% endif %}"""
HOME_X = "SET_TMC_CURRENT STEPPER=stepper_x CURRENT={cur}\nG28 X\nG91\nG1 X-10 F1200\nG90"
HOME_Y = "{% if 'y' in printer.toolhead.homed_axes %}\nG1 Y{y_up} F3000\n{% endif %}\nG28 Y"


def sensorless(home_x=HOME_X, **more):
    return homes(SENSORLESS, dict({"_home_x": home_x, "_home_y": HOME_Y}, **more))


@pytest.mark.parametrize("settings, reason", [
    ({}, None),
    (homes("G28 Z", axes="z"), None),
    (homes("G28 X\nG28 Y"), None),
    (homes("{% if 'x' not in printer.toolhead.homed_axes %}\nG28 X\n{% endif %}\n"
           "G90\nG1 X100 F6000\nG28 Y"), None),
    (sensorless(), None),
    (sensorless("_SPLIT", _split="G28 X{% if params.Z is defined %}Z{% endif %}"), None),
    ({"gcode_macro g28": {"gcode": "G28.1 {rawparams}", "rename_existing": "G28.1"}}, None),
    (homes("G28 X Y\nG1 X100 Y100\nG28 Z"), "override_homes_z"),
    (homes("G28 ; all"), "override_homes_z"),
    (homes(["G28 X0", "g28 z0"], axes="xy"), "override_homes_z"),
    (homes("{% if True %}G28 Z{% endif %}"), "override_homes_z"),
    (homes("{% if not params.X %}G28 Z{% endif %}"), "override_homes_z"),    # `X` alone is empty
    (homes(SENSORLESS.replace("home_all or 'Z' in", "printer.idle or 'Z' in"),
           {"_home_x": HOME_X, "_home_y": HOME_Y}), "override_homes_z"),
    (sensorless("G28 X\nG28"), "override_homes_z"),
    ({"gcode_macro G28": {"gcode": "G0028", "rename_existing": "G0028"}}, "override_homes_z"),
    (homes("G28 X\nG28 Y", set_position_z=0.0), "override_sets_z"),
    (homes("_HOME_X\n_HOME_Y\n_HOME_Z"), "override_unknown"),
    (homes("SET_KINEMATIC_POSITION Z=0\nG28 X Y", axes="xy"), "override_unknown"),
    (homes("{% if 'x' not in params %}_HOME_Z{% endif %}\nG28 X Y"), "override_unknown"),
    (homes("G28 X Y\nG90\nG1 Z10"), "override_unknown"),
    (sensorless("G28 X\nG91\nG1 X-10Z-2"), "override_unknown"),
    (sensorless("G28 X\nPROBE"), "override_unknown"),
    (sensorless("G28 X\n_HOME_X"), "override_unknown"),                      # calls itself
    (sensorless("G28 X {axes}"), "override_unknown"),
    (sensorless("G28 {% if printer.idle %}X{% endif %}"), "override_unknown"),  # else a bare G28
    (sensorless("G28 X\nRESTORE_GCODE_STATE NAME=a MOVE=1"), "override_unknown"),
    (sensorless("G28 X\n{% if printer.idle %}"), "override_unknown"),
])
def test_check_xy_homing(settings, reason):
    replaced = settings != {} and settings.get("homing_override", {}).get("axes") != "z"
    assert check_xy_homing(settings, "corexy") == HomingCheck(reason is None, reason, replaced)
    assert check_xy_homing(settings, "delta") == HomingCheck(False, "delta_kinematics", False)


# --------------------------------------------------------------------------
# The `plr` feature through helix_print
# --------------------------------------------------------------------------

from moonraker_fakes import (
    MockConfigHelper, MockDatabase, MockFileManager, MockHistory, MockKlippyApis, MockServer,
)
from helix_print import load_component  # noqa: E402


def make_helix(tmp_path, records=None):
    """A started component whose database holds `records`
    ({(namespace, key): value}) before component_init."""
    server = MockServer()
    gcodes = tmp_path / "printer_data" / "gcodes"
    gcodes.mkdir(parents=True)
    server.components["file_manager"] = MockFileManager(str(gcodes))
    server.components["database"] = MockDatabase()
    server.components["klippy_apis"] = MockKlippyApis()
    server.components["history"] = MockHistory()
    server.get_app_args = lambda: {"data_path": str(tmp_path / "printer_data")}
    for (namespace, key), value in (records or {}).items():
        run(server.components["database"].insert_item(namespace, key, value))
    component = load_component(MockConfigHelper(server, {
        "temp_dir": ".helix_temp", "symlink_dir": ".helix_print", "cleanup_delay": 3600,
        "enabled": True,
    }))
    run(component.component_init())
    return component


@pytest.fixture
def helix(tmp_path, fake_sys):
    component = make_helix(tmp_path)
    # start() probed the real /sys; the host's own disk must not decide the
    # storage verdict, so a test that wants one builds it in fake_sys.
    component.plr.sys_root = fake_sys.root
    component.plr.runtime_storage = component.plr.detect_storage()
    return component


def test_plr_feature_follows_a_profile_written_after_start(helix):
    db = helix.database
    assert run(helix._handle_status(None))["features"]["plr"]["available"] is False
    run(db.insert_item("helix-screen", "plr_profile", {"tier": 2}))
    assert run(helix._handle_status(None))["features"]["plr"]["available"] is True
    run(db.insert_item("helix-screen", "plr_profile", {"tier": 0}))
    entry = run(helix._handle_status(None))["features"]["plr"]
    assert (entry["available"], entry["reason"]) == (False, "not_listed")


# --------------------------------------------------------------------------
# The default profile of a printer the app's database does not list
# --------------------------------------------------------------------------

# What the app writes for a printer without a `plr` block (#1863).
UNLISTED = {"tier": 1, "backend": "generic", "storage_hint": "unknown",
            "z_holds_unpowered": False, "listed": False, "reason": None}


def test_parse_profile_reads_listed_and_reason():
    assert parse_profile(UNLISTED).listed is False
    # Every record an app wrote before `listed` came from a database block.
    assert parse_profile({"tier": 1}).listed is True
    assert parse_profile({"tier": 1, "listed": "no"}).listed is True
    assert parse_profile({"tier": 0, "reason": "gantry_drops"}).reason == "gantry_drops"
    assert parse_profile({"tier": 0, "reason": ""}).reason is None
    assert parse_profile({"tier": 0, "reason": 7}).reason is None


def z_motors(*leads, **more):
    return dict({"stepper_z%s" % (i or ""): {"rotation_distance": d} for i, d in enumerate(leads)},
                **more)


@pytest.mark.parametrize(
    "settings, status, qidi, expected",
    [
        ({}, {}, False, None),
        (z_motors(8.0), {}, False, None),
        (z_motors(4.0, 4.0, 4.0, z_tilt={}), {}, False, None),
        (z_motors(4.0, 4.1), {}, False, "gantry_drops"),
        (z_motors(8.0, 8.0, 8.0), {}, False, "gantry_drops"),
        (z_motors(4.0, None), {}, False, "gantry_drops"),
        ({"quad_gantry_level": {"gantry_corners": []}}, {}, False, "gantry_drops"),
        ({}, {"print_stats": {"state": "standby", "power_loss": 0}}, False, "firmware_recovery"),
        ({}, {"print_stats": {"state": "standby", "power_loss": None}}, False, None),
        ({}, {"virtual_sdcard": {"pl_env_valid": 0}}, False, "firmware_recovery"),
        ({}, {}, True, "firmware_recovery"),
        ({"gcode_macro detect_interruption": {"gcode": "M118 x"}}, {}, False,
         "firmware_recovery"),
        ({"gcode_macro resume_interrupted": {"gcode": "M118 x"}}, {}, False,
         "firmware_recovery"),
        ({"gcode_macro resume": {"gcode": "RESUME_BASE"}}, {}, False, None),
        (None, None, False, None),
    ],
)
def test_unlisted_guard(settings, status, qidi, expected):
    assert unlisted_guard(settings, status, qidi) == expected


def ready_with(helix, settings=None, status=None, kinematics="corexy", variables=None):
    """Klippy ready on a printer whose configfile holds `settings`, whose
    save_variables hold `variables` and whose subscription answers `status`."""
    apis = helix.klippy_apis
    cfg = {"printer": {"kinematics": kinematics}}
    cfg.update(settings or {})

    async def query(objects):
        out = {"configfile": {"settings": cfg},
               "toolhead": {"axis_minimum": [0, 0, 0, 0], "axis_maximum": [220, 220, 250, 0]}}
        if "save_variables" in objects and variables is not None:
            out["save_variables"] = {"variables": variables}
        return out

    apis.query_objects.side_effect = query
    apis.get_object_list.return_value = ["print_stats", "virtual_sdcard", "toolhead"] + \
        (["save_variables"] if variables is not None else [])
    apis.subscribe_objects.return_value = status or {}
    run(helix.plr.on_klippy_ready())


def plr_entry(helix):
    return run(helix._handle_status(None))["features"]["plr"]


LISTED = {"tier": 1, "listed": True}
# (profile, user switch, disk type, Klippy read) -> (available, enabled, saving, reason).
# A Klippy read of None means no ready yet; otherwise it is the printer's print_stats.
AVAILABILITY = {
    "no_profile": (None, None, None, None, (False, False, False, "not_listed")),
    "tier_0": ({"tier": 0}, None, None, None, (False, False, False, "not_listed")),
    "tier_0_user_on": ({"tier": 0}, {"enabled": True}, None, None,
                       (False, False, False, "not_listed")),
    "listed_off_by_default": ({"tier": 1}, None, None, None, (True, False, False, None)),
    "emmc": ({"tier": 1}, None, "MMC", None, (True, True, True, None)),
    "emmc_user_off": ({"tier": 1}, {"enabled": False}, "MMC", None, (True, False, False, None)),
    "sd_beats_the_hint": ({"tier": 2, "storage_hint": "emmc"}, None, "SD", None,
                          (True, False, False, None)),
    "sd_user_on": ({"tier": 2, "storage_hint": "emmc"}, {"enabled": True}, "SD", None,
                   (True, True, True, None)),
    "unlisted_sd": (UNLISTED, None, "SD", {}, (True, False, False, None)),
    "unlisted_emmc": (UNLISTED, None, "MMC", {}, (True, True, True, None)),
    "tier_0_gantry": ({"tier": 0, "listed": True, "reason": "gantry_drops"}, None, None, {},
                      (False, False, False, "gantry_drops")),
    "tier_0_delta": ({"tier": 0, "listed": True, "reason": "delta_kinematics"}, None, None, {},
                     (False, False, False, "delta_kinematics")),
    "vendor": ({"tier": 0, "backend": "vendor", "listed": True, "reason": "firmware_recovery"},
               None, None, {"print_stats": {"power_loss": 0}},
               (False, False, False, "firmware_recovery")),
}


def use_disk(helix, fake_sys, kind):
    disk = fake_sys.disk("mmcblk0", {"device/type": kind})
    helix.plr.runtime_storage = classify_block_device(fake_sys.root, fake_sys.link(disk))


@pytest.mark.parametrize("row", AVAILABILITY)
def test_plr_feature_entry(helix, fake_sys, row):
    profile, user, disk, klippy, expected = AVAILABILITY[row]
    if disk:
        use_disk(helix, fake_sys, disk)
    for key, value in (("plr_profile", profile), ("plr_user", user)):
        if value is not None:
            run(helix.database.insert_item("helix-screen", key, value))
    # plugin_features is not PLR's switch.
    run(helix.database.insert_item("helix-screen", "plugin_features", {"plr": True}))
    if klippy is not None:
        ready_with(helix, {}, klippy)
    available, enabled, saving, reason = expected
    assert plr_entry(helix) == {"version": 3, "available": available, "enabled": enabled,
                                "reason": reason, "saving": saving}
    assert run(helix.feature_enabled("plr")) is enabled
    assert run(helix.plr._saving()) is saving
    if klippy is not None:
        backend = ("generic", 1) if available else ("none", 0)
        assert helix.plr.backend(run(helix.plr.profile())) == backend


@pytest.mark.parametrize("profile, settings, status", [
    (UNLISTED, {}, None),
    (dict(UNLISTED, xy_home_gcode="MY_HOME_XY"), {"homing_override": {"gcode": "MY_HOME_ALL"}},
     None),
    (LISTED, {"quad_gantry_level": {}}, {"print_stats": {"power_loss": 0}}),
], ids=["unlisted", "unlisted_own_xy_homing", "listed_on_a_levelled_gantry"])
def test_a_ready_printer_acts_at_tier_1(helix, profile, settings, status):
    run(helix.database.insert_item("helix-screen", "plr_profile", profile))
    ready_with(helix, settings, status)
    entry = plr_entry(helix)
    assert (entry["available"], entry["reason"]) == (True, None)
    reply = run(helix.plr.status_reply())
    assert (reply["tier"], reply["backend"]) == (1, "generic")


@pytest.mark.parametrize(
    "settings, status, reason",
    [
        ({"quad_gantry_level": {}}, None, "gantry_drops"),
        ({}, {"print_stats": {"power_loss": 0}}, "firmware_recovery"),
        ({}, {"virtual_sdcard": {"pl_env_valid": 1}}, "firmware_recovery"),
        ({"gcode_macro detect_interruption": {"gcode": "M118 x"}}, None, "firmware_recovery"),
    ],
)
def test_an_unlisted_printer_klipper_rules_out_is_unavailable(helix, settings, status, reason):
    db = helix.database
    run(db.insert_item("helix-screen", "plr_profile", UNLISTED))
    run(db.insert_item("helix-screen", "plr_user", {"enabled": True}))
    events = []
    helix.server.send_event = lambda name, payload: events.append(name)
    ready_with(helix, settings, status)
    entry = plr_entry(helix)
    assert (entry["available"], entry["reason"], entry["saving"]) == (False, reason, False)
    assert helix.plr.backend(run(helix.plr.profile())) == ("none", 0)
    assert run(helix.plr._saving()) is False
    # The screens read the map before Klippy was ready; they read it again.
    assert "helix_print:helix_features_changed" in events


@pytest.mark.parametrize(
    "settings, kinematics, reason",
    [
        ({}, "delta", "delta_kinematics"),
        ({"homing_override": {"gcode": "MY_HOME_ALL"}}, "corexy", "override_unknown"),
    ],
)
def test_an_unlisted_printer_with_unsafe_xy_homing_acts_at_tier_0(helix, settings, kinematics,
                                                                   reason):
    run(helix.database.insert_item("helix-screen", "plr_profile", UNLISTED))
    ready_with(helix, settings, kinematics=kinematics)
    assert helix.plr.homing.reason == reason
    assert helix.plr.backend(run(helix.plr.profile())) == ("none", 0)
    reply = run(helix.plr.status_reply())
    assert reply["tier"] == 0 and "not_supported" in reply["offer"]["blocked_by"]
    # It can never offer, so it neither reports PLR available nor saves.
    entry = plr_entry(helix)
    assert (entry["available"], entry["reason"], entry["saving"]) == (False, reason, False)
    assert run(helix.plr._saving()) is False


def test_an_unlisted_printer_waits_for_klipper_to_be_read(helix):
    run(helix.database.insert_item("helix-screen", "plr_profile", UNLISTED))
    for read_again in (False, True):
        entry = plr_entry(helix)
        assert (entry["available"], entry["reason"]) == (False, "klipper_config_unread")
        assert helix.plr.backend(run(helix.plr.profile())) == ("none", 0)
        ready_with(helix)
        assert plr_entry(helix)["available"] is True
        helix.plr.on_klippy_gone()


def _configfile_fails(helix, monkeypatch):
    async def query(objects):
        raise RuntimeError("Klippy Disconnected")
    helix.klippy_apis.query_objects.side_effect = query


def _settings_missing(helix, monkeypatch):
    async def query(objects):
        return {"toolhead": {"axis_minimum": [0, 0, 0, 0], "axis_maximum": [220, 220, 250, 0]}}
    helix.klippy_apis.query_objects.side_effect = query


def _subscribe_fails(helix, monkeypatch):
    helix.klippy_apis.subscribe_objects.side_effect = RuntimeError("Klippy Disconnected")


def _qidi_detection_fails(helix, monkeypatch):
    async def detect(apis):
        raise RuntimeError("gcode/help timed out")
    monkeypatch.setattr(helix.plr, "_detect_qidi", detect)


def _object_list_fails(helix, monkeypatch):
    helix.klippy_apis.get_object_list.side_effect = RuntimeError("Klippy Disconnected")


@pytest.mark.parametrize("break_read", [_configfile_fails, _settings_missing, _subscribe_fails,
                                        _qidi_detection_fails, _object_list_fails])
def test_an_unlisted_printer_whose_klipper_read_fails_stays_unavailable(helix, fake_sys,
                                                                        monkeypatch, break_read):
    disk = fake_sys.disk("mmcblk0", {"device/type": "MMC"})
    helix.plr.runtime_storage = classify_block_device(fake_sys.root, fake_sys.link(disk))
    run(helix.database.insert_item("helix-screen", "plr_profile", UNLISTED))
    apis = helix.klippy_apis
    apis.get_object_list.return_value = ["print_stats", "virtual_sdcard", "toolhead"]
    apis.subscribe_objects.return_value = {}
    ready_with(helix, {"quad_gantry_level": {}})
    assert helix.plr.guard == "gantry_drops"
    helix.plr.on_klippy_gone()
    break_read(helix, monkeypatch)
    run(helix.plr.on_klippy_ready())
    entry = plr_entry(helix)
    assert (entry["available"], entry["reason"], entry["saving"]) == (
        False, "klipper_config_unread", False)
    assert helix.plr.backend(run(helix.plr.profile())) == ("none", 0)
    assert run(helix.plr._saving()) is False


def test_a_listed_printer_ignores_an_unread_klipper(helix):
    run(helix.database.insert_item("helix-screen", "plr_profile", {"tier": 1, "listed": True}))
    helix.klippy_apis.get_object_list.return_value = ["print_stats", "virtual_sdcard"]
    _configfile_fails(helix, None)
    run(helix.plr.on_klippy_ready())
    assert plr_entry(helix)["available"] is True


def test_a_superseded_ready_config_never_decides_the_guard(helix):
    run(helix.database.insert_item("helix-screen", "plr_profile", UNLISTED))
    ready_with(helix)
    assert helix.plr.guard is None

    async def query(objects):
        # An older ready's read lands while this one's read fails.
        helix.plr.gantry_settings = {"printer": {"kinematics": "corexy"}}
        raise RuntimeError("Klippy went away")

    helix.klippy_apis.query_objects.side_effect = query
    run(helix.plr.on_klippy_ready())
    assert helix.plr.guard == "klipper_config_unread"
    assert plr_entry(helix)["available"] is False


ZRESTORE_SECTIONS = {"gcode_macro _zrestore": {"gcode": "RESPOND"},
                     "gcode_macro _zrestore_ok": {"gcode": "ZRESTORE"}}


ZRESTORE_ANY_CASE = {"gcode_macro _ZRestore": {"gcode": "RESPOND"},
                     "GCODE_MACRO _ZRESTORE_OK": {"gcode": "ZRESTORE"}}
# (configfile macros, save_variables) -> the firmware recovers by itself. Z-Mod
# saves its record unless SAVE_ZMOD_DATA SAVE_RESTORE=0; unset reads 1.
FIRMWARE_RECOVERY = {
    "both_macros": (ZRESTORE_SECTIONS, None, True),
    "both_macros_unset": (ZRESTORE_SECTIONS, {}, True),
    "both_macros_saving": (ZRESTORE_SECTIONS, {"save_restore": 1}, True),
    "any_case": (ZRESTORE_ANY_CASE, None, True),
    "switched_off": (ZRESTORE_SECTIONS, {"save_restore": 0}, False),
    "only_zrestore": ({"gcode_macro _zrestore": {"gcode": "RESPOND"}}, None, False),
    "only_zrestore_ok": ({"gcode_macro _zrestore_ok": {"gcode": "ZRESTORE"}}, None, False),
    "no_macros": ({}, {"save_restore": 1}, False),
}


@pytest.mark.parametrize("row", FIRMWARE_RECOVERY)
def test_a_firmware_that_prompts_its_own_recovery_displaces_plr(helix, row):
    macros, variables, firmware = FIRMWARE_RECOVERY[row]
    run(helix.database.insert_item("helix-screen", "plr_profile", LISTED))
    run(helix.database.insert_item("helix-screen", "plr_user", {"enabled": True}))
    ready_with(helix, macros, variables=variables)
    if variables is not None:
        run(helix.plr.on_status_update({"save_variables": {"variables": variables}}))
    entry = plr_entry(helix)
    assert helix.plr.firmware_prompt is firmware
    assert (entry["available"], entry["reason"], entry["saving"]) == (
        (False, "firmware_recovery", False) if firmware else (True, None, True))
    assert helix.plr.backend(run(helix.plr.profile())) == (
        ("none", 0) if firmware else ("generic", 1))
    assert run(helix.plr._saving()) is (not firmware)


def test_an_unread_restore_switch_leaves_the_marker_unknown(helix):
    run(helix.database.insert_item("helix-screen", "plr_profile", {"tier": 1, "listed": True}))
    apis = helix.klippy_apis
    cfg = {"printer": {"kinematics": "corexy"}}
    cfg.update(ZRESTORE_SECTIONS)

    async def query(objects):
        if "save_variables" in objects:
            raise RuntimeError("save_variables query timed out")
        return {"configfile": {"settings": cfg},
                "toolhead": {"axis_minimum": [0, 0, 0, 0], "axis_maximum": [220, 220, 250, 0]}}

    apis.query_objects.side_effect = query
    apis.get_object_list.return_value = ["print_stats", "virtual_sdcard", "toolhead"]
    apis.subscribe_objects.return_value = {}
    run(helix.plr.on_klippy_ready())
    assert helix.plr.firmware_prompt is None


# One rule for the switch, shared with the app's plr_parse_firmware_restore_switch:
# an int that is not a bool counts as its value; anything else counts as on.
RESTORE_SWITCH_CASES = [("0", True), (0.5, True), (False, True), (None, True), (0, False),
                        (1, True), ("unset", True)]


@pytest.mark.parametrize("value, firmware_on", RESTORE_SWITCH_CASES)
def test_the_restore_switch_reads_one_way(value, firmware_on):
    variables = {} if value == "unset" else {"save_restore": value}
    assert helix_plr.firmware_prompts_recovery(ZRESTORE_SECTIONS, variables) is firmware_on


def test_a_restore_switch_changed_mid_session_is_followed(helix):
    run(helix.database.insert_item("helix-screen", "plr_profile", {"tier": 1, "listed": True}))
    ready_with(helix, ZRESTORE_SECTIONS, variables={"save_restore": 1})
    assert "save_variables" in helix.klippy_apis.subscribe_objects.call_args.args[0]
    assert plr_entry(helix)["reason"] == "firmware_recovery"

    # SAVE_ZMOD_DATA SAVE_RESTORE=0, no Klipper restart.
    run(helix.plr.on_status_update({"save_variables": {"variables": {"save_restore": 0}}}))
    assert helix.plr.firmware_prompt is False
    assert plr_entry(helix)["available"] is True

    run(helix.plr.on_status_update({"save_variables": {"variables": {"save_restore": 1}}}))
    assert plr_entry(helix)["reason"] == "firmware_recovery"


def test_a_superseded_ready_does_not_overwrite_the_marker(helix):
    run(helix.database.insert_item("helix-screen", "plr_profile", {"tier": 1, "listed": True}))
    apis = helix.klippy_apis
    cfg = {"printer": {"kinematics": "corexy"}}
    cfg.update(ZRESTORE_SECTIONS)
    reads = []

    async def query(objects):
        if "save_variables" in objects:
            reads.append(len(reads))
            if len(reads) == 1:
                # Ready A waits here while ready B runs to the end.
                await helix.plr.on_klippy_ready()
                return {"save_variables": {"variables": {"save_restore": 1}}}
            return {"save_variables": {"variables": {"save_restore": 0}}}
        return {"configfile": {"settings": cfg},
                "toolhead": {"axis_minimum": [0, 0, 0, 0], "axis_maximum": [220, 220, 250, 0]}}

    apis.query_objects.side_effect = query
    apis.get_object_list.return_value = ["print_stats", "virtual_sdcard", "toolhead",
                                         "save_variables"]
    apis.subscribe_objects.return_value = {}
    run(helix.plr.on_klippy_ready())
    assert len(reads) == 2
    assert helix.plr.firmware_prompt is False


def test_plr_profile_tier_is_read_at_init(tmp_path, fake_sys):
    component = make_helix(tmp_path, {("helix-screen", "plr_profile"): {"tier": 1}})
    # The sync probe alone, with no status read since init.
    assert component.plr.availability() == (True, None)


def test_plr_feature_reports_why_it_cannot_run(helix):
    helix.plr.has_virtual_sdcard = False
    entry = run(helix._handle_status(None))["features"]["plr"]
    assert (entry["available"], entry["enabled"], entry["reason"]) == (
        False, False, "no_virtual_sdcard")


def test_storage_detection_reads_the_data_dir(tmp_path, fake_sys, monkeypatch):
    disk = fake_sys.disk("mmcblk0", {"device/type": "MMC"})
    part = fake_sys.partition(disk, "mmcblk0p10")
    dev = fake_sys.link(part)
    real_stat = os.stat

    def fake_stat(path, *a, **k):
        st = real_stat(path, *a, **k)
        if str(path) == str(tmp_path):
            return os.stat_result((st.st_mode, st.st_ino, dev) + tuple(st)[3:])
        return st

    monkeypatch.setattr(helix_plr.os, "stat", fake_stat)

    class Stub:
        server = MockServer()
        database = None

    plr = helix_plr.HelixPlr(Stub(), tmp_path, sys_root=fake_sys.root)
    plr.start()
    assert plr.runtime_storage == ("emmc", "mmcblk0")


# --------------------------------------------------------------------------
# Slot store
# --------------------------------------------------------------------------

from helix_plr import (  # noqa: E402
    SLOT_PAYLOAD_MAX, SLOT_SIZE, SavePolicy, SlotStore, build_record, decode_slot, encode_slot,
    fit_record, mesh_cfg, mesh_record,
)


@pytest.fixture
def store(tmp_path):
    s = SlotStore(tmp_path / "helix-plr" / "snapshot.bin")
    s.open()
    yield s
    s.close()


def payload(n):
    return json.dumps({"n": n}).encode()


def test_slot_round_trip_and_bounds():
    assert decode_slot(encode_slot(7, b'{"a":1}')) == (7, b'{"a":1}')
    assert len(encode_slot(1, b"x" * SLOT_PAYLOAD_MAX)) == SLOT_SIZE
    with pytest.raises(ValueError):
        encode_slot(1, b"x" * (SLOT_PAYLOAD_MAX + 1))
    assert decode_slot(b"\0" * SLOT_SIZE) is None


def test_store_is_preallocated_and_alternates(store):
    assert store.path.stat().st_size == 2 * SLOT_SIZE
    assert store.load() is None
    for n in range(1, 6):
        assert store.write(payload(n)) == n
        assert store.load() == {"n": n, "seq": n}
    assert store.path.stat().st_size == 2 * SLOT_SIZE


def test_reopen_continues_the_sequence(tmp_path):
    path = tmp_path / "snapshot.bin"
    a = SlotStore(path)
    a.open()
    a.write(payload(1))
    a.write(payload(2))
    a.close()
    b = SlotStore(path)
    b.open()
    assert b.seq == 2
    assert b.write(payload(3)) == 3
    assert b.load() == {"n": 3, "seq": 3}
    b.close()


def _damage(path, slot, how):
    data = bytearray(path.read_bytes())
    base = slot * SLOT_SIZE
    if how == "crc":
        data[base + 22] ^= 0xFF  # inside the payload
    elif how == "truncated":
        for i in range(base + 24, base + SLOT_SIZE):
            data[i] = 0
    elif how == "magic":
        data[base] = ord("X")
    elif how == "length":
        data[base + 12:base + 16] = (SLOT_SIZE * 2).to_bytes(4, "little")
    path.write_bytes(bytes(data))


# Writing 1 then 2 leaves record 1 in slot 1 and record 2 in slot 0.
@pytest.mark.parametrize("damage, loaded", [
    ([(0, "crc")], 1),
    ([(0, "truncated")], 1),
    ([(0, "magic")], 1),
    ([(0, "length")], 1),
    ([(1, "crc")], 2),
    ([(1, "truncated")], 2),
    ([(0, "crc"), (1, "crc")], None),
])
def test_a_torn_slot_falls_back_to_the_other(store, damage, loaded):
    store.write(payload(1))
    store.write(payload(2))
    for slot, how in damage:
        _damage(store.path, slot, how)
    assert store.load() == (loaded and {"n": loaded, "seq": loaded})


def test_a_wrong_sized_file_is_reinitialised(tmp_path):
    path = tmp_path / "snapshot.bin"
    path.write_bytes(b"junk")
    s = SlotStore(path)
    s.open()
    assert path.stat().st_size == 2 * SLOT_SIZE
    assert s.load() is None
    s.close()


# --------------------------------------------------------------------------
# Record, mesh and policy
# --------------------------------------------------------------------------

STATUS = {
    "print_stats": {"state": "printing", "print_duration": 120.5, "filament_used": 33.0,
                    "info": {"current_layer": 4, "total_layer": 90}},
    "virtual_sdcard": {"file_position": 123456},
    "toolhead": {"position": [10, 20, 0.8, 500], "extruder": "extruder", "max_velocity": 300,
                 "max_accel": 5000, "square_corner_velocity": 5, "minimum_cruise_ratio": 0.5},
    "motion_report": {"live_position": [9.5, 19.5, 0.8, 498.2]},
    "gcode_move": {"gcode_position": [10, 20, 0.6, 12], "homing_origin": [0, 0, 0.2, 0],
                   "absolute_coordinates": True, "absolute_extrude": False, "speed": 100,
                   "speed_factor": 1.0, "extrude_factor": 0.95},
    "extruder": {"target": 220, "temperature": 219.6, "pressure_advance": 0.04,
                 "smooth_time": 0.04},
    "extruder_stepper belt": {"pressure_advance": 0.1},
    "heater_bed": {"target": 60, "temperature": 60.1},
    "heater_generic chamber": {"target": 40, "temperature": 38},
    "fan": {"speed": 0.5},
    "fan_generic aux": {"speed": 0.2},
    "firmware_retraction": {"retract_length": 0.8, "retract_speed": 35,
                            "unretract_extra_length": 0, "unretract_speed": 30},
    "exclude_object": {"objects": [{"name": "A"}, {"name": "B"}], "excluded_objects": ["B"]},
    "gcode_macro _STATE": {"count": 3, "other": 1},
    "bed_mesh": {"profile_name": "default", "mesh_min": [10, 10], "mesh_max": [200, 200],
                 "probed_matrix": [[0.1, 0.2], [0.0, -0.1]],
                 "profiles": {"default": {"mesh_params": {"x_count": 2}}}},
}


def test_build_record_reads_every_section_4_1_field():
    r = build_record(STATUS, 1000.0, {"_STATE": ("count",)})
    assert r == {
        "schema": 1, "saved_at": 1000.0, "file_position": 123456,
        "toolhead_pos": [10.0, 20.0, 0.8, 500.0], "live_pos": [9.5, 19.5, 0.8, 498.2],
        "gcode_pos": [10.0, 20.0, 0.6, 12.0], "layer": 4, "total_layers": 90,
        "print_duration": 120.5, "filament_used": 33.0,
        "skew": None,
        "gcode_offset": [0.0, 0.0, 0.2, 0.0], "abs_coord": True, "abs_extrude": False,
        "speed": 100.0, "speed_factor": 1.0, "extrude_factor": 0.95,
        "heaters": {"extruder": {"target": 220.0, "temp": 219.6},
                    "heater_bed": {"target": 60.0, "temp": 60.1},
                    "heater_generic chamber": {"target": 40.0, "temp": 38.0}},
        "fans": {"fan": 0.5, "fan_generic aux": 0.2},
        "active_extruder": "extruder",
        "limits": {"velocity": 300.0, "accel": 5000.0, "scv": 5.0, "min_cruise_ratio": 0.5},
        "pa": {"extruder": {"advance": 0.04, "smooth_time": 0.04}},
        "retraction": {"length": 0.8, "speed": 35.0, "extra": 0.0, "unretract_speed": 30.0},
        "objects": [{"name": "A"}, {"name": "B"}], "excluded": ["B"],
        "macro_vars": {"_STATE": {"count": 3}}, "power_fail_seen": False,
    }


def test_build_record_tolerates_missing_objects():
    r = build_record({}, 5.0)
    assert r["file_position"] is None and r["retraction"] is None and r["heaters"] == {}


def test_klippy_ready_subscribes_the_families_and_checks_virtual_sdcard(plr, helix):
    apis = helix.klippy_apis
    apis.get_object_list.return_value = [
        "print_stats", "toolhead", "extruder", "extruder1", "extruder_stepper belt",
        "heater_generic chamber", "fan_generic x", "gcode_macro M", "webhooks"]
    apis.subscribe_objects.return_value = {"toolhead": {"extruder": "extruder"}}
    run(plr.on_klippy_ready())
    assert plr.has_virtual_sdcard is False
    subs = apis.subscribe_objects.call_args[0][0]
    assert sorted(subs) == ["extruder", "extruder1", "fan_generic x", "gcode_macro M",
                            "heater_generic chamber", "print_stats", "toolhead"]
    assert all(v is None for v in subs.values())
    assert plr.status == {"toolhead": {"extruder": "extruder"}}


def test_mesh_record_and_cfg():
    saved = mesh_record(STATUS)
    assert (saved["profile"], saved["saved"], saved["params"]) == ("default", True, {"x_count": 2})
    adaptive = dict(STATUS, bed_mesh=dict(STATUS["bed_mesh"], profile_name="adaptive-1"))
    unsaved = mesh_record(adaptive)
    assert unsaved["saved"] is False
    text = mesh_cfg(unsaved)
    assert text.splitlines()[:5] == ["[bed_mesh helix_plr]", "version = 1", "points =",
                                     "\t  0.100000, 0.200000", "\t  0.000000, -0.100000"]
    assert "x_count = 2" in text and "algo = lagrange" in text and "max_y = 200.000000" in text
    big = dict(unsaved, points=[[0.0] * 7] * 7)
    assert "algo = bicubic" in mesh_cfg(big)
    assert mesh_record({"bed_mesh": {"probed_matrix": [[]]}}) is None


def rec(pos, **kw):
    r = build_record(STATUS, 0.0)
    r["file_position"] = pos
    r.update(kw)
    return r


def test_policy_interval_and_events():
    p = SavePolicy(1.0)
    assert p.decide(0.0, "printing", rec(10)) == "first"
    p.saved(0.0, rec(10))
    assert p.decide(0.5, "printing", rec(20)) is None       # under the interval
    assert p.decide(1.0, "printing", rec(10)) is None       # position unchanged
    assert p.decide(1.0, "printing", rec(30)) == "interval"
    p.saved(1.0, rec(30))
    assert p.decide(1.1, "printing", rec(31, layer=5)) == "event"
    assert p.decide(1.1, "printing", rec(31, excluded=["A", "B"])) == "event"
    assert p.decide(1.1, "printing", rec(31, speed_factor=1.2)) == "event"
    assert p.decide(1.1, "printing", rec(31, gcode_offset=[0, 0, 0.25, 0])) == "event"
    hot = rec(31)
    hot["heaters"] = dict(hot["heaters"], extruder={"target": 230.0, "temp": 219.0})
    assert p.decide(1.1, "printing", hot) == "event"
    warm = rec(31)
    warm["heaters"] = dict(warm["heaters"], extruder={"target": 220.0, "temp": 225.0})
    assert p.decide(1.1, "printing", warm) is None          # a temperature is not an event
    assert p.decide(1.1, "printing", rec(31, fans={"fan": 1.0})) == "event"


def test_policy_saves_once_on_pause_and_never_idle():
    p = SavePolicy(1.0)
    p.decide(0.0, "printing", rec(10))
    p.saved(0.0, rec(10))
    assert p.decide(0.2, "paused", rec(10)) == "pause"
    assert p.decide(5.0, "paused", rec(10)) is None
    assert p.decide(9.0, "standby", rec(99)) is None
    assert p.decide(9.0, "complete", rec(99)) is None


# --------------------------------------------------------------------------
# The snapshot loop inside the component
# --------------------------------------------------------------------------


class Clock:
    def __init__(self, t=1000.0):
        self.t = t

    def __call__(self):
        return self.t


@pytest.fixture
def plr(helix, tmp_path):
    config = tmp_path / "printer_data" / "config"
    config.mkdir()
    fm = helix.file_manager
    fm.get_directory = lambda name: str(config) if name == "config" else fm._gcodes_path
    db = helix.database
    run(db.insert_item("helix-screen", "plr_profile", {"tier": 2, "z_holds_unpowered": True}))
    run(db.insert_item("helix-screen", "plr_user", {"enabled": True}))
    (helix.gc_path / "sub").mkdir()
    (helix.gc_path / "sub" / "part.gcode").write_bytes(b"G1 X1\n" * 50000)
    p = helix.plr
    p.clock = Clock()
    return p


def added(plr, job_id="0000A1", filename="sub/part.gcode"):
    run(plr.on_history_changed({"action": "added", "job": {"job_id": job_id, "filename": filename}}))


def finished(plr, status, job_id="0000A1"):
    run(plr.on_history_changed({"action": "finished",
                                "job": {"job_id": job_id, "status": status}}))


def tick(plr, dt=1.0, **objects):
    plr.clock.t += dt
    run(plr.on_status_update(objects))


def printing_status(position, layer=1, state="printing"):
    s = json.loads(json.dumps(STATUS))
    s["print_stats"]["state"] = state
    s["print_stats"]["info"]["current_layer"] = layer
    s["virtual_sdcard"]["file_position"] = position
    return s


def test_job_start_records_identity(plr, helix):
    plr.store.write(b'{"stale": 1}')
    added(plr)
    job = run(helix.database.get_item("helix_plr", "job"))
    path = helix.gc_path / "sub" / "part.gcode"
    assert job["job_id"] == "0000A1" and job["filename"] == "sub/part.gcode"
    assert job["file_size"] == path.stat().st_size
    assert job["file_hash"] == helix_plr.file_hash(path)
    assert run(helix.database.get_item("helix_plr", "newest_job")) == {
        "job_id": "0000A1", "filename": "sub/part.gcode"}
    assert plr.store.load() is None


def test_file_hash_reads_both_ends(tmp_path):
    a = tmp_path / "a.gcode"
    b = tmp_path / "b.gcode"
    body = bytearray(b"G1 X1\n" * 50000)
    a.write_bytes(bytes(body))
    body[-3] = ord("9")
    b.write_bytes(bytes(body))
    assert helix_plr.file_hash(a) != helix_plr.file_hash(b)


def test_snapshots_are_saved_while_printing(plr):
    added(plr)
    tick(plr, **printing_status(100))
    assert plr.store.load()["file_position"] == 100
    tick(plr, 0.3, **printing_status(200))
    assert plr.store.load()["file_position"] == 100          # within the interval
    tick(plr, 1.0, **printing_status(300))
    assert plr.store.load()["file_position"] == 300
    tick(plr, 0.1, **printing_status(310, layer=2))
    assert plr.store.load()["layer"] == 2                    # layer change saves at once
    assert plr.store.load()["prev_live"] == [9.5, 19.5, 0.8, 498.2]


def test_nothing_is_saved_without_a_job_when_idle_or_switched_off(plr, helix):
    tick(plr, **printing_status(100))           # no job yet
    assert plr.store.load() is None
    added(plr)
    tick(plr, **printing_status(100, state="standby"))
    assert plr.store.load() is None
    run(helix.database.insert_item("helix-screen", "plr_user", {"enabled": False}))
    plr._switch = (True, float("-inf"))
    tick(plr, **printing_status(200))
    assert plr.store.load() is None


@pytest.mark.parametrize("status, job_id, kept, recorded", [
    ("completed", "0000A1", False, None),
    ("cancelled", "0000A1", False, None),
    ("error", "0000A1", True, "error"),
    ("klippy_shutdown", "0000A1", True, "klippy_shutdown"),
    ("klippy_disconnect", "0000A1", True, "klippy_disconnect"),
    ("completed", "0000FF", True, None),        # another job's finish
])
def test_how_a_job_ends_decides_the_snapshot(plr, helix, status, job_id, kept, recorded):
    added(plr)
    tick(plr, **printing_status(100))
    finished(plr, status, job_id=job_id)
    snapshot = plr.store.load()
    assert (snapshot and snapshot["file_position"]) == (100 if kept else None)
    job = run(helix.database.get_item("helix_plr", "job"))
    assert (job is not None) is kept
    assert (job or {}).get("finished_status") == recorded


def test_the_job_record_survives_a_restart(plr, helix):
    added(plr)
    plr.job = None
    run(plr.load_job())
    assert plr.job["job_id"] == "0000A1"


def test_mesh_is_kept_after_layer_one(plr, helix, tmp_path):
    added(plr)
    adaptive = printing_status(100)
    adaptive["bed_mesh"]["profile_name"] = "adaptive"
    tick(plr, **adaptive)
    assert "mesh" not in plr.job
    adaptive["print_stats"]["info"]["current_layer"] = 2
    tick(plr, **adaptive)
    job = run(helix.database.get_item("helix_plr", "job"))
    assert job["mesh"]["saved"] is False and job["mesh"]["profile"] == "adaptive"
    cfg = tmp_path / "printer_data" / "config" / "helix-plr" / "mesh.cfg"
    assert cfg.read_text().startswith("[bed_mesh helix_plr]\n")
    finished(plr, "completed")
    assert not cfg.exists()


def test_a_saved_mesh_writes_no_cfg(plr, tmp_path):
    added(plr)
    tick(plr, **printing_status(100, layer=2))
    assert plr.job["mesh"]["saved"] is True
    assert not (tmp_path / "printer_data" / "config" / "helix-plr" / "mesh.cfg").exists()


def test_overflowing_objects_go_to_the_job_record(plr, helix):
    run(helix.database.insert_item("helix-screen", "plr_profile", {
        "tier": 2, "z_holds_unpowered": True, "macro_vars": {"_STATE": ["count"]}}))
    added(plr)
    s = printing_status(100)
    s["exclude_object"]["objects"] = [{"name": "obj%d" % i, "polygon": [[i, i]] * 30}
                                      for i in range(30)]
    tick(plr, **s)
    assert plr.store.load()["overflow"] == ["macro_vars", "objects"]
    job = run(helix.database.get_item("helix_plr", "job"))
    assert len(job["overflow"]["objects"]) == 30
    assert job["overflow"]["macro_vars"] == {"_STATE": {"count": 3}}


def test_every_write_is_synced(store, monkeypatch):
    synced = []
    real = helix_plr._sync_data
    monkeypatch.setattr(helix_plr, "_sync_data", lambda fd: (synced.append(fd), real(fd)))
    store.write(payload(1))
    store.write(payload(2))
    assert len(synced) == 2


# --------------------------------------------------------------------------
# Layer follower
# --------------------------------------------------------------------------

import io  # noqa: E402

import helix_gcode_reader  # noqa: E402
from helix_plr import LayerFollower  # noqa: E402


def layered_gcode(layers=40, lines=30):
    out = ["M83"]
    for n in range(1, layers + 1):
        out.append(";LAYER_CHANGE")
        out.append("G1 Z%.1f" % (n * 0.2))
        out.extend("G1 X%d Y%d E.05" % (i, n) for i in range(lines))
    return ("\n".join(out) + "\n").encode()


class NoThrottle:
    def __init__(self):
        self.calls = 0

    def pace(self, n):
        self.calls += 1


@pytest.fixture
def gfile(tmp_path):
    path = tmp_path / "gcodes" / "part.gcode"
    path.parent.mkdir()
    path.write_bytes(layered_gcode())
    return path


def ident(path):
    return helix_plr.file_identity(path)


def full_scan_starts(data):
    starts = {}
    helix_gcode_reader.scan_to_offset(
        io.BytesIO(data), len(data),
        on_layer_start=lambda layer, off, st: starts.__setitem__(layer, (off, st)))
    return starts


def test_follower_builds_the_index_in_steps(gfile):
    data = gfile.read_bytes()
    index = helix_gcode_reader.layer_index_path(gfile.parent, "part.gcode")
    f = LayerFollower(gfile, index, ident(gfile), limiter=NoThrottle())
    for pos in (1000, 5000, 5001, len(data) // 2, len(data)):
        f.step(pos)
    assert f.offset == len(data)
    f.finish(len(data))
    summary = helix_gcode_reader.read_layer_index(index, ident(gfile))
    assert summary.complete is True
    expected = full_scan_starts(data)
    for layer in (1, 17, 40):
        cp = helix_gcode_reader.read_layer_index(index, ident(gfile),
                                                 max_offset=expected[layer][0])
        assert cp.at_or_before.layer == layer
        assert cp.at_or_before.offset == expected[layer][0]
        assert cp.at_or_before.state == expected[layer][1]


def test_follower_never_reads_past_file_position(gfile):
    data = gfile.read_bytes()
    index = helix_gcode_reader.layer_index_path(gfile.parent, "part.gcode")
    f = LayerFollower(gfile, index, ident(gfile), limiter=NoThrottle())
    f.step(3000)
    assert f.offset <= 3000
    summary = helix_gcode_reader.read_layer_index(index, ident(gfile))
    assert summary.last.offset < 3000


@pytest.mark.parametrize("appears", ["at_start", "mid_print"])
def test_a_complete_index_is_neither_read_again_nor_written(gfile, monkeypatch, appears):
    data = gfile.read_bytes()
    index = helix_gcode_reader.layer_index_path(gfile.parent, "part.gcode")
    throttle = NoThrottle()
    f = LayerFollower(gfile, index, ident(gfile), limiter=throttle)
    if appears == "mid_print":
        f.step(0)                                   # loaded: no index yet
    helix_gcode_reader.write_layer_index(index, ident(gfile), [], [], len(data))
    before = open(index, "rb").read()
    f.step(len(data) // 4)                          # finds the index complete
    reads = []
    monkeypatch.setattr(helix_gcode_reader, "scan_to_offset", lambda *a, **k: reads.append(a))
    calls = throttle.calls
    f.step(len(data) // 2)
    f.finish(None)
    assert f.complete is True and f.offset < len(data)
    assert reads == [] and throttle.calls == calls and open(index, "rb").read() == before
    assert appears == "mid_print" or calls == 0


def test_follower_resumes_from_its_index_after_a_restart(gfile):
    data = gfile.read_bytes()
    index = helix_gcode_reader.layer_index_path(gfile.parent, "part.gcode")
    a = LayerFollower(gfile, index, ident(gfile), limiter=NoThrottle())
    a.step(len(data) // 2)
    a.finish(len(data))
    b = LayerFollower(gfile, index, ident(gfile), limiter=NoThrottle())
    b.step(0)
    assert b.offset == helix_gcode_reader.read_layer_index(index, ident(gfile)).last.offset
    b.step(len(data))
    b.finish(len(data))
    lines = open(index).read().splitlines()
    layers = [json.loads(l)["layer"] for l in lines[1:] if "layer" in json.loads(l)]
    assert layers == list(range(1, 41))          # no layer twice, none missing


def test_follower_is_throttled(gfile, monkeypatch):
    monkeypatch.setattr(helix_gcode_reader, "CHECK_INTERVAL_BYTES", 256)
    data = gfile.read_bytes()
    index = helix_gcode_reader.layer_index_path(gfile.parent, "part.gcode")
    throttle = NoThrottle()
    LayerFollower(gfile, index, ident(gfile), limiter=throttle).step(len(data))
    assert throttle.calls >= len(data) // 256 - 2 > 10


class SyncExecutor:
    """Runs follower steps at once on the calling thread."""

    def submit(self, fn, *args):
        from concurrent.futures import Future
        fut = Future()
        try:
            fut.set_result(fn(*args))
        except Exception as e:
            fut.set_exception(e)
        return fut

    def shutdown(self, wait=True):
        pass


@pytest.mark.parametrize("status, complete", [("completed", True), ("cancelled", False)])
def test_component_follows_the_print(plr, helix, monkeypatch, status, complete):
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    path = helix.gc_path / "sub" / "part.gcode"
    path.write_bytes(layered_gcode())
    size = path.stat().st_size
    plr._follow_executor = SyncExecutor()
    added(plr)
    plr.follower = None
    tick(plr, **printing_status(500))
    assert plr.follower is not None and plr.follower.offset == 0   # under FOLLOW_MIN_BYTES
    tick(plr, 0.1, **printing_status(size // 2, layer=2))          # a layer change follows
    first = plr.follower.offset
    assert 0 < first <= size // 2
    tick(plr, helix_plr.FOLLOW_INTERVAL_S, **printing_status(size * 3 // 4, layer=2))
    assert first < plr.follower.offset <= size * 3 // 4             # and so does the interval
    tick(plr, 0.1, **printing_status(size, layer=3))
    follower = plr.follower
    finished(plr, status)
    index = helix_gcode_reader.layer_index_path(helix.gc_path, "sub/part.gcode")
    summary = helix_gcode_reader.read_layer_index(index, ident(path))
    assert summary.last is not None and summary.complete is complete
    assert plr.follower is None and follower.complete is complete


def printing_from(path, position, layer=1):
    s = printing_status(position, layer=layer)
    s["virtual_sdcard"]["file_path"] = str(path)
    return s


def test_follower_moves_to_the_file_klipper_reads_after_a_stale_path(plr, helix, monkeypatch):
    """A .3mf start can report the previous job's file for its first frames
    while the firmware unpacks the plate; the follower moves to the new file."""
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    old = helix.gc_path.parent / "previous.gcode"
    new = helix.gc_path.parent / "plate_1.gcode"
    old.write_bytes(layered_gcode())
    new.write_bytes(layered_gcode())
    plr._follow_executor = SyncExecutor()
    added(plr)
    tick(plr, **printing_from(old, 2000))
    assert plr.follower.path == old.resolve()
    old.unlink()
    tick(plr, 0.1, **printing_from(new, 4000, layer=2))
    assert plr.job["print_path"] == str(new)
    tick(plr, 0.1, **printing_from(new, 6000, layer=3))
    assert plr.follower.path == new.resolve() and plr.follower.offset > 0


def test_a_follower_whose_file_is_gone_retries_after_a_pause(plr, helix, monkeypatch):
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    path = helix.gc_path.parent / "copy.gcode"
    path.write_bytes(layered_gcode())
    steps = []
    executor = SyncExecutor()
    submit = executor.submit
    executor.submit = lambda fn, *a: (steps.append(fn) if getattr(fn, "__name__", "") == "step"
                                      else None, submit(fn, *a))[1]
    plr._follow_executor = executor
    added(plr)
    tick(plr, **printing_from(path, 2000))
    path.unlink()
    for layer, position in enumerate(range(4000, 40000, 2000), start=2):
        tick(plr, 0.5, **printing_from(path, position, layer))
    assert len(steps) == 2      # the first step, then the one that failed
    tick(plr, helix_plr.FOLLOW_INTERVAL_S, **printing_from(path, 42000, 30))
    assert len(steps) == 3
    # Rebuilt from the current target: the job's own file, the copy being gone.
    assert plr.follower.path == (helix.gc_path / "sub" / "part.gcode").resolve()


# --------------------------------------------------------------------------
# Offer rules
# --------------------------------------------------------------------------

from helix_plr import OfferInputs, offer_verdict  # noqa: E402

OK_INPUTS = OfferInputs("interrupted", "A1", "A1", True, 5, 2, True, 300.0)


@pytest.mark.parametrize(
    "change, blocked",
    [
        ({}, []),
        ({"newest_job_status": "klippy_shutdown"}, ["not_interrupted"]),
        ({"newest_job_status": "completed"}, ["not_interrupted"]),
        ({"snapshot_job_id": None}, ["no_snapshot"]),
        ({"snapshot_job_id": "A0"}, ["no_snapshot"]),
        ({"identity_ok": False}, ["file_changed"]),
        ({"layer": 1}, ["too_early"]),
        ({"layer": None, "print_duration": 119.0}, ["too_early"]),
        ({"layer": None, "print_duration": 120.0}, []),
        ({"tier": 0}, ["not_supported"]),
        ({"klippy_ready": False}, ["klippy_not_ready"]),
        ({"tier": 0, "klippy_ready": False}, ["not_supported", "klippy_not_ready"]),
    ],
)
def test_offer_verdict(change, blocked):
    verdict = offer_verdict(OK_INPUTS._replace(**change))
    assert verdict.blocked_by == blocked and verdict.available is (not blocked)


# --------------------------------------------------------------------------
# Endpoints: status, plan, prepare, commit, abort, discard
# --------------------------------------------------------------------------

from helix_plr import RESUME_LINK  # noqa: E402


class Req:
    def __init__(self, **params):
        self.params = params

    def get(self, key, default=None):
        return self.params.get(key, default)


def straight_layers(object_name=None):
    """Five layers of 100 moves; with object_name, each layer's moves are
    one EXCLUDE_OBJECT_START/END block, followed by a travel and a short
    second object, `peg`."""
    out = ["M83", "G1 F600"]
    for n in range(1, 6):
        out += [";LAYER_CHANGE", "SET_PRINT_STATS_INFO CURRENT_LAYER=%d" % n,
                "G1 Z%.1f" % (n * 0.2)]
        if object_name:
            out.append("EXCLUDE_OBJECT_START NAME=%s" % object_name)
        out += ["G1 X%d Y10 E.05" % i for i in range(1, 101)]
        if object_name:
            out += ["EXCLUDE_OBJECT_END NAME=%s" % object_name,
                    "G1 X120 Y30 F6000", "EXCLUDE_OBJECT_START NAME=peg",
                    "G1 X121 Y30 E.05", "G1 X122 Y30 E.05", "EXCLUDE_OBJECT_END NAME=peg",
                    "G1 F600"]
    return ("\n".join(out) + "\n").encode()


@pytest.fixture
def resume(plr, helix):
    """A tier-2 printer after a power cut during layer 4 of sub/part.gcode."""
    return power_cut_in_layer_4(plr, helix, straight_layers())


@pytest.fixture
def resume_in_object(plr, helix):
    """The same cut, in a file whose layers are each one object's block: the
    resume point falls inside the block."""
    return power_cut_in_layer_4(plr, helix, straight_layers("box.stl_id_0_copy_0"))


def power_cut_in_layer_4(plr, helix, data):
    path = helix.gc_path / "sub" / "part.gcode"
    path.write_bytes(data)
    plr._follow_executor = SyncExecutor()
    plr._plan_executor = SyncExecutor()
    events = []
    helix.server.send_event = lambda name, payload: events.append((name, payload))
    plr.events = events
    added(plr, job_id="0000B2")
    helix.history.add_job("0000B2", filename="sub/part.gcode", status="interrupted")
    # The nozzle on X=50 of layer 4, the head 20 lines (1 mm of E) further on.
    layer4 = data.index(b"SET_PRINT_STATS_INFO CURRENT_LAYER=4")
    head = data.index(b"G1 X70 Y10", layer4)
    record = build_record(printing_status(head, layer=4), 1000.0)
    record.update({
        "toolhead_pos": [69.0, 10.0, 0.8, 1000.0],
        "live_pos": [49.5, 10.0, 0.8, 1000.0 - 20 * 0.05 - 0.025],
        "gcode_offset": [0.0, 0.0, 0.0, 0.0], "extrude_factor": 1.0, "speed_factor": 1.0,
        "active_extruder": "extruder", "retraction": None, "objects": [
            {"name": "A", "polygon": [[40, 0], [120, 0], [120, 40], [40, 40]]}],
        "excluded": [], "macro_vars": {}})
    record["heaters"]["heater_generic chamber"] = {"target": 0.0, "temp": 25.0}
    plr.store.write(fit_record(record)[0])
    plr.klippy_ready = True
    plr.firmware_prompt = False  # the configfile read found no restore prompt
    plr.policy.reset()

    printer = FakePrinter()
    helix.klippy_apis.query_objects.side_effect = printer.query
    helix.klippy_apis.run_gcode.side_effect = printer.run_gcode
    plr.printer = printer

    async def no_wait(seconds):
        plr.clock.t += seconds

    plr._sleep = no_wait
    return data


class FakePrinter:
    """Klipper as PLR sees it: heaters that reach a target once set (when
    `heats`), and homed axes that follow G28 X Y and SET_KINEMATIC_POSITION.
    With `nozzle_rate` (`bed_rate`) set, the nozzle (bed) climbs that many
    degrees per query toward its target instead. `log` holds each script with
    the nozzle and bed temperatures it was sent at."""

    def __init__(self):
        self.settings = {}
        self.config = {}
        self.bed = 55.0
        self.chamber = 25.0
        self.nozzle = 25.0
        self.z = 0.0
        self.relative = False
        self.old_klipper = False          # ignores SET_HOMED, marks X, Y and Z homed
        self.heats = True
        self.homed = ""
        self.state = "standby"
        self.seeks = True                 # M26 moves the position of a file not yet started
        self.file_position = 0
        self.travels = []                 # Z of every XY move and XY homing
        self.idle = []                    # idle_timeout states to answer, one per query
        self.fail_on = None
        self.nozzle_rate = None
        self.nozzle_target = 0.0
        self.bed_rate = None
        self.bed_target = 0.0
        self.log = []

    async def run_gcode(self, script):
        self.log.append((script, self.nozzle, self.bed))
        if self.fail_on and script.startswith(self.fail_on):
            raise RuntimeError(self.fail_message)
        for line in script.splitlines():
            words = line.split()
            if not words:
                continue
            if words[0] == "M140" and self.bed_rate is not None:
                self.bed_target = float(words[1][1:])
            elif words[0] == "M140" and self.heats:
                self.bed = float(words[1][1:])
            elif words[0] == "M104" and self.nozzle_rate is not None:
                self.nozzle_target = float(words[1][1:])
            elif words[0] == "M104" and self.heats:
                self.nozzle = float(words[1][1:])
            elif words[0] == "SET_HEATER_TEMPERATURE" and self.heats:
                self.chamber = float(line.split("TARGET=")[1])
            elif words[0] == "G28":
                self.homed = "".join(sorted(set(self.homed) | {"x", "y"}))
                self.travels.append(self.z)
            elif words[0] == "SET_KINEMATIC_POSITION":
                homed = line.split("SET_HOMED=")[1].split()[0].lower() \
                    if "SET_HOMED=" in line and not self.old_klipper else "xyz"
                self.homed = "".join(sorted(set(self.homed) | set(homed)))
                if "Z=" in line:
                    self.z = float(line.split("Z=")[1].split()[0])
            elif words[0] in ("G90", "G91"):
                self.relative = words[0] == "G91"
            elif words[0] == "M26" and self.seeks:
                self.file_position = int(words[1][1:])
            elif words[0] in ("G0", "G1"):
                if any(w[0] in "XY" for w in words[1:]):
                    self.travels.append(self.z)
                for w in words[1:]:
                    if w.startswith("Z"):
                        self.z = self.z + float(w[1:]) if self.relative else float(w[1:])
        return "ok"

    def fail(self, prefix, message):
        self.fail_on, self.fail_message = prefix, message

    async def query(self, objects):
        out = {}
        if "print_stats" in objects:
            out["print_stats"] = {"state": self.state}
        if "idle_timeout" in objects:
            out["idle_timeout"] = {"state": self.idle.pop(0) if self.idle else "Ready"}
        if "virtual_sdcard" in objects:
            out["virtual_sdcard"] = {"file_position": self.file_position}
        if "heater_bed" in objects:
            if self.bed_rate is not None and self.bed < self.bed_target:
                self.bed = min(self.bed_target, self.bed + self.bed_rate)
            out["heater_bed"] = {"temperature": self.bed, "target": 0.0}
        if "extruder" in objects:
            if self.nozzle_rate is not None and self.nozzle < self.nozzle_target:
                self.nozzle = min(self.nozzle_target, self.nozzle + self.nozzle_rate)
            out["extruder"] = {"temperature": self.nozzle}
        if "heater_generic chamber" in objects:
            out["heater_generic chamber"] = {"temperature": self.chamber}
        if "bed_mesh" in objects:
            out["bed_mesh"] = {"profiles": {"default": {}}}
        if "toolhead" in objects:
            out["toolhead"] = {"axis_minimum": [0, 0, 0, 0], "axis_maximum": [220, 220, 250, 0],
                               "homed_axes": self.homed, "position": [0.0, 0.0, self.z, 0.0]}
        if "configfile" in objects:
            out["configfile"] = {"settings": {
                "printer": {"kinematics": "corexy"},
                "bed_mesh": {"mesh_min": [10.0, 10.0], "mesh_max": [210.0, 210.0]},
                "stepper_x": {"position_endstop": 220.0},
                "stepper_y": {"position_endstop": 220.0},
                **self.settings}, "config": self.config}
        return out


HEATERS_OFF = "M104 S0\nM140 S0\nSET_HEATER_TEMPERATURE HEATER=chamber TARGET=0\nM107"


def sent(helix):
    return [c.args[0] for c in helix.klippy_apis.run_gcode.call_args_list]


@pytest.mark.parametrize("name, on, skew", [
    ("Lantern", True, "Lantern"), ("Lantern", False, ""), ("Lantern", None, None),
    ("Unsaved", True, None)])
def test_the_plan_brings_back_the_skew_correction_the_print_had(plr, resume, name, on, skew):
    record = plr.store.load()
    record.update(skew=name, skew_on=on)
    # Klipper's settings lower the names, so the last of two profiles stays, and
    # leave out a section with no options.
    plr.printer.settings = {"skew_correction lantern": {
        "xy_skew": 0.1, "xz_skew": 0.0, "yz_skew": 0.0}}
    plr.printer.config = {"skew_correction": {}}
    for profile, xy in (("Lantern", "0.005"), ("LANTERN", "0.1")):
        plr.printer.config["skew_correction " + profile] = {
            "xy_skew": xy, "xz_skew": "0.0", "yz_skew": "0.0"}
    plr.store.write(fit_record(record)[0])
    plan = run(plr.handle_plan(Req()))
    assert plr._plan.skew == skew
    assert ("accept_skew_unknown" in plan["requires"]) is (skew is None)
    if skew:
        assert plr._skew_factors(record) == (0.005, 0.0, 0.0)


def test_a_save_that_does_not_tell_about_skew_keeps_the_last_answer_for_a_while(plr):
    added(plr)
    plr.skew_sections = {"skew_correction Lantern": {
        "xy_skew": "0.005", "xz_skew": "0.0", "yz_skew": "0.0"}}

    def saved(position, dt, head_x):
        status = printing_status(position)
        status["skew_correction"] = {"current_profile_name": "Lantern"}
        status["gcode_move"] = dict(status.get("gcode_move") or {},
                                    gcode_position=[100.0, 100.0, 0.8, 0.0], homing_origin=[0, 0, 0, 0])
        status["toolhead"] = dict(status["toolhead"], position=[head_x, 100.0, 0.8, 500.0])
        tick(plr, dt, **status)
        return plr.store.load()["skew_on"]

    assert saved(100, 0, 60.0) is None
    assert saved(200, 2, 99.5) is True
    assert saved(300, 2, 60.0) is True
    assert saved(400, 2, 100.0) is False
    assert saved(500, 40, 60.0) is None


def test_status_offers_the_interrupted_job(plr, resume):
    reply = run(plr.handle_status(Req()))
    assert reply["offer"] == {"available": True, "blocked_by": []}
    assert (reply["tier"], reply["backend"], reply["saving"]) == (2, "generic", True)
    assert reply["snapshot"]["job_id"] == "0000B2" and reply["snapshot"]["layer"] == 4
    assert reply["snapshot"]["z"] == 0.8 and reply["snapshot"]["age_s"] == 0.0
    assert reply["storage"]["storage_class"] in ("emmc", "sd", "ssd", "nand", "unknown")


def test_status_says_when_a_snapshot_has_no_job_record(plr, resume):
    assert run(plr.handle_status(Req()))["resume_unaccounted"] is False
    plr.job = None
    reply = run(plr.handle_status(Req()))
    assert reply["snapshot"] is None and reply["resume_unaccounted"] is True


def _job_completed(plr, helix, data):
    helix.history.jobs.clear()
    helix.history.add_job("0000B2", status="completed")


def _file_edited(plr, helix, data):
    (helix.gc_path / "sub" / "part.gcode").write_bytes(data + b"G1 X1\n")


def _snapshot_of_another_job(plr, helix, data):
    edit_snapshot(plr, job_id="0000ZZ")


def _no_room_to_lift(plr, helix, data):
    plr.axis_max = [220.0, 220.0, 2.5]


@pytest.mark.parametrize("arrange, blocked", [
    (_job_completed, "not_interrupted"),
    (_file_edited, "file_changed"),
    (_snapshot_of_another_job, "no_snapshot"),
    (_no_room_to_lift, "no_lift_room"),
])
def test_a_blocked_offer_refuses_the_plan_too(plr, helix, resume, arrange, blocked):
    arrange(plr, helix, resume)
    assert run(plr.handle_status(Req()))["offer"]["blocked_by"] == [blocked]
    if blocked != "no_lift_room":                   # the plan does not check lift room
        with pytest.raises(Exception, match="plr_no_plan: " + blocked):
            run(plr.handle_plan(Req()))


def test_plan_finds_the_measured_point(plr, resume):
    reply = run(plr.handle_plan(Req()))
    assert reply["method"] == "measured"
    layer4 = resume.index(b"SET_PRINT_STATS_INFO CURRENT_LAYER=4")
    # Re-trace by default: the executing line (E puts the nozzle on the one
    # ending at X=49), from its start.
    assert reply["resume_offset"] == resume.index(b"G1 X49 Y10", layer4)
    assert reply["filename"] == "sub/part.gcode" and reply["layer"] == 4
    assert reply["z_gcode"] == pytest.approx(0.8) and reply["z_physical"] == 0.8
    assert reply["requires"] == ["part_attached", "z_confirmed"]
    assert reply["warnings"] == [] and reply["bed"] == {"target": 60.0, "current": 55.0}
    assert "gcode_offset" in reply["restores"] and reply["plan_id"].startswith("0000B2-")
    plr.clock.t += 5.0
    assert run(plr.handle_plan(Req()))["plan_id"] == reply["plan_id"]   # same snapshot


@pytest.mark.parametrize("field, value, error", [
    ("active_extruder", "extruder1", "multi_material"),
    ("excluded", ["evil\nG28"], "unsafe_value"),
    ("live_pos", None, "no_live_position"),
], ids=["multi_material", "unsafe_name", "no_live_position"])
def test_a_snapshot_that_cannot_be_planned(plr, helix, resume, field, value, error):
    edit_snapshot(plr, **{field: value})
    before = len(sent(helix))
    with pytest.raises(Exception, match="plr_scan_failed: " + error):
        run(plr.handle_plan(Req()))
    assert sent(helix)[before:] == [] and plr._plan is None


@pytest.mark.parametrize("reported, warnings, extra", [
    ({"heater_bed": {"temperature": 30.0}, "bed_mesh": {"profiles": {}}},
     ["mesh_unavailable", "cold_bed"], ["accept_no_mesh", "accept_cold_bed"]),
    ({"bed_mesh": {"profiles": {"helix_plr": {}}}}, [], []),       # the include file has it
], ids=["lost_mesh_cold_bed", "include_file_mesh"])
def test_the_plan_warns_from_what_klipper_reports(plr, helix, resume, reported, warnings,
                                                  extra):
    plr.job["mesh"] = {"profile": "adaptive", "saved": False, "min": [0, 0], "max": [1, 1],
                       "points": [[0.0]]}

    async def query(objects):
        out = await plr.printer.query(objects)
        out.update({k: v for k, v in reported.items() if k in objects})
        return out

    helix.klippy_apis.query_objects.side_effect = query
    reply = run(plr.handle_plan(Req()))
    assert reply["warnings"] == warnings
    assert reply["requires"] == ["part_attached", "z_confirmed"] + extra
    assert ("bed_mesh" in reply["restores"]) is (not warnings)


def test_a_kept_plan_reports_the_bed_as_it_is_now(plr, helix, resume):
    """The plan asked again 90 minutes on, same snapshot: the bed has cooled
    since the first answer."""
    first = run(plr.handle_plan(Req()))
    assert first["bed"]["current"] == 55.0 and "cold_bed" not in first["warnings"]
    plr.clock.t += 90 * 60
    plr.printer.bed = 27.0
    again = run(plr.handle_plan(Req()))
    assert again["plan_id"] == first["plan_id"]
    assert again["bed"] == {"target": 60.0, "current": 27.0}
    assert again["warnings"] == ["cold_bed"] and again["requires"][-1] == "accept_cold_bed"
    plr.printer.bed = 58.0
    warm = run(plr.handle_plan(Req()))
    assert warm["bed"]["current"] == 58.0 and "accept_cold_bed" not in warm["requires"]
    plr.printer.bed = 27.0
    run(plr.handle_plan(Req()))
    run(plr.handle_prepare(Req(plan_id=again["plan_id"])))
    with pytest.raises(Exception, match="plr_missing_confirmation: accept_cold_bed"):
        commit(plr, again["plan_id"])


def full_resume(plr, plan_id, **commit):
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    params = {"plan_id": plan_id, "confirmations": {"part_attached": True, "z_confirmed": True},
              "z_reference": "trusted"}
    params.update(commit)
    return run(plr.handle_commit(Req(**params)))


def test_prepare_then_commit_starts_the_job(plr, helix, resume, monkeypatch):
    marks = []
    monkeypatch.setattr(helix, "mark_helix_initiated", lambda *a: marks.append(a))
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    assert run(plr.handle_prepare(Req(plan_id=plan_id))) == {"ok": True}
    seek, reset, *prepare = sent(helix)
    assert seek.startswith("M23 %s\nM26 S" % RESUME_LINK) and reset == "SDCARD_RESET_FILE"
    assert prepare[0] == "M140 S60"
    assert prepare[1] == "M104 S220"                        # in place, before anything moves
    assert prepare[2].startswith("SET_KINEMATIC_POSITION Z=0.8 SET_HOMED=Z\nG91\nG1 Z5 F300")
    assert prepare[3] == "M83\nG1 E-1 F2100\nM104 S150"       # lifted: standby
    assert prepare[4] == "G28 X Y"
    assert not any("M109" in s for s in prepare)
    reply = run(plr.handle_commit(Req(plan_id=plan_id, z_reference="trusted",
                                      confirmations={"part_attached": True, "z_confirmed": True})))
    assert reply == {"ok": True, "job_started": True}
    start = sent(helix)[-1]
    assert start.startswith("M23 %s\nM26 S" % RESUME_LINK) and start.endswith("\nM24")
    assert marks == [(RESUME_LINK, "plr_resume", "sub/part.gcode")]
    link = helix.gc_path / RESUME_LINK
    assert link.is_symlink() and link.resolve() == (helix.gc_path / "sub" / "part.gcode").resolve()
    steps = [p["step"] for e, p in plr.events if e == "helix_print:plr_progress"
             and p["state"] == "done"]
    assert steps == ["bed_wait", "nozzle_in_place", "lift", "nozzle_standby", "home_xy",
                     "bed_wait", "nozzle_in_place", "restore", "heat_nozzle", "purge",
                     "move_to_resume", "start"]
    commit = sent(helix)[2 + len(prepare):]
    assert commit[0] == "M140 S60"                          # the bed is re-asserted first


@pytest.mark.parametrize("name, command_name", [
    ("box.stl_id_0_copy_0", "box.stl_id_0_copy_0"), ("'my part'", '"my part"')])
def test_a_resume_inside_an_object_enters_it_again(plr, helix, name, command_name):
    data = power_cut_in_layer_4(plr, helix, straight_layers(name))
    reply = run(plr.handle_plan(Req()))
    layer4 = data.index(b"SET_PRINT_STATS_INFO CURRENT_LAYER=4")
    assert reply["resume_offset"] == data.index(b"G1 X49 Y10", layer4)
    full_resume(plr, reply["plan_id"])
    start = sent(helix)[-1].split("\n")
    assert start[0].startswith("M23 ") and start[1].startswith("M26 S")
    assert start[-2:] == ["EXCLUDE_OBJECT_START NAME=%s" % command_name, "M24"]


def edit_snapshot(plr, **changes):
    record = plr.store.load()
    record.update(changes)
    plr.store.write(fit_record(record)[0])


def peg_in_layer4(data):
    """The first move that prints after layer 4's box block: peg's first."""
    return data.index(b"G1 X121 Y30", data.index(b"SET_PRINT_STATS_INFO CURRENT_LAYER=4"))


@pytest.mark.parametrize("name, excluded", [
    ("box.stl_id_0_copy_0", "BOX.STL_ID_0_COPY_0"), ('"my part"', "MY PART")])
def test_an_excluded_object_open_at_the_resume_point_is_skipped(plr, helix, name, excluded):
    """The resume starts past the excluded block, at the next object's first
    printed move, and lands where that move starts, never on the box."""
    data = power_cut_in_layer_4(plr, helix, straight_layers(name))
    edit_snapshot(plr, excluded=[excluded])
    reply = run(plr.handle_plan(Req()))
    assert reply["resume_offset"] == peg_in_layer4(data)
    assert reply["retrace_estimate_mm"] == 0.0
    full_resume(plr, reply["plan_id"])
    start = sent(helix)[-1].split("\n")
    assert any(line.startswith("EXCLUDE_OBJECT NAME=") and excluded in line for line in start)
    assert start[-2:] == ["EXCLUDE_OBJECT_START NAME=peg", "M24"]
    assert any("G1 X120 Y30 F6000" in c for c in sent(helix))
    assert not any("G1 X100 Y10 F6000" in c for c in sent(helix))


def test_the_plan_layer_is_the_files_count_at_the_resume_line():
    state = helix_gcode_reader.ModalState()
    assert helix_plr._resume_layer(state, 4) == 4
    state.layer, state.layer_source = 5, "print_stats"
    assert helix_plr._resume_layer(state, 4) == 5
    state.layer_source = "count"              # not a number print_stats ever showed
    assert helix_plr._resume_layer(state, 4) == 4


def test_commit_refuses_missing_confirmations_and_the_wrong_z(plr, resume):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    with pytest.raises(Exception, match="plr_missing_confirmation: z_confirmed"):
        run(plr.handle_commit(Req(plan_id=plan_id, confirmations={"part_attached": True},
                                  z_reference="trusted")))
    with pytest.raises(Exception, match="plr_missing_confirmation"):
        run(plr.handle_commit(Req(plan_id=plan_id, z_reference="part_top",
                                  confirmations={"part_attached": True, "z_confirmed": True})))


def test_commit_before_prepare_is_refused(plr, resume):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    with pytest.raises(Exception, match="plr_busy"):
        run(plr.handle_commit(Req(plan_id=plan_id, z_reference="trusted",
                                  confirmations={"part_attached": True, "z_confirmed": True})))


def test_a_stale_plan_is_refused(plr, resume):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    with pytest.raises(Exception, match="plr_stale_plan"):
        run(plr.handle_prepare(Req(plan_id="other")))
    plr.store.write(fit_record(plr.store.load())[0])          # a newer snapshot
    with pytest.raises(Exception, match="plr_stale_plan"):
        run(plr.handle_prepare(Req(plan_id=plan_id)))


@pytest.mark.parametrize("step, state, idle, busy", [
    ("prepare", "printing", [], "plr_busy"),
    # Another client's restore holds Klipper's G-code queue: nothing of the
    # resume may move the machine beside it.
    ("prepare", "standby", ["Printing"] * 100, "plr_busy: the printer is busy running G-code"),
    ("commit", "standby", ["Printing"] * 100, "plr_busy: the printer is busy running G-code"),
    # A jog finishing as the button is tapped is no reason to refuse.
    ("prepare", "standby", ["Printing", "Printing"], None),
], ids=["printing", "prepare_beside_gcode", "commit_beside_gcode", "short_command"])
def test_a_busy_printer_is_left_alone(plr, helix, resume, step, state, idle, busy):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    if step == "commit":
        run(plr.handle_prepare(Req(plan_id=plan_id)))
    before = len(sent(helix))
    plr.printer.state, plr.printer.idle = state, list(idle)
    call = (lambda: commit(plr, plan_id)) if step == "commit" else (
        lambda: run(plr.handle_prepare(Req(plan_id=plan_id))))
    if busy is None:
        assert call()["ok"]
        return
    with pytest.raises(Exception, match=busy):
        call()
    assert sent(helix)[before:] == []
    assert plr._sequence == ("prepared" if step == "commit" else None)


def test_nothing_is_offered_or_run_where_the_firmware_prompts_its_own(plr, helix, resume):
    # An older app that never learnt the firmware row still asks.
    assert run(plr.status_reply())["offer"]["available"] is True
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    for step in (lambda: run(plr.handle_prepare(Req(plan_id=plan_id))),
                 lambda: commit(plr, plan_id)):
        plr.firmware_prompt = True
        offer = run(plr.status_reply())["offer"]
        assert offer["available"] is False and "firmware_recovery" in offer["blocked_by"]
        before = len(sent(helix))
        with pytest.raises(Exception, match="firmware_recovery"):
            step()
        assert sent(helix)[before:] == []
        plr.firmware_prompt = False
        step()


def ready_again(plr, helix, configfile_fails=False, during_read=None):
    """A Klippy ready over the resume fixture's printer. `configfile_fails`
    makes the configfile query raise; `during_read` runs while it is in flight."""
    apis = helix.klippy_apis
    printer = plr.printer
    apis.get_object_list.return_value = ["print_stats", "virtual_sdcard", "toolhead"]
    apis.subscribe_objects.return_value = {}

    async def query(objects):
        if "configfile" in objects:
            if during_read is not None:
                await during_read()
            if configfile_fails:
                raise RuntimeError("configfile query timed out")
        return await printer.query(objects)

    apis.query_objects.side_effect = query
    run(plr.on_klippy_ready())
    apis.query_objects.side_effect = printer.query


def test_an_unread_configfile_blocks_the_resume_until_a_read_succeeds(plr, helix, resume):
    # The first ready after a power-loss boot, with the configfile query
    # failing: whether the firmware runs its own recovery is unknown.
    plr.firmware_prompt = None
    ready_again(plr, helix, configfile_fails=True)
    offer = run(plr.status_reply())["offer"]
    assert offer["available"] is False
    assert "klipper_config_unread" in offer["blocked_by"]
    with pytest.raises(Exception, match="plr_no_plan"):
        run(plr.handle_plan(Req()))
    before = len(sent(helix))
    with pytest.raises(Exception, match="klipper_config_unread"):
        run(plr._check_ready(gcode_idle=True))
    assert sent(helix)[before:] == []

    ready_again(plr, helix)
    assert run(plr.status_reply())["offer"]["available"] is True


def test_a_failed_read_keeps_what_the_last_read_found(plr, helix, resume):
    plr.firmware_prompt = True
    ready_again(plr, helix, configfile_fails=True)
    assert plr.firmware_prompt is True
    assert "firmware_recovery" in run(plr.status_reply())["offer"]["blocked_by"]


def test_klipper_is_not_ready_for_a_resume_until_the_configfile_is_read(plr, helix, resume):
    plr.firmware_prompt = None
    plr.klippy_ready = False
    refused = []

    async def resume_meanwhile():
        try:
            await plr._check_ready(gcode_idle=True)
        except Exception as e:
            refused.append(str(e))

    ready_again(plr, helix, during_read=resume_meanwhile)
    assert len(refused) == 1


def test_a_failed_start_unmarks_and_turns_heaters_off(plr, helix, resume, monkeypatch):
    unmarked = []
    monkeypatch.setattr(helix, "unmark_helix_initiated", lambda name: unmarked.append(name))
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))

    plr.printer.fail("M23", "SD busy")
    with pytest.raises(Exception, match="plr_klippy_error: SD busy"):
        run(plr.handle_commit(Req(plan_id=plan_id, z_reference="trusted",
                                  confirmations={"part_attached": True, "z_confirmed": True})))
    assert unmarked == [RESUME_LINK]
    assert not (helix.gc_path / RESUME_LINK).exists()
    assert sent(helix)[-1] == HEATERS_OFF


@pytest.mark.parametrize("where, error", [
    ("homing", "plr_klippy_error: Endstop"),
    ("seek", "plr_klippy_error: seek_ignored"),
    ("bed_heat", "plr_klippy_error: bed_wait timed out"),
    ("nozzle_heat_in_commit", "nozzle_in_place timed out"),
])
def test_a_failing_step_fails_safe(plr, helix, resume, where, error):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    if where == "nozzle_heat_in_commit":
        run(plr.handle_prepare(Req(plan_id=plan_id)))
        plr.printer.heats, plr.printer.bed = False, 60.0
        plr.printer.nozzle = 25.0                       # cooled while the screen asked
    elif where == "bed_heat":
        plr.printer.heats = False
    elif where == "seek":
        plr.printer.seeks = False
    else:
        plr.printer.fail("G28", "Endstop x still triggered")
    with pytest.raises(Exception, match=error):
        if where == "nozzle_heat_in_commit":
            commit(plr, plan_id)
        else:
            run(plr.handle_prepare(Req(plan_id=plan_id)))
    # An ignored M26 is found before anything heats.
    assert sent(helix)[-1] == ("SDCARD_RESET_FILE" if where == "seek" else HEATERS_OFF)
    assert plr.store.load() is not None


def test_abort_turns_heaters_off_and_keeps_the_snapshot(plr, helix, resume):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    assert run(plr.handle_abort(Req(plan_id=plan_id))) == {"ok": True}
    assert sent(helix)[-1] == HEATERS_OFF
    assert plr.store.load() is not None
    with pytest.raises(Exception, match="plr_no_plan"):
        run(plr.handle_commit(Req(plan_id=plan_id, z_reference="trusted",
                                  confirmations={"part_attached": True, "z_confirmed": True})))


def test_discard_deletes_the_snapshot(plr, helix, resume):
    run(plr.handle_plan(Req()))
    assert run(plr.handle_discard(Req())) == {"ok": True}
    assert plr.store.load() is None
    assert run(plr.handle_status(Req()))["snapshot"] is None
    with pytest.raises(Exception, match="plr_no_plan"):
        run(plr.handle_prepare(Req(plan_id="x")))


@pytest.fixture
def slow_plan(plr, monkeypatch):
    """A plan scan that outlasts the synchronous wait; returns (gate, submits)."""
    gate = threading.Event()
    submits = []
    pool = ThreadPoolExecutor(1)

    class SlowExecutor:
        def submit(self, fn, *args):
            submits.append(fn)
            return pool.submit(lambda: (gate.wait(5), fn(*args))[1])

        def shutdown(self, wait=True):
            pool.shutdown(wait)

    plr._plan_executor = SlowExecutor()
    monkeypatch.setattr(helix_plr, "PLAN_SYNC_WAIT_S", 0.05)
    return gate, submits


async def plan_announced(plr):
    for _ in range(100):
        if any(e == "helix_print:plr_plan_ready" for e, _ in plr.events):
            return
        await asyncio.sleep(0.02)


def test_a_long_scan_replies_pending_and_announces_the_plan(plr, resume, slow_plan):
    gate, _ = slow_plan

    async def scenario():
        first = await plr.handle_plan(Req())
        plr.clock.t += 1.0
        again = await plr.handle_plan(Req())
        gate.set()
        await plan_announced(plr)
        return first, again, await plr.handle_plan(Req())

    first, again, ready = run(scenario())
    assert first["pending"] is True and again == first
    assert ("helix_print:plr_plan_ready", {"plan_id": first["plan_id"]}) in plr.events
    assert ready["plan_id"] == first["plan_id"] and ready["method"] == "measured"


def test_a_root_level_file_starts_without_a_link(plr, helix, resume, monkeypatch):
    (helix.gc_path / "part.gcode").write_bytes(resume)
    added(plr, job_id="0000C3", filename="part.gcode")
    helix.history.add_job("0000C3", filename="part.gcode", status="interrupted")
    layer4 = resume.index(b"SET_PRINT_STATS_INFO CURRENT_LAYER=4")
    rec = build_record(printing_status(resume.index(b"G1 X70 Y10", layer4), layer=4), 1000.0)
    rec.update({"toolhead_pos": [69.0, 10.0, 0.8, 1000.0],
                "live_pos": [49.5, 10.0, 0.8, 1000.0 - 20 * 0.05 - 0.025],
                "gcode_offset": [0, 0, 0, 0], "extrude_factor": 1.0, "objects": [],
                "excluded": [], "macro_vars": {}})
    plr.store.write(fit_record(rec)[0])
    marks = []
    monkeypatch.setattr(helix, "mark_helix_initiated", lambda *a: marks.append(a))
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    full_resume(plr, plan_id)
    assert sent(helix)[-1].startswith("M23 part.gcode\n")
    assert marks == [("part.gcode", "plr_resume", None)]
    assert not (helix.gc_path / RESUME_LINK).exists()


def test_the_resumed_job_keeps_its_name_and_mesh_and_drops_the_link(plr, helix, resume,
                                                                    tmp_path):
    cfg = tmp_path / "printer_data" / "config" / "helix-plr" / "mesh.cfg"
    cfg.parent.mkdir(parents=True, exist_ok=True)
    cfg.write_text("[bed_mesh helix_plr]\n")
    patched = []

    async def patch(info, state):
        patched.append((info.job_id, info.original_filename, state))

    helix._patch_history_entry = patch
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    full_resume(plr, plan_id)
    added(plr, job_id="0000D4", filename=RESUME_LINK)
    assert cfg.exists() and plr.job["history_name"] == "sub/part.gcode"
    finished(plr, "completed", job_id="0000D4")
    assert patched == [("0000D4", "sub/part.gcode", "completed")]
    assert not (helix.gc_path / RESUME_LINK).exists()
    cfg.write_text("[bed_mesh helix_plr]\n")
    added(plr, job_id="0000F7", filename=RESUME_LINK)        # a later print, not a resume
    assert not cfg.exists()


def test_the_plr_endpoints_are_registered(helix):
    paths = helix.server.endpoints
    for name in ("status", "plan", "prepare", "commit", "abort", "discard"):
        assert "/server/helix/plr/" + name in paths


# --------------------------------------------------------------------------
# QIDI print_state backend through the core
# --------------------------------------------------------------------------

from unittest.mock import AsyncMock  # noqa: E402

import helix_plr_qidi  # noqa: E402


class ConfigTable:
    """QIDI's config-table methods on its Moonraker database."""

    def __init__(self, db):
        self.rows = {}
        db.update_value_from_config = self.update
        db.delete_value_from_config = self.delete
        db.get_value_from_config = self.get

    async def update(self, section, key, value):
        assert section == "print_state"
        self.rows[key] = value

    async def delete(self, section, key):
        if key is None:
            self.rows = {}

    async def get(self, section, key):
        value = self.rows.get(key)

        class Cursor:
            async def fetchone(self_inner):
                return {"value": value} if value is not None else None

        return Cursor()


@pytest.fixture
def qidi_printer(plr, helix, tmp_path):
    run(helix.database.insert_item("helix-screen", "plr_profile",
                                   {"tier": 2, "backend": "qidi_print_state",
                                    "z_holds_unpowered": True}))
    table = ConfigTable(helix.database)
    apis = helix.klippy_apis
    apis.power_off_print = AsyncMock(return_value="ok")
    apis._send_klippy_request = AsyncMock(
        return_value={"SDCARD_POWER_OFF_CONTINUES_PINT_FILE": "resume"})
    apis.get_object_list.return_value = ["print_stats", "virtual_sdcard", "gcode_move",
                                         "toolhead", "extruder", "heater_bed"]
    apis.subscribe_objects.return_value = {
        "gcode_move": {"speed_factor_2": 1.5 / 60.0, "speed_2": 2.0, "base_position": [0, 0, 0, 0]},
        "virtual_sdcard": {"plate_index": 1}}
    run(plr.on_klippy_ready())
    cache = tmp_path / ".cache"
    cache.mkdir()
    plr.qidi._cache_dir = str(cache)
    plr.qidi._clock = plr.clock
    return table, cache


def test_qidi_is_selected_only_with_both_checks(plr, helix, qidi_printer):
    assert isinstance(plr.qidi, helix_plr_qidi.QidiPrintStateAdapter)
    del helix.klippy_apis.power_off_print
    run(plr._detect_qidi(helix.klippy_apis))
    assert plr.qidi is None


def test_qidi_on_mainline_klipper_is_not_selected(plr, helix):
    helix.klippy_apis.power_off_print = AsyncMock()
    ConfigTable(helix.database)
    helix.klippy_apis._send_klippy_request = AsyncMock(return_value={"G28": "home"})
    run(plr._detect_qidi(helix.klippy_apis))
    assert plr.qidi is None


def test_qidi_loop_writes_print_state_rows(plr, qidi_printer):
    table, cache = qidi_printer
    added(plr, job_id="0000E5")
    tick(plr, 0.5, **printing_status(100))
    assert table.rows == {}                      # QIDI deletes the section at start; wait
    tick(plr, 3.0, **printing_status(200))
    assert table.rows["file_position"] == "200"
    assert table.rows["speed_factor"].startswith("0.025")       # QIDI's own speed_factor_2


@pytest.fixture
def qidi_resume(plr, helix, resume, qidi_printer):
    table, cache = qidi_printer
    (cache / "part.gcode").write_bytes(resume)
    table.rows["file_position"] = "1"
    return table, cache


@pytest.fixture
def qidi_resume_in_object(plr, helix, resume_in_object, qidi_printer):
    table, cache = qidi_printer
    (cache / "part.gcode").write_bytes(resume_in_object)
    table.rows["file_position"] = "1"
    return table, cache


def test_qidi_resumes_after_an_excluded_object_open_at_the_cut(plr, helix, qidi_resume_in_object):
    _, cache = qidi_resume_in_object
    edit_snapshot(plr, excluded=["BOX.STL_ID_0_COPY_0"])
    reply = run(plr.handle_plan(Req()))
    assert reply["resume_offset"] == peg_in_layer4((cache / "part.gcode").read_bytes())


def test_qidi_status_and_offer(plr, helix, qidi_resume):
    table, _ = qidi_resume
    reply = run(plr.handle_status(Req()))
    assert (reply["backend"], reply["tier"]) == ("qidi_print_state", 2)
    assert reply["offer"] == {"available": True, "blocked_by": []}
    table.rows.clear()
    assert run(plr.handle_status(Req()))["offer"]["blocked_by"] == ["no_snapshot"]


class ReadyKlippy:
    """Moonraker's klippy_connection once Klippy reports ready."""

    def is_ready(self):
        return True


def reconnect_with_a_slow_qidi_check(plr, helix):
    """Klippy restarts; on the new connection gcode/help takes a while."""
    plr.on_klippy_gone()
    helix.server.components["klippy_connection"] = ReadyKlippy()

    async def slow_help(*args):
        for _ in range(20):
            await asyncio.sleep(0)
        return {"SDCARD_POWER_OFF_CONTINUES_PINT_FILE": "resume"}

    helix.klippy_apis._send_klippy_request = slow_help

    async def yielding_sleep(seconds):
        plr.clock.t += seconds
        await asyncio.sleep(0)

    plr._sleep = yielding_sleep


# fresh: a new Moonraker, no backend detected for any connection yet.
# help_s: how long each step of the gcode/help check takes. startup_turns: how
# long Klippy is still starting when status is asked.
@pytest.mark.parametrize("fresh, help_s, startup_turns", [
    (False, 0.0, 0), (True, 1.0, 0), (True, 0.0, 40),
], ids=["at_klippy_ready", "check_slower_than_15s", "while_klippy_starts"])
def test_status_waits_for_the_qidi_check(plr, helix, qidi_resume, fresh, help_s,
                                         startup_turns):
    (restart_moonraker if fresh else reconnect_with_a_slow_qidi_check)(plr, helix)
    if startup_turns:
        helix.server.components["klippy_connection"] = StartingKlippy()
    if help_s:
        async def slower_help(*args):
            for _ in range(20):
                plr.clock.t += help_s
                await asyncio.sleep(0)
            return {"SDCARD_POWER_OFF_CONTINUES_PINT_FILE": "resume"}

        helix.klippy_apis._send_klippy_request = slower_help
    started = plr.clock.t

    async def scenario():
        status = asyncio.ensure_future(plr.handle_status(Req()))
        for _ in range(max(1, startup_turns)):
            await asyncio.sleep(0)
        helix.server.components["klippy_connection"] = ReadyKlippy()
        await plr.on_klippy_ready()
        return await status

    reply = run(scenario())
    assert (reply["backend"], reply["tier"]) == ("qidi_print_state", 2)
    assert reply["offer"] == {"available": True, "blocked_by": []}
    assert plr.clock.t - started >= 20 * help_s


def test_the_wait_for_klippy_ready_is_bounded(plr, helix, qidi_resume):
    reconnect_with_a_slow_qidi_check(plr, helix)
    started = plr.clock.t
    reply = run(plr.handle_status(Req()))           # on_klippy_ready never runs
    assert "klippy_not_ready" in reply["offer"]["blocked_by"]
    assert plr.clock.t - started == pytest.approx(helix_plr.READY_WAIT_S, abs=1.0)


class StartingKlippy:
    """Moonraker's klippy_connection while Klippy is still starting up."""

    class state:
        name = "STARTUP"

    def is_ready(self):
        return False


def restart_moonraker(plr, helix):
    """A fresh Moonraker: no backend detected yet for any connection."""
    reconnect_with_a_slow_qidi_check(plr, helix)
    plr.qidi = None


def test_a_failed_backend_detection_answers_at_once(plr, helix, qidi_resume, monkeypatch):
    restart_moonraker(plr, helix)

    def broken(*args):
        raise RuntimeError("no gcode_move")

    monkeypatch.setattr(helix_plr_qidi, "qidi_print_state_present", broken)
    helix.klippy_apis._send_klippy_request = AsyncMock(return_value={})
    plr.events.clear()
    started = plr.clock.t

    async def scenario():
        status = asyncio.ensure_future(plr.handle_status(Req()))
        await asyncio.sleep(0)
        await plr.on_klippy_ready()
        return await status

    reply = run(scenario())
    assert reply["backend"] == "none"
    assert plr.clock.t - started < 1.0
    announced = [p for e, p in plr.events if e == "helix_print:plr_status"]
    assert len(announced) == 1 and announced[0]["backend"] == "none"


def test_klippy_ready_announces_the_status_it_decided(plr, helix, qidi_resume):
    reconnect_with_a_slow_qidi_check(plr, helix)
    plr.events.clear()
    run(plr.on_klippy_ready())
    announced = [p for e, p in plr.events if e == "helix_print:plr_status"]
    assert len(announced) == 1
    assert announced[0]["backend"] == "qidi_print_state"
    assert announced[0]["offer"] == {"available": True, "blocked_by": []}
    assert announced[0] == run(plr.handle_status(Req()))


def test_qidi_plan_prepare_commit(plr, helix, qidi_resume, monkeypatch):
    table, cache = qidi_resume
    marks = []
    plr.qidi._mark = lambda *a: marks.append(a)
    reply = run(plr.handle_plan(Req()))
    assert reply["tier"] == 2 and reply["method"] == "measured"
    assert "mesh_unavailable" not in reply["warnings"] and "no_purge_location" not in reply["warnings"]
    assert plr._plan.purge_xy is None and plr._plan.mesh_loadable is None   # QIDI's sequence purges
    run(plr.handle_prepare(Req(plan_id=reply["plan_id"])))
    # The heat wait, then standby in place: no lift, QIDI lands on its own Z.
    assert sent(helix) == ["M140 S60", "M104 S220", "M83\nG1 E-1 F2100\nM104 S150"]
    done = run(plr.handle_commit(Req(plan_id=reply["plan_id"], z_reference="trusted",
                                     confirmations={"part_attached": True, "z_confirmed": True})))
    assert done == {"ok": True, "job_started": True}
    assert helix.klippy_apis.power_off_print.await_count == 1
    assert table.rows["file_position"] == str(reply["resume_offset"] + 4096)
    assert marks == [(str(cache / "part.gcode"), "plr_resume")]
    assert sent(helix)[-2:] == ["M140 S60", "M104 S220"]  # waited again inside commit
    assert not any(s.startswith("M23") for s in sent(helix))


def test_qidi_commit_failure_is_a_klippy_error_with_heaters_off(plr, helix, qidi_resume):
    helix.klippy_apis.power_off_print.side_effect = RuntimeError("no file")
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    with pytest.raises(Exception, match="plr_klippy_error: no file"):
        run(plr.handle_commit(Req(plan_id=plan_id, z_reference="trusted",
                                  confirmations={"part_attached": True, "z_confirmed": True})))
    assert sent(helix)[-1] == HEATERS_OFF


def test_qidi_abort_keeps_the_rows_and_turns_heaters_off(plr, helix, qidi_resume):
    table, _ = qidi_resume
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_abort(Req(plan_id=plan_id)))
    assert table.rows == {"file_position": "1"}
    assert sent(helix)[-1] == HEATERS_OFF


def test_qidi_discard_deletes_rows_and_snapshot(plr, helix, qidi_resume):
    table, _ = qidi_resume
    run(plr.handle_discard(Req()))
    assert table.rows == {} and plr.store.load() is None


def test_scan_follows_the_file_klipper_reads(plr, helix, resume):
    """A firmware that prints from a copy (QIDI's .cache, a .3mf's plate file)
    counts file_position in that copy; the scan and index key on it."""
    copy = helix.gc_path.parent / "copy.gcode"
    copy.write_bytes(b";plate header\n" * 10 + resume)
    record = plr.store.load()
    s = printing_status(100, layer=4)
    s["virtual_sdcard"]["file_path"] = str(copy)
    tick(plr, 0.1, **s)
    assert plr.job["print_path"] == str(copy)
    assert plr.job["print_identity"]["file_size"] == copy.stat().st_size
    path, index, ident = plr.print_target()
    assert path == copy.resolve() and ".helix_index/.external/copy.gcode" in index
    shift = len(b";plate header\n" * 10)
    record["file_position"] += shift
    plr.store.write(fit_record(record)[0])
    # The generic start would select the job's file, not the copy the offset is in.
    with pytest.raises(Exception, match="plr_scan_failed: printed_copy"):
        run(plr.handle_plan(Req()))
    scan, point = plr._plan_submit(
        helix_plr._scan_and_locate, path, record["file_position"], index, ident, record,
        0.5).result()
    layer4 = resume.index(b"SET_PRINT_STATS_INFO CURRENT_LAYER=4")
    assert point.offset == resume.index(b"G1 X55 Y10", layer4) + shift


def printed_archive(directory, plates):
    """A .gcode.3mf holding Metadata/plate_<N>.gcode for each (N, bytes)."""
    import zipfile
    archive = directory / "part.gcode.3mf"
    with zipfile.ZipFile(str(archive), "w", zipfile.ZIP_DEFLATED) as zf:
        zf.writestr("3D/3dmodel.model", "<model/>")
        for number, data in plates:
            zf.writestr("Metadata/plate_%d.gcode" % number, data)
    return archive


@pytest.mark.parametrize("plate_index, plates", [
    (2, [(1, b"other"), (2, None)]),
    # A web client asks for plate 1 of a file sliced for plate 3 alone.
    (1, [(3, None)]),
])
def test_scan_reads_the_plate_of_a_printed_3mf(plr, helix, resume, plate_index, plates):
    """QIDI prints a .3mf as it is: file_path names the archive and
    file_position counts bytes of the plate inside it (#2322)."""
    record = plr.store.load()
    archive = printed_archive(helix.gc_path.parent,
                              [(n, resume if d is None else d) for n, d in plates])
    s = printing_status(100, layer=4)
    s["virtual_sdcard"]["file_path"] = str(archive)
    s["virtual_sdcard"]["plate_index"] = plate_index
    tick(plr, 0.1, **s)
    path, index, ident = plr.print_target()
    assert ".helix_index/.external/part.gcode.3mf" in index
    assert ident["file_size"] == archive.stat().st_size
    scan, point = plr._plan_submit(
        helix_plr._scan_and_locate, path, record["file_position"], index, ident, record,
        0.5, plr.print_archive()).result()
    layer4 = resume.index(b"SET_PRINT_STATS_INFO CURRENT_LAYER=4")
    assert point is not None and point.offset == resume.index(b"G1 X55 Y10", layer4)
    assert path.read_bytes() == resume
    assert str(path) in plr.protected_paths()


def test_a_plate_replaced_without_its_record_is_extracted_again(helix, monkeypatch, tmp_path):
    """Power lost after archive B's plate replaced A's but before B's record
    was written: the next call for A must not trust what dest holds."""
    first = tmp_path / "a"
    second = tmp_path / "b"
    first.mkdir()
    second.mkdir()
    archive_a = printed_archive(first, [(1, b"plate A\n")])
    archive_b = printed_archive(second, [(1, b"plate B\n")])
    dest = tmp_path / "scratch" / "printing.gcode"
    helix_plr.ensure_plate(archive_a, 1, dest)
    real_replace = os.replace

    def cut_before_record(src, dst):
        if str(dst).endswith(helix_plr.PLATE_SCRATCH_SOURCE_SUFFIX):
            raise OSError("power lost")
        real_replace(src, dst)

    monkeypatch.setattr(helix_plr.os, "replace", cut_before_record)
    with pytest.raises(OSError):
        helix_plr.ensure_plate(archive_b, 1, dest)
    monkeypatch.setattr(helix_plr.os, "replace", real_replace)
    helix_plr.ensure_plate(archive_a, 1, dest)
    assert dest.read_bytes() == b"plate A\n"


def test_a_truncated_plate_under_a_complete_record_is_extracted_again(tmp_path):
    """A power cut can leave the record written and the plate short of its
    data: the size the record carries catches it."""
    archive = printed_archive(tmp_path, [(1, b"G1 X1\n" * 100)])
    dest = tmp_path / "scratch" / "printing.gcode"
    helix_plr.ensure_plate(archive, 1, dest)
    dest.write_bytes(b"G1 X1\n" * 3)
    helix_plr.ensure_plate(archive, 1, dest)
    assert dest.read_bytes() == b"G1 X1\n" * 100


def test_a_failed_extraction_leaves_no_previous_plate_behind(tmp_path):
    first = tmp_path / "a"
    second = tmp_path / "b"
    first.mkdir()
    second.mkdir()
    dest = tmp_path / "scratch" / "printing.gcode"
    helix_plr.ensure_plate(printed_archive(first, [(1, b"plate A\n")]), 1, dest)
    # Plate 3 of an archive with plates 1 and 2: nothing to extract.
    with pytest.raises(helix_plr.PlateUnavailable):
        helix_plr.ensure_plate(printed_archive(second, [(1, b"x"), (2, b"y")]), 3, dest)
    assert not dest.exists()


def test_a_stopped_follower_abandons_its_plate_extraction(plr, helix, monkeypatch, tmp_path):
    """Stopping the follower (a cancel, the next job) interrupts a long copy:
    _stop_follower flags it, and the copy gives up at its next chunk."""
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    monkeypatch.setattr(helix_plr.helix_3mf, "CHUNK_SIZE", 64)
    archive = printed_archive(helix.gc_path.parent, [(1, layered_gcode())])
    added(plr)
    plr._follow_executor = SyncExecutor()
    tick(plr, **printing_from(archive, 2000))
    follower = plr.follower
    run(plr._stop_follower(None))
    assert follower.stopping

    dest = tmp_path / "scratch" / "printing.gcode"
    stopped = helix_plr.LayerFollower(dest, str(tmp_path / "idx"), {},
                                      archive=(archive.resolve(), 1))
    chunks = []
    real_extract = helix_plr.helix_3mf.extract_plate

    def stop_mid_copy(zf, plate, out, throttle=None):
        def pace(copied):
            chunks.append(copied)
            stopped.stopping = True
            throttle(copied)
        return real_extract(zf, plate, out, pace)

    monkeypatch.setattr(helix_plr.helix_3mf, "extract_plate", stop_mid_copy)
    with pytest.raises(helix_plr.FollowerStopped):
        stopped.step(6000)
    assert len(chunks) == 1 and not dest.exists()


def test_the_follower_and_the_plan_never_extract_the_plate_at_once(monkeypatch, tmp_path):
    archive = printed_archive(tmp_path, [(1, b"plate\n")])
    dest = tmp_path / "scratch" / "printing.gcode"
    lock = threading.Lock()
    both_in = threading.Event()
    active = [0]
    most = [0]
    real_extract = helix_plr.helix_3mf.extract_plate

    def slow_extract(zf, plate, tmp, *rest):
        with lock:
            active[0] += 1
            most[0] = max(most[0], active[0])
            if active[0] == 2:
                both_in.set()
        both_in.wait(0.2)
        try:
            return real_extract(zf, plate, tmp, *rest)
        finally:
            with lock:
                active[0] -= 1

    monkeypatch.setattr(helix_plr.helix_3mf, "extract_plate", slow_extract)
    # Two requests for different plates, so neither finds the other's result.
    threads = [threading.Thread(target=helix_plr.ensure_plate, args=(archive, n, dest))
               for n in (1, None)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert most[0] == 1
    assert dest.read_bytes() == b"plate\n"


def test_a_plate_the_disk_has_no_room_for_is_not_extracted(monkeypatch, tmp_path):
    import collections
    archive = printed_archive(tmp_path, [(1, b"G1 X1\n" * 1000)])
    dest = tmp_path / "scratch" / "printing.gcode"
    usage = collections.namedtuple("usage", "total used free")
    monkeypatch.setattr(helix_plr.shutil, "disk_usage", lambda p: usage(10**9, 10**9, 4096))
    with pytest.raises(helix_plr.PlateUnavailable):
        helix_plr.ensure_plate(archive, 1, dest)
    assert not dest.exists() and not dest.with_name(dest.name + ".tmp").exists()


def test_follower_stops_trying_a_plate_it_cannot_extract(plr, helix, monkeypatch):
    """Plate 3 asked of an archive with plates 1 and 2: retrying every
    follow interval for the rest of the print cannot help."""
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    archive = printed_archive(helix.gc_path.parent, [(1, b"a"), (2, b"b")])
    calls = []
    real = helix_plr.ensure_plate
    monkeypatch.setattr(helix_plr, "ensure_plate",
                        lambda *a, **k: (calls.append(a), real(*a, **k)))
    plr._follow_executor = SyncExecutor()
    added(plr)
    for i in range(1, 6):
        s = printing_from(archive, 2000 * i)
        s["virtual_sdcard"]["plate_index"] = 3
        tick(plr, helix_plr.FOLLOW_INTERVAL_S + 1, **s)
    assert len(calls) == 1 and plr.follower is None


@pytest.mark.parametrize("status", ["completed", "cancelled"])
def test_a_finished_3mf_job_removes_its_scratch_plate(plr, helix, monkeypatch, status):
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    archive = printed_archive(helix.gc_path.parent, [(1, layered_gcode())])
    plr._follow_executor = SyncExecutor()
    added(plr)
    tick(plr, **printing_from(archive, 2000))
    tick(plr, 0.1, **printing_from(archive, 6000, layer=3))
    scratch = helix_plr.plate_scratch_path(helix.gc_path)
    assert scratch.exists()
    finished(plr, status)
    assert not scratch.exists()
    assert not Path(str(scratch) + helix_plr.PLATE_SCRATCH_SOURCE_SUFFIX).exists()


def test_follower_indexes_the_plate_of_a_printed_3mf(plr, helix, monkeypatch):
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    data = layered_gcode()
    archive = printed_archive(helix.gc_path.parent, [(1, data)])
    plr._follow_executor = SyncExecutor()
    added(plr)
    s = printing_from(archive, 2000)
    s["virtual_sdcard"]["plate_index"] = 1
    tick(plr, **s)
    s = printing_from(archive, 6000, layer=3)
    s["virtual_sdcard"]["plate_index"] = 1
    tick(plr, 0.1, **s)
    assert plr.follower.path.read_bytes() == data
    # The layer the plate's own bytes reach at that position, not the zip's.
    plain = helix.gc_path.parent / "plain.gcode"
    plain.write_bytes(data)
    expected = helix_plr.LayerFollower(plain, str(helix.gc_path.parent / "plain.idx"),
                                       helix_plr.file_identity(plain))
    expected.step(6000)
    assert plr.follower.state is not None and expected.state.layer > 1
    assert plr.follower.state.layer == expected.state.layer


# --------------------------------------------------------------------------
# Sequence safety: single flight, abort, a machine that changed since prepare
# --------------------------------------------------------------------------

COMMIT_OK = {"part_attached": True, "z_confirmed": True}


def commit(plr, plan_id):
    return run(plr.handle_commit(Req(plan_id=plan_id, z_reference="trusted",
                                     confirmations=COMMIT_OK)))


def test_two_prepares_at_once_run_one(plr, helix, resume):
    """Two screens, or a retry, tapping Prepare together: the second is
    refused before either sends anything."""
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    query = plr.printer.query

    async def yielding(objects):
        await asyncio.sleep(0)
        return await query(objects)

    helix.klippy_apis.query_objects.side_effect = yielding

    async def both():
        return await asyncio.gather(plr.handle_prepare(Req(plan_id=plan_id)),
                                    plr.handle_prepare(Req(plan_id=plan_id)),
                                    return_exceptions=True)

    results = run(both())
    assert sum(1 for r in results if r == {"ok": True}) == 1
    assert sum(1 for r in results if "plr_busy" in str(r)) == 1
    assert sum(1 for s in sent(helix) if s.startswith("SET_KINEMATIC_POSITION")) == 1


# Where the abort lands: the step it is in, and either the script or call being
# sent, or "wait" for a heat wait with the given printer attributes.
ABORTS = {
    "bed_heat_wait": ("prepare", "wait", {"heats": False}),
    "nozzle_in_place_wait": ("prepare", "wait", {"nozzle_rate": 0.0}),
    "last_prepare_step": ("prepare", "G28", {}),
    "between_commit_steps": ("commit", "SET_GCODE_OFFSET", {}),
    "last_commit_step": ("commit", "G92 E", {}),
    "nozzle_wait_in_commit": ("commit", "wait", {"heats": False, "bed": 60.0, "nozzle": 25.0}),
    "before_qidis_resume_call": ("commit", "qidi_write", {}),
}


@pytest.mark.parametrize("row", ABORTS)
def test_an_abort_stops_the_sequence_where_it_lands(plr, helix, resume, request, row):
    step, at, printer = ABORTS[row]
    if at == "qidi_write":
        request.getfixturevalue("qidi_resume")
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    if step == "commit":
        run(plr.handle_prepare(Req(plan_id=plan_id)))
    for name, value in printer.items():
        setattr(plr.printer, name, value)
    aborted_at = []

    async def abort():
        aborted_at.append(len(sent(helix)))
        await plr.handle_abort(Req(plan_id=plan_id))

    if at == "wait":
        async def abort_while_waiting(seconds):
            await abort()

        plr._sleep = abort_while_waiting
    elif at == "qidi_write":
        write = plr.qidi._write

        async def write_then_abort(rows):
            ok = await write(rows)
            await abort()
            return ok

        plr.qidi._write = write_then_abort
    else:
        async def gcode(script):
            if at in script:
                await abort()
            return await plr.printer.run_gcode(script)

        helix.klippy_apis.run_gcode.side_effect = gcode
    with pytest.raises(Exception, match="aborted"):
        if step == "commit":
            commit(plr, plan_id)
        else:
            run(plr.handle_prepare(Req(plan_id=plan_id)))
    assert set(sent(helix)[aborted_at[0]:]) == {HEATERS_OFF}
    assert plr._sequence == "aborted"
    assert not (helix.gc_path / RESUME_LINK).exists()
    if row == "nozzle_in_place_wait":
        assert "M104 S220" in sent(helix)
        assert not any(line.startswith(MOTION) for s in sent(helix) for line in s.splitlines())
    if row == "nozzle_wait_in_commit":
        assert any(s.endswith("M104 S220") for s in sent(helix))
    if at == "qidi_write":
        assert helix.klippy_apis.power_off_print.await_count == 0
    with pytest.raises(Exception, match="plr_no_plan"):
        commit(plr, plan_id)


MOTION = ("SET_KINEMATIC_POSITION", "G91", "G1 ", "G0 ", "G28")


def moved_before_hot(printer, target=220.0, bed_target=60.0, since=0):
    """Scripts that moved the toolhead while the nozzle or the bed was under
    its target."""
    return [script for script, nozzle, bed in printer.log[since:]
            if any(line.startswith(MOTION) for line in script.splitlines())
            and (nozzle < target - 1.0 or bed < bed_target - 1.0)]


def test_prepare_heats_bed_and_nozzle_in_place_before_anything_moves(plr, helix, resume):
    """After a cut the nozzle is frozen into the part: a cold lift or XY
    homing tears it off the bed. It frees itself while the bed reheats; then
    (R30) lift, retract at print temperature, standby, home XY."""
    plr.printer.bed = 25.0
    plr.printer.bed_rate = 5.0
    plr.printer.nozzle_rate = 40.0
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    nozzle_set = [bed for script, _, bed in plr.printer.log if script == "M104 S220"]
    assert nozzle_set == [25.0]                     # sent before the bed had warmed at all
    assert moved_before_hot(plr.printer) == []
    steps = [p["step"] for e, p in plr.events if e == "helix_print:plr_progress"
             and p["state"] == "done"]
    assert steps[:2] == ["bed_wait", "nozzle_in_place"]
    scripts = [script for script, _, _ in plr.printer.log]
    standby = scripts.index("M83\nG1 E-1 F2100\nM104 S150")
    assert scripts[standby - 1].startswith("SET_KINEMATIC_POSITION")     # the lift
    assert scripts[standby + 1] == "G28 X Y"
    assert plr.printer.log[standby][1] >= 219.0     # the retract runs hot
    assert plr.printer.nozzle_target == 150.0


def test_a_tier1_commit_reheats_the_nozzle_before_its_z_reference(plr, helix, resume):
    """The jog left a standby nozzle on the part; commit's Z reference lifts
    it, so it must be back at print temperature first."""
    tier1(plr, helix)
    plr.printer.nozzle_rate = 40.0
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    plr.printer.nozzle = 150.0                      # standby, as prepare left it
    before = len(plr.printer.log)
    run(plr.handle_commit(Req(plan_id=plan_id, z_reference="part_top", confirmations={
        "part_attached": True, "nozzle_clear": True, "z_jogged": True})))
    assert any(s.startswith("SET_KINEMATIC_POSITION")
               for s, _, _ in plr.printer.log[before:])
    assert moved_before_hot(plr.printer, since=before) == []


def test_qidi_heats_the_nozzle_in_place_in_prepare_and_again_before_qidis_resume(
        plr, helix, qidi_resume):
    """QIDI's sequence lifts and homes XY before its M109."""
    plr.printer.nozzle_rate = 40.0
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    assert plr.printer.nozzle >= 219.0
    plr.printer.nozzle = 25.0                       # cooled while the screen asked
    at_resume = []

    async def resume_call(*a):
        at_resume.append(plr.printer.nozzle)
        return "ok"

    helix.klippy_apis.power_off_print.side_effect = resume_call
    commit(plr, plan_id)
    assert at_resume and at_resume[0] >= 219.0


def test_no_nozzle_temperature_is_refused_rather_than_moved_cold(plr, helix, resume):
    record = plr.store.load()
    record["heaters"]["extruder"]["target"] = 0.0   # and the file sets none
    plr.store.write(fit_record(record)[0])
    with pytest.raises(Exception, match="plr_scan_failed: no_nozzle_target"):
        run(plr.handle_plan(Req()))
    record["heaters"]["extruder"]["target"] = 220.0
    plr.store.write(fit_record(record)[0])
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    plr._plan = plr._plan._replace(nozzle_target=0.0)
    with pytest.raises(Exception, match="plr_scan_failed: no_nozzle_target"):
        run(plr.handle_prepare(Req(plan_id=plan_id)))
    assert sent(helix) == []


def test_the_chamber_wait_is_polled_and_skippable(plr, helix, resume):
    record = plr.store.load()
    record["heaters"]["heater_generic chamber"] = {"target": 45.0, "temp": 25.0}
    plr.store.write(fit_record(record)[0])
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    plr.printer.heats = False
    plr.printer.bed = 60.0
    with pytest.raises(Exception, match="chamber_wait timed out"):
        run(plr.handle_prepare(Req(plan_id=plan_id)))
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    plr.printer.nozzle = 220.0
    run(plr.handle_prepare(Req(plan_id=plan_id, skip_chamber_wait=True)))
    assert "SET_HEATER_TEMPERATURE HEATER=chamber TARGET=45" in sent(helix)
    # Commit does not wait for the chamber prepare skipped.
    assert commit(plr, plan_id) == {"ok": True, "job_started": True}


@pytest.mark.parametrize("lost", ["klipper_restarted", "motors_off"])
def test_commit_after_losing_what_prepare_set_needs_a_new_prepare(plr, helix, resume, lost):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    if lost == "motors_off":
        plr.printer.homed = ""                          # idle_timeout's M84
    else:
        plr.on_klippy_gone()
        plr.klippy_ready = True
        plr.firmware_prompt = False  # the configfile read found no restore prompt
    with pytest.raises(Exception, match="plr_stale_plan"):
        commit(plr, plan_id)
    assert plr._sequence is None
    assert not any(s.endswith("M24") for s in sent(helix))


@pytest.mark.parametrize("lost_mesh", [0.0, 0.25])
def test_a_retried_prepare_never_redeclares_the_snapshot_z(plr, helix, resume, lost_mesh):
    """Without the job's mesh the frame sits lower by what it added, once."""
    if lost_mesh:
        plr.job["mesh"] = {"profile": "adaptive", "saved": False, "min": [0, 0], "max": [1, 1],
                           "points": [[lost_mesh]]}
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    plr.printer.fail("G28", "Endstop x still triggered")
    with pytest.raises(Exception):
        run(plr.handle_prepare(Req(plan_id=plan_id)))
    plr.printer.fail_on = None
    before = len(sent(helix))
    assert plr.printer.z == pytest.approx(5.8 - lost_mesh)
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    retry = sent(helix)[before:]
    assert not any(s.startswith("SET_KINEMATIC_POSITION") for s in retry)   # Z still homed
    assert retry.index("G91\nG1 Z5 F300\nG90") < retry.index("G28 X Y")   # lifts again first
    # Klipper restarted after that lift: the nozzle is where it was lifted to, 10.8.
    plr.printer.homed = ""
    before = len(sent(helix))
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    retry = sent(helix)[before:]
    assert "SET_KINEMATIC_POSITION Z=%s SET_HOMED=Z" % (10.8 - lost_mesh) in retry
    assert not any("G1 Z5 F300" in s for s in retry)
    # Homed by hand after a restart: a true Z, which the lost mesh still lowers.
    plr.on_klippy_gone()
    plr.klippy_ready, plr.firmware_prompt = True, False
    plr.printer.homed, plr.printer.z = "xyz", 50.0
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    assert plr.printer.z == pytest.approx(55.0 - lost_mesh)


@pytest.mark.parametrize("lift, expected", [(0, 5.0), (-3, 5.0), (0.5, 2.0), (8, 8.0)])
def test_profile_lift_is_never_below_the_minimum(lift, expected):
    assert parse_profile({"z_lift_mm": lift}).z_lift_mm == expected


def test_a_failed_background_plan_reports_its_error_once(plr, resume, slow_plan):
    gate, submits = slow_plan
    edit_snapshot(plr, active_extruder="extruder1")

    async def scenario():
        first = await plr.handle_plan(Req())
        gate.set()
        await plan_announced(plr)
        errors = []
        for _ in range(2):
            try:
                await plr.handle_plan(Req())
            except Exception as e:
                errors.append(str(e))
        return first, errors

    first, errors = run(scenario())
    ready = [p for e, p in plr.events if e == "helix_print:plr_plan_ready"]
    assert first["pending"] is True and "multi_material" in ready[0]["error"]
    assert len(errors) == 2 and all("multi_material" in e for e in errors)
    assert len(submits) == 1


def test_qidi_refuses_a_cache_file_that_is_not_the_snapshots(plr, helix, qidi_resume):
    _, cache = qidi_resume
    (cache / "part.gcode").write_bytes(b"G1 X1\n" * 10)
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    with pytest.raises(Exception, match="plr_scan_failed: qidi_cache_mismatch"):
        commit(plr, plan_id)
    assert helix.klippy_apis.power_off_print.await_count == 0


# --------------------------------------------------------------------------
# Part top, bed limits, homing overrides
# --------------------------------------------------------------------------

from helix_plr_scan import ResumePoint, state_before  # noqa: E402


def point_at(data, needle):
    scan = helix_gcode_reader.scan_to_offset(io.BytesIO(data), len(data))
    offset = data.index(needle)
    return scan, ResumePoint(offset, state_before(io.BytesIO(data), scan, offset),
                             "measured", 0.0, 0.0, [])


def test_part_top_skips_a_z_hop_at_the_cut():
    data = b"M83\nG1 Z.4\nG1 X10 Y10 E1\nG1 X20 Y10 E1\nG1 Z.8\nG1 X50 Y50\nG1 Z.4\n"
    scan, point = point_at(data, b"G1 X50 Y50")
    assert point.state.gcode_position()[2] == pytest.approx(0.8)
    assert helix_plr._part_top_z(scan, point) == pytest.approx(0.4)


def test_part_top_skips_the_next_layers_z():
    data = b"M83\nG1 Z.4\nG1 X10 Y10 E1\n;LAYER_CHANGE\nG1 Z.6\nG1 X20 Y20 E1\n"
    scan, point = point_at(data, b"G1 X20 Y20 E1")
    assert helix_plr._part_top_z(scan, point) == pytest.approx(0.4)


def test_tier1_without_a_known_top_to_jog_onto_is_refused(plr, helix, resume):
    tier1(plr, helix)
    edit_snapshot(plr, live_pos=[150.0, 150.0, 0.8, 990.0])     # on no line of the file
    with pytest.raises(Exception, match="plr_scan_failed: no_touch_point"):
        run(plr.handle_plan(Req()))


def test_the_purge_line_runs_inside_the_bed_not_the_travel(plr, resume):
    plr.printer.settings = {"stepper_x": {"position_endstop": 212.0},
                            "stepper_y": {"position_endstop": 0.0}}
    run(plr.handle_plan(Req()))
    x0, y0, x1, y1 = plr._plan.purge_xy
    assert (x0, y0) == (15.0, 205.0)     # back edge: mesh_max 210 - margin, not the axis 220
    assert plr._plan.park_xy == (207.0, 5.0)     # clear of both endstops: they may be the frame


def test_qidi_refuses_a_landing_below_the_plastic(plr, helix, qidi_resume, monkeypatch):
    record = plr.store.load()
    record["gcode_offset"] = [0.0, 0.0, -0.1, 0.0]
    plr.store.write(fit_record(record)[0])
    with pytest.raises(Exception, match="plr_scan_failed: qidi_landing_below_part"):
        run(plr.handle_plan(Req()))
    record["gcode_offset"] = [0.0, 0.0, -0.04, 0.0]
    plr.store.write(fit_record(record)[0])
    assert run(plr.handle_plan(Req()))["method"] == "measured"
    # Nor beside a finished object QIDI's own travel could hit.
    monkeypatch.setattr(helix_plr.helix_plr_scan, "find_tallest",
                        lambda f, point, *a: point._replace(tallest=20.0))
    plr.store.write(fit_record(record)[0])
    with pytest.raises(Exception, match="finished_object_taller"):
        run(plr.handle_plan(Req()))


def test_qidi_landing_counts_the_mesh(plr, helix, qidi_resume):
    plr.job["mesh"] = {"points": [[-0.2, -0.2], [-0.2, -0.2]], "min": [0, 0], "max": [220, 220]}
    with pytest.raises(Exception, match="qidi_landing_below_part"):
        run(plr.handle_plan(Req()))


# --------------------------------------------------------------------------
# Resumed job's mesh, index pruning, one frame at a time
# --------------------------------------------------------------------------


def test_a_complete_follower_is_not_stepped_again(plr, helix, monkeypatch):
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    path = helix.gc_path / "sub" / "part.gcode"
    path.write_bytes(layered_gcode())
    steps = []
    executor = SyncExecutor()
    submit = executor.submit
    executor.submit = lambda fn, *a: (steps.append(fn) if getattr(fn, "__name__", "") == "step"
                                      else None, submit(fn, *a))[1]
    plr._follow_executor = executor
    added(plr)
    tick(plr, **printing_status(2000))
    assert len(steps) == 1
    plr.follower.complete = True
    tick(plr, 30.0, **printing_status(8000))
    assert len(steps) == 1


def test_the_prune_spares_the_indexes_recovery_is_using(plr, helix, monkeypatch):
    monkeypatch.setattr(helix_plr, "FOLLOW_MIN_BYTES", 1000)
    path = helix.gc_path / "sub" / "part.gcode"
    path.write_bytes(layered_gcode())
    plr._follow_executor = SyncExecutor()
    added(plr)
    tick(plr, **printing_status(2000))
    index = helix_gcode_reader.layer_index_path(helix.gc_path, "sub/part.gcode")
    assert plr.protected_index_paths() == [index, index]
    # The file changed under the print: stale by the rule, kept while in use.
    path.write_bytes(path.read_bytes() + b"; edited\n")
    plr._prune_indexes()
    assert os.path.exists(index)
    plr.follower = None
    plr.job = None
    assert plr.protected_index_paths() == []
    plr._prune_indexes()
    assert not os.path.exists(index)


def test_a_waiting_qidi_snapshots_external_index_is_protected(plr, helix, tmp_path):
    """QIDI prints from printer_data/.cache, outside gcodes: the index the
    snapshot resumes from lives under .external and the prune keeps it."""
    cache = tmp_path / "printer_data" / ".cache"
    cache.mkdir(parents=True)
    printed = cache / "part.gcode"
    printed.write_bytes(layered_gcode())
    (helix.gc_path / "sub" / "part.gcode").write_bytes(layered_gcode())
    # The job start prunes too; on a pool thread it could run after the
    # indexes below exist, with only the job start's paths protected.
    plr._follow_executor = SyncExecutor()
    added(plr)
    plr.job["print_path"] = str(printed)
    plr.job["print_identity"] = helix_plr.file_identity(printed)
    plr.follower = None
    index = helix_gcode_reader.layer_index_path(helix.gc_path, ".external/part.gcode")
    assert plr.protected_index_paths() == [index]
    other = helix_gcode_reader.layer_index_path(helix.gc_path, ".external/old.gcode")
    for path in (index, other):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        open(path, "w").write("{}\n")
    plr._prune_indexes()
    assert os.path.exists(index) and not os.path.exists(other)


def test_two_status_frames_at_once_save_one_snapshot(plr):
    added(plr)
    saving = plr._saving

    async def slow_saving():
        await asyncio.sleep(0)
        return await saving()

    plr._saving = slow_saving
    writes = []
    write = plr.store.write
    plr.store.write = lambda payload: (writes.append(payload), write(payload))[1]

    async def both():
        await asyncio.gather(plr.on_status_update(printing_status(100)),
                             plr.on_status_update(printing_status(200, layer=2)))

    run(both())
    assert len(writes) == 1           # two at once would also race on the slot seq


# --------------------------------------------------------------------------
# Backend selection, QIDI routing details, the offer outliving the switch
# --------------------------------------------------------------------------


@pytest.mark.parametrize(
    "profile, qidi, safe, expected",
    [
        ({"tier": 0}, False, True, ("none", 0)),
        ({"tier": 0, "backend": "qidi_print_state"}, True, True, ("none", 0)),
        ({"tier": 1}, False, True, ("generic", 1)),
        ({"tier": 2}, False, True, ("generic", 1)),                      # Z may sag: jog
        ({"tier": 2, "z_holds_unpowered": True}, False, True, ("generic", 2)),
        ({"tier": 3, "z_holds_unpowered": True}, False, True, ("generic", 2)),
        ({"tier": 2, "z_holds_unpowered": True}, False, False, ("none", 0)),  # unsafe G28 X Y
        ({"tier": 2, "z_holds_unpowered": True}, True, True, ("generic", 2)),  # QIDI fw, generic
        ({"tier": 2, "z_holds_unpowered": True, "backend": "qidi_print_state"}, True, False,
         ("qidi_print_state", 2)),
        ({"tier": 2, "z_holds_unpowered": True, "backend": "qidi_print_state"}, False, True,
         ("none", 0)),                                                   # no QIDI endpoint
        ({"tier": 1, "backend": "qidi_print_state"}, True, True, ("none", 0)),   # no jog on QIDI
        ({"tier": 2, "backend": "qidi_print_state"}, True, True, ("none", 0)),   # Z unproven
        ({"tier": 2, "z_holds_unpowered": True, "backend": "vendor"}, True, True, ("none", 0)),
    ],
)
def test_backend_selection(plr, profile, qidi, safe, expected):
    plr.qidi = object() if qidi else None
    plr.homing = HomingCheck(True, None) if safe else HomingCheck(False, "override_homes_z")
    assert plr.backend(parse_profile(profile)) == expected


def test_qidi_refuses_a_cache_file_other_than_the_one_printed(plr, helix, qidi_resume):
    _, cache = qidi_resume
    other = cache.parent / "elsewhere.gcode"
    other.write_bytes((cache / "part.gcode").read_bytes())
    plr.job["print_path"] = str(other)
    plr.job["print_identity"] = helix_plr.file_identity(other)
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    with pytest.raises(Exception, match="qidi_cache_mismatch"):
        commit(plr, plan_id)


def test_a_failing_qidi_row_write_does_not_stop_the_snapshot_loop(plr, helix, qidi_printer):
    async def boom(*a, **k):
        raise RuntimeError("bad row")

    plr.qidi.on_snapshot = boom
    added(plr, job_id="0000G1")
    tick(plr, 3.0, **printing_status(100))
    tick(plr, 1.0, **printing_status(200))
    assert plr.store.load()["file_position"] == 200


def test_turning_saving_off_keeps_an_existing_offer(plr, helix, resume):
    run(helix.database.insert_item("helix-screen", "plr_user", {"enabled": False}))
    entry = run(helix._handle_status(None))["features"]["plr"]
    assert entry["enabled"] is True                  # a snapshot is waiting
    assert entry["saving"] is False                  # what the settings switch shows
    assert run(plr.handle_status(Req()))["offer"]["available"] is True
    run(plr.handle_discard(Req()))
    assert run(helix._handle_status(None))["features"]["plr"]["enabled"] is False


def test_a_next_layer_resume_needs_accept_next_layer(plr, helix, resume):
    record = plr.store.load()
    record["live_pos"] = [150.0, 150.0, 0.8, 0.0]          # nowhere near any line
    plr.store.write(fit_record(record)[0])
    reply = run(plr.handle_plan(Req()))
    assert reply["method"] == "layer_start" and "layer_start" in reply["warnings"]
    assert reply["requires"][-1] == "accept_next_layer"
    run(plr.handle_prepare(Req(plan_id=reply["plan_id"])))
    with pytest.raises(Exception, match="plr_missing_confirmation: accept_next_layer"):
        commit(plr, reply["plan_id"])
    assert run(plr.handle_commit(Req(plan_id=reply["plan_id"], z_reference="trusted",
                                     confirmations=dict(COMMIT_OK, accept_next_layer=True)))) \
        == {"ok": True, "job_started": True}


# --------------------------------------------------------------------------
# Round 2: the lift after the nozzle went down, abort then reopen, nozzle wait
# --------------------------------------------------------------------------


def tier1(plr, helix):
    run(helix.database.insert_item("helix-screen", "plr_profile", {"tier": 1}))


@pytest.mark.parametrize("restarted", [False, True])
def test_reprepare_after_a_tier1_jog(plr, helix, resume, restarted):
    """Still homed, it lifts again before homing; after a Klipper restart the
    lift cannot be declared from a position nobody knows."""
    tier1(plr, helix)
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    plr.printer.z = 0.8                                  # the user jogged down onto the part
    run(plr.handle_abort(Req(plan_id=plan_id)))
    if restarted:
        plr.printer.homed = ""
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    before = len(sent(helix))
    if restarted:
        with pytest.raises(Exception, match="plr_stale_plan: position_unknown"):
            run(plr.handle_prepare(Req(plan_id=plan_id)))
        return
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    again = sent(helix)[before:]
    assert not any(s.startswith("SET_KINEMATIC_POSITION") for s in again)
    assert again.index("G91\nG1 Z5 F300\nG90") < again.index("G28 X Y")


@pytest.mark.parametrize("tier, purge, tall, refused", [
    (2, "", 20.0, None), (1, "", 20.0, None), (1, "G1 Z1\nG1 X0 Y0", 20.0, None),
    (1, "", 248.5, "finished_object_taller"),                 # no room to pass over it
    # No tower, but the part itself is 10.8 mm high: no purge down beside it either.
    (2, "", None, None), (1, "G1 Z1\nG1 X0 Y0", None, None),
])
def test_the_head_clears_what_is_already_printed(plr, helix, tier, purge, tall, refused):
    """Objects printed one at a time: a tower stands beside the cut."""
    if tall is None:
        z, data = 10.8, straight_layers().replace(b"G1 Z0.", b"G1 Z10.")
    else:
        z = 0.8
        data = b"M83\nG1 X150 Y150 Z%.1f F6000\nG1 X160 E.5\n" % tall + straight_layers()
    power_cut_in_layer_4(plr, helix, data)
    record = plr.store.load()
    edit_snapshot(plr, **{k: record[k][:2] + [z] + record[k][3:] for k in ("live_pos", "toolhead_pos")})
    if tier == 1:
        run(helix.database.insert_item("helix-screen", "plr_profile",
                                       {"tier": 1, "purge_gcode": purge}))
    if refused:
        with pytest.raises(Exception, match=refused):
            run(plr.handle_plan(Req()))
        return
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    if tier == 1:
        assert plr.printer.z == pytest.approx(z + 5.0)    # the jog starts just above the part
        plr.printer.z = z
    run(plr.handle_commit(Req(plan_id=plan_id, z_reference="trusted" if tier == 2 else "part_top",
                              confirmations=dict.fromkeys(plr._plan.requires, True))))
    assert min(plr.printer.travels) >= (tall or z) + 5.0 - 1e-6
    assert plr.printer.z == pytest.approx(z)


def test_reprepare_after_a_failed_commit_and_a_restart_is_refused(plr, helix, resume):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    plr.printer.nozzle = 220.0
    plr.printer.fail("M83\nG1 X", "Heater extruder not heating at expected rate")   # the purge
    with pytest.raises(Exception, match="not heating"):
        commit(plr, plan_id)
    plr.printer.fail_on = None
    plr.printer.homed = ""                               # the heater fault shut Klipper down
    plr.on_klippy_gone()
    plr.klippy_ready = True
    plr.firmware_prompt = False  # the configfile read found no restore prompt
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    before = len(sent(helix))
    with pytest.raises(Exception, match="plr_stale_plan: position_unknown"):
        run(plr.handle_prepare(Req(plan_id=plan_id)))
    assert sent(helix)[before:] == []


def test_a_homed_lift_fits_under_the_top_of_travel(plr, helix, resume):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    plr.printer.homed = "z"
    plr.printer.z = 246.0
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    assert "G91\nG1 Z3 F300\nG90" in sent(helix)


def test_abort_then_reopen_waits_for_the_old_run(plr, helix, resume):
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    run(plr.handle_prepare(Req(plan_id=plan_id)))
    plr.printer.nozzle = 220.0
    real = plr.printer.run_gcode

    async def scenario():
        entered, release = asyncio.Event(), asyncio.Event()

        async def gcode(script):
            if script.startswith("SET_GCODE_OFFSET"):          # a long step
                entered.set()
                await release.wait()
            return await real(script)

        helix.klippy_apis.run_gcode.side_effect = gcode
        old = asyncio.ensure_future(plr.handle_commit(Req(
            plan_id=plan_id, z_reference="trusted", confirmations=COMMIT_OK)))
        await entered.wait()
        await plr.handle_abort(Req(plan_id=plan_id))
        aborted_at = len(sent(helix))
        refused = []
        for call in (plr.handle_plan(Req()), plr.handle_prepare(Req(plan_id=plan_id))):
            try:
                await call
            except Exception as e:
                refused.append(str(e))
        release.set()
        try:
            await old
        except Exception as e:
            refused.append(str(e))
        return refused, sent(helix)[aborted_at:]

    refused, after = run(scenario())
    # No new plan while the old run is inside its step, so no new prepare either.
    assert "plr_busy" in refused[0] and "aborted" in refused[2]
    assert "plr_busy" in refused[1] or "plr_no_plan" in refused[1]
    assert all(s == HEATERS_OFF for s in after)       # the old run sends nothing more
    assert run(plr.handle_plan(Req()))["method"] == "measured"   # free again once it exited


@pytest.mark.parametrize("old, override, xy_home, homes_with, refused", [
    (True, True, None, "G28 X Y", True),
    (True, False, None, "G28 X Y", False),
    (True, False, "_CG28 X Y", "_CG28 X Y", True),
    (False, False, "_CG28 X Y", "_CG28 X Y", False),
], ids=["old_override", "old_plain_g28", "old_custom", "new_custom"])
def test_xy_homing_needs_set_homed_where_it_is_not_plain_g28(plr, helix, resume, old, override,
                                                             xy_home, homes_with, refused):
    if xy_home:
        run(helix.database.insert_item("helix-screen", "plr_profile", {
            "tier": 2, "z_holds_unpowered": True, "xy_home_gcode": xy_home}))
    plr.printer.old_klipper = old
    plan_id = run(plr.handle_plan(Req()))["plan_id"]
    if override:
        plr.homing = HomingCheck(True, None, True)
    if refused:
        with pytest.raises(Exception, match="set_homed_unsupported"):
            run(plr.handle_prepare(Req(plan_id=plan_id)))
    else:
        run(plr.handle_prepare(Req(plan_id=plan_id)))
    assert (homes_with in sent(helix)) is (not refused)


def test_tier1_with_nowhere_to_heat_is_refused(plr, helix, resume):
    tier1(plr, helix)
    record = plr.store.load()
    record["objects"] = []
    plr.store.write(fit_record(record)[0])

    async def no_park(objects):
        out = await plr.printer.query(objects)
        if "configfile" in out:
            out["configfile"]["settings"].pop("stepper_x")
        return out

    helix.klippy_apis.query_objects.side_effect = no_park
    with pytest.raises(Exception, match="plr_scan_failed: no_purge_location"):
        run(plr.handle_plan(Req()))


# --------------------------------------------------------------------------
# The mesh-include line in printer.cfg (server.helix.plr.mesh_include)
# --------------------------------------------------------------------------

def printer_cfg(plr, text=None):
    """The config dir's printer.cfg; written when `text` is given."""
    path = plr._config_dir() / "printer.cfg"
    if text is not None:
        path.write_text(text)
    return path


AUTOSAVE_TAIL = (
    "\n"
    "#*# <---------------------- SAVE_CONFIG ---------------------->\n"
    "#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.\n"
    "#*#\n"
    "#*# [stepper_z]\n"
    "#*# position_endstop = 1.234\n"
    "#*#\n"
    "#*# [bed_mesh default]\n"
    "#*# version = 1\n")

HEAD = "[printer]\nkinematics: corexy\n"
MARKER = "# Added by HelixScreen: lets a power-loss resume reload the print's bed mesh\n"
INCLUDE = "[include helix-plr/*.cfg]\n"
OURS = MARKER + INCLUDE
# (printer.cfg before, action, after, a restart is asked for). after None: unchanged.
MESH_EDITS = {
    "status_absent": (HEAD, None, None, False),
    "status_by_hand": ("[printer]\n" + INCLUDE, None, None, False),
    "add": (HEAD, "add", HEAD + OURS, False),
    "add_no_final_newline": (HEAD.rstrip("\n"), "add", HEAD + OURS, False),
    "add_above_autosave": (HEAD + AUTOSAVE_TAIL, "add", HEAD + OURS + AUTOSAVE_TAIL, False),
    "add_in_autosave_file": ("[printer]\n" + AUTOSAVE_TAIL, "add",
                             "[printer]\n" + OURS + AUTOSAVE_TAIL, False),
    "add_moves_ours_above": (HEAD + AUTOSAVE_TAIL + OURS, "add", HEAD + OURS + AUTOSAVE_TAIL,
                             True),
    "add_keeps_a_hand_line": ("[printer]\n" + INCLUDE + AUTOSAVE_TAIL + OURS, "add",
                              "[printer]\n" + INCLUDE + AUTOSAVE_TAIL, True),
    "add_below_block_no_final_newline": (
        "[printer]\n" + AUTOSAVE_TAIL.rstrip("\n"), "add",
        "[printer]\n" + OURS + AUTOSAVE_TAIL.rstrip("\n"), False),
    "add_by_hand_already": ("[printer]\n" + INCLUDE, "add", None, False),
    "add_over_a_lone_marker": ("[printer]\n" + MARKER, "add", "[printer]\n" + OURS, False),
    "add_stray_marker_and_low_include": (
        "[printer]\n" + MARKER + AUTOSAVE_TAIL + INCLUDE, "add",
        "[printer]\n" + OURS + AUTOSAVE_TAIL, True),
    "remove_only_ours": (
        "[printer]\n  " + MARKER + "[include helix-plr/*.cfg]  \n"
        "[include helix-plr/mesh.cfg]\n[include my_macros/*.cfg]\n", "remove",
        "[printer]\n[include helix-plr/mesh.cfg]\n[include my_macros/*.cfg]\n", False),
    "remove_nothing": ("[printer]\n", "remove", None, False),
}


@pytest.mark.parametrize("row", MESH_EDITS)
def test_mesh_include_edits(plr, helix, row):
    before, action, after, restart = MESH_EDITS[row]
    cfg = printer_cfg(plr, before)
    backup = cfg.parent / "printer.cfg.helixscreen-bak"
    reply = run(plr.handle_mesh_include(Req(action=action) if action else Req()))
    present = {"add": True, "remove": False, None: row == "status_by_hand"}[action]
    assert reply["present"] is present
    assert reply.get("changed", False) is (after is not None)
    assert reply.get("restart_required", False) is restart
    helix.klippy_apis.run_gcode.assert_not_awaited()
    assert cfg.read_text() == (before if after is None else after)
    assert (backup.read_text() if backup.exists() else None) == (
        None if after is None else before)
    if not restart:
        assert not (cfg.parent / ".helix_backups").exists()
    if action:
        # Asked again it changes nothing, the backup included.
        backup.write_text("sentinel")
        assert run(plr.handle_mesh_include(Req(action=action)))["changed"] is False
        assert cfg.read_text() == (before if after is None else after)
        assert backup.read_text() == "sentinel"
    assert run(plr.handle_mesh_include(Req())) == {"present": present}


from klipper_autosave import read_autosave, save_config  # noqa: E402

SPLIT_HEAD = "[printer]\nkinematics: corexy\n"


def split_printer_cfg(head=SPLIT_HEAD):
    """printer.cfg after the include was appended below the SAVE_CONFIG block
    (Klipper discards the block) and a SAVE_CONFIG then wrote a second block."""
    broken = head + AUTOSAVE_TAIL + OURS
    assert read_autosave(broken) is None
    return save_config(broken, {"probe": {"z_offset": "2.0"}})


def printing(helix, state):
    async def query(objects):
        return {"print_stats": {"state": state}}
    helix.klippy_apis.query_objects.side_effect = query


def _split():
    return split_printer_cfg()


def _ours_already_above():
    # Our lines sit above the header, but the blank line between the two blocks
    # still makes Klipper discard both.
    moved = SPLIT_HEAD + OURS + split_printer_cfg()[len(SPLIT_HEAD):].replace(OURS, "", 1)
    assert read_autosave(moved) is None
    return moved


def _hand_include_above():
    return split_printer_cfg("[printer]\n" + INCLUDE)


def _user_lines_below():
    return save_config(SPLIT_HEAD + AUTOSAVE_TAIL + "[include my_macros.cfg]\n" + OURS,
                       {"probe": {"z_offset": "2.0"}})


def _crlf_without_final_newline():
    return split_printer_cfg().rstrip("\n").replace("\n", "\r\n")


@pytest.mark.parametrize("damaged, moved, markers", [
    (_split, [], 1),
    (_ours_already_above, [], 1),
    (_hand_include_above, [], 0),
    (_user_lines_below, ["[include my_macros.cfg]"], 1),
    (_crlf_without_final_newline, [], 1),
])
def test_mesh_include_add_repairs_a_damaged_printer_cfg(plr, helix, damaged, moved, markers):
    original = damaged().encode()
    cfg = plr._config_dir() / "printer.cfg"
    cfg.write_bytes(original)
    assert run(plr.handle_mesh_include(Req())) == {"present": False}
    reply = run(plr.handle_mesh_include(Req(action="add")))
    assert (reply["present"], reply["changed"], reply["restart_required"]) == (True, True, True)
    assert reply["repaired"] == {"blocks": 2, "moved": moved, "overridden": []}
    assert "merged 2 SAVE_CONFIG blocks" in reply["message"]
    assert "restarted before any SAVE_CONFIG" in reply["message"]
    helix.klippy_apis.run_gcode.assert_not_awaited()
    text = cfg.read_bytes().decode()
    assert read_autosave(text) == {
        "stepper_z": {"position_endstop": "1.234"},
        "bed_mesh default": {"version": "1"},
        "probe": {"z_offset": "2.0"},
    }
    assert text.count("[include helix-plr/*.cfg]") == 1
    assert text.count("# Added by HelixScreen") == markers
    for line in ["[include helix-plr/*.cfg]"] + moved:
        assert text.index(line) < text.index("#*# <")
    backups = list((plr._config_dir() / ".helix_backups").glob("printer.cfg.helixbak-*"))
    assert [b.read_bytes() for b in backups] == [original]
    assert (plr._config_dir() / "printer.cfg.helixscreen-bak").read_bytes() == original
    assert run(plr.handle_mesh_include(Req())) == {"present": True}
    assert run(plr.handle_mesh_include(Req(action="add")))["changed"] is False


def unreadable_block_cfg():
    return ("[printer]\n" + AUTOSAVE_TAIL + "\n" + AUTOSAVE_TAIL.replace(
        "#*# [", "#*# stray line\n#*# [", 1))


def _state(state):
    return lambda plr, helix, monkeypatch, cfg: printing(helix, state)


def _query_fails(plr, helix, monkeypatch, cfg):
    helix.klippy_apis.query_objects.side_effect = RuntimeError("klippy busy")


def _write_fails(plr, helix, monkeypatch, cfg):
    def disk_full(*args, **kwargs):
        raise OSError("disk full")

    monkeypatch.setattr(helix_plr, "write_mesh_include_change", disk_full)


def _edited_during_the_query(plr, helix, monkeypatch, cfg):
    async def query(objects):
        cfg.write_bytes(cfg.read_bytes() + b"[extra]\n")
        return {"print_stats": {"state": "standby"}}

    helix.klippy_apis.query_objects.side_effect = query


def _firmware_owns_it(plr, helix, monkeypatch, cfg):
    helix.firmware_managed = True
    assert run(plr.handle_mesh_include(Req())) == {"present": False}


def _nothing(plr, helix, monkeypatch, cfg):
    pass


NOT_UTF8 = b"\xff\xfe[printer]\n"
# (printer.cfg or None for no file, what goes wrong, action, error)
REFUSALS = {
    "printing": (_split, _state("printing"), "add", "plr_busy"),
    "paused": (_split, _state("paused"), "add", "plr_busy"),
    "state_unknown": (_split, _query_fails, "add", "plr_klippy_error"),
    "changed_during_the_edit": (_split, _edited_during_the_query, "add", "plr_config_moved"),
    "unreadable_block": (unreadable_block_cfg, _nothing, "add", "plr_autosave_unreadable"),
    "write_fails": ("[printer]\n", _write_fails, "add", "plr_config_write"),
    "unknown_action": ("[printer]\n", _nothing, "toggle", "plr_bad_action"),
    "no_printer_cfg": (None, _nothing, None, "plr_config_read"),
    "not_utf8_status": (NOT_UTF8, _nothing, None, "plr_config_read"),
    "not_utf8_add": (NOT_UTF8, _nothing, "add", "plr_config_read"),
    "firmware_add": ("[printer]\n" + AUTOSAVE_TAIL, _firmware_owns_it, "add",
                     "plr_firmware_managed"),
    "firmware_remove": ("[printer]\n" + AUTOSAVE_TAIL, _firmware_owns_it, "remove",
                        "plr_firmware_managed"),
}


@pytest.mark.parametrize("row", REFUSALS)
def test_mesh_include_refusals_leave_printer_cfg_alone(plr, helix, monkeypatch, row):
    before, goes_wrong, action, error = REFUSALS[row]
    cfg = plr._config_dir() / "printer.cfg"
    if callable(before):
        before = before()
    if isinstance(before, str):
        before = before.encode()
    if before is not None:
        cfg.write_bytes(before)
    goes_wrong(plr, helix, monkeypatch, cfg)
    with pytest.raises(Exception, match=error):
        run(plr.handle_mesh_include(Req(action=action) if action else Req()))
    if row == "changed_during_the_edit":
        before += b"[extra]\n"                 # the other writer's edit survives
    assert (cfg.read_bytes() if cfg.exists() else None) == before
    if row != "changed_during_the_edit":
        assert not (cfg.parent / "printer.cfg.helixscreen-bak").exists()


def test_a_failed_rename_leaves_printer_cfg_unchanged(plr):
    cfg = printer_cfg(plr, "[printer]\n")

    def replace_fails(src, dst):
        raise OSError("disk full")

    with pytest.raises(OSError):
        helix_plr.write_mesh_include_change(cfg, "[printer]\n", "[printer]\n# more\n",
                                            replace_fails)
    assert cfg.read_text() == "[printer]\n"
    assert (cfg.parent / "printer.cfg.helixscreen-bak").read_text() == "[printer]\n"


@pytest.mark.parametrize("before, ours_dir, after, problem", [
    (("[printer]\n" + OURS).encode(), True, b"[printer]\n", False),
    (b"[printer]\n", False, b"[printer]\n", False),
    (NOT_UTF8, False, NOT_UTF8, True),
], ids=["ours_present", "nothing_there", "not_utf8"])
def test_uninstall_mesh_include(plr, before, ours_dir, after, problem):
    config = plr._config_dir()
    (config / "printer.cfg").write_bytes(before)
    if ours_dir:
        (config / "helix-plr").mkdir()
        (config / "helix-plr" / "mesh.cfg").write_text("[bed_mesh helix_plr]\n")

    result = helix_plr.uninstall_mesh_include(config)

    assert ("printer.cfg" in result) if problem else (result is None)
    assert (config / "printer.cfg").read_bytes() == after
    backup = config / "printer.cfg.helixscreen-bak"
    assert (backup.read_bytes() if backup.exists() else None) == (
        None if before == after else before)
    assert not (config / "helix-plr").exists()


def test_firmware_managed_comes_from_the_helix_print_section(tmp_path):
    server = make_helix(tmp_path / "a").server
    assert make_helix(tmp_path / "b").firmware_managed is False
    on = load_component(MockConfigHelper(server, {"firmware_managed": True, "enabled": True}))
    assert on.firmware_managed is True


def test_a_recognized_firmware_marker_refuses_printer_cfg_edits_with_no_option_set(
        tmp_path, monkeypatch):
    import helix_signal_migration
    monkeypatch.setattr(helix_signal_migration, "firmware_managed", lambda root="": True)
    component = make_helix(tmp_path)
    assert component.firmware_managed is True
    config = tmp_path / "printer_data" / "config"
    config.mkdir()
    fm = component.file_manager
    fm.get_directory = lambda name: str(config)
    cfg = config / "printer.cfg"
    cfg.write_text("[printer]\n")
    with pytest.raises(Exception, match="plr_firmware_managed"):
        run(component.plr.handle_mesh_include(Req(action="add")))
    assert cfg.read_text() == "[printer]\n"
