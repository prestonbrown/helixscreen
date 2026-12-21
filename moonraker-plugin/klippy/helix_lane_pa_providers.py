# The lane-change commands helix_lane_pa wraps, one row per filament backend,
# and how each backend's status names the lane it just loaded.
#
# A row is added only for a backend whose command and status field are read
# from its own source:
#   AFC           extras/AFC.py: CHANGE_TOOL (every T<n> is registered to the
#                 same handler by AFC_functions.register_tool_macro); the
#                 AFC object's status `current_load` is the lane name.
#   Happy Hare    extras/mmu/commands/mmu_change_tool.py: MMU_CHANGE_TOOL (the
#                 T<n> macros of mmu_macro_vars.cfg call it); the mmu object's
#                 status `gate` is the gate number.
#   toolchanger   klipper/extras/toolchanger.py (klipper-toolchanger):
#                 SELECT_TOOL; status `tool` is the active tool's config
#                 section ("tool T0", tool.py: config.get_name()), keyed
#                 by the name after "tool ".
#   Creality CFS, community Kalico port (box.py): the per-slot T<n> commands
#                 registered once the bus is enumerated (box:ready); the box
#                 object's status `loaded_slot` is the slot number.
#   ACE (ACEPRO)  ACE_CHANGE_TOOL; the ace manager object's status
#                 `current_index` is the tool number across units
#                 (docs/devel/FILAMENT_BACKEND_ACE.md).
# Not here, for want of a status field read in-process: stock K1 and K2 CFS
# (its `box` object has no `loaded_slot`, so the CFS row never counts there),
# the AD5X IFS and ZMOD. A backend with no row gets no mid-print apply.
#
# The lane key is what the row's LANE= names: the AFC lane name, the Happy
# Hare gate number, the toolchanger tool name ("T0"), the CFS slot number, the ACE
# tool number, each as a string.
#
# This file may be distributed under the terms of the GNU GPLv3 license.
import re


def _text(value):
    return value if isinstance(value, str) and value else None


def _tool(value):
    """klipper-toolchanger's active tool is its config section, "tool T0"; the
    app keys the tool by its name alone, "T0"."""
    name = _text(value)
    if name is not None and name.startswith("tool "):
        name = name[len("tool "):].strip() or None
    return name


def _index(value):
    """A non-negative integer as text; -1, -2, None and booleans are no lane."""
    if isinstance(value, int) and not isinstance(value, bool) and value >= 0:
        return str(value)
    return None


class Provider:
    def __init__(self, name, status_object, commands, field, read,
                 command_pattern=None, events=()):
        self.name = name
        self.status_object = status_object
        self.commands = tuple(commands)
        # Commands registered after Klipper is ready (CFS, AFC) match this.
        self.command_pattern = re.compile(command_pattern) if command_pattern else None
        self.field = field
        self._read = read
        # Printer events after which more of the commands may exist.
        self.events = tuple(events)

    def matches(self, command):
        if command in self.commands:
            return True
        return bool(self.command_pattern and self.command_pattern.fullmatch(command))

    def reads(self, status):
        """Whether the status is this backend's and carries the loaded-lane field."""
        return isinstance(status, dict) and self.field in status

    def loaded_lane(self, status):
        """The lane key the status names as loaded, or None."""
        if not isinstance(status, dict):
            return None
        return self._read(status.get(self.field))


PROVIDERS = (
    Provider("afc", "AFC", ("CHANGE_TOOL",), "current_load", _text,
             command_pattern=r"T\d+"),
    Provider("happy_hare", "mmu", ("MMU_CHANGE_TOOL",), "gate", _index),
    Provider("toolchanger", "toolchanger", ("SELECT_TOOL",), "tool", _tool),
    Provider("creality_cfs", "box", (), "loaded_slot", _index,
             command_pattern=r"T\d+", events=("box:ready",)),
    Provider("ace", "ace", ("ACE_CHANGE_TOOL",), "current_index", _index),
)
