# SPDX-License-Identifier: GPL-3.0-or-later
"""
Vendor push (helix_vendor_push.py) and the AD5X IFS module
(helix_vendor_ad5x.py): Adventurer5M.json broadcast once per change, the
feature unavailable where the file is not, and no switch.

Run with: pytest tests/test_helix_vendor_ad5x.py -v
"""

import os
import sys
from pathlib import Path

import pytest
import pytest_asyncio

sys.path.insert(0, str(Path(__file__).parent.parent))
sys.path.insert(0, str(Path(__file__).parent))

from helix_print import HELIX_SCREEN_NAMESPACE, PLUGIN_FEATURES_KEY
from helix_vendor_ad5x import (
    AD5X_FEATURE, AD5X_VENDOR, ADVENTURER_JSON, NO_FILE_REASON, UNREADABLE_REASON,
)
from helix_vendor_push import VENDOR_STATE_EVENT, Watcher
from moonraker_fakes import ConfigFileManager, MockWebRequest

SAMPLE = '{"FFMInfo":{"ffmColor1":"#FF0000","ffmType1":"PLA"}}'
EDITED = '{"FFMInfo":{"ffmColor1":"#00FF00","ffmType1":"PETG"}}'


class Server:
    """Records broadcasts and notification registrations."""

    def __init__(self, mock_server):
        self.sent = []
        self.registered = []
        mock_server.send_event = lambda event, *args: self.sent.append((event, args))
        mock_server.register_notification = self.registered.append


@pytest.fixture
def config_dir(tmp_path):
    path = tmp_path / "config"
    path.mkdir()
    return path


@pytest_asyncio.fixture
async def started(helix_print_component, mock_server, temp_gcodes_dir, config_dir):
    """The component started on a printer whose config root is config_dir."""
    mock_server.components["file_manager"] = ConfigFileManager(temp_gcodes_dir, str(config_dir))
    server = Server(mock_server)

    async def start():
        await helix_print_component.component_init()
        vendor = next(v for v in helix_print_component.vendor_pushes
                      if v.push.vendor == AD5X_VENDOR)
        return vendor

    return start, server


def write(config_dir, text, bump=0):
    path = config_dir / ADVENTURER_JSON
    path.write_text(text)
    if bump:
        st = path.stat()
        os.utime(path, ns=(st.st_atime_ns, st.st_mtime_ns + bump))
    return path


def pushes(server):
    return [args[0] for event, args in server.sent if event == VENDOR_STATE_EVENT]


async def status(mock_server):
    return await mock_server.endpoints["/server/helix/status"](MockWebRequest({}))


# ============================================================================
# Shared push plumbing
# ============================================================================


class TestVendorPush:
    @pytest.mark.asyncio
    async def test_a_failing_check_does_not_stop_the_watcher(self):
        calls = []

        async def check():
            calls.append(1)
            if len(calls) == 1:
                raise RuntimeError("boom")

        watcher = Watcher("t", 1.0, check)

        async def sleep(_interval):
            if len(calls) >= 3:
                watcher.close()

        watcher._sleep = sleep
        await watcher.run()
        assert len(calls) == 3


# ============================================================================
# AD5X IFS
# ============================================================================


class TestAd5x:
    @pytest.mark.asyncio
    async def test_unavailable_until_the_file_appears_then_on_with_no_switch(
            self, started, mock_server, config_dir):
        start, server = started
        vendor = await start()
        await vendor.helix.database.insert_item(
            HELIX_SCREEN_NAMESPACE, PLUGIN_FEATURES_KEY, {AD5X_FEATURE: False})
        await vendor.check()
        entry = (await status(mock_server))["features"][AD5X_FEATURE]
        assert (entry["available"], entry["enabled"], entry["reason"]) == \
            (False, False, NO_FILE_REASON)
        assert pushes(server) == []

        write(config_dir, SAMPLE)
        assert (await status(mock_server))["features"][AD5X_FEATURE]["reason"] == \
            UNREADABLE_REASON
        await vendor.check()
        assert len(pushes(server)) == 1
        assert (await status(mock_server))["features"][AD5X_FEATURE] == {
            "version": 1, "available": True, "enabled": True, "reason": None}

    @pytest.mark.asyncio
    async def test_pushes_the_text_once_per_change(self, started, config_dir):
        write(config_dir, SAMPLE)
        start, server = started
        vendor = await start()

        await vendor.check()
        await vendor.check()
        assert pushes(server) == [
            {"vendor": AD5X_VENDOR, "payload": {"file": ADVENTURER_JSON, "content": SAMPLE}}
        ]

        # Rewritten with the same text: the stat moved, nothing to push
        write(config_dir, SAMPLE, bump=10**9)
        await vendor.check()
        assert len(pushes(server)) == 1

        write(config_dir, EDITED, bump=2 * 10**9)
        await vendor.check()
        assert pushes(server)[-1]["payload"]["content"] == EDITED
        assert len(pushes(server)) == 2

    @pytest.mark.asyncio
    async def test_text_that_is_not_json_is_not_pushed(self, started, mock_server, config_dir):
        write(config_dir, SAMPLE[:20])
        start, server = started
        vendor = await start()
        await vendor.check()
        assert pushes(server) == []
        assert (await status(mock_server))["features"][AD5X_FEATURE]["reason"] == \
            UNREADABLE_REASON

        # Same stat, now complete: read again, since the half-written read was dropped
        write(config_dir, SAMPLE)
        await vendor.check()
        assert pushes(server)[-1]["payload"]["content"] == SAMPLE
        assert (await status(mock_server))["features"][AD5X_FEATURE]["available"] is True

    @pytest.mark.asyncio
    async def test_a_file_change_event_checks_at_once(self, started, config_dir):
        start, server = started
        vendor = await start()
        write(config_dir, SAMPLE)

        await vendor.on_filelist_changed({"item": {"root": "gcodes", "path": ADVENTURER_JSON}})
        assert pushes(server) == []
        await vendor.on_filelist_changed({"action": "modify_file",
                                          "item": {"root": "config", "path": ADVENTURER_JSON}})
        assert len(pushes(server)) == 1
