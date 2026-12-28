// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: the Files tab. HelixScreen's own log and debug bundle, read from
// the printer; the printer redacts both before they leave it.
// Wire contract: docs/devel/WEB_SETUP.md, "Files tab".
(function () {
  "use strict";

  var kTokenKey = "helix_screen_token"; // shared with the other tabs and the screen-sharing page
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

  function showSend(send) {
    var st = send && send.state || "idle";
    var text = "";
    if (st === "sending") text = "Sending a bundle. This can take a minute or two.";
    if (st === "sent" || st === "failed") text = send.text;
    $("btnBundleSend").disabled = st === "sending";
    $("bundleSendState").textContent = text;
    $("bundleSendState").className = "dim" + (st === "failed" ? " bad" : "");
    return st === "sending";
  }

  function showBundle(j) {
    var st = j && j.state || "idle";
    var working = st === "working";
    var sending = showSend(j && j.send);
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
    if (working || sending) pollTimer = setTimeout(bundleStatus, kBundlePollMs);
  }

  function bundleStatus() {
    return request("api/bundle").then(function (r) {
      if (commonStatus(r)) return;
      if (!r.ok) return;
      return r.json().then(showBundle);
    }).catch(function () {});
  }

  function sendBundle() {
    clearMsgs();
    $("btnBundleSend").disabled = true;
    request("api/bundle/send", {}).then(function (r) {
      if (commonStatus(r)) { $("btnBundleSend").disabled = false; return; }
      if (r.status === 202) return bundleStatus();
      return r.json().catch(function () { return {}; }).then(function (j) {
        msg(j.text || "The printer answered " + r.status + ".", r.status === 429 ? "warn" : "err");
        return bundleStatus();
      });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      $("btnBundleSend").disabled = false;
    });
  }

  function makeBundle() {
    clearMsgs();
    $("btnBundleMake").disabled = true;
    request("api/bundle", {}).then(function (r) {
      if (commonStatus(r)) { $("btnBundleMake").disabled = false; return; }
      if (r.status === 409 || r.status === 202 || r.status === 200) return bundleStatus();
      if (r.status === 429) {
        return r.json().catch(function () { return {}; }).then(function (j) {
          msg("A bundle was made moments ago. Try again in " + (j.retry_after || 60) + " seconds.", "warn");
          $("btnBundleMake").disabled = false;
        });
      }
      msg("The printer answered " + r.status + ".", "err");
      $("btnBundleMake").disabled = false;
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      $("btnBundleMake").disabled = false;
    });
  }

  // --- plugins -------------------------------------------------------------------------
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
  }

  function errorReason(r) {
    return r.json().catch(function () { return {}; }).then(function (j) { return (j && j.reason) || ""; });
  }

  function postPlugin(path, body) {
    clearMsgs();
    return request(path, body).then(function (r) {
      if (commonStatus(r)) return null;
      if (r.ok) return r.json();
      return errorReason(r).then(function (reason) {
        if (reason === "consent_changed") msg("The plugin changed on the printer. Check what it asks for and try again.", "warn");
        else if (reason === "invalid_value") msg("The plugin did not accept that value.", "err");
        else if (reason === "not_loaded") msg("Enable the plugin before changing its settings.", "warn");
        else msg("The printer answered " + r.status + (reason ? " (" + reason + ")" : "") + ".", "err");
        return null;
      });
    }).catch(function () { msg("Could not reach the printer.", "err"); return null; });
  }

  function settingControl(p, s) {
    var input;
    if (s.type === "bool") {
      input = el("input");
      input.type = "checkbox";
      input.checked = s.value === true;
    } else if (s.type === "enum") {
      input = el("select");
      (s.options || []).forEach(function (o) {
        var opt = el("option", "", o);
        opt.value = o;
        input.appendChild(opt);
      });
      input.value = s.value;
    } else {
      input = el("input");
      input.type = s.type === "string" ? "text" : "number";
      if (s.type === "int") input.step = "1";
      if (s.type === "float") input.step = "any";
      if (s.min !== undefined) input.min = s.min;
      if (s.max !== undefined) input.max = s.max;
      if (s.type === "string") input.maxLength = 1024;
      input.value = s.value;
    }
    input.onchange = function () {
      var v = s.type === "bool" ? input.checked
            : s.type === "int" ? parseInt(input.value, 10)
            : s.type === "float" ? parseFloat(input.value)
            : input.value;
      var before = s.value;
      postPlugin("api/plugins/setting", { id: p.id, key: s.key, value: v }).then(function (j) {
        if (j) { s.value = j.value; msg(p.name + ": " + s.label + " saved (was " + JSON.stringify(before) + ").", "ok"); }
        loadPlugins();
      });
    };
    return input;
  }

  function showPluginLog(p, box, button) {
    button.disabled = true;
    request("api/plugins/log?lines=500&id=" + encodeURIComponent(p.id)).then(function (r) {
      if (commonStatus(r)) return;
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return; }
      return r.text().then(function (t) {
        box.hidden = false;
        box.textContent = t || "No output from this plugin since HelixScreen started.";
        box.scrollTop = box.scrollHeight;
      });
    }).catch(function () { msg("Could not reach the printer.", "err"); })
      .then(function () { button.disabled = false; });
  }

  function toggle(p) {
    if (p.action === "on") {
      return postPlugin("api/plugins/disable", { id: p.id }).then(loadPlugins);
    }
    var perms = [];
    if (p.action === "consent") {
      if (!window.confirm("Enable plugin?\n\n" + p.consent.message)) return;
      perms = p.consent.permissions;
    }
    return postPlugin("api/plugins/enable", { id: p.id, permissions: perms }).then(function (j) {
      if (j && j.status !== "loaded") msg(p.name + " is " + j.status + (j.reason ? ": " + j.reason : "") + ".", "warn");
      loadPlugins();
    });
  }

  function renderPlugins(j) {
    var list = $("pluginList");
    list.className = "";
    list.textContent = "";
    if (!j.available) { list.appendChild(el("div", "dim", "This HelixScreen has no plugin support.")); return; }
    if (!j.plugins.length) {
      list.appendChild(el("div", "dim", "No plugins are installed. Copy a plugin's folder into the printer's config/helixscreen/plugins/ folder with Mainsail or Fluidd."));
      return;
    }
    j.plugins.forEach(function (p) {
      var item = el("div", "plugin");
      var head = el("div", "row");
      var title = el("div", "ptitle");
      title.appendChild(el("span", "pname", p.name));
      if (p.version) title.appendChild(el("span", "dim", " " + p.version + (p.author ? " by " + p.author : "")));
      head.appendChild(title);
      head.appendChild(el("span", "pstatus st-" + p.status.replace(/ /g, "-"), p.status));
      head.appendChild(el("span", "spacer"));
      var out = el("button", "", "Output");
      var box = el("pre", "plog");
      box.hidden = true;
      out.onclick = function () { showPluginLog(p, box, out); };
      head.appendChild(out);
      if (p.action !== "none") {
        var b = el("button", p.action === "on" ? "" : "primary", p.action === "on" ? "Disable" : (p.action === "direct" ? "Re-enable" : "Enable"));
        b.onclick = function () { toggle(p); };
        head.appendChild(b);
      }
      item.appendChild(head);
      if (p.description) item.appendChild(el("div", "dim", p.description));
      if (p.reason) item.appendChild(el("div", "dim bad", p.reason));
      if (p.permissions && p.permissions.length) item.appendChild(el("div", "dim", "Permissions: " + p.permissions.join(", ")));
      (p.settings || []).forEach(function (s) {
        var row = el("label", "row psetting");
        row.appendChild(el("span", "plabel", s.label));
        row.appendChild(settingControl(p, s));
        if (s.min !== undefined) row.appendChild(el("span", "dim", s.min + " to " + s.max));
        item.appendChild(row);
      });
      item.appendChild(box);
      list.appendChild(item);
    });
  }

  function loadPlugins() {
    return request("api/plugins").then(function (r) {
      if (commonStatus(r)) return;
      if (!r.ok) return;
      return r.json().then(renderPlugins);
    }).catch(function () {});
  }

  // --- sound themes --------------------------------------------------------------------
  var soundMax = 64 * 1024;

  function soundReason(reason) {
    return {
      bad_name: "Use 1 to 32 lowercase letters, digits, - or _ for the name.",
      exists: "A theme with that name is already on the printer.",
      shipped_name: "That name belongs to a theme HelixScreen ships. Pick another.",
      invalid_theme: "The file is not a sound theme HelixScreen can play.",
      too_large: "The file is too large for a sound theme.",
      no_space: "The printer is out of storage space.",
      in_use: "This is the theme the printer plays now. Pick another in Settings first.",
      empty: "The file is empty."
    }[reason] || "";
  }

  function renderSounds(j) {
    soundMax = j.max_bytes || soundMax;
    var list = $("soundList");
    list.textContent = "";
    (j.themes || []).forEach(function (t) {
      var row = el("div", "row sound");
      row.appendChild(el("span", "sname", t.name));
      if (t.active) row.appendChild(el("span", "pstatus st-loaded", "playing"));
      row.appendChild(el("span", "dim", t.user ? "uploaded" : "built in"));
      row.appendChild(el("span", "spacer"));
      if (t.user) {
        var dl = el("button", "", "Download");
        dl.onclick = function () { download("api/sounds/file?name=" + encodeURIComponent(t.name), t.name + ".json", dl); };
        row.appendChild(dl);
        var del = el("button", "", "Delete");
        del.disabled = t.active;
        del.onclick = function () {
          if (!window.confirm("Delete the sound theme \"" + t.name + "\" from the printer? Download it first to keep a copy.")) return;
          postPlugin("api/sounds/delete", { name: t.name }).then(function (r) {
            if (r) msg("Deleted " + t.name + ".", "ok");
            loadSounds();
          });
        };
        row.appendChild(del);
      }
      list.appendChild(row);
    });
  }

  function loadSounds() {
    return request("api/sounds").then(function (r) {
      if (commonStatus(r)) return;
      if (!r.ok) return;
      return r.json().then(renderSounds);
    }).catch(function () {});
  }

  function uploadSound() {
    var file = $("soundFile").files[0];
    var name = $("soundName").value.trim();
    clearMsgs();
    if (!file) { msg("Choose a theme file first.", "warn"); return; }
    if (file.size > soundMax) { msg(soundReason("too_large"), "err"); return; }
    var btn = $("btnSoundUpload");
    btn.disabled = true;
    fetch("api/upload/sound?name=" + encodeURIComponent(name), {
      method: "POST",
      cache: "no-store",
      headers: authHeaders({ "Content-Type": "application/json", "X-Helix-Touch": "1" }),
      body: file
    }).then(function (r) {
      if (commonStatus(r)) return;
      if (r.status === 201) {
        msg("Uploaded " + name + ". Pick it under Settings > Sound.", "ok");
        $("soundFile").value = "";
        $("soundName").value = "";
        return loadSounds();
      }
      return errorReason(r).then(function (reason) {
        msg(soundReason(reason) || ("The printer answered " + r.status + "."), "err");
      });
    }).catch(function () {
      msg("The upload did not finish. Nothing was saved.", "err");
    }).then(function () { btn.disabled = false; });
  }

  $("soundFile").onchange = function () {
    var f = this.files[0];
    if (f && !$("soundName").value) {
      $("soundName").value = f.name.replace(/\.json$/i, "").toLowerCase().replace(/[^a-z0-9_-]/g, "-").slice(0, 32);
    }
  };
  $("btnSoundUpload").onclick = uploadSound;

  // --- custom icons --------------------------------------------------------------------
  var iconMax = 512 * 1024;
  var iconUrls = [];

  function iconReason(reason) {
    return {
      bad_name: "Use 1 to 32 lowercase letters, digits, - or _ for the name.",
      exists: "An icon with that name is already on the printer.",
      limit: "The printer already has as many icons as it offers. Delete one first.",
      too_large: "The file is too large for an icon (at most 512 KB).",
      too_many_pixels: "The picture is too big for an icon (at most 512 x 512 pixels).",
      not_image: "The file is not a PNG, JPG or BMP picture.",
      undecodable: "The printer could not read this picture.",
      blank: "The picture has nothing to draw: it is all transparent or all white.",
      no_space: "The printer is out of storage space.",
      in_use: "A tile on the printer shows this icon. Pick another icon for it first.",
      nothing_to_revert: "There is nothing to revert.",
      changed_on_device: "The icon changed on the printer since then, so there is nothing to revert.",
      duplicate: "Another file in the icons folder has the same name.",
      pending: "Not checked yet. Refresh the page to check it.",
      unreadable: "The printer could not read this file.",
      write_failed: "The printer could not save the icon.",
      missing: "The file is gone from the printer.",
      empty: "The file is empty."
    }[reason] || "";
  }

  function iconFailed(r) {
    return r.json().catch(function () { return {}; }).then(function (j) {
      var text = iconReason(j.reason) || ("The printer answered " + r.status + ".");
      if (j.used_by && j.used_by.length) text += " Shown on: " + j.used_by.join(", ") + ".";
      msg(text, "err");
    });
  }

  // One preview at a time: the printer serves two downloads at once and answers 503 past
  // that, so a busy answer waits its Retry-After and asks again, a few times at most.
  function iconPreview(name, img, tries) {
    tries = tries || 0;
    return request("api/icons/file?name=" + encodeURIComponent(name)).then(function (r) {
      if (r.status === 503 && tries < 3) {
        var wait = (parseInt(r.headers.get("Retry-After"), 10) || 1) * 1000;
        return new Promise(function (ok) { setTimeout(ok, wait); }).then(function () {
          return iconPreview(name, img, tries + 1);
        });
      }
      if (!r.ok) return;
      return r.blob().then(function (b) {
        var url = URL.createObjectURL(b);
        iconUrls.push(url);
        img.src = url;
      });
    }).catch(function () {});
  }

  function renderIcons(j) {
    iconMax = j.max_bytes || iconMax;
    iconUrls.forEach(function (u) { URL.revokeObjectURL(u); });
    iconUrls = [];
    var list = $("iconList");
    list.textContent = "";
    if (!(j.icons || []).length) list.appendChild(el("div", "dim", "No custom icons yet."));
    var previews = Promise.resolve();
    (j.icons || []).forEach(function (t) {
      var row = el("div", "row sound");
      var img = el("img", "iconthumb");
      img.alt = "";
      row.appendChild(img);
      row.appendChild(el("span", "sname", t.name));
      // A mono icon takes the tile's color; a color one keeps its own.
      if (t.style) row.appendChild(el("span", "dim", t.style === "color" ? "full color" : "one color"));
      if (t.status !== "ok") {
        row.appendChild(el("span", "pstatus st-invalid", t.status === "pending" ? "not checked" : "not used"));
        row.appendChild(el("span", "dim", iconReason(t.status) || t.status));
      } else if (t.used_by && t.used_by.length) {
        row.appendChild(el("span", "pstatus st-loaded", "in use"));
        row.appendChild(el("span", "dim", t.used_by.join(", ")));
      }
      row.appendChild(el("span", "spacer"));
      var dl = el("button", "", "Download");
      dl.onclick = function () { download("api/icons/file?name=" + encodeURIComponent(t.name), t.file, dl); };
      row.appendChild(dl);
      var del = el("button", "", "Delete");
      del.disabled = !!(t.used_by && t.used_by.length);
      del.onclick = function () {
        if (!window.confirm("Delete the icon \"" + t.name + "\" from the printer?")) return;
        clearMsgs();
        request("api/icons/delete", { name: t.name }).then(function (r) {
          if (commonStatus(r)) return;
          if (r.ok) { msg("Deleted " + t.name + ". Revert puts it back.", "ok"); return; }
          return iconFailed(r);
        }).catch(function () { msg("Could not reach the printer.", "err"); }).then(loadIcons);
      };
      row.appendChild(del);
      list.appendChild(row);
      if (t.status === "ok") previews = previews.then(function () { return iconPreview(t.name, img); });
    });
  }

  function loadIcons() {
    return request("api/icons").then(function (r) {
      if (commonStatus(r)) return;
      if (!r.ok) return;
      return r.json().then(renderIcons);
    }).catch(function () {});
  }

  function uploadIcon() {
    var file = $("iconFile").files[0];
    var name = $("iconName").value.trim();
    clearMsgs();
    if (!file) { msg("Choose a picture first.", "warn"); return; }
    if (file.size > iconMax) { msg(iconReason("too_large"), "err"); return; }
    var btn = $("btnIconUpload");
    btn.disabled = true;
    fetch("api/upload/icon?name=" + encodeURIComponent(name), {
      method: "POST",
      cache: "no-store",
      headers: authHeaders({ "Content-Type": "application/json", "X-Helix-Touch": "1" }),
      body: file
    }).then(function (r) {
      if (commonStatus(r)) return;
      if (r.status === 201) {
        msg("Uploaded " + name + ". Pick it from a tile's Configure on the printer.", "ok");
        $("iconFile").value = "";
        $("iconName").value = "";
        return loadIcons();
      }
      return iconFailed(r);
    }).catch(function () {
      msg("The upload did not finish. Nothing was saved.", "err");
    }).then(function () { btn.disabled = false; });
  }

  function revertIcons() {
    clearMsgs();
    request("api/icons/revert", {}).then(function (r) {
      if (commonStatus(r)) return;
      if (r.ok) { msg("Reverted the last icon change.", "ok"); return; }
      return iconFailed(r);
    }).catch(function () { msg("Could not reach the printer.", "err"); }).then(loadIcons);
  }

  $("iconFile").onchange = function () {
    var f = this.files[0];
    if (f && !$("iconName").value) {
      $("iconName").value = f.name.replace(/\.[^.]*$/, "").toLowerCase().replace(/[^a-z0-9_-]/g, "_").slice(0, 32);
    }
  };
  $("btnIconUpload").onclick = uploadIcon;
  $("btnIconRevert").onclick = revertIcons;

  // --- history (read-only) -------------------------------------------------------------
  function renderHistory(j) {
    var cal = $("calibrationList");
    cal.textContent = "";
    var steps = (j.calibration && j.calibration.steps) || [];
    if (!j.calibration || !j.calibration.loaded) {
      cal.appendChild(el("div", "dim", "The printer has not loaded its calibration history yet."));
    } else if (!steps.length) {
      cal.appendChild(el("div", "dim", "No guided calibration has been run on this printer yet."));
    }
    steps.forEach(function (s) {
      var row = el("div", "row hrow");
      row.appendChild(el("span", "hname", s.name));
      row.appendChild(el("span", "", s.summary || ""));
      row.appendChild(el("span", "spacer"));
      row.appendChild(el("span", "dim", s.date || ""));
      cal.appendChild(row);
    });

    var hw = j.hardware || {};
    var box = $("hardwareList");
    box.textContent = "";
    function issueRows(list, title, cls) {
      if (!list || !list.length) return;
      box.appendChild(el("div", "htitle " + cls, title));
      list.forEach(function (i) {
        var row = el("div", "row hrow");
        row.appendChild(el("span", "hname", i.name));
        row.appendChild(el("span", "dim", i.message));
        box.appendChild(row);
      });
    }
    issueRows(hw.critical, "Critical", "bad");
    issueRows(hw.missing, "Not found", "warn");
    issueRows(hw["new"], "New", "");
    if (hw.items && hw.items.length) {
      box.appendChild(el("div", "htitle", "All hardware"));
      hw.items.forEach(function (i) {
        var row = el("div", "row hrow");
        row.appendChild(el("span", "hname", i.name));
        row.appendChild(el("span", i.state === "in_use" ? "" : "dim", i.label));
        box.appendChild(row);
      });
    }
    if (!box.childNodes.length) box.appendChild(el("div", "dim", "The printer has not checked its hardware yet."));
  }

  function loadHistory() {
    return request("api/history").then(function (r) {
      if (commonStatus(r)) return;
      if (!r.ok) return;
      return r.json().then(renderHistory);
    }).catch(function () {});
  }

  // --- tab -----------------------------------------------------------------------------
  var loaded = false;
  function load() {
    loaded = true;
    clearMsgs();
    loadLog();
    bundleStatus();
    loadPlugins();
    loadSounds();
    loadIcons();
    loadHistory();
  }

  window.addEventListener("helix-setup-tab", function (e) {
    if (e.detail === "files") {
      load();
    } else if (pollTimer) {
      clearTimeout(pollTimer);
      pollTimer = null;
    }
  });
  $("btnLogRefresh").onclick = loadLog;
  $("logLines").onchange = loadLog;
  $("btnLogDownload").onclick = function () { download("api/log/download", "helixscreen.log", this); };
  $("btnBundleMake").onclick = makeBundle;
  $("btnBundleSend").onclick = sendBundle;
  $("btnBundleGet").onclick = function () { download("api/bundle/download", "helixscreen-bundle.json.gz", this); };

  // The pairing and PIN overlays belong to the layout tab's code; when they close on this
  // tab, reload.
  var authObserver = new MutationObserver(function () {
    if (!$("pair").hidden || !$("pin").hidden || $("tabFiles").hidden) return;
    load();
  });
  authObserver.observe($("pair"), { attributes: true, attributeFilter: ["hidden"] });
  authObserver.observe($("pin"), { attributes: true, attributeFilter: ["hidden"] });

})();
