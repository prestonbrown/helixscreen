# SPDX-License-Identifier: GPL-3.0-or-later
"""The shipped layout templates are what scripts/gen_layout_templates.py writes."""
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def test_shipped_templates_match_the_generator(tmp_path):
    subprocess.run([sys.executable, str(ROOT / "scripts/gen_layout_templates.py"), str(tmp_path)],
                   check=True)
    shipped = ROOT / "assets/config/layout_templates"
    names = sorted(p.name for p in tmp_path.glob("*.json"))
    assert names == ["glance.json", "pro.json"]
    for name in names:
        assert (tmp_path / name).read_text() == (shipped / name).read_text(), (
            f"{name} differs from the generator: rerun scripts/gen_layout_templates.py")
