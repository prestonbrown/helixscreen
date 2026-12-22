// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for server-side symbol resolution.

import { describe, it, expect } from "vitest";
import {
  symbolMapName,
  parseSymbolTable,
  lookupSymbol,
  resolveBacktrace,
  scanStackForReturnAddresses,
} from "../symbol-resolver";

// ---------- Sample nm -nC output ----------

const SAMPLE_NM_OUTPUT = `00010000 T _start
00010100 T _init
00020000 T main
00020200 T Application::run()
00020500 t Application::handle_signal(int)
00030000 W std::vector<int>::push_back(int const&)
00040000 D global_data
00050000 B bss_section
00060000 T PrinterState::update()
00060200 T PrinterState::connect()
`;

// A static non-PIE device build (k1, ad5m, ad5x, cc1, k2, snapmaker-u1) is
// linked at a fixed base, so its nm addresses are already runtime addresses.
// The device still reports a load_base: dl_iterate_phdr hands back the mapping
// address rather than a bias for a static image, so the report carries the
// link address itself. Addresses here are the real v1.0.0 k1 layout.
const NONPIE_NM_OUTPUT = `00410228 T _init
00410260 T _ftext
008c9038 T helix::SettingsManager::init_subjects()
009bc134 t std::_Function_handler<void (), FanControlOverlay::on_activate()>::_M_invoke(std::_Any_data const&)
009bdcb4 T helix::ui::ExcludeObjectSideList::populate_rows()
00cc9470 T helix::ui::WizardWifiStep::update_wifi_ip(char const*)
00dbc0d8 T lv_obj_get_child_count
00dbdc40 T lv_obj_find_by_name
0127ee4c T _fini
`;

// Values may be a string (served via .text(), for uncompressed .sym keys) or a
// Uint8Array (served via .arrayBuffer(), for compressed .sym.zst keys).
function createMockBucket(files: Record<string, string | Uint8Array> = {}): R2Bucket {
  return {
    async get(key: string) {
      const content = files[key];
      if (content == null) return null;
      if (typeof content === "string") {
        return { text: async () => content };
      }
      return {
        arrayBuffer: async () =>
          content.buffer.slice(content.byteOffset, content.byteOffset + content.byteLength),
      };
    },
  } as unknown as R2Bucket;
}

// ---------- parseSymbolTable ----------

describe("parseSymbolTable", () => {
  it("keeps only text symbols, with their whole demangled names", () => {
    const input = `not a valid line
00010000 T _start
00020000 T main
00020500 t Application::handle_signal(int)

00030000 W std::vector<int>::push_back(int const&)
00040000 D global_data
00050000 B bss_section
004dd6c0 t tvgSwRle.cpp.a1b2c3d4
1bdf2f2c t lv_i18n_translations.c.35cb4f60`;
    expect(parseSymbolTable(input)).toEqual([
      { address: 0x10000, type: "T", name: "_start" },
      { address: 0x20000, type: "T", name: "main" },
      { address: 0x20500, type: "t", name: "Application::handle_signal(int)" },
      { address: 0x30000, type: "W", name: "std::vector<int>::push_back(int const&)" },
    ]);
    expect(parseSymbolTable("\n\n\n")).toEqual([]);
  });
});

// ---------- lookupSymbol ----------

describe("lookupSymbol", () => {
  it("returns the symbol at or before an address", () => {
    const symbols = [
      { address: 0x1000, type: "T", name: "func_a" },
      { address: 0x2000, type: "T", name: "func_b" },
      { address: 0x3000, type: "T", name: "func_c" },
    ];
    const rows: [typeof symbols, number, string | undefined][] = [
      [symbols, 0x2000, "func_b"],
      [symbols, 0x2500, "func_b"],
      [symbols, 0x5000, "func_c"],
      [symbols, 0x500, undefined],
      [[], 0x1000, undefined],
      [symbols.slice(0, 1), 0x1500, "func_a"],
      [symbols.slice(0, 1), 0x500, undefined],
    ];
    for (const [table, addr, name] of rows)
      expect(lookupSymbol(table, addr)?.name, `${addr} in ${table.length}`).toBe(name);
  });
});

// ---------- resolveBacktrace ----------

describe("resolveBacktrace", () => {
  const symFileContent = SAMPLE_NM_OUTPUT;

  // zstd -19 of SAMPLE_NM_OUTPUT (base64) — the release pipeline publishes maps
  // only as .sym.zst, so this is the format the worker actually fetches. The
  // zstd test below decodes this and asserts the expected symbols resolve; if
  // SAMPLE_NM_OUTPUT's addresses change, regenerate with:
  //   zstd -19 -c sample.txt | base64 -w0
  const SAMPLE_NM_ZSTD_B64 =
    "KLUv/WQiAH0FAEIKIBhg1wOLeRgdJGRS9KbUB/CfP5gvn4aBYQ7AILyc7lUWgzCfqUyDcD4/ZOd72yfx2i/njfdOrkH4mYqUp0or5xzBX6/SXZKnaF0tg3B5b8XWl3ODkPrrJOO9Bcpe9Y2TUs7WI4PgmoXQaz/LplnGFN6MFe1NAG/5b3SRe+894r0XFCDAQtwNklBsdM+82tussr4w6+1emXO32yVs+QRMMBZXjEFGeUmb8aqWhgETRGlc";
  const symFileZstd = Uint8Array.from(atob(SAMPLE_NM_ZSTD_B64), (c) => c.charCodeAt(0));

  // The explicit load_base is used as given, never auto-detected over.
  it("resolves from a zstd-compressed .sym.zst (the published format)", async () => {
    const bucket = createMockBucket({
      "symbols/v0.9.9/pi.sym.zst": symFileZstd,
    });

    const report = {
      app_version: "0.9.9",
      platform: "pi",
      load_base: "0x0",
      backtrace: ["0x00020200", "0x00020000", "0x00010000"],
    };

    const result = await resolveBacktrace(bucket, report);
    expect(result.symbolFileFound).toBe(true);
    expect(result.autoDetectedBase).toBe(false);
    expect(result.frames[0].symbol).toBe("Application::run()+0x0");
    expect(result.frames[1].symbol).toBe("main+0x0");
    expect(result.frames[2].symbol).toBe("_start+0x0");
  });

  it("an fbdev binary resolves against its own -fbdev map, not the DRM map", async () => {
    const bucket = createMockBucket({
      "symbols/v0.9.9/pi.sym.zst": new TextEncoder().encode("not used"),
      "symbols/v0.9.9/pi.sym": "00020000 T drm_build_only\n",
      "symbols/v0.9.9/pi-fbdev.sym.zst": symFileZstd,
    });

    const report = {
      app_version: "0.9.9",
      platform: "pi",
      display_backend: "fbdev",
      load_base: "0x0",
      backtrace: ["0x00020000"],
    };

    const result = await resolveBacktrace(bucket, report);
    expect(result.symbolFileFound).toBe(true);
    expect(result.frames[0].symbol).toBe("main+0x0");
  });

  it("names the map by platform, with -fbdev only for an fbdev binary", () => {
    expect(symbolMapName({ platform: "pi32", display_backend: "fbdev" })).toBe("pi32-fbdev");
    expect(symbolMapName({ platform: "pi", display_backend: "drm" })).toBe("pi");
    expect(symbolMapName({ app_platform: "k1" })).toBe("k1");
    expect(symbolMapName({})).toBeUndefined();
  });

  it("resolves backtrace with non-zero load_base", async () => {
    const bucket = createMockBucket({
      "symbols/v0.9.9/pi.sym": symFileContent,
    });

    const loadBase = 0xaaaa0000;
    const report = {
      app_version: "0.9.9",
      platform: "pi",
      load_base: `0x${loadBase.toString(16)}`,
      backtrace: [`0x${(loadBase + 0x20200).toString(16)}`],
    };

    const result = await resolveBacktrace(bucket, report);
    expect(result.symbolFileFound).toBe(true);
    expect(result.loadBase).toBe(`0x${loadBase.toString(16)}`);
    expect(result.frames[0].symbol).toBe("Application::run()+0x0");
  });

  it("auto-detects load_base when not provided", async () => {
    const bucket = createMockBucket({
      "symbols/v0.9.9/pi.sym": symFileContent,
    });

    const loadBase = 0xbbbb0000;
    const report = {
      app_version: "0.9.9",
      platform: "pi",
      backtrace: [
        `0x${(loadBase + 0x20200).toString(16)}`, // Application::run
        `0x${(loadBase + 0x20000).toString(16)}`, // main
        `0x${(loadBase + 0x10000).toString(16)}`, // _start
      ],
    };

    const result = await resolveBacktrace(bucket, report);
    expect(result.symbolFileFound).toBe(true);
    expect(result.autoDetectedBase).toBe(true);
    expect(result.loadBase).toBe(`0x${loadBase.toString(16)}`);
    expect(result.frames[0].symbol).toBe("Application::run()+0x0");
  });

  it("detects no load base without a _start/main gap", async () => {
    const bucket = createMockBucket({ "symbols/v0.9.9/pi.sym": symFileContent });
    const report = { app_version: "0.9.9", platform: "pi", backtrace: ["0xDEAD0001", "0xDEAD0002"] };
    const result = await resolveBacktrace(bucket, report);
    expect(result.autoDetectedBase).toBe(false);
    expect(result.loadBase).toBeUndefined();
  });

  it("returns symbolFileFound: false when sym file missing", async () => {
    const bucket = createMockBucket({}); // empty bucket

    const report = {
      app_version: "0.9.9",
      platform: "pi",
      backtrace: ["0x00020200"],
    };

    const result = await resolveBacktrace(bucket, report);
    expect(result.symbolFileFound).toBe(false);
    expect(result.frames).toEqual([]);
  });

  it("never throws even with bad bucket", async () => {
    const bucket = {
      get: async () => {
        throw new Error("R2 exploded");
      },
    } as unknown as R2Bucket;

    const report = {
      app_version: "0.9.9",
      platform: "pi",
      backtrace: ["0x1234"],
    };

    // Should not throw
    const result = await resolveBacktrace(bucket, report);
    expect(result.symbolFileFound).toBe(false);
  });

  it("labels shared library addresses instead of producing garbage symbols", async () => {
    const bucket = createMockBucket({
      "symbols/v0.9.9/pi.sym": symFileContent,
    });

    // Simulate a real crash: some frames in our binary, some in libc.
    // load_base = 0xaaaab000, libc address = 0x7fff80012345 (way outside binary).
    const loadBase = 0xaaaab000;
    const report = {
      app_version: "0.9.9",
      platform: "pi",
      load_base: `0x${loadBase.toString(16)}`,
      backtrace: [
        `0x${(loadBase + 0x20200).toString(16)}`, // Application::run (in binary)
        "0x7fff80012345", // libc address (shared library)
        `0x${(loadBase + 0x20000).toString(16)}`, // main (in binary)
        "0x7fff80098765", // another libc address
      ],
      // SP is past all code symbols, so it resolves to nothing.
      registers: { pc: `0x${(loadBase + 0x60000).toString(16)}`, sp: "0x7ffff000" },
    };

    const result = await resolveBacktrace(bucket, report);
    expect(result.symbolFileFound).toBe(true);
    expect(result.frames).toHaveLength(4);
    expect(result.frames[0].symbol).toBe("Application::run()+0x0");
    expect(result.frames[1].symbol).toBe("<shared library>");
    expect(result.frames[2].symbol).toBe("main+0x0");
    expect(result.frames[3].symbol).toBe("<shared library>");
    expect(result.resolvedRegisters!.pc).toBe("PrinterState::update()+0x0");
    expect(result.resolvedRegisters!.sp).toBeUndefined();
  });

});

// ---------- Absolute-linked (non-PIE) symbol tables ----------

describe("absolute-linked symbol tables", () => {
  it("shifts no backtrace, register or stack address of a non-PIE report", async () => {
    const bucket = createMockBucket({
      "symbols/v1.0.0/k1.sym": NONPIE_NM_OUTPUT,
    });

    const report = {
      app_version: "1.0.0",
      platform: "k1",
      load_base: "0x400000",
      text_start: "0x400000",
      text_end: "0x127ee68",
      backtrace: ["0xdbc168", "0xdbdce0", "0xcc97d8"],
      registers: { pc: "0xdbc168", ra: "0xdbdce0" },
      stack_base: "0x7f845ec0",
      stack_dump: ["0x00000001", "0xcc97d8"],
    };
    const wifi = "helix::ui::WizardWifiStep::update_wifi_ip(char const*)+0x368";

    const result = await resolveBacktrace(bucket, report);
    expect(result.symbolFileFound).toBe(true);
    expect(result.frames.map((f) => f.symbol)).toEqual([
      "lv_obj_get_child_count+0x90",
      "lv_obj_find_by_name+0xa0",
      wifi,
    ]);
    expect(result.resolvedRegisters?.pc).toBe("lv_obj_get_child_count+0x90");
    expect(result.resolvedRegisters?.ra).toBe("lv_obj_find_by_name+0xa0");
    expect(result.stackScan!.map((f) => f.symbol)).toEqual([wifi]);
  });
});

// ---------- scanStackForReturnAddresses ----------

describe("scanStackForReturnAddresses", () => {
  it("finds return addresses in stack dump within text range, below the load base", () => {
    const symText = [
      "00010000 T _start",
      "00020000 T main",
      "00030000 T some_function",
      "00040000 T another_function",
      "00050000 T _fini",
    ].join("\n");

    const symbols = parseSymbolTable(symText);
    const stackDump = [
      "0xb0a25678", // in main
      "0xb1c6b0a0", // NOT in binary
      "0xb0a35abc", // in some_function
      "0x00000000", // null
      "0xb0a45def", // in another_function
    ];

    const results = scanStackForReturnAddresses(symbols, stackDump, "0xb1c6b070", 0xb0a00000);

    expect(results.length).toBe(3);
    expect(results[0].symbol).toContain("main+0x5678");
    expect(results[0].offset).toBe(0);
    expect(results[1].symbol).toContain("some_function+");
    expect(results[1].offset).toBe(8);
    expect(results[2].symbol).toContain("another_function+");
  });
});
