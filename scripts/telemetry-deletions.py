#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Carry out pending telemetry deletion requests. Dry run unless --apply.

For each device waiting at the telemetry worker: delete or rewrite its raw event
files, delete its debug bundles, delete the mirror's copies, check nothing is
left, then tell the worker to finish (first-seen entry, tallies, done marker).
A device that fails any step stays pending and is tried again on the next run.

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
import gzip
import hashlib
import json
import os
import re
import sys
import time
import urllib.error
import urllib.parse
import urllib.request
from datetime import datetime
from pathlib import Path

EVENT_KEY = re.compile(
    r"events/\d{4}/\d{2}/\d{2}/\d{10,14}-[0-9a-f]{6}(?:-([0-9a-f]{16}|mixed))?\.json"
)
DEVICE_ID = re.compile(r"[0-9a-f]{64}")
HEX_RUN = re.compile(rb"[0-9a-f]{64}")
# The largest share of all event files one run deletes or rewrites without --allow-large.
MAX_SHARE = 0.05
DELETE_KEYS_PER_CALL = 1000
DELETE_CODES_PER_CALL = 100
PARALLEL = 8
BUNDLE_CACHE = "deletion_bundle_tags.json"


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
        """Every event file held. A link under events/ stops the run: a scan that
        skipped it could call a device's data gone while it is still there."""
        keys = set()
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


def scan(mirror, ids):
    """Which event files hold each device: {id: {key: (its events, all events)}},
    and the ids found in a file that could not be read as events."""
    found = {device: {} for device in ids}
    unreadable = set()
    wanted = {device.encode(): device for device in ids}
    for key in mirror.keys():
        data = mirror.read(key)
        here = {wanted[m] for m in HEX_RUN.findall(data) if m in wanted}
        tag = EVENT_KEY.fullmatch(key).group(1)
        tagged = {device for device in ids if tag == device_tag(device)}
        if not here and not tagged:
            continue
        try:
            events = json.loads(data)
            if not isinstance(events, list):
                raise ValueError
        except ValueError:
            unreadable |= here | tagged
            continue
        for device in here | tagged:
            mine = sum(1 for e in events if isinstance(e, dict) and e.get("device_id") == device)
            if mine:
                found[device][key] = (mine, len(events))
            elif device in tagged:
                # The name says it is this device's and its content does not.
                unreadable.add(device)
    return found, unreadable


def whole(key, counts):
    mine, total = counts
    return mine == total and EVENT_KEY.fullmatch(key).group(1) != "mixed"


def bundle_tags(crash, cache_path):
    """{share code: device tag or ""} for every stored debug bundle. A bundle stored
    without a tag is read once and its answer remembered."""
    try:
        cache = json.loads(cache_path.read_text())
    except (FileNotFoundError, ValueError):
        cache = {}
    tags, cursor = {}, None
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
                    if body[:2] == b"\x1f\x8b":
                        body = gzip.decompress(body)
                    device = json.loads(body).get("device_id", "")
                except (OSError, ValueError, AttributeError, EOFError):
                    device = ""
                    log(f"debug bundle {code} cannot be read; treated as naming no device")
                tag = device_tag(device) if isinstance(device, str) and DEVICE_ID.fullmatch(device) else ""
                cache[code] = tag
            tags[code] = tag
        cursor = page.get("cursor")
        if not cursor:
            break
    part = cache_path.with_name(cache_path.name + ".part")
    part.write_text(json.dumps({c: t for c, t in cache.items() if c in tags}))
    os.replace(part, cache_path)
    return tags


def chunks(items, size):
    return (items[i : i + size] for i in range(0, len(items), size))


def delete_from_server(telemetry, crash, device, files, bundles, on_server):
    admin = {"device_id": device}
    gone = sorted(k for k, c in files.items() if k in on_server and whole(k, c))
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


def run(telemetry, crash, mirror, apply, allow_large):
    pending = telemetry.json("/v1/admin/deletions")["pending"]
    ids = [p["device_id"] for p in pending if DEVICE_ID.fullmatch(p["device_id"])]

    on_server, strange = list_event_keys(telemetry)
    missing = sorted(k for k in on_server if not mirror.has(k))
    log(f"{len(on_server)} event files on the server, {len(missing)} to download")
    download_all(telemetry, mirror, missing)
    log(f"{len(ids)} deletion requests pending")
    if strange:
        raise JobError(f"{strange} files under events/ have names this job does not know")
    if not ids:
        return 0

    found, unreadable = scan(mirror, ids)
    tags = bundle_tags(crash, mirror.root / BUNDLE_CACHE)
    bundles = {d: sorted(c for c, t in tags.items() if t == device_tag(d)) for d in ids}

    touched = set()
    for device in ids:
        files = found[device]
        deletes = sum(1 for k, c in files.items() if whole(k, c))
        log(
            f"device {short(device)}: {deletes} files to delete, {len(files) - deletes} to rewrite,"
            f" {len(bundles[device])} debug bundles"
            + (", UNREADABLE files: stays pending" if device in unreadable else "")
        )
        touched |= files.keys()

    total = len(on_server | mirror.keys())
    too_many = len(touched) > MAX_SHARE * total
    if too_many:
        log(f"{len(touched)} of {total} files is more than {MAX_SHARE:.0%}; --allow-large permits it")
    if not apply:
        log("dry run: nothing deleted (--apply deletes)")
        return 0
    if too_many and not allow_large:
        log("refused: nothing deleted")
        return 2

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
    left, unreadable = scan(mirror, ids)
    tags = bundle_tags(crash, mirror.root / BUNDLE_CACHE)

    for device in ids:
        if device not in failed:
            if left[device] or device in unreadable:
                failed[device] = f"{len(left[device])} event files still hold it"
            elif removed & after & found[device].keys():
                failed[device] = "deleted files are still listed"
            elif device_tag(device) in tags.values():
                failed[device] = "debug bundles remain"
            else:
                try:
                    telemetry.json("/v1/admin/deletions/finish", {"device_id": device})
                    log(f"device {short(device)}: done")
                    continue
                except Exception as e:
                    failed[device] = safe_message(e)
        log(f"device {short(device)}: still pending: {failed[device]}")

    log(f"finished {len(ids) - len(failed)} of {len(ids)} requests")
    return 1 if failed else 0


def main(argv=None):
    root = Path(__file__).resolve().parent.parent
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--apply", action="store_true", help="delete; without it, only report")
    parser.add_argument("--allow-large", action="store_true", help="allow touching over 5%% of all files")
    parser.add_argument("--mirror", default=root / ".telemetry-data", help="mirror folder (holds events/)")
    parser.add_argument("--telemetry-url", default="https://telemetry.helixscreen.org")
    parser.add_argument("--crash-url", default="https://crash.helixscreen.org")
    args = parser.parse_args(argv)

    key = os.environ.get("HELIX_TELEMETRY_ADMIN_KEY")
    if not key:
        parser.error("HELIX_TELEMETRY_ADMIN_KEY is not set")
    telemetry = Server(args.telemetry_url, "X-API-Key", key)
    crash = Server(args.crash_url, "X-Admin-Key", os.environ.get("HELIX_ADMIN_KEY") or key)

    try:
        mirror = Mirror(args.mirror)
        with open(mirror.root / ".deletions.lock", "w") as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                log("another run holds the lock")
                return 1
            return run(telemetry, crash, mirror, args.apply, args.allow_large)
    except Exception as e:
        log(f"failed: {safe_message(e)}")
        return 1


if __name__ == "__main__":
    sys.exit(main())
