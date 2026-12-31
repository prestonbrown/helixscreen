#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Monthly telemetry totals: the counts that outlive the raw events.

    scripts/telemetry-totals.py --out DIR                    every closed month
    scripts/telemetry-totals.py --out DIR --month 2026-12    one month
    scripts/telemetry-totals.py --out DIR --check            and recount them

Reads the local mirror (--data-dir, default .telemetry-data/events) and writes
DIR/YYYY-MM.json. A month is the folder date, when the worker received the
upload, and is final once that month is over in UTC. A file that says it is
final is kept: raw events age out and get deleted, so a later run would count
less, and comparing the two would show what was removed. --force replaces it.

What may appear in an output is listed here, field by field. A value is
published only when it is in a known set (read from the repo file that defines
it) or matches a strict pattern; anything else is "other", since free text may
be something a person typed. Nothing seen on fewer than MIN_DEVICES devices is
published on its own.

"devices_by_*" and "devices_with_*" count devices, each by its latest value in
the month. "*_events" and "uses" count events. An event sent twice (the same
JSON, a retried upload) counts once.
"""

import argparse
import calendar
import hashlib
import json
import os
import re
import sys
from datetime import datetime, timezone
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
MIN_DEVICES = 5
FIRST_MONTH = "2026-02"

DEVICE_ID = re.compile(r"[0-9a-f]{64}")
APP_VERSION = re.compile(r"\d{1,2}\.\d{1,3}\.\d{1,3}(-(alpha|beta|rc)\.\d{1,2})?")
SCREEN_SIZE = re.compile(r"[1-9]\d{2,3}x[1-9]\d{2,3}")

OUTCOMES = {"success", "failure", "cancelled"}
SIGNALS = {"SIGSEGV", "SIGABRT", "SIGBUS", "SIGFPE", "SIGILL", "EXCEPTION"}
# The reasons src/update/ passes to record_update_failure().
UPDATE_FAILURES = {
    "corrupt_download", "download_failed", "install_failed", "install_failed_after_swap",
    "install_timeout", "install_timeout_after_swap", "installer_not_found", "missing_unzip",
    "no_cached_update", "no_disk_space", "print_in_progress", "rollback",
    "service_dest_unwritable", "sha256_mismatch", "unsigned_manifest",
}
# The "features" list of a session event.
HARDWARE_FEATURES = {
    "accelerometer", "bed_mesh", "chamber", "exclude_object", "filament_sensor",
    "firmware_retraction", "heated_bed", "helix_plugin", "led", "mmu_afc", "mmu_happy_hare",
    "phase_tracking", "probe", "qgl", "screws_tilt", "speaker", "spoolman", "timelapse",
    "tool_changer", "z_tilt",
}


def known_values(root=ROOT):
    """The value sets the repo itself defines. An empty one is an error: it
    would turn every value of that field into "other"."""
    def text(path):
        return (root / path).read_text(encoding="utf-8")

    platforms = json.loads(text("assets/config/platforms.json"))["platforms"]
    printers = json.loads(text("assets/config/printer_database.json"))["printers"]
    ams = re.search(r"const AMS_TYPE_SLUGS = \[(.*?)\];",
                    text("server/telemetry-worker/src/schema.ts"), re.S)
    known = {
        # platforms.json lists what is packaged; devices also report these build keys.
        "platform": set(platforms) | {"creator5", "android", "x86-desktop", "unknown"},
        "board": set(re.findall(r'\{Board::\w+, "([a-z0-9-]+)"',
                                text("src/platform/board_identity.cpp"))),
        "model": {p["name"] for p in printers},
        "language": {p.stem for p in (root / "translations").glob("*.yml")},
        "filament_system": set(re.findall(r'"([a-z0-9_]+)"', ams.group(1) if ams else "")),
        "action": set(re.findall(r'X\(\w+, "([a-z0-9_]+)"\)',
                                 text("include/system/usage_actions.h"))),
    }
    for name, values in known.items():
        if not values:
            sys.exit(f"telemetry-totals: found no known {name} values in the repo")
    known["board"] |= {"unknown"}
    known["model"] |= {"Custom/Other", "Unknown", "user_defined"}
    known["filament_system"] |= {"none"}
    return known


def category(value, allowed):
    """`value` if it may be published: in the set, or a match for the pattern."""
    if value is None or value == "":
        return "not_reported"
    if not isinstance(value, str):
        return "other"
    ok = allowed.fullmatch(value) if isinstance(allowed, re.Pattern) else value in allowed
    return value if ok else "other"


def pick(event, *paths):
    """The first non-empty value among dotted paths, the order the dashboard's
    readers (schema.ts) try them in."""
    for path in paths:
        value = event
        for key in path.split("."):
            value = value.get(key) if isinstance(value, dict) else None
        if value is not None and value != "":
            return value
    return None


class Tally:
    """Events and distinct devices per value."""

    def __init__(self):
        self.events = {}
        self.devices = {}

    def add(self, value, device, events=1):
        self.events[value] = self.events.get(value, 0) + events
        self.devices.setdefault(value, set()).add(device)

    def _merge_into_other(self, value):
        self.events["other"] = self.events.get("other", 0) + self.events.pop(value)
        self.devices.setdefault("other", set()).update(self.devices.pop(value))

    def fold(self, has_total):
        """Fold every value under MIN_DEVICES into "other". Returns False when
        something had to be dropped.

        `has_total` says the values add up to a number a reader can know, so a
        missing "other" could be had by subtraction: then the smallest shown
        values join it until it covers MIN_DEVICES, and if that is not enough
        nothing is published. Without a total, a small "other" is dropped."""
        for value in sorted(self.events):
            if value != "other" and len(self.devices[value]) < MIN_DEVICES:
                self._merge_into_other(value)
        while "other" in self.events and len(self.devices["other"]) < MIN_DEVICES:
            shown = [v for v in self.events if v != "other"]
            if not has_total or not shown:
                if has_total:
                    self.events.clear()
                    self.devices.clear()
                else:
                    del self.events["other"], self.devices["other"]
                return False
            self._merge_into_other(
                min(shown, key=lambda v: (len(self.devices[v]), self.events[v], v)))
        return True


def month_files(data_dir, month):
    """The month's upload files in the order they were received."""
    year, number = month.split("-")
    return sorted((data_dir / year / number).glob("*/*.json"),
                  key=lambda p: (p.parent.name, p.name))


def read_events(path):
    """The file's events, or None when it cannot be read as a batch."""
    try:
        batch = json.loads(path.read_bytes())
    except (OSError, ValueError, RecursionError):
        return None
    if isinstance(batch, dict):
        return [batch]
    return batch if isinstance(batch, list) else None


def total_of(devices_by_event):
    """{"events", "devices"} for one kind of event, None when too few devices."""
    events, devices = devices_by_event
    if events and len(devices) < MIN_DEVICES:
        return None
    return {"events": events, "devices": len(devices)}


def month_totals(data_dir, month, known, final):
    files = month_files(data_dir, month)
    damaged = events = duplicates = no_device = 0
    seen = set()
    latest = {}  # device id -> attribute -> value
    totals = {"session": [0, set()], "crash": [0, set()]}
    outcomes, signals, updates, actions = Tally(), Tally(), Tally(), Tally()

    for path in files:
        batch = read_events(path)
        if batch is None:
            damaged += 1
            continue
        for event in batch:
            device = event.get("device_id") if isinstance(event, dict) else None
            if not (isinstance(device, str) and DEVICE_ID.fullmatch(device)):
                no_device += 1
                continue
            digest = hashlib.blake2b(json.dumps(event, sort_keys=True).encode(),
                                     digest_size=16).digest()
            if digest in seen:
                duplicates += 1
                continue
            seen.add(digest)
            events += 1
            kind = event.get("event")
            attrs = latest.setdefault(device, {})

            session = kind == "session"
            for name, paths in (
                ("platform", ("app.platform", "app_platform") + (("platform",) if session else ())),
                ("board", ("app.board", "app_board") + (("board",) if session else ())),
                ("app_version", ("app.version", "app_version") + (("version",) if session else ())),
                ("model", ("printer.detected_model", "printer_model")),
                ("language", ("app.locale",) if session else
                             ("locale",) if kind == "settings_snapshot" else ()),
                ("screen_size", ("app.display",) if session else ()),
            ):
                value = pick(event, *paths) if paths else None
                if value is not None:
                    attrs[name] = value

            if kind in totals:
                totals[kind][0] += 1
                totals[kind][1].add(device)
            if session and isinstance(event.get("features"), list):
                attrs["features"] = {category(f, HARDWARE_FEATURES) for f in event["features"]}
            elif kind == "hardware_profile":
                ams = event.get("ams")
                attrs["filament_system"] = pick(ams, "type") if ams else "none"
            elif kind == "print_outcome":
                outcomes.add(category(event.get("outcome"), OUTCOMES), device)
            elif kind == "crash":
                signals.add(category(event.get("signal_name"), SIGNALS), device)
            elif kind == "update_success":
                updates.add("success", device)
            elif kind == "update_failed":
                updates.add(category(event.get("reason"), UPDATE_FAILURES), device)
            elif kind == "panel_usage" and isinstance(event.get("feature_actions"), dict):
                for action, uses in event["feature_actions"].items():
                    if isinstance(uses, int) and uses > 0:
                        actions.add(category(action, known["action"]), device, uses)

    suppressed = set()
    enough = len(latest) >= MIN_DEVICES
    year, number = (int(x) for x in month.split("-"))
    out = {
        "month": month,
        "final": final,
        "minimum_devices": MIN_DEVICES,
        "source": {
            "files": len(files),
            "damaged_files": damaged,
            "days_with_files": len({p.parent.name for p in files}),
            "days_in_month": calendar.monthrange(year, number)[1],
            "duplicate_events": duplicates,
            "events_without_device_id": no_device,
        },
        "devices_total": len(latest) if enough else None,
        "events_total": events if enough else None,
    }

    for key, name, allowed in (
        ("devices_by_printer_model", "model", known["model"]),
        ("devices_by_platform", "platform", known["platform"]),
        ("devices_by_board", "board", known["board"]),
        ("devices_by_app_version", "app_version", APP_VERSION),
        ("devices_by_language", "language", known["language"]),
        ("devices_by_screen_size", "screen_size", SCREEN_SIZE),
        ("devices_by_filament_system", "filament_system", known["filament_system"]),
    ):
        tally = Tally()
        for device, attrs in latest.items():
            tally.add(category(attrs.get(name), allowed), device)
        if not tally.fold(has_total=True):
            suppressed.add(key)
        out[key] = {value: len(d) for value, d in tally.devices.items()}

    features = Tally()
    reporting = 0
    for device, attrs in latest.items():
        if "features" in attrs:
            reporting += 1
            for feature in attrs["features"]:
                features.add(feature, device)
    if not features.fold(has_total=False):
        suppressed.add("devices_with_hardware_feature")
    counts = {value: len(d) for value, d in features.devices.items()}
    # A count just short of everyone would single out the few without it.
    nearly_all = sorted(v for v, n in counts.items() if 0 < reporting - n < MIN_DEVICES)
    out["devices_with_hardware_feature"] = {
        "of_devices": reporting if reporting >= MIN_DEVICES else None,
        "devices": {v: n for v, n in counts.items() if v not in nearly_all},
        "all_but_under_minimum": nearly_all,
    }

    if not actions.fold(has_total=False):
        suppressed.add("feature_actions")
    out["feature_actions"] = {
        a: {"uses": n, "devices": len(actions.devices[a])} for a, n in actions.events.items()
    }

    # crash_events publishes the crash total. Nothing else gives the number of
    # prints or updates, so a small "other" there can simply be left out.
    for key, tally, has_total in (("print_events_by_outcome", outcomes, False),
                                  ("crash_events_by_signal", signals, True),
                                  ("update_events_by_result", updates, False)):
        if not tally.fold(has_total):
            suppressed.add(key)
        out[key] = {
            v: {"events": n, "devices": len(tally.devices[v])} for v, n in tally.events.items()
        }

    for key, kind in (("session_events", "session"), ("crash_events", "crash")):
        out[key] = total_of(totals[kind])
        if out[key] is None:
            suppressed.add(key)
    sessions, crashes = out["session_events"], out["crash_events"]
    out["crashes_per_session"] = (
        round(crashes["events"] / sessions["events"], 4)
        if sessions and crashes and sessions["events"] else None)
    out["suppressed"] = sorted(suppressed)
    return out


def is_final(path):
    """True for an existing totals file that must not be replaced: anything that
    does not clearly say it is partial."""
    if not path.exists():
        return False
    try:
        return json.loads(path.read_text(encoding="utf-8"))["final"] is not False
    except (ValueError, KeyError, TypeError):
        return True


def check_month(data_dir, written, kept):
    """Recount the month's devices and events without month_totals. Returns
    (whether raw data has left the mirror since a kept file was written, what
    disagrees with the file)."""
    devices, events = set(), {}
    files = month_files(data_dir, written["month"])
    for path in files:
        for event in read_events(path) or []:
            if isinstance(event, dict):
                device = str(event.get("device_id"))
                if len(device) == 64 and not set(device) - set("0123456789abcdef"):
                    devices.add(device)
                    events[json.dumps(event, sort_keys=True)] = event.get("event")
    if kept and (len(files) < written["source"]["files"]
                 or len(events) < (written["events_total"] or 0)):
        return True, []
    kinds = list(events.values())

    expected = [("devices_total", written["devices_total"], len(devices)),
                ("events_total", written["events_total"], len(events))]
    for key, value in written.items():
        if key.startswith("devices_by_") and value:
            expected.append((key, sum(value.values()), len(devices)))
    for key, names in (("print_events_by_outcome", ("print_outcome",)),
                       ("crash_events_by_signal", ("crash",)),
                       ("update_events_by_result", ("update_success", "update_failed"))):
        if written[key] and key not in written["suppressed"]:
            expected.append((key, sum(v["events"] for v in written[key].values()),
                             sum(kinds.count(n) for n in names)))
    for key, name in (("session_events", "session"), ("crash_events", "crash")):
        if written[key]:
            expected.append((key, written[key]["events"], kinds.count(name)))
    if written["devices_total"] is None:
        expected = []
    return False, [f"{key}: file says {said}, recount says {counted}"
                   for key, said, counted in expected if said != counted]


def months_present(data_dir):
    return sorted({f"{y.name}-{m.name}" for y in data_dir.glob("[0-9]" * 4)
                   for m in y.glob("[0-9][0-9]") if next(m.glob("*/*.json"), None)})


def render(totals):
    return json.dumps(totals, indent=2, sort_keys=True) + "\n"


def main():
    parser = argparse.ArgumentParser(description="Monthly telemetry totals")
    parser.add_argument("--data-dir", type=Path, default=ROOT / ".telemetry-data" / "events")
    parser.add_argument("--out", type=Path, required=True, help="folder for YYYY-MM.json")
    parser.add_argument("--month", help="one month, YYYY-MM (default: every closed month)")
    parser.add_argument("--check", action="store_true", help="recount the written files")
    parser.add_argument("--force", action="store_true", help="replace final files too")
    args = parser.parse_args()

    current = datetime.now(timezone.utc).strftime("%Y-%m")
    present = months_present(args.data_dir)
    if args.month:
        months = [args.month] if args.month in present and args.month >= FIRST_MONTH else []
    else:
        months = [m for m in present if FIRST_MONTH <= m < current]
    # A final file whose raw month is gone altogether still gets its --check line.
    gone = []
    if args.check and present:
        gone = [p.stem for p in args.out.glob("[0-9]" * 4 + "-[0-9][0-9].json")
                if p.stem not in present and args.month in (None, p.stem)]
    if not months and not gone:
        sys.exit(f"telemetry-totals: no events to total in {args.data_dir}")

    known = known_values()
    args.out.mkdir(parents=True, exist_ok=True)
    failed = False
    for month in sorted(months + gone):
        target = args.out / f"{month}.json"
        kept = month in gone or (not args.force and is_final(target))
        if kept:
            print(f"{month}: already final, left as it is (--force replaces it)",
                  file=sys.stderr)
        else:
            totals = month_totals(args.data_dir, month, known, final=month < current)
            partial = target.with_suffix(".json.tmp")
            partial.write_text(render(totals), encoding="utf-8")
            os.replace(partial, target)

            source = totals["source"]
            with_files = {p.parent.name for p in month_files(args.data_dir, month)}
            days = source["days_in_month"]
            if month == current:
                days = datetime.now(timezone.utc).day
            gaps = [f"{d:02d}" for d in range(1, days + 1) if f"{d:02d}" not in with_files]
            print(f"{month}: {source['files']} files, {source['damaged_files']} damaged, "
                  f"{totals['events_total']} events, {totals['devices_total']} devices; "
                  f"days with no files: {' '.join(gaps) or 'none'}", file=sys.stderr)

        if args.check:
            try:
                removed, problems = check_month(
                    args.data_dir, json.loads(target.read_text(encoding="utf-8")), kept)
            except (ValueError, KeyError, TypeError):
                removed, problems = False, ["the file cannot be read as totals"]
            if removed:
                print(f"{month}: not rechecked, its raw files are no longer all in the mirror",
                      file=sys.stderr)
            for problem in problems:
                print(f"{month}: CHECK FAILED {problem}", file=sys.stderr)
            failed = failed or bool(problems)
    if failed:
        sys.exit(1)
    if args.check:
        print("check: every recount made agrees", file=sys.stderr)


if __name__ == "__main__":
    main()
