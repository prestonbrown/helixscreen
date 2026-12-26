// SPDX-License-Identifier: GPL-3.0-or-later
//
// Removes personal data and credentials from the text of a public issue. The
// rules are public-scrub-rules.json, which the app compiles in as well
// (sanitize_public_text in src/diagnostics/text_sanitizer.cpp); both sides are
// held to __tests__/public-scrub-cases.json. Installed versions send their
// report by the rules they shipped with, or as written.
//
// A request has 10 ms of CPU, and compiling the patterns takes more of it than
// running them. So one pass over the whole text finds the lines that hold a
// trigger, a pattern sees only the lines that need it, and all of them are
// compiled when the isolate starts, which has a time limit of its own.

import { scrubText, scrubUrls } from "./bundle-scrub";
import spec from "./public-scrub-rules.json";

const MAX_LINE = 4096;

interface LineRule {
  /** Lowercase. A line that holds none of them is not tried. */
  triggers: string[];
  /** Takes the lines that hold one, joined, and returns as many. */
  apply: (lines: string) => string;
}

type RuleSpec = (typeof spec.rules)[number];

/** The rule as a function; its pattern is built at the first call. */
function replacer(rule: RuleSpec, flags: string): (text: string) => string {
  let pattern: RegExp | undefined;
  return (text) => {
    pattern ??= new RegExp(
      rule.pattern.replace(/\{\{(\w+)\}\}/g, (_, name) => spec.define[name as keyof typeof spec.define]),
      flags + rule.flags
    );
    return text.replace(pattern, rule.to);
  };
}

/** What the rules without a trigger look for, loosely: 36 characters unbroken, a dotted quad, colon-hex, a port. */
const SHAPE = /^[^ \n]{36}|\d\.\d{1,3}\.\d{1,3}\.\d|[\da-f](?:[:-][\da-f]{1,4}){4}[:-]|[\w-]:(?:80|\d{3,5})(?!\d|:\d)/gim;

const shapeRules = (first: boolean) =>
  spec.rules
    .filter((rule) => rule.triggers.length === 0 && (rule.scope === "first") === first)
    .map((rule) => replacer(rule, "gm"));

const FIRST = shapeRules(true);
const LAST = shapeRules(false);

const LINE_RULES: LineRule[] = [
  { triggers: spec.webhookHosts, apply: (lines) => lines.replace(/.+/g, "[REDACTED_WEBHOOK]") },
  // bundle-scrub.ts redacts a URL login too, under the shorter name.
  { triggers: ["://"], apply: (lines) => scrubUrls(lines).replaceAll("://[REDACTED]@", "://[REDACTED_CREDENTIALS]@") },
  {
    // What any other rule in scrubText() can match holds one of these.
    triggers: [
      "pass", "pwd", "psk", "secret", "token", "apikey", "api_key", "api-key", "auth", "pin_hash", "lancode",
      "serialn", "flashcloud", "polarcloud", "/webhook", "$", "user",
    ],
    apply: (lines) => scrubText(lines),
  },
  ...spec.rules
    .filter((rule) => rule.triggers.length > 0)
    .map((rule) => ({ triggers: rule.triggers, apply: replacer(rule, "gm") })),
];

const TRIGGERS = [...new Set(LINE_RULES.flatMap((rule) => rule.triggers))].sort((a, b) => b.length - a.length);

/** Trigger to the LINE_RULES it calls for, its own prefixes' included: the pattern reports only the longest. */
const RULES_OF = new Map(
  TRIGGERS.map((found) => [
    found,
    LINE_RULES.flatMap((rule, i) => (rule.triggers.some((trigger) => found.startsWith(trigger)) ? [i] : [])),
  ])
);

const ANY_TRIGGER = new RegExp(TRIGGERS.map((t) => t.replace(/[.*+?^${}()|[\]\\]/g, "\\$&")).join("|"), "g");

/** The lines of `text`, ascending, where `pattern` matches; `found` sees each match. */
function linesWith(text: string, pattern: RegExp, found: (match: string, line: number) => void): void {
  let line = 0;
  let end = text.indexOf("\n");
  pattern.lastIndex = 0;
  for (let hit = pattern.exec(text); hit; hit = pattern.exec(text)) {
    while (end >= 0 && end < hit.index) {
      line++;
      end = text.indexOf("\n", end + 1);
    }
    found(hit[0], line);
    // Another match can start inside this one.
    pattern.lastIndex = hit.index + 1;
  }
}

function scrubLines(text: string): string[] {
  const out = text.split("\n");
  if (out.some((line) => line.length > MAX_LINE)) {
    out.forEach((line, i) => line.length > MAX_LINE && (out[i] = "[REDACTED_LONG_VALUE]"));
    text = out.join("\n");
  }

  // One call per rule, not per line: V8 compiles a pattern a second time when it
  // is used again, and takes the fast kind at once for a long text.
  const run = (at: number[], apply: (lines: string) => string) => {
    if (at.length === 0) return;
    const clean = apply(at.map((i) => out[i]).join("\n")).split("\n");
    at.forEach((i, n) => (out[i] = clean[n]));
  };

  const shaped: number[] = [];
  linesWith(text, SHAPE, (_, line) => {
    if (shaped.at(-1) !== line) shaped.push(line);
  });
  const wanted: number[][] = LINE_RULES.map(() => []);
  // Lowercasing can change a line's length, never the number of lines.
  linesWith(text.toLowerCase(), ANY_TRIGGER, (match, line) => {
    for (const rule of RULES_OF.get(match)!) {
      if (wanted[rule].at(-1) !== line) wanted[rule].push(line);
    }
  });

  for (const apply of FIRST) run(shaped, apply);
  wanted.forEach((at, rule) => run(at, LINE_RULES[rule].apply));
  for (const apply of LAST) run(shaped, apply);
  return out;
}

/** Scrub text that anyone can read, line by line. */
export function scrubPublic(text: string): string {
  return scrubLines(text).join("\n");
}

/** A copy of `value` with every string in it scrubbed, all in one pass. */
export function scrubStrings<T>(value: T): T {
  const texts: string[] = [];
  const put: ((lines: string[]) => void)[] = [];
  const counts: number[] = [];
  const add = (text: string, count: number, store: (lines: string[]) => void) => {
    texts.push(text);
    counts.push(count);
    put.push(store);
  };
  const copy = (node: object): Record<string, unknown> => {
    const holder = (Array.isArray(node) ? [] : {}) as Record<string, unknown>;
    for (const key in node) {
      const child = (node as Record<string, unknown>)[key];
      holder[key] = child;
      if (typeof child === "string") {
        add(child, child.split("\n").length, (lines) => (holder[key] = lines.join("\n")));
      } else if (Array.isArray(child) && child.every((item) => typeof item === "string" && !item.includes("\n"))) {
        // A log is one text, not hundreds.
        if (child.length > 0) add(child.join("\n"), child.length, (lines) => (holder[key] = lines));
      } else if (child !== null && typeof child === "object") {
        holder[key] = copy(child);
      }
    }
    return holder;
  };
  const root = copy({ value });
  const clean = scrubLines(texts.join("\n"));
  let at = 0;
  put.forEach((store, i) => store(clean.slice(at, (at += counts[i]))));
  return root.value as T;
}

/** Starts every pattern once. V8 takes the fast kind of code for a text over 1000 characters. */
scrubPublic([...TRIGGERS, "?token=", "1.1.1.1"].map((trigger) => trigger.padEnd(1024)).join("\n"));
