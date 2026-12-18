# esp_littlefs (vendored)

joltwallet's LittleFS component, version **1.23.1**, from
[joltwallet/esp_littlefs](https://github.com/joltwallet/esp_littlefs) at commit
`4a4dedaf4c02a1a28c28c5cc1c38e1504f18c741` (littlefs 2.11), MIT (`LICENSE`,
`src/littlefs/LICENSE.md`).

It is a local component so the firmware can carry changes to it: ESP-IDF builds a local
component in place of the managed one, and nothing declares the managed dependency. The
import is the registry package's build files, headers, the component sources and the
littlefs core (`lfs.c`, `lfs.h`, `lfs_util.c`, `lfs_util.h`), byte-identical to the registry
package (its `CHECKSUMS.json`); the examples, tests, benches, scripts and the legacy
make/PlatformIO files are left out.

Our changes are the commits on top of the import commit, so `git log -- <this directory>`
lists them. To move to a newer upstream: re-import that version as one commit, then replay
those commits.
