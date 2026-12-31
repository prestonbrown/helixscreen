# Test Mocks

Test-only stand-ins, built into `helix-tests`. They run against real LVGL.

| File | What it stands in for |
|------|-----------------------|
| `mock_websocket_server.h` / `.cpp` | A Moonraker WebSocket server on a loopback port, for the real `MoonrakerClient` |
| `mock_printer_state.h` | State shared by the client mock and the API mock, so both report the same printer |
| `mock_mdns_discovery.h` | mDNS discovery that finds nothing on its own |
| `moonraker_client_mock_test_access.cpp` | Test access into `MoonrakerClientMock` |

Two more live in `tests/`: `fake_moonraker_client.h` (a minimal `helix::IMoonrakerClient`) and
`mock_input_tree.h` (a fake input device tree).

The simulated printer that `--test` runs on is not here. `MoonrakerClientMock`,
`MoonrakerAPIMock` and the per-system mocks live in `src/mock/`, and the unit tests use them
too. See [MOCK_ENVIRONMENT_VARIABLES.md](../../docs/devel/MOCK_ENVIRONMENT_VARIABLES.md) for
what shapes them.
