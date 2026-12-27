# SPDX-License-Identifier: GPL-3.0-or-later
"""
Power-loss recovery: where to resume
(docs/devel/POWER_LOSS_RECOVERY.md, "Where it resumes").

The snapshot says how far Klipper had read (file_position, the dispatch head)
and where the nozzle was (motion_report.live_position). Between them lie up to
a few seconds of queued moves. This module scans the file up to the head from
the nearest layer checkpoint, walks the window of lines back from the head by
the measured extruder lead to the line that was executing, checks it against
the nozzle's XY, then moves forward by resume_skip_fraction of a save interval,
because the nozzle kept going for up to one interval after the snapshot. When
the walk finds nothing it falls back to the start of the next layer.

Kalico's bleeding edge splits the extruder position into an X, a Y and a Z
share and publishes only the X share as live_position's E, so no lead can be
measured there. locate_by_x_share() finds the line from two saves instead.

Klipper drops the moves of an excluded object, so the walk leaves them out,
and the nozzle is never sent to stand on one.

Pure: no Moonraker imports. Python 3.8, stdlib only.
"""

from __future__ import annotations

import math
import threading
from typing import BinaryIO, List, NamedTuple, Optional, Sequence, Set, Tuple

import helix_gcode_reader
from helix_gcode_reader import LineRecord, ModalState, ScanResult, scan_to_offset

# The executing line's XY path must pass this close to the nozzle.
MATCH_TOL_MM = 0.5

# Mesh compensation and Z-hop separate the line's Z from the nozzle's.
Z_TOL_MM = 2.0

# Extruder positions closer than this are the same position.
E_TOL_MM = 1e-3

# live_position is computed from the queued move itself, so a nozzle on a line
# is on it this exactly. Parallel walls are further apart.
ON_PATH_TOL_MM = 0.05

# A head this close to a predicted position is at it.
SKEW_TOL_MM = 1e-4

# A nozzle this close to a line's Z, mesh compensation taken off, is at that
# height and not a layer away.
SAME_Z_TOL_MM = 0.05

# Plastic up to this much above the nozzle meets the nozzle itself, not the
# wider head around it.
TALLER_MM = 1.0


class ResumePoint(NamedTuple):
    offset: int  # byte offset of the first line to print, at a line boundary
    state: Optional[ModalState]  # modal state just before that line
    method: str  # "measured" | "layer_start"
    retrace_estimate_mm: float  # printed again: from the resume line's start to the skip target
    skip_estimate_mm: float  # assumed printed after the snapshot: from the nozzle to the skip target
    warnings: List[str]
    # Where the part the print goes on with is known to have plastic, and how
    # high: (x, y, z) in the G-code frame. None when nothing proves such a spot.
    touch: Optional[Tuple[float, float, float]] = None
    # The top (G-code Z) of the tallest thing printed so far, when the head
    # could hit it at the resume line's height: a file that prints its objects
    # one at a time leaves finished ones standing. None when nothing is taller.
    tallest: Optional[float] = None


# --------------------------------------------------------------------------
# Scanning to the head
# --------------------------------------------------------------------------


def scan_for_resume(stream: BinaryIO, file_position: int, index_path: Optional[str],
                    identity: Optional[dict],
                    cancel: Optional[threading.Event] = None) -> ScanResult:
    """Scan to file_position, and through the one line starting there, from
    the last layer checkpoint that leaves a full window behind the head, else
    byte 0.

    The line executing at the snapshot can lie in the layer before the head's:
    a layer-change save is taken as SET_PRINT_STATS_INFO is read, seconds of
    queued moves ahead of the nozzle. A checkpoint closer to the head than a
    window would cut that line out of the window. Without a checkpoint a full
    window back, the head is within a window of the file's first layer, so
    byte 0 costs at most that much more.

    Klipper's toolhead.position includes a move that is still blocked in the
    full lookahead queue while virtual_sdcard.file_position has not passed
    its line yet; align_head() decides whether that line belongs to the head.
    """
    stream.seek(file_position)
    in_flight = stream.readline()
    end = file_position + len(in_flight) if in_flight.endswith(b"\n") else file_position
    start = None
    if index_path is not None and identity is not None:
        begin = file_position - helix_gcode_reader.WINDOW_BYTES
        summary = helix_gcode_reader.read_layer_index(index_path, identity, max_offset=begin)
        if summary is not None:
            start = summary.at_or_before
    if start is None:
        return scan_to_offset(stream, end, cancel=cancel)
    return scan_to_offset(stream, end, start.offset, start.state, cancel=cancel)


def align_head(scan: ScanResult, file_position: int, toolhead_pos: Sequence[float],
               gcode_offset: Sequence[float] = (0.0, 0.0, 0.0, 0.0)) -> ScanResult:
    """Keep the in-flight line (the one at file_position) in the window when
    toolhead.position is its end, drop it when toolhead.position is still its
    start. Decided by XY; a line with no XY change stays."""
    window = scan.window
    if not window or window[-1].offset < file_position:
        return scan
    last = window[-1]
    head = scan.state_at_head
    nozzle = (toolhead_pos[0] - (gcode_offset[0] - head.homing_position[0]),
              toolhead_pos[1] - (gcode_offset[1] - head.homing_position[1]))
    to_end = math.hypot(nozzle[0] - last.end_xy[0], nozzle[1] - last.end_xy[1])
    to_start = math.hypot(nozzle[0] - last.start_xy[0], nozzle[1] - last.start_xy[1])
    if to_end <= to_start:
        return scan
    return scan._replace(window=window[:-1])


def state_before(stream: BinaryIO, scan: ScanResult, offset: int) -> ModalState:
    """The modal state just before the line at `offset`, by rescanning from
    the nearest layer start at or before it (byte 0 when there is none)."""
    starts = [(o, st) for o, st in scan.layer_starts.values() if o <= offset]
    if starts:
        o, st = max(starts, key=lambda e: e[0])
        return scan_to_offset(stream, offset, o, st).state_at_head
    return scan_to_offset(stream, offset).state_at_head


# --------------------------------------------------------------------------
# Skew correction
# --------------------------------------------------------------------------

Skew = Tuple[float, float, float]  # skew_correction's xy, xz and yz factors


def _skewed(p: Sequence[float], skew: Skew) -> Tuple[float, float]:
    """The XY skew_correction sends a move to `p` to (skew_correction.py calc_skew)."""
    xy, xz, yz = skew
    return p[0] - p[1] * xy - p[2] * (xz - xy * yz), p[1] - p[2] * yz


def skew_applied(snapshot: dict, skew: Optional[Skew]) -> Optional[bool]:
    """Whether the snapshot's moves were corrected, by where the head was sent:
    to the G-code position itself, or to where `skew` puts it. None when it was
    at neither, as in the middle of a move bed_mesh split or over an excluded
    object, or when `skew` is unknown. The profile's name does not tell:
    SET_SKEW CLEAR=1 leaves it standing."""
    head, gcode = snapshot.get("toolhead_pos"), snapshot.get("gcode_pos")
    if not head or not gcode:
        return None
    if skew is not None and not any(skew):
        return True  # loading it is the same as clearing
    offset = snapshot.get("gcode_offset") or (0.0, 0.0, 0.0)
    asked = [gcode[i] + offset[i] for i in range(3)]
    plain = math.hypot(head[0] - asked[0], head[1] - asked[1]) <= SKEW_TOL_MM
    if skew is None:
        return False if plain else None
    x, y = _skewed(asked, skew)
    corrected = math.hypot(head[0] - x, head[1] - y) <= SKEW_TOL_MM
    return corrected if corrected != plain else None


def unskewed(snapshot: dict, skew: Optional[Skew]) -> dict:
    """The snapshot with its measured positions in the file's frame."""
    if skew is None:
        return snapshot
    xy, xz, yz = skew
    out = dict(snapshot)
    for key in ("toolhead_pos", "live_pos", "prev_live"):
        p = snapshot.get(key)
        if p:
            out[key] = [p[0] + p[1] * xy + p[2] * xz, p[1] + p[2] * yz] + list(p[2:])
    return out


# --------------------------------------------------------------------------
# Geometry
# --------------------------------------------------------------------------


def _seg_closest(p: Tuple[float, float], a: Tuple[float, float],
                 b: Tuple[float, float]) -> Tuple[float, float]:
    """(distance from p to segment ab, fraction along ab of the closest point)."""
    dx, dy = b[0] - a[0], b[1] - a[1]
    length2 = dx * dx + dy * dy
    if length2 == 0.0:
        return math.hypot(p[0] - a[0], p[1] - a[1]), 0.0
    t = max(0.0, min(1.0, ((p[0] - a[0]) * dx + (p[1] - a[1]) * dy) / length2))
    return math.hypot(p[0] - (a[0] + t * dx), p[1] - (a[1] + t * dy)), t


def _arc_sweep(rec: LineRecord) -> Tuple[float, float, float]:
    """(radius, start angle, signed sweep) of an I/J arc; a full circle when
    the endpoints meet."""
    cx, cy = rec.arc_center
    r = math.hypot(rec.start_xy[0] - cx, rec.start_xy[1] - cy)
    a0 = math.atan2(rec.start_xy[1] - cy, rec.start_xy[0] - cx)
    a1 = math.atan2(rec.end_xy[1] - cy, rec.end_xy[0] - cx)
    sweep = a1 - a0
    if rec.arc_cw:
        if sweep >= 0.0:
            sweep -= 2.0 * math.pi
    elif sweep <= 0.0:
        sweep += 2.0 * math.pi
    return r, a0, sweep


def _closest(rec: LineRecord, p: Tuple[float, float]) -> Tuple[float, float]:
    """(distance from p to the line's XY path, fraction along it)."""
    if rec.is_arc and rec.arc_center is not None:
        r, a0, sweep = _arc_sweep(rec)
        if r == 0.0:
            return _seg_closest(p, rec.start_xy, rec.end_xy)
        cx, cy = rec.arc_center
        ang = math.atan2(p[1] - cy, p[0] - cx) - a0
        # angle of p measured in the sweep's direction, in [0, 2pi)
        rel = (ang if sweep > 0 else -ang) % (2.0 * math.pi)
        span = abs(sweep)
        if rel <= span:
            return abs(math.hypot(p[0] - cx, p[1] - cy) - r), rel / span
        d0 = math.hypot(p[0] - rec.start_xy[0], p[1] - rec.start_xy[1])
        d1 = math.hypot(p[0] - rec.end_xy[0], p[1] - rec.end_xy[1])
        return (d0, 0.0) if d0 <= d1 else (d1, 1.0)
    return _seg_closest(p, rec.start_xy, rec.end_xy)


def path_length(rec: LineRecord) -> float:
    if rec.is_arc and rec.arc_center is not None:
        r, _, sweep = _arc_sweep(rec)
        return abs(r * sweep)
    return math.hypot(rec.end_xy[0] - rec.start_xy[0], rec.end_xy[1] - rec.start_xy[1])


# --------------------------------------------------------------------------
# The walk
# --------------------------------------------------------------------------


def _is_excluded(name: Optional[str], keys: Set[str]) -> bool:
    return bool(name) and helix_gcode_reader.object_key(name) in keys


def _excluded_keys(excluded: Sequence[str]) -> Set[str]:
    return {helix_gcode_reader.object_key(e) for e in excluded}


def as_run(scan: ScanResult, excluded: Sequence[str]) -> ScanResult:
    """The scan with its window reduced to the lines Klipper ran:
    exclude_object drops every move of an excluded object, so the first line
    after one starts where the last line before it ended."""
    keys = _excluded_keys(excluded)
    if not keys:
        return scan
    out = []  # type: List[LineRecord]
    gap = False
    for rec in scan.window:
        if _is_excluded(rec.object, keys):
            gap = True
            continue
        if gap and out and not rec.is_arc:
            rec = rec._replace(start_xy=out[-1].end_xy)
        gap = False
        out.append(rec)
    return scan._replace(window=out)


class ExecutedLine(NamedTuple):
    index: int  # into scan.window
    fraction: float  # how far along the line the nozzle was


def _scale_and_shift(scan: ScanResult, extrude_factor: float,
                     gcode_offset: Sequence[float]) -> Tuple[float, List[float]]:
    """(runtime / file extrude factor, runtime minus file gcode offset)."""
    head = scan.state_at_head
    scale = extrude_factor / head.extrude_factor if extrude_factor and head.extrude_factor else 1.0
    return scale, [gcode_offset[i] - head.homing_position[i] for i in range(3)]


def locate_executed_line(scan: ScanResult, toolhead_pos: Sequence[float],
                         live_pos: Sequence[float], extrude_factor: float,
                         retract_length: float,
                         gcode_offset: Sequence[float] = (0.0, 0.0, 0.0, 0.0),
                         ) -> Optional[ExecutedLine]:
    """The window line the nozzle was on at the snapshot, or None.

    Walks back from the head subtracting each line's toolhead-E change
    (firmware retracts count retract_length) until it reaches live_pos.e;
    lines with no E change are matched by XY. A candidate counts only when its
    XY path passes within MATCH_TOL_MM of the nozzle and its Z within Z_TOL_MM.
    Lines record the file's own frame, so the runtime gcode offset not set by
    the file is taken off the nozzle position first.
    """
    window = scan.window
    if not window:
        return None
    scale, shift = _scale_and_shift(scan, extrude_factor, gcode_offset)
    nozzle = (live_pos[0] - shift[0], live_pos[1] - shift[1])
    nozzle_z = live_pos[2] - shift[2]
    live_e = live_pos[3]
    e_end = toolhead_pos[3]
    for i in range(len(window) - 1, -1, -1):
        rec = window[i]
        de = rec.toolhead_de * scale + rec.retract * retract_length
        e_start = e_end - de
        if abs(de) > E_TOL_MM:
            hit = min(e_start, e_end) - E_TOL_MM <= live_e <= max(e_start, e_end) + E_TOL_MM
        else:
            hit = abs(e_end - live_e) <= E_TOL_MM
        if hit and abs(rec.z - nozzle_z) <= Z_TOL_MM:
            dist, frac = _closest(rec, nozzle)
            if dist <= MATCH_TOL_MM:
                return ExecutedLine(i, frac)
        e_end = e_start
    return None


def _x_share(rec: LineRecord, fraction: float) -> float:
    """How much of the line's E change, up to `fraction` of it, Kalico's
    bleeding edge books on X (kinematics/extruder.py process_move): the square
    of the move direction's X part. A move with no XY path books none."""
    if rec.is_arc and rec.arc_center is not None:
        _, a0, sweep = _arc_sweep(rec)
        turned = sweep * fraction
        if turned == 0.0:
            return 0.0
        mean = 0.5 - (math.sin(2 * (a0 + turned)) - math.sin(2 * a0)) / (4.0 * turned)
        return rec.toolhead_de * fraction * mean
    dx, dy = rec.end_xy[0] - rec.start_xy[0], rec.end_xy[1] - rec.start_xy[1]
    length2 = dx * dx + dy * dy
    return rec.toolhead_de * fraction * dx * dx / length2 if length2 else 0.0


def locate_by_x_share(scan: ScanResult, prev_live: Sequence[float], live_pos: Sequence[float],
                      extrude_factor: float,
                      gcode_offset: Sequence[float] = (0.0, 0.0, 0.0, 0.0),
                      mesh_z: float = 0.0) -> Optional[ExecutedLine]:
    """The window line the nozzle was on when live_position's E is the X share
    alone, or None.

    The share's zero is unknown, but between two saves it grows by exactly the
    X shares of the path in between. So: every line through the nozzle's XY at
    its height, paired with every earlier line through the XY of the save
    before, and the pair whose path explains the growth. Two places that both
    explain it are no answer."""
    window = scan.window
    scale, shift = _scale_and_shift(scan, extrude_factor, gcode_offset)
    now = (live_pos[0] - shift[0], live_pos[1] - shift[1])
    before = (prev_live[0] - shift[0], prev_live[1] - shift[1])
    z = live_pos[2] - shift[2] - mesh_z
    grown = live_pos[3] - prev_live[3]
    share = travelled = 0.0
    starts = []  # type: List[float]
    found = []  # type: List[Tuple[float, ExecutedLine]]
    for i, rec in enumerate(window):
        dist, frac = _closest(rec, before)
        if dist <= ON_PATH_TOL_MM:
            starts.append(share + _x_share(rec, frac) * scale)
        dist, frac = _closest(rec, now)
        if dist <= ON_PATH_TOL_MM and abs(rec.z - z) <= SAME_Z_TOL_MM:
            here = share + _x_share(rec, frac) * scale
            if any(abs(here - s - grown) <= E_TOL_MM for s in starts):
                found.append((travelled + path_length(rec) * frac, ExecutedLine(i, frac)))
        share += _x_share(rec, 1.0) * scale
        travelled += path_length(rec)
    # The end of one line and the start of the next are one place.
    if not found or found[-1][0] - found[0][0] > 2 * ON_PATH_TOL_MM:
        return None
    return found[-1][1]


def _last_printed(window: Sequence[LineRecord], keys: Set[str]) -> Optional[LineRecord]:
    for rec in reversed(window):
        if rec.toolhead_de > 0.0 and path_length(rec) > 0.0 \
                and not _is_excluded(rec.object, keys):
            return rec
    return None


def _touch_line(run: ScanResult, executed: Optional[ExecutedLine], keys: Set[str],
                file_position: Optional[int], toolhead_pos: Sequence[float], live_pos: Sequence[float],
                gcode_offset: Sequence[float], mesh_z: float) -> Optional[LineRecord]:
    """The last line known to have been printed, on something that keeps
    printing: its start has plastic, and nothing is on top of it. What was
    merely queued does not count, because a line that was never printed would
    put the height reference a layer off."""
    window = run.window
    if executed is not None:
        return _last_printed(window[:executed.index + 1], keys)
    if all(abs(toolhead_pos[i] - live_pos[i]) <= ON_PATH_TOL_MM for i in range(3)):
        # The queue was empty: every line read had run.
        return _last_printed([r for r in window
                              if file_position is None or r.offset < file_position], keys)
    _, shift = _scale_and_shift(run, 1.0, gcode_offset)
    nozzle = (live_pos[0] - shift[0], live_pos[1] - shift[1])
    z = live_pos[2] - shift[2] - mesh_z
    through = [r for r in window if path_length(r) > 0.0 and abs(r.z - z) <= SAME_Z_TOL_MM
               and _closest(r, nozzle)[0] <= ON_PATH_TOL_MM]
    # A travel through the same spot could have come before the plastic did.
    if not through or any(r.toolhead_de <= 0.0 for r in through):
        return None
    # The nozzle was on one of these. Whichever it was, the first had started.
    return through[0]


def _feed(rec: LineRecord, speed_factor: float, max_velocity: float) -> float:
    v = rec.speed * (speed_factor if speed_factor > 0 else 1.0)
    if max_velocity > 0:
        v = min(v, max_velocity)
    return max(v, 1e-3)


def advance_by_time(scan: ScanResult, executed: ExecutedLine, seconds: float,
                    speed_factor: float, max_velocity: float) -> Tuple[int, float, float]:
    """Move forward from the executing point by `seconds` of motion at each
    line's feedrate. Returns (window index of the line to resume at,
    retrace_estimate_mm, skip_estimate_mm). Resuming at the start of the
    line the target falls in re-traces rather than leaves a gap."""
    window = scan.window
    i = executed.index
    length = path_length(window[i])
    remaining = length * (1.0 - executed.fraction)
    budget = max(0.0, seconds)
    skipped = 0.0
    run = remaining / _feed(window[i], speed_factor, max_velocity)
    if budget <= run:
        travelled = budget * _feed(window[i], speed_factor, max_velocity)
        return i, length * executed.fraction + travelled, travelled
    budget -= run
    skipped += remaining
    for j in range(i + 1, len(window)):
        seg = path_length(window[j])
        t = seg / _feed(window[j], speed_factor, max_velocity)
        if budget <= t:
            travelled = budget * _feed(window[j], speed_factor, max_velocity)
            return j, travelled, skipped + travelled
        budget -= t
        skipped += seg
    last = len(window) - 1
    return last, path_length(window[last]), skipped


class _NextLayerFound(Exception):
    pass


def next_layer_start(stream: BinaryIO, scan: ScanResult, layer: Optional[int],
                     cancel: Optional[threading.Event] = None) -> Optional[ResumePoint]:
    """The start of the layer after `layer` (the snapshot's, else the one at
    the head), read on past the head when the scan has not reached it.

    The fallback when the executed line cannot be found: the rest of the
    current layer is skipped, a cosmetic gap, rather than the layer printed
    again over its own plastic at the same Z, a collision. None on the last
    layer or when the file has no layer markers.
    """
    current = layer if layer is not None else scan.state_at_head.layer
    if current is None:
        return None
    later = sorted((offset, n, state) for n, (offset, state) in scan.layer_starts.items()
                   if n > current)
    if later:
        offset, _, state = later[0]
        return ResumePoint(offset, state, "layer_start", 0.0, 0.0, ["layer_start"])
    found = []

    # The scan has seen no later layer, so the first start past the head is
    # the next one.
    def on_layer(n: int, offset: int, state: ModalState) -> None:
        found.append((offset, state))
        raise _NextLayerFound()

    stream.seek(0, 2)
    end = stream.tell()
    try:
        scan_to_offset(stream, end, scan.offset, scan.state_at_head, cancel=cancel,
                       on_layer_start=on_layer)
    except _NextLayerFound:
        pass
    if not found:
        return None
    offset, state = found[0]
    return ResumePoint(offset, state, "layer_start", 0.0, 0.0, ["layer_start"])


def resume_point(stream: BinaryIO, scan: ScanResult, snapshot: dict,
                 skip_fraction: float, save_interval_s: float,
                 mesh_z: float = 0.0) -> Optional[ResumePoint]:
    """The resume point for a snapshot: measured when a walk converges,
    else the next layer's start. None when neither is found. `mesh_z` is the
    bed mesh's adjustment at the nozzle."""
    toolhead = snapshot.get("toolhead_pos")
    live = snapshot.get("live_pos")
    limits = snapshot.get("limits") or {}
    retraction = snapshot.get("retraction") or {}
    offset = snapshot.get("gcode_offset") or (0.0, 0.0, 0.0, 0.0)
    factor = snapshot.get("extrude_factor") or 1.0
    position = snapshot.get("file_position")
    excluded = snapshot.get("excluded") or []
    executed = None
    touch = None
    run = queued = scan
    if toolhead and isinstance(position, int):
        queued = align_head(scan, position, toolhead, offset)
    if toolhead and live:
        # An object excluded a moment ago still had lines in the queue, and
        # those ran: every line is the second reading of the window.
        ran = as_run(queued, excluded)
        for run in ([ran, queued] if excluded else [ran]):
            executed = locate_executed_line(run, toolhead, live, factor,
                                            retraction.get("length") or 0.0, offset)
            if executed is None and snapshot.get("prev_live"):
                executed = locate_by_x_share(run, snapshot["prev_live"], live, factor, offset,
                                             mesh_z)
            if executed is not None:
                break
        touch = _touch_line(run if executed else ran, executed, _excluded_keys(excluded),
                            position, toolhead, live, offset, mesh_z)
        # A file keeps the head clear of what it finished earlier. Of anything
        # taller printed since, nothing says the head clears it down there.
        if touch is not None and any(
                rec.offset > touch.offset and rec.toolhead_de > 0.0
                and rec.z > touch.z + TALLER_MM for rec in queued.window):
            touch = None
    if executed is not None:
        index, retrace, skip = advance_by_time(
            run, executed, skip_fraction * save_interval_s,
            snapshot.get("speed_factor") or 1.0, limits.get("velocity") or 0.0)
        at = run.window[index].offset
        point = ResumePoint(at, state_before(stream, scan, at), "measured",
                            retrace, skip, [])  # type: Optional[ResumePoint]
    else:
        point = next_layer_start(stream, scan, snapshot.get("layer"))
    if point is None or point.state is None or touch is None:
        return point
    base = [p - g for p, g in zip(point.state.last_position, point.state.gcode_position())]
    return point._replace(touch=(touch.start_xy[0] - base[0], touch.start_xy[1] - base[1],
                                 touch.z - base[2]))


class _Tallest(helix_gcode_reader.ScanObserver):
    def __init__(self) -> None:
        self.z = 0.0

    def move(self, state: ModalState, start: List[float], words: List[bytes],
             offset: int) -> None:
        if state.last_position[2] > self.z and state.last_position[3] > start[3] \
                and state.last_position[:2] != start[:2]:
            self.z = state.last_position[2]


def find_tallest(stream: BinaryIO, point: ResumePoint, head: int, index_path: Optional[str],
                 identity: Optional[dict]) -> ResumePoint:
    """`point` with `tallest` set, from what the file prints before the point.
    Excluded objects count at their full height. The layer index says whether
    an earlier layer was higher; only then is the file read from its start."""
    state = point.state
    if state is None:
        return point
    end = min(point.offset, head)
    limit = state.last_position[2] + TALLER_MM
    start = None
    if index_path is not None and identity is not None:
        summary = helix_gcode_reader.read_layer_index(index_path, identity, max_offset=end)
        if summary is not None and summary.highest <= limit:
            start = summary.at_or_before
    seen = _Tallest()
    if start is None:
        scan_to_offset(stream, end, observer=seen)
    else:
        scan_to_offset(stream, end, start.offset, start.state, observer=seen)
    if seen.z <= limit:
        return point
    return point._replace(tallest=seen.z - state.last_position[2] + state.gcode_position()[2])


class ExcludedObjectOpen(Exception):
    """The resume point lies in an excluded object's block, and nothing that
    is not excluded prints after it."""


class _Landing(Exception):
    pass


class _FirstPrintedExtrusion(helix_gcode_reader.ScanObserver):
    """Stops the scan at the first move that extrudes outside every excluded
    object, from a spot the file reached outside them too."""

    def __init__(self, keys: Set[str], on_excluded: bool) -> None:
        self.keys = keys
        self.on_excluded = on_excluded  # the file's XY was left there by an excluded object
        self.offset = None  # type: Optional[int]

    def move(self, state: ModalState, start: List[float], words: List[bytes],
             offset: int) -> None:
        if _is_excluded(state.current_object, self.keys):
            self.on_excluded = True
            return
        if state.last_position[3] > start[3] + E_TOL_MM and not self.on_excluded:
            self.offset = offset
            raise _Landing()
        if state.last_position[:2] != start[:2]:
            self.on_excluded = False


def leave_excluded_object(stream: BinaryIO, point: ResumePoint,
                          excluded: Sequence[str]) -> ResumePoint:
    """`point` moved off an excluded object: when it lies in one's block, or
    when the file's last XY move before it was in one, to the first move after
    it that extrudes outside every excluded object, with the modal state
    carried across the skipped lines.

    The resume lowers the nozzle and unretracts at the file's position before
    the resume line, so that position must not be on an excluded object,
    whatever the line itself does: a layer change right after an excluded
    object is outside its block and still over it. A line that extrudes on the
    way out of an excluded object starts on it, so the landing is the one after.

    Lines inside the block printed nothing in the original print. Resuming
    there would print them: the plan's start re-registers exclude_object's
    transform, which lets its first extruding moves through (the start
    consumes them, helix_plr_render.EXCLUDE_COUNTER_MOVES), and re-entering
    the object would land the nozzle on it. The skipped travel, Z moves,
    retracts and G92 take the landing to where the next printed path starts.
    Both estimates are 0."""
    state = point.state
    keys = _excluded_keys(excluded)
    if state is None or not keys:
        return point
    on_excluded = _is_excluded(state.xy_object, keys)
    if not on_excluded and not _is_excluded(state.current_object, keys):
        return point
    stream.seek(0, 2)
    end = stream.tell()
    finder = _FirstPrintedExtrusion(keys, on_excluded)
    try:
        scan_to_offset(stream, end, point.offset, state.copy(), observer=finder)
    except _Landing:
        pass
    if finder.offset is None:
        raise ExcludedObjectOpen("excluded_object_open: nothing prints after %s"
                                 % (state.current_object or state.xy_object))
    landed = scan_to_offset(stream, finder.offset, point.offset, state.copy()).state_at_head
    return point._replace(offset=finder.offset, state=landed, retrace_estimate_mm=0.0,
                          skip_estimate_mm=0.0)
