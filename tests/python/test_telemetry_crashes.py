#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Tests for telemetry-crashes.py -- symbol fetch URLs, Thumb-bit masking, and
anomaly grouping.

Each case here pins behaviour that previously degraded silently: a wrong
fallback URL, an unmasked Thumb return address, and an ASLR-randomized
group key all produce a plausible-looking report rather than an error.
"""

import importlib
import sys
from pathlib import Path

import pytest

scripts_dir = Path(__file__).parent.parent.parent / "scripts"
sys.path.insert(0, str(scripts_dir))

tc = importlib.import_module("telemetry-crashes")


# Symbol fetch URLs

def test_symbols_come_from_r2_then_the_release_asset_then_gh(monkeypatch, tmp_path):
    attempted = []

    def fake_download(url, dest):
        attempted.append(url)
        return 404

    def fake_run(argv, **kwargs):
        attempted.append(" ".join(argv[:4]))
        if argv[0] == "gh":  # a draft release 404s on its public URL but downloads through gh
            Path(argv[argv.index("--output") + 1]).write_bytes(b"stub")
        else:  # zstd decompress
            Path(argv[argv.index("-o") + 1]).write_text("00001000 T foo()\n")

    monkeypatch.setattr(tc, "_http_download", fake_download)
    monkeypatch.setattr(tc.subprocess, "run", fake_run)
    monkeypatch.setattr(tc.shutil, "which", lambda name: f"/usr/bin/{name}")
    assert tc.SymbolCache()._fetch_symbols("0.99.96", "pi32", tmp_path / "pi32.sym") is True

    # R2 is flat; release assets are named symbols-<platform>, older ones without
    # the prefix.
    wanted = ["releases.helixscreen.org/symbols/v0.99.96/pi32.sym.zst",
              "download/v0.99.96/symbols-pi32.sym.zst", "download/v0.99.96/pi32.sym.zst",
              "gh release download v0.99.96"]
    at = [next(i for i, a in enumerate(attempted) if a.endswith(w)) for w in wanted]
    assert at == sorted(at), attempted

    monkeypatch.setattr(tc.shutil, "which", lambda name: None if name == "gh" else "/usr/bin/zstd")
    cache = tc.SymbolCache()
    attempted.clear()
    assert cache._fetch_symbols("0.99.96", "pi32", tmp_path / "pi32.sym") is False
    assert not any(a.startswith("gh ") for a in attempted)
    assert any("symbols not available" in w for w in cache.warnings)


# Thumb-bit masking

@pytest.fixture
def symbols():
    # foo() at 0x1000, bar() at 0x2000, helix_lvgl_anomaly at 0x3000
    return tc.SymbolTable([(0x1000, "foo()"), (0x2000, "bar()"), (0x3000, "helix_lvgl_anomaly")])


# nm addresses never carry the Thumb bit; aarch64 and MIPS addresses are exact.
@pytest.mark.parametrize("platform, resolved", [
    ("ad5m", "bar()"), ("cc1", "bar()"), ("pi32", "bar()"),
    ("pi", "bar()+0x1"), ("k1", "bar()+0x1"),
])
def test_the_thumb_bit_is_masked_on_arm32_only(symbols, platform, resolved):
    frames = tc.resolve_backtrace(["0x2001"], platform, symbols, load_base="0x0")
    assert frames[0]["resolved"] == resolved


# Anomaly grouping

def _anomaly(lr, anchor, device="dev1", ts="2026-08-13T00:00:00Z"):
    return {
        "event": "error_encountered",
        "code": "bg_tok_expired_check",
        "category": "display",
        "device_id": device,
        "timestamp": ts,
        "uptime_sec": 1,
        "context": f"lr={lr} tid=0x1 (likely L081 Mechanism C) | runtime_anchor={anchor}",
    }


class _NoSymbols(tc.SymbolCache):
    def get(self, version, platform, board=None):
        return None


def test_unresolved_anomalies_group_by_callsite():
    # Offsets from the runtime anchor survive a new load base; the raw LR does not.
    moved = [_anomaly("0xaaaa1000", "0xaaaa2000"), _anomaly("0xbbbb1000", "0xbbbb2000"),
             _anomaly("0xcccc1000", "0xcccc2000")]
    other = _anomaly("0xbbbb1800", "0xbbbb2000")
    old = _anomaly("0xaaaa1000", "0x0")
    old["context"] = "lr=0xaaaa1000 tid=0x1"  # a bundle with no anchor
    result = tc.analyze_anomalies([*moved, other, old], [], _NoSymbols(), platform_override="pi32")

    assert result["total_anomalies"] == 5
    groups = {g["lr_symbol"]: g["count"] for g in result["groups"]}
    assert sorted(groups.values()) == [1, 1, 3], groups
    assert groups["0xaaaa1000"] == 1
    # An offset is only comparable within one binary, so the key says which.
    assert all("pi32" in key and "unresolved" in key for key in groups if key != "0xaaaa1000")


# Which symbol map a crash resolves against

# A device moved from a cc1 build to armv7 keeps its old crash on the cc1 map,
# and one with no session in the window is not guessed from its addresses.
@pytest.mark.parametrize("session, crashed_on, override, platform", [
    ("armv7", "cc1", None, "cc1"),
    (None, "k2", None, "k2"),
    (None, "k2", "pi", "pi"),
])
def test_which_platform_a_crash_resolves_against(session, crashed_on, override, platform):
    sessions = [{"event": "session", "device_id": "dev", "app": {"platform": session}}]
    crash = {"device_id": "dev", "app_version": "1.1.2", "app_platform": crashed_on,
             "backtrace": ["0x400000", "0x401000"]}
    device_map = tc.build_device_platform_map(sessions if session else [])
    assert tc.get_platform(crash, device_map, override=override) == platform


@pytest.mark.parametrize("platform, board, expected", [
    # 1.2 publishes the CC1 and AD5M binary once, as armv7; 1.1.x per board.
    ("armv7", "cc1", ["armv7", "cc1"]),
    ("cc1", "cc1", ["cc1", "armv7"]),
    ("ad5m", "ad5m", ["ad5m", "armv7"]),
    # The mips build covers the K1 family and the AD5X.
    ("mips", "ad5x", ["mips", "ad5x"]),
    # No board reported: every board the shared build covers, in table order.
    ("armv7", "", ["armv7", "cc1", "ad5m"]),
    ("armv7", None, ["armv7", "cc1", "ad5m"]),
    # A board the shared build does not cover is not guessed at.
    ("armv7", "generic", ["armv7"]),
    ("k1", "", ["k1", "mips"]),
    # Boards with a build of their own never borrow another's map.
    ("k2", "k2", ["k2"]),
    ("pi", "generic", ["pi"]),
    ("pi32", "", ["pi32"]),
])
def test_symbol_platform_candidates(platform, board, expected):
    assert tc.symbol_platform_candidates(platform, board) == expected


@pytest.mark.parametrize("platform, board, tried, found", [
    # 1.1.2 published CC1 symbols as cc1.sym and no armv7.sym.
    ("armv7", "cc1", ["armv7", "cc1"], True),
    ("k2", "k2", ["k2"], False),  # never another board's map
])
def test_the_symbol_cache_tries_only_this_boards_names(monkeypatch, tmp_path, platform, board, tried,
                                                       found):
    monkeypatch.setattr(tc, "CACHE_DIR", tmp_path)
    fetched = []

    def fake_fetch(self, version, name, sym_path):
        fetched.append(name)
        if name != "cc1":
            return False
        sym_path.write_text("00001000 T crash_signal_handler\n00002000 T foo\n")
        return True

    monkeypatch.setattr(tc.SymbolCache, "_fetch_symbols", fake_fetch)
    cache = tc.SymbolCache()
    table = cache.get("1.1.2", platform, board=board)
    assert fetched == tried
    assert (table is not None) == found
    if found:
        assert table.lookup(0x2004) == "foo+0x4" and cache.warnings == []


def test_anomaly_platform_comes_from_its_session_not_the_devices_last():
    """An anomaly takes the platform of the session it happened in."""
    sessions = [
        {"event": "session", "device_id": "dev1", "timestamp": "2026-08-01T00:00:00Z",
         "app": {"platform": "cc1", "version": "1.1.2"}},
        {"event": "session", "device_id": "dev1", "timestamp": "2026-08-20T00:00:00Z",
         "app": {"platform": "armv7", "version": "1.2.0"}},
    ]
    seen = []

    class _Record(tc.SymbolCache):
        def get(self, version, platform, board=None):
            seen.append((version, platform))
            return None

    tc.analyze_anomalies([_anomaly("0x1000", "0x2000")], sessions, _Record())
    assert seen == [("1.1.2", "cc1")]
