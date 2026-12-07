# SPDX-License-Identifier: GPL-3.0-or-later
"""
Companion status: HelixScreen's own view of the print, rebroadcast for the
small displays that sit beside it (helix-knomi).

Moonraker sends no notification when a database record changes, so a
companion that wants the PRINT_START phase and the progress and ETA the app
shows cannot watch a record for them. The app posts the status here; the
plugin keeps the last copy and broadcasts it as
`notify_helix_companion_status` with params [status], when it differs from
the last one sent, or when an equal one arrives REBROADCAST_S after the last
broadcast (the app's keepalive, which keeps a display's copy from expiring).

Message v1 (keys exactly): version, phase (a PRINT_START phase name, null
when idle), phase_progress (0-100), phase_message, preprint_remaining_s
(int or null), progress (0-100, the percent the app displays), eta_s (int or
null), layer (int or null), layers (int or null).

The endpoint is POST-only because a Moonraker endpoint that takes several
request types names its JSON-RPC methods get_<name> and post_<name>; a
POST with no `status` argument reads the last copy. The copy lives in memory:
after a Moonraker restart it is null until the app posts again, and a read
returns null once the copy is older than MAX_AGE_S (the app repeats it every
15 s while a print or PRINT_START is in progress).

Python 3.8, stdlib only.
"""

import logging
import time
from typing import Any, Callable, Dict, Optional

import helix_vendor_push

COMPANION_FEATURE = "companion_status"
COMPANION_FEATURE_VERSION = 1
ENDPOINT = "/server/helix/companion_status"
# Broadcast as notify_helix_companion_status, params [status]
COMPANION_EVENT = "helix_print:helix_companion_status"
STATUS_VERSION = 1
# A v1 status is about 200 bytes; the cap keeps a misbehaving caller from
# filling every websocket client's buffer.
MAX_STATUS_BYTES = 2048
# A read returns null once the last copy is older than this, so a display that
# reconnects never takes a status from a print that ended or an app that left.
MAX_AGE_S = 60.0
# An unchanged status is broadcast again once this long has passed since the
# last broadcast: a display drops what it shows when no broadcast arrives for
# a while, and the app repeats an unchanged status as its keepalive.
REBROADCAST_S = 10.0

_REGISTERED_ATTR = "_helix_companion_registered"


def _is_int(value: Any) -> bool:
    return isinstance(value, int) and not isinstance(value, bool)


# key -> (accepts null, check of a non-null value)
_FIELDS = {
    "phase": (True, lambda v: isinstance(v, str)),
    "phase_progress": (False, lambda v: _is_int(v) and 0 <= v <= 100),
    "phase_message": (False, lambda v: isinstance(v, str)),
    "preprint_remaining_s": (True, _is_int),
    "progress": (False, lambda v: _is_int(v) and 0 <= v <= 100),
    "eta_s": (True, _is_int),
    "layer": (True, _is_int),
    "layers": (True, _is_int),
}


def validate_status(status: Any) -> Optional[str]:
    """Why `status` is not an acceptable v1 message, or None when it is: an
    object with exactly the v1 keys, each of its type."""
    if not isinstance(status, dict):
        return "status must be an object"
    if not _is_int(status.get("version")) or status["version"] != STATUS_VERSION:
        return "unsupported status version"
    if set(status) != set(_FIELDS) | {"version"}:
        return "status keys must be exactly the v1 keys"
    for key, (nullable, check) in _FIELDS.items():
        value = status[key]
        if value is None:
            if not nullable:
                return "%s must not be null" % key
        elif not check(value):
            return "%s has the wrong type or range" % key
    if len(helix_vendor_push.payload_key(status)) > MAX_STATUS_BYTES:
        return "status too large"
    return None


class HelixCompanion:
    def __init__(self, helix: Any, clock: Callable[[], float] = time.monotonic) -> None:
        self.helix = helix
        self._clock = clock
        self._received_at = 0.0
        self.server = helix.server
        self._last: Optional[Dict[str, Any]] = None
        self._last_sent_key: Optional[str] = None
        self._last_sent_at = 0.0

    def start(self) -> None:
        if not getattr(self.server, _REGISTERED_ATTR, False):
            register = getattr(self.server, "register_notification", None)
            if register is not None:
                register(COMPANION_EVENT)
                setattr(self.server, _REGISTERED_ATTR, True)
        self.server.register_endpoint(ENDPOINT, ["POST"], self.handle_status)

    def last(self) -> Optional[Dict[str, Any]]:
        """The last copy, or None when there is none or it is older than MAX_AGE_S."""
        if self._last is None or self._clock() - self._received_at > MAX_AGE_S:
            return None
        return self._last

    async def handle_status(self, web_request: Any) -> Dict[str, Any]:
        status = web_request.get("status", None)
        if status is None:
            return {"status": self.last()}
        problem = validate_status(status)
        if problem is not None:
            raise self.server.error(problem, 400)
        self._last = status
        self._received_at = self._clock()
        self._broadcast_if_changed(status)
        return {"status": status}

    def _broadcast_if_changed(self, status: Dict[str, Any]) -> None:
        key = helix_vendor_push.payload_key(status)
        now = self._clock()
        if key == self._last_sent_key and now - self._last_sent_at < REBROADCAST_S:
            return
        self._last_sent_key = key
        self._last_sent_at = now
        send = getattr(self.server, "send_event", None)
        if send is not None:
            send(COMPANION_EVENT, status)
        else:
            logging.debug("HelixPrint: companion status not broadcast: no send_event")
