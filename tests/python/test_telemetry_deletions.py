# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/telemetry-deletions.py against a fake of the two workers:
what gets deleted or rewritten, what is left alone, and that any failure leaves
the request pending for the next run."""

import importlib.util
import json
import threading
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
spec = importlib.util.spec_from_file_location("deletions", REPO_ROOT / "scripts/telemetry-deletions.py")
job = importlib.util.module_from_spec(spec)
spec.loader.exec_module(job)

# The vector the app and the worker share; its tag is sha256sum's.
GONE = "5bf9f4b3d98cb33a5ebe525a345f3fd2ea295b6d2c23b29eeb04f1139289ef96"
GONE_TAG = "45ae5b1ccd3fb0c3"
KEPT = "b" * 64


def event(device):
    return {"device_id": device, "event": "session"}


def name(n, tag=None):
    return f"events/2026/12/30/179860000000{n}-abcdef{'-' + tag if tag else ''}.json"


class Fake:
    def __init__(self):
        self.files = {
            name(1, GONE_TAG): [event(GONE), event(GONE)],
            name(2): [event(GONE)],  # stored without a tag
            name(3, "mixed"): [event(GONE), event(KEPT)],
            name(4): [event(KEPT)],
        }
        self.bundles = {
            "NEWGONE1": (job.device_tag(GONE), GONE),
            "OLDGONE1": ("", GONE),
            "OLDKEPT1": ("", KEPT),
        }
        self.pending = {GONE}
        self.fail = set()
        self.ignore = set()  # calls answered 200 that change nothing
        self.bundle_reads = 0

    def handle(self, method, path, query, body):
        if path in self.fail:
            return 500, {}
        if path in self.ignore:
            return 200, {}
        if path == "/v1/admin/deletions":
            return 200, {"pending": [{"device_id": d, "requested_at": "2026-01-01T00:00:00Z"} for d in sorted(self.pending)]}
        if path == "/v1/events/list":
            return 200, {"keys": [{"key": k} for k in sorted(self.files)], "truncated": False}
        if path == "/v1/events/get":
            key = query["key"]
            return (200, self.files[key]) if key in self.files else (404, {})
        if path == "/v1/admin/deletions/delete":
            assert body["device_id"] in self.pending
            assert not any("mixed" in k for k in body["keys"])
            for key in body["keys"]:
                self.files.pop(key, None)
            return 200, {}
        if path == "/v1/admin/deletions/rewrite":
            key, device = body["key"], body["device_id"]
            kept = [e for e in self.files[key] if e["device_id"] != device]
            if kept:
                self.files[key] = kept
            else:
                del self.files[key]
            return 200, {}
        if path == "/v1/admin/deletions/finish":
            self.pending.discard(body["device_id"])
            return 200, {}
        if path == "/v1/debug-bundle":
            return 200, {
                "bundles": [
                    {"share_code": c, **({"device_tag": t} if t else {})}
                    for c, (t, _) in self.bundles.items()
                ]
            }
        if path == "/v1/debug-bundle/delete":
            for code in body["codes"]:
                self.bundles.pop(code, None)
            return 200, {}
        if path.startswith("/v1/debug-bundle/"):
            self.bundle_reads += 1
            device = self.bundles[path.rsplit("/", 1)[1]][1]
            return 200, {"device_id": device} if device else []
        return 404, {}


@pytest.fixture
def fake(monkeypatch):
    state = Fake()

    class Handler(BaseHTTPRequestHandler):
        def respond(self):
            url = urllib.parse.urlsplit(self.path)
            length = int(self.headers.get("Content-Length") or 0)
            body = json.loads(self.rfile.read(length)) if length else None
            status, data = state.handle(self.command, url.path, dict(urllib.parse.parse_qsl(url.query)), body)
            payload = json.dumps(data).encode()
            self.send_response(status)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        do_GET = do_POST = respond

        def log_message(self, *args):
            pass

    server = ThreadingHTTPServer(("127.0.0.1", 0), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    state.url = f"http://127.0.0.1:{server.server_port}"
    monkeypatch.setenv("HELIX_TELEMETRY_ADMIN_KEY", "test-admin-key")
    monkeypatch.delenv("HELIX_ADMIN_KEY", raising=False)
    monkeypatch.setattr(job.time, "sleep", lambda s: None)
    yield state
    server.shutdown()
    server.server_close()


def run(fake, mirror, *flags):
    return job.main(
        ["--mirror", str(mirror), "--telemetry-url", fake.url, "--crash-url", fake.url, *flags]
    )


APPLY = ("--apply", "--allow-large")


def held(mirror):
    return {
        p.relative_to(mirror).as_posix(): json.loads(p.read_text())
        for p in (mirror / "events").rglob("*.json")
    }


def test_apply_removes_one_device_and_leaves_the_other(fake, tmp_path, capsys):
    assert run(fake, tmp_path, *APPLY) == 0
    expected = {name(3, "mixed"): [event(KEPT)], name(4): [event(KEPT)]}
    assert fake.files == expected
    assert held(tmp_path) == expected
    assert list(fake.bundles) == ["OLDKEPT1"]
    assert fake.pending == set()
    out = capsys.readouterr().out
    assert GONE not in out and "test-admin-key" not in out
    assert GONE_TAG[:8] in out


def test_dry_run_changes_nothing(fake, tmp_path):
    before = json.dumps(fake.files)
    assert run(fake, tmp_path) == 0
    assert json.dumps(fake.files) == before
    assert len(fake.bundles) == 3 and fake.pending == {GONE}
    assert len(held(tmp_path)) == 4


def test_five_percent_is_filled_by_the_smallest_requests_first(fake, tmp_path):
    fake.pending.add(KEPT)
    fake.files.update({f"events/2026/12/29/17986000000{n}-abcdef.json": [event("c" * 64)] for n in range(10, 70)})
    assert run(fake, tmp_path, "--apply") == 3
    assert fake.pending == {GONE}  # 5% of 64 takes KEPT's two files or GONE's three, not all four
    assert name(1, GONE_TAG) in fake.files and name(4) not in fake.files


@pytest.mark.parametrize(
    "path",
    ["/v1/admin/deletions/rewrite", "/v1/debug-bundle/delete", "/v1/admin/deletions/finish"],
)
def test_a_failure_leaves_the_request_pending_and_the_next_run_completes_it(fake, tmp_path, path):
    fake.fail.add(path)
    assert run(fake, tmp_path, *APPLY) == 3
    assert fake.pending == {GONE}
    fake.fail.clear()
    assert run(fake, tmp_path, *APPLY) == 0
    assert fake.pending == set()
    assert all(e["device_id"] == KEPT for events in fake.files.values() for e in events)
    assert held(tmp_path) == fake.files
    assert list(fake.bundles) == ["OLDKEPT1"]


@pytest.mark.parametrize(
    "path",
    [
        "/v1/admin/deletions/delete",
        "/v1/admin/deletions/rewrite",
        "/v1/debug-bundle/delete",
    ],
)
def test_it_checks_for_itself_that_nothing_is_left(fake, tmp_path, path):
    fake.ignore.add(path)
    assert run(fake, tmp_path, *APPLY) == 3
    assert fake.pending == {GONE}


def test_a_damaged_copy_is_downloaded_again_and_else_holds_every_request(fake, tmp_path):
    copy = tmp_path / name(2)
    copy.parent.mkdir(parents=True)
    copy.write_text("[")  # cut short before the id; the server's copy is whole
    assert run(fake, tmp_path, *APPLY) == 0 and name(2) not in fake.files
    fake.pending.add(GONE)
    (tmp_path / name(5)).write_text("<html>")  # not on the server, so it stays damaged
    assert run(fake, tmp_path, *APPLY) == 1 and fake.pending == {GONE}


def test_an_unreadable_old_bundle_holds_every_request(fake, tmp_path):
    fake.bundles["OLDBAD11"] = ("", None)
    for _ in range(2):  # it is not remembered as nobody's
        assert run(fake, tmp_path, *APPLY) == 3 and fake.pending == {GONE}


def test_a_damaged_mirror_blocks_the_totals_with_nothing_pending(fake, tmp_path):
    fake.pending.clear()
    assert run(fake, tmp_path, *APPLY) == 0
    (tmp_path / name(5)).write_text("<html>")
    assert run(fake, tmp_path, *APPLY) == 1


def test_nothing_outside_the_mirror_is_touched(fake, tmp_path):
    outside = tmp_path / "elsewhere"
    outside.mkdir()
    victim = outside / "1798600000009-abcdef.json"
    victim.write_text(json.dumps([event(GONE)]))
    mirror = tmp_path / "mirror"
    (mirror / "events/2026/12").mkdir(parents=True)
    (mirror / "events/2026/12/31").symlink_to(outside)
    assert run(fake, mirror, *APPLY) == 1
    assert victim.exists() and len(fake.files) == 4 and fake.pending == {GONE}


def test_trim_takes_only_unlisted_files_of_finally_totaled_months(fake, tmp_path):
    fake.pending.clear()
    totals = tmp_path / "totals"
    totals.mkdir()
    (totals / "2020-01.json").write_text('{"final": true}')
    (totals / "2020-02.json").write_text('{"final": false}')
    old = [f"events/2020/{m}/15/1579000000000-abcdef.json" for m in ("01", "02", "03")]
    listed = "events/2020/01/15/1579000000001-abcdef.json"
    fake.files[listed] = [event(KEPT)]
    for key in old:
        (tmp_path / key).parent.mkdir(parents=True)
        (tmp_path / key).write_text("[]")
    flags = ("--trim-totals", str(totals))
    assert run(fake, tmp_path, *flags) == 0 and all((tmp_path / k).exists() for k in old)
    assert run(fake, tmp_path, *flags, "--apply") == 0
    assert [(tmp_path / k).exists() for k in [*old, listed]] == [False, True, True, True]


def test_an_old_bundle_is_read_once(fake, tmp_path):
    run(fake, tmp_path)
    run(fake, tmp_path)
    assert fake.bundle_reads == 2  # OLDGONE1 and OLDKEPT1, each once


def test_a_second_run_at_the_same_time_stops(fake, tmp_path):
    import fcntl

    with open(tmp_path / ".deletions.lock", "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        assert run(fake, tmp_path, *APPLY) == 1
    assert len(fake.files) == 4
