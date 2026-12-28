# SPDX-License-Identifier: GPL-3.0-or-later
"""Takes out what HelixScreen 1.2 left in Klipper and this version cannot run.

HelixScreen 1.2 loads modules of its own into Klipper: files in
klippy/extras, a section for each in <config>/helix_companions/, and an
[include helix_companions/*.cfg] in printer.cfg. Its betas linked the files
into the install folder, and this version ships none of them, so installing it
over a beta leaves the links dangling and Klipper refusing to start.

A section whose module is gone is removed, and the dangling link with it. No
module is needed here, and 1.2 puts back what it needs. printer.cfg stays as it
is: the include names a glob, which Klipper accepts empty. Modules that are
still there load and wait for commands this version never sends, so they stay.

Run as a script by install.sh --heal-companions: argv[1] is the config
directory.
"""

from __future__ import annotations

import json
import logging
import os
import re
import sys
from pathlib import Path
from typing import Any, List

SECTIONS_DIR = "helix_companions"
# The paths 1.2 put into Klipper's extras.
FILES_RECORD = ".links.json"

# Klipper's own words for a section with no module, and Python's for a module
# file that cannot be opened (Kalico) or lacks the file beside it.
_STOPPED = re.compile(
    r"'helix_(?:lane_pa|pa_gauge)' is not a valid config section"
    r"|No module named '(?:[\w.]+\.)?helix_(?:lane_pa|pa_)\w*'")


def heal(config_dir: Any) -> List[str]:
    """Remove every section when a module file is gone, then the dangling
    links. The names removed; empty when Klipper can load what is there."""
    sections = Path(config_dir) / SECTIONS_DIR
    try:
        record = json.loads((sections / FILES_RECORD).read_text())
        files = [str(f) for f in record["files"]]
    except (OSError, ValueError, KeyError, TypeError):
        return []
    gone = [f for f in files if not os.path.exists(f)]
    if not gone:
        return []
    removed = []
    # Sections first: Klipper must never read one whose module is gone.
    for path in sorted(sections.glob("helix_*.cfg")):
        path.unlink()
        removed.append(path.name)
    for f in gone:
        if os.path.islink(f):
            os.unlink(f)
            removed.append(os.path.basename(f))
    return removed


class CompanionHealer:
    """Heals as the plugin starts and whenever Klipper has started, and
    restarts a Klipper that is stopped on one of the sections. Klipper is down
    then, so no job is interrupted. Once per Moonraker run: an error a restart
    did not clear is not ours to fix."""

    def __init__(self, helix: Any) -> None:
        self.helix = helix
        self._restarted = False

    def start(self) -> None:
        self.helix.server.register_event_handler("server:klippy_started", self._on_klippy_started)
        self._heal()

    def _heal(self) -> None:
        try:
            removed = heal(self.helix.file_manager.get_directory("config"))
        except OSError:
            logging.exception("HelixPrint: could not remove HelixScreen 1.2's Klipper modules")
            return
        if removed:
            logging.info("HelixPrint: removed Klipper modules this version does not ship: %s",
                         ", ".join(removed))

    async def _on_klippy_started(self, *_: Any) -> None:
        self._heal()
        if self._restarted:
            return
        apis = self.helix.klippy_apis
        try:
            info = await apis.get_klippy_info()
        except Exception:
            return
        if info.get("state") != "error" or not _STOPPED.search(info.get("state_message", "")):
            return
        self._restarted = True
        logging.info("HelixPrint: restarting Klipper, stopped on a module of HelixScreen 1.2")
        await apis.do_restart("RESTART")


if __name__ == "__main__":
    for name in heal(sys.argv[1]):
        print(name)
