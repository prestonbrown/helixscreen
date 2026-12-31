# HelixScreen Tests

Where the tests are and how to run them. How to write one, which fixture to use and what
earns a place in the suite is in [CLAUDE.md](CLAUDE.md). Tags, parallel runs, mutation testing
and debugging are in [docs/devel/TESTING.md](../docs/devel/TESTING.md).

## Layout

| Path | Contents |
|------|----------|
| `unit/` | Catch2 C++ tests. New `.cpp` files are picked up by the build |
| `mocks/` | Test-only mocks, see [mocks/README.md](mocks/README.md) |
| `shell/` | `bats` tests for the installer, packaging and lint gates |
| `ui/` | pytest suite that drives a real running `helix-screen` through `helix-screen ctl` |
| `test_helpers/` | `*TestAccess` friend classes for private members |
| `python/`, `perf/`, `plugin-host/`, `fixtures/` | Script tests, runtime cost limits, plugin host tests, test data |

The C++ framework is Catch2 v3, vendored as `catch_amalgamated.hpp` and `.cpp`.

## Running

```bash
make t F='[tag]'                 # build the tests, then run one tag or case
make test                        # build the tests only (does not run them)
make unit-sweep                  # build and run the C++ suite in parallel
make full-test-run               # unit-sweep plus the bats suite
./build/bin/helix-tests "[tag]"  # run one tag without rebuilding
./build/bin/helix-tests --list-tests
```

`make` alone builds only the app, so run `make test` before using `helix-tests` directly.

The UI suite needs a built app and the Python venv:

```bash
make
./.venv/bin/python -m pytest tests/ui/ -v
```

See [UI_TESTING.md](../docs/devel/UI_TESTING.md) § "Out-of-Process Tests".
