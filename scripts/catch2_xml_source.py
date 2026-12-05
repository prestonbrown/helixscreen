#!/usr/bin/env python3
# Copyright (C) 2025-2026 356C LLC
# SPDX-License-Identifier: GPL-3.0-or-later
"""A Catch2 XML report as a byte source ElementTree can always parse.

Catch2's reporter writes text XML 1.0 cannot hold, in two ways:

- Tests that shell out print ANSI status to stdout, which lands INSIDE the
  report when Catch2 also writes it to stdout. Raw ESC and other C0 control
  bytes are not legal XML characters. Generate reports with `--out FILE` so the
  two streams cannot interleave; this source still reads one captured the
  naive way.
- An assertion over binary data expands to its bytes. Catch2 hex-escapes the
  bytes it knows are not UTF-8, but passes vertical tab, form feed and the
  three-byte encodings of UTF-16 surrogates (ED A0..BF xx) through raw, and
  expat rejects them.

`CleanReport` drops the control bytes and replaces every sequence that is not
UTF-8 with U+FFFD, so a complete report always parses; a truncated one still
fails, since a missing end tag is no byte to repair.
"""

import codecs
import re

ILLEGAL_XML = re.compile(rb'[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]')


class CleanReport:
    """Byte-level file wrapper for ET.iterparse over a Catch2 report.

    `stripped` counts the control bytes dropped, `replaced` the characters
    that stood in for invalid UTF-8.
    """

    def __init__(self, path):
        self._f = open(path, 'rb')
        # Incremental: a multi-byte character split across two reads is
        # decoded whole, never replaced.
        self._decoder = codecs.getincrementaldecoder('utf-8')(errors='replace')
        self.stripped = 0
        self.replaced = 0

    def read(self, n=-1):
        chunk = self._f.read(n)
        clean = ILLEGAL_XML.sub(b'', chunk)
        self.stripped += len(chunk) - len(clean)
        text = self._decoder.decode(clean, final=not chunk)
        self.replaced += text.count('�') - clean.count(b'\xef\xbf\xbd')
        return text.encode('utf-8')

    def close(self):
        self._f.close()
