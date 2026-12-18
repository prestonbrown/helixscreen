#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""A Catch2 XML report as a byte source ElementTree can parse.

Catch2's reporter writes text XML 1.0 cannot hold, in two ways:

- Tests that shell out print ANSI status to stdout, which lands INSIDE the
  report when Catch2 also writes it to stdout. Raw ESC and other C0 control
  bytes are not legal XML characters. Generate reports with `--out FILE` so the
  two streams cannot interleave; this source still reads one captured the
  naive way.
- An assertion over binary data expands to its bytes. Catch2 hex-escapes the
  bytes it knows are not UTF-8, but passes vertical tab, form feed, the
  three-byte encodings of UTF-16 surrogates (ED A0..BF xx) and the
  noncharacters U+FFFE and U+FFFF (EF BF BE, EF BF BF) through raw, and expat
  rejects each of them.

`CleanReport` drops the control bytes and replaces every sequence that is not
UTF-8, and both noncharacters, with U+FFFD, so no character Catch2 writes
stops the parse. Markup that test stdout splices into the report still can,
and a truncated report still fails: a missing end tag is no character to
repair.
"""

import codecs
import re

ILLEGAL_XML = re.compile(rb'[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]')
# Valid UTF-8 that is still no XML 1.0 character.
NONCHARACTERS = re.compile('[￾￿]')
REPLACEMENT = '�'


class CleanReport:
    """Byte-level file wrapper for ET.iterparse over a Catch2 report.

    `stripped` counts the control bytes dropped, `replaced` the U+FFFD
    characters that stand in for invalid UTF-8 or a noncharacter.
    """

    def __init__(self, path):
        self._f = open(path, 'rb')
        self.stripped = 0
        self.replaced = 0
        # Counted where the decoder replaces, since a U+FFFD the report
        # already held is no repair.
        errors = f'catch2_xml_source_{id(self)}'
        codecs.register_error(errors, self._replace_invalid)
        # Incremental: a multi-byte character split across two reads is
        # decoded whole, never replaced.
        self._decoder = codecs.getincrementaldecoder('utf-8')(errors=errors)

    def _replace_invalid(self, err):
        self.replaced += 1
        return REPLACEMENT, err.end

    def read(self, n=-1):
        # An empty return is end of file to the parser, so a read that ends
        # inside a character the decoder holds back reads on.
        while True:
            chunk = self._f.read(n)
            clean = ILLEGAL_XML.sub(b'', chunk)
            self.stripped += len(chunk) - len(clean)
            text = self._decoder.decode(clean, final=not chunk)
            if text or not chunk:
                break
        text, nonchars = NONCHARACTERS.subn(REPLACEMENT, text)
        self.replaced += nonchars
        return text.encode('utf-8')

    def close(self):
        self._f.close()
