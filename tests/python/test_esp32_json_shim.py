# SPDX-License-Identifier: GPL-3.0-or-later
"""The firmware's vendored nlohmann/json parses a document given a parser callback.

filament_database.cpp reads the material types out of assets/filaments.json with a
callback that keeps only the top-level `types` array, so the product list never becomes
a DOM. A firmware json.hpp whose parse() refuses a callback leaves the K-Touch with an
empty material table: every preset reads 0 °C and every material lookup misses.

The header is compiled the way the firmware compiles it (ESP_PLATFORM and the K-Touch's
IDF target macros from sdkconfig.h, no exceptions, no RTTI) with the host compiler; the
desktop build never includes this copy. Without a host compiler the test skips, except
under CI, where a missing compiler fails it rather than passing silently.
"""
import os
import shutil
import subprocess
from pathlib import Path

import pytest

REPO = Path(__file__).resolve().parents[2]
SHIM = REPO / "firmware" / "helixscreen-esp32" / "components" / "helixnet" / "shim"

# What ESP-IDF defines for the K-Touch build: ESP_PLATFORM on the command line, the
# target macros from sdkconfig.h (sdkconfig.defaults: CONFIG_IDF_TARGET="esp32s3").
FIRMWARE_DEFINES = ["-DESP_PLATFORM", '-DCONFIG_IDF_TARGET="esp32s3"',
                    "-DCONFIG_IDF_TARGET_ESP32S3=1"]

# The same depth-1 key filter as filament_database.cpp#read_asset_types.
PROGRAM = r"""
#include "nlohmann/json.hpp"

#include <cstdio>
#include <string>

int main() {
    const std::string text = R"({"types":[{"name":"PLA","bed":60}],"products":[{"id":"x"}]})";
    auto doc = nlohmann::json::parse(
        text,
        [](int depth, nlohmann::json::parse_event_t event, nlohmann::json& parsed) {
            return !(depth == 1 && event == nlohmann::json::parse_event_t::key &&
                     parsed != "types");
        },
        false);
    if (doc.is_discarded()) {
        std::puts("discarded");
        return 1;
    }
    if (doc.contains("products") || !doc.contains("types")) {
        std::puts("filter not applied");
        return 2;
    }
    std::printf("%s %d\n", doc["types"][0]["name"].get_ref<const std::string&>().c_str(),
                doc["types"][0]["bed"].get<int>());
    return 0;
}
"""


def host_cxx():
    for name in ("c++", "g++", "clang++"):
        path = shutil.which(name)
        if path:
            return path
    return None


def test_firmware_json_header_parses_with_a_callback(tmp_path):
    cxx = host_cxx()
    if cxx is None:
        if os.environ.get("CI"):
            pytest.fail("no host C++ compiler on a CI runner")
        pytest.skip("no host C++ compiler")
    src = tmp_path / "callback_parse.cpp"
    src.write_text(PROGRAM)
    exe = tmp_path / "callback_parse"
    build = subprocess.run(
        [cxx, "-std=c++17", *FIRMWARE_DEFINES, "-fno-exceptions", "-fno-rtti",
         f"-I{SHIM}", str(src), "-o", str(exe)],
        capture_output=True, text=True)
    assert build.returncode == 0, f"the firmware json.hpp did not compile:\n{build.stderr}"
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.stdout.strip() == "PLA 60"
    assert run.returncode == 0
