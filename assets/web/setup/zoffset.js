// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: Z offset by material, a card on the Settings tab.
//
// GET api/zoffset says whether the printer can store an offset per material, and either
// the rows (labels, notes, values, the keypad's bounds) or the setup step the screen shows
// in their place. A save writes the printer, one at a time, so Apply waits for the device's
// queue: POST answers 202 and this page polls GET until nothing is pending. Every string
// from the device is set as text, never as markup.
(function () {
  "use strict";

  function $(id) { return document.getElementById(id); }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
  }
  var request = window.helixSetupRequest;
  var kPollMs = 1000;
  var kPollLimit = 120; // two minutes: a config file save reads and uploads it twice

  var data = null;   // last GET response
  var offsets = {};  // material -> mm not yet sent
  var toggles = {};  // key -> bool not yet sent

  function dirty() { return Object.keys(offsets).length > 0 || Object.keys(toggles).length > 0; }

  function addMsg(text, kind) {
    if (text) $("zmsgs").appendChild(el("div", "msg " + (kind || ""), text));
  }

  function msg(lines, kind) {
    var box = $("zmsgs");
    box.textContent = "";
    (Array.isArray(lines) ? lines : [lines]).forEach(function (t) {
      if (t) box.appendChild(el("div", "msg " + (kind || ""), t));
    });
  }

  function render() {
    var body = $("zbody");
    body.textContent = "";
    window.helixSettingsChanged();
    if (!data) return;
    $("ztitle").textContent = data.title;
    if (data.intro) body.appendChild(el("div", "srow desc", data.intro));

    // The setup steps the screen still shows, in its words. The install and the update
    // restart Klipper after a confirmation, so they are done on the screen.
    (data.setup || []).forEach(function (s) {
      var row = el("div", "srow zstep");
      row.appendChild(el("div", "", s.text));
      if (s.code) row.appendChild(el("code", "", s.code));
      body.appendChild(row);
    });
    if (data.status !== "ready") {
      body.appendChild(el("div", "srow dim",
        "Set this up on the printer's screen: Settings > Printing > " + data.title + "."));
      return;
    }

    (data.toggles || []).forEach(function (t) {
      if (!t.shown) return;
      var row = el("div", "srow");
      var txt = el("div", "txt");
      txt.appendChild(el("div", "lbl", t.label));
      if (t.description) txt.appendChild(el("div", "desc", t.description));
      var ctl = el("div", "ctl");
      var wrap = el("label", "sw");
      var cb = document.createElement("input");
      cb.type = "checkbox";
      cb.setAttribute("aria-label", t.label);
      cb.checked = t.key in toggles ? toggles[t.key] : t.value;
      cb.onchange = function () {
        if (cb.checked === t.value) delete toggles[t.key]; else toggles[t.key] = cb.checked;
        row.classList.toggle("changed", t.key in toggles);
        window.helixSettingsChanged();
      };
      if (t.key in toggles) row.classList.add("changed");
      wrap.appendChild(cb);
      wrap.appendChild(document.createElement("span"));
      ctl.appendChild(wrap);
      row.appendChild(txt);
      row.appendChild(ctl);
      body.appendChild(row);
    });

    var step = Math.pow(10, -data.decimals);
    (data.materials || []).forEach(function (m) {
      var row = el("div", "srow");
      var txt = el("div", "txt");
      txt.appendChild(el("div", "lbl", m.label));
      if (m.note) txt.appendChild(el("div", "desc", m.note));
      if (m.out_of_range) {
        // Applied as stored, but past what may be set now: shown, so it is entered again.
        row.classList.add("bad");
        txt.appendChild(el("div", "desc", "Stored " + m.offset_mm + " mm is outside " + data.min_mm + " to " + data.max_mm + " mm. The printer still applies it; enter a value inside the range."));
      }
      var ctl = el("div", "ctl");
      var nb = document.createElement("input");
      nb.type = "number";
      nb.min = data.min_mm; nb.max = data.max_mm; nb.step = step;
      nb.placeholder = "Not set";
      nb.setAttribute("aria-label", m.label);
      var shown = m.material in offsets ? offsets[m.material] : m.offset_mm;
      nb.value = shown === null || shown === undefined ? "" : shown;
      nb.onchange = function () {
        var n = +nb.value;
        if (nb.value === "" || !isFinite(n)) {
          // The screen sets an offset but never clears one.
          delete offsets[m.material];
          nb.value = m.offset_mm === null ? "" : m.offset_mm;
        } else if (n < data.min_mm || n > data.max_mm) {
          // Refused, never clamped: a typo of -15 for -0.15 must not become -5.
          row.classList.add("bad");
          msg(m.label + ": " + nb.value + " mm is outside " + data.min_mm + " to " + data.max_mm + " mm. Not changed.", "err");
          nb.value = m.material in offsets ? offsets[m.material] : (m.offset_mm === null ? "" : m.offset_mm);
          return;
        } else {
          n = +n.toFixed(data.decimals);
          nb.value = n;
          row.classList.remove("bad");
          if (n === m.offset_mm) delete offsets[m.material]; else offsets[m.material] = n;
        }
        row.classList.toggle("changed", m.material in offsets);
        window.helixSettingsChanged();
      };
      if (m.material in offsets) row.classList.add("changed");
      ctl.appendChild(nb);
      ctl.appendChild(el("span", "unit", "mm"));
      row.appendChild(txt);
      row.appendChild(ctl);
      body.appendChild(row);
    });
  }

  function load() {
    return request("api/zoffset").then(function (r) {
      if (r.status === 401) return window.helixAuthRefused(r);
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (j) {
      if (!j) return null;
      data = j;
      render();
      return j;
    }).catch(function () {
      msg("Could not load Z offset by material from the printer.", "err");
      return null;
    });
  }

  // Polls until the device's queue has answered every save; true when all succeeded.
  function waitForSaves() {
    var tries = 0;
    return new Promise(function (resolve) {
      function poll() {
        load().then(function (j) {
          if (j && j.pending > 0 && ++tries < kPollLimit) { setTimeout(poll, kPollMs); return; }
          if (!j || j.pending > 0) {
            msg("The printer has not finished saving yet. Reload the page to see where it is.", "warn");
            resolve(false);
            return;
          }
          var failed = (j.results || []).filter(function (x) { return !x.ok; });
          msg((j.results || []).map(function (x) { return x.message; }), failed.length ? "err" : "ok");
          resolve(failed.length === 0);
        });
      }
      setTimeout(poll, kPollMs);
    });
  }

  function send(path, body, what) {
    return request(path, body).then(function (r) {
      if (r.status === 401) { window.helixAuthRefused(r); return false; }
      return r.json().catch(function () { return {}; }).then(function (j) {
        if (r.status === 409) {
          var why = j && j.reason;
          msg(why === "busy" ? "The printer is still saving the last change. Try again in a moment."
            : why === "printer_changed" ? "Another printer is active now, so nothing was reverted."
            : "Z offset by material is not set up on this printer.", "err");
          return false;
        }
        if (r.status === 404) return load().then(function () { return false; });
        if (r.status === 400) { msg("The printer did not accept " + what + (j && j.error ? ": " + j.error : "") + ". Nothing was changed.", "err"); return false; }
        if (!r.ok && r.status !== 202) { msg("The printer answered " + r.status + ".", "err"); return false; }
        offsets = {};
        toggles = {};
        var skipped = (j && j.skipped) || [];
        var note = skipped.length ? "Not reverted, since an entry cannot be removed from here: " + skipped.join(", ") + "." : "";
        if (r.status === 202) {
          msg("Saving on the printer...", "warn");
          return waitForSaves().then(function (ok) {
            addMsg(note, "warn");
            return ok;
          });
        }
        if (note) msg(note, "warn");
        return load().then(function () { return true; });
      });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  function apply() {
    var body = {};
    if (Object.keys(offsets).length) body.offsets = offsets;
    Object.keys(toggles).forEach(function (k) { body[k] = toggles[k]; });
    return send("api/zoffset", body, "these offsets");
  }

  window.helixSettingsRegister({
    name: "Z offsets",
    dirty: dirty,
    canRevert: function () { return !!(data && data.can_revert); },
    apply: apply,
    revert: function () { return send("api/zoffset/revert", {}, "the revert"); },
    discard: function () { offsets = {}; toggles = {}; msg(""); render(); }
  });

  var authObserver = new MutationObserver(function () {
    if (!$("pair").hidden || !$("pin").hidden || $("tabSettings").hidden) return;
    if (!dirty()) load();
  });
  authObserver.observe($("pair"), { attributes: true, attributeFilter: ["hidden"] });
  authObserver.observe($("pin"), { attributes: true, attributeFilter: ["hidden"] });

  // A clean card is refreshed whenever the Settings tab is shown; tabs.js may show it
  // before this script runs, so a visible tab loads now too.
  window.addEventListener("helix-setup-tab", function (e) {
    if (e.detail === "settings" && !dirty()) load();
  });
  if (!$("tabSettings").hidden) load();
})();
