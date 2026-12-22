# SPDX-License-Identifier: GPL-3.0-or-later
"""Stand-ins for the Moonraker components the plugin suites drive."""

import asyncio
from typing import Any, Dict, Optional
from unittest.mock import AsyncMock, MagicMock


class MockWebRequest:
    """Mock WebRequest for testing API endpoints."""

    def __init__(self, params: Dict[str, Any]):
        self._params = params

    def get_str(self, key: str, default: str = "") -> str:
        return str(self._params.get(key, default))

    def get(self, key: str, default: Any = None) -> Any:
        return self._params.get(key, default)

    def get_list(self, key: str, default: list = None) -> list:
        # Moonraker's WebRequest.get_list takes a comma-separated string or a
        # list of strings, and rejects a list holding anything else.
        value = self._params.get(key, default or [])
        if isinstance(value, str):
            return [v.strip() for v in value.split(",") if v.strip()]
        if isinstance(value, list) and all(isinstance(v, str) for v in value):
            return value
        raise Exception(f"400: Invalid list format for argument '{key}', "
                        "expected all values to be of type str.")

    def get_boolean(self, key: str, default: bool = False) -> bool:
        return bool(self._params.get(key, default))


class MockServer:
    """Mock Moonraker server for testing."""

    def __init__(self):
        self.endpoints = {}
        self.event_handlers = {}
        self.components = {}
        self._error_class = Exception

    def register_endpoint(self, path: str, methods: list, handler):
        self.endpoints[path] = handler

    def register_event_handler(self, event: str, callback):
        if event not in self.event_handlers:
            self.event_handlers[event] = []
        self.event_handlers[event].append(callback)

    def lookup_component(self, name: str, default=None):
        return self.components.get(name, default)

    def get_event_loop(self):
        return MockEventLoop()

    def error(self, message: str, code: int = 500):
        return Exception(f"{code}: {message}")


class MockEventLoop:
    """Mock event loop for testing."""

    def register_callback(self, callback, *args):
        pass

    def delay_callback(self, delay: float, callback, *args):
        pass

    def run_in_thread(self, callback, *args):
        return asyncio.get_event_loop().run_in_executor(None, callback, *args)


class MockFileManager:
    """Mock file manager for testing."""

    def __init__(self, gcodes_path: str):
        self._gcodes_path = gcodes_path

    def get_directory(self, name: str) -> str:
        if name == "gcodes":
            return self._gcodes_path
        return ""


class ConfigFileManager(MockFileManager):
    def __init__(self, gcodes_path, config_path):
        super().__init__(gcodes_path)
        self._config_path = config_path

    def get_directory(self, name):
        if name == "config":
            return self._config_path
        return super().get_directory(name)


class MockDatabase:
    """Mock database component for testing.

    Mirrors the real Moonraker v0.10.0 `database` component's public surface
    (verified from Moonraker source commit d5ee171): sql_execute, insert_item,
    get_item, update_item, delete_item, ns_items, ns_length. There is NO
    `execute_db_command` - that API was renamed/removed upstream. Only defining
    the real methods means calling anything else raises AttributeError, same as
    it would against the production object.
    """

    def __init__(self):
        self.namespaces: Dict[str, Dict[str, Any]] = {}
        self.sql_commands = []

    async def sql_execute(self, sql: str, params: Optional[list] = None):
        self.sql_commands.append((sql, params))
        return MagicMock(lastrowid=1, rowcount=0)

    @staticmethod
    def _key(key: Any) -> str:
        # A one-element list names a key whole, as Moonraker takes it.
        return ".".join(key) if isinstance(key, list) else key

    async def insert_item(self, namespace: str, key: Any, value: Any) -> None:
        self.namespaces.setdefault(namespace, {})[self._key(key)] = value

    async def get_item(self, namespace: str, key: Any = None, default: Any = None) -> Any:
        if key is None:
            if namespace not in self.namespaces:
                return default
            return dict(self.namespaces[namespace])
        return self.namespaces.get(namespace, {}).get(self._key(key), default)

    async def update_item(self, namespace: str, key: Any, value: Any) -> None:
        self.namespaces.setdefault(namespace, {})[self._key(key)] = value

    async def delete_item(self, namespace: str, key: Any) -> None:
        self.namespaces.get(namespace, {}).pop(self._key(key), None)

    async def ns_items(self, namespace: str) -> list:
        return list(self.namespaces.get(namespace, {}).items())

    async def ns_length(self, namespace: str) -> int:
        return len(self.namespaces.get(namespace, {}))


class MockKlippy:
    """Mock klippy_connection component for testing.

    Mirrors the real Moonraker v0.10.0 `KlippyConnection`'s public async surface:
    request(web_request) and rollover_log(). It has NO `run_gcode` - that method
    lives on klippy_apis (see MockKlippyApis below). Calling run_gcode on this
    mock raises AttributeError, reproducing the production crash reported in
    debug bundle RA6EPJTZ ("'KlippyConnection' object has no attribute
    'run_gcode'").
    """

    def __init__(self):
        self.requests_sent = []

    async def request(self, web_request):
        self.requests_sent.append(web_request)
        return {}

    async def rollover_log(self):
        pass


class MockKlippyApis:
    """Mock klippy_apis component for testing.

    Mirrors the real Moonraker v0.10.0 `KlippyAPI`'s public async surface
    (verified from Moonraker source commit d5ee171): run_gcode, start_print,
    do_restart, pause_print, resume_print, cancel_print, emergency_stop,
    query_objects, get_object_list, list_endpoints, subscribe_objects,
    get_klippy_info. This is the correct component for Klipper interaction
    (SDCARD_PRINT_FILE, RESTART, etc.) - not klippy_connection.
    """

    def __init__(self):
        self.run_gcode = AsyncMock(return_value="ok")
        self.start_print = AsyncMock(return_value=None)
        self.do_restart = AsyncMock(return_value=None)
        self.pause_print = AsyncMock(return_value=None)
        self.resume_print = AsyncMock(return_value=None)
        self.cancel_print = AsyncMock(return_value=None)
        self.emergency_stop = AsyncMock(return_value=None)
        self.query_objects = AsyncMock(return_value={})
        self.get_object_list = AsyncMock(return_value=[])
        self.list_endpoints = AsyncMock(return_value={})
        self.subscribe_objects = AsyncMock(return_value={})
        self.get_klippy_info = AsyncMock(return_value={})


class PrinterJob:
    """Stand-in for Moonraker's PrinterJob with the same attribute round-trip.

    HelixPrint resolves PrinterJob from the module that defines the live
    history component, so MockHistory's module has to offer one.
    """

    def __init__(self, data: Dict[str, Any] = None):
        self.user = "No User"
        self.filename = None
        self.status = "in_progress"
        self.start_time = 0.0
        self.end_time = None
        self.print_duration = 0.0
        self.total_duration = 0.0
        self.filament_used = 0.0
        self.metadata: Dict[str, Any] = {}
        self.auxiliary_data: list = []
        self.update_from_ps(data or {})

    def update_from_ps(self, data: Dict[str, Any]) -> None:
        for i in data:
            if hasattr(self, i) and data[i] is not None:
                setattr(self, i, data[i])


class MockHistory:
    """Mock history component for testing.

    Mirrors the real Moonraker v0.10.0 `history` component: get_job(job_id)
    accepts a hex string or an int and returns a plain column dict, and
    save_job(job, job_id) takes a PrinterJob plus the numeric id. There is no
    `modify_job` - that method is not part of the component.
    """

    def __init__(self):
        self.jobs: Dict[int, Dict[str, Any]] = {}
        self.save_job_calls = []

    @staticmethod
    def _key(job_id) -> int:
        return int(job_id, 16) if isinstance(job_id, str) else int(job_id)

    def add_job(self, job_id, **columns) -> Dict[str, Any]:
        """Seed a job row with the columns job_history actually carries."""
        key = self._key(job_id)
        job = {
            "job_id": f"{key:06X}",
            "user": "helix",
            "filename": ".helix_print/abcd_benchy.gcode",
            "status": "completed",
            "start_time": 100.0,
            "end_time": 200.0,
            "print_duration": 90.0,
            "total_duration": 100.0,
            "filament_used": 1.5,
            "metadata": {},
            "auxiliary_data": [],
            "instance_id": "default",
        }
        job.update(columns)
        self.jobs[key] = job
        return job

    async def get_job(self, job_id):
        job = self.jobs.get(self._key(job_id))
        return dict(job) if job is not None else None

    async def save_job(self, job, job_id=None):
        self.save_job_calls.append((job, job_id))


class MockConfigHelper:
    """Mock config helper for testing."""

    def __init__(self, server: MockServer, options: Dict[str, Any] = None):
        self._server = server
        self._options = options or {}

    def get_server(self):
        return self._server

    def get(self, key: str, default: str = None) -> str:
        return self._options.get(key, default)

    def getint(self, key: str, default: int = None) -> int:
        return int(self._options.get(key, default))

    def getboolean(self, key: str, default: bool = None) -> bool:
        return bool(self._options.get(key, default))


class Moonraker093Database:
    """The namespace half of Moonraker v0.9.3's `database` component, as
    vendored by Forge-X: no execute_db_command (so the plugin takes the
    namespace route), no ns_items, string keys split on "." with an empty
    segment refused, nested inserts for multi-segment keys, and get_item
    with no key returning the whole namespace."""

    def __init__(self):
        self.ns: Dict[str, Dict[str, Any]] = {}

    class Error(Exception):
        def __init__(self, message, status_code=400):
            super().__init__(message)
            self.status_code = status_code

    @classmethod
    def _parse(cls, key):
        keys = key if isinstance(key, list) else key.split(".")
        if not keys or "" in keys:
            raise cls.Error(f"Invalid Key Format: '{key}'")
        return keys

    async def insert_item(self, namespace, key, value):
        keys = self._parse(key)
        store = self.ns.setdefault(namespace, {})
        if len(keys) == 1:
            store[keys[0]] = value
            return
        record = store.get(keys[0])
        if not isinstance(record, dict):
            record = {}
        item = record
        for k in keys[1:-1]:
            item = item.setdefault(k, {})
        item[keys[-1]] = value
        store[keys[0]] = record

    async def update_item(self, namespace, key, value):
        keys = self._parse(key)
        store = self.ns.get(namespace, {})
        if keys[0] not in store:
            raise self.Error(f"Key '{key}' in namespace '{namespace}' not found", 404)
        if len(keys) == 1 and isinstance(value, dict) and isinstance(store[keys[0]], dict):
            store[keys[0]].update(value)
        else:
            await self.insert_item(namespace, key, value)

    async def get_item(self, namespace, key=None, default=Exception):
        try:
            if key is None:
                if namespace not in self.ns:
                    raise self.Error(f"Namespace {namespace} not found", 404)
                return dict(self.ns[namespace])
            keys = self._parse(key)
            value = self.ns[namespace][keys[0]]
            for k in keys[1:]:
                value = value[k]
            return value
        except (KeyError, TypeError, self.Error):
            if default is not Exception:
                return default
            raise self.Error(f"Key '{key}' in namespace '{namespace}' not found", 404)

    async def delete_item(self, namespace, key):
        keys = self._parse(key)
        return self.ns.get(namespace, {}).pop(keys[0], None)


class ServerError(Exception):
    def __init__(self, message, status_code=400):
        super().__init__(message)
        self.status_code = status_code


class FakeServer:
    """The server as the feature components use it: endpoints, events,
    notifications, a thread-running event loop and coded errors."""

    def __init__(self):
        self.endpoints: Dict[str, Any] = {}
        self.event_handlers: Dict[str, list] = {}
        self.notifications: list = []
        self.events: list = []

    def get_event_loop(self):
        return self

    def run_in_thread(self, callback, *args):
        return asyncio.get_event_loop().run_in_executor(None, callback, *args)

    def register_endpoint(self, path, methods, handler):
        self.endpoints[path] = handler

    def register_event_handler(self, event, handler):
        self.event_handlers.setdefault(event, []).append(handler)

    def register_notification(self, name):
        self.notifications.append(name)

    def send_event(self, event, data):
        self.events.append((event, data))

    def error(self, message, code=400):
        return ServerError(message, code)


class FakeDatabase:
    """Namespace items keyed by a one-element list, so a dotted filename is not
    split into nested keys."""

    def __init__(self):
        self.ns: Dict[str, Dict[str, Any]] = {}

    async def insert_item(self, namespace, key, value):
        assert isinstance(key, list) and len(key) == 1
        self.ns.setdefault(namespace, {})[key[0]] = value

    async def get_item(self, namespace, key=None, default=None):
        items = self.ns.get(namespace)
        if key is None:
            return dict(items) if items is not None else default
        return items.get(key[0], default) if items else default

    async def delete_item(self, namespace, key):
        self.ns.get(namespace, {}).pop(key[0], None)


class NsItemsOnlyDatabase(FakeDatabase):
    """A database whose get_item cannot read a whole namespace, only ns_items."""

    async def get_item(self, namespace, key=None, default=None):
        if key is None:
            raise KeyError(namespace)
        return await super().get_item(namespace, key, default)

    async def ns_items(self, namespace):
        return list(self.ns.get(namespace, {}).items())


class FakeRequest:
    def __init__(self, params=None):
        self.params = params or {}

    def get_str(self, key, default=None):
        return self.params.get(key, default)
