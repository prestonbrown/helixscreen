# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/esp32_json_cost.py: byte attribution from a line table and a symbol list."""
import importlib.util
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[2] / "scripts" / "esp32_json_cost.py"
spec = importlib.util.spec_from_file_location("esp32_json_cost", SCRIPT)
cost = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cost)

# Lines 1-4 are json_ref (building), line 6 is a begin() (iteration), line 9 is neither.
JSON_HPP = """\
class json_ref
{
    json_ref(value_type&& value) {}
};
x
    iterator begin() noexcept
    { return {}; }
y
int other_thing;
""".splitlines(keepends=True)

LINE_TABLE = """\
/b/src/settings/config.cpp:
config.cpp      10   0x1000   x
/b/shim/nlohmann/json.hpp:
json.hpp         3   0x1010   x
json.hpp         6   0x1030   x
json.hpp         9   0x1038   x
/b/src/settings/config.cpp:
config.cpp      11   0x1040   x
/b/shim/nlohmann/json.hpp:
json.hpp       500   0x2000   x
""".splitlines(keepends=True)

NM = [
    "00001000 00000050 T _ZN5helix6Config4initEv",
    "00001000 00000050 T _ZN5helix6Config4initEv_alias_at_same_address",
    "00002000 00000020 W _ZN8nlohmann16json_abi_v3_12_06detail28json_sax_dom_callback_parserIvE3keyEv",
    "00002020 00000008 W _ZNSt6vectorIN8nlohmann16json_abi_v3_12_010basic_jsonEEE9push_backEv",
    "00003000 00000000 T _ZN5helix4zeroEv",
]


def run():
    addrs, rows = cost.parse_line_table(LINE_TABLE)
    ranges = cost.construct_ranges(JSON_HPP)
    return cost.measure(cost.parse_nm(NM), addrs, rows, ranges)


def test_inlined_json_bytes_split_by_construct_and_charged_to_the_cpp():
    r = run()
    assert r["totals"]["inlined"] == 0x40 - 0x10
    by = r["inlined_by_construct"]
    assert by["building"]["bytes"] == 0x20
    assert by["iteration"]["bytes"] == 0x8
    assert by["other"]["bytes"] == 0x8
    assert r["inlined_by_tu"] == [("/b/src/settings/config.cpp", 0x30)]


def test_named_template_code_is_out_of_line_and_the_callback_parser_is_counted():
    t = run()["totals"]
    assert t["out-of-line"] == 0x20
    assert t["callback"] == 0x20
    assert t["std<json>"] == 0x8
