// SPDX-License-Identifier: GPL-3.0-or-later
//
// Removes credentials from a debug bundle. HelixScreen redacts them itself
// before upload (is_sensitive_key and sanitize_value in
// src/diagnostics/debug_bundle_collector.cpp); this covers the installed
// versions whose rules lack these keys.

const REDACTED = "[REDACTED]";

/** FlashForge's Adventurer5M.json: web login, LAN pairing code, cloud accounts, serial number. */
const PLATFORM_FILE_KEYS = new Set([
  "userPass",
  "lanCode",
  "flashCloudAccount",
  "flashCloudRegCode",
  "polarCloudAccount",
  "polarCloudPINCode",
  "polarCloudSerialNo",
  "printerSerialNumber",
]);

// Horizontal whitespace: a value never continues on the next line, which is
// the next setting.
const WS = String.raw`[^\S\r\n]`;

const SECRET_NAME = String.raw`password|passwd|pwd|token|api[_-]?key|secret|userpass|lancode`;

// `?token=x` in a logged request URL: the value ends at the next `&` or space.
const QUERY = new RegExp(
  String.raw`([?&](?:[\w-]*[_-])?(${SECRET_NAME})=)(?!\[REDACTED)[^&\s#"']+`,
  "gi"
);

// `password = x`, `'api_key': 'x'`, `mqtt_password: x`. A quoted value ends at
// its unescaped closing quote; a bare one runs to the end of the line or the
// next `key:` / `key=`. A lone boolean is a setting about a credential, and a
// plural (`tokens: 12`) is a count. Same shape as the app's key_value_re.
const KEY_VALUE = new RegExp(
  String.raw`((?:\b|[_.-])(${SECRET_NAME})["']?${WS}*[:=]${WS}*)` +
    String.raw`(?!["']?\[REDACTED|[A-Za-z][\w-]*${WS}+\[REDACTED\])` +
    String.raw`(?!(?:true|false|yes|no|none|null|on|off)${WS}*(?:$|[,;&]))` +
    String.raw`(?:"(?:[^"\\\r\n]|\\.)*"|'(?:[^'\\\r\n]|\\.)*'|` +
    String.raw`[^\s"'].*?(?=${WS}*$|[,;&]${WS}*[\w.-]+["']?${WS}*[:=]|${WS}+[\w.-]+["']?${WS}*[:=]|&))`,
  "gim"
);

// A Philips Hue bridge's login is the option `user` of Moonraker's [power]: a
// long opaque key, where any other `user` is a name worth reading.
const HUE_USER = new RegExp(
  String.raw`(\b(user)["']?${WS}*[:=]${WS}*["']?)[A-Za-z0-9_-]{30,}`,
  "gi"
);

// Matches wherever the rules above or a platform-file key could, on JSON text
// (quotes and tabs inside a string are `\"` and `\t`), so a bundle with nothing
// to redact, or already redacted, is never taken apart. It may match where the
// rules do not; it must not miss where they do.
const JSON_WS = String.raw`(?:\s|\\t)*`;
const MAYBE_CREDENTIAL = new RegExp(
  String.raw`(?:${SECRET_NAME})(?:\\?["'])?${JSON_WS}[:=]` +
    String.raw`(?!${JSON_WS}(?:[\\"']*\[REDACTED|\\[nr]|""|(?:true|false|none|null)\b))` +
    String.raw`|\buser(?:\\?["'])?${JSON_WS}[:=]${JSON_WS}(?:\\?["'])?[A-Za-z0-9_-]{30}` +
    String.raw`|"(?:${[...PLATFORM_FILE_KEYS].join("|")})"\s*:\s*"(?!"|\[REDACTED)`,
  "i"
);

/** False when `json` certainly holds nothing scrubBundle() would redact. */
export function mayHoldCredentials(json: string): boolean {
  return MAYBE_CREDENTIAL.test(json);
}

export interface ScrubResult {
  /** The bundle's JSON; the input string itself when nothing was redacted. */
  text: string;
  /** `section:key` names of what was redacted, sorted and unique. Never a value. */
  redacted: string[];
}

/** Redact the credentials in log, config or free text. `found` gets each key's name. */
export function scrubText(value: string, found: (key: string) => void = () => {}): string {
  const replace = (_match: string, head: string, key: string) => {
    found(key.toLowerCase());
    return head + REDACTED;
  };
  return value.replace(QUERY, replace).replace(KEY_VALUE, replace).replace(HUE_USER, replace);
}

/** Index just past the string literal that opens at `start`. */
function stringEnd(json: string, start: number): number {
  let quote = start;
  for (;;) {
    quote = json.indexOf('"', quote + 1);
    if (quote < 0) throw new Error("unterminated string");
    let backslashes = 0;
    while (json[quote - 1 - backslashes] === "\\") backslashes++;
    if (backslashes % 2 === 0) return quote + 1;
  }
}

/**
 * Redact the credentials in a bundle. `json` must be valid JSON.
 *
 * Works on the JSON text and rewrites only the string literals that hold a
 * credential, so every other byte is kept: a parse and re-serialize would
 * round integers past 2^53.
 */
export function scrubBundle(json: string): ScrubResult {
  if (!mayHoldCredentials(json)) return { text: json, redacted: [] };
  const redacted = new Set<string>();
  const out: string[] = [];
  let copied = 0;
  let depth = 0;
  let section = ""; // top-level key
  let key = ""; // key of the value that follows, "" inside an array

  for (let i = 0; i < json.length; i++) {
    const c = json[i];
    if (c === "{" || c === "[") {
      depth++;
      key = "";
    } else if (c === "}" || c === "]") {
      depth--;
    } else if (c === ",") {
      key = "";
    } else if (c === '"') {
      const end = stringEnd(json, i);
      const raw = json.slice(i, end);
      let next = end;
      while (/\s/.test(json[next] ?? "")) next++;

      if (json[next] === ":") {
        key = raw.slice(1, -1);
        if (depth === 1) section = key;
      } else {
        let replacement: string | undefined;
        if (section === "platform_files" && PLATFORM_FILE_KEYS.has(key)) {
          if (raw !== '""' && !raw.startsWith('"[REDACTED')) {
            replacement = REDACTED;
            redacted.add(`${section}:${key}`);
          }
        } else if (mayHoldCredentials(raw)) {
          const value = JSON.parse(raw) as string;
          const clean = scrubText(value, (name) => redacted.add(`${section}:${name}`));
          if (clean !== value) replacement = clean;
        }
        if (replacement !== undefined) {
          out.push(json.slice(copied, i), JSON.stringify(replacement));
          copied = end;
        }
      }
      i = end - 1;
    }
  }

  if (redacted.size === 0) return { text: json, redacted: [] };
  out.push(json.slice(copied));
  return { text: out.join(""), redacted: [...redacted].sort() };
}
