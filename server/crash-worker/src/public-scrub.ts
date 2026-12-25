// SPDX-License-Identifier: GPL-3.0-or-later
//
// Removes personal data and credentials from the text of a public issue. The app
// holds the same rules (sanitize_public_text in
// src/diagnostics/text_sanitizer.cpp), and both are held to
// __tests__/public-scrub-cases.json. This covers installed versions that send
// their report as written.
//
// Every repeat that can fail after it is bounded: a report chooses its own text.

import { scrubText } from "./bundle-scrub";

const MAX_LINE = 4096;

/** Registers, addresses and stack words: most of a report, and nothing to find. */
const HEX = /^(?:0x)?[0-9a-fA-F]*$/;

const RULES: [RegExp, string][] = [
  // scrubText() redacts a URL login too, under the shorter name.
  [/(:\/\/)\[REDACTED\](?=@)/g, "$1[REDACTED_CREDENTIALS]"],
  [/\b[\w.+-]{1,64}@[\w-]{1,63}(?:\.[\w-]{1,63}){0,8}\.[A-Za-z]{2,24}\b/g, "[REDACTED_EMAIL]"],
  [/\b(?:[0-9a-fA-F]{2}[:-]){5}[0-9a-fA-F]{2}\b/g, "[REDACTED_MAC]"],
  // Network names: `ssid=`, `SSID '...'`, `access point "..."`.
  [/((?:^|[^\w])(?:ssid|access point)\s{0,8}[=:]?\s{0,8}["'])[^"'[][^"']*(?=["'])/gi, "$1[REDACTED_SSID]"],
  [/((?:^|[^\w])ssid=)(?!["'[])[^\s,)\]]+/gi, "$1[REDACTED_SSID]"],
  // A login name, unless it is one an image ships with.
  [
    /(\/(?:home|Users)\/)(?!(?:pi|mks|biqu|klipper|printer|sovol|qidi|lava|linaro|creality)(?![\w.-]))[^/\s"':,;()[\]`]+/g,
    "$1[REDACTED_USER]",
  ],
  // Interface and BlueZ names that spell out a MAC address.
  [/\b(wlx|enx|dev_)(?:[0-9a-fA-F]{12}|(?:[0-9A-F]{2}_){5}[0-9A-F]{2})\b/g, "$1[REDACTED_MAC]"],
  // Host names: in a URL, under a LAN suffix, and the one syslog stamps on a line.
  [
    /((?:https?|wss?):\/\/(?:\[REDACTED_CREDENTIALS\]@|[^/\s@"'<>[]{0,256}@)?)(?!(?:localhost|(?:[\w-]{1,63}\.){0,8}(?:helixscreen\.org|github\.com|githubusercontent\.com))(?![\w.-]))(?=[\d.-]{0,64}[A-Za-z_])[\w-]+(?:\.[\w-]+)*/gi,
    "$1[REDACTED_HOST]",
  ],
  [
    /\b[A-Za-z0-9_][\w-]{0,62}(?:\.[\w-]{1,63}){0,8}\.(?:local|lan|home\.arpa|internal|ts\.net)(?![\w(-]|\.\w)/g,
    "[REDACTED_HOST]",
  ],
  [/^([A-Z][a-z]{2} [ \d]\d \d\d:\d\d:\d\d )[A-Za-z0-9_][\w.-]*(?= )/g, "$1[REDACTED_HOST]"],
  // Every IP address but loopback and netmasks, private ones included. Four
  // single digits, or a leading v, is a version number.
  [
    /(^|[^\w.])(?!(?:127|0|255)\.|\d\.\d\.\d\.\d(?!\.?\d))((?:(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d)\.){3}(?:25[0-5]|2[0-4]\d|1\d\d|[1-9]?\d))(?!\.?\d)/g,
    "$1[REDACTED_IP]",
  ],
  [
    /(^|[^\w.:])(?!::1?(?![\w:]))(?=[0-9A-Fa-f:]{0,45}\d)((?:[0-9A-Fa-f]{1,4}:){7}[0-9A-Fa-f]{1,4}|(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?::(?:[0-9A-Fa-f]{1,4}(?::[0-9A-Fa-f]{1,4}){0,6})?)(?![\w:])/g,
    "$1[REDACTED_IP]",
  ],
];

function scrubLine(line: string): string {
  if (HEX.test(line)) return line;
  if (line.length > MAX_LINE) return "[REDACTED_LONG_VALUE]";
  return RULES.reduce((text, [rule, to]) => text.replace(rule, to), scrubText(line));
}

/** Scrub text that anyone can read, line by line. */
export function scrubPublic(text: string): string {
  return text.split("\n").map(scrubLine).join("\n");
}

/** A copy of `value` with scrubPublic() applied to every string in it. */
export function scrubStrings<T>(value: T): T {
  if (typeof value === "string") return scrubPublic(value) as T;
  if (Array.isArray(value)) return value.map(scrubStrings) as T;
  if (value === null || typeof value !== "object") return value;
  return Object.fromEntries(Object.entries(value).map(([k, v]) => [k, scrubStrings(v)])) as T;
}
