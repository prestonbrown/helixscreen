// SPDX-License-Identifier: GPL-3.0-or-later
// Hashes of the telemetry device id, shared by the telemetry and crash workers.
// Imports nothing from the Worker runtime.

/** A device id is 64 lowercase hex characters. */
export function isDeviceId(id: string): boolean {
  return /^[0-9a-f]{64}$/.test(id);
}

export async function sha256Hex(text: string): Promise<string> {
  const digest = await crypto.subtle.digest("SHA-256", new TextEncoder().encode(text));
  return [...new Uint8Array(digest)].map((b) => b.toString(16).padStart(2, "0")).join("");
}

/**
 * The one-way tag stored beside a device's data (raw event file names, debug
 * bundle metadata): 16 hex characters, from which the id cannot be read back.
 */
export async function deviceTag(deviceId: string): Promise<string> {
  return (await sha256Hex(`device-tag:${deviceId}`)).slice(0, 16);
}
