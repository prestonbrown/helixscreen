// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: the Files tab. HelixScreen's own log and debug bundle, read from
// the printer; the printer redacts both before they leave it.
// Wire contract: docs/devel/plans/2026-12-01-web-setup-phase4-design.md.
(function () {
  "use strict";

  var kTokenKey = "helix_screen_token"; // shared with the other tabs and the screen-sharing page
  var kTabKey = "helix_setup_tab";
  var kBundlePollMs = 1500;

  function $(id) { return document.getElementById(id); }
  function loadToken() { try { return localStorage.getItem(kTokenKey) || ""; } catch (e) { return ""; } }
  function authHeaders(h) {
    h = h || {};
    var t = loadToken();
    if (t) h["X-Helix-Pair"] = t;
    return h;
  }
  function request(path, body) {
    if (body === undefined) return fetch(path, { cache: "no-store", headers: authHeaders() });
    return fetch(path, {
      method: "POST",
      cache: "no-store",
      headers: authHeaders({ "Content-Type": "application/json", "X-Helix-Touch": "1" }),
      body: JSON.stringify(body)
    });
  }

  function msg(text, kind) {
    var d = document.createElement("div");
    d.className = "msg " + (kind || "");
    d.textContent = text;
    $("fmsgs").textContent = "";
    $("fmsgs").appendChild(d);
  }
  function clearMsgs() { $("fmsgs").textContent = ""; }

  // Statuses every route shares. Returns true when the status was handled.
  function commonStatus(r) {
    if (r.status === 401) { window.helixAuthRefused(r); return true; }
    if (r.status === 403) { msg("The printer refused this request. Reload the page and pair again.", "err"); return true; }
    if (r.status === 503) { msg("The printer is busy. Try again in a moment.", "err"); return true; }
    return false;
  }

  function sizeText(n) {
    if (n < 1024) return n + " B";
    if (n < 1024 * 1024) return (n / 1024).toFixed(1) + " KB";
    return (n / 1024 / 1024).toFixed(1) + " MB";
  }

  // The name the printer gives the file, from Content-Disposition.
  function fileName(r, fallback) {
    var cd = r.headers.get("Content-Disposition") || "";
    var m = /filename="([^"]+)"/.exec(cd);
    return m ? m[1] : fallback;
  }

  // A link cannot carry the pair token, so the file is fetched and saved from memory.
  // A transfer the printer cut short rejects here, so a partial file is never saved.
  function download(path, fallback, button) {
    button.disabled = true;
    clearMsgs();
    return request(path).then(function (r) {
      if (commonStatus(r)) return;
      if (r.status === 404) { msg("There is nothing to download yet.", "warn"); return; }
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return; }
      var name = fileName(r, fallback);
      return r.blob().then(function (b) {
        var url = URL.createObjectURL(b);
        var a = document.createElement("a");
        a.href = url;
        a.download = name;
        document.body.appendChild(a);
        a.click();
        a.remove();
        setTimeout(function () { URL.revokeObjectURL(url); }, 10000);
      });
    }).catch(function () {
      msg("The download did not finish. Try again.", "err");
    }).then(function () { button.disabled = false; });
  }

  // --- log -----------------------------------------------------------------------------
  function loadLog() {
    var btn = $("btnLogRefresh");
    btn.disabled = true;
    return request("api/log?lines=" + encodeURIComponent($("logLines").value)).then(function (r) {
      if (commonStatus(r)) return;
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return; }
      return r.text().then(function (t) {
        var pre = $("logText");
        pre.textContent = t || "The log is empty.";
        pre.scrollTop = pre.scrollHeight;
      });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
    }).then(function () { btn.disabled = false; });
  }

  // --- debug bundle --------------------------------------------------------------------
  var pollTimer = null;

  function showBundle(j) {
    var st = j && j.state || "idle";
    var working = st === "working";
    $("btnBundleMake").disabled = working;
    $("btnBundleGet").hidden = st !== "ready";
    var text = "";
    if (working) text = "Making the bundle. This takes up to a minute.";
    if (st === "ready") {
      var when = j.created ? new Date(j.created * 1000).toLocaleString() : "";
      text = "Ready: " + sizeText(j.size || 0) + (when ? ", made " + when : "") + ".";
    }
    if (st === "failed") text = "The bundle could not be made: " + (j.error || "unknown error") + ".";
    $("bundleState").textContent = text;
    $("bundleState").className = "dim" + (st === "failed" ? " bad" : "");
    if (pollTimer) { clearTimeout(pollTimer); pollTimer = null; }
    if (working) pollTimer = setTimeout(bundleStatus, kBundlePollMs);
  }

  function bundleStatus() {
    return request("api/bundle").then(function (r) {
      if (commonStatus(r)) return;
      if (!r.ok) return;
      return r.json().then(showBundle);
    }).catch(function () {});
  }

  function makeBundle() {
    clearMsgs();
    $("btnBundleMake").disabled = true;
    request("api/bundle", {}).then(function (r) {
      if (commonStatus(r)) { $("btnBundleMake").disabled = false; return; }
      if (r.status === 409 || r.status === 202) return bundleStatus();
      msg("The printer answered " + r.status + ".", "err");
      $("btnBundleMake").disabled = false;
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      $("btnBundleMake").disabled = false;
    });
  }

  // --- tab -----------------------------------------------------------------------------
  var loaded = false;
  function load() {
    loaded = true;
    clearMsgs();
    loadLog();
    bundleStatus();
  }

  function showFiles() {
    ["tabLayout", "tabSettings", "layoutTools", "settingsTools"].forEach(function (id) { $(id).hidden = true; });
    $("tabFiles").hidden = false;
    document.querySelectorAll("#tabs .tab").forEach(function (b) {
      var on = b.id === "tabBtnFiles";
      b.classList.toggle("active", on);
      b.setAttribute("aria-selected", String(on));
    });
    try { localStorage.setItem(kTabKey, "files"); } catch (e) {}
    load();
  }
  window.helixShowFiles = showFiles;

  // Another tab's button hides this one.
  document.querySelectorAll("#tabs .tab").forEach(function (b) {
    if (b.id === "tabBtnFiles") return;
    b.addEventListener("click", function () {
      $("tabFiles").hidden = true;
      $("tabBtnFiles").classList.remove("active");
      $("tabBtnFiles").setAttribute("aria-selected", "false");
      if (pollTimer) { clearTimeout(pollTimer); pollTimer = null; }
    });
  });
  $("tabBtnFiles").onclick = showFiles;
  $("btnLogRefresh").onclick = loadLog;
  $("logLines").onchange = loadLog;
  $("btnLogDownload").onclick = function () { download("api/log/download", "helixscreen.log", this); };
  $("btnBundleMake").onclick = makeBundle;
  $("btnBundleGet").onclick = function () { download("api/bundle/download", "helixscreen-bundle.json.gz", this); };

  // The pairing and PIN overlays belong to the layout tab's code; when they close on this
  // tab, reload.
  var authObserver = new MutationObserver(function () {
    if (!$("pair").hidden || !$("pin").hidden || $("tabFiles").hidden) return;
    load();
  });
  authObserver.observe($("pair"), { attributes: true, attributeFilter: ["hidden"] });
  authObserver.observe($("pin"), { attributes: true, attributeFilter: ["hidden"] });

  var saved = "";
  try { saved = localStorage.getItem(kTabKey) || ""; } catch (e) {}
  if (saved === "files") showFiles();
})();
