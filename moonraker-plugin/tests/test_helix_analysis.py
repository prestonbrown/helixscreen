# SPDX-License-Identifier: GPL-3.0-or-later
"""
File analysis (helix_analysis.py): the record each slicer's output yields,
the per-field source order, the layer index it writes for power-loss
recovery and the screen, invalidation, and the cost guard.

Fixtures in tests/fixtures/analysis are small files in each slicer's own
header and footer shapes: OrcaSlicer (two tools, EXCLUDE_OBJECT_DEFINE, an
embedded thumbnail, M600), PrusaSlicer (`; printing object` labels), Cura
(`;LAYER:n`, `;MESH:`), a .gcode.3mf plate converted output (`; CHANGE_LAYER`),
M486 labels, and a file with no DEFINE, labels or footer.

Run with: pytest tests/test_helix_analysis.py -v
"""

import asyncio
import io
import json
import os
import shutil
import signal
import sys
import types
from pathlib import Path
from typing import Any, Dict

import pytest

sys.path.insert(0, str(Path(__file__).parent.parent))

import helix_analysis as analysis
import helix_gcode_reader as reader
from helix_analysis import (
    HelixAnalysis, analyze_file, merge_tools, parse_object_define, record_current,
)

from moonraker_fakes import (
    FakeDatabase, FakeRequest, FakeServer, NsItemsOnlyDatabase, ServerError,
)

FIXTURES = Path(__file__).parent / "fixtures" / "analysis"


@pytest.fixture
def gc(tmp_path):
    root = tmp_path / "gcodes"
    root.mkdir()
    for f in FIXTURES.glob("*.gcode"):
        shutil.copy(str(f), str(root / f.name))
    return root


def run(gc, name, metadata=None):
    return analyze_file(gc, name, metadata or {})


# ============================================================================
# Records per slicer
# ============================================================================


def tool_rows(record):
    return [(t["tool"], t["mm"], t["grams"], t["color"], t["material"]) for t in record["tools"]]


def test_orca_record(gc):
    out = run(gc, "orca_two_tool.gcode")
    r = out.record
    assert tool_rows(r) == [(0, 120.5, 0.36, "#FF8800", "PLA"), (1, 40.25, 0.12, "#0000FF", "PETG")]
    assert all(set(t["sources"].values()) == {"footer"} for t in r["tools"])
    assert r["slicer"] == "OrcaSlicer 2.3.1"
    assert r["header"] == {
        "printer_model": "Voron 2.4 250", "nozzle_diameters": [0.4, 0.4],
        "nozzle_volume_types": [],
        "bed": {"min": [0.0, 0.0], "max": [250.0, 210.0], "max_height": 220.0},
        "filament_types": ["PLA", "PETG"],
    }
    # The purge line is printed, so it is inside the print bounds.
    assert r["bounds"]["print"] == {"min": [5.0, 5.0, 0.2], "max": [100.0, 25.0, 0.6]}
    assert (r["bounds"]["max_hotend_temp"], r["bounds"]["max_bed_temp"]) == (240.0, 60.0)
    objects = r["objects"]
    assert objects["source"] == "define"
    assert [o["name"] for o in objects["list"]] == ["cube_id_0_copy_0", "cyl_id_1_copy_0"]
    assert objects["list"][0]["center"] == [20.0, 20.0]
    assert objects["list"][1]["polygon"] == [[55, 15], [65, 15], [65, 25], [55, 25]]
    assert r["layers"] == {"count": 3, "index": ".helix_index/orca_two_tool.gcode.layers.jsonl"}
    assert r["pauses"] == 1
    assert analysis.png_size(out.thumbnail_png) == (32, 24)  # the larger embedded one
    listed = run(gc, "orca_two_tool.gcode", {"thumbnails": [{"width": 32}]})
    assert listed.thumbnail_png is None


def test_flow_types_are_read_as_written():
    assert analysis.parse_config_comment(b"; nozzle_volume_type = Standard,High Flow") \
        == ("nozzle_volume_type", "Standard,High Flow")
    for raw, types_ in (("Standard,High Flow", ["Standard", "High Flow"]),
                        ("Standard;High Flow", ["Standard", "High Flow"]),
                        ("", [])):
        header = analysis.header_from_config({"nozzle_volume_type": raw})
        assert header["nozzle_volume_types"] == types_, repr(raw)
    assert analysis.header_from_config({})["nozzle_volume_types"] == []


def test_prusa_record(gc):
    r = run(gc, "prusa_labels.gcode").record
    assert r["objects"]["source"] == "label"
    a, b = r["objects"]["list"]
    assert a["name"] == "part_a id:0 copy 0"
    assert a["polygon"] == [[30.0, 40.0], [42.0, 40.0], [42.0, 52.0], [30.0, 52.0]]
    assert (a["center"], b["center"]) == ([36.0, 46.0], [86.0, 46.0])
    assert r["header"]["bed"] == {"min": [0.0, 0.0], "max": [250.0, 210.0], "max_height": 210.0}
    # printer_settings_id is in this file too: the model is printer_model's
    assert r["header"]["printer_model"] == "MK4"
    assert r["header"]["nozzle_diameters"] == [0.6]
    assert r["header"]["nozzle_volume_types"] == []
    # extruder_colour is empty, so filament_colour answers
    assert r["tools"][0]["color"] == "#00FF00"
    # The first move names only Z: X/Y are wherever the printer was.
    assert r["bounds"]["travel"]["min"][:2] == [30.0, 40.0]


def test_cura_record(gc):
    out = run(gc, "cura_mesh.gcode")
    r = out.record
    assert r["slicer"] == "Cura 5.3.1"
    assert r["header"]["printer_model"] == "Creality Ender-3"
    assert r["header"]["nozzle_diameters"] == [0.4]
    assert r["header"]["bed"] is None
    assert (r["tools"][0]["mm"], r["tools"][0]["sources"]["mm"]) == (50.0, "footer")
    assert r["layers"]["count"] == 3
    assert r["objects"]["source"] == "label"
    assert [o["name"] for o in r["objects"]["list"]] == ["cube.stl"]
    assert r["objects"]["list"][0]["polygon"] == [[10.0, 10.0], [30.0, 10.0], [30.0, 30.0],
                                                  [10.0, 30.0]]
    # The file has no thumbnail, so one is generated.
    assert analysis.png_size(out.thumbnail_png) == (analysis.THUMB_SIZE, analysis.THUMB_SIZE)


def test_converted_3mf_record(gc):
    r = run(gc, "bambu_3mf_plate.gcode").record
    assert r["slicer"] == "BambuStudio 01.09.07.52"
    assert r["layers"]["count"] == 2
    assert [(t["tool"], t["color"]) for t in r["tools"]] == [(0, "#FFFFFF"), (1, "#000000")]
    assert r["header"]["printer_model"] == "Bambu Lab X1 Carbon"
    assert r["objects"] == {"source": "none", "list": []}


def test_m486_record(gc):
    r = run(gc, "m486_objects.gcode").record
    assert r["objects"]["source"] == "label"
    assert [(o["name"], o["center"]) for o in r["objects"]["list"]] \
        == [("Box A", [12.5, 12.5]), ("Box B", [44.0, 14.0])]
    assert r["objects"]["list"][1]["polygon"] == [[40.0, 10.0], [48.0, 10.0], [48.0, 18.0],
                                                  [40.0, 18.0]]


def test_a_file_with_nothing_to_read_answers_from_the_scan(gc):
    r = run(gc, "no_define.gcode").record
    assert r["objects"] == {"source": "none", "list": []}
    assert r["slicer"] is None
    (tool,) = r["tools"]
    assert tool["tool"] == 0
    assert tool["mm"] == pytest.approx(2.64)
    assert tool["sources"] == {"mm": "scan", "grams": None, "color": None, "material": None}
    assert r["bounds"]["print"] == {"min": [50.0, 50.0, 0.25], "max": [60.0, 60.0, 0.5]}


def decode_png(png):
    """(width, height, rows of RGBA bytes) from the plugin's own unfiltered PNG."""
    import struct
    import zlib
    assert png.startswith(b"\x89PNG\r\n\x1a\n")
    at, idat, w, h, color_type = 8, b"", 0, 0, 0
    while at < len(png):
        (length,) = struct.unpack(">I", png[at:at + 4])
        kind, data = png[at + 4:at + 8], png[at + 8:at + 8 + length]
        if kind == b"IHDR":
            w, h, _, color_type = struct.unpack(">IIBB", data[:10])
        elif kind == b"IDAT":
            idat += data
        at += 12 + length
    assert color_type == 6
    raw = zlib.decompress(idat)
    stride = w * 4 + 1
    rows = [raw[r * stride + 1:(r + 1) * stride] for r in range(h)]
    assert all(raw[r * stride] == 0 for r in range(h))
    return w, h, rows


def pixel(rows, x, y):
    return tuple(rows[y][x * 4:x * 4 + 4])


def footprint_of(columns):
    """A Footprint holding square columns: (x0, y0, x1, y1, z, tool) in mm,
    drawn as one extruding line every half millimetre."""
    fp = analysis.Footprint()
    for x0, y0, x1, y1, z, tool in columns:
        y = y0
        while y <= y1:
            fp.segment(x0, y, x1, y, z, tool)
            y += 0.5
    return fp


class TestIsometricThumbnail:
    def test_each_tool_draws_in_its_color_on_a_clear_background(self):
        fp = footprint_of([(0, 0, 30, 30, 10, 0), (10, 10, 20, 20, 20, 1)])
        w, h, rows = decode_png(fp.render({0: "#2040D0", 1: "#E0C020"}, size=120))
        assert (w, h) == (120, 120)
        assert [pixel(rows, x, y)[3] for x, y in
                ((0, 0), (119, 0), (0, 119), (119, 119))] == [0] * 4
        colors = {pixel(rows, x, y)[:3] for y in range(120) for x in range(120)
                  if pixel(rows, x, y)[3] == 255}
        assert any(r > b and g > b for r, g, b in colors)  # yellow
        assert any(b > r and b > g for r, g, b in colors)  # blue

    def test_a_part_the_whole_grid_wide_draws_a_bounded_number_of_columns(self):
        n = analysis.FOOTPRINT_CELLS
        fp = analysis.Footprint()
        fp.segment(0.0, 0.0, 0.0, 0.0, 0.2, 0)
        fp.segment(-1e6, -1e6, 1e6, 1e6, 0.2, 0)
        fp.segment(-1e6, 1e6, 1e6, -1e6, 0.2, 0)
        heights, _, _ = fp._columns()
        assert len(heights) <= analysis.ISO_MAX_COLUMNS
        assert len(heights[0]) <= analysis.ISO_MAX_COLUMNS
        assert fp.render({0: None}) is not None
        assert n > analysis.ISO_MAX_COLUMNS


# ============================================================================
# Per-field source order
# ============================================================================


_FOOTER = {"mm": [100.0], "grams": [], "color": [], "material": ["PLA"]}


class TestMergeTools:
    @pytest.mark.parametrize("tools, footer, metadata, scan, amounts, sources", [
        pytest.param(
            [0], _FOOTER, {"filament_weights": [3.0], "filament_weight_total": 3.0,
                           "filament_colors": ["#112233"], "filament_type": "PETG"}, {0: 99.0},
            [(100.0, 3.0, "#112233", "PLA")], [("footer", "metadata", "metadata", "footer")],
            id="footer_then_metadata_then_scan_per_field"),
        pytest.param(
            [0], {}, {"filament_weights": [1234.0], "filament_weight_total": 3.0}, {},
            [(None, None, None, None)], [(None, None, None, None)],
            id="weights_that_do_not_add_up_are_not_grams"),
        pytest.param(
            [0], {}, {"filament_total": 500.0}, {},
            [(500.0, None, None, None)], [("metadata", None, None, None)],
            id="a_total_length_answers_a_one_tool_file"),
        pytest.param(
            [0, 1], {}, {"filament_total": 500.0}, {0: 10.0, 1: 20.0},
            [(10.0, None, None, None), (20.0, None, None, None)],
            [("scan", None, None, None)] * 2, id="but_not_a_two_tool_file"),
        pytest.param(
            [1], {"mm": [5.0, 0.0]}, {}, {1: 7.5},
            [(7.5, None, None, None)], [("scan", None, None, None)], id="zero_falls_through"),
    ])
    def test_the_source_of_each_field(self, tools, footer, metadata, scan, amounts, sources):
        merged = merge_tools(tools, footer, analysis._metadata_tools(metadata), scan)
        fields = ("mm", "grams", "color", "material")
        assert [tuple(t[k] for k in fields) for t in merged] == amounts
        assert [tuple(t["sources"][k] for k in fields) for t in merged] == sources

    def test_used_tools_come_from_the_footer_amounts_first(self):
        footer = {"grams": [0.0, 1.0, 0.0], "mm": []}
        assert analysis.tools_used(footer, {0: 5.0}, {0, 1}) == {1}
        assert analysis.tools_used({}, {0: 5.0, 2: 0.0}, {0, 2}) == {0}
        assert analysis.tools_used({}, {}, {3}) == {3}


# ============================================================================
# Pure helpers
# ============================================================================


def test_running_hull_folds_batches():
    hull = analysis._Hull()
    hull.BATCH = 3
    for x, y in [(0, 0), (1, 1), (4, 0), (4, 4), (2, 2), (0, 4)]:
        hull.add(x, y)
    assert hull.result() == [[0, 0], [4, 0], [4, 4], [0, 4]]


def test_parse_object_define():
    d = parse_object_define("EXCLUDE_OBJECT_DEFINE NAME=a CENTER=1.5,2 POLYGON=[[0,0],[3,0],[3,4]]")
    assert d == {"name": "a", "center": [1.5, 2.0], "polygon": [[0.0, 0.0], [3.0, 0.0], [3.0, 4.0]]}
    assert parse_object_define("EXCLUDE_OBJECT_DEFINE CENTER=1,2") is None


@pytest.mark.parametrize("path,ok", [
    ("a.gcode", True), ("sub/b.GCO", True), ("c.g", True), ("d.gcode.3mf", False),
    (".helix_temp/x.gcode", False), ("sub/.hidden.gcode", False), ("notes.txt", False),
])
def test_is_analyzable(path, ok):
    assert analysis.is_analyzable(path) is ok


def test_record_current_compares_size_and_mtime():
    rec = {"schema": analysis.RECORD_SCHEMA, "file_size": 10, "file_mtime": 5.0}
    assert record_current(rec, 10, 5.0)
    assert not record_current(rec, 10, 6.0)
    assert not record_current(rec, 11, 5.0)
    assert not record_current(dict(rec, schema=0), 10, 5.0)
    assert not record_current(None, 10, 5.0)


# ============================================================================
# The layer index sidecar
# ============================================================================


class TestLayerIndex:
    def entries(self, gc, name):
        run(gc, name)
        lines = [json.loads(l) for l in
                 open(str(reader.layer_index_path(gc, name))).read().splitlines()]
        return lines[0], [l for l in lines if "layer" in l], lines

    def test_the_index_is_complete_for_the_files_identity(self, gc):
        run(gc, "orca_two_tool.gcode")
        identity = reader.file_identity(gc / "orca_two_tool.gcode")
        summary = reader.read_layer_index(
            reader.layer_index_path(gc, "orca_two_tool.gcode"), identity)
        assert summary is not None and summary.complete
        assert summary.last.layer == 3

    def test_each_start_resumes_a_scan_to_the_same_end_state(self, gc):
        name = "orca_two_tool.gcode"
        run(gc, name)
        data = (gc / name).read_bytes()
        whole = reader.scan_to_offset(io.BytesIO(data), len(data))
        _header, starts, _ = self.entries(gc, name)
        assert len(starts) == 3
        for s in starts:
            resumed = reader.scan_to_offset(io.BytesIO(data), len(data), s["offset"],
                                            reader.ModalState.from_dict(s["state"]))
            assert resumed.state_at_head == whole.state_at_head

    def test_a_follower_index_in_place_is_replaced_whole(self, gc):
        name = "no_define.gcode"
        path = reader.layer_index_path(gc, name)
        identity = reader.file_identity(gc / name)
        partial = reader.LayerIndexWriter(path, identity)
        partial.append(1, 30, reader.ModalState())
        run(gc, name)
        partial.append(2, 99, reader.ModalState())  # lands in the replaced file
        partial.close()
        summary = reader.read_layer_index(path, identity)
        assert summary.complete and summary.last.layer == 2 and summary.last.offset != 99


# ============================================================================
# The component
# ============================================================================


class FakeMetadataStorage:
    def __init__(self):
        self.entries: Dict[str, Dict[str, Any]] = {}

    def get(self, key, default=None):
        return self.entries.get(key, default)

    def insert(self, key, value):
        self.entries[key] = value


class FakeFileManager:
    def __init__(self):
        self.gcode_metadata = FakeMetadataStorage()

    def get_file_metadata(self, path):
        return self.gcode_metadata.get(path, {})


class FakeKlippyApis:
    def __init__(self, state="standby"):
        self.state = state

    async def query_objects(self, objects):
        return {"print_stats": {"state": self.state}}


class FakeHelix:
    def __init__(self, gc):
        self.server = FakeServer()
        self.gc_path = gc
        self.enabled = True
        self.database = FakeDatabase()
        self.file_manager = FakeFileManager()
        self.klippy_apis = FakeKlippyApis()
        self.feature_on = True

    async def feature_enabled(self, name):
        assert name == analysis.ANALYSIS_FEATURE
        return self.feature_on


async def make(gc, cpu_count=4, state="standby", files=None, memory_kb=1 << 20):
    if files is not None:
        for f in list(gc.iterdir()):
            if f.is_file() and f.name not in files:
                f.unlink()
    helix = FakeHelix(gc)
    helix.klippy_apis.state = state
    comp = HelixAnalysis(helix, cpu_count=cpu_count, memory_kb=memory_kb)
    comp.register()
    await comp.start()
    return helix, comp


async def ask(comp, filename):
    return await comp.handle_analysis(FakeRequest({"filename": filename}))


async def settle(comp):
    await comp.wait_idle()
    await asyncio.sleep(0)


class TestComponent:
    @pytest.mark.asyncio
    async def test_backfill_writes_a_record_per_file_and_notifies(self, gc):
        helix, comp = await make(gc)
        await settle(comp)
        stored = helix.database.ns[analysis.DB_NAMESPACE]
        assert sorted(stored) == sorted(p.name for p in FIXTURES.glob("*.gcode"))
        assert ("helix:analysis_ready", {"filename": "cura_mesh.gcode"}) in helix.server.events
        assert helix.server.notifications == [analysis.READY_EVENT]
        reply = await ask(comp, "cura_mesh.gcode")
        assert reply["status"] == "ready"
        assert reply["analysis"]["layers"]["count"] == 3

    @pytest.mark.asyncio
    async def test_generated_thumbnail_is_published_and_listed_in_metadata(self, gc):
        (gc / "sub").mkdir()
        shutil.move(str(gc / "cura_mesh.gcode"), str(gc / "sub" / "cura_mesh.gcode"))
        helix = FakeHelix(gc)
        helix.file_manager.gcode_metadata.entries["sub/cura_mesh.gcode"] = {"size": 1}
        comp = HelixAnalysis(helix, cpu_count=4, memory_kb=1 << 20)
        comp.register()
        await comp.start()
        await settle(comp)
        thumb = comp.records["sub/cura_mesh.gcode"]["thumbnail"]
        assert thumb["relative_path"] == "sub/.thumbs/cura_mesh-300x300.png"
        assert (gc / thumb["relative_path"]).read_bytes().startswith(b"\x89PNG")
        listed = helix.file_manager.gcode_metadata.entries["sub/cura_mesh.gcode"]["thumbnails"]
        assert listed == [{"width": 300, "height": 300, "size": thumb["size"],
                           "relative_path": ".thumbs/cura_mesh-300x300.png"}]

    @pytest.mark.asyncio
    async def test_a_changed_file_is_pending_until_reanalyzed(self, gc):
        helix, comp = await make(gc, files={"no_define.gcode"})
        await settle(comp)
        assert (await ask(comp, "no_define.gcode"))["status"] == "ready"
        path = gc / "no_define.gcode"
        path.write_bytes(path.read_bytes() + b"G1 X70 Y70 E9\n")
        assert (await ask(comp, "no_define.gcode"))["status"] == "pending"
        await settle(comp)
        reply = await ask(comp, "no_define.gcode")
        assert reply["status"] == "ready"
        assert reply["analysis"]["bounds"]["print"]["max"][:2] == [70.0, 70.0]

    @pytest.mark.asyncio
    @pytest.mark.parametrize("cpu_count, memory_kb, held", [
        (1, 1 << 20, True),
        (4, 1 << 20, False),
        (2, 117464, True),
        (2, None, True),  # None: the host's own memory is read, here a small one
    ])
    async def test_whether_a_print_holds_the_queue(
            self, gc, monkeypatch, cpu_count, memory_kb, held):
        monkeypatch.setattr(analysis.reader, "host_memory_kb", lambda: 117464)
        helix, comp = await make(gc, cpu_count=cpu_count, memory_kb=memory_kb,
                                 state="printing", files={"no_define.gcode"})
        if held:
            await asyncio.sleep(0.05)
            await helix.server.event_handlers["server:klippy_ready"][0]()
            await asyncio.sleep(0.05)
            assert comp.queue_held()
            assert comp.records == {}
            assert (await ask(comp, "no_define.gcode"))["status"] == "pending"
            await comp.on_job_state_changed(None, {}, {"state": "complete"})
        await settle(comp)
        assert "no_define.gcode" in comp.records

    @pytest.mark.asyncio
    async def test_a_print_starting_as_another_ends_keeps_the_hold(self, gc):
        """Both job events can arrive before the waiting queue runs."""
        helix, comp = await make(gc, cpu_count=2, memory_kb=117464, state="printing",
                                 files={"no_define.gcode"})
        await asyncio.sleep(0.05)
        await comp.on_job_state_changed(None, {}, {"state": "complete"})
        await comp.on_job_state_changed(None, {}, {"state": "printing"})
        await asyncio.sleep(0.05)
        assert not comp._runner.running
        assert "no_define.gcode" in comp._queue
        await comp.on_job_state_changed(None, {}, {"state": "complete"})
        await settle(comp)
        assert "no_define.gcode" in comp.records

    @pytest.mark.asyncio
    @pytest.mark.parametrize("memory_kb, held", [(117464, True), (1 << 20, False)])
    async def test_the_hold_follows_the_hosts_own_memory(self, gc, monkeypatch, memory_kb, held):
        monkeypatch.setattr(analysis.reader, "host_memory_kb", lambda: memory_kb)
        helix = FakeHelix(gc)
        helix.klippy_apis.state = "printing"
        comp = HelixAnalysis(helix, cpu_count=2)
        comp.register()
        await comp.start()
        assert comp.queue_held() is held
        await comp.close()

    @pytest.mark.asyncio
    async def test_klipper_restarting_mid_print_releases_the_queue(self, gc):
        helix, comp = await make(gc, cpu_count=2, memory_kb=117464, state="printing",
                                 files={"no_define.gcode"})
        helix.klippy_apis.state = "standby"
        await helix.server.event_handlers["server:klippy_ready"][0]()
        await settle(comp)
        assert "no_define.gcode" in comp.records

    @pytest.mark.asyncio
    async def test_switched_off_answers_disabled_and_drops_the_queue(self, gc):
        helix = FakeHelix(gc)
        helix.feature_on = False
        comp = HelixAnalysis(helix, cpu_count=4, memory_kb=1 << 20)
        comp.register()
        await comp.start()
        await settle(comp)
        assert comp.records == {}
        assert (await ask(comp, "no_define.gcode"))["status"] == "disabled"
        helix.feature_on = True
        assert (await ask(comp, "no_define.gcode"))["status"] == "pending"
        await settle(comp)
        assert set(comp.records) == {p.name for p in FIXTURES.glob("*.gcode")}

    @pytest.mark.asyncio
    async def test_bad_requests(self, gc):
        helix, comp = await make(gc, files=set())
        with pytest.raises(ServerError) as e:
            await ask(comp, "../etc/passwd.gcode")
        assert e.value.status_code == 400
        with pytest.raises(ServerError) as e:
            await ask(comp, "missing.gcode")
        assert e.value.status_code == 404

    @pytest.mark.asyncio
    async def test_delete_drops_record_index_and_generated_thumbnail(self, gc):
        helix, comp = await make(gc, files={"cura_mesh.gcode"})
        await settle(comp)
        record = comp.records["cura_mesh.gcode"]
        index = reader.layer_index_path(gc, "cura_mesh.gcode")
        thumb = gc / record["thumbnail"]["relative_path"]
        assert Path(index).exists() and thumb.exists()
        (gc / "cura_mesh.gcode").unlink()
        await comp.on_filelist_changed({"action": "delete_file",
                                        "item": {"root": "gcodes", "path": "cura_mesh.gcode"}})
        assert comp.records == {}
        assert analysis.DB_NAMESPACE not in helix.database.ns \
            or "cura_mesh.gcode" not in helix.database.ns[analysis.DB_NAMESPACE]
        assert not Path(index).exists() and not thumb.exists()

    @pytest.mark.asyncio
    async def test_move_keeps_the_record_and_index(self, gc):
        helix, comp = await make(gc, files={"no_define.gcode"})
        await settle(comp)
        (gc / "sub").mkdir()
        shutil.move(str(gc / "no_define.gcode"), str(gc / "sub" / "moved.gcode"))
        events = len(helix.server.events)
        await comp.on_filelist_changed({
            "action": "move_file", "item": {"root": "gcodes", "path": "sub/moved.gcode"},
            "source_item": {"root": "gcodes", "path": "no_define.gcode"}})
        await settle(comp)
        assert set(comp.records) == {"sub/moved.gcode"}
        assert len(helix.server.events) == events  # no second analysis
        assert comp.records["sub/moved.gcode"]["layers"]["index"] \
            == ".helix_index/sub/moved.gcode.layers.jsonl"
        assert Path(reader.layer_index_path(gc, "sub/moved.gcode")).exists()

class TestRecordFor:
    """record_for(): what the fit check waits on before an upload may start."""

    @pytest.mark.asyncio
    async def test_a_changed_file_is_analyzed_first_and_answered(self, gc):
        helix, comp = await make(gc, files={"no_define.gcode", "cura_mesh.gcode"})
        await settle(comp)
        current = await comp.record_for("no_define.gcode", 0.01)
        assert current is comp.records["no_define.gcode"]
        path = gc / "no_define.gcode"
        path.write_bytes(path.read_bytes() + b"G1 X71 Y71 E9\n")
        comp.enqueue("cura_mesh.gcode")
        record = await comp.record_for("no_define.gcode", 30.0)
        assert record is not None
        assert record["bounds"]["print"]["max"][:2] == [71.0, 71.0]
        assert not comp._waiters

    @pytest.mark.asyncio
    @pytest.mark.parametrize("why", ["held_past_the_timeout", "deleted_while_waiting", "missing"])
    async def test_no_record_answers_none(self, gc, why):
        helix, comp = await make(gc, cpu_count=1, state="printing", files={"no_define.gcode"})
        name = "nope.gcode" if why == "missing" else "no_define.gcode"
        timeout = 0.05 if why == "held_past_the_timeout" else 30.0
        waiting = asyncio.ensure_future(comp.record_for(name, timeout))
        await asyncio.sleep(0)
        if why == "deleted_while_waiting":
            await comp.forget(name)
        assert await waiting is None
        assert not comp._waiters


def test_checked_in_sidecar_is_what_analysis_writes(gc):
    """tests/unit/test_gcode_layer_index_sidecar.cpp builds the screen's index
    from this file; it must stay what the analyzer writes for the fixture."""
    run(gc, "orca_two_tool.gcode")
    written = open(reader.layer_index_path(gc, "orca_two_tool.gcode")).read().splitlines()
    pinned = (FIXTURES / "orca_two_tool.layers.jsonl").read_text().splitlines()
    assert len(written) == len(pinned)
    header_w, header_p = json.loads(written[0]), json.loads(pinned[0])
    assert header_w["file_size"] == header_p["file_size"]
    assert header_w["file_hash"] == header_p["file_hash"]
    assert [json.loads(l) for l in written[1:]] == [json.loads(l) for l in pinned[1:]]


# ============================================================================
# The worker process
# ============================================================================


def fake_worker(tmp_path, body):
    """A worker command running @p body (Python) instead of the analyzer;
    it appends a line to calls.log each time it starts."""
    script = tmp_path / "fake_worker.py"
    log = tmp_path / "calls.log"
    script.write_text("import sys, time\nopen(%r, 'a').write('x\\n')\n%s\n" % (str(log), body))
    return [sys.executable, str(script)], log


def calls(log):
    return len(log.read_text().splitlines()) if log.exists() else 0


class TestWorker:
    def test_the_worker_answers_what_the_in_process_pass_does(self, gc):
        import subprocess
        argv = analysis.worker_command(gc, "orca_two_tool.gcode")
        assert argv[-2:] == [str(gc), "orca_two_tool.gcode"]
        done = subprocess.run(argv, input=b"{}", stdout=subprocess.PIPE, timeout=60)
        assert done.returncode == 0
        out = analysis.decode_output(done.stdout)
        local = run(gc, "orca_two_tool.gcode")
        for key in ("analyzed_at",):
            out.record.pop(key)
            local.record.pop(key)
        assert out.record == local.record
        assert out.thumbnail_png == local.thumbnail_png

    def test_unreadable_output_is_a_failure(self):
        with pytest.raises(analysis.WorkerFailed):
            analysis.decode_output(b"Traceback ...")
        with pytest.raises(analysis.WorkerFailed):
            analysis.decode_output(json.dumps({"record": {"schema": 99}}).encode())

    @pytest.mark.asyncio
    async def test_a_crashing_worker_leaves_the_file_pending_and_retries_once(
            self, gc, tmp_path, monkeypatch):
        argv, log = fake_worker(tmp_path, "sys.exit(3)")
        monkeypatch.setattr(analysis, "worker_command", lambda root, rel: argv)
        helix, comp = await make(gc, files={"no_define.gcode"})
        await settle(comp)
        assert calls(log) == 2
        assert comp.records == {}
        assert (await ask(comp, "no_define.gcode"))["status"] == "failed"
        await settle(comp)
        assert calls(log) == 2
        # A new version of the file is tried again, with the real worker.
        monkeypatch.undo()
        path = gc / "no_define.gcode"
        path.write_bytes(path.read_bytes() + b"; changed\n")
        assert (await ask(comp, "no_define.gcode"))["status"] == "pending"
        await settle(comp)
        assert (await ask(comp, "no_define.gcode"))["status"] == "ready"

    @pytest.mark.asyncio
    async def test_a_worker_past_its_timeout_is_killed(self, gc, tmp_path, monkeypatch):
        # The timeout can land before an interpreter on a loaded host has run a
        # line of the worker, so the attempts are counted at the spawn, not by
        # anything the worker does.
        argv, _ = fake_worker(tmp_path, "time.sleep(120)")
        monkeypatch.setattr(analysis, "worker_command", lambda root, rel: argv)
        monkeypatch.setattr(analysis, "worker_timeout", lambda size: 0.3)
        spawned = []
        real_spawn = asyncio.create_subprocess_exec

        async def spawn(*args, **kwargs):
            proc = await real_spawn(*args, **kwargs)
            spawned.append(proc)
            return proc
        monkeypatch.setattr(asyncio, "create_subprocess_exec", spawn)
        helix, comp = await make(gc, files={"no_define.gcode"})
        await asyncio.wait_for(settle(comp), 60)
        assert [p.returncode for p in spawned] == [-signal.SIGKILL] * 2
        assert not comp._runner.running

    @pytest.mark.asyncio
    async def test_shutdown_kills_the_worker(self, gc, tmp_path, monkeypatch):
        argv, log = fake_worker(tmp_path, "time.sleep(60)")
        monkeypatch.setattr(analysis, "worker_command", lambda root, rel: argv)
        helix, comp = await make(gc, files={"no_define.gcode"})
        for _ in range(100):
            if comp._runner.running and calls(log):
                break
            await asyncio.sleep(0.02)
        proc = comp._runner.proc
        assert proc is not None and proc.returncode is None
        await asyncio.wait_for(comp.close(), 5)
        assert proc.returncode is not None

    @pytest.mark.asyncio
    async def test_close_returns_once_the_queue_has_stopped(self, gc):
        # A queue left starting a worker wedges the loop's teardown: its
        # cancel-all also cancels the pipe connection the spawn waits on.
        helix, comp = await make(gc, files={"no_define.gcode"})
        await asyncio.wait_for(comp.close(), 5)
        assert comp._queue._task.done()
        assert not comp._runner.running

    @pytest.mark.asyncio
    async def test_a_print_starting_on_one_core_kills_the_worker_and_requeues(
            self, gc, tmp_path, monkeypatch):
        argv, log = fake_worker(tmp_path, "time.sleep(60)")
        monkeypatch.setattr(analysis, "worker_command", lambda root, rel: argv)
        helix, comp = await make(gc, cpu_count=1, files={"no_define.gcode"})
        for _ in range(100):
            if comp._runner.running and calls(log):
                break
            await asyncio.sleep(0.02)
        proc = comp._runner.proc
        monkeypatch.undo()
        await comp.on_job_state_changed(None, {}, {"state": "printing"})
        await asyncio.wait_for(proc.wait(), 5)
        await asyncio.sleep(0.05)
        assert comp.records == {}
        assert "no_define.gcode" in comp._queue
        await comp.on_job_state_changed(None, {}, {"state": "complete"})
        await settle(comp)
        assert "no_define.gcode" in comp.records

    @pytest.mark.asyncio
    async def test_a_print_starting_while_the_worker_spawns_still_stops_it(
            self, gc, tmp_path, monkeypatch):
        """Moonraker announces an upload-and-print's file just before its print."""
        argv, _log = fake_worker(tmp_path, "time.sleep(60)")
        monkeypatch.setattr(analysis, "worker_command", lambda root, rel: argv)
        helix, comp = await make(gc, cpu_count=2, memory_kb=117464,
                                 files={"no_define.gcode"})
        spawn = asyncio.create_subprocess_exec
        procs = []

        async def spawn_as_a_print_starts(*args, **kwargs):
            proc = await spawn(*args, **kwargs)
            procs.append(proc)
            await comp.on_job_state_changed(None, {}, {"state": "printing"})
            return proc

        monkeypatch.setattr(asyncio, "create_subprocess_exec", spawn_as_a_print_starts)
        for _ in range(100):
            if procs:
                break
            await asyncio.sleep(0.02)
        monkeypatch.undo()
        await asyncio.wait_for(procs[0].wait(), 5)
        await asyncio.sleep(0.05)
        assert "no_define.gcode" in comp._queue
        await comp.on_job_state_changed(None, {}, {"state": "complete"})
        await settle(comp)
        assert "no_define.gcode" in comp.records


class TestRobustness:

    def test_an_unterminated_thumbnail_does_not_swallow_later_comments(self):
        c = analysis.AnalysisCollector(want_thumbnail=True)
        c.comment(None, b"; thumbnail begin 32x32 100", 0)
        c.comment(None, b"; iVBORw0KGgo=", 0)
        c.comment(None, b";TYPE:WALL-OUTER", 0)
        c.comment(None, b"; nozzle_diameter = 0.4", 0)
        assert c.feature == "WALL-OUTER"
        assert c.config.get("nozzle_diameter") == "0.4"
        assert c.thumbnails == []

    def test_a_thumbnail_past_the_cap_is_dropped_as_it_grows(self, monkeypatch):
        monkeypatch.setattr(analysis, "MAX_EMBEDDED_THUMB_B64", 100)
        c = analysis.AnalysisCollector(want_thumbnail=True)
        c.comment(None, b"; thumbnail begin 32x32 100", 0)
        for _ in range(10):
            c.comment(None, b"; " + b"A" * 40, 0)
        assert c._thumb is None
        c.comment(None, b"; thumbnail end", 0)
        assert c.thumbnails == []

    def test_an_absurd_move_is_clipped_to_the_grid(self):
        import time
        fp = analysis.Footprint()
        started = time.monotonic()
        fp.segment(0.0, 0.0, 0.0, 0.0, 0.2, 0)
        fp.segment(0.0, 0.0, 1e9, 0.0, 0.2, 0)
        fp.segment(-1e12, -1e12, 1e12, 1e12, 0.2, 0)
        assert time.monotonic() - started < 1.0
        n = analysis.FOOTPRINT_CELLS
        row = n // 2
        assert all(fp._height[row * n + x] for x in range(n // 2, n))
        assert all(fp._height[k * n + k] for k in range(n))

    @pytest.mark.asyncio
    async def test_a_file_deleted_during_its_pass_leaves_no_record(self, gc, monkeypatch):
        helix, comp = await make(gc, files=set())
        real = comp._run_worker

        async def delete_meanwhile(path, metadata, size):
            out = await real(path, metadata, size)
            (gc / path).unlink()
            return out

        monkeypatch.setattr(comp, "_run_worker", delete_meanwhile)
        shutil.copy(str(FIXTURES / "no_define.gcode"), str(gc / "no_define.gcode"))
        await comp.on_filelist_changed({"action": "create_file",
                                        "item": {"root": "gcodes", "path": "no_define.gcode"}})
        await settle(comp)
        assert comp.records == {}
        assert analysis.DB_NAMESPACE not in helix.database.ns or \
            helix.database.ns[analysis.DB_NAMESPACE] == {}
        assert not os.path.exists(reader.layer_index_path(gc, "no_define.gcode"))
        assert not [e for e in helix.server.events if e[0] == analysis.READY_EVENT]

    @pytest.mark.asyncio
    async def test_a_file_changed_during_its_pass_is_analyzed_again(self, gc, monkeypatch):
        helix, comp = await make(gc, files=set())
        real = comp._run_worker
        changed = []

        async def change_once(path, metadata, size):
            out = await real(path, metadata, size)
            if not changed:
                changed.append(1)
                with open(str(gc / path), "ab") as f:
                    f.write(b"; edited\n")
            return out

        monkeypatch.setattr(comp, "_run_worker", change_once)
        shutil.copy(str(FIXTURES / "no_define.gcode"), str(gc / "no_define.gcode"))
        await comp.on_filelist_changed({"action": "create_file",
                                        "item": {"root": "gcodes", "path": "no_define.gcode"}})
        await settle(comp)
        record = comp.records["no_define.gcode"]
        assert record["file_size"] == (gc / "no_define.gcode").stat().st_size

async def restart(gc, database, files=None):
    """A second component on the same database, as after a Moonraker restart."""
    helix = FakeHelix(gc)
    helix.database = database
    comp = HelixAnalysis(helix, cpu_count=4, memory_kb=1 << 20)
    comp.register()
    await comp.start()
    return helix, comp


class TestPersistence:
    @pytest.mark.asyncio
    @pytest.mark.parametrize("database", [FakeDatabase, NsItemsOnlyDatabase])
    async def test_a_restart_keeps_current_records_and_drops_vanished_ones(
            self, gc, tmp_path, monkeypatch, database):
        helix, comp = await make(gc, files={"no_define.gcode", "cura_mesh.gcode"})
        await settle(comp)
        db = database()
        db.ns = helix.database.ns
        (gc / "cura_mesh.gcode").unlink()
        argv, log = fake_worker(tmp_path, "sys.exit(3)")
        monkeypatch.setattr(analysis, "worker_command", lambda root, rel: argv)
        helix2, comp2 = await restart(gc, db)
        await settle(comp2)
        assert calls(log) == 0
        assert helix2.server.events == []
        assert (await ask(comp2, "no_define.gcode"))["status"] == "ready"
        assert set(comp2.records) == {"no_define.gcode"}
        assert set(db.ns[analysis.DB_NAMESPACE]) == {"no_define.gcode"}

    @pytest.mark.asyncio
    async def test_a_file_that_failed_twice_stays_failed_across_a_restart(
            self, gc, tmp_path, monkeypatch):
        argv, log = fake_worker(tmp_path, "sys.exit(3)")
        monkeypatch.setattr(analysis, "worker_command", lambda root, rel: argv)
        helix, comp = await make(gc, files={"no_define.gcode"})
        await settle(comp)
        assert calls(log) == 2
        helix2, comp2 = await restart(gc, helix.database)
        await settle(comp2)
        assert calls(log) == 2
        assert (await ask(comp2, "no_define.gcode"))["status"] == "failed"
        await settle(comp2)
        assert calls(log) == 2

    @pytest.mark.asyncio
    @pytest.mark.parametrize("what", ["changed", "deleted"])
    async def test_a_new_or_gone_file_drops_its_stored_failure(
            self, gc, tmp_path, monkeypatch, what):
        argv, log = fake_worker(tmp_path, "sys.exit(3)")
        monkeypatch.setattr(analysis, "worker_command", lambda root, rel: argv)
        helix, comp = await make(gc, files={"no_define.gcode"})
        await settle(comp)
        assert helix.database.ns[analysis.DB_FAILURES_NAMESPACE]
        monkeypatch.undo()
        path = gc / "no_define.gcode"
        if what == "changed":
            path.write_bytes(path.read_bytes() + b"; changed\n")
            _, comp2 = await restart(gc, helix.database)
            await settle(comp2)
            assert (await ask(comp2, "no_define.gcode"))["status"] == "ready"
        else:
            path.unlink()
            await comp.on_filelist_changed({"action": "delete_file",
                                            "item": {"root": "gcodes", "path": "no_define.gcode"}})
        assert helix.database.ns.get(analysis.DB_FAILURES_NAMESPACE, {}) == {}


@pytest.mark.asyncio
async def test_startup_prunes_stale_indexes_but_not_the_ones_recovery_uses(gc):
    import os
    stale = reader.layer_index_path(gc, "gone.gcode")
    used = reader.layer_index_path(gc, "printing_copy.gcode")
    for path in (stale, used):
        os.makedirs(os.path.dirname(path), exist_ok=True)
        open(path, "w").write('{"format": 1}\n')
    helix = FakeHelix(gc)
    helix.plr = types.SimpleNamespace(protected_index_paths=lambda: [used])
    comp = HelixAnalysis(helix, cpu_count=4, memory_kb=1 << 20)
    comp.register()
    await comp.start()
    await settle(comp)
    assert not os.path.exists(stale)
    assert os.path.exists(used)


# ============================================================================
# Pressure advance set by the file
# ============================================================================

class TestSetsPressureAdvance:
    """A slicer filament profile with pressure advance enabled sends
    SET_PRESSURE_ADVANCE itself, which replaces a measured value for the job."""

    @pytest.mark.parametrize("body, sets", [
        ("SET_PRESSURE_ADVANCE ADVANCE=0.045\n", True),
        ("SET_PRESSURE_ADVANCE SMOOTH_TIME=0.04\n", False),
        ("", False),
    ])
    def test_only_an_advance_counts(self, gc, body, sets):
        (gc / "pa.gcode").write_text("G28\nG1 X10 Y10 F3000\n" + body + "G1 X20 E1 F1200\n")
        assert run(gc, "pa.gcode").record["sets_pressure_advance"] is sets
