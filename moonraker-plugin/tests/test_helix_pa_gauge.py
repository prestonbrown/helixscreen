# SPDX-License-Identifier: GPL-3.0-or-later
"""
The Klipper companion (klippy/helix_pa_gauge.py): force-source selection,
routine profiles, the sweep G-code the fit reads, the measured cache, and a
ready callback that never raises whatever the printer lacks.

Run with: pytest tests/test_helix_pa_gauge.py -v
"""

import re
import sys
from pathlib import Path
from types import SimpleNamespace

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent / "klippy"))

import helix_pa_gauge as gauge

K2_BOX = {
    "extrude_pos_x": "133", "extrude_pos_y": "378",
    "clean_left_pos_x": "135", "clean_pos_left_x": "160",
}


# --- fakes ------------------------------------------------------------------

class FakeGcode:
    def __init__(self):
        self.commands = {}

    def register_command(self, name, fn, desc=None):
        self.commands[name] = fn


class FakePrinter:
    def __init__(self, objects):
        self.objects = dict(objects)
        self.handlers = {}
        self.objects.setdefault("gcode", FakeGcode())

    def lookup_object(self, name, default=None):
        return self.objects.get(name, default)

    def get_reactor(self):
        return SimpleNamespace(monotonic=lambda: 0.0)

    def register_event_handler(self, event, fn):
        self.handlers[event] = fn


class FakeConfig:
    def __init__(self, printer, values=None):
        self.printer = printer
        self.values = values or {}

    def get_printer(self):
        return self.printer

    def get_name(self):
        return "helix_pa_gauge"

    def get(self, key, default=None):
        return self.values.get(key, default)

    def getfloat(self, key, default=None, **_):
        return float(self.values.get(key, default)) if key in self.values or default is not None else None

    def getint(self, key, default=None, **_):
        return int(self.values.get(key, default)) if key in self.values or default is not None else None


class FakeMcu:
    def __init__(self):
        self.lookups = []

    def alloc_command_queue(self):
        return object()

    def seconds_to_clock(self, seconds):
        return int(seconds * 1e6)

    def clock32_to_clock64(self, clock):
        return clock

    def clock_to_print_time(self, clock):
        return clock / 1e6

    def lookup_query_command(self, msgformat, respformat, oid=None, cq=None, **_):
        self.lookups.append((msgformat.split()[0], respformat.split()[0], oid))
        return SimpleNamespace(send=lambda args: {})


def _prtouch(pres):
    return SimpleNamespace(pres=pres)


def _motion_report(attr="dtrapqs"):
    return SimpleNamespace(**{attr: {"extruder": object()}})


def _configfile(settings):
    return SimpleNamespace(get_status=lambda eventtime: {"settings": settings})


def _ready(objects, values=None):
    printer = FakePrinter(objects)
    companion = gauge.HelixPaGauge(FakeConfig(printer, values))
    printer.handlers["klippy:ready"]()
    return companion


# --- ready callback ---------------------------------------------------------

def test_stock_k2_is_available_with_the_prtouch_source():
    mcu = FakeMcu()
    companion = _ready({
        "prtouch_v3": _prtouch(SimpleNamespace(oid=4, mcu=mcu)),
        "motion_report": _motion_report(),
        "configfile": _configfile({"box": K2_BOX}),
    })
    status = companion.get_status(0.)
    assert status["available"], status["reason"]
    assert status["source"] == "prtouch"
    assert status["profile"] == "creality_cfs"
    # Our own handles on Creality's channel, not the stock wrapper's.
    assert {name for name, _, oid in mcu.lookups} == {
        "start_prtouch_pres", "read_prtouch_pres", "stop_prtouch_pres"}
    assert all(oid == 4 for _, _, oid in mcu.lookups)


def test_creality_motion_report_names_its_map_trapqs():
    companion = _ready({
        "prtouch_v3": _prtouch(SimpleNamespace(oid=4, mcu=FakeMcu())),
        "motion_report": _motion_report("trapqs"),
        "configfile": _configfile({"box": K2_BOX}),
    })
    assert companion.get_status(0.)["available"]


BOX_CONFIG = _configfile({"box": K2_BOX})


@pytest.mark.parametrize("objects, reason", [
    ({"motion_report": _motion_report(), "configfile": BOX_CONFIG},
     "no nozzle force sensor"),
    ({"prtouch_v3": SimpleNamespace(), "motion_report": _motion_report(),
      "configfile": BOX_CONFIG},
     "no nozzle force sensor"),
    ({"prtouch_v3": _prtouch(SimpleNamespace(mcu=FakeMcu())),
      "motion_report": _motion_report(), "configfile": BOX_CONFIG},
     "no nozzle force sensor"),
    ({"prtouch_v3": _prtouch(SimpleNamespace(oid=4, mcu=FakeMcu())),
      "configfile": BOX_CONFIG},
     "no extruder motion report"),
    ({"prtouch_v3": _prtouch(SimpleNamespace(oid=4, mcu=FakeMcu())),
      "motion_report": _motion_report(), "configfile": _configfile({})},
     "purge_x"),
])
def test_ready_never_raises_and_says_why(objects, reason):
    status = _ready(objects).get_status(0.)
    assert not status["available"]
    assert reason in status["reason"]


def test_a_failing_handle_lookup_is_a_reason_not_a_crash():
    class BrokenMcu(FakeMcu):
        def lookup_query_command(self, *a, **k):
            raise RuntimeError("Unknown command: start_prtouch_pres")
    status = _ready({
        "prtouch_v3": _prtouch(SimpleNamespace(oid=4, mcu=BrokenMcu())),
        "motion_report": _motion_report(),
        "configfile": _configfile({"box": K2_BOX}),
    }).get_status(0.)
    assert not status["available"]
    assert "start_prtouch_pres" in status["reason"]


def test_a_load_cell_inside_a_load_cell_probe_is_a_source():
    # Kalico's K2 config (CS1237 on the nozzle MCU) registers the cell inside
    # [load_cell_probe], reachable only through get_load_cell().
    cell = SimpleNamespace(add_client=lambda cb: None)
    companion = _ready({
        "load_cell_probe": SimpleNamespace(get_load_cell=lambda: cell),
        "motion_report": _motion_report(),
        "configfile": _configfile({}),
    }, {"purge_x": "5", "purge_y": "5"})
    status = companion.get_status(0.)
    assert status["available"], status["reason"]
    assert status["source"] == "load_cell"


def test_upstream_load_cell_is_a_source():
    companion = _ready({
        "load_cell": SimpleNamespace(add_client=lambda cb: None),
        "motion_report": _motion_report(),
        "configfile": _configfile({}),
    }, {"purge_x": "5", "purge_y": "5", "wiggle": "14"})
    status = companion.get_status(0.)
    assert status["available"], status["reason"]
    assert status["source"] == "load_cell"
    assert status["profile"] == "generic"


# --- routine profiles -------------------------------------------------------

def test_creality_profile_reads_the_box_section():
    profile, reason = gauge.profile_from_settings({"box": K2_BOX}, {})
    assert reason is None
    assert profile["name"] == "creality_cfs"
    assert profile["purge"] == (133.0, 378.0)
    xa, xb = profile["wiggle"]
    # Inside the chute, clear of the silicone wiper.
    assert xa == 133.0 and xb < 160.0
    assert "BOX_START_PRINT" in profile["feed_start"]
    assert "BOX_END_PRINT" in profile["feed_stop"]


def test_generic_profile_needs_a_purge_position():
    profile, reason = gauge.profile_from_settings({}, {})
    assert profile is None
    assert "purge_x" in reason
    profile, reason = gauge.profile_from_settings({}, {"purge_x": "5", "purge_y": "300", "wiggle": "20"})
    assert profile["name"] == "generic"
    assert profile["wiggle"] == (5.0, 25.0)


# --- preflight --------------------------------------------------------------

LOADED_BOX = {"state": "connect", "T1": {"filament": "A"}, "T2": {"filament": "None"}}


def _statuses(**objects):
    return lambda name: objects.get(name)


def test_creality_preflight_passes_with_motors_ready_and_a_known_lane():
    profile, _ = gauge.profile_from_settings({"box": K2_BOX}, {})
    status = _statuses(motor_control={"motor_ready": True}, box=LOADED_BOX)
    assert gauge.preflight(profile, status) is None


def test_creality_preflight_waits_for_motor_init():
    # The K2 keeps initialising its closed-loop motors after Klipper reports
    # ready; a homing move in that window breaks the motor bus.
    profile, _ = gauge.profile_from_settings({"box": K2_BOX}, {})
    status = _statuses(motor_control={"motor_ready": False}, box=LOADED_BOX)
    assert "motors" in gauge.preflight(profile, status)


def test_creality_preflight_needs_the_cfs_to_know_the_loaded_lane():
    # With no lane on record BOX_START_PRINT feeds nothing, and the extruder
    # grinds the filament against the box's take-up within seconds.
    profile, _ = gauge.profile_from_settings({"box": K2_BOX}, {})
    unknown = {"state": "connect", "T1": {"filament": "None"}, "T2": {"filament": "None"}}
    status = _statuses(motor_control={"motor_ready": True}, box=unknown)
    assert "load" in gauge.preflight(profile, status)


def test_generic_profile_has_no_preflight():
    profile, _ = gauge.profile_from_settings({}, {"purge_x": "5", "purge_y": "5"})
    assert gauge.preflight(profile, _statuses()) is None


# --- Jacobean's K2 firmware (Kalico, community box.py) ---------------------

JACOBEAN_BOX = {
    "wastebin_pos_x": 133.0, "wastebin_pos_y": 378.0,
    "clean_pad_left_x": 154.0, "clean_pad_right_x": 166.0, "clean_pad_front_y": 367.0,
}


class FakeSendCmd:
    def __init__(self, log, name):
        self.log, self.name = log, name

    def send(self, args=()):
        self.log.append((self.name, list(args)))
        return {}


def _jacobean_prtouch(mcu=None, log=None):
    log = [] if log is None else log
    return SimpleNamespace(
        pres_oid=7, pres_mcu=mcu or FakeMcu(),
        start_pres_cmd=FakeSendCmd(log, "start"), stop_pres_cmd=FakeSendCmd(log, "stop"),
        read_pres_cmd=FakeSendCmd(log, "read"))


def test_jacobean_k2_is_available_through_its_prtouch_commands():
    mcu = FakeMcu()
    companion = _ready({
        "prtouch": _jacobean_prtouch(mcu),
        "motion_report": _motion_report(),
        "configfile": _configfile({"box": JACOBEAN_BOX}),
    })
    status = companion.get_status(0.)
    assert status["available"], status["reason"]
    assert status["source"] == "prtouch"
    assert status["profile"] == "jacobean_cfs"
    # A query of our own for ack_prtouch would replace the handler prtouch
    # registered for that reply, and Z homing would then wait for an ack it
    # never sees.
    assert mcu.lookups == []


def test_jacobean_source_streams_with_the_prtouch_commands():
    log = []
    printer = FakePrinter({"prtouch": _jacobean_prtouch(log=log)})
    source = gauge.PrtouchSource(printer)
    source._start()
    source._read_window()
    source._stop()
    assert [name for name, _ in log] == ["start", "read", "stop"]
    assert all(args[0] == 7 for _, args in log)


def test_a_prtouch_without_a_pressure_channel_is_no_source():
    status = _ready({
        "prtouch": SimpleNamespace(pres_oid=7),
        "motion_report": _motion_report(),
        "configfile": _configfile({"box": JACOBEAN_BOX}),
    }).get_status(0.)
    assert not status["available"]
    assert "no nozzle force sensor" in status["reason"]


def test_jacobean_profile_purges_at_the_wastebin_clear_of_the_pad():
    profile, reason = gauge.profile_from_settings({"box": JACOBEAN_BOX}, {})
    assert reason is None
    assert profile["name"] == "jacobean_cfs"
    assert profile["purge"] == (133.0, 378.0)
    xa, xb = profile["wiggle"]
    assert xa == 133.0 and xb < 154.0
    assert profile["goto"] == ["BOX_GO_TO_WASTEBIN"]
    assert profile["wipe"] == ["NOZZLE_CLEAN"]


def test_jacobean_wiggle_stops_short_of_a_close_pad():
    box = dict(JACOBEAN_BOX, clean_pad_left_x=145.0)
    profile, _ = gauge.profile_from_settings({"box": box}, {})
    assert profile["wiggle"][1] <= 140.0


def _jacobean_box(loaded_slot, detected, slot_loaded=True):
    slots = [{"index": i, "loaded": slot_loaded and i == loaded_slot} for i in range(4)]
    return {"api_version": 1, "loaded_slot": loaded_slot, "filament_detected": detected,
            "slots": slots}


def test_jacobean_feed_starts_tracking_on_the_loaded_slot():
    profile, _ = gauge.profile_from_settings({"box": JACOBEAN_BOX}, {})
    status = _statuses(motor_control={"motor_ready": True}, box=_jacobean_box(1, True))
    assert gauge.feed_start_gcode(profile, status) == ["BOX_LOAD SLOT=1"]


def test_stock_feed_start_is_the_profile_command():
    profile, _ = gauge.profile_from_settings({"box": K2_BOX}, {})
    assert gauge.feed_start_gcode(profile, _statuses()) == ["BOX_START_PRINT"]


def test_jacobean_preflight_passes_with_filament_at_the_head():
    profile, _ = gauge.profile_from_settings({"box": JACOBEAN_BOX}, {})
    status = _statuses(motor_control={"motor_ready": True}, box=_jacobean_box(0, True))
    assert gauge.preflight(profile, status) is None


@pytest.mark.parametrize("box", [
    _jacobean_box(-1, False),
    _jacobean_box(0, False),
    _jacobean_box(-1, True),
    _jacobean_box(0, True, slot_loaded=False),
])
def test_jacobean_preflight_needs_a_loaded_slot_at_the_head(box):
    # BOX_LOAD on a slot that is not at the head feeds it there, a load the
    # user did not ask the calibration for.
    profile, _ = gauge.profile_from_settings({"box": JACOBEAN_BOX}, {})
    status = _statuses(motor_control={"motor_ready": True}, box=box)
    assert "load" in gauge.preflight(profile, status)


def test_jacobean_preflight_waits_for_motor_init():
    profile, _ = gauge.profile_from_settings({"box": JACOBEAN_BOX}, {})
    status = _statuses(motor_control={"motor_ready": False}, box=_jacobean_box(0, True))
    assert "motors" in gauge.preflight(profile, status)


# --- sweep G-code -----------------------------------------------------------

def test_sweep_marks_every_pa_value_the_fit_reads():
    profile, _ = gauge.profile_from_settings({"box": K2_BOX}, {})
    lines = gauge.sweep_gcode(profile, [0.04, 0.08], cycles=2)
    text = "\n".join(lines)
    for label in ("dry", "k0.04", "end0.04", "k0.08", "end0.08"):
        assert "HELIX_PA_LOG_MARK LABEL=%s" % label in text
    assert text.index("HELIX_PA_LOG_START") < text.index("LABEL=dry")
    assert lines[-1].startswith("HELIX_PA_LOG_STOP")


def test_every_logged_extrusion_moves_x():
    # Klipper applies PA only to moves with X/Y: an extrude-only logged move
    # measures nothing.
    profile, _ = gauge.profile_from_settings({"box": K2_BOX}, {})
    lines = gauge.sweep_gcode(profile, [0.04, 0.08], cycles=2)
    logged = lines[next(i for i, l in enumerate(lines) if "LABEL=dry" in l):]
    extrusions = [l for l in logged if re.match(r"G1 .*E\d", l)]
    assert extrusions
    assert all(" X" in l for l in extrusions)
    xs = {float(re.search(r"X([\d.]+)", l).group(1)) for l in extrusions}
    assert xs == set(profile["wiggle"])


def test_slow_and_fast_flow_match_the_requested_rates():
    profile, _ = gauge.profile_from_settings({"box": K2_BOX}, {})
    lines = gauge.sweep_gcode(profile, [0.04, 0.08], cycles=1, slow=2.0, fast=12.0)
    xa, xb = profile["wiggle"]
    seconds = abs(xb - xa) / profile["speed"]
    rates = set()
    for l in lines:
        m = re.match(r"G1 X[\d.]+ E([\d.]+)", l)
        if m:
            rates.add(round(float(m.group(1)) * gauge.FILAMENT_AREA / seconds, 2))
    assert rates == {2.0, 12.0}


def test_quick_sweep_straddles_the_centre():
    ks = gauge.quick_ks(0.04)
    assert len(ks) == 4
    assert min(ks) < 0.04 < max(ks)
    assert ks == sorted(ks)
    assert min(gauge.quick_ks(0.005)) > 0


# --- cache ------------------------------------------------------------------

def test_cache_round_trips_by_filament_and_temperature(tmp_path):
    cache = gauge.PaCache(str(tmp_path / "helix_pa_gauge.json"))
    assert cache.get("PLA|white", 220) is None
    cache.put("PLA|white", 220, 0.082, stamp=1.0)
    again = gauge.PaCache(str(tmp_path / "helix_pa_gauge.json"))
    assert again.get("PLA|white", 220)["k"] == 0.082
    # A different temperature is a different measurement.
    assert again.get("PLA|white", 240) is None


def test_a_corrupt_cache_file_reads_as_empty(tmp_path):
    path = tmp_path / "helix_pa_gauge.json"
    path.write_text("{not json")
    assert gauge.PaCache(str(path)).get("PLA|white", 220) is None


# --- the fit subprocess -----------------------------------------------------

def test_the_fit_runs_beside_an_extras_module_named_like_the_stdlib(tmp_path):
    # Kalico's extras directory has its own statistics.py, which a plain
    # `python helix_pa_fit.py` imports in place of the standard library's.
    import shutil
    import subprocess
    extras = tmp_path / "extras"
    extras.mkdir()
    fit = extras / "helix_pa_fit.py"
    shutil.copy(gauge.FIT, fit)
    (extras / "statistics.py").write_text("raise ImportError('extras shadow')\n")
    out = tmp_path / "out"
    out.mkdir()
    proc = subprocess.run(gauge.fit_argv(str(fit), str(out), "missing"),
                          capture_output=True, text=True)
    assert "extras shadow" not in proc.stderr


# --- a calibration that fails midway ----------------------------------------

class _Heater:
    def get_status(self, _):
        return {"target": 220.}


class _Extruder:
    def get_heater(self):
        return _Heater()

    def get_status(self, _):
        return {"pressure_advance": 0.05}


class _Toolhead:
    def get_extruder(self):
        return _Extruder()

    def get_status(self, _):
        return {"homed_axes": "xyz"}


class _Gcmd:
    error = RuntimeError

    def __init__(self, **params):
        self.params = params
        self.said = []

    def get(self, key, default=None):
        return self.params.get(key, default)

    def get_int(self, key, default=None, **_):
        return int(self.params.get(key, default))

    def get_float(self, key, default=None, **_):
        return float(self.params.get(key, default))

    def respond_info(self, text):
        self.said.append(text)


def _failing_sweep(monkeypatch, **params):
    """A companion whose sweep dies after the force log started."""
    monkeypatch.setattr(gauge, "preflight", lambda profile, status_of: None)
    monkeypatch.setattr(gauge, "feed_start_gcode", lambda profile, status_of: [])
    monkeypatch.setattr(gauge, "warmup_gcode", lambda profile: [])
    monkeypatch.setattr(gauge, "sweep_gcode", lambda profile, ks: ["SWEEP"])
    companion = _ready({"toolhead": _Toolhead(), "heaters": object()})
    companion.available = True
    companion.profile = {"goto": [], "feed_stop": ["FEED_STOP"], "wipe": [], "park": ["PARK"]}
    companion.reactor = SimpleNamespace(monotonic=lambda: 0.0, pause=lambda t: None)
    companion.source = SimpleNamespace(ended=0)
    companion.source.end = lambda: setattr(companion.source, "ended", companion.source.ended + 1)
    scripts = []

    def run(script):
        scripts.append(script)
        if script == "SWEEP":
            companion.logging = True
            raise RuntimeError("sweep died")
    companion.gcode = SimpleNamespace(run_script_from_command=run)
    with pytest.raises(RuntimeError, match="sweep died"):
        companion.cmd_HELIX_PA_CALIBRATE(_Gcmd(**params))
    return companion, scripts


def test_a_sweep_that_raises_ends_the_stream_restores_pa_and_cools_the_heater(monkeypatch):
    companion, scripts = _failing_sweep(monkeypatch)
    assert companion.logging is False
    assert companion.source.ended == 1
    assert companion.running is False
    # PA comes back before the feed stops, and the heater is turned off.
    assert scripts[-3:] == ["SET_PRESSURE_ADVANCE ADVANCE=0.0500", "FEED_STOP", "M104 S0"]


def test_a_failing_feed_stop_cannot_skip_the_rest(monkeypatch):
    monkeypatch.setattr(gauge, "preflight", lambda profile, status_of: None)
    monkeypatch.setattr(gauge, "feed_start_gcode", lambda profile, status_of: [])
    monkeypatch.setattr(gauge, "warmup_gcode", lambda profile: [])
    monkeypatch.setattr(gauge, "sweep_gcode", lambda profile, ks: ["SWEEP"])
    companion = _ready({"toolhead": _Toolhead(), "heaters": object()})
    companion.available = True
    companion.profile = {"goto": [], "feed_stop": ["FEED_STOP"], "wipe": [], "park": []}
    companion.reactor = SimpleNamespace(monotonic=lambda: 0.0, pause=lambda t: None)
    companion.source = SimpleNamespace(end=lambda: None)
    scripts = []

    def run(script):
        scripts.append(script)
        if script in ("SWEEP", "FEED_STOP"):
            raise RuntimeError(script + " died")
    companion.gcode = SimpleNamespace(run_script_from_command=run)
    with pytest.raises(RuntimeError, match="SWEEP died"):
        companion.cmd_HELIX_PA_CALIBRATE(_Gcmd())
    assert scripts[-1] == "M104 S0"


def test_a_failed_sweep_leaves_the_heater_on_inside_a_print_start(monkeypatch):
    _, scripts = _failing_sweep(monkeypatch, PRINT_START=1)
    assert "M104 S0" not in scripts
    assert scripts[-2:] == ["SET_PRESSURE_ADVANCE ADVANCE=0.0500", "FEED_STOP"]


def test_a_hung_fit_is_killed_and_reported(monkeypatch):
    now = [0.0]
    companion = _ready({})
    companion.reactor = SimpleNamespace(
        monotonic=lambda: now[0], pause=lambda t: now.__setitem__(0, t))

    class Hung:
        killed = False

        def poll(self):
            return -9 if self.killed else None

        def kill(self):
            self.killed = True

        def wait(self):
            return -9
    proc = Hung()
    monkeypatch.setattr(gauge.subprocess, "Popen", lambda *a, **k: proc)
    result = companion._fit("helix_pa")
    assert proc.killed
    assert result["fitted"] is None and not result["reliable"]
    assert "timed out" in result["problems"][0]
    assert now[0] <= gauge.FIT_TIMEOUT + 1


def test_a_fit_writing_far_past_a_pipe_buffer_still_returns(monkeypatch):
    code = ("import sys\nsys.stderr.write('x' * 1000000)\n"
            "sys.stdout.write('y' * 1000000 + '\\n')\nsys.exit(3)\n")
    monkeypatch.setattr(gauge, "fit_argv", lambda *a: [sys.executable, "-c", code])
    companion = _ready({})
    companion.reactor = SimpleNamespace(
        monotonic=__import__("time").monotonic, pause=lambda t: __import__("time").sleep(0.01))
    result = companion._fit("helix_pa")
    assert result["problems"][0].startswith("fit failed: xxx")
    assert not result["reliable"]
