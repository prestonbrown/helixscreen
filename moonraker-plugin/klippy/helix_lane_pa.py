# Apply a lane's pressure advance in step with the G-code file.
#
# HELIX_PA_TABLE FILE= LANE= EXTRUDER= PA=   store one row of the job's table
# HELIX_PA_TABLE CLEAR=1                     empty the table
#     Storing a row moves nothing and changes no pressure advance, so it is
#     safe while a job runs. Rows count only while print_stats names FILE (or
#     a copy of it an edited start prints, see printed_original()), and
#     the table clears when the job ends or a row names another file.
# HELIX_LANE_PA_APPLY                        send the loaded lane's row now
#
# The backend's lane-change command (helix_lane_pa_providers.py) is wrapped
# the way rename_existing wraps a command: the original runs first, then,
# inside the same command, SET_PRESSURE_ADVANCE EXTRUDER= ADVANCE= goes out for
# the lane the backend's status now names. The file's next line runs after
# that, so the value lands between the change and the new color's first move.
# A lane a backend loads with no command (a runout swap, a load by hand while
# paused) is caught by the job watch within JOB_POLL_S and gets its row then.
# status `job_rows` holds the rows that apply to the running job, and
# `loaded_row` the row of the lane loaded now ({} when it has none).
#
# Installed and kept current by the HelixPrint Moonraker plugin.
#
# This file may be distributed under the terms of the GNU GPLv3 license.
import logging
import re

try:
    from . import helix_lane_pa_providers as providers
except ImportError:
    import helix_lane_pa_providers as providers

VERSION = 1
MAX_K = 2.0
ACTIVE_JOB_STATES = ("printing", "paused")
JOB_POLL_S = 2.0


# A start the app or the HelixPrint plugin edits prints from a copy, so
# print_stats names the copy, not the FILE the table was loaded for. The
# shapes, as src/core/gcode_filename.cpp#parse_rewrite reads them:
#   [gcodes/]<staging>/modified_<ts>p_<escaped path>[~p<plate>.gcode]
#       the whole gcodes-relative path, '~' written "~~" and '/' "~s"
#   [gcodes/]<staging>/modified_<ts>_<file name>[~p<plate>.gcode]
#       the file name alone
#   .helix_print/full/<path>    the whole path, through the plugin's link
#   .helix_print/<file name>    the file name alone
STAGING_DIRS = (".helix_temp", "helix_staging")
LINK_DIR = ".helix_print"
_STAGED = re.compile(r"(?:gcodes/)?(?:%s)/modified_\d+(p?)_(.+)"
                     % "|".join(re.escape(d) for d in STAGING_DIRS))
_PLATE = re.compile(r"~p\d+\.gcode")
_PLATED = re.compile(r"(.+)~p\d+\.gcode")


def _unescape(name):
    """The escaped path, ending at a plate suffix."""
    out, i = [], 0
    while i < len(name):
        if name[i] == "~" and i + 1 < len(name):
            if name[i + 1] == "p" and _PLATE.fullmatch(name, i):
                break
            out.append("/" if name[i + 1] == "s" else name[i + 1])
            i += 2
        else:
            out.append(name[i])
            i += 1
    return "".join(out)


def printed_original(filename):
    """(the original's name, whether it is its whole gcodes-relative path)
    for a copy print_stats names; None for a file printed as itself."""
    prefix = LINK_DIR + "/"
    if filename.startswith(prefix + "full/") and len(filename) > len(prefix) + 5:
        return filename[len(prefix) + 5:], True
    if filename.startswith(prefix) and len(filename) > len(prefix):
        return filename[len(prefix):], False
    staged = _STAGED.fullmatch(filename)
    if staged is None:
        return None
    name = staged.group(2)
    if staged.group(1) == "p":
        return _unescape(name), True
    plated = _PLATED.fullmatch(name)
    return (plated.group(1) if plated else name), False


def names_file(printed, file):
    """Whether the file print_stats names is a print of the table's FILE."""
    if not printed or not file:
        return False
    if printed == file:
        return True
    original = printed_original(printed)
    if original is None:
        return False
    name, whole_path = original
    return name == file if whole_path else name == file.rsplit("/", 1)[-1]


class HelixLanePa:
    def __init__(self, config):
        self.printer = config.get_printer()
        self.reactor = self.printer.get_reactor()
        self.gcode = self.printer.lookup_object("gcode")
        self.available, self.reason = False, "not ready"
        self.active = []
        self.wrapped = {}
        self.file = None
        self.rows = {}
        self.job_seen = False
        # provider name -> the lane last seen loaded while the job had rows
        self.followed = {}
        # provider name -> (lane, K) last applied for the job
        self.applied = {}
        # provider name -> a lane loaded by a change that found no row for it
        self.awaiting = {}
        self.printer.register_event_handler("klippy:ready", self._ready)
        for event in sorted({e for p in providers.PROVIDERS for e in p.events}):
            self.printer.register_event_handler(event, self._backend_ready)
        self.gcode.register_command(
            "HELIX_PA_TABLE", self.cmd_HELIX_PA_TABLE,
            desc="Store one lane's pressure advance for the running job")
        self.gcode.register_command(
            "HELIX_LANE_PA_APPLY", self.cmd_HELIX_LANE_PA_APPLY,
            desc="Apply the loaded lane's stored pressure advance now")
        self.gcode.register_command(
            "_HELIX_LANE_PA_FOLLOW", self.cmd__HELIX_LANE_PA_FOLLOW,
            desc="Apply the row of a lane loaded without a lane-change command")

    # A missing or differently shaped backend leaves the commands refusing
    # with a reason; it must never fail Klipper's ready callback.
    def _ready(self):
        try:
            self.available, self.reason = self._setup()
        except Exception as e:
            logging.exception("helix_lane_pa: setup failed")
            self.available, self.reason = False, "setup failed: %s" % (e,)
        try:
            self.reactor.register_timer(self._tick, self.reactor.NOW)
        except Exception:
            logging.exception("helix_lane_pa: job watch not started")

    def _setup(self):
        self._find_providers()
        if not self.active:
            return False, "no lane backend whose status names the loaded lane"
        self._rescan()
        return True, None

    def _find_providers(self):
        """The providers whose backend is here and whose status carries the
        field naming the loaded lane: stock Creality firmware has a `box`
        object too, without `loaded_slot`."""
        self.active = [p for p in providers.PROVIDERS if p.reads(self._status_of(p))]

    def _status_of(self, provider):
        obj = self.printer.lookup_object(provider.status_object, None)
        if obj is None or not hasattr(obj, "get_status"):
            return None
        return obj.get_status(self.reactor.monotonic())

    def _backend_ready(self, *_):
        """A backend that finished starting may name its loaded lane now."""
        try:
            if not self.active:
                self._find_providers()
                if self.active:
                    self.available, self.reason = True, None
        except Exception:
            logging.exception("helix_lane_pa: provider check failed")
        self._rescan()

    def _rescan(self, *_):
        """Wrap every lane-change command the active backends have registered
        by now. Commands a backend registers later (per-tool T<n>) are picked
        up on its event and whenever a table row is stored."""
        try:
            handlers = self.gcode.ready_gcode_handlers
            for name in sorted(handlers):
                provider = next((p for p in self.active if p.matches(name)), None)
                if provider is None or getattr(handlers[name], "helix_lane_pa", False):
                    continue
                self._wrap(name, provider)
        except Exception:
            logging.exception("helix_lane_pa: wrapping lane-change commands failed")

    def _wrap(self, name, provider):
        help_text = getattr(self.gcode, "gcode_help", {}).get(name)
        original = self.gcode.register_command(name, None)
        if original is None:
            return

        def wrapped(gcmd):
            result = original(gcmd)
            self._apply_loaded(gcmd, provider)
            return result

        wrapped.helix_lane_pa = True
        self.gcode.register_command(name, wrapped, desc=help_text)
        self.wrapped[name] = provider.name

    def get_status(self, eventtime):
        try:
            rows = self._job_rows()
            loaded = self._loaded_row()
        except Exception:
            rows, loaded = {}, {}
        return {"version": VERSION, "available": self.available, "reason": self.reason,
                "file": self.file, "job_rows": rows, "loaded_row": loaded,
                "wrapped": sorted(self.wrapped)}

    # --- the table ----------------------------------------------------------

    def _print_stats(self):
        stats = self.printer.lookup_object("print_stats", None)
        if stats is None or not hasattr(stats, "get_status"):
            return "", None
        status = stats.get_status(self.reactor.monotonic())
        return status.get("state", ""), status.get("filename")

    def _job_rows(self):
        """The stored rows, only while print_stats names their file."""
        _, filename = self._print_stats()
        if not names_file(filename, self.file):
            return {}
        return {lane: dict(row) for lane, row in self.rows.items()}

    def _clear(self):
        """Empty the table. What the job has loaded and applied is kept, so a
        table sent again mid-print picks up where the old one left off."""
        self.file = None
        self.rows = {}

    def _end_job(self):
        self._clear()
        self.followed = {}
        self.applied = {}
        self.awaiting = {}

    def _note_job(self):
        """Clear the table once a job that was running is over. A table
        loaded for a job that has not started yet stays."""
        state, _ = self._print_stats()
        if state in ACTIVE_JOB_STATES:
            self.job_seen = True
        elif self.job_seen:
            self.job_seen = False
            self._end_job()

    def _tick(self, eventtime):
        try:
            self._note_job()
            self._follow_lanes()
        except Exception:
            logging.exception("helix_lane_pa: job watch failed")
        return eventtime + JOB_POLL_S

    def _lane_moved(self):
        """Whether a backend's loaded lane differs from the last one seen
        while the job had rows. The first look of a job is only recorded."""
        if not self.job_seen or not self._job_rows():
            return False
        moved = False
        for provider in self.active:
            lane = self._loaded_lane(provider)
            if provider.name not in self.followed:
                self.followed[provider.name] = lane
            elif lane != self.followed[provider.name]:
                moved = True
        return moved

    def _follow_lanes(self):
        """A lane loaded without a wrapped command (an AFC or Happy Hare
        runout swap, a load by hand while paused) gets its row too. The
        check is made again inside the command, once G-code is free, so it
        reads the lane the swap settled on."""
        if self._lane_moved():
            self.gcode.run_script("_HELIX_LANE_PA_FOLLOW")

    def cmd__HELIX_LANE_PA_FOLLOW(self, gcmd):
        if not self.available:
            return
        for provider in self.active:
            if provider.name in self.followed \
                    and self._loaded_lane(provider) != self.followed[provider.name]:
                self._apply_loaded(gcmd, provider)

    def _require(self, gcmd, command):
        if not self.available:
            raise gcmd.error("%s: unavailable: %s" % (command, self.reason))

    def cmd_HELIX_PA_TABLE(self, gcmd):
        self._require(gcmd, "HELIX_PA_TABLE")
        self._note_job()
        if gcmd.get_int("CLEAR", 0):
            self._clear()
            return
        file = gcmd.get("FILE", "")
        lane = gcmd.get("LANE", "")
        extruder = gcmd.get("EXTRUDER", "")
        if not (file and lane and extruder):
            raise gcmd.error("HELIX_PA_TABLE: FILE, LANE and EXTRUDER are required")
        k = gcmd.get_float("PA", minval=0., maxval=MAX_K)
        if file != self.file:
            self._clear()
            self.file = file
        self.rows[lane] = {"extruder": extruder, "k": k}
        self._rescan()
        self._apply_arrived(gcmd, lane)

    def _apply_arrived(self, gcmd, lane):
        """A row that arrives for the loaded lane of a running job applies at
        once in two cases only: a change loaded that lane and found no row
        for it, or the lane's row was applied and its K is new. A lane only
        seen loaded keeps whatever set the K since, a Tune edit or a macro."""
        if not self.job_seen:
            return
        row = self._job_rows().get(lane)
        if row is None:
            return
        for provider in self.active:
            if self._loaded_lane(provider) != lane:
                continue
            applied = self.applied.get(provider.name)
            waiting = self.awaiting.get(provider.name) == lane
            edited = applied is not None and applied[0] == lane and applied[1] != row["k"]
            if waiting or edited:
                self._apply_loaded(gcmd, provider)

    # --- applying -----------------------------------------------------------

    def _loaded_lane(self, provider):
        return provider.loaded_lane(self._status_of(provider))

    def _loaded_row(self):
        """The loaded lane's row for the running job, or {} when it has none."""
        rows = self._job_rows()
        if not rows:
            return {}
        for provider in self.active:
            lane = self._loaded_lane(provider)
            if lane is not None and lane in rows:
                return dict(rows[lane], lane=lane)
        return {}

    def _apply_loaded(self, gcmd, provider):
        """The loaded lane's row, if the job has one; whether one went out.
        It runs after a change and inside PRINT_START, so nothing here may
        fail the command it runs in."""
        try:
            return self._send_row(gcmd, provider)
        except Exception:
            logging.exception("helix_lane_pa: could not apply the loaded lane's value")
            try:
                gcmd.respond_info("HELIX_LANE_PA: could not apply the loaded lane's value")
            except Exception:
                pass
            return True

    def _send_row(self, gcmd, provider):
        rows = self._job_rows()
        lane = self._loaded_lane(provider)
        if not rows:
            # A print started outside HelixScreen can change lanes before the
            # app has sent the table: the lane's row applies when it arrives.
            if self._print_stats()[0] in ACTIVE_JOB_STATES:
                self.awaiting[provider.name] = lane
            return False
        self.followed[provider.name] = lane
        row = rows.get(lane) if lane is not None else None
        if row is None:
            self.awaiting[provider.name] = lane
            return False
        self.awaiting.pop(provider.name, None)
        self.gcode.run_script_from_command(
            "SET_PRESSURE_ADVANCE EXTRUDER=%s ADVANCE=%.5f" % (row["extruder"], row["k"]))
        self.applied[provider.name] = (lane, row["k"])
        gcmd.respond_info("HELIX_LANE_PA: lane %s ADVANCE=%.5f" % (lane, row["k"]))
        return True

    def cmd_HELIX_LANE_PA_APPLY(self, gcmd):
        self._require(gcmd, "HELIX_LANE_PA_APPLY")
        self._note_job()
        for provider in self.active:
            if self._apply_loaded(gcmd, provider):
                return


def load_config(config):
    return HelixLanePa(config)
