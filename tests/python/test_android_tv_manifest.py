# SPDX-License-Identifier: GPL-3.0-or-later
"""Android TV packaging: the manifest must offer a Leanback launcher entry,
keep phones installable, and point at a banner of the size TV launchers expect."""
import struct
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RES = ROOT / "android/app/src/main/res"
NS = "{http://schemas.android.com/apk/res/android}"
MANIFEST = ET.parse(ROOT / "android/app/src/main/AndroidManifest.xml").getroot()


def _launcher_categories():
    act = next(
        a for a in MANIFEST.iter("activity") if a.get(NS + "name").endswith(".HelixActivity")
    )
    return [
        {c.get(NS + "name") for c in f.iter("category")} for f in act.findall("intent-filter")
    ]


def test_leanback_launcher_filter_present_beside_phone_launcher():
    cats = _launcher_categories()
    assert any("android.intent.category.LEANBACK_LAUNCHER" in c for c in cats)
    assert any("android.intent.category.LAUNCHER" in c for c in cats)


def test_tv_features_are_not_required():
    feats = {f.get(NS + "name"): f.get(NS + "required") for f in MANIFEST.iter("uses-feature")}
    assert feats.get("android.hardware.touchscreen") == "false"
    assert feats.get("android.software.leanback") == "false"


def test_banner_resource_exists_at_320x180():
    ref = MANIFEST.find("application").get(NS + "banner")
    assert ref and ref.startswith("@drawable/")
    png = RES / "drawable-xhdpi" / (ref.split("/")[1] + ".png")
    data = png.read_bytes()
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    assert struct.unpack(">II", data[16:24]) == (320, 180)
