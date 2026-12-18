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

import check_translation_files as files_gate  # noqa: E402
from translations.plural_forms import plural_dir  # noqa: E402
import check_weblate_component as component  # noqa: E402
from translations.yaml_manager import canonical_text  # noqa: E402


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


def test_a_mask_that_misses_a_locale_is_reported(tmp_path):
    root = copy_tree(tmp_path)
    path = root / component.COMPONENT
    cfg = json.loads(path.read_text())
    cfg["component"]["filemask"] = "translations/??.yml"
    path.write_text(json.dumps(cfg))
    assert any("misses" in m for m in component.check(root))


def test_a_mask_that_reaches_the_plural_files_is_reported(tmp_path):
    root = copy_tree(tmp_path)
    path = root / component.COMPONENT
    cfg = json.loads(path.read_text())
    cfg["component"]["filemask"] = "translations/*/*.yml"
    path.write_text(json.dumps(cfg))
    found = component.check(root)
    assert any("plural files" in m and "translations/plurals/ru.yml" in m for m in found)


def test_a_filter_that_shows_a_variant_is_reported(tmp_path):
    root = copy_tree(tmp_path)
    path = root / component.COMPONENT
    cfg = json.loads(path.read_text())
    cfg["component"]["language_regex"] = "^.*$"
    path.write_text(json.dumps(cfg))
    assert any("en-GB" in m for m in component.check(root))


def test_a_flag_that_drops_a_field_kind_is_reported(tmp_path):
    root = copy_tree(tmp_path)
    path = root / component.COMPONENT
    cfg = json.loads(path.read_text())
    cfg["component"]["check_flags"] = cfg["component"]["check_flags"].replace("|\\{\\}", "")
    path.write_text(json.dumps(cfg))
    assert any("placeholder flag" in m for m in component.check(root))


def test_a_weblate_style_edit_stays_in_the_locale_file_shape(tmp_path):
    # Weblate rewrites one value and re-serializes the file; the result must still
    # be what the shape gate calls canonical, with its locale field intact.
    text = (ROOT / "translations/de.yml").read_text(encoding="utf-8")
    key = "Cancel"
    old = next(line for line in text.splitlines() if line.startswith(f"  {key}:"))
    edited = text.replace(old, f"  {key}: Abbruch", 1)
    assert edited != text
    weblate_output = canonical_text(edited)
    target = tmp_path / "de.yml"
    target.write_text(weblate_output, encoding="utf-8")
    assert files_gate.check_shape([target], fix=False) == []
    assert files_gate.check_locale_field([target]) == []
    changed = [a for a, b in zip(text.splitlines(), weblate_output.splitlines()) if a != b]
    assert len(changed) == 1


def test_drift_names_every_setting_the_live_component_gets_wrong():
    wanted = json.loads((ROOT / component.COMPONENT).read_text())["component"]
    live = dict(wanted, language_regex="^[^.]+$", edit_template=True)
    live["file_format_params"] = dict(wanted["file_format_params"], yaml_line_wrap="80")
    found = component.drift(wanted, live)
    assert len(found) == 3
    assert any("language_regex" in m for m in found)
    assert any("file_format_params" in m for m in found)


def test_drift_ignores_live_settings_the_file_does_not_name():
    wanted = json.loads((ROOT / component.COMPONENT).read_text())["component"]
    live = dict(wanted, merge_style="rebase")
    live["file_format_params"] = dict(wanted["file_format_params"], extra_option=1)
    assert component.drift(wanted, live) == []


def readonly_count(tmp_path):
    # Only the `locale` unit is read-only: plural forms are not in Weblate's files.
    return copy_tree(tmp_path), 1


def test_live_extras_accepts_the_expected_project(tmp_path):
    root, want = readonly_count(tmp_path)
    cfg = json.loads((root / component.COMPONENT).read_text())["component"]
    stats = [{"code": "en", "readonly": 999}, {"code": "de", "readonly": want}]
    assert component.live_extras(root, cfg, {"addons": []}, [{"code": "de"}, {"code": "zh_Hans"}], stats) == []


def test_live_extras_names_an_addon_a_hidden_language_and_a_readonly_miscount(tmp_path):
    root, want = readonly_count(tmp_path)
    cfg = json.loads((root / component.COMPONENT).read_text())["component"]
    live = {"addons": [{"name": "weblate.cleanup.generic"}]}
    stats = [{"code": "de", "readonly": want - 1}]
    found = component.live_extras(root, cfg, live, [{"code": "en_GB"}], stats)
    assert len(found) == 3
    assert any("weblate.cleanup.generic" in m for m in found)
    assert any("en_GB" in m for m in found)
    assert any("read-only" in m for m in found)


def test_fetch_follows_next_to_the_last_page():
    import io
    pages = {
        "u1": {"results": [{"code": "a"}], "next": "u2"},
        "u2": {"results": [{"code": "b"}], "next": None},
    }

    class Reply(io.StringIO):
        def __enter__(self):
            return self

        def __exit__(self, *exc):
            return False

    def opener(url, timeout):
        return Reply(json.dumps(pages[url]))

    assert component.fetch("u1", opener) == [{"code": "a"}, {"code": "b"}]
