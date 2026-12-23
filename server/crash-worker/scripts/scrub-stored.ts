// SPDX-License-Identifier: GPL-3.0-or-later
// Replace stored debug bundles by copies without credentials, one at a time.
//
//   cd server/telemetry-worker     (its vite-node runs this file)
//   npx vite-node ../crash-worker/scripts/scrub-stored.ts CODES_FILE
//       Dry run: says what would be redacted and checks the copies; writes nothing.
//   npx vite-node ../crash-worker/scripts/scrub-stored.ts CODES_FILE --write --backup DIR
//       Saves each original as DIR/CODE.json.gz (mode 0600), then replaces it.
//       The backups hold the credentials: delete DIR once the result is accepted.
//   ... --pending [--write --backup DIR]
//       The bundles the worker marked scrub-pending, in place of a CODES_FILE.
//   ... CODES_FILE --restore DIR
//       Puts the saved originals back.
//
// CODES_FILE has one share code per line, first word; the rest is ignored. Use
// absolute paths. The admin key comes from HELIX_TELEMETRY_ADMIN_KEY, else from
// .env.telemetry at the root of the checkout this file is in. Output is codes
// and key names, never a value.

import { existsSync, mkdirSync, readFileSync, writeFileSync } from "node:fs";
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
const PLATFORM_KEY =
  /^"(?:userPass|lanCode|flashCloudAccount|flashCloudRegCode|polarCloudAccount|polarCloudPINCode|polarCloudSerialNo|printerSerialNumber)"$/;
const CREDENTIAL_HEAD =
  /(?:^|[^a-z])(?:password|passwd|pwd|token|api[_-]?key|secret|userpass|lancode)["']?\s*[:=]\s*$/i;
const USER_HEAD = /\buser["']?\s*[:=]\s*["']?$/i;
const STRING_LITERAL = /"[^"\\]*(?:\\.[^"\\]*)*"/g;

function lineOnlyLosesCredentials(before: string, after: string): boolean {
  const kept = after.split(REDACTED);
  const escaped = kept.map((part) => part.replace(/[.*+?^${}()|[\]\\]/g, "\\$&"));
  const removed = new RegExp(`^${escaped.join("(.+?)")}$`).exec(before);
  if (!removed || kept.length < 2) return false;
  return removed.slice(1).every((value, i) => {
    if (value === REDACTED || CREDENTIAL_HEAD.test(kept[i])) return true;
    return USER_HEAD.test(kept[i]) && /^[\w-]{30,}$/.test(value);
  });
}

/** What besides credential values differs between two bundles' JSON, or null. */
export function unexpectedDifference(before: string, after: string): string | null {
  JSON.parse(after);
  if (before.replace(STRING_LITERAL, '""') !== after.replace(STRING_LITERAL, '""')) {
    return "structure or a number changed";
  }
  const old = before.match(STRING_LITERAL) ?? [];
  const now = after.match(STRING_LITERAL) ?? [];
  for (let i = 0; i < old.length; i++) {
    if (old[i] === now[i]) continue;
    if (now[i] === `"${REDACTED}"` && PLATFORM_KEY.test(old[i - 1] ?? "")) continue;
    const oldLines = (JSON.parse(old[i]) as string).split("\n");
    const nowLines = (JSON.parse(now[i]) as string).split("\n");
    const ok =
      oldLines.length === nowLines.length &&
      oldLines.every((line, n) => line === nowLines[n] || lineOnlyLosesCredentials(line, nowLines[n]));
    if (!ok) return `string ${i} changed outside a credential value`;
  }
  return null;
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
async function putBundle(store: Store, code: string, stored: StoredBundle, text: string) {
  await request(store, `/${code}`, {
    method: "PUT",
    headers: { "X-Bundle-Etag": stored.etag },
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
  const names = redacted.join(", ") || "nothing to redact";
  const difference = unexpectedDifference(stored.text, text);
  if (difference) throw new Error(`not replaced: ${difference}`);
  if (redacted.length === 0 && !clearMark) return `${code} clean`;
  if (!backupDir) return `${code} would redact: ${names}`;

  const backup = join(backupDir, `${code}.json.gz`);
  // An existing backup is an earlier run's, closer to the original than this copy.
  if (!existsSync(backup)) writeFileSync(backup, gzipSync(stored.text), { mode: 0o600, flag: "wx" });
  await putBundle(store, code, stored, text);
  return `${code} replaced, redacted: ${names}`;
}

export async function restoreStored(store: Store, code: string, backupDir: string): Promise<string> {
  const original = gunzipSync(readFileSync(join(backupDir, `${code}.json.gz`))).toString("utf8");
  await putBundle(store, code, await getBundle(store, code), original);
  return `${code} restored`;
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
    mkdirSync(backup, { recursive: true, mode: 0o700 });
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
