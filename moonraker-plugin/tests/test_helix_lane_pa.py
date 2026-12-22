# SPDX-License-Identifier: GPL-3.0-or-later
"""
The Klipper companion klippy/helix_lane_pa.py: the job's table of lane rows,
the wrapped lane-change command, and a ready callback that never raises.

Run with: pytest tests/test_helix_lane_pa.py -v
"""

import shlex
import sys
from pathlib import Path
from types import SimpleNamespace

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent / "klippy"))

import helix_lane_pa as lane_pa
import helix_lane_pa_providers as providers

JOB = "benchy.gcode"


# --- fakes ------------------------------------------------------------------

class GcodeError(Exception):
    pass


class FakeGcmd:
    def __init__(self, **params):
        self.params = {k: str(v) for k, v in params.items()}
        self.error = GcodeError
        self.info = []

    def get(self, key, default=None):
        return self.params.get(key, default)

    def get_int(self, key, default=0):
        return int(self.params.get(key, default))

    def get_float(self, key, default=None, minval=None, maxval=None):
        value = float(self.params[key]) if key in self.params else default
        if value is None or (minval is not None and value < minval) \
                or (maxval is not None and value > maxval):
            raise GcodeError("bad %s" % key)
        return value

    def respond_info(self, msg):
        self.info.append(msg)


class FakeGcode:
    """register_command the way Klipper has it: None removes and returns the
    old handler, a second registration of a name is refused."""

    def __init__(self):
        self.ready_gcode_handlers = {}
        self.gcode_help = {}
        self.scripts = []

    def register_command(self, name, fn, desc=None):
        if fn is None:
            return self.ready_gcode_handlers.pop(name, None)
        assert name not in self.ready_gcode_handlers, "already registered"
        self.ready_gcode_handlers[name] = fn
        self.gcode_help[name] = desc

    def run_script_from_command(self, script):
        self.scripts.append(script)

    def run_script(self, script):
        """A script from outside a command: one of the companion's own."""
        self.ready_gcode_handlers[script.split()[0]](FakeGcmd())

    def run(self, name, **params):
        gcmd = FakeGcmd(**params)
        self.ready_gcode_handlers[name](gcmd)
        return gcmd


class FakeStatusObject:
    def __init__(self, status):
        self.status = status

    def get_status(self, eventtime):
        return dict(self.status)


class FakePrinter:
    def __init__(self, objects):
        self.objects = dict(objects)
        self.gcode = self.objects.setdefault("gcode", FakeGcode())
        self.handlers = {}
        self.timers = []
        self.reactor = SimpleNamespace(
            monotonic=lambda: 0.0, NOW=0,
            register_timer=lambda fn, when: self.timers.append(fn))

    def lookup_object(self, name, default=None):
        return self.objects.get(name, default)

    def get_reactor(self):
        return self.reactor

    def register_event_handler(self, event, fn):
        self.handlers[event] = fn


class FakeConfig:
    def __init__(self, printer):
        self.printer = printer

    def get_printer(self):
        return self.printer


def make(objects=None, job=JOB, state="printing"):
    """A companion on a printer with an AFC whose lane1 is loaded."""
    printer = FakePrinter({"AFC": FakeStatusObject({"current_load": "lane1"}),
                           "print_stats": FakeStatusObject({"state": state, "filename": job}),
                           **(objects or {})})
    printer.original_calls = []

    def change(gcmd):
        printer.original_calls.append(len(printer.gcode.scripts))
        printer.objects["AFC"].status["current_load"] = gcmd.get("LANE", "lane2")
        return "done"

    printer.gcode.register_command("CHANGE_TOOL", change, desc="change filaments")
    printer.gcode.register_command("T1", change)
    companion = lane_pa.HelixLanePa(FakeConfig(printer))
    printer.handlers["klippy:ready"]()
    return printer, companion


def load_row(printer, file=JOB, lane="lane2", extruder="extruder", pa=0.045):
    return printer.gcode.run("HELIX_PA_TABLE", FILE=file, LANE=lane, EXTRUDER=extruder, PA=pa)


def job_rows(companion):
    return companion.get_status(0)["job_rows"]


# --- the table --------------------------------------------------------------

# --- the app's quoting -------------------------------------------------------

def klipper_extended_params(commandline, command="HELIX_PA_TABLE"):
    """What Klipper's and Kalico's klippy/gcode.py _get_extended_params makes of
    a command line: the raw text after the command, split shell style with
    `#` and `;` as comment starts, each word cut at its first `=`, keys
    upper-cased."""
    raw = commandline[len(command):].lstrip(" ")
    lexer = shlex.shlex(raw, posix=True)
    lexer.whitespace_split = True
    lexer.commenters = "#;"
    return {k.upper(): v for k, v in (word.split("=", 1) for word in lexer)}


# (the job's file name, the value the app writes after FILE=). The app side pins the same
# pairs in tests/unit/test_lane_pa_applier.cpp.
APP_FILE_QUOTING = [
    ("benchy.gcode", "benchy.gcode"),
    ("a=b.gcode", "a=b.gcode"),
    ("two part.gcode", '"two part.gcode"'),
    ("it's.gcode", '"it\'s.gcode"'),
    ('say "hi".gcode', '"say \\"hi\\".gcode"'),
    ("a\\b.gcode", '"a\\\\b.gcode"'),
    ("a#b;c.gcode", '"a#b;c.gcode"'),
]


@pytest.mark.parametrize("name,written", APP_FILE_QUOTING)
def test_a_file_name_the_app_quotes_is_stored_whole(name, written):
    printer, companion = make(job=name)
    line = "HELIX_PA_TABLE FILE=%s LANE=lane2 EXTRUDER=extruder PA=0.04500" % written
    params = klipper_extended_params(line)
    assert params["FILE"] == name
    printer.gcode.run("HELIX_PA_TABLE", **params)
    assert companion.file == name
    assert job_rows(companion) == {"lane2": {"extruder": "extruder", "k": 0.045}}


def test_a_row_changes_no_pressure_advance():
    printer, _ = make()
    gcmd = load_row(printer)
    assert printer.gcode.scripts == []
    assert gcmd.info == []


def test_rows_for_another_file_are_ignored():
    printer, companion = make()
    load_row(printer, file="other.gcode")
    assert job_rows(companion) == {}
    printer.gcode.run("CHANGE_TOOL", LANE="lane2")
    assert printer.gcode.scripts == []


def test_rows_count_once_the_job_names_their_file():
    printer, companion = make(job="")
    load_row(printer)
    assert job_rows(companion) == {}
    printer.objects["print_stats"].status["filename"] = JOB
    assert job_rows(companion) == {"lane2": {"extruder": "extruder", "k": 0.045}}


def test_a_row_for_another_file_replaces_the_table():
    printer, companion = make(state="standby")
    load_row(printer, file="first.gcode", lane="lane1", pa=0.03)
    load_row(printer, file=JOB, lane="lane2", pa=0.05)
    printer.objects["print_stats"].status["filename"] = "first.gcode"
    assert job_rows(companion) == {}
    printer.objects["print_stats"].status["filename"] = JOB
    assert list(job_rows(companion)) == ["lane2"]


def test_the_table_clears_when_the_job_ends():
    printer, companion = make()
    load_row(printer)
    companion._tick(0)
    assert list(job_rows(companion)) == ["lane2"]
    printer.objects["print_stats"].status["state"] = "complete"
    companion._tick(0)
    # The next job under the same file name must not inherit the rows.
    printer.objects["print_stats"].status["state"] = "printing"
    assert job_rows(companion) == {}


def test_a_table_loaded_before_the_job_starts_survives_until_it_ends():
    printer, companion = make(state="standby")
    load_row(printer)
    companion._tick(0)
    assert list(job_rows(companion)) == ["lane2"]


def test_clear_empties_the_table():
    printer, companion = make()
    load_row(printer)
    printer.gcode.run("HELIX_PA_TABLE", CLEAR=1)
    assert job_rows(companion) == {}


def test_an_out_of_range_k_is_refused_and_stores_nothing():
    printer, companion = make()
    with pytest.raises(GcodeError):
        load_row(printer, pa=2.5)
    assert job_rows(companion) == {}


# --- the wrapped command ----------------------------------------------------

def test_the_wrapper_calls_the_original_then_sends_the_loaded_lanes_row():
    printer, _ = make()
    load_row(printer, lane="lane2", pa=0.045)
    printer.gcode.run("CHANGE_TOOL", LANE="lane2")
    # The original ran with nothing sent yet; the row went out after it.
    assert printer.original_calls == [0]
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.04500"]


def test_the_row_is_the_lane_the_status_names_after_the_change():
    printer, _ = make()
    load_row(printer, lane="lane1", pa=0.03)
    load_row(printer, lane="lane2", pa=0.05)
    printer.gcode.run("CHANGE_TOOL", LANE="lane2")
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.05000"]


def test_the_wrapper_returns_the_originals_result():
    printer, _ = make()
    assert printer.gcode.ready_gcode_handlers["CHANGE_TOOL"](FakeGcmd(LANE="lane2")) == "done"


def test_a_lane_with_no_row_sends_nothing():
    printer, _ = make()
    load_row(printer, lane="lane3")
    printer.gcode.run("CHANGE_TOOL", LANE="lane2")
    assert printer.gcode.scripts == []


def test_no_loaded_lane_sends_nothing():
    printer, _ = make()
    load_row(printer, lane="lane2")
    printer.objects["AFC"].status["current_load"] = None
    printer.gcode.ready_gcode_handlers["CHANGE_TOOL"](FakeGcmd(LANE=None))
    assert printer.gcode.scripts == []


def test_the_originals_exception_propagates_and_no_pressure_advance_is_sent():
    printer = FakePrinter({"AFC": FakeStatusObject({"current_load": "lane1"}),
                           "print_stats": FakeStatusObject({"state": "printing",
                                                           "filename": JOB})})

    def failing(gcmd):
        raise GcodeError("lane jammed")

    printer.gcode.register_command("CHANGE_TOOL", failing)
    lane_pa.HelixLanePa(FakeConfig(printer))
    printer.handlers["klippy:ready"]()
    load_row(printer, lane="lane1")
    with pytest.raises(GcodeError, match="jammed"):
        printer.gcode.run("CHANGE_TOOL", LANE="lane1")
    assert printer.gcode.scripts == []


def test_a_failure_applying_never_fails_the_change():
    printer, _ = make()
    load_row(printer, lane="lane2")

    def broken(script):
        raise RuntimeError("queue gone")

    printer.gcode.run_script_from_command = broken
    gcmd = printer.gcode.run("CHANGE_TOOL", LANE="lane2")
    assert "could not apply" in gcmd.info[-1]


def test_a_failure_applying_at_print_start_never_fails_print_start():
    # HELIX_LANE_PA_APPLY runs inside PRINT_START: an error there would abort the print.
    printer, _ = make()
    load_row(printer, lane="lane1", extruder="no_such_extruder")

    def refused(script):
        raise GcodeError("unknown extruder")

    printer.gcode.run_script_from_command = refused
    gcmd = printer.gcode.run("HELIX_LANE_PA_APPLY")
    assert "could not apply" in gcmd.info[-1]


def test_every_registered_t_command_is_wrapped_once():
    printer, companion = make()
    load_row(printer, lane="lane1", pa=0.03)
    printer.gcode.run("T1", LANE="lane1")
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.03000"]
    # A table row rescans; the handlers must not be wrapped a second time.
    load_row(printer, lane="lane1", pa=0.03)
    printer.gcode.scripts.clear()
    printer.gcode.run("T1", LANE="lane1")
    assert len(printer.gcode.scripts) == 1


def test_a_command_registered_after_ready_is_wrapped_on_the_next_row():
    printer, _ = make()
    printer.gcode.register_command("T7", lambda gcmd: None)
    load_row(printer, lane="lane1", pa=0.03)
    printer.gcode.run("T7")
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.03000"]


def test_a_command_of_another_backend_is_left_alone():
    printer, companion = make()
    printer.gcode.register_command("MMU_CHANGE_TOOL", lambda gcmd: None)
    load_row(printer, lane="lane1")
    assert "MMU_CHANGE_TOOL" not in companion.wrapped


# --- a print of an edited copy ----------------------------------------------

# (the file the table was loaded for, what print_stats names while a copy of it
# prints). The copies are the names src/core/gcode_filename.cpp#staged_path and
# the HelixPrint plugin give them.
PRINTED_AS_A_COPY = [
    ("benchy.gcode", ".helix_temp/modified_1766300000p_benchy.gcode"),
    ("parts/benchy.gcode", ".helix_temp/modified_1766300000p_parts~sbenchy.gcode"),
    ("a~b/c.gcode", "helix_staging/modified_1766300000p_a~~b~sc.gcode"),
    ("parts/benchy.gcode", "gcodes/.helix_temp/modified_1766300000p_parts~sbenchy.gcode"),
    ("parts/long.gcode", ".helix_temp/modified_1766300000_long.gcode"),
    ("parts/benchy.gcode", ".helix_print/full/parts/benchy.gcode"),
    ("benchy.gcode", ".helix_print/benchy.gcode"),
    ("cube.3mf", ".helix_temp/modified_1766300000p_cube.3mf~p2.gcode"),
    ("cube.3mf", ".helix_temp/modified_1766300000_cube.3mf~p2.gcode"),
]

NOT_A_COPY_OF_IT = [
    ("parts/benchy.gcode", ".helix_temp/modified_1766300000p_other~sbenchy.gcode"),
    ("benchy.gcode", ".helix_temp/modified_1766300000_cube.gcode"),
    ("benchy.gcode", "parts/.helix_temp/modified_1766300000p_benchy.gcode"),
    ("benchy.gcode", ".helix_print/full/other/benchy.gcode"),
    ("benchy.gcode", "other.gcode"),
]


@pytest.mark.parametrize("file,printed", PRINTED_AS_A_COPY)
def test_a_copy_of_the_file_printing_gets_its_rows(file, printed):
    printer, companion = make(job=printed)
    load_row(printer, file=file, lane="lane2", pa=0.05)
    assert job_rows(companion) == {"lane2": {"extruder": "extruder", "k": 0.05}}
    printer.gcode.run("CHANGE_TOOL", LANE="lane2")
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.05000"]


@pytest.mark.parametrize("file,printed", NOT_A_COPY_OF_IT)
def test_a_copy_of_another_file_gets_no_rows(file, printed):
    printer, companion = make(job=printed)
    load_row(printer, file=file, lane="lane2", pa=0.05)
    assert job_rows(companion) == {}


# --- the providers ----------------------------------------------------------

@pytest.mark.parametrize("name,status,expected", [
    ("afc", {"current_load": "lane3"}, "lane3"),
    ("afc", {"current_load": None}, None),
    ("happy_hare", {"gate": 2}, "2"),
    ("happy_hare", {"gate": -1}, None),
    # The app keys a tool "T1" (tests/unit/test_lane_pa_applier.cpp pins its side).
    ("toolchanger", {"tool": "tool T1"}, "T1"),
    ("toolchanger", {"tool": None}, None),
    ("creality_cfs", {"loaded_slot": 3}, "3"),
    ("creality_cfs", {"loaded_slot": -1}, None),
    ("ace", {"current_index": 5}, "5"),
    ("ace", {"current_index": -1}, None),
])
def test_each_backend_names_its_loaded_lane(name, status, expected):
    provider = next(p for p in providers.PROVIDERS if p.name == name)
    assert provider.loaded_lane(status) == expected


def test_happy_hare_applies_the_gate_after_mmu_change_tool():
    printer = FakePrinter({"mmu": FakeStatusObject({"gate": 0}),
                           "print_stats": FakeStatusObject({"state": "printing",
                                                           "filename": JOB})})

    def change(gcmd):
        printer.objects["mmu"].status["gate"] = gcmd.get_int("TOOL")

    printer.gcode.register_command("MMU_CHANGE_TOOL", change)
    lane_pa.HelixLanePa(FakeConfig(printer))
    printer.handlers["klippy:ready"]()
    load_row(printer, lane="3", extruder="extruder", pa=0.06)
    printer.gcode.run("MMU_CHANGE_TOOL", TOOL=3)
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.06000"]


def test_cfs_commands_registered_at_box_ready_are_wrapped():
    printer = FakePrinter({"box": FakeStatusObject({"loaded_slot": 1}),
                           "print_stats": FakeStatusObject({"state": "printing",
                                                           "filename": JOB})})
    lane_pa.HelixLanePa(FakeConfig(printer))
    printer.handlers["klippy:ready"]()
    printer.gcode.register_command("T1", lambda gcmd: None)
    printer.handlers["box:ready"]()
    load_row(printer, lane="1", pa=0.07)
    printer.gcode.run("T1")
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.07000"]


def test_a_stock_creality_box_is_no_lane_backend():
    # Creality's own box module has no `loaded_slot`: nothing can say which
    # lane is in, so the companion stays unavailable and the material entry
    # applies at print start.
    printer = FakePrinter({"box": FakeStatusObject({"T1": {}, "filament": 1}),
                           "print_stats": FakeStatusObject({"state": "printing",
                                                           "filename": JOB})})
    companion = lane_pa.HelixLanePa(FakeConfig(printer))
    printer.handlers["klippy:ready"]()
    assert companion.available is False
    assert companion.get_status(0)["available"] is False
    printer.handlers["box:ready"]()
    assert companion.available is False


def test_a_box_that_names_its_slot_once_ready_becomes_available():
    printer = FakePrinter({"box": FakeStatusObject({}),
                           "print_stats": FakeStatusObject({"state": "printing",
                                                           "filename": JOB})})
    companion = lane_pa.HelixLanePa(FakeConfig(printer))
    printer.handlers["klippy:ready"]()
    assert companion.available is False
    printer.objects["box"].status["loaded_slot"] = 2
    printer.handlers["box:ready"]()
    assert companion.available is True


def test_the_loaded_row_is_the_loaded_lanes_or_nothing():
    printer, companion = make()
    load_row(printer, lane="lane2", pa=0.05)
    assert companion.get_status(0)["loaded_row"] == {}
    printer.objects["AFC"].status["current_load"] = "lane2"
    assert companion.get_status(0)["loaded_row"] == {"lane": "lane2", "extruder": "extruder",
                                                     "k": 0.05}


# --- a lane loaded with no command ------------------------------------------

def tick(printer, companion):
    companion._tick(0.0)


def test_a_runout_swap_applies_the_new_lanes_row():
    # AFC's infinite spool loads the backup lane with a Python call, not CHANGE_TOOL.
    printer, companion = make()
    load_row(printer, lane="lane1", pa=0.04)
    load_row(printer, lane="lane2", pa=0.06)
    tick(printer, companion)
    assert printer.gcode.scripts == []
    printer.objects["AFC"].status["current_load"] = "lane2"
    tick(printer, companion)
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.06000"]
    tick(printer, companion)
    assert len(printer.gcode.scripts) == 1


def test_a_backup_lane_whose_row_comes_after_the_swap_gets_it():
    # One-color job on lane1; lane2, its runout backup, has no row when the swap
    # happens. The app then sends the table again, now with lane2's row.
    printer, companion = make()
    load_row(printer, lane="lane1", pa=0.04)
    printer.gcode.run("HELIX_LANE_PA_APPLY")
    tick(printer, companion)
    printer.objects["AFC"].status["current_load"] = "lane2"
    tick(printer, companion)
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.04000"]
    printer.gcode.run("HELIX_PA_TABLE", CLEAR=1)
    load_row(printer, lane="lane2", pa=0.06)
    assert printer.gcode.scripts[-1] == "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.06000"
    # The same table sent again applies nothing more.
    printer.gcode.run("HELIX_PA_TABLE", CLEAR=1)
    load_row(printer, lane="lane2", pa=0.06)
    tick(printer, companion)
    assert len(printer.gcode.scripts) == 2


def test_a_table_sent_again_leaves_a_lane_only_seen_loaded_alone():
    # No lane command ran at the start: the job watch only recorded lane1. A
    # later full resend must not undo a K set since (Tune, a macro).
    printer, companion = make()
    load_row(printer, lane="lane1", pa=0.04)
    tick(printer, companion)
    printer.gcode.run("HELIX_PA_TABLE", CLEAR=1)
    load_row(printer, lane="lane1", pa=0.04)
    assert printer.gcode.scripts == []


def test_a_new_k_for_the_applied_lane_applies():
    printer, companion = make()
    load_row(printer, lane="lane1", pa=0.04)
    printer.gcode.run("HELIX_LANE_PA_APPLY")
    load_row(printer, lane="lane1", pa=0.05)
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.04000",
                                     "SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.05000"]


def test_a_row_for_a_lane_not_loaded_applies_nothing():
    printer, companion = make()
    load_row(printer, lane="lane1", pa=0.04)
    printer.gcode.run("HELIX_LANE_PA_APPLY")
    load_row(printer, lane="lane2", pa=0.06)
    assert len(printer.gcode.scripts) == 1


def test_a_lane_loaded_by_hand_while_paused_applies_its_row():
    printer, companion = make(state="paused")
    load_row(printer, lane="lane2", pa=0.06)
    tick(printer, companion)
    printer.objects["AFC"].status["current_load"] = "lane2"
    tick(printer, companion)
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.06000"]


def test_a_change_the_wrapper_applied_is_not_applied_again():
    printer, companion = make()
    load_row(printer, lane="lane2", pa=0.06)
    tick(printer, companion)
    printer.gcode.run("CHANGE_TOOL", LANE="lane2")
    assert len(printer.gcode.scripts) == 1
    tick(printer, companion)
    assert len(printer.gcode.scripts) == 1


def test_no_job_watch_apply_without_a_running_job():
    printer, companion = make(state="standby")
    load_row(printer, lane="lane2", pa=0.06)
    tick(printer, companion)
    printer.objects["AFC"].status["current_load"] = "lane2"
    tick(printer, companion)
    assert printer.gcode.scripts == []


# --- HELIX_LANE_PA_APPLY and availability -----------------------------------

def test_apply_sends_the_loaded_lanes_row_now():
    printer, _ = make()
    load_row(printer, lane="lane1", pa=0.04)
    printer.gcode.run("HELIX_LANE_PA_APPLY")
    assert printer.gcode.scripts == ["SET_PRESSURE_ADVANCE EXTRUDER=extruder ADVANCE=0.04000"]


def test_apply_with_no_loaded_lane_sends_nothing():
    printer, _ = make()
    printer.objects["AFC"].status["current_load"] = None
    load_row(printer, lane="lane1")
    printer.gcode.run("HELIX_LANE_PA_APPLY")
    assert printer.gcode.scripts == []


def test_an_unavailable_companion_refuses_its_commands():
    printer = FakePrinter({"print_stats": FakeStatusObject({"state": "printing",
                                                           "filename": JOB})})
    companion = lane_pa.HelixLanePa(FakeConfig(printer))
    printer.handlers["klippy:ready"]()
    assert companion.available is False
    for name, params in (("HELIX_PA_TABLE", dict(FILE=JOB, LANE="a", EXTRUDER="e", PA=0.1)),
                         ("HELIX_LANE_PA_APPLY", {})):
        with pytest.raises(GcodeError, match="unavailable: no lane backend"):
            printer.gcode.run(name, **params)
    assert companion.get_status(0)["job_rows"] == {}


def test_a_ready_callback_never_raises():
    class Hostile(FakePrinter):
        def lookup_object(self, name, default=None):
            if name in ("AFC",):
                raise RuntimeError("shape changed")
            return super().lookup_object(name, default)

    printer = Hostile({})
    companion = lane_pa.HelixLanePa(FakeConfig(printer))
    printer.handlers["klippy:ready"]()
    assert companion.available is False
    assert "setup failed" in companion.reason
