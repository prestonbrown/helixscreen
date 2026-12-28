# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/esp32_syntax_check.py: which firmware units a change reaches, and their commands."""
import importlib.util
from pathlib import Path

import pytest

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "esp32_syntax_check.py"
spec = importlib.util.spec_from_file_location("esp32_syntax", SCRIPT)
esc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(esc)

NET = "firmware/helixscreen-esp32/components/helixnet"
UNITS = {
    "src/ui/a.cpp": {},
    "src/ui/b.cpp": {},
    "firmware/helixscreen-esp32/components/helixapp/stubs.cpp": {},
    f"{NET}/esp_client.cpp": {},
    "src/ui/widgets/w.cpp": {},
}
SOURCES = {
    "src/ui/a.cpp": '#include "ui_a.h"\n',
    "src/ui/b.cpp": '#include <spdlog/spdlog.h>\n#include "printer/b.h"\n',
    "firmware/helixscreen-esp32/components/helixapp/stubs.cpp": '#  include "saver.h"\n',
    "include/saver.h": "#pragma once\n",
    "include/printer/b.h": "#pragma once\n",
    # a.cpp reaches deep.h only through ui_a.h; the firmware unit reaches the
    # repo's client interface only through its own component-local header
    "include/ui_a.h": '#include "deep.h"\n#include <lvgl/lvgl.h>\n',
    "include/deep.h": "#pragma once\n",
    "include/i_client.h": "#pragma once\n",
    f"{NET}/esp_client.cpp": '#include "esp_client.h"\n',
    f"{NET}/esp_client.h": '#include "i_client.h"\n#include "esp_client.h"\n',
    # w.h sits beside its includer, under no include root
    "src/ui/widgets/w.cpp": '#include "w.h"\n',
    "src/ui/widgets/w.h": '#include "sibling.h"\n',
    "include/sibling.h": "#pragma once\n",
    # the forced include and what it includes; a repo-root include; a tracked
    # lib/ header named through its -isystem root; a header nothing reaches
    "include/lvgl_pch.h": '#include "helix_features.h"\n',
    "include/helix_features.h": "#pragma once\n",
    "src/ui/panel_widgets/tile.cpp": '#include "src/ui/panel_widgets/tile_layout.h"\n'
                                     '#include <stb_image.h>\n',
    "src/ui/panel_widgets/tile_layout.h": '#include "tile_deep.h"\n',
    "include/tile_deep.h": "#pragma once\n",
    "lib/stb/stb_image.h": "#pragma once\n",
    "include/orphan.h": "#pragma once\n",
}
UNITS["src/ui/panel_widgets/tile.cpp"] = {}


def select(changed, **kw):
    return esc.select_units(UNITS, changed, SOURCES.get, **kw)


@pytest.mark.parametrize("changed, reached", [
    (["src/ui/a.cpp", "src/desktop_only.cpp"], ["src/ui/a.cpp"]),
    (["include/saver.h"], ["firmware/helixscreen-esp32/components/helixapp/stubs.cpp"]),
    (["include/printer/b.h"], ["src/ui/b.cpp"]),
    (["include/my_saver.h", "include/b.h"], []),  # suffix, not substring
    (["include/deep.h"], ["src/ui/a.cpp"]),  # through another header
    (["include/i_client.h"], [f"{NET}/esp_client.cpp"]),  # its component header
    (["include/sibling.h"], ["src/ui/widgets/w.cpp"]),  # beside its includer
    # <lvgl/lvgl.h> and <spdlog/...> resolve to nothing and name no changed header.
    (["lib/lvgl/src/core/lv_obj.h", "lib/spdlog/include/spdlog/fmt/bundled/core.h"], []),
    (["lib/stb/stb_image.h"], ["src/ui/panel_widgets/tile.cpp"]),
    (["include/lvgl_pch.h"], sorted(UNITS)),  # the forced include
    (["include/helix_features.h"], sorted(UNITS)),  # and what it includes
    # tile.cpp -> an unchanged repo-root include -> this changed header.
    (["include/tile_deep.h"], ["src/ui/panel_widgets/tile.cpp"]),
])
def test_a_change_reaches_the_firmware_units(changed, reached):
    assert select(changed) == reached


def test_the_command_compiles_syntax_only_with_no_object_or_depfile():
    entry = {"command": "g++ -DX=\\\"y\\\" -fdiagnostics-color=always -MD -MT o -MF o.d "
                        "-o out.obj -c /r/src/a.cpp"}
    assert esc.compile_args(entry) == ["g++", '-DX="y"', "-fdiagnostics-color=never", "-c",
                                       "/r/src/a.cpp", "-fsyntax-only"]


def test_one_per_header_checks_a_header_through_a_single_includer():
    units = {"src/x.cpp": {}, "src/y.cpp": {}}
    sources = {r: '#include "common.h"\n' for r in units}
    sources["include/common.h"] = "#pragma once\n"

    def picked(changed, one):
        return esc.select_units(units, changed, sources.get, one_per_header=one)

    assert picked(["include/common.h"], False) == sorted(units)
    assert picked(["include/common.h"], True) == ["src/x.cpp"]
    # A unit already staged stands for the header instead of adding one.
    assert picked(["include/common.h", "src/y.cpp"], True) == ["src/y.cpp"]
    # A transitive includer counts, and the forced include needs no extra unit.
    assert select(["include/deep.h"], one_per_header=True) == ["src/ui/a.cpp"]
    assert select(["include/lvgl_pch.h", "src/ui/b.cpp"], one_per_header=True) == ["src/ui/b.cpp"]


def test_require_turns_a_missing_docker_into_exit_3(monkeypatch, tmp_path):
    monkeypatch.delenv("HELIX_ESP32_SYNTAX", raising=False)
    monkeypatch.setattr(esc.shutil, "which", lambda name: None)
    monkeypatch.setattr(esc, "git", lambda tree, *args: {
        "rev-parse": str(tmp_path) + "\n",
        "diff": "src/a.cpp\n",
    }[args[0]])
    argv = ["esp32_syntax_check.py", "--tree", str(tmp_path), "--base", "A", "--head", "B"]
    monkeypatch.setattr(esc.sys, "argv", argv)
    assert esc.main() == 0
    monkeypatch.setattr(esc.sys, "argv", argv + ["--require"])
    assert esc.main() == 3
