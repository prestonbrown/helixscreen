# SPDX-License-Identifier: GPL-3.0-or-later
"""
Klipper's own SAVE_CONFIG rules (klippy/configfile.py PrinterConfig
_find_autosave_data, the autosave read in read_main_config, and
cmd_SAVE_CONFIG), as the oracle the printer.cfg repair tests check against.
"""

import configparser
import io

AUTOSAVE_HEADER = """
#*# <---------------------- SAVE_CONFIG ---------------------->
#*# DO NOT EDIT THIS BLOCK OR BELOW. The contents are auto-generated.
#*#
"""


def find_autosave_data(data):
    """(regular_data, autosave_data), or None where Klipper logs "autosave
    state corrupted" or "modifications after header" and discards the block."""
    data = data.replace("\r\n", "\n")
    regular_data, autosave_data = data, ""
    pos = data.find(AUTOSAVE_HEADER)
    if pos >= 0:
        regular_data = data[:pos]
        autosave_data = data[pos + len(AUTOSAVE_HEADER):].strip()
    if "\n#*# " in regular_data:
        return None
    out = [""]
    for line in autosave_data.split("\n"):
        if (not line.startswith("#*#")
                or (len(line) >= 4 and not line.startswith("#*# "))) and autosave_data:
            return None
        out.append(line[4:])
    out.append("")
    return regular_data, "\n".join(out)


def _parser(text):
    fileconfig = configparser.RawConfigParser(strict=False, inline_comment_prefixes=(";", "#"))
    # _parse_config cuts every line at its first '#'.
    fileconfig.read_string("\n".join(line.split("#", 1)[0] for line in text.split("\n")))
    return fileconfig


def read_autosave(data):
    """The SAVE_CONFIG block's options as Klipper reads them at startup
    ({section: {option: value}}), or None when Klipper discards the block.
    A block configparser cannot read fails the test with its error."""
    found = find_autosave_data(data)
    if found is None:
        return None
    fileconfig = _parser(found[1])
    return {s: dict(fileconfig.items(s)) for s in fileconfig.sections()}


def save_config(data, session):
    """The file cmd_SAVE_CONFIG writes over `data` when this session's
    calibration set `session` ({section: {option: value}}). A block Klipper
    discarded at startup is not in its autosave, so it stays behind as
    comments in the regular data."""
    found = find_autosave_data(data)
    if found is None:
        regular_data, autosave = data.replace("\r\n", "\n"), configparser.RawConfigParser()
    else:
        regular_data, autosave = found[0], _parser(found[1])
    for section, options in session.items():
        if not autosave.has_section(section):
            autosave.add_section(section)
        for option, value in options.items():
            autosave.set(section, option, value)
    sfile = io.StringIO()
    autosave.write(sfile)
    lines = [("#*# " + l).strip() for l in sfile.getvalue().strip().split("\n")]
    lines.insert(0, "\n" + AUTOSAVE_HEADER.rstrip())
    lines.append("")
    return regular_data.rstrip() + "\n".join(lines)
