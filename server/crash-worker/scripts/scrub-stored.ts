// SPDX-License-Identifier: GPL-3.0-or-later
// Replace stored debug bundles by copies without credentials, one at a time.
//
//   cd server/telemetry-worker     (its vite-node runs this file)
//   npx vite-node ../crash-worker/scripts/scrub-stored.ts CODES_FILE
//       Dry run: says what would be redacted and checks the copies; writes nothing.
//   npx vite-node ../crash-worker/scripts/scrub-stored.ts CODES_FILE --write --backup DIR
//       Saves each original as DIR/CODE.json.gz, then replaces it. DIR is created,
//       or must already be, mode 0700.
//       The backups hold the credentials: delete DIR once the result is accepted.
//   ... --pending [--write --backup DIR]
//       The bundles the worker marked scrub-pending, in place of a CODES_FILE.
//   ... CODES_FILE --restore DIR
//       Puts the saved originals back, marked scrub-pending.
//
// CODES_FILE has one share code per line, first word; the rest is ignored. Use
// absolute paths. The admin key comes from HELIX_TELEMETRY_ADMIN_KEY, else from
// .env.telemetry at the root of the checkout this file is in. Output is codes
// and key names, never a value.

import {
  closeSync,
  existsSync,
  fsyncSync,
  mkdirSync,
  openSync,
  readFileSync,
  renameSync,
  statSync,
  writeFileSync,
} from "node:fs";
import { dirname, join, relative, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { gunzipSync, gzipSync } from "node:zlib";
import { adminKeyFromEnvOrFile } from "../../telemetry-worker/scripts/adminKey";
import { scrubBundle } from "../src/bundle-scrub";

const BUNDLES_URL = "https://crash.helixscreen.org/v1/debug-bundle";
const REDACTED = "[REDACTED]";

export interface Store {
  adminKey: string;
  fetch: (url: string, init: RequestInit) => Promise<Response>;
}

interface StoredBundle {
  text: string;
  etag: string;
  uploaded: string;
}

// The checks below restate what may be redacted instead of importing the
// scrubber's rules, so a mistake in those rules fails here before a write.
const NAMES =
  "password|passwd|pwd|passphrase|psk|secret|tokens?|api[_-]?key|auth|authorization|pin_hash|" +
  "userpass|lancode|printerserialnumber|(?:flash|polar)cloud(?:account|regcode|pincode|serialno)";
const CREDENTIAL_KEY = new RegExp(`^(?:[\\w.-]*[_.-]|[\\w.-]*[a-z])?(?:${NAMES})$`, "i");
const NAMED = new RegExp(`(?:^|[^a-z0-9])(?:${NAMES})["']?\\s*[:=]\\s*$`, "i");
const NAMED_IN_QUERY = new RegExp(`[?&](?:[\\w-]*[_-])?(?:${NAMES})=$`, "i");
const AUTH_SCHEME = /(?:^|[^a-z0-9])auth(?:orization)?["']?\s*[:=]\s*[a-z]+\s+$/i;
const NEXT_ITEM = /^\s*(?:$|[,;&}\])])|^\s+["']?[\w.-]+["']?\s*[:=]/;

/** Whether cutting `value` out from between `head` and `tail` cut a credential and no more. */
function isCredentialCut(head: string, value: string, tail: string): boolean {
  if (/:\/\/$/.test(head)) {
    if (tail.startsWith("@")) return value.includes(":") && !/[\s/"]/.test(value);
    const web = /(?:^|[^a-z0-9+.-])(?:https?|wss?|unix|file):\/\/$/i.test(head);
    return !web && !/[\s"'<>]/.test(value) && /^(?:$|[\s"'<>])/.test(tail);
  }
  if (/\/webhooks?\/$/i.test(head)) return !/[\s?#"'<>]/.test(value) && /^(?:$|[\s?#"'<>])/.test(tail);
  if (/^\$[a-z0-9-]+\$[^\s"'<>]+$/i.test(value)) return /^(?:$|[\s"'<>])/.test(tail);
  if (NAMED_IN_QUERY.test(head)) return !/[&\s#"']/.test(value) && /^(?:$|[&\s#"'])/.test(tail);
  if (/\buser["']?\s*[:=]\s*["']?$/i.test(head)) return /^[\w-]{30,}$/.test(value) && !/^[\w-]/.test(tail);
  if (AUTH_SCHEME.test(head)) return tail === "";
  if (!NAMED.test(head)) return false;
  const quoted = /^(["'])(?:\\.|(?!\1)[^\\])*\1/.exec(value)?.[0];
  if (quoted && NEXT_ITEM.test(value.slice(quoted.length) + tail)) return quoted === value;
  return tail === "";
}

function lineOnlyLosesCredentials(before: string, after: string): boolean {
  const kept = after.split(REDACTED);
  const escaped = kept.map((part) => part.replace(/[.*+?^${}()|[\]\\]/g, "\\$&"));
  const removed = new RegExp(`^${escaped.join("(.+?)")}$`).exec(before)?.slice(1);
  if (!removed?.length) return false;
  let head = "";
  return removed.every((value, i) => {
    head += kept[i];
    const tail = kept.slice(i + 1).join(REDACTED);
    const ok = value === REDACTED || isCredentialCut(head, value, tail);
    head += REDACTED;
    return ok;
  });
}

function noteOnlyLosesCredentials(before: string, after: string): boolean {
  const kept = after.split(REDACTED);
  let at = kept[0].length;
  if (!before.startsWith(kept[0])) return false;
  for (let i = 1; i < kept.length; i++) {
    const word = /^\S+/.exec(before.slice(at))?.[0] ?? "";
    const digitsOnly = /(?:lancode|pin_hash)["']?\s*[:=]\s*$/i.test(kept[i - 1]);
    const credential = NAMED.test(kept[i - 1]) && /\d/.test(word) && (digitsOnly || /[a-z]/i.test(word));
    if (word !== REDACTED && !credential) return false;
    at += word.length;
    if (!before.startsWith(kept[i], at)) return false;
    at += kept[i].length;
  }
  return at === before.length;
}

/** Parse with each number kept as its own text, since a double cannot tell 2^64 from 2^64 - 1. */
function parseExact(json: string): unknown {
  return JSON.parse(
    json.replace(/"[^"\\]*(?:\\.[^"\\]*)*"|-?\d[\d.eE+-]*/g, (m) => (m[0] === '"' ? m : `"\\u0000${m}"`))
  );
}

function differs(before: unknown, after: unknown, key: string, path: string): string | null {
  if (before === after) return null;
  const at = `${path || "the bundle"} changed`;
  if (after === REDACTED && CREDENTIAL_KEY.test(key)) return null;
  if (typeof before === "string" && typeof after === "string") {
    if (before[0] === "\0" || after[0] === "\0") return at;
    if (path === "user_note") return noteOnlyLosesCredentials(before, after) ? null : at;
    const old = before.split(/\r?\n/);
    const now = after.split(/\r?\n/);
    const ok =
      old.length === now.length &&
      old.every((line, n) => line === now[n] || lineOnlyLosesCredentials(line, now[n]));
    return ok ? null : `${at} outside a credential value`;
  }
  if (typeof before !== "object" || typeof after !== "object" || !before || !after) return at;
  if (Array.isArray(before) !== Array.isArray(after)) return at;
  const keys = Object.keys(before);
  if (keys.join("\0") !== Object.keys(after).join("\0")) return at;
  for (const k of keys) {
    const found = differs(
      (before as Record<string, unknown>)[k],
      (after as Record<string, unknown>)[k],
      Array.isArray(before) ? "" : k,
      path ? `${path}.${k}` : k
    );
    if (found) return found;
  }
  return null;
}

/** What besides credential values differs between two bundles' JSON, or null. Never a value. */
export function unexpectedDifference(before: string, after: string): string | null {
  return differs(parseExact(before), parseExact(after), "", "");
}

/** Create DIR for backups, or refuse one that other users can enter. */
export function prepareBackupDir(dir: string): void {
  mkdirSync(dir, { recursive: true, mode: 0o700 });
  const stat = statSync(dir);
  if (!stat.isDirectory() || (stat.mode & 0o077) !== 0) {
    throw new Error(`the backups hold credentials: ${dir} must be a directory with mode 0700`);
  }
}

function syncPath(path: string): void {
  const fd = openSync(path, "r");
  fsyncSync(fd);
  closeSync(fd);
}

const readBackup = (path: string) =>
  new TextDecoder("utf-8", { fatal: true, ignoreBOM: true }).decode(gunzipSync(readFileSync(path)));

/**
 * Make sure DIR/CODE.json.gz is on disk and is the original of `clean`. One
 * already there is an earlier run's and is never overwritten: it is accepted if
 * it unpacks and scrubs to the same copy, and refused otherwise.
 */
export function ensureBackup(dir: string, code: string, original: string, clean: string): void {
  const path = join(dir, `${code}.json.gz`);
  if (existsSync(path)) {
    let scrubbed: string | undefined;
    try {
      scrubbed = scrubBundle(readBackup(path)).text;
    } catch {
      // Unreadable: refused below.
    }
    if (scrubbed !== clean) throw new Error("not replaced: the backup already there is damaged or of another bundle");
    return;
  }
  const temp = join(dir, `.${code}.${process.pid}.tmp`);
  const fd = openSync(temp, "wx", 0o600);
  try {
    writeFileSync(fd, gzipSync(original));
    fsyncSync(fd);
  } finally {
    closeSync(fd);
  }
  renameSync(temp, path);
  syncPath(dir);
  if (readBackup(path) !== original) throw new Error("not replaced: the backup does not read back");
}

async function request(store: Store, path: string, init: RequestInit = {}): Promise<Response> {
  const headers = { ...(init.headers as Record<string, string>), "X-Admin-Key": store.adminKey };
  const res = await store.fetch(`${BUNDLES_URL}${path}`, { ...init, headers });
  if (!res.ok) throw new Error(`${init.method ?? "GET"} answered ${res.status}`);
  return res;
}

async function getBundle(store: Store, code: string): Promise<StoredBundle> {
  const res = await request(store, `/${code}`);
  // The gzip layer named by Content-Encoding may be the edge's, over ours.
  let bytes = new Uint8Array(await res.arrayBuffer());
  while (bytes[0] === 0x1f && bytes[1] === 0x8b) bytes = new Uint8Array(gunzipSync(bytes));
  const etag = res.headers.get("X-Bundle-Etag");
  const uploaded = res.headers.get("X-Bundle-Uploaded");
  if (!etag || !uploaded) throw new Error("no X-Bundle headers: is the current worker deployed?");
  return { text: new TextDecoder("utf-8", { fatal: true, ignoreBOM: true }).decode(bytes), etag, uploaded };
}

/** Replace `stored` by `text`, then read it back and compare. */
async function putBundle(store: Store, code: string, stored: StoredBundle, text: string, pending = false) {
  await request(store, `/${code}`, {
    method: "PUT",
    headers: { "X-Bundle-Etag": stored.etag, ...(pending ? { "X-Bundle-Scrub": "pending" } : {}) },
    body: gzipSync(text),
  });
  const now = await getBundle(store, code);
  if (now.text !== text) throw new Error("STORED COPY DIFFERS from what was sent");
  if (now.uploaded !== stored.uploaded) throw new Error("UPLOAD DATE CHANGED");
}

/**
 * Scrub one stored bundle; returns the line to print. Without `backupDir`
 * nothing is written. `clearMark` also replaces a bundle with nothing to
 * redact, which takes off its pending mark.
 */
export async function scrubStored(
  store: Store,
  code: string,
  backupDir?: string,
  clearMark = false
): Promise<string> {
  const stored = await getBundle(store, code);
  JSON.parse(stored.text);
  const { text, redacted } = scrubBundle(stored.text);
  const names = `${redacted.join(", ") || "nothing to redact"} (${stored.text.length - text.length} fewer characters)`;
  const difference = unexpectedDifference(stored.text, text);
  if (difference) throw new Error(`not replaced: ${difference}`);
  if (redacted.length === 0 && !clearMark) return `${code} clean`;
  if (!backupDir) return `${code} would redact: ${names}`;

  ensureBackup(backupDir, code, stored.text, text);
  await putBundle(store, code, stored, text);
  return `${code} replaced, redacted: ${names}`;
}

/** Put a saved original back. It holds credentials again, so it is marked pending. */
export async function restoreStored(store: Store, code: string, backupDir: string): Promise<string> {
  const original = readBackup(join(backupDir, `${code}.json.gz`));
  JSON.parse(original);
  await putBundle(store, code, await getBundle(store, code), original, true);
  return `${code} restored, marked scrub-pending`;
}

export async function pendingCodes(store: Store): Promise<string[]> {
  const codes: string[] = [];
  let cursor: string | undefined;
  do {
    const query = new URLSearchParams({ limit: "100", ...(cursor ? { cursor } : {}) });
    const page = (await (await request(store, `?${query}`)).json()) as {
      bundles: Array<{ share_code: string; scrub?: string }>;
      cursor?: string;
    };
    codes.push(...page.bundles.filter((b) => b.scrub === "pending").map((b) => b.share_code));
    cursor = page.cursor;
  } while (cursor);
  return codes;
}

function usage(message: string): never {
  console.error(`${message}\nusage: scrub-stored.ts CODES_FILE|--pending [--dry-run | --write --backup DIR | --restore DIR]`);
  process.exit(2);
}

async function main(): Promise<void> {
  let codesFile: string | undefined;
  let pending = false;
  let write = false;
  let dryRun = false;
  let backup: string | undefined;
  let restore: string | undefined;
  const args = process.argv.slice(2);
  while (args.length > 0) {
    const arg = args.shift() as string;
    if (arg === "--pending") pending = true;
    else if (arg === "--write") write = true;
    else if (arg === "--dry-run") dryRun = true;
    else if (arg === "--backup") backup = args.shift() ?? usage("--backup needs a directory");
    else if (arg === "--restore") restore = args.shift() ?? usage("--restore needs a directory");
    else if (arg.startsWith("-") || codesFile) usage(`unexpected argument: ${arg}`);
    else codesFile = arg;
  }
  if (!codesFile === !pending) usage("give a CODES_FILE or --pending");
  if (write !== !!backup) usage("--write and --backup DIR go together");
  if ((write || pending || dryRun) && restore) usage("--restore takes only a CODES_FILE");
  if (write && dryRun) usage("--write and --dry-run contradict each other");
  if (backup) {
    backup = resolve(backup);
    const repo = resolve(dirname(fileURLToPath(import.meta.url)), "../../..");
    if (!relative(repo, backup).startsWith("..")) usage("the backups hold credentials: keep DIR out of the repo");
    prepareBackupDir(backup);
  }

  const adminKey = adminKeyFromEnvOrFile();
  if (!adminKey) usage("HELIX_TELEMETRY_ADMIN_KEY is not set in the environment or .env.telemetry");
  const store: Store = { adminKey, fetch: (url, init) => fetch(url, init) };

  const codes = codesFile
    ? readFileSync(codesFile, "utf8").split("\n").map((line) => line.trim().split(/\s+/)[0]).filter(Boolean)
    : await pendingCodes(store);
  const malformed = codes.filter((code) => !/^[A-HJ-NP-Z2-9]{8}$/.test(code));
  if (malformed.length > 0) usage(`not a share code: ${malformed[0]}`);

  let failed = 0;
  for (const code of new Set(codes)) {
    try {
      console.log(
        restore ? await restoreStored(store, code, restore) : await scrubStored(store, code, backup, pending)
      );
    } catch (err) {
      failed++;
      // A JSON.parse message quotes the text it failed on.
      const reason = err instanceof SyntaxError ? "not valid JSON" : (err as Error).message;
      console.log(`${code} FAILED: ${reason}`);
      // A write that did not read back right stops the pass.
      if (/^[A-Z ]{8}/.test(reason)) break;
    }
  }
  console.log(`${new Set(codes).size} bundles, ${failed} failed${write || restore ? "" : " (dry run, nothing written)"}`);
  if (failed > 0) process.exit(1);
}

// vitest imports this file for its functions; it must not run main().
if (!process.env.VITEST) {
  main().catch((err) => {
    console.error(err instanceof Error ? err.message : err);
    process.exit(1);
  });
}
