# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests for scripts/doc_screenshots.py: the doc-image manifest and its capture."""

import sys
import textwrap
from pathlib import Path

import pytest

REPO_ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import doc_screenshots  # noqa: E402
from doc_screenshots import ManifestError, load_manifest, recipe_tokens  # noqa: E402

doc_screenshots.SETTLE_SECONDS = 0


def write(tmp_path: Path, body: str) -> Path:
    path = tmp_path / "doc-screenshots.yml"
    path.write_text(textwrap.dedent(body))
    return path


@pytest.mark.parametrize(
    "entry, reason",
    [
        ("{path: docs/images/a.png, kind: app, recipe: home, steps: [navigate home]}", "both"),
        ("{path: docs/images/a.png, kind: app}", "recipe"),
        ("{path: docs/images/a.png, kind: app, recipe: no-such-token}", "no-such-token"),
        ("{path: docs/images/a.png, kind: manual, source: x}", "recapture"),
        ("{path: docs/images/a.png, kind: manual, source: x, recapture: y, recipe: home}", "manual"),
        ("{kind: app, recipe: home}", "path"),
        ("{path: docs/images/a.png, kind: video, recipe: home}", "kind"),
        (
            "{path: docs/images/a.png, kind: app, recipe: home, markers: [{n: 1, widget: a}, {n: 1, widget: b}]}",
            "marker 1",
        ),
        ("{path: docs/images/a.png, kind: app, recipe: home, size: 800by480}", "size"),
    ],
)
def test_rejects_malformed_entries(tmp_path, entry, reason):
    with pytest.raises(ManifestError) as err:
        load_manifest(write(tmp_path, f"images:\n  - {entry}\n"))
    assert reason in str(err.value)


def test_the_repo_manifest_loads():
    entries = load_manifest(REPO_ROOT / "docs" / "images" / "doc-screenshots.yml")
    assert len(entries) > 100


# --- capture: marker placement and the ctl calls ------------------------------

from doc_screenshots import (  # noqa: E402
    Box,
    CaptureError,
    Entry,
    Marker,
    capture,
    marker_points,
)


class FakeSession:
    """Records ctl calls; answers geom with fixed boxes and writes a blank PNG."""

    def __init__(self, boxes):
        self.calls = []
        self.boxes = boxes

    def ctl(self, *args):
        self.calls.append(args)
        if args[0] == "geom":
            if args[1] not in self.boxes:
                raise RuntimeError(f"ctl geom {args[1]}: Error: Widget not found: {args[1]}")
            b = self.boxes[args[1]]
            hidden = args[1] in getattr(self, "hidden", ())
            # The shape `helix-screen ctl geom` prints.
            return {"widgets": [{"name": args[1], "x": b.x, "y": b.y, "w": b.w, "h": b.h,
                                 "hidden": hidden}]}
        if args[0] == "screenshot":
            from PIL import Image

            Image.new("RGB", (800, 480)).save(args[1])
        return {}


def test_capture_runs_recipe_steps_uses_stable_and_crops(tmp_path):
    entry = Entry(
        path="docs/images/user/x.png",
        kind="app",
        steps=("navigate filament",),
        crop="card",
        margin=10,
        markers=(Marker(1, "btn", "center"),),
    )
    session = FakeSession({"card": Box(100, 100, 200, 100), "btn": Box(150, 120, 20, 20)})
    out = capture(entry, session, tmp_path)
    assert ("navigate", "filament") in session.calls
    shot = [c for c in session.calls if c[0] == "screenshot"][0]
    assert "--stable" in shot
    # Animations and the mock's simulation are stopped for the shot, then resumed.
    names = [c[0] for c in session.calls]
    assert names.index("freeze") < names.index("screenshot") < names.index("unfreeze")
    from PIL import Image

    img = Image.open(out)
    # crop box grown by the margin on every side
    assert img.size == (220, 120)


from doc_screenshots import run  # noqa: E402


def test_run_counts_and_skips_manual(tmp_path, capsys):
    entries = [
        Entry(path="docs/images/a.png", kind="app", steps=("navigate home",)),
        Entry(path="docs/images/m.png", kind="manual", source="s", recapture="r"),
        Entry(path="docs/images/b.png", kind="app", steps=("navigate home",), crop="gone"),
    ]
    sessions = []

    class Factory(FakeSession):
        def __init__(self, env, size, wizard=None):
            super().__init__({})
            sessions.append(self)

        def __enter__(self):
            return self

        def __exit__(self, *exc):
            pass

        def ctl(self, *args):
            if args[0] == "geom":
                raise RuntimeError(f"Widget not found: {args[1]}")
            return super().ctl(*args)

    rc = run(entries, Factory, tmp_path)
    out = capsys.readouterr().out
    assert rc == 1
    assert "captured 1, failed 1, skipped 1 (manual)" in out
    assert "docs/images/b.png" in out and "gone" in out
    # A fresh app per capture: a recipe that leaves a mode open (Home edit mode)
    # must not leak into the next capture.
    assert len(sessions) == 2
    assert (tmp_path / "docs/images/a.png").exists()


@pytest.mark.parametrize(
    "boxes, hidden, reason",
    [
        ({"card": Box(100, 100, 200, 100)}, (), "btn"),  # marker widget missing
        ({"card": Box(100, 100, 200, 100), "btn": Box(150, 120, 20, 20)}, ("btn",), "hidden"),
        ({"card": Box(100, 100, 200, 100), "btn": Box(150, 120, 0, 20)}, (), "zero size"),
        ({"card": Box(100, 100, 200, 100), "btn": Box(600, 400, 20, 20)}, (), "outside"),
        ({"card": Box(100, 100, 200, 100), "btn": Box(150, 120, 20, 20)}, ("card",), "hidden"),
    ],
)
def test_capture_fails_loudly_on_a_bad_widget(tmp_path, boxes, hidden, reason):
    entry = Entry(path="docs/images/user/x.png", kind="app", steps=("navigate filament",),
                  crop="card", markers=(Marker(1, "btn", "center"),))
    session = FakeSession(boxes)
    session.hidden = hidden
    with pytest.raises(CaptureError) as err:
        capture(entry, session, tmp_path)
    assert "docs/images/user/x.png" in str(err.value) and reason in str(err.value)
    assert not (tmp_path / entry.path).exists()


def test_wizard_launch_shows_the_step_instead_of_skipping_it():
    plain = doc_screenshots.launch_flags(None, (800, 480), "/tmp/s.sock")
    assert "--skip-wizard" in plain and "--wizard-step" not in plain
    wiz = doc_screenshots.launch_flags("connection", (800, 480), "/tmp/s.sock")
    assert "--skip-wizard" not in wiz
    assert wiz[wiz.index("--wizard-step") + 1] == "5"
    assert doc_screenshots.launch_flags("printer_identify", (800, 480), "/tmp/s.sock")[
        wiz.index("--wizard-step") + 1] == "6"


def test_wizard_step_names_follow_the_app_enum():
    import re

    header = (REPO_ROOT / "include/wizard_step.h").read_text()
    body = header[header.index("enum class StepId {"):].split("};")[0]
    names = re.findall(r"^\s*([A-Z]\w*)", body.split("{", 1)[1], re.M)
    snake = [re.sub(r"(?<!^)(?=[A-Z])", "_", n).lower() for n in names]
    assert list(doc_screenshots.WIZARD_STEPS) == snake
