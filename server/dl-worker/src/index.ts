// SPDX-License-Identifier: GPL-3.0-or-later
//
// Cloudflare Worker: helix-dl-worker
// Proxies the helixscreen-releases R2 bucket over plain HTTP at dl.helixscreen.org.
//
// Endpoints:
//   GET  /            - Health check
//   GET  /health      - Health check
//   GET  /install.sh  - Install script
//   GET  /{channel}/manifest.json                    - Release manifest
//   GET  /{channel}/manifest.json.minisig            - The manifest's minisign signature
//   GET  /{channel}/manifest.json.pqsig              - The manifest's post-quantum signatures
//   GET  /verify/{platform}/{sha256}/helix-verify    - install.sh's pinned signature checker
//   GET  /{channel}/helixscreen-*.tar.gz             - Release tarball (by channel)
//   GET  /releases/{version}/helixscreen-*.tar.gz    - Release tarball (by version)
//   GET  /releases/{version}/helixscreen-*.zip       - Release zip (by version)
//   GET  /releases/{version}/helixscreen-esp32-*.bin - An ESP32 board's over-the-air app or
//                                                      storage image (by version)
//   HEAD (same paths) - Metadata without body
//
// A GET with one plain byte range (Range: bytes=N- or bytes=N-M) gets that part, so a K-Touch
// on weak WiFi continues a file where it stopped. Any other Range header gets the whole file.

/** Valid release channels. */
const VALID_CHANNELS = new Set(["stable", "beta", "dev"]);

/** A release platform key, as in helixscreen-{platform}.zip. */
const PLATFORM_PATTERN = /^[a-z0-9][a-z0-9-]*$/;

/** A lowercase hex SHA-256. */
const SHA256_PATTERN = /^[0-9a-f]{64}$/;

/** Pattern for allowed tarball filenames. */
const TARBALL_PATTERN = /^helixscreen-[a-zA-Z0-9._-]+\.tar\.gz$/;

/**
 * Pattern for allowed zip filenames. Releases ship only zips, so an
 * HTTPS-incapable installer (BusyBox wget on the AD5M) has nothing else to
 * fetch here. The k1/ad5x zips are real objects in R2, so they need no alias.
 */
const ZIP_PATTERN = /^helixscreen-[a-zA-Z0-9._-]+\.zip$/;

/**
 * Pattern for an ESP32 board's over-the-air images (helixscreen-esp32-<board>-{app,main,storage}-
 * v<version>.bin: `app` for a two-slot layout, `main` for the single-slot one with a recovery app). The board has no TLS, so it fetches them here; the hashes in the signed
 * channel manifest (or, for storage, built into the app) are what it trusts, never the
 * transport.
 */
const ESP32_IMAGE_PATTERN = /^helixscreen-esp32-[a-z0-9-]+-(app|main|storage)-v[a-zA-Z0-9._+-]+\.bin$/;

/**
 * Retired board keys whose tarballs became the unified MIPS package. A
 * deployed binary keeps requesting helixscreen-{k1,ad5x}-v*.tar.gz until the
 * fleet turns over, so those URLs rewrite to the single mips object instead
 * of R2 carrying byte-identical copies under three keys. The version's 'v'
 * anchors the split: a longer key that starts with k1- or ad5x- names a
 * different artifact and must NOT be rewritten.
 */
function rewriteRetiredMipsAlias(filename: string): string {
  const match = /^helixscreen-(k1|ad5x)-(v[0-9][a-zA-Z0-9.+-]*\.tar\.gz)$/.exec(
    filename,
  );
  return match ? `helixscreen-mips-${match[2]}` : filename;
}

/** Worker environment bindings. */
interface Env {
  RELEASES_BUCKET: R2Bucket;
  DL_LIMITER: RateLimit;
}

export default {
  async fetch(request: Request, env: Env): Promise<Response> {
    // Only allow GET and HEAD
    if (request.method !== "GET" && request.method !== "HEAD") {
      return jsonResponse(405, { error: "Method not allowed" });
    }

    const url = new URL(request.url);
    const path = url.pathname;

    // Health check
    if (path === "/" || path === "/health") {
      return jsonResponse(200, {
        service: "helix-dl-worker",
        status: "ok",
        timestamp: new Date().toISOString(),
      });
    }

    // Rate limiting (per client IP)
    const clientIP = request.headers.get("CF-Connecting-IP") || "unknown";
    const { success } = await env.DL_LIMITER.limit({ key: clientIP });
    if (!success) {
      return jsonResponse(429, { error: "Rate limit exceeded — try again later" });
    }

    // Resolve the R2 key and cache policy from the request path
    const resolved = resolvePath(path);
    if (!resolved) {
      return jsonResponse(404, { error: "Not found" });
    }

    const { r2Key, contentType, cacheControl } = resolved;

    const headers = (object: R2Object) => ({
      "Content-Type": contentType,
      "Content-Length": object.size.toString(),
      "Cache-Control": cacheControl,
      "ETag": object.httpEtag,
      "Accept-Ranges": "bytes",
    });

    // HEAD: return metadata without body
    if (request.method === "HEAD") {
      const object = await env.RELEASES_BUCKET.head(r2Key);
      return object
        ? new Response(null, { status: 200, headers: headers(object) })
        : jsonResponse(404, { error: "Not found" });
    }

    const part = await rangeResponse(request, env, r2Key, headers);
    if (part) return part;

    // GET: return full response
    const object = await env.RELEASES_BUCKET.get(r2Key);
    if (!object) {
      return jsonResponse(404, { error: "Not found" });
    }
    return new Response(object.body, { status: 200, headers: headers(object) });
  },
} satisfies ExportedHandler<Env>;

/**
 * The 206 or 416 answer to a request for one plain byte range, or null when the whole file is
 * the right answer: no such header, a form this does not serve, or an If-Range that names
 * another version of the file.
 */
async function rangeResponse(
  request: Request,
  env: Env,
  r2Key: string,
  headers: (object: R2Object) => Record<string, string>,
): Promise<Response | null> {
  const match = /^bytes=(\d{1,15})-(\d{1,15})?$/.exec(request.headers.get("Range") ?? "");
  if (!match) return null;
  const current = await env.RELEASES_BUCKET.head(r2Key);
  if (!current) return null;
  const ifRange = request.headers.get("If-Range");
  if (ifRange !== null && ifRange !== current.httpEtag) return null;

  const first = Number(match[1]);
  const last = Math.min(match[2] ? Number(match[2]) : Infinity, current.size - 1);
  if (last < first) {
    if (first < current.size) return null; // bytes=5-2 is no range at all
    return new Response(null, {
      status: 416,
      headers: { "Content-Range": `bytes */${current.size}` },
    });
  }
  const length = last - first + 1;
  const object = await env.RELEASES_BUCKET.get(r2Key, { range: { offset: first, length } });
  // Replaced between the two reads: its parts must not be mixed.
  if (!object || object.httpEtag !== current.httpEtag) return null;
  return new Response(object.body, {
    status: 206,
    headers: {
      ...headers(object),
      "Content-Length": length.toString(),
      "Content-Range": `bytes ${first}-${last}/${object.size}`,
    },
  });
}

/** Result of resolving a URL path to an R2 key. */
interface ResolvedPath {
  r2Key: string;
  contentType: string;
  cacheControl: string;
}

/**
 * Resolve a URL path to an R2 key, content type, and cache policy.
 * Returns null if the path is not in the allowlist.
 */
function resolvePath(path: string): ResolvedPath | null {
  // Strip leading slash for R2 key
  const trimmed = path.replace(/^\//, "");

  // install.sh
  if (trimmed === "install.sh") {
    return {
      r2Key: "install.sh",
      contentType: "text/x-shellscript",
      cacheControl: "public, max-age=300",
    };
  }

  const parts = trimmed.split("/");

  // {channel}/{filename} — manifest or tarball by channel
  if (parts.length === 2) {
    const [channel, filename] = parts;

    if (!VALID_CHANNELS.has(channel)) {
      return null;
    }

    // {channel}/manifest.json
    if (filename === "manifest.json") {
      return {
        r2Key: trimmed,
        contentType: "application/json",
        cacheControl: "public, max-age=300",
      };
    }

    // {channel}/manifest.json.minisig and .pqsig: replaced with the manifest, so cached no
    // longer than it. install.sh fetches both over the same transport as the manifest and
    // refuses a manifest whose signatures are present and wrong.
    if (filename === "manifest.json.minisig" || filename === "manifest.json.pqsig") {
      return {
        r2Key: trimmed,
        contentType: "text/plain",
        cacheControl: "public, max-age=300",
      };
    }

    // {channel}/helixscreen-*.tar.gz
    if (TARBALL_PATTERN.test(filename)) {
      return {
        r2Key: `${channel}/${rewriteRetiredMipsAlias(filename)}`,
        contentType: "application/gzip",
        cacheControl: "public, max-age=86400, immutable",
      };
    }

    return null;
  }

  // releases/{version}/{filename} — release archive by version
  // The HTTPS CDN (releases.helixscreen.org) uses this path structure.
  // Mirror it here so BusyBox wget (K1, AD5M) can download via plain HTTP.
  if (parts.length === 3 && parts[0] === "releases") {
    const [, version, filename] = parts;

    // Validate version format (e.g., "v0.99.25")
    if (!/^v\d+\.\d+\.\d+/.test(version)) {
      return null;
    }

    if (TARBALL_PATTERN.test(filename)) {
      return {
        r2Key: `releases/${version}/${rewriteRetiredMipsAlias(filename)}`,
        contentType: "application/gzip",
        cacheControl: "public, max-age=86400, immutable",
      };
    }

    if (ZIP_PATTERN.test(filename)) {
      return {
        r2Key: trimmed,
        contentType: "application/zip",
        cacheControl: "public, max-age=86400, immutable",
      };
    }

    if (ESP32_IMAGE_PATTERN.test(filename)) {
      return {
        r2Key: trimmed,
        contentType: "application/octet-stream",
        cacheControl: "public, max-age=86400, immutable",
      };
    }

    return null;
  }

  // verify/{platform}/{sha256}/helix-verify: content-addressed, so immutable. install.sh pins
  // the hash and refuses to run a binary that does not match, so the mirror only has to
  // deliver the bytes.
  if (parts.length === 4 && parts[0] === "verify" && parts[3] === "helix-verify") {
    if (!PLATFORM_PATTERN.test(parts[1]) || !SHA256_PATTERN.test(parts[2])) {
      return null;
    }
    return {
      r2Key: trimmed,
      contentType: "application/octet-stream",
      cacheControl: "public, max-age=31536000, immutable",
    };
  }

  return null;
}

/**
 * Build a JSON response.
 */
function jsonResponse(status: number, data: Record<string, unknown>): Response {
  return new Response(JSON.stringify(data), {
    status,
    headers: {
      "Content-Type": "application/json",
    },
  });
}
