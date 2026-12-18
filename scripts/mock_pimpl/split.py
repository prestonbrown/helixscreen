# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""Split the monolithic MoonrakerClientMock class into the hub and its Impl.

Reads the one-class header (the file as it was before the split, given with
--monolith when the tree already holds the split) and writes three files:

  include/moonraker_client_mock.h           the hub: slim declarations, impl()
  include/mock/moonraker_client_mock_impl.h MoonrakerClientMock::Impl, every
                                            member in its original order, verbatim
  src/mock/moonraker_client_mock_hub.cpp    one-line forwarders, hub -> Impl

Stage 2 forwards every public member, so callers outside src/mock compile
unchanged. Stage 3 forwards only the slim list (config.SLIM_FUNCS) and moves the
internal public types and constants into Impl as well.
"""

from __future__ import annotations

import re
from dataclasses import dataclass

import config as cfg
import cxx


@dataclass
class Plan:
    hub_parts: list  # (access, text)
    impl_parts: list  # (access, text)
    forwarders: list  # definition text for the hub .cpp
    impl_names: set  # names that now live on Impl (functions, types, data)
    hub_only: set  # names that live only on the hub
    renames: dict  # (name, nparams) -> Impl body name
    preamble: str
    postamble: str  # what follows the class's closing brace
    belt_enum: str  # the global BeltMockFailure enum, moved at stage 3
    internal_public: set  # public functions, types and constants off the slim list


def _decl_only(ch: cxx.Chunk) -> str:
    """The chunk's member text as a declaration: inline body cut, trailing comment dropped."""
    body = ch.body_text
    blank = cxx.blank_comments_and_strings(body)
    p = cxx._top_level_paren(blank)
    close = cxx._matching(blank, p)
    rest = blank[close + 1 :]
    brace = rest.find("{")
    semi = rest.find(";")
    if brace >= 0 and (semi < 0 or brace < semi):
        cut = close + 1 + brace
        return body[:cut].rstrip() + ";\n"
    end = close + 1 + semi + 1
    return body[:end] + "\n"


def _signature(ch: cxx.Chunk):
    """(return type, name, params text with defaults removed, qualifiers after ')')."""
    body = ch.body_text
    blank = cxx.blank_comments_and_strings(body)
    p = cxx._top_level_paren(blank)
    close = cxx._matching(blank, p)
    pre = body[:p]
    pre = re.sub(r"\[\[[^\]]*\]\]", "", pre)
    pre = re.sub(r"\b(static|virtual|inline|explicit|constexpr)\b", "", pre)
    m = re.search(r"([A-Za-z_]\w*)\s*$", pre)
    ret = pre[: m.start()].strip()
    after = blank[close + 1 :]
    stop = len(after)
    for tok in ("{", ";", "= 0", "= default", "= delete"):
        k = after.find(tok)
        if k >= 0:
            stop = min(stop, k)
    quals = body[close + 1 : close + 1 + stop]
    quals = re.sub(r"\b(override|final)\b", "", quals)
    quals = re.sub(r"//.*", "", quals)
    quals = " ".join(quals.split())
    params = []
    for idx, (decl, name) in enumerate(ch.params):
        decl = " ".join(decl.split())
        if not name:
            name = f"arg{idx}"
            decl = decl + " " + name
        params.append((decl, name))
    return ret, ch.name, params, quals


def _call_args(params) -> str:
    out = []
    for decl, name in params:
        by_value = "&" not in decl and "*" not in decl
        if "&&" in decl or (by_value and re.search(r"std::|json|SharedCallback|<", decl)):
            out.append(f"std::move({name})")
        else:
            out.append(name)
    return ", ".join(out)


def _forwarder(ch: cxx.Chunk, target: str, static: bool) -> str:
    ret, name, params, quals = _signature(ch)
    plist = ", ".join(d for d, _ in params)
    q = f" {quals}" if quals else ""
    via = f"Impl::{target}" if static else f"impl_->{target}"
    return (
        f"auto {cfg.CLASS}::{name}({plist}){q} -> {ret} {{\n"
        f"    return {via}({_call_args(params)});\n}}\n"
    )


def _shim(ch: cxx.Chunk) -> str:
    """An Impl member under the virtual's name that dispatches through the hub."""
    decl = _decl_only(ch).strip()
    decl = re.sub(r"\s*\boverride\b", "", decl)
    decl = re.sub(r"\bvirtual\s+", "", decl)
    _, name, params, _ = _signature(ch)
    names = _call_args(params)
    # unnamed parameters get the names the call uses
    if any(not n for _, n in ch.params):
        raise SystemExit(f"shim for {name}: unnamed parameter")
    decl = decl[:-1].rstrip()  # drop ';'
    return f"    {decl} {{\n        return hub_.{name}({names});\n    }}\n"


def _rename_member(text: str, old: str, new: str) -> str:
    text = re.sub(r"\b" + re.escape(old) + r"\s*\(", new + "(", text, count=1)
    text = re.sub(r"\s*\boverride\b", "", text, count=1)
    return re.sub(r"\bvirtual\s+", "", text, count=1)


def plan(text: str, stage: int) -> Plan:
    start, end = cxx.class_body_span(text, cfg.CLASS)
    chunks = cxx.chunk_class_body(text, start, end)
    head_m = re.search(r"^class\s+" + cfg.CLASS + r"\b[^;{]*\{", text, re.M)
    preamble = text[: head_m.start()]
    close = text.index("};", end)
    postamble = text[close + 2 :]
    belt = re.search(r"(/// Failure modes the TEST_RESONANCES.*?\n)?enum class BeltMockFailure\b.*?\n};\n", preamble, re.S)
    belt_enum = belt.group(0) if belt else ""

    hub, impl, fwd = [], [], []
    impl_names, hub_only = set(), set()
    renames = {}
    shims = []
    internal_public = set()
    for ch in chunks:
        a = ch.access
        if ch.kind == "access":
            hub.append((a, None))
            impl.append((a, None))
            continue
        if ch.kind == "friend":
            # both classes declare the TestAccess friend in their own heads
            continue
        if ch.kind in ("dtor", "operator") or (ch.kind == "function" and ch.name == cfg.CLASS):
            hub.append((a, ch.text))
            hub_only.add(ch.name)
            continue
        if ch.kind == "type":
            if ch.name in cfg.SLIM_TYPES or (stage == 2 and a != "private"):
                hub.append((a, ch.text))
                hub_only.add(ch.name)
            else:
                impl.append((a, ch.text))
                impl_names.add(ch.name)
            continue
        if ch.kind == "data":
            if stage == 2 and a != "private":
                hub.append((a, ch.text))
                hub_only.add(ch.name)
            else:
                impl.append((a, ch.text))
                impl_names.add(ch.name)
            continue
        assert ch.kind == "function", ch.kind
        n = ch.name
        nparams = len(ch.params)
        if ch.override:
            hub.append((a, ch.lead + _decl_only(ch)))
            hub_only.add(n)
            shims.append(_shim(ch))
            if (n, nparams) in cfg.HUB_BODY_OVERLOADS or n in cfg.HUB_BODY_FUNCS:
                continue
            body_name = n + cfg.BODY_SUFFIX
            renames[(n, nparams)] = body_name
            impl.append((a, _rename_member(ch.body_text, n, body_name)))
            impl_names.add(body_name)
            fwd.append(_forwarder(ch, body_name, static=False))
            continue
        if n in cfg.HUB_BODY_FUNCS:
            hub.append((a, ch.text))
            hub_only.add(n)
            continue
        slim = n in cfg.SLIM_FUNCS
        if a != "private" and not slim:
            internal_public.add(n)
        forwarded = a != "private" and (stage == 2 or slim)
        if forwarded:
            if slim:
                hub.append((a, ch.lead + _decl_only(ch)))
                impl.append((a, ch.body_text))
            else:
                hub.append((a, _decl_only(ch)))
                impl.append((a, ch.text))
            fwd.append(_forwarder(ch, n, static=ch.static))
        else:
            impl.append((a, ch.text))
        impl_names.add(n)
    return Plan(hub, impl, fwd, impl_names, hub_only, renames, preamble, postamble, belt_enum, internal_public), shims


def _render_sections(parts, cur: str) -> str:
    """Join (access, text) parts, writing an access specifier where the access changes."""
    out = []
    for access, txt in parts:
        if txt is None:
            continue
        if access != cur:
            out.append(f"\n  {access}:\n")
            cur = access
        out.append(txt if txt.endswith("\n") else txt + "\n")
    return "".join(out)


HUB_EXTRA = """
    /// Everything behind the hub's slim surface: state, handlers, simulation.
    /// Defined in mock/moonraker_client_mock_impl.h; only src/mock and the tests
    /// that drive mock internals include it.
    class Impl;
    Impl& impl() {
        return *impl_;
    }
    const Impl& impl() const {
        return *impl_;
    }
"""

HUB_PRIVATE = """
  private:
    friend class helix::MoonrakerClientMockTestAccess;
    std::unique_ptr<Impl> impl_;
"""


def render_hub(pl: Plan, stage: int) -> str:
    pre = pl.preamble
    if stage >= 3 and pl.belt_enum:
        pre = pre.replace(pl.belt_enum, "")
    if stage >= 4:
        incs = re.search(r'^#include [<"][^\n]*\n(?:\n?#include [<"][^\n]*\n)*', pre, re.M)
        pre = pre[: incs.start()] + cfg.SLIM_INCLUDES + cfg.SLIM_FORWARDS + pre[incs.end() :]
    body = _render_sections(pl.hub_parts, "public")
    return pre + f"class {cfg.CLASS} : public helix::MoonrakerClient {{\n  public:" + HUB_EXTRA + body + HUB_PRIVATE + "};" + pl.postamble


IMPL_PREAMBLE = """// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

// MoonrakerClientMock's state and behavior. The hub in moonraker_client_mock.h
// owns one Impl and forwards its slim surface here; src/mock implements these
// members, and tests that drive mock internals reach them through impl().
// Impl is nested in the hub, so the hub's types, statics and constants resolve
// unqualified here, and the hub's base-class members are reached through hub_.

#include "moonraker_client_mock.h"

"""

IMPL_HEAD = """// NAMESPACE_OK: the nested class of the global MoonrakerClientMock
class {cls}::Impl {{
    friend class {cls};
    friend class helix::MoonrakerClientMockTestAccess;

    {cls}& hub_;
{refs}

  public:
    Impl({cls}& hub, PrinterType type);
    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    /// Everything the hub constructor did once its members existed. Runs after
    /// impl_ is set, so it may call back into the hub.
    void init(PrinterType type, double speedup_factor);
    /// Cancels the replay timer only. The threads and the other timers stop in
    /// shutdown(), which the hub destructor runs while impl_ is still valid.
    ~Impl();
    /// The hub destructor's teardown: joins the threads and deletes the timers
    /// while impl_ is still valid for any callback they are running.
    void shutdown();
    /// Neuters the replay timer and forgets it; a second call does nothing.
    void cancel_replay_timer();

  private:
    // Base-class members and the hub's virtuals, under the names the moved
    // bodies call. Each goes through hub_, so a test subclass's override of a
    // virtual still sees the mock's own calls.
{shims}
"""


def render_impl(pl: Plan, shims: list, stage: int, monolith_text: str) -> str:
    includes = re.findall(r'^#include [<"][^>"]+[>"][^\n]*\n', pl.preamble, re.M)
    includes = [i for i in includes if "json_fwd.h" not in i]
    inc = "".join(includes) + '#include "hv/json.hpp" // JSON_HPP_OK: json members held by value\n\n'
    belt = pl.belt_enum + "\n" if (stage >= 3 and pl.belt_enum) else ""
    refs = "".join(f"    decltype({cfg.CLASS}::{r})& {r};\n" for r in cfg.BASE_REFS).rstrip("\n")
    head = IMPL_HEAD.format(cls=cfg.CLASS, refs=refs, shims=cfg.BASE_SHIMS.strip("\n") + "\n\n" + "".join(shims))
    body = _render_sections(pl.impl_parts, "private")
    return IMPL_PREAMBLE + inc + belt + head + body + "};\n"


HUB_CPP_HEAD = """// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

// MoonrakerClientMock's slim surface, forwarded to its Impl. Generated by
// scripts/mock_pimpl/split.py: edit the Impl member, not its forwarder.

#include "moonraker_client_mock.h"

#include "{impl_inc}"
#include "simulated_clock.h"

#include <utility>

"""


def render_hub_cpp(pl: Plan) -> str:
    return HUB_CPP_HEAD.format(impl_inc=cfg.IMPL_INCLUDE) + "\n".join(pl.forwarders)
