# SPDX-License-Identifier: GPL-3.0-or-later
"""scripts/hotcode.py: trace to hot list, list to linker script, and link coverage.

The map snippets keep GNU ld's layout as the armv7 toolchain (ld 2.36.1) writes it:
a long input-section name on its own line, the statement each section sat under,
symbol lines, *fill*, and archive members as libc.a(member.o).
"""
import struct
import sys
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "scripts"))

import hotcode  # noqa: E402

LTRANS = "/tmp/.helix-screen.link.41933.3znbAV.ltrans0.ltrans.o"
LIBC = "/opt/arm-toolchain/bin/../arm-none-linux-gnueabihf/libc/usr/lib/libc.a"

# Pages, 4 kB each from 0x10000: page 0x10 holds the hot function, page 0x12 the
# hot rodata; 0x11 and 0x13 are never touched.
TRACE_MAP = f"""\
Memory Configuration

Linker script and memory map

.init           0x0000000000010000        0xc
 *(SORT_NONE(.init))
 .init          0x0000000000010000        0x4 /opt/x/crti.o

.text           0x0000000000010040     0x3000
 *(.text.unlikely .text.*_unlikely .text.unlikely.*)
 .text._ZN5helix14SharedCallbackIFvvEE13invoke_inlineIPS1_EEvPv
                0x0000000000010040       0x30 {LTRANS}
                0x0000000000010040                helix::SharedCallback::invoke_inline()
 .text._ZN12PrinterState6updateEv.isra.3
                0x0000000000010070       0x40 {LTRANS}
 .text._ZN12PrinterState6updateEv.isra.7
                0x00000000000100b0       0x20 {LTRANS}
 .text          0x00000000000100d0      0x100 {LTRANS}
 .text          0x00000000000101d0      0x144 {LIBC}(ioputs.o)
                0x00000000000101d0                puts
 *fill*         0x0000000000010314        0x4
 .text.straddle 0x0000000000010ff0       0x20 {LTRANS}
 .text._ZN4Cold4workEv
                0x0000000000011100      0x200 {LTRANS}
 .text.empty    0x0000000000010ff0        0x0 {LTRANS}
 *(.glue_7)
 .glue_7        0x0000000000010ff0        0x8 linker stubs
 .text.__stub   0x0000000000010ff8        0x8 linker stubs

.fini           0x0000000000013040        0x8

.rodata         0x0000000000012000      0x800
 *(.rodata .rodata.* .gnu.linkonce.r.*)
 .rodata._ZTV19DisplayBackendFbdev
                0x0000000000012000       0x60 {LTRANS}
 .rodata.str1.4 0x0000000000012060      0x100 {LTRANS}
 .rodata.cst8   0x0000000000012160        0x8 {LTRANS}
 .rodata        0x0000000000012168       0x40 {LTRANS}
 .rodata._ZL9kColdTable
                0x0000000000013000      0x100 {LTRANS}
 .rodata.glyph_bitmap.lto_priv.4
                0x0000000000012200       0x40 {LTRANS}
 .rodata.glyph_bitmap.lto_priv.9
                0x0000000000013100      0x400 {LTRANS}
"""


def pagemap(seg_start, present, npages=8):
    """pagemap bytes for npages from seg_start, present bit set on the given page numbers."""
    first = seg_start // 4096
    return b"".join(struct.pack("<Q", (1 << 63) if first + i in present else 0)
                    for i in range(npages))


def traced(present=(0x10, 0x12)):
    return hotcode.trace_to_list(TRACE_MAP, pagemap(0x10000, set(present)), 0x10000)


def patterns(entries, output=".text"):
    return [e.pattern for e in entries if e.output == output]


# ---- names ----------------------------------------------------------------

@pytest.mark.parametrize("name, want", [
    (".text._ZN3Foo3barEv.isra.3", ".text._ZN3Foo3barEv.isra.*"),
    (".text._ZN3Foo3barEv.part.0.lto_priv.2", ".text._ZN3Foo3barEv.part.*.lto_priv.*"),
    (".text._ZN3Foo3barEv.constprop.12", ".text._ZN3Foo3barEv.constprop.*"),
    (".text._ZN3Foo3barEv", ".text._ZN3Foo3barEv"),
    (".text.isra_handler", ".text.isra_handler"),
])
def test_clone_counters_become_wildcards(name, want):
    assert hotcode.normalize_section_name(name) == want


def test_archive_member_pattern_names_the_member_not_the_path():
    assert hotcode.input_pattern(".text", f"{LIBC}(ioputs.o)") == "*libc.a:ioputs.o(.text)"


def test_ltrans_pattern_matches_any_partition():
    assert hotcode.input_pattern(".text.foo", LTRANS) == "*(.text.foo)"


# ---- trace to list --------------------------------------------------------

def test_section_on_a_present_page_is_hot_and_untouched_one_is_not():
    pats = patterns(traced())
    assert "*(.text._ZN5helix14SharedCallbackIFvvEE13invoke_inlineIPS1_EEvPv)" in pats
    assert "*(.text._ZN4Cold4workEv)" not in pats


def test_section_reaching_into_a_present_page_is_hot():
    # .text.straddle starts on page 0x10 and ends on 0x11: present on 0x11 only.
    assert "*(.text.straddle)" in patterns(traced(present=(0x11,)))


def test_clones_of_one_function_collapse_into_one_pattern_with_their_sizes_summed():
    entries = [e for e in traced() if "PrinterState" in e.pattern]
    assert [(e.pattern, e.size) for e in entries] == [
        ("*(.text._ZN12PrinterState6updateEv.isra.*)", 0x60)]


def test_list_keeps_address_order():
    pats = patterns(traced())
    assert pats.index("*(.text._ZN5helix14SharedCallbackIFvvEE13invoke_inlineIPS1_EEvPv)") \
        < pats.index("*(.text._ZN12PrinterState6updateEv.isra.*)") \
        < pats.index("*libc.a:ioputs.o(.text)")


def test_unplaceable_sections_are_left_out():
    pats = patterns(traced(), ".text") + patterns(traced(), ".rodata")
    assert "*(.text)" not in pats            # an ltrans partition's unnamed bulk
    assert "*(.rodata)" not in pats
    assert not [p for p in pats if "stub" in p or "glue" in p]
    assert not [p for p in pats if ".rodata.str" in p or ".rodata.cst" in p]  # merged constants
    assert "*(.text.empty)" not in pats


def test_rodata_is_listed_under_rodata():
    assert patterns(traced(), ".rodata")[0] == "*(.rodata._ZTV19DisplayBackendFbdev)"


def test_name_shared_with_larger_cold_statics_keeps_its_exact_counter():
    # Two files' statics named glyph_bitmap: the hot one is 0x40, the cold one 0x400.
    # A wildcard would place the cold font too.
    assert "*(.rodata.glyph_bitmap.lto_priv.4)" in patterns(traced(), ".rodata")
    assert "*(.rodata.glyph_bitmap.lto_priv.*)" not in patterns(traced(), ".rodata")


def test_list_round_trips():
    entries = traced()
    text = hotcode.format_list(entries, "test")
    assert [(e.output, e.pattern, e.size) for e in hotcode.parse_list(text)] == \
        [(e.output, e.pattern, e.size) for e in entries]


@pytest.mark.parametrize("line", [
    ".text\t*(.text.a)",                 # no size
    ".data\t*(.data.a)\t4",              # not an output we order
    ".text\t*(.text.a)\tfour",
])
def test_malformed_list_line_is_refused(line):
    with pytest.raises(ValueError, match="line 2"):
        hotcode.parse_list("# header\n" + line + "\n")


# ---- list to linker script ------------------------------------------------

def entry(pattern, output=".text", size=16):
    return hotcode.ListEntry(output, pattern, size)


def test_script_inserts_hot_sections_before_the_defaults_in_list_order():
    script, skipped = hotcode.generate_ld([
        entry("*(.text.b)"), entry("*libc.a:ioputs.o(.text)"), entry("*(.text.a)"),
        entry("*(.rodata.t)", ".rodata")])
    assert skipped == 0
    text_block = script[script.index(".text.helix_hot"):script.index("INSERT BEFORE .text;")]
    assert text_block.index("*(.text.b)") < text_block.index("*libc.a:ioputs.o(.text)") \
        < text_block.index("*(.text.a)")
    assert "__helix_hot_text_start" in text_block and "__helix_hot_text_end" in text_block
    rodata_block = script[script.index(".rodata.helix_hot"):script.index("INSERT BEFORE .rodata;")]
    assert "*(.rodata.t)" in rodata_block


def test_no_rodata_block_without_rodata_entries():
    script, _ = hotcode.generate_ld([entry("*(.text.a)")])
    assert "INSERT BEFORE .rodata" not in script


@pytest.mark.parametrize("bad", [
    "*(.text.a) *(.text.b)",              # two statements smuggled into one
    "*(.text.a)) } /DISCARD/ : { *(*",   # would discard everything
    "*(.text.a b)",
    "*(text.a)",                          # not a section name
])
def test_entry_a_linker_script_cannot_carry_is_skipped(bad):
    script, skipped = hotcode.generate_ld([entry("*(.text.ok)"), entry(bad)])
    assert skipped == 1
    assert "*(.text.ok)" in script and bad not in script


def test_libstdcxx_member_is_carried():
    script, skipped = hotcode.generate_ld([entry("*libstdc++.a:string-inst.o(.text._ZNSs4swapERSs)")])
    assert skipped == 0 and "*libstdc++.a:string-inst.o(.text._ZNSs4swapERSs)" in script


# ---- coverage -------------------------------------------------------------

LINKED_MAP = f"""\
Linker script and memory map

.text.helix_hot
                0x0000000000010140      0x164
                0x0000000000010140                __helix_hot_text_start = .
 *(.text.c)
 .text.c        0x0000000000010140       0x18 {LTRANS}
 *(.text.no_such_symbol_ever)
 *libc.a:ioputs.o(.text)
 .text          0x0000000000010158      0x144 {LIBC}(ioputs.o)
                0x0000000000010158                puts
 *(.text.b.isra.*)
 .text.b.isra.1 0x000000000001029c        0x8 {LTRANS}
 .text.b.isra.4 0x00000000000102a4        0x8 {LTRANS}
                0x00000000000102ac                __helix_hot_text_end = .

.text           0x00000000000102c0    0x35668
 *(.text.unlikely .text.*_unlikely .text.unlikely.*)
 .text.c        0x00000000000102c0       0x99 {LTRANS}

.rodata.helix_hot
                0x0000000000050000       0x10
 *(.rodata.t)
 .rodata.t      0x0000000000050000       0x10 {LTRANS}
"""

LIST = [
    entry("*(.text.c)", size=0x18),
    entry("*(.text.no_such_symbol_ever)", size=0x100),
    entry("*libc.a:ioputs.o(.text)", size=0x144),
    entry("*(.text.b.isra.*)", size=0x8),      # two clones now: still counts 8 bytes
    entry("*(.rodata.t)", ".rodata", size=0x10),
]


def test_coverage_counts_what_the_link_placed_against_what_the_list_asked_for():
    cov = hotcode.compute_coverage(LIST, LINKED_MAP)
    assert cov.listed_bytes == 0x18 + 0x100 + 0x144 + 0x8 + 0x10
    assert cov.placed_bytes == 0x18 + 0x144 + 0x8 + 0x10
    assert (cov.matched_names, cov.listed_names) == (4, 5)
    assert [e.pattern for e in cov.missing] == ["*(.text.no_such_symbol_ever)"]


def test_coverage_ignores_a_listed_name_the_default_script_placed():
    # .text.c also appears in .text with another size; only the hot section counts.
    cov = hotcode.compute_coverage([entry("*(.text.c)", size=0x99)], LINKED_MAP)
    assert cov.placed_bytes == 0x18


def test_coverage_of_a_list_meant_for_another_output_is_zero():
    cov = hotcode.compute_coverage([entry("*(.rodata.t)", ".text", 0x10)], LINKED_MAP)
    assert cov.placed_bytes == 0


def test_report_warns_only_under_the_threshold():
    cov = hotcode.compute_coverage(LIST, LINKED_MAP)   # 372 of 628 bytes: 59.2%
    _, warning, detail = hotcode.coverage_report(cov, 85.0)
    assert warning and "59.2%" in warning
    assert "no_such_symbol_ever" in detail[0]
    _, warning, _ = hotcode.coverage_report(cov, 50.0)
    assert warning is None


def test_coverage_command_never_fails_the_build(tmp_path, capsys):
    lst = tmp_path / "hot.list"
    lst.write_text(hotcode.format_list(LIST, "test"))
    assert hotcode.main(["coverage", str(lst), str(tmp_path / "missing.map")]) == 0
    assert "could not be computed" in capsys.readouterr().out
    (tmp_path / "hot.map").write_text(LINKED_MAP)
    out = tmp_path / "cov.txt"
    assert hotcode.main(["coverage", str(lst), str(tmp_path / "hot.map"), "--out", str(out)]) == 0
    assert out.read_text().startswith("hotcode coverage: 59.2%")
