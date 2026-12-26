// SPDX-License-Identifier: GPL-3.0-or-later
//
// Removes credentials from a debug bundle. HelixScreen redacts them itself
// before upload (is_sensitive_key in src/diagnostics/debug_bundle_collector.cpp and sanitize_value
// in src/diagnostics/text_sanitizer.cpp); this covers the installed
// versions whose rules lack some, and values those rules cut short.

const REDACTED = "[REDACTED]";

// Horizontal whitespace: a value never continues on the next line, which is
// the next setting.
const WS = String.raw`[^\S\r\n]`;

// Every repeat that can fail after it is bounded: an upload chooses its own
// text, and an unbounded one makes a line of spaces or colons quadratic.
const NAME =
  "password|passwd|pwd|passphrase|psk|secret|tokens?|api[_-]?key|authorization|auth|pin_hash|" +
  "userpass|lancode|printerserialnumber|(?:flash|polar)cloud(?:account|regcode|pincode|serialno)";

/** Every NAME holds one of these. */
const CREDENTIAL_WORD = /pass|pwd|psk|secret|token|api[_-]?key|auth|pin_hash|lancode|serial|cloud/;

// What a structured key must end in for its value to go, whatever its type.
// A key with a space is a Klipper object (`gcode_macro SET_TOKEN`).
const SECRET_KEY =
  /^[\w.-]*(?:password|passwd|pwd|passphrase|psk|secret|tokens?|api[_-]?key|pin_hash|userpass|lancode|printerserialnumber|(?:flash|polar)cloud(?:account|regcode|pincode|serialno))$/i;
// `authorization` is also a Moonraker config section, so only a string goes.
const AUTH_KEY = /^(?:[\w.-]*[_.-])?(?:auth|authorization)$/i;

const SWITCH = "(?:true|false|yes|no|none|null|on|off)";

/** `://user:pass@`: the login runs to the last @ before the path. */
const URL_LOGIN = /(:\/\/)([^\s/"<>]{1,512})(?=@)/g;

// Apprise and similar carry their token after "://". Web, socket and file URLs
// keep a host or path worth reading. The scheme is read back from the match.
const SERVICE_URL = /(:\/\/)[^\s"'<>]+/g;
// `a` is the LVGL drive our picture paths use: `A://.cache/helix_thumbs/x.bin`.
// Other single letters are services (Apprise's `x://` holds four Twitter keys).
const PLAIN_SCHEME = /^(?:a|https?|wss?|unix|file)$/i;

/** A webhook's id is its secret: `/webhook/<id>`. */
const WEBHOOK = /(\/(webhook)s?\/)(?!\[REDACTED)[^\s?#"'<>]+/gi;

/** `$6$salt$hash` and `pbkdf2-sha512$100000$salt$key`. */
const PASSWORD_HASH = /\$[a-z0-9-]{1,32}\$[^\s"'<>]{4,}/gi;

/** `Authorization: Bearer x`: the scheme stays, everything after it goes. */
const SCHEME = "(?:bearer|basic|digest|token|apikey|oauth|negotiate)";
const AUTH_SCHEME = new RegExp(
  String.raw`((?:\b|[_.-])(authorization|auth)["']?${WS}{0,64}[:=]${WS}{0,64}${SCHEME}${WS}{1,64})` +
    String.raw`(?!\[REDACTED)\S[^\r\n]*`,
  "gi"
);

/** `?token=x` in a logged request URL: ends at the next `&`, quote or space. */
const QUERY = new RegExp(
  String.raw`([?&](?:[\w-]{0,64}[_-])?(${NAME})=)(?!\[REDACTED)[^&\s#"']+`,
  "gi"
);

// `password = x`, `'api_key': 'x'`. A quoted value ends at its closing quote
// when a separator, another key or the line's end follows. Any other value runs
// to the end of the line: a password may hold `&`, spaces or `word:`, so nothing
// in the line proves it is over. Left alone: a value already redacted, a lone
// switch word (`enable_api_key = True`) and a short count (`tokens: 12`, `token = 3`).
const AFTER_NAME = String.raw`["']?${WS}{0,8}[:=]${WS}{0,8}`;
const KEY_VALUE = new RegExp(
  String.raw`((?:\b|[_.-])(${NAME})["']?${WS}{0,64}[:=]${WS}*)` +
    String.raw`(?!["']?\[REDACTED)` +
    String.raw`(?!${SWITCH}(?:${WS}|[}\])]){0,64}(?:$|[,;](?:\s|$)))` +
    String.raw`(?!(?:(?<=token${AFTER_NAME})\d|(?<=tokens${AFTER_NAME})\d{1,6})(?:$|[\s,;}\])]))` +
    String.raw`(?!(?<=auth(?:orization)?${AFTER_NAME})${SCHEME}${WS}{1,64}\[REDACTED\])` +
    String.raw`(?:(?:"(?:[^"\\\r\n]|\\[^\r\n])*"|'(?:[^'\\\r\n]|\\[^\r\n])*')` +
    String.raw`(?=${WS}{0,64}(?:$|[,;&}\])])|${WS}{1,64}["']?[\w.-]{1,64}["']?${WS}{0,64}[:=])` +
    String.raw`|\S[^\r\n]*)`,
  "gim"
);

// A Philips Hue bridge's login is the option `user` of Moonraker's [power]: a
// long opaque key, where any other `user` is a name worth reading.
const HUE_USER = new RegExp(
  String.raw`(\b(user)["']?${WS}{0,64}[:=]${WS}{0,64}["']?)[A-Za-z0-9_-]{30,}`,
  "gi"
);

// The user's own words: only `password: x` where x is one word mixing letters
// and digits, so "the wifi password: does not work" is left as written.
const NOTE_ASSIGNMENT = new RegExp(
  String.raw`((?:\b|[_.-])(${NAME})["']?${WS}{0,8}[:=]${WS}{0,8})(?=\S{0,64}[A-Za-z])(?=\S{0,64}\d)[^\s[]\S{5,}`,
  "gi"
);

/** These two are often digits only, and neither is a word of prose. */
const NOTE_DIGITS = new RegExp(
  String.raw`((?:\b|[_.-])(lancode|pin_hash)["']?${WS}{0,8}[:=]${WS}{0,8})["']?\d{4,}\S*`,
  "gi"
);

// Every string a rule can match holds one of these. Context-free on purpose: it
// is tested on a string's raw JSON form, where a newline is the two characters
// `\n`, so anything that looks at neighbors (`\b`, `\s`) would misread it.
const WORTH_DECODING = new RegExp(String.raw`${NAME}|user|webhook|:\\?/|\$|\\u`, "i");

type Found = (key: string) => void;

export interface ScrubResult {
  /** The bundle's JSON; the input string itself when nothing was redacted. */
  text: string;
  /** `section:key` names of what was redacted, sorted and unique. Never a value. */
  redacted: string[];
}

type Redact = (match: string, head: string, key: string) => string;
const redactTo = (found: Found): Redact => (_match, head, key) => {
  found(key.toLowerCase());
  return head + REDACTED;
};

/** The credentials a URL carries outside its query: a login, a service's token, a webhook's id. */
export function scrubUrls(text: string, found: Found = () => {}): string {
  text = text.replace(URL_LOGIN, (match, head: string, login: string) => {
    if (!login.includes(":")) return match;
    found("url login");
    return head + REDACTED;
  });
  return text.replace(SERVICE_URL, (match, head: string, at: number, all: string) => {
    const scheme = /[A-Za-z][A-Za-z0-9+.-]*$/.exec(all.slice(Math.max(0, at - 32), at))?.[0];
    if (!scheme || PLAIN_SCHEME.test(scheme) || /^:\/\/\[REDACTED\](?!@)/.test(match)) return match;
    found("service url");
    return head + REDACTED;
  });
}

/** Redact the credentials in log or config text. */
export function scrubText(text: string, found: Found = () => {}): string {
  const keepHead = redactTo(found);
  if (text.includes("$")) {
    text = text.replace(PASSWORD_HASH, () => (found("password hash"), REDACTED));
  }
  if (text.includes("://")) text = scrubUrls(text, found);
  // A pattern costs more to compile than to run, so each waits for a text that
  // holds what it looks for.
  const lower = text.toLowerCase();
  if (lower.includes("/webhook")) text = text.replace(WEBHOOK, keepHead);
  if (CREDENTIAL_WORD.test(lower)) {
    if (/[?&]/.test(text)) text = text.replace(QUERY, keepHead);
    if (lower.includes("auth")) text = text.replace(AUTH_SCHEME, keepHead);
    text = text.replace(KEY_VALUE, keepHead);
  }
  return lower.includes("user") ? text.replace(HUE_USER, keepHead) : text;
}

/** Redact an unmistakable credential in the note a user typed. */
export function scrubNote(note: string, found: Found = () => {}): string {
  const keepHead = redactTo(found);
  return note.replace(NOTE_ASSIGNMENT, keepHead).replace(NOTE_DIGITS, keepHead);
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

/** Index just past the value that opens at `start`. */
function valueEnd(json: string, start: number): number {
  if (json[start] === '"') return stringEnd(json, start);
  let depth = 0;
  for (let i = start; i < json.length; i++) {
    const c = json[i];
    if (c === '"') i = stringEnd(json, i) - 1;
    else if (c === "{" || c === "[") depth++;
    else if (c === "}" || c === "]") {
      if (depth === 0) return i;
      if (--depth === 0) return i + 1;
    } else if (depth === 0 && (c === "," || c <= " ")) return i;
  }
  return json.length;
}

/** Whether the value `raw` of the structured key `key` is a credential. */
function isCredential(key: string, raw: string): boolean {
  if (AUTH_KEY.test(key)) {
    if (raw[0] !== '"') return false;
  } else if (!SECRET_KEY.test(key)) {
    return false;
  }
  if (/^(?:true|false|null|""|\{\s*\}|\[\s*\])$/.test(raw)) return false;
  if (/^"(?:\[REDACTED|(?:true|false|yes|no|none|null|on|off)"$)/i.test(raw)) return false;
  return !(/token$/i.test(key) && /^\d$/.test(raw)) && !(/tokens$/i.test(key) && /^\d{1,6}$/.test(raw));
}

/**
 * Redact the credentials in a bundle. `json` must be valid JSON.
 *
 * Works on the JSON text and rewrites only the values that hold a credential,
 * so every other byte is kept: a parse and re-serialize would round integers
 * past 2^53.
 */
export function scrubBundle(json: string): ScrubResult {
  const redacted = new Set<string>();
  const out: string[] = [];
  let copied = 0;
  let depth = 0;
  let section = ""; // top-level key
  const found: Found = (name) => redacted.add(`${section}:${name}`);
  const splice = (start: number, end: number, value: string) => {
    out.push(json.slice(copied, start), JSON.stringify(value));
    copied = end;
  };

  for (let i = 0; i < json.length; i++) {
    const c = json[i];
    if (c === "{" || c === "[") {
      depth++;
    } else if (c === "}" || c === "]") {
      depth--;
    } else if (c === '"') {
      const end = stringEnd(json, i);
      let next = end;
      while (json[next] <= " ") next++;

      if (json[next] === ":") {
        const key = json.slice(i + 1, end - 1);
        if (depth === 1) section = key;
        let start = next + 1;
        while (json[start] <= " ") start++;
        i = start - 1;
        if (SECRET_KEY.test(key) || AUTH_KEY.test(key)) {
          const stop = valueEnd(json, start);
          if (isCredential(key, json.slice(start, stop))) {
            found(key);
            splice(start, stop, REDACTED);
            i = stop - 1;
          }
        }
        continue;
      }

      const raw = json.slice(i, end);
      if (WORTH_DECODING.test(raw)) {
        const value = JSON.parse(raw) as string;
        const clean =
          depth === 1 && section === "user_note" ? scrubNote(value, found) : scrubText(value, found);
        if (clean !== value) splice(i, end, clean);
      }
      i = end - 1;
    }
  }

  if (out.length === 0) return { text: json, redacted: [] };
  out.push(json.slice(copied));
  return { text: out.join(""), redacted: [...redacted].sort() };
}
