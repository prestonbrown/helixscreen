# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Source rewrites that follow the split: each is idempotent on its own output.

  qualify      `MoonrakerClientMock::x` -> `MoonrakerClientMock::Impl::x` for an Impl
               member, and a stateful override's definition onto its Impl body name
  self_impl    `self->x` -> `self->impl().x` in the RPC handlers, which take the hub
  add_include  the Impl header after the hub header's include line
  ctor_dtor    the hub constructor and destructor hand their bodies to Impl::init()
               and Impl::shutdown()
"""

from __future__ import annotations

import re

import config as cfg
import cxx

QUAL = re.compile(r"\b" + cfg.CLASS + r"::(?!Impl\b)(~?\w+)")


def _nparams(blank: str, open_at: int) -> int:
    close = cxx._matching(blank, open_at)
    inner = blank[open_at + 1 : close].strip()
    if not inner or inner == "void":
        return 0
    return len(cxx.split_top_level(inner))


def qualify(text: str, impl_names: set, hub_only: set, renames: dict) -> str:
    blank = cxx.blank_comments_and_strings(text)
    out, last = [], 0
    for m in QUAL.finditer(blank):
        name = m.group(1)
        rep = None
        after = m.end()
        while after < len(blank) and blank[after] in " \t":
            after += 1
        if after < len(blank) and blank[after] == "(":
            key = (name, _nparams(blank, after))
            if key in renames:
                rep = f"{cfg.CLASS}::Impl::{renames[key]}"
        if rep is None and name in impl_names and name not in hub_only:
            rep = f"{cfg.CLASS}::Impl::{name}"
        if rep is None:
            continue
        out.append(text[last : m.start()])
        out.append(rep)
        last = m.end()
    out.append(text[last:])
    return "".join(out)


SELF = re.compile(r"\bself->(?!impl\(\))(\w+)\b")


def self_impl(text: str, impl_names: set, hub_only: set) -> str:
    blank = cxx.blank_comments_and_strings(text)
    out, last = [], 0
    for m in SELF.finditer(blank):
        name = m.group(1)
        if name not in impl_names or name in hub_only:
            continue
        out.append(text[last : m.start()])
        out.append(f"self->impl().{name}")
        last = m.end()
    out.append(text[last:])
    return "".join(out)


def add_include(text: str, header: str = cfg.IMPL_INCLUDE) -> str:
    line = f'#include "{header}"'
    if line in text:
        return text
    m = re.search(r'^#include "(?:\.\./)*(?:include/)?moonraker_client_mock\.h"[^\n]*\n', text, re.M)
    if not m:
        m = re.search(r'^#include "[^"]+"[^\n]*\n', text, re.M)
    return text[: m.end()] + line + "\n" + text[m.end() :]


CTOR_OLD = re.compile(
    r"(" + cfg.CLASS + r"::" + cfg.CLASS + r"\(PrinterType type, double speedup_factor\))\s*\n"
    r"\s*:\s*printer_type_\(type\)\s*\{\n"
)
CTOR_NEW = (
    r"\1\n"
    "    : impl_(std::make_unique<Impl>(*this, type)) {\n"
    "    impl_->init(type, speedup_factor);\n"
    "}\n\n"
    f"{cfg.CLASS}::Impl::Impl({cfg.CLASS}& hub, PrinterType type)\n"
    "    : hub_(hub), "
    + "".join(f"{r}(hub.{r}), " for r in cfg.BASE_REFS)
    + "printer_type_(type) {}\n\n"
    f"void {cfg.CLASS}::Impl::init(PrinterType type, double speedup_factor) {{\n"
)
DTOR_OLD = re.compile(cfg.CLASS + r"::~" + cfg.CLASS + r"\(\)\s*\{\n")
DTOR_NEW = (
    f"{cfg.CLASS}::~{cfg.CLASS}() {{\n"
    "    impl_->shutdown();\n"
    "}\n\n"
    f"{cfg.CLASS}::Impl::~Impl() {{\n"
    "    cancel_replay_timer();\n"
    "}\n\n"
    f"void {cfg.CLASS}::Impl::cancel_replay_timer() {{\n"
    "    helix::ui::lv_timer_cancel_safe(replay_timer_);\n"
    "    replay_timer_ = nullptr;\n"
    "}\n\n"
    f"void {cfg.CLASS}::Impl::shutdown() {{\n"
)


def ctor_dtor(text: str) -> str:
    if f"{cfg.CLASS}::Impl::init(" in text:
        return text
    text, n1 = CTOR_OLD.subn(CTOR_NEW, text, count=1)
    text, n2 = DTOR_OLD.subn(DTOR_NEW, text, count=1)
    if n1 != 1 or n2 != 1:
        raise SystemExit(f"ctor_dtor: constructor matched {n1}, destructor {n2}; expected 1 each")
    return text


def test_access(text: str) -> str:
    """TestAccess bodies reach the members on Impl: `c.x` -> `c.impl().x`."""
    return re.sub(r"\bc\.(?!impl\(\))(\w+)", r"c.impl().\1", text)


def special_edits(rel: str, text: str) -> str:
    for path, pattern, repl in cfg.SPECIAL_EDITS:
        if path == rel:
            text = re.sub(pattern, repl, text)
    return text


def callers(text: str, internal_funcs: set, skip: set) -> str:
    """`x.f(` / `x->f(` -> `x.impl().f(` for an internal member f called on a mock.

    The receiver is not typed: a call of the same name on another class is
    rewritten too, and config.CALLER_SKIPS lists those (file, name) pairs.
    """
    pat = re.compile(r"(\.|->)(?!impl\(\))(\w+)(\s*\()")
    blank = cxx.blank_comments_and_strings(text)
    out, last = [], 0
    for m in pat.finditer(blank):
        name = m.group(2)
        if name not in internal_funcs or name in skip:
            continue
        # already `impl().name(`
        if blank[: m.start()].rstrip().endswith("impl()"):
            continue
        out.append(text[last : m.start()])
        out.append(f"{m.group(1)}impl().{name}{m.group(3)}")
        last = m.end()
    out.append(text[last:])
    return "".join(out)


def stage4_includes(text: str) -> str:
    if f'#include "{cfg.IMPL_INCLUDE}"' in text:
        return text  # the Impl header carries every include the hub dropped
    blank = cxx.blank_comments_and_strings(text)
    for header, pattern in cfg.INCLUDE_ADDS:
        if re.search(pattern, blank) and not re.search(r'#include "(?:[./\w]*/)?' + re.escape(header) + '"', text):
            text = add_include(text, header)
    return text
