#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Every control that moves the machine is locked while a job owns the toolhead.

scripts/toolhead_census.txt lists each ui_xml/ file that declares a control, with
how many moves_machine="true" guards it carries, or "-" when nothing in it commands
the printer. This fails on:
  - a file with a control and no row, or a row whose file has no control
  - a guard count that differs from the row, or a guard in a "-" file
  - moves_machine with any value but "true": the engine reads all but "false" as true
  - moves_machine="$prop" where the component declares no such prop, which would
    expand to nothing and drop every caller's guard
  - a control disabled on print_active, which reads 0 throughout a host-side
    pre-print block while the toolhead homes and probes
  - job_holds_machine spelled by hand
  - a derived guard on a control not listed in DERIVED

usage: check_toolhead_census.py [--staged-only] [--root DIR]
  --staged-only  read the tree the commit will create
"""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from staged_content import read_index_blobs, tree_files  # noqa: E402

CENSUS_PATH = "scripts/toolhead_census.txt"

# What makes a control: a handler, a container made clickable, a widget clickable by nature.
CONTROL_MARKERS = (
    'callback="', 'clickable="true"', "<ui_button", "<lv_button", "<ui_switch", "<lv_switch",
    "<lv_slider", "<lv_dropdown", "<lv_checkbox", "<lv_roller", "<text_input", "<lv_textarea",
    "<modal_button_row")
SUBJECT = "job_holds_machine"
RAW_SUBJECT = "print_active"
DISABLED = 'state="disabled"'
GUARD = 'moves_machine="true"'
GUARD_NAME = 'moves_machine="'
SOCKET = 'moves_machine="$'

# A guard published from C++ for a control whose risk depends on what a tap would do now, and
# the only controls that may carry it. Save Z-Offset's machine-wide save restarts Klipper; a
# per-material save moves nothing. The guided load's Extrude and Done feed the extruder of the
# printer's own load wizard, which a paused job may run: the session publishes the guard.
DERIVED = {
    'primary_disable_subject="guided_load_motion_blocked"': {
        ("ui_xml/guided_load_modal.xml", "btn_extrude"),
        ("ui_xml/guided_load_modal.xml", "btn_done"),
    },
    'secondary_disable_subject="guided_load_motion_blocked"': {
        ("ui_xml/guided_load_modal.xml", "btn_done"),
    },
    '<bind_state_if_eq subject="z_offset_save_motion_blocked" state="disabled" ref_value="1"/>': {
        ("ui_xml/header_bar.xml", "header_save_z_offset"),
        ("ui_xml/controls_panel.xml", "btn_save_z_offset"),
        ("ui_xml/components/panel_widget_z_offset.xml", "z_offset_save_wide"),
        ("ui_xml/components/panel_widget_z_offset.xml", "z_offset_save_full"),
    },
}


def parse_census(text: str) -> tuple[dict[str, int], list[str], list[str]]:
    """(guard count by guarded file, files that command nothing, problems)."""
    guarded, none, problems = {}, [], []
    for n, line in enumerate(text.splitlines(), 1):
        if not line.strip() or line.startswith("#"):
            continue
        m = re.fullmatch(r"(\d+|-)\s+(\S+)", line.strip())
        if not m:
            problems.append(f"{CENSUS_PATH}:{n}: want '<count or -> <path>', got {line!r}")
        elif m[2] in guarded or m[2] in none:
            problems.append(f"{m[2]} has two rows in {CENSUS_PATH}")
        elif m[1] == "-":
            none.append(m[2])
        else:
            guarded[m[2]] = int(m[1])
    if not problems and not (guarded and none):
        problems.append(f"{CENSUS_PATH} lists no guarded files, or no files without a guard")
    return guarded, none, problems


def check(census: str, xml: dict[str, str]) -> list[str]:
    guarded, none, problems = parse_census(census)
    if problems:
        return problems
    classified = set(guarded) | set(none)
    bears = {p for p, text in xml.items() if any(m in text for m in CONTROL_MARKERS)}
    unclassified = sorted(bears - classified)
    if unclassified:
        problems.append(
            "These files declare a control and have no row:"
            + "".join(f"\n  {p}" for p in unclassified)
            + f"\nAdd each to {CENSUS_PATH} with the number of toolhead guards its controls "
              'carry, or "-" to state that none of them commands the printer.')
    stale = sorted(classified - bears)
    if stale:
        problems.append(
            f"These {CENSUS_PATH} rows name a file that is gone or no longer declares a control:"
            + "".join(f"\n  {p}" for p in stale) + "\nDrop the row.")

    def attrs(text: str) -> int:
        return text.count(GUARD_NAME) - text.count(SOCKET)

    for path, want in sorted(guarded.items()):
        text = xml.get(path)
        if text is None:
            continue
        spelled = text.count(GUARD)
        have = spelled + sum(text.count(d) for d in DERIVED)
        if attrs(text) != spelled:
            problems.append(f'{path} carries {attrs(text)} moves_machine attributes but {spelled} '
                            'spelled "true". Spell it "true" or drop the attribute.')
        elif have != want:
            problems.append(f"{path} pins {want} toolhead guards and carries {have}. If a "
                            "control was legitimately added or removed, update its row in "
                            f"{CENSUS_PATH}.")
    for path in none:
        text = xml.get(path)
        derived_here = sum(text.count(d) for d in DERIVED) if text is not None else 0
        if text is not None and (attrs(text) or derived_here):
            problems.append(f"{path} carries {attrs(text)} moves_machine attributes and "
                            f"{derived_here} derived guards, so a control in it does command "
                            f"the printer. Give its row in {CENSUS_PATH} that count.")
    for path, text in sorted(xml.items()):
        for binding, allowed in DERIVED.items():
            at = text.find(binding)
            while at >= 0:
                name_at = text.rfind('name="', 0, at)
                widget = ""
                if name_at >= 0:
                    start = name_at + 6
                    widget = text[start:text.find('"', start)]
                if (path, widget) not in allowed:
                    problems.append(f"{path}: {widget or 'a control'} carries {binding}, which "
                                    "is allowed only on the controls DERIVED names. "
                                    'A control that moves the machine carries '
                                    'moves_machine="true".')
                at = text.find(binding, at + len(binding))
        for prop in re.findall(re.escape(SOCKET) + r'([^"]*)"', text):
            if f'<prop name="{prop}"' not in text:
                problems.append(f'{path} forwards moves_machine="${prop}" and declares no such '
                                "prop, so every caller's guard is dropped.")
        mentions = text.count(SUBJECT)
        if mentions:
            problems.append(f'{path} names {SUBJECT} {mentions} times. Carry the guard as '
                            'moves_machine="true" on the control, and say the rest in words '
                            'that are not the subject name.')
        for bind in state_binds(text):
            if DISABLED in bind and RAW_SUBJECT in bind:
                problems.append(f'{path} disables a control on {RAW_SUBJECT}, which reads '
                                '0 throughout a host-side pre-print block while the toolhead '
                                f'homes and probes: {bind}')
    return problems


def state_binds(xml: str) -> list[str]:
    """Each <bind_state_* element in the file, as raw text."""
    binds, pos = [], 0
    while (pos := xml.find("<bind_state_", pos)) != -1:
        end = xml.find("/>", pos)
        if end == -1:
            binds.append(xml[pos:])
            break
        binds.append(xml[pos:end + 2])
        pos = end + 2
    return binds


def load(root: Path, staged: bool) -> tuple[str, dict[str, str]]:
    if staged:
        census = dict(read_index_blobs([CENSUS_PATH], root)).get(CENSUS_PATH, "")
        xml = {p: s for p, s in tree_files(None, ("ui_xml",), root)
               if p.endswith(".xml") and "/." not in p}
        return census, xml
    census_file = root / CENSUS_PATH
    census = census_file.read_text(encoding="utf-8") if census_file.is_file() else ""
    xml = {}
    for f in sorted((root / "ui_xml").rglob("*.xml")):
        rel = f.relative_to(root).as_posix()
        if "/." not in rel:
            xml[rel] = f.read_text(encoding="utf-8", errors="replace")
    return census, xml


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--staged-only", action="store_true")
    ap.add_argument("--root", default=".")
    args = ap.parse_args()
    root = Path(args.root).resolve()
    census, xml = load(root, args.staged_only)
    if not xml:
        print("❌ Toolhead-safety census: no ui_xml files found")
        return 1
    problems = check(census, xml)
    if problems:
        print("❌ Toolhead-safety census:")
        for p in problems:
            print("   " + p.replace("\n", "\n   "))
        return 1
    print(f"✅ Toolhead-safety census: {len(xml)} ui_xml files, every control-bearing one "
          "classified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
