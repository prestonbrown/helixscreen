#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""translations/weblate/component.json describes the repository, and a Weblate-style
edit of one locale file passes the locale-file checks a Weblate pull request runs."""

import json
import shutil
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(ROOT / "scripts"))

pytest.importorskip("ruamel.yaml")

from translations.plural_forms import plural_dir  # noqa: E402
import check_weblate_component as component  # noqa: E402


def copy_tree(tmp_path: Path) -> Path:
    root = tmp_path / "repo"
    (root / "translations/weblate").mkdir(parents=True)
    (root / "docs/devel").mkdir(parents=True)
    for p in (ROOT / "translations").glob("*.yml"):
        shutil.copy(p, root / "translations" / p.name)
    shutil.copytree(plural_dir(ROOT / "translations"), plural_dir(root / "translations"))
    shutil.copy(ROOT / component.COMPONENT, root / component.COMPONENT)
    shutil.copy(ROOT / component.DOC, root / component.DOC)
    return root


def test_component_matches_the_repository(tmp_path):
    assert component.check(copy_tree(tmp_path)) == []


@pytest.mark.parametrize("key, change, expected", [
    ("filemask", lambda v: "translations/??.yml", ["misses"]),
    ("filemask", lambda v: "translations/*/*.yml", ["plural files", "translations/plurals/ru.yml"]),
    ("language_regex", lambda v: "^.*$", ["en-GB"]),
    ("check_flags", lambda v: v.replace("|\\{\\}", ""), ["placeholder flag"]),
], ids=["mask misses a locale", "mask reaches plurals", "filter shows a variant", "flag dropped"])
def test_a_wrong_setting_is_reported(tmp_path, key, change, expected):
    root = copy_tree(tmp_path)
    path = root / component.COMPONENT
    cfg = json.loads(path.read_text())
    cfg["component"][key] = change(cfg["component"][key])
    path.write_text(json.dumps(cfg))
    found = component.check(root)
    assert any(all(part in m for part in expected) for m in found), found


def test_drift_names_every_setting_the_live_component_gets_wrong():
    wanted = json.loads((ROOT / component.COMPONENT).read_text())["component"]
    unnamed = dict(wanted, merge_style="rebase",
                   file_format_params=dict(wanted["file_format_params"], extra_option=1))
    assert component.drift(wanted, unnamed) == []
    live = dict(wanted, language_regex="^[^.]+$", edit_template=True)
    live["file_format_params"] = dict(wanted["file_format_params"], yaml_line_wrap="80")
    found = component.drift(wanted, live)
    assert len(found) == 3
    assert any("language_regex" in m for m in found)
    assert any("file_format_params" in m for m in found)


def test_live_extras_names_an_addon_a_hidden_language_and_a_readonly_miscount(tmp_path):
    # Only the `locale` unit is read-only: plural forms are not in Weblate's files.
    root, want = copy_tree(tmp_path), 1
    cfg = json.loads((root / component.COMPONENT).read_text())["component"]
    good = [{"code": "en", "readonly": 999}, {"code": "de", "readonly": want}]
    assert component.live_extras(root, cfg, {"addons": []},
                                 [{"code": "de"}, {"code": "zh_Hans"}], good) == []
    live = {"addons": [{"name": "weblate.cleanup.generic"}]}
    stats = [{"code": "de", "readonly": want - 1}]
    found = component.live_extras(root, cfg, live, [{"code": "en_GB"}], stats)
    assert len(found) == 3
    assert any("weblate.cleanup.generic" in m for m in found)
    assert any("en_GB" in m for m in found)
    assert any("read-only" in m for m in found)
