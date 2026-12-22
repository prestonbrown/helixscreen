#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Fail if the HelixPrint plugin's code differs from the last release's under the
same PLUGIN_VERSION.

An updated app restarts Moonraker onto the plugin it ships only when the running
plugin reports another version (decide_plugin_self_heal()), and Moonraker keeps
the modules it has imported until its process restarts. Two releases whose plugins
differ under one version therefore leave updated printers on the code they had loaded.

One bump per release is enough: after it, further changes pass until the next tag.
"""

import argparse
import os
import re
import subprocess
import sys

PLUGIN_DIR = "moonraker-plugin"
VERSION_FILE = f"{PLUGIN_DIR}/helix_print.py"
# The code Moonraker and Klipper load. Tests ship nowhere.
CODE = [f":(glob){PLUGIN_DIR}/*.py", f":(glob){PLUGIN_DIR}/klippy/**/*.py"]
VERSION = re.compile(r'^PLUGIN_VERSION = "([^"]+)"', re.MULTILINE)


def git(root, *args):
    return subprocess.run(["git", "-C", root, *args], capture_output=True, text=True)


def version_in(text):
    match = VERSION.search(text)
    return match.group(1) if match else None


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--repo-root", default=".")
    root = parser.parse_args().repo_root

    tag = git(root, "describe", "--tags", "--match", "v[0-9]*", "--abbrev=0").stdout.strip()
    if not tag:
        print("no release tag is reachable from HEAD; run: git fetch --tags")
        return 1

    diff = git(root, "diff", "--name-only", tag, "--", *CODE)
    released = git(root, "show", f"{tag}:{VERSION_FILE}")
    if diff.returncode != 0 or released.returncode != 0:
        print(f"cannot compare the plugin with {tag}: {(diff.stderr or released.stderr).strip()}")
        return 1
    with open(os.path.join(root, VERSION_FILE), encoding="utf-8") as f:
        current = version_in(f.read())
    before = version_in(released.stdout)
    if current is None or before is None:
        print(f"no PLUGIN_VERSION line in {VERSION_FILE} ({'here' if current is None else tag})")
        return 1

    changed = diff.stdout.split()
    if changed and current == before:
        print(f"the plugin's code changed since {tag}, and PLUGIN_VERSION is still {current}:")
        for path in changed:
            print(f"  {path}")
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
