#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
#
# Generator: the crash worker's public-scrub-rules.json as a C++ header, so the
# app and the worker remove the same personal data by one list of rules.
#
# Usage:
#   gen_scrub_rules.py            # rewrite the header
#   gen_scrub_rules.py --check    # exit 1 if the header would change (CI)

import argparse
import json
import os
import re
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RULES = os.path.join(REPO, 'server', 'crash-worker', 'src', 'public-scrub-rules.json')
HEADER = os.path.join(REPO, 'include', 'system', 'public_scrub_rules.h')

SCOPES = {'first': 'kFirstRules', 'all': 'kAllRules', 'public': 'kPublicRules'}


def raw(text):
    return 'R"re(%s)re"' % text


def render(spec):
    out = [
        '// SPDX-License-Identifier: GPL-3.0-or-later',
        '//',
        '// GENERATED from server/crash-worker/src/public-scrub-rules.json by',
        '// scripts/gen_scrub_rules.py: do not edit. `make regen-scrub-rules` rewrites it.',
        '',
        '#pragma once',
        '',
        '// clang-format off',
        'namespace helix::scrub_rules {',
        '',
        'struct Rule {',
        '    const char* triggers; ///< One per line, lowercase; empty: try every line.',
        '    const char* pattern;',
        '    bool icase;',
        '    const char* to;',
        '};',
        '',
        '/// A line that names one of these goes whole.',
        'inline constexpr const char* kWebhookHosts[] = {',
    ]
    out += ['    %s,' % raw(host) for host in spec['webhookHosts']]
    out += ['};']
    for scope, array in SCOPES.items():
        out += ['', 'inline constexpr Rule %s[] = {' % array]
        for rule in spec['rules']:
            if rule['scope'] != scope:
                continue
            pattern = re.sub(r'\{\{(\w+)\}\}', lambda m: spec['define'][m.group(1)], rule['pattern'])
            out += ['    // ' + rule['name'],
                    '    {%s, %s, %s, %s},' % (raw('\n'.join(rule['triggers'])), raw(pattern),
                                               'true' if 'i' in rule['flags'] else 'false', raw(rule['to']))]
        out += ['};']
    return '\n'.join(out + ['', '} // namespace helix::scrub_rules', '// clang-format on', ''])


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('--check', action='store_true')
    args = parser.parse_args()
    with open(RULES, encoding='utf-8') as f:
        spec = json.load(f)
    unknown = {rule['scope'] for rule in spec['rules']} - set(SCOPES)
    if unknown:
        raise SystemExit('gen_scrub_rules: unknown scope %s' % sorted(unknown))
    after = render(spec)
    before = ''
    if os.path.exists(HEADER):
        with open(HEADER, encoding='utf-8') as f:
            before = f.read()
    if after == before:
        print('✅ Scrub rules: the C++ header matches the worker (%d rules)' % len(spec['rules']))
        return 0
    if args.check:
        print('❌ Scrub rules: %s has drifted from public-scrub-rules.json' % os.path.relpath(HEADER, REPO))
        print('   Run: make regen-scrub-rules')
        return 1
    with open(HEADER, 'w', encoding='utf-8') as f:
        f.write(after)
    print('✅ Scrub rules: wrote %s' % os.path.relpath(HEADER, REPO))
    return 0


if __name__ == '__main__':
    sys.exit(main())
