# SPDX-License-Identifier: GPL-3.0-or-later
"""
Tests for the helix_print .3mf converter (helix_3mf.py).

The Moonraker surface the converter touches is faked here with the same
shapes as Moonraker v0.9.3's file_manager (finalize_upload, delete_file),
database (insert_item / get_item / delete_item with list keys) and event
loop (run_in_thread), as vendored by Forge-X.

Run with: pytest tests/test_helix_3mf.py -v
"""

import asyncio
import hashlib
import shutil
import sys
import time
import types
import zipfile
from pathlib import Path
from typing import Any, Dict, List, Optional

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))

import helix_3mf
import helix_capabilities
import helix_file_queue as file_queue
from helix_3mf import (
    Conversion, ConversionError, Helix3mfConverter, extract_plate, is_3mf, output_stem, plan_output,
    sliced_plates,
)
from moonraker_fakes import (
    FakeDatabase, FakeRequest, FakeServer, NsItemsOnlyDatabase, ServerError,
)


# ============================================================================
# Archive builders
# ============================================================================

def plate_gcode(plate: int, tag: str = "") -> bytes:
    """A few hundred KB, so the extraction really streams in chunks."""
    body = "".join(f"G1 X{i % 200} Y{i % 150} E{i * 0.01:.2f} ; p{plate}{tag}\n"
                   for i in range(12000))
    return f"; HEADER_BLOCK_START\n; plate {plate}{tag}\n".encode() + body.encode()


def make_3mf(path: Path, plates: Dict[int, bytes], md5s: Optional[Dict[int, str]] = None,
             thumbnails: bool = True) -> None:
    """An Orca-shaped .gcode.3mf: deflated plate G-code, an uppercase md5
    beside each, stored PNGs for plates 1..11 whether sliced or not."""
    with zipfile.ZipFile(path, "w") as zf:
        zf.writestr("[Content_Types].xml", "<Types/>", zipfile.ZIP_DEFLATED)
        if thumbnails:
            for n in range(1, 12):
                zf.writestr(f"Metadata/plate_{n}.png", b"\x89PNG fake", zipfile.ZIP_STORED)
        for plate, data in plates.items():
            zf.writestr(f"Metadata/plate_{plate}.gcode", data, zipfile.ZIP_DEFLATED)
            md5 = (md5s or {}).get(plate, hashlib.md5(data).hexdigest().upper())
            zf.writestr(f"Metadata/plate_{plate}.gcode.md5", md5, zipfile.ZIP_DEFLATED)
            zf.writestr(f"Metadata/plate_{plate}.json", "{}", zipfile.ZIP_DEFLATED)


def md5_of(data: bytes) -> str:
    return hashlib.md5(data).hexdigest()


# ============================================================================
# Moonraker fakes
# ============================================================================

# The converter reads VALID_GCODE_EXTS from the file manager's own module, as
# it does from moonraker.components.file_manager.file_manager.
FM_MODULE = types.ModuleType("fake_moonraker_file_manager")
FM_MODULE.VALID_GCODE_EXTS = [".gcode", ".g", ".gco", ".ufp", ".nc"]
sys.modules[FM_MODULE.__name__] = FM_MODULE


class FakeFileManager:
    """finalize_upload / delete_file with Moonraker's observable behaviour:
    the temp file is moved into place, a loaded file refuses with 403, the
    upload result carries the item path, and `print=true` starts the print."""

    def __init__(self, gc_path: Path):
        self.gc_path = gc_path
        self.loaded: set = set()
        self.uploads: List[Dict[str, Any]] = []
        self.deletes: List[str] = []
        self.started: List[str] = []
        self.attempts: List[str] = []

    async def finalize_upload(self, form_args):
        rel = "/".join(p for p in (form_args.get("path", ""), form_args["filename"]) if p)
        self.attempts.append(rel)
        if rel in self.loaded:
            Path(form_args["tmp_file_path"]).unlink(missing_ok=True)
            raise ServerError("File is loaded, upload not permitted", 403)
        dest = self.gc_path / rel
        dest.parent.mkdir(parents=True, exist_ok=True)
        shutil.move(form_args["tmp_file_path"], dest)
        self.uploads.append(dict(form_args))
        started = False
        if form_args.get("print", "false") == "true" and rel.endswith(".gcode"):
            self.started.append(rel)
            started = True
        return {"item": {"path": rel, "root": "gcodes"}, "action": "create_file",
                "print_started": started, "print_queued": False}

    async def delete_file(self, path):
        rel = path.split("/", 1)[1]
        if rel in self.loaded:
            raise ServerError("File currently in use", 403)
        (self.gc_path / rel).unlink()
        self.deletes.append(rel)
        return {"item": {"path": rel, "root": "gcodes"}, "action": "delete_file"}


FakeFileManager.__module__ = FM_MODULE.__name__


class FakeKlippyApis:
    def __init__(self):
        self.started: List[str] = []
        self.print_state = "standby"

    async def query_objects(self, objects):
        if self.print_state is None:
            raise ServerError("Klippy Host not connected", 503)
        return {"print_stats": {"state": self.print_state}}

    async def start_print(self, filename, wait_klippy_started=False, user=None):
        self.started.append(filename)
        return "ok"


@pytest.fixture
def gc(tmp_path):
    path = tmp_path / "gcodes"
    path.mkdir()
    (path / ".helix_temp").mkdir()
    return path


@pytest.fixture
def env(gc):
    server = FakeServer()
    fm = FakeFileManager(gc)
    db = FakeDatabase()
    apis = FakeKlippyApis()

    def make(start_on_upload=False):
        return Helix3mfConverter(server, env.fm, db, apis, gc, ".helix_temp", start_on_upload,
                                 helix_capabilities.prints_3mf_natively)

    env = types.SimpleNamespace(server=server, fm=fm, db=db, apis=apis, gc=gc, make=make)
    return env


async def started(env, start_on_upload=False) -> Helix3mfConverter:
    conv = env.make(start_on_upload)
    await conv.start()
    await conv.wait_idle()
    return conv


async def notify(conv, action, path, source=None):
    payload = {"action": action, "item": {"root": "gcodes", "path": path}}
    if source is not None:
        payload["source_item"] = {"root": "gcodes", "path": source}
    await conv.on_filelist_changed(payload)
    await conv.wait_idle()


async def upload(env, name, plates, print_flag="true"):
    """What Moonraker's upload route does: the zip lands in a temp file and
    finalize_upload is called with the form arguments."""
    tmp = env.gc / ".helix_temp" / "incoming.mru"
    make_3mf(tmp, plates)
    args = {"filename": name, "tmp_file_path": str(tmp), "current_user": "orca"}
    if print_flag is not None:
        args["print"] = print_flag
    return await env.fm.finalize_upload(args)


async def listing(conv, source=None):
    params = {"source": source} if source is not None else {}
    return (await conv.handle_conversions(FakeRequest(params)))["conversions"]


# ============================================================================
# Pure helpers
# ============================================================================

class TestNames:
    @pytest.mark.parametrize("name,expected", [
        ("benchy.gcode.3mf", True), ("dir/A.GCODE.3MF", True), ("x.3mf", True),
        ("benchy.gcode", False), ("x.3mf.gcode", False),
    ])
    def test_is_3mf(self, name, expected):
        assert is_3mf(name) is expected

    @pytest.mark.parametrize("source,stem", [
        ("benchy.gcode.3mf", "benchy"),
        ("dir/Part (1).GCODE.3MF", "dir/Part (1)"),
        ("plain.3mf", "plain"),
    ])
    def test_output_stem(self, source, stem):
        assert output_stem(source) == stem

    def test_sliced_plates_reads_only_plate_gcode_entries(self):
        names = [
            "Metadata/plate_9.gcode", "Metadata/plate_9.gcode.md5", "Metadata/plate_9.json",
            "Metadata/plate_10.gcode", "Metadata/plate_9.png", "Metadata/plate_x.gcode",
            "plate_3.gcode", "Metadata/plate_.gcode", "Metadata/plate_2.gcode",
        ]
        assert sliced_plates(names) == [2, 9, 10]


class TestExtractPlate:
    def test_no_md5_entry_still_extracts(self, tmp_path):
        data = plate_gcode(1)
        with zipfile.ZipFile(tmp_path / "a.3mf", "w") as zf:
            zf.writestr("Metadata/plate_1.gcode", data, zipfile.ZIP_DEFLATED)
        with zipfile.ZipFile(tmp_path / "a.3mf") as zf:
            assert extract_plate(zf, 1, tmp_path / "o.gcode") == md5_of(data)

    def test_corrupt_deflate_data_fails_and_leaves_nothing(self, tmp_path):
        archive = tmp_path / "a.gcode.3mf"
        make_3mf(archive, {1: plate_gcode(1)}, thumbnails=False)
        raw = bytearray(archive.read_bytes())
        with zipfile.ZipFile(archive) as zf:
            info = zf.getinfo("Metadata/plate_1.gcode")
        data_start = info.header_offset + 30 + len(info.filename.encode())
        for i in range(data_start + 200, data_start + 400):
            raw[i] ^= 0x5A
        archive.write_bytes(bytes(raw))
        dest = tmp_path / "out.gcode"
        with zipfile.ZipFile(archive) as zf:
            with pytest.raises(ConversionError):
                extract_plate(zf, 1, dest)
        assert not dest.exists()


_PLATE = plate_gcode(9)


def _record(source, content):
    return Conversion(source, plate=9, output="a.gcode", output_md5=md5_of(content),
                      state="done", owned=True)


# What sits at the output's name -> (files there, record of an earlier
# conversion, this plate's md5, several plates, expected plan). Every row
# keeps a user's own file from being overwritten.
_PLANS = {
    "free": ({}, None, "new", False, ("write", "a.gcode", True)),
    "identical_foreign": ({"a.gcode": _PLATE}, None, md5_of(_PLATE), False,
                          ("reuse", "a.gcode", False)),
    "different_foreign": ({"a.gcode": b"users own"}, None, "new", False,
                          ("write", "a_plate9.gcode", True)),
    "ours": ({"a.gcode": b"old"}, ("a.gcode.3mf", b"old"), "new", False,
             ("write", "a.gcode", True)),
    "ours_edited_since": ({"a.gcode": b"edited"}, ("a.gcode.3mf", b"old"), "new", False,
                          ("write", "a_plate9.gcode", True)),
    "another_sources": ({"a.gcode": b"other"}, ("a.3mf", b"other"), "new", False,
                        ("write", "a_plate9.gcode", True)),
    "multi_plate": ({}, None, "new", True, ("write", "a_plate9.gcode", True)),
    "every_name_taken": ({"a.gcode": b"x", "a_plate9.gcode": b"y"}, None, "new", False,
                         ("taken", "", False)),
    "directory": ({"a.gcode": None}, None, "new", False, ("write", "a_plate9.gcode", True)),
    "symlink_to_identical": ({"a.gcode": "link", "elsewhere.gcode": _PLATE}, None,
                             md5_of(_PLATE), False, ("write", "a_plate9.gcode", True)),
    "symlink_in_our_record": ({"a.gcode": "link", "elsewhere.gcode": b"old"},
                              ("a.gcode.3mf", b"old"), "new", False,
                              ("write", "a_plate9.gcode", True)),
}


@pytest.mark.parametrize("case", _PLANS)
def test_where_a_plate_is_written(gc, case):
    files, record, md5, multi, expected = _PLANS[case]
    for name, content in files.items():
        if content is None:
            (gc / name).mkdir()
        elif content == "link":
            (gc / name).symlink_to(gc / "elsewhere.gcode")
        else:
            (gc / name).write_bytes(content)
    records = [_record(*record)] if record else []
    assert plan_output(gc, "a.gcode.3mf", 9, multi, md5, records) == expected


# ============================================================================
# Converter
# ============================================================================

class TestConversion:
    @pytest.mark.asyncio
    async def test_upload_converts_and_the_endpoint_reports_the_contract(self, env):
        data = plate_gcode(9)
        make_3mf(env.gc / "a.gcode.3mf", {9: data})
        conv = await started(env)
        env.fm.uploads.clear()

        st = (env.gc / "a.gcode.3mf").stat()
        entries = await listing(conv)
        assert entries == [{
            "source": "a.gcode.3mf", "source_mtime": st.st_mtime, "source_size": st.st_size,
            "plate": 9, "plate_md5": md5_of(data), "output": "a.gcode",
            "output_md5": md5_of(data), "state": "done", "error": "",
        }]
        assert (env.gc / "a.gcode").read_bytes() == data
        assert list((env.gc / ".helix_temp").iterdir()) == []

    @pytest.mark.asyncio
    async def test_output_is_published_through_moonraker_upload(self, env):
        conv = await started(env)
        (env.gc / "sub").mkdir()
        make_3mf(env.gc / "sub" / "a.gcode.3mf", {1: plate_gcode(1)})
        await notify(conv, "create_file", "sub/a.gcode.3mf")
        [sent] = env.fm.uploads
        assert (sent["root"], sent["path"], sent["filename"], sent["print"]) \
            == ("gcodes", "sub", "a.gcode", "false")
        assert sent["tmp_file_path"].startswith(str(env.gc / ".helix_temp"))

    @pytest.mark.asyncio
    async def test_multi_plate_writes_one_file_per_plate(self, env):
        make_3mf(env.gc / "a.gcode.3mf", {2: plate_gcode(2), 5: plate_gcode(5)})
        make_3mf(env.gc / "b.gcode.3mf", {1: plate_gcode(1, "b")})
        conv = await started(env)
        entries = await listing(conv, "a.gcode.3mf")
        assert [(e["plate"], e["output"]) for e in entries] == [
            (2, "a_plate2.gcode"), (5, "a_plate5.gcode")]
        assert not (env.gc / "a.gcode").exists()
        assert len(await listing(conv)) == 3
        assert await listing(conv, "nope.gcode.3mf") == []

    @pytest.mark.asyncio
    @pytest.mark.parametrize("broken, error", [
        ("project_without_plates", "no sliced plate"),
        ("not_a_zip", "readable"),
        ("too_little_space", "space"),
        ("bad_md5", "md5"),
        ("encrypted", "RuntimeError"),
        ("unsupported_compression", "NotImplementedError"),
    ])
    async def test_an_unusable_archive_is_one_failed_entry(
            self, env, monkeypatch, broken, error):
        src = env.gc / "a.gcode.3mf"
        make_3mf(src, {} if broken == "project_without_plates" else {1: plate_gcode(1)},
                 md5s={1: "F" * 32} if broken == "bad_md5" else None, thumbnails=False)
        if broken == "not_a_zip":
            src.write_bytes(b"not a zip at all")
        elif broken == "too_little_space":
            usage = shutil.disk_usage(str(env.gc))
            monkeypatch.setattr(
                helix_3mf.shutil, "disk_usage",
                lambda p: usage._replace(free=len(plate_gcode(1)) * 2 - 1))
        elif broken == "encrypted":
            patch_central_entry(src, "Metadata/plate_1.gcode", flag_bits=0x1)
        elif broken == "unsupported_compression":
            patch_central_entry(src, "Metadata/plate_1.gcode", method=99)

        conv = await started(env)

        [entry] = await listing(conv)
        assert entry["state"] == "failed" and error in entry["error"]
        assert entry["output"] == ""
        assert env.fm.attempts == []
        assert list((env.gc / ".helix_temp").iterdir()) == []

    @pytest.mark.asyncio
    async def test_records_persist_across_restart(self, env):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        first = await started(env)
        before = await listing(first)
        uploads = len(env.fm.uploads)

        second = await started(env)
        assert await listing(second) == before
        assert len(env.fm.uploads) == uploads


def load_fake_moonraker(name: str, source: str) -> types.ModuleType:
    """Import @p source as a module named @p name, as Moonraker imports its
    file_manager: the probes read the module the FileManager class lives in."""
    module = types.ModuleType(name)
    exec(compile(source, name, "exec"), module.__dict__)
    sys.modules[name] = module
    return module


# QIDI's Moonraker fork (Q2/Max 4 file_manager.py), cut to the parts the
# probes read: the extension list beside FileManager, the .3mf upload method,
# and MetadataStorage's .3mf thumbnail parser.
QIDI_FILE_MANAGER = """
VALID_GCODE_EXTS = ['.gcode', '.g', '.gco', '.ufp', '.nc', '.3mf']

class FileManager:
    def __init__(self, gc_path):
        self.gc_path = gc_path
        self.gcode_metadata = MetadataStorage()
    async def _finish_3mf_upload(self, upload_info):
        return {}

class MetadataStorage:
    def parse_3mf_thumbnail(self, path):
        return None
"""

# A fork that kept upstream's extension list but finishes .3mf uploads itself.
METHOD_ONLY_FILE_MANAGER = """
VALID_GCODE_EXTS = ['.gcode', '.g', '.gco', '.ufp', '.nc']

class FileManager:
    def __init__(self, gc_path):
        self.gc_path = gc_path
    async def _finish_3mf_upload(self, upload_info):
        return {}
"""


@pytest.mark.asyncio
@pytest.mark.parametrize("fork", ["extension_list", "qidi", "method_only"])
async def test_a_native_3mf_moonraker_converts_nothing(env, monkeypatch, fork):
    if fork == "extension_list":
        monkeypatch.setattr(FM_MODULE, "VALID_GCODE_EXTS", [".gcode", ".3mf"])
    else:
        source = QIDI_FILE_MANAGER if fork == "qidi" else METHOD_ONLY_FILE_MANAGER
        env.fm = load_fake_moonraker(f"fake_{fork}_file_manager", source).FileManager(env.gc)
    make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})

    conv = await started(env, start_on_upload=True)

    assert not conv.active and not conv.hook_installed
    assert "file_manager:filelist_changed" not in env.server.event_handlers
    assert not (env.gc / "a.gcode").exists()
    assert await listing(conv) == []


class TestOverwriteAndDelete:
    @pytest.mark.asyncio
    async def test_reupload_reconverts_and_drops_vanished_plates(self, env):
        src = env.gc / "a.gcode.3mf"
        make_3mf(src, {2: plate_gcode(2), 5: plate_gcode(5)})
        conv = await started(env)

        new = plate_gcode(7, "v2")
        make_3mf(src, {7: new})
        await notify(conv, "create_file", "a.gcode.3mf")

        [entry] = await listing(conv)
        assert entry["output"] == "a.gcode" and entry["plate"] == 7
        assert (env.gc / "a.gcode").read_bytes() == new
        assert not (env.gc / "a_plate2.gcode").exists()
        assert not (env.gc / "a_plate5.gcode").exists()

    @pytest.mark.asyncio
    async def test_delete_removes_our_unchanged_output(self, env):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = await started(env)
        (env.gc / "a.gcode.3mf").unlink()
        await notify(conv, "delete_file", "a.gcode.3mf")
        assert env.fm.deletes == ["a.gcode"]
        assert await listing(conv) == []
        assert env.db.ns["helix_3mf"] == {}

    @pytest.mark.asyncio
    async def test_delete_keeps_an_output_edited_since(self, env):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = await started(env)
        (env.gc / "a.gcode").write_bytes(b"; tuned by hand\n")
        (env.gc / "a.gcode.3mf").unlink()
        await notify(conv, "delete_file", "a.gcode.3mf")
        assert env.fm.deletes == []
        assert (env.gc / "a.gcode").exists()

    @pytest.mark.asyncio
    async def test_delete_keeps_a_reused_foreign_file(self, env):
        data = plate_gcode(1)
        (env.gc / "a.gcode").write_bytes(data)
        make_3mf(env.gc / "a.gcode.3mf", {1: data})
        conv = await started(env)
        [entry] = await listing(conv)
        assert entry["output"] == "a.gcode" and entry["state"] == "done"
        assert env.fm.uploads == []
        (env.gc / "a.gcode.3mf").unlink()
        await notify(conv, "delete_file", "a.gcode.3mf")
        assert env.fm.deletes == []
        assert (env.gc / "a.gcode").exists()

    @pytest.mark.asyncio
    @pytest.mark.parametrize("offline, error", [(False, ""), (True, "deleted")])
    async def test_a_deleted_output_is_not_recreated(self, env, offline, error):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = await started(env)
        (env.gc / "a.gcode").unlink()
        uploads = len(env.fm.uploads)
        if not offline:
            await notify(conv, "delete_file", "a.gcode")
            [entry] = await listing(conv)
            assert entry["state"] == "failed" and entry["output"] == ""

        [entry] = await listing(await started(env))
        assert entry["state"] == "failed" and error in entry["error"]
        assert len(env.fm.uploads) == uploads
        assert not (env.gc / "a.gcode").exists()
        assert env.db.ns["helix_3mf"]["a.gcode.3mf"][0]["state"] == "failed"

    @pytest.mark.asyncio
    @pytest.mark.parametrize("folder, action, moved, to, source, output", [
        ("", "move_file", "a.gcode.3mf", "b.gcode.3mf", "b.gcode.3mf", "a.gcode"),
        ("", "move_file", "a.gcode", "kept.gcode", "a.gcode.3mf", "kept.gcode"),
        ("d", "move_dir", "d", "e", "e/a.gcode.3mf", None),
    ])
    async def test_a_move_keeps_the_record_pointing_right(
            self, env, folder, action, moved, to, source, output):
        (env.gc / folder).mkdir(exist_ok=True)
        make_3mf(env.gc / folder / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = await started(env)
        (env.gc / moved).rename(env.gc / to)
        await notify(conv, action, to, source=moved)
        [entry] = await listing(conv)
        assert entry["source"] == source
        if output:
            assert entry["output"] == output
        assert sorted(env.db.ns["helix_3mf"]) == [source]
        assert env.fm.deletes == []

    @pytest.mark.asyncio
    async def test_source_vanished_while_offline_is_cleaned_at_startup(self, env):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        await started(env)
        (env.gc / "a.gcode.3mf").unlink()
        again = await started(env)
        assert env.fm.deletes == ["a.gcode"]
        assert await listing(again) == []


class TestLoadedFile:
    @pytest.mark.asyncio
    async def test_output_being_printed_waits_for_the_print_to_end(self, env):
        src = env.gc / "a.gcode.3mf"
        make_3mf(src, {1: plate_gcode(1)})
        conv = await started(env)
        env.fm.loaded.add("a.gcode")
        new = plate_gcode(1, "v2")
        make_3mf(src, {1: new})
        await notify(conv, "create_file", "a.gcode.3mf")
        [entry] = await listing(conv)
        assert entry["state"] == "pending"
        assert (env.gc / "a.gcode").read_bytes() == plate_gcode(1)

        attempts = len(env.fm.attempts)
        await conv.on_job_state_changed(None, {"state": "printing"}, {"state": "printing"})
        await conv.wait_idle()
        assert (await listing(conv))[0]["state"] == "pending"
        assert len(env.fm.attempts) == attempts

        env.fm.loaded.clear()
        await conv.on_job_state_changed(None, {"state": "printing"}, {"state": "complete"})
        await conv.wait_idle()
        [entry] = await listing(conv)
        assert entry["state"] == "done"
        assert (env.gc / "a.gcode").read_bytes() == new


class TestStartOnUpload:
    @pytest.mark.asyncio
    async def test_the_hook_is_installed_only_when_asked_and_close_removes_it(self, env):
        original = env.fm.finalize_upload
        off = await started(env)
        assert env.fm.finalize_upload == original and not off.hook_installed

        conv = await started(env, start_on_upload=True)
        assert env.fm.finalize_upload != original
        await conv.close()
        assert env.fm.finalize_upload == original

    @pytest.mark.asyncio
    async def test_print_flag_starts_the_converted_plate(self, env):
        conv = await started(env, start_on_upload=True)
        result = await upload(env, "a.gcode.3mf", {9: plate_gcode(9)})
        assert result["print_started"] is True
        assert env.fm.started == ["a.gcode"]
        # The zip itself was stored without the print flag.
        assert "print" not in env.fm.uploads[0]
        assert env.fm.uploads[1]["print"] == "true"
        assert env.fm.uploads[1]["current_user"] == "orca"

    @pytest.mark.asyncio
    async def test_no_print_flag_converts_without_starting(self, env):
        conv = await started(env, start_on_upload=True)
        result = await upload(env, "a.gcode.3mf", {9: plate_gcode(9)}, print_flag="false")
        await notify(conv, "create_file", "a.gcode.3mf")
        assert not result.get("print_started")
        assert env.fm.started == [] and env.apis.started == []
        assert (env.gc / "a.gcode").exists()

    @pytest.mark.asyncio
    async def test_multi_plate_is_converted_but_not_started(self, env):
        conv = await started(env, start_on_upload=True)
        result = await upload(env, "a.gcode.3mf", {1: plate_gcode(1), 2: plate_gcode(2)})
        assert result["print_started"] is False
        assert env.fm.started == [] and env.apis.started == []
        assert (env.gc / "a_plate1.gcode").exists()

    @pytest.mark.asyncio
    async def test_identical_existing_file_is_started_directly(self, env):
        data = plate_gcode(9)
        (env.gc / "a.gcode").write_bytes(data)
        conv = await started(env, start_on_upload=True)
        result = await upload(env, "a.gcode.3mf", {9: data})
        assert result["print_started"] is True
        assert env.apis.started == ["a.gcode"]

    @pytest.mark.asyncio
    async def test_a_gcode_upload_passes_through(self, env):
        conv = await started(env, start_on_upload=True)
        tmp = env.gc / ".helix_temp" / "x.mru"
        tmp.write_bytes(b"G28\n")
        result = await env.fm.finalize_upload(
            {"filename": "x.gcode", "tmp_file_path": str(tmp), "print": "true"})
        assert result["print_started"] is True
        assert env.fm.uploads == [{"filename": "x.gcode", "tmp_file_path": str(tmp),
                                   "print": "true"}]

    @pytest.mark.asyncio
    async def test_unexpected_shape_disables_only_the_hook(self, env):
        async def finalize_upload(form_args, extra=None):
            return {}
        env.fm.finalize_upload = finalize_upload
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = env.make(start_on_upload=True)
        env.fm.finalize_upload = finalize_upload
        await conv.start()
        assert not conv.hook_installed
        assert env.fm.finalize_upload is finalize_upload
        assert conv.active

class TestHiddenPaths:
    @pytest.mark.asyncio
    async def test_staging_directories_are_ignored(self, env):
        conv = await started(env)
        (env.gc / ".helix_temp" / "x.gcode.3mf").write_bytes(b"PK")
        make_3mf(env.gc / ".helix_temp" / "x.gcode.3mf", {1: plate_gcode(1)})
        await notify(conv, "create_file", ".helix_temp/x.gcode.3mf")
        assert await listing(conv) == []
        assert env.fm.uploads == []


    @pytest.mark.asyncio
    async def test_a_file_moved_out_of_staging_is_converted(self, env):
        conv = await started(env)
        make_3mf(env.gc / ".helix_temp" / "x.gcode.3mf", {1: plate_gcode(1)})
        (env.gc / ".helix_temp" / "x.gcode.3mf").rename(env.gc / "x.gcode.3mf")
        await notify(conv, "move_file", "x.gcode.3mf", source=".helix_temp/x.gcode.3mf")
        [entry] = await listing(conv)
        assert entry["source"] == "x.gcode.3mf"


class TestMovedDirectory:
    @pytest.mark.asyncio
    async def test_a_moved_directory_moves_its_sources_records(self, env):
        (env.gc / "d").mkdir()
        make_3mf(env.gc / "d" / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = await started(env)
        (env.gc / "d").rename(env.gc / "e")
        await notify(conv, "move_dir", "e", source="d")
        assert [c["source"] for c in await listing(conv)] == ["e/a.gcode.3mf"]
        assert sorted(env.db.ns["helix_3mf"]) == ["e/a.gcode.3mf"]


class TestRecordsLoad:
    @pytest.mark.asyncio
    async def test_records_load_where_only_ns_items_reads_a_namespace(self, env):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        await started(env)
        stored = env.db.ns

        env.db = NsItemsOnlyDatabase()
        env.db.ns = stored
        conv = Helix3mfConverter(env.server, env.fm, env.db, env.apis, env.gc, ".helix_temp",
                                 False, helix_capabilities.prints_3mf_natively)
        await conv._load_records()
        assert list(conv.records) == ["a.gcode.3mf"]


# ============================================================================
# Review hardening
# ============================================================================

def patch_central_entry(archive: Path, name: str, flag_bits: Optional[int] = None,
                        method: Optional[int] = None) -> None:
    """Rewrite one entry's flag bits and/or compression method in the zip's
    headers, the way an encrypted or AES-compressed slicer export carries
    them. zipfile reads both from the central directory."""
    raw = bytearray(archive.read_bytes())
    encoded = name.encode()
    pos = 0
    while True:
        pos = raw.find(b"PK\x01\x02", pos)
        assert pos >= 0, f"{name} not in central directory"
        name_len = int.from_bytes(raw[pos + 28:pos + 30], "little")
        if bytes(raw[pos + 46:pos + 46 + name_len]) == encoded:
            break
        pos += 4
    local = int.from_bytes(raw[pos + 42:pos + 46], "little")
    if flag_bits is not None:
        raw[pos + 8:pos + 10] = flag_bits.to_bytes(2, "little")
        raw[local + 6:local + 8] = flag_bits.to_bytes(2, "little")
    if method is not None:
        raw[pos + 10:pos + 12] = method.to_bytes(2, "little")
        raw[local + 8:local + 10] = method.to_bytes(2, "little")
    archive.write_bytes(bytes(raw))


class TestUnreadableEntries:
    @pytest.mark.asyncio
    async def test_an_encrypted_plate_is_a_failed_record(self, env):
        src = env.gc / "a.gcode.3mf"
        make_3mf(src, {1: plate_gcode(1)}, thumbnails=False)
        patch_central_entry(src, "Metadata/plate_1.gcode", flag_bits=0x1)
        conv = await started(env)
        [entry] = await listing(conv)
        assert entry["state"] == "failed"
        assert "RuntimeError" in entry["error"]
        assert env.fm.uploads == [] and list((env.gc / ".helix_temp").iterdir()) == []

    @pytest.mark.asyncio
    async def test_an_encrypted_md5_entry_is_a_failed_record(self, env):
        src = env.gc / "a.gcode.3mf"
        make_3mf(src, {1: plate_gcode(1)}, thumbnails=False)
        patch_central_entry(src, "Metadata/plate_1.gcode.md5", flag_bits=0x1)
        conv = await started(env)
        [entry] = await listing(conv)
        assert entry["state"] == "failed" and "RuntimeError" in entry["error"]

    @pytest.mark.asyncio
    async def test_an_unsupported_compression_method_is_a_failed_record(self, env):
        src = env.gc / "a.gcode.3mf"
        make_3mf(src, {1: plate_gcode(1)}, thumbnails=False)
        patch_central_entry(src, "Metadata/plate_1.gcode", method=99)
        conv = await started(env)
        [entry] = await listing(conv)
        assert entry["state"] == "failed" and "NotImplementedError" in entry["error"]

class TestSymlinkAtTheOutputName:
    def test_a_symlink_to_an_identical_file_is_foreign(self, gc):
        data = plate_gcode(9)
        (gc / "elsewhere.gcode").write_bytes(data)
        (gc / "a.gcode").symlink_to(gc / "elsewhere.gcode")
        assert plan_output(gc, "a.gcode.3mf", 9, False, md5_of(data), []) == (
            "write", "a_plate9.gcode", True)

    def test_a_symlink_named_in_our_own_record_is_still_foreign(self, gc):
        data = b"old plate"
        (gc / "elsewhere.gcode").write_bytes(data)
        (gc / "a.gcode").symlink_to(gc / "elsewhere.gcode")
        ours = Conversion("a.gcode.3mf", plate=9, output="a.gcode",
                          output_md5=md5_of(data), state="done", owned=True)
        assert plan_output(gc, "a.gcode.3mf", 9, False, "new", [ours]) == (
            "write", "a_plate9.gcode", True)
        assert (gc / "elsewhere.gcode").read_bytes() == data


class TestPartialSweep:
    @pytest.mark.asyncio
    async def test_startup_removes_unfinished_extractions(self, env):
        temp = env.gc / ".helix_temp"
        (temp / "3mf-0123abcd.partial").write_bytes(b"half a plate")
        (temp / "modified_1_benchy.gcode").write_text("G28\n")
        await started(env)
        assert not (temp / "3mf-0123abcd.partial").exists()
        assert (temp / "modified_1_benchy.gcode").exists()


class TestRaces:
    @pytest.mark.asyncio
    async def test_a_user_upload_arriving_mid_extraction_is_never_overwritten(
        self, env, monkeypatch
    ):
        conv = await started(env)
        data = plate_gcode(9)
        make_3mf(env.gc / "a.gcode.3mf", {9: data})
        real_extract = conv._extract
        arrivals = []

        def extract_while_user_uploads(full, plate, dest):
            md5 = real_extract(full, plate, dest)
            if not arrivals:
                (env.gc / "a.gcode").write_bytes(b"; the user's own slice\n")
                arrivals.append(True)
            return md5

        monkeypatch.setattr(Helix3mfConverter, "_extract",
                            staticmethod(extract_while_user_uploads))
        await notify(conv, "create_file", "a.gcode.3mf")
        await conv.wait_idle()

        assert (env.gc / "a.gcode").read_bytes() == b"; the user's own slice\n"
        assert [u["filename"] for u in env.fm.uploads] == ["a_plate9.gcode"]
        [entry] = await listing(conv)
        assert entry["output"] == "a_plate9.gcode" and entry["state"] == "done"
        assert conv.records["a.gcode.3mf"][0].owned
        assert list((env.gc / ".helix_temp").iterdir()) == []

    @pytest.mark.asyncio
    async def test_a_source_deleted_mid_conversion_leaves_nothing(self, env, monkeypatch):
        conv = await started(env)
        src = env.gc / "a.gcode.3mf"
        make_3mf(src, {1: plate_gcode(1)})
        real_finalize = env.fm.finalize_upload

        async def finalize_then_user_deletes(form_args):
            result = await real_finalize(form_args)
            src.unlink()
            await conv.on_filelist_changed(
                {"action": "delete_file", "item": {"root": "gcodes", "path": "a.gcode.3mf"}})
            return result

        env.fm.finalize_upload = finalize_then_user_deletes
        await notify(conv, "create_file", "a.gcode.3mf")

        assert await listing(conv) == []
        assert not (env.gc / "a.gcode").exists()
        assert "a.gcode.3mf" not in env.db.ns.get("helix_3mf", {})


class TestDeferredDelete:
    @pytest.mark.asyncio
    async def test_an_output_in_use_is_deleted_when_the_print_ends(self, env):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = await started(env)
        env.fm.loaded.add("a.gcode")
        (env.gc / "a.gcode.3mf").unlink()
        await notify(conv, "delete_file", "a.gcode.3mf")
        assert (env.gc / "a.gcode").exists()
        assert env.db.ns["helix_3mf_deferred"]["outputs"][0]["output"] == "a.gcode"

        # A restart in between does not lose it.
        again = await started(env)
        env.fm.loaded.clear()
        await again.on_job_state_changed(None, {"state": "printing"}, {"state": "complete"})

        assert not (env.gc / "a.gcode").exists()
        assert env.db.ns["helix_3mf_deferred"]["outputs"] == []

    @pytest.mark.asyncio
    async def test_a_deferred_output_edited_meanwhile_is_kept(self, env):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = await started(env)
        env.fm.loaded.add("a.gcode")
        (env.gc / "a.gcode.3mf").unlink()
        await notify(conv, "delete_file", "a.gcode.3mf")
        (env.gc / "a.gcode").write_bytes(b"; edited\n")
        env.fm.loaded.clear()
        await conv.on_job_state_changed(None, {"state": "printing"}, {"state": "complete"})
        assert (env.gc / "a.gcode").read_bytes() == b"; edited\n"


async def opted_in():
    return True


async def opted_out():
    return False


class TestStartGate:
    """A start gate (the fit check's) decides every print the converter starts."""

    @pytest.mark.asyncio
    @pytest.mark.parametrize("verdict, reused, starts", [
        (False, False, False),
        (True, False, True),
        (RuntimeError("check broke"), False, True),
        (False, True, False),
    ], ids=["refuses", "allows", "raises", "refuses_a_reused_output"])
    async def test_the_gate_decides_the_start(self, env, verdict, reused, starts):
        data = plate_gcode(9)
        if reused:
            (env.gc / "a.gcode").write_bytes(data)
        conv = await started(env, start_on_upload=True)
        asked = []

        async def gate(output, remaining):
            asked.append(output)
            if isinstance(verdict, Exception):
                raise verdict
            return verdict

        conv.start_gate = gate
        conv.hold_wanted = opted_in
        result = await upload(env, "a.gcode.3mf", {9: data})

        assert asked == ["a.gcode"]
        assert result["print_started"] is starts and not result["print_queued"]
        assert env.apis.started == (["a.gcode"] if starts else [])
        assert env.fm.started == []
        # A new plate is published without the print flag, so Moonraker does
        # not start it either.
        assert [u.get("print") for u in env.fm.uploads[1:]] == ([] if reused else ["false"])
        assert (env.gc / "a.gcode").exists()


class TestHeldUploadDeadline:
    """With a start gate the upload is held: one deadline from the hook's entry
    covers conversion and the check, and past it nothing starts."""

    @pytest.mark.asyncio
    async def test_a_slow_conversion_answers_not_started_and_never_starts(self, env,
                                                                          monkeypatch):
        monkeypatch.setattr(file_queue, "UPLOAD_HOLD_S", 0.2)
        conv = await started(env, start_on_upload=True)
        real_extract = conv._extract

        def slow_extract(full, plate, dest):
            time.sleep(0.4)
            return real_extract(full, plate, dest)
        monkeypatch.setattr(conv, "_extract", slow_extract)
        asked = []

        async def gate(output, remaining):
            asked.append(remaining)
            return True
        conv.start_gate = gate
        conv.hold_wanted = opted_in
        result = await upload(env, "a.gcode.3mf", {9: plate_gcode(9)})
        assert result["print_started"] is False and result["print_queued"] is False
        await conv.wait_idle()
        assert (env.gc / "a.gcode").exists()      # converted all the same
        assert env.apis.started == []             # but never started
        assert asked == [0.0]                     # the check got no time left

    @pytest.mark.asyncio
    async def test_a_check_still_running_at_the_deadline_starts_nothing(self, env,
                                                                        monkeypatch):
        monkeypatch.setattr(file_queue, "UPLOAD_HOLD_S", 0.2)
        conv = await started(env, start_on_upload=True)

        async def gate(output, remaining):
            await asyncio.sleep(0.4)
            return True
        conv.start_gate = gate
        conv.hold_wanted = opted_in
        result = await upload(env, "a.gcode.3mf", {9: plate_gcode(9)})
        assert result["print_started"] is False
        await conv.wait_idle()
        assert env.apis.started == []

    @pytest.mark.asyncio
    async def test_opted_out_a_slow_conversion_still_starts_as_before(self, env, monkeypatch):
        monkeypatch.setattr(file_queue, "UPLOAD_HOLD_S", 0.2)
        conv = await started(env, start_on_upload=True)
        real_extract = conv._extract

        def slow_extract(full, plate, dest):
            time.sleep(0.4)
            return real_extract(full, plate, dest)
        monkeypatch.setattr(conv, "_extract", slow_extract)
        asked = []

        async def gate(output, remaining):
            asked.append(output)
            return False
        conv.start_gate = gate
        conv.hold_wanted = opted_out
        result = await upload(env, "a.gcode.3mf", {9: plate_gcode(9)})
        assert result["print_started"] is True
        assert asked == []                          # no gate without the opt-in
        assert env.fm.uploads[-1]["print"] == "true"  # Moonraker's own start, as before

class FakeJobQueue:
    def __init__(self):
        self.queued: List[str] = []

    async def queue_job(self, filenames, check_exists=True, user=None):
        self.queued.append(filenames)


class TestStartOnUploadQueueing:
    @pytest.mark.asyncio
    async def test_a_busy_printer_queues_a_reused_output(self, env):
        data = plate_gcode(9)
        (env.gc / "a.gcode").write_bytes(data)
        queue = FakeJobQueue()
        env.server.components = {"job_queue": queue}
        env.server.lookup_component = lambda name, default=None: env.server.components.get(
            name, default)
        env.fm.queue_gcodes = True

        async def refuse(filename, wait_klippy_started=False, user=None):
            raise ServerError("Printer busy", 409)
        env.apis.start_print = refuse

        await started(env, start_on_upload=True)
        result = await upload(env, "a.gcode.3mf", {9: data})

        assert result["print_started"] is False and result["print_queued"] is True
        assert queue.queued == ["a.gcode"]

    @pytest.mark.asyncio
    async def test_the_uploads_conversion_goes_ahead_of_the_backfill(self, env, monkeypatch):
        for n in range(3):
            make_3mf(env.gc / f"old{n}.gcode.3mf", {1: plate_gcode(1, str(n))})
        conv = env.make(start_on_upload=True)
        order: List[str] = []
        real_convert = conv.convert

        async def recording(source, start_print=False, user=None):
            order.append(source)
            return await real_convert(source, start_print, user)

        conv.convert = recording
        await conv.start()
        result = await upload(env, "new.gcode.3mf", {9: plate_gcode(9)})
        await conv.wait_idle()

        assert result["print_started"] is True
        assert order.index("new.gcode.3mf") <= 1


class TestPendingUpFront:
    @pytest.mark.asyncio
    async def test_every_plate_is_listed_pending_before_any_is_written(self, env, monkeypatch):
        conv = await started(env)
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1), 2: plate_gcode(2), 3: plate_gcode(3)})
        real_extract = conv._extract
        seen: Dict[int, Any] = {}

        def extract_and_look(full, plate, dest):
            # What the endpoint and the database hold while this plate converts.
            seen[plate] = (
                [(c.plate, c.state) for c in conv.records["a.gcode.3mf"]],
                [(r["plate"], r["state"]) for r in env.db.ns["helix_3mf"]["a.gcode.3mf"]],
            )
            return real_extract(full, plate, dest)

        monkeypatch.setattr(Helix3mfConverter, "_extract", staticmethod(extract_and_look))
        await notify(conv, "create_file", "a.gcode.3mf")

        all_pending = [(1, "pending"), (2, "pending"), (3, "pending")]
        for plate in (1, 2, 3):
            listed, stored = seen[plate]
            assert listed == all_pending, f"while converting plate {plate}: {listed}"
            assert stored == all_pending
        assert [(e["plate"], e["state"]) for e in await listing(conv)] == [
            (1, "done"), (2, "done"), (3, "done")]

    @pytest.mark.asyncio
    async def test_a_conversion_cut_short_leaves_pending_entries_that_retry(
        self, env, monkeypatch
    ):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1), 2: plate_gcode(2)})
        conv = env.make()

        def crash(full, plate, dest):
            raise SystemError("moonraker stopped")

        monkeypatch.setattr(Helix3mfConverter, "_extract", staticmethod(crash))
        await conv.start()
        await conv.wait_idle()
        assert [e["state"] for e in await listing(conv)] == ["pending", "pending"]

        monkeypatch.undo()
        again = await started(env)
        assert [e["state"] for e in await listing(again)] == ["done", "done"]


LOW_MEMORY_KB = 117464


class TestPacedWhilePrinting:
    """On a host that may not analyze whole files during a print, every pass
    over a file during one goes through a DutyCycleLimiter."""

    @pytest.fixture
    def paced(self, monkeypatch):
        """Each limiter made, as the list of byte counts it was given."""
        made: List[List[int]] = []

        class Limiter:
            def __init__(self):
                self.calls: List[int] = []
                made.append(self.calls)

            def pace(self, done):
                self.calls.append(done)

        monkeypatch.setattr(helix_3mf.reader, "DutyCycleLimiter", Limiter)
        return made

    def converter(self, env, state="printing", cpu_count=2, memory_kb=LOW_MEMORY_KB):
        env.apis.print_state = state
        conv = env.make()
        conv.cpu_count, conv.memory_kb = cpu_count, memory_kb
        return conv

    async def run(self, conv):
        await conv.start()
        await conv.wait_idle()
        assert [e["state"] for e in await listing(conv)] == ["done"]

    @pytest.mark.asyncio
    async def test_the_extraction_is_paced_to_its_last_byte(self, env, paced):
        data = plate_gcode(1)
        make_3mf(env.gc / "a.gcode.3mf", {1: data})
        await self.run(self.converter(env))
        assert (env.gc / "a.gcode").read_bytes() == data
        assert len(paced) == 1
        # From the first chunk, where the limiter starts counting.
        assert paced[0][0] == 0 and paced[0][-1] == len(data) - helix_3mf.CHUNK_SIZE

    @pytest.mark.asyncio
    async def test_checksums_of_an_existing_output_are_paced(self, env, paced):
        data = plate_gcode(1)
        make_3mf(env.gc / "a.gcode.3mf", {1: data})
        (env.gc / "a.gcode").write_bytes(data)
        await self.run(self.converter(env))
        assert env.fm.uploads == []    # reused: read, never extracted
        assert len(paced) == 1 and paced[0][-1] == len(data) - helix_3mf.CHUNK_SIZE

    @pytest.mark.asyncio
    @pytest.mark.parametrize("state, stale, cpu_count, memory_kb, expected", [
        ("paused", False, 2, LOW_MEMORY_KB, True),
        ("printing", False, 1, 1024 * 1024, True),
        ("printing", False, 2, 1024 * 1024, False),
        ("standby", False, 2, LOW_MEMORY_KB, False),
        ("complete", False, 1, LOW_MEMORY_KB, False),
        # A print the converter still believes in: Klipper's answer corrects
        # it, and no answer (None) keeps it.
        ("standby", True, 2, LOW_MEMORY_KB, False),
        (None, True, 2, LOW_MEMORY_KB, True),
    ])
    async def test_only_a_weak_host_with_a_print_is_paced(
        self, env, paced, state, stale, cpu_count, memory_kb, expected
    ):
        make_3mf(env.gc / "a.gcode.3mf", {1: plate_gcode(1)})
        conv = self.converter(env, state, cpu_count, memory_kb)
        conv.printing = stale
        await self.run(conv)
        assert bool(paced) is expected

    @pytest.mark.asyncio
    async def test_a_pass_follows_a_print_that_starts_and_ends_during_it(self, env, paced):
        conv = self.converter(env, "standby")
        conv.active = True
        pace = conv._throttle()
        pace(10)
        assert paced == []
        await conv.on_job_state_changed(None, {}, {"state": "printing"})
        pace(20)
        pace(50)
        # Counted from where the limiter took over, so its byte cap does not
        # charge the print for what was read before it.
        assert paced == [[0, 30]]
        await conv.on_job_state_changed(None, {}, {"state": "complete"})
        pace(60)
        assert paced == [[0, 30]]
