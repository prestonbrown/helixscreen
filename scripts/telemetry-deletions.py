#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Carry out pending telemetry deletion requests. Dry run unless --apply.

For each device whose request at the telemetry worker is old enough: delete or rewrite its raw event
files, delete its debug bundles, delete the mirror's copies, check nothing is
left, then tell the worker to finish (first-seen entry, tallies, done marker).
A device that fails any step stays pending and is tried again on the next run.
So does every device while an event file or an old debug bundle cannot be read.
One run touches at most 5% of all event files, the smallest requests first.

With --trim-totals DIR, event files over 365 days old are then deleted from the
mirror, for months whose totals in DIR are final and only once the worker no
longer lists them.

Exit: 0 done; 3 the mirror is whole and some request is left pending; 1 (or any
other) a failure after which the mirror may be short of files.

The mirror is brought up to date first, in a dry run too: every event file the
worker lists and the mirror lacks is downloaded. The job proves what each event
file holds by reading that copy; the worker checks only the file's name and tag.

Environment:
  HELIX_TELEMETRY_ADMIN_KEY  telemetry worker admin key (required)
  HELIX_ADMIN_KEY            crash worker admin key, if it differs
"""

import argparse
import concurrent.futures
import fcntl
import hashlib
import json
import os
import re
import socket
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
import zlib
from datetime import datetime, timedelta, timezone
from pathlib import Path

EVENT_KEY = re.compile(
    r"events/\d{4}/\d{2}/\d{2}/\d{10,14}-[0-9a-f]{6}(?:-([0-9a-f]{16}|mixed))?\.json"
)
DEVICE_ID = re.compile(r"[0-9a-f]{64}")
# The largest share of all event files one run deletes or rewrites without --allow-large.
MAX_SHARE = 0.05
DELETE_KEYS_PER_CALL = 1000
DELETE_CODES_PER_CALL = 100
PARALLEL = 8
BUNDLE_CACHE = "deletion_bundle_tags.json"
# The crash worker reads no more of a bundle than this.
MAX_BUNDLE_BYTES = 16 * 1024 * 1024
# An upload that passed the worker's marker check just before a request may still
# be on its way to storage; a request this young waits for the next run.
MIN_AGE_MINUTES = 10
KEEP_DAYS = 365
EXIT_INCOMPLETE = 1
EXIT_PENDING = 3


class JobError(Exception):
    """A failure whose message is safe to print: no key, id or event content."""


def log(line):
    print(f"{datetime.now().astimezone().isoformat(timespec='seconds')} {line}", flush=True)


def device_tag(device_id):
    """The one-way tag the workers put on a device's files and bundles."""
    return hashlib.sha256(f"device-tag:{device_id}".encode()).hexdigest()[:16]


def short(device_id):
    return device_tag(device_id)[:8]


def safe_message(error):
    return str(error) if isinstance(error, JobError) else type(error).__name__


class Server:
    def __init__(self, base, header, key):
        self.base = base.rstrip("/")
        self.headers = {header: key, "User-Agent": "helixscreen-admin"}

    def request(self, path, body=None):
        headers = dict(self.headers)
        data = None
        if body is not None:
            data = json.dumps(body).encode()
            headers["Content-Type"] = "application/json"
        route = path.split("?")[0]
        # Every call here is safe to repeat, so a passing failure is retried.
        for attempt in range(3):
            try:
                req = urllib.request.Request(self.base + path, data=data, headers=headers)
                with urllib.request.urlopen(req, timeout=60) as res:
                    return res.read()
            except urllib.error.HTTPError as e:
                if e.code < 500 or e.code == 503 or attempt == 2:
                    raise JobError(f"HTTP {e.code} from {route}") from None
            except (urllib.error.URLError, TimeoutError, ConnectionError):
                if attempt == 2:
                    raise JobError(f"no answer from {route}") from None
            time.sleep(1 + attempt)

    def json(self, path, body=None):
        return json.loads(self.request(path, body))


class Mirror:
    """The local copy of events/. Nothing outside its resolved root is written or deleted."""

    def __init__(self, root):
        Path(root).mkdir(parents=True, exist_ok=True)
        self.root = Path(root).resolve()

    def path(self, key):
        if not EVENT_KEY.fullmatch(key):
            raise JobError("not an event file name")
        path = self.root / key
        if path.is_symlink() or not path.resolve().is_relative_to(self.root):
            raise JobError(f"{key} resolves outside the mirror or is a link")
        return path

    def keys(self):
        """Every event file held. A link or a file with another name under events/
        stops the run: a scan that skipped it could call a device's data gone while
        it is still there. A leftover .part is removed: the lock means no download
        is writing one."""
        keys, strange = set(), []
        events = self.root / "events"
        if events.is_symlink():
            raise JobError("events/ in the mirror is a link")
        for folder, dirs, files in os.walk(events):
            for name in dirs + files:
                if os.path.islink(os.path.join(folder, name)):
                    raise JobError("the mirror's events/ holds a link")
            for name in files:
                key = Path(folder, name).relative_to(self.root).as_posix()
                if EVENT_KEY.fullmatch(key):
                    keys.add(key)
                elif name.endswith(".part"):
                    os.unlink(os.path.join(folder, name))
                else:
                    strange.append(key)
        if strange:
            raise JobError(f"the mirror holds files this job does not know: {', '.join(sorted(strange)[:5])}")
        return keys

    def read(self, key):
        return self.path(key).read_bytes()

    def write(self, key, data):
        path = self.path(key)
        path.parent.mkdir(parents=True, exist_ok=True)
        part = path.with_name(path.name + ".part")
        part.unlink(missing_ok=True)
        part.write_bytes(data)
        os.replace(part, path)

    def delete(self, key):
        self.path(key).unlink(missing_ok=True)

    def has(self, key):
        path = self.path(key)
        return path.is_file() and path.stat().st_size > 0


def list_event_keys(telemetry):
    keys, strange, cursor = set(), 0, None
    while True:
        query = {"prefix": "events/", "limit": 1000}
        if cursor:
            query["cursor"] = cursor
        page = telemetry.json("/v1/events/list?" + urllib.parse.urlencode(query))
        for item in page["keys"]:
            if EVENT_KEY.fullmatch(item["key"]):
                keys.add(item["key"])
            else:
                strange += 1
        cursor = page.get("cursor")
        if not page.get("truncated"):
            return keys, strange
        if not cursor:
            raise JobError("the event listing was cut off without a cursor")


def download(telemetry, mirror, key):
    mirror.write(key, telemetry.request("/v1/events/get?" + urllib.parse.urlencode({"key": key})))


def download_all(telemetry, mirror, keys):
    with concurrent.futures.ThreadPoolExecutor(PARALLEL) as pool:
        list(pool.map(lambda key: download(telemetry, mirror, key), keys))


def read_events(telemetry, mirror, key):
    """The events in the mirror's copy. A copy that is not a JSON array is downloaded
    once more; None when it still is not."""
    for attempt in (1, 2):
        try:
            events = json.loads(mirror.read(key))
            if isinstance(events, list):
                return events
        except ValueError:
            pass
        if attempt == 1:
            try:
                download(telemetry, mirror, key)
            except JobError:
                break
    return None


def scan(telemetry, mirror, ids):
    """Which event files hold each device: {id: {key: (its events, all events)}},
    the ids whose tagged file does not hold them, and the files that cannot be read."""
    found = {device: {} for device in ids}
    wrong, bad = set(), []
    tags = {device_tag(device): device for device in ids}
    for key in sorted(mirror.keys()):
        events = read_events(telemetry, mirror, key)
        if events is None:
            bad.append(key)
            log(f"{key} cannot be read; every request stays pending and no totals are written")
            continue
        mine = {}
        for event in events:
            device = event.get("device_id") if isinstance(event, dict) else None
            if isinstance(device, str) and device in found:
                mine[device] = mine.get(device, 0) + 1
        for device, count in mine.items():
            found[device][key] = (count, len(events))
        tagged = tags.get(EVENT_KEY.fullmatch(key).group(1))
        if tagged and tagged not in mine:
            wrong.add(tagged)
    return found, wrong, bad


def whole(key, counts):
    mine, total = counts
    return mine == total and EVENT_KEY.fullmatch(key).group(1) != "mixed"


def bundle_device(body):
    """The device_id a debug bundle names ("" for none). ValueError when the bundle
    cannot be read."""
    if body[:2] == b"\x1f\x8b":
        unzip = zlib.decompressobj(wbits=31)
        try:
            body = unzip.decompress(body, MAX_BUNDLE_BYTES + 1)
        except zlib.error:
            raise ValueError from None
        if not unzip.eof:
            raise ValueError
    if len(body) > MAX_BUNDLE_BYTES:
        raise ValueError
    # The worker stored whatever JavaScript can parse, so stray bytes and endless
    # numbers are no reason to call a bundle unreadable.
    try:
        bundle = json.loads(body.decode("utf-8", "replace"), parse_int=float)
    except RecursionError:
        raise ValueError from None
    if not isinstance(bundle, dict):
        raise ValueError
    device = bundle.get("device_id")
    return device if isinstance(device, str) and DEVICE_ID.fullmatch(device) else ""


def bundle_tags(crash, cache_path):
    """({share code: device tag or ""}, share codes that cannot be read) for every
    stored debug bundle. A bundle stored without a tag is read once and its answer
    remembered."""
    try:
        cache = json.loads(cache_path.read_text())
    except (FileNotFoundError, ValueError):
        cache = {}
    tags, bad, cursor = {}, [], None
    while True:
        query = {"limit": 100}
        if cursor:
            query["cursor"] = cursor
        page = crash.json("/v1/debug-bundle?" + urllib.parse.urlencode(query))
        for bundle in page["bundles"]:
            code = bundle["share_code"]
            tag = bundle.get("device_tag", cache.get(code))
            if tag is None:
                body = crash.request("/v1/debug-bundle/" + urllib.parse.quote(code, safe=""))
                try:
                    device = bundle_device(body)
                except ValueError:
                    bad.append(code)
                    log(f"debug bundle {code} cannot be read; every request stays pending")
                    continue
                tag = device_tag(device) if device else ""
                cache[code] = tag
            tags[code] = tag
        cursor = page.get("cursor")
        if not cursor:
            break
    part = cache_path.with_name(cache_path.name + ".part")
    part.write_text(json.dumps({c: t for c, t in cache.items() if c in tags}))
    os.replace(part, cache_path)
    return tags, bad


def chunks(items, size):
    return (items[i : i + size] for i in range(0, len(items), size))


def delete_from_server(telemetry, crash, device, files, bundles, on_server):
    admin = {"device_id": device}
    # Listed or not: deleting an absent key is harmless, and a listing can fall short.
    gone = sorted(k for k, c in files.items() if whole(k, c))
    for keys in chunks(gone, DELETE_KEYS_PER_CALL):
        telemetry.json("/v1/admin/deletions/delete", {**admin, "keys": keys})
    for key in sorted(k for k, c in files.items() if k in on_server and not whole(k, c)):
        telemetry.json("/v1/admin/deletions/rewrite", {**admin, "key": key})
    for codes in chunks(bundles, DELETE_CODES_PER_CALL):
        crash.json("/v1/debug-bundle/delete", {"device_tag": device_tag(device), "codes": codes})


def delete_from_mirror(telemetry, mirror, device, files, on_server):
    """Removes the deleted files' copies and replaces each rewritten one."""
    for key, counts in files.items():
        if whole(key, counts):
            mirror.delete(key)
        elif key in on_server:
            try:
                download(telemetry, mirror, key)
            except JobError as e:
                if "HTTP 404" not in str(e):
                    raise
                mirror.delete(key)
        else:
            events = json.loads(mirror.read(key))
            kept = [e for e in events if not (isinstance(e, dict) and e.get("device_id") == device)]
            if kept:
                mirror.write(key, json.dumps(kept).encode())
            else:
                mirror.delete(key)


def pending_ids(telemetry, min_age):
    """The devices whose request is old enough to carry out."""
    pending = telemetry.json("/v1/admin/deletions")["pending"]
    before = datetime.now(timezone.utc) - timedelta(minutes=min_age)
    ids = [
        p["device_id"]
        for p in pending
        if DEVICE_ID.fullmatch(p["device_id"])
        and datetime.fromisoformat(p["requested_at"].replace("Z", "+00:00")) <= before
    ]
    young = len(pending) - len(ids)
    log(f"{len(ids)} deletion requests to carry out" + (f", {young} too new" if young else ""))
    return ids


def final_totals(totals_dir, month):
    try:
        totals = json.loads((Path(totals_dir) / f"{month}.json").read_text(encoding="utf-8"))
        return totals.get("final") is True
    except (OSError, ValueError, AttributeError):
        return False


def trim(mirror, totals_dir, listed, apply):
    """Deletes the mirror's event files over KEEP_DAYS old. A month without final
    totals keeps its files: they are all that is left to total it from."""
    cutoff = (datetime.now(timezone.utc) - timedelta(days=KEEP_DAYS)).strftime("events/%Y/%m/%d/")
    months, still_listed = {}, 0
    for key in mirror.keys():
        if key >= cutoff:
            continue
        if key in listed:
            # The next run would only download it again.
            still_listed += 1
        else:
            months.setdefault(f"{key[7:11]}-{key[12:14]}", []).append(key)
    for month, keys in sorted(months.items()):
        if not final_totals(totals_dir, month):
            log(f"trim: {month} has no final totals, {len(keys)} files kept")
            continue
        log(f"trim: {month}: {len(keys)} files {'deleted' if apply else 'would be deleted'}")
        if apply:
            for key in keys:
                mirror.delete(key)
    if still_listed:
        log(
            f"trim: {still_listed} files over {KEEP_DAYS} days old are still listed by the"
            " server, so its age rule is not working; kept"
        )


def run(telemetry, crash, mirror, apply, allow_large, min_age):
    """(exit code, the event files the server listed last)"""
    ids = pending_ids(telemetry, min_age)

    on_server, strange = list_event_keys(telemetry)
    missing = sorted(k for k in on_server if not mirror.has(k))
    log(f"{len(on_server)} event files on the server, {len(missing)} to download")
    download_all(telemetry, mirror, missing)
    if strange:
        raise JobError(f"{strange} files under events/ have names this job does not know")
    # Read even when nobody asked for a deletion: exit 0 promises a readable mirror
    # to the totals run after this one.
    found, unreadable, bad = scan(telemetry, mirror, ids)
    if not ids:
        return EXIT_INCOMPLETE if bad else 0, on_server
    tags, bad_bundles = bundle_tags(crash, mirror.root / BUNDLE_CACHE)
    bundles = {d: sorted(c for c, t in tags.items() if t == device_tag(d)) for d in ids}

    # Smallest first, so one large request never holds back the others.
    total = len(on_server | mirror.keys())
    touched, large = set(), []
    for device in sorted(ids, key=lambda d: len(found[d])):
        files = found[device]
        deletes = sum(1 for k, c in files.items() if whole(k, c))
        log(
            f"device {short(device)}: {deletes} files to delete, {len(files) - deletes} to rewrite,"
            f" {len(bundles[device])} debug bundles"
            + (", UNREADABLE files: stays pending" if device in unreadable else "")
        )
        if len(touched | files.keys()) > MAX_SHARE * total:
            large.append(device)
            if not allow_large:
                log(
                    f"device {short(device)}: over {MAX_SHARE:.0%} of {total} files;"
                    " --allow-large permits it"
                )
                continue
        touched |= files.keys()
    if not apply:
        log("dry run: nothing deleted (--apply deletes)")
        return EXIT_INCOMPLETE if bad else 0, on_server
    held = [] if allow_large else large
    ids = [d for d in ids if d not in held]

    if bad or bad_bundles:
        unreadable = set(ids)
    failed = {d: "unreadable files" for d in unreadable}
    for device in ids:
        if device in failed:
            continue
        try:
            delete_from_server(telemetry, crash, device, found[device], bundles[device], on_server)
            delete_from_mirror(telemetry, mirror, device, found[device], on_server)
        except Exception as e:
            failed[device] = safe_message(e)

    # Check nothing is left: the server as it is now, files that arrived meanwhile
    # included, then the whole mirror, then the bundles.
    after, strange = list_event_keys(telemetry)
    if strange:
        raise JobError(f"{strange} files under events/ have names this job does not know")
    rewritten = {k for d in ids for k, c in found[d].items() if not whole(k, c)}
    removed = {k for d in ids if d not in failed for k, c in found[d].items() if whole(k, c)}
    download_all(telemetry, mirror, sorted((after - on_server) | (after & rewritten)))
    left, unreadable, bad = scan(telemetry, mirror, ids)
    tags, bad_bundles = bundle_tags(crash, mirror.root / BUNDLE_CACHE)
    if bad or bad_bundles:
        unreadable = set(ids)

    for device in ids:
        if device not in failed:
            if left[device]:
                failed[device] = f"{len(left[device])} event files still hold it"
            elif device in unreadable:
                failed[device] = "unreadable files"
            elif removed & after & found[device].keys():
                failed[device] = "deleted files are still listed"
            elif device_tag(device) in tags.values():
                failed[device] = "debug bundles remain"
            else:
                try:
                    nothing = not found[device] and not bundles[device]
                    telemetry.json(
                        "/v1/admin/deletions/finish",
                        {"device_id": device, "found_nothing": nothing},
                    )
                    log(f"device {short(device)}: done")
                    continue
                except Exception as e:
                    failed[device] = safe_message(e)
        log(f"device {short(device)}: still pending: {failed[device]}")

    log(f"finished {len(ids) - len(failed)} of {len(ids)} requests")
    if held:
        log(f"{len(held)} requests left pending by the {MAX_SHARE:.0%} limit")
    if bad:
        return EXIT_INCOMPLETE, after
    return EXIT_PENDING if held or failed else 0, after


_resolve = socket.getaddrinfo


def ipv4_first(*args, **kwargs):
    """urllib tries a host's addresses one by one, each for the whole timeout. Where
    IPv6 is configured and goes nowhere, that is a minute lost on every call."""
    return sorted(_resolve(*args, **kwargs), key=lambda found: found[0] != socket.AF_INET)


def main(argv=None):
    socket.getaddrinfo = ipv4_first
    root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--apply", action="store_true", help="delete; without it, only report")
    parser.add_argument("--allow-large", action="store_true", help="allow touching over 5%% of all files")
    parser.add_argument("--min-age-minutes", type=float, default=MIN_AGE_MINUTES, help="skip newer requests")
    parser.add_argument("--mirror", default=root / ".telemetry-data", help="mirror folder (holds events/)")
    parser.add_argument("--trim-totals", metavar="DIR", help="delete old mirror files of finally totaled months")
    parser.add_argument("--telemetry-url", default="https://telemetry.helixscreen.org")
    parser.add_argument("--crash-url", default="https://crash.helixscreen.org")
    args = parser.parse_args(argv)

    key = os.environ.get("HELIX_TELEMETRY_ADMIN_KEY")
    if not key:
        log("failed: HELIX_TELEMETRY_ADMIN_KEY is not set")
        return EXIT_INCOMPLETE
    telemetry = Server(args.telemetry_url, "X-API-Key", key)
    crash = Server(args.crash_url, "X-Admin-Key", os.environ.get("HELIX_ADMIN_KEY") or key)

    try:
        mirror = Mirror(args.mirror)
        with open(mirror.root / ".deletions.lock", "w") as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                log("another run holds the lock")
                return EXIT_INCOMPLETE
            status, listed = run(
                telemetry, crash, mirror, args.apply, args.allow_large, args.min_age_minutes
            )
            if args.trim_totals and status != EXIT_INCOMPLETE:
                trim(mirror, args.trim_totals, listed, args.apply)
            return status
    except Exception as e:
        log(f"failed: {safe_message(e)}")
        return EXIT_INCOMPLETE


if __name__ == "__main__":
    sys.exit(main())
