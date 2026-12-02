// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: the Settings tab.
//
// The page holds no list of settings, ranges or labels: GET api/settings describes every row.
// Edits stay in this page until Apply; Apply sends only the changed keys. Every string that
// comes from the device is set as text, never as markup.
(function () {
  "use strict";

  var kTokenKey = "helix_screen_token"; // shared with the layout tab and the screen-sharing page
  var kTabKey = "helix_setup_tab";

  function $(id) { return document.getElementById(id); }

  // --- requests ------------------------------------------------------------------------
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
      headers: authHeaders({ "Content-Type": "application/json", "X-Helix-Touch": "1" }),
      body: JSON.stringify(body)
    });
  }

  // The material table (materials.js) sends through the same request.
  window.helixSetupRequest = request;

  // --- state ---------------------------------------------------------------------------
  var data = null;        // last GET response
  var rows = {};          // key -> { def, el, setValue(v) }
  var server = {};        // key -> value the device has
  var edits = {};         // key -> value not yet sent
  var busy = false;
  var loaded = false;

  function dirty() { return Object.keys(edits).length > 0; }

  // --- messages ------------------------------------------------------------------------
  function msg(text, kind) {
    var d = document.createElement("div");
    d.className = "msg " + (kind || "");
    d.textContent = text;
    $("smsgs").appendChild(d);
    return d;
  }
  function clearMsgs() { $("smsgs").textContent = ""; }

  // --- value helpers -------------------------------------------------------------------
  function current(key) { return Object.prototype.hasOwnProperty.call(edits, key) ? edits[key] : server[key]; }

  function snapRange(def, v) {
    var step = def.step > 0 ? def.step : 1;
    var min = typeof def.min === "number" ? def.min : 0;
    var max = typeof def.max === "number" ? def.max : v;
    v = Math.round((v - min) / step) * step + min;
    return Math.max(min, Math.min(max, v));
  }

  function setEdit(key, v) {
    if (v === server[key]) delete edits[key]; else edits[key] = v;
    var r = rows[key];
    if (r) {
      r.el.classList.toggle("changed", Object.prototype.hasOwnProperty.call(edits, key));
      r.el.classList.remove("bad");
      r.setValue(v);
    }
    renderTools();
  }

  // --- row builders --------------------------------------------------------------------
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
  }

  function buildToggle(def, ctl, labelFor) {
    var wrap = el("label", "sw");
    var cb = document.createElement("input");
    cb.type = "checkbox";
    cb.setAttribute("aria-labelledby", labelFor);
    wrap.appendChild(cb);
    wrap.appendChild(document.createElement("span"));
    cb.onchange = function () { setEdit(def.key, cb.checked); };
    ctl.appendChild(wrap);
    return function (v) { cb.checked = v === true; };
  }

  function buildRange(def, ctl, labelFor) {
    var step = def.step > 0 ? def.step : 1;
    var sl = document.createElement("input");
    sl.type = "range";
    sl.min = def.min; sl.max = def.max; sl.step = step;
    sl.setAttribute("aria-labelledby", labelFor);
    var nb = document.createElement("input");
    nb.type = "number";
    nb.min = def.min; nb.max = def.max; nb.step = step;
    nb.setAttribute("aria-labelledby", labelFor);
    var unit = el("span", "unit", def.unit || "");
    // Dragging reports each step as it moves; the number box commits on change or Enter.
    sl.oninput = function () { setEdit(def.key, snapRange(def, +sl.value)); };
    nb.onchange = function () {
      var n = Math.round(+nb.value);
      if (nb.value === "" || !isFinite(n)) { nb.value = current(def.key); return; }
      setEdit(def.key, snapRange(def, n));
    };
    ctl.appendChild(sl); ctl.appendChild(nb); ctl.appendChild(unit);
    return function (v) {
      sl.value = v;
      if (document.activeElement !== nb) nb.value = v;
      else if (+nb.value !== v) nb.value = v;
    };
  }

  function buildChoice(def, ctl, labelFor) {
    var sel = document.createElement("select");
    sel.setAttribute("aria-labelledby", labelFor);
    var opts = def.options || [];
    opts.forEach(function (o, i) {
      var op = document.createElement("option");
      op.value = String(i);
      op.textContent = o.label;
      sel.appendChild(op);
    });
    sel.onchange = function () {
      var o = opts[+sel.value];
      if (o) setEdit(def.key, o.value);
    };
    ctl.appendChild(sel);
    return function (v) {
      var idx = -1;
      opts.forEach(function (o, i) { if (o.value === v) idx = i; });
      if (idx < 0) {
        // The device holds a value its own list does not offer: show it, and keep it unselectable.
        var extra = sel.querySelector("option[data-extra]");
        if (!extra) {
          extra = document.createElement("option");
          extra.dataset.extra = "1";
          extra.disabled = true;
          sel.appendChild(extra);
        }
        extra.value = "x";
        extra.textContent = String(v);
        sel.value = "x";
      } else {
        sel.value = String(idx);
      }
    };
  }

  // A value the screen edits with a keypad: any number in [min, max], kept to the step's
  // decimals as the keypad keeps it.
  function buildNumber(def, ctl, labelFor) {
    var step = def.step > 0 ? def.step : 1;
    var decimals = Math.max(0, Math.round(-Math.log10(step)));
    var nb = document.createElement("input");
    nb.type = "number";
    nb.min = def.min; nb.max = def.max; nb.step = step;
    nb.setAttribute("aria-labelledby", labelFor);
    var unit = el("span", "unit", def.unit || "");
    nb.onchange = function () {
      var n = +nb.value;
      if (nb.value === "" || !isFinite(n)) { nb.value = current(def.key); return; }
      // Refused, never clamped: a value past the keypad's bounds is a typo, not its bound.
      if (n < def.min || n > def.max) {
        if (rows[def.key]) rows[def.key].el.classList.add("bad");
        msg((def.label || def.key) + ": " + nb.value + " is outside " + def.min + " to " + def.max + ". Not changed.", "err");
        nb.value = current(def.key);
        return;
      }
      setEdit(def.key, +n.toFixed(decimals));
    };
    ctl.appendChild(nb); ctl.appendChild(unit);
    return function (v) {
      if (document.activeElement !== nb || +nb.value !== v) nb.value = v;
    };
  }

  var kBuilders = { toggle: buildToggle, range: buildRange, choice: buildChoice, number: buildNumber };

  function buildRow(def, idx) {
    var row = el("div", "srow");
    var txt = el("div", "txt");
    var labelId = "slbl" + idx;
    var lbl = el("div", "lbl", def.label || def.key);
    lbl.id = labelId;
    txt.appendChild(lbl);
    if (def.description) txt.appendChild(el("div", "desc", def.description));
    var ctl = el("div", "ctl");
    row.appendChild(txt);
    row.appendChild(ctl);
    var build = kBuilders[def.kind];
    if (!build) {
      ctl.appendChild(el("span", "dim", "Not editable here"));
      return { def: def, el: row, setValue: function () {} };
    }
    var setValue = build(def, ctl, labelId);
    setValue(server[def.key]);
    return { def: def, el: row, setValue: setValue };
  }

  // --- rendering -----------------------------------------------------------------------
  function render() {
    var body = $("sbody");
    body.textContent = "";
    rows = {};
    var n = 0;
    var cards = el("div", "cards");
    body.appendChild(cards);
    (data.groups || []).forEach(function (g) {
      var first = true;
      (g.sections || []).forEach(function (s) {
        var wrap = el("div", "cwrap");
        if (first) wrap.appendChild(el("h2", "grp", g.name || g.id));
        first = false;
        var card = el("div", "card");
        card.appendChild(el("h3", "", s.name));
        (s.settings || []).forEach(function (def) {
          var r = buildRow(def, n++);
          rows[def.key] = r;
          if (Object.prototype.hasOwnProperty.call(edits, def.key)) {
            r.el.classList.add("changed");
            r.setValue(edits[def.key]);
          }
          card.appendChild(r.el);
        });
        wrap.appendChild(card);
        cards.appendChild(wrap);
      });
    });
    if (!n) body.appendChild(el("div", "dim", "This screen has no settings to show."));
    renderTools();
  }

  // Other editors on this tab (the material table, the theme) share the header's Apply,
  // Discard and Revert, so one set of buttons acts on everything the tab has pending. Each
  // registers { name, dirty(), canRevert(), apply(), discard(), revert(), blocked() }: apply
  // and revert return a promise of true when that part succeeded, and blocked() a reason it
  // cannot apply now (or "").
  var parts = [];
  window.helixSettingsRegister = function (part) { parts.push(part); renderTools(); };
  window.helixSettingsChanged = function () { renderTools(); };
  function anyDirty() { return dirty() || parts.some(function (p) { return p.dirty(); }); }
  function anyRevert() {
    return (data && data.can_revert) || parts.some(function (p) { return p.canRevert(); });
  }

  function renderTools() {
    var d = anyDirty();
    $("btnSApply").disabled = busy || !d;
    $("btnSDiscard").disabled = busy || !d;
    $("btnSRevert").disabled = busy || !anyRevert();
    $("tabDot").hidden = !d;
  }

  // --- loading -------------------------------------------------------------------------
  function adopt(j) {
    data = j;
    server = {};
    (j.groups || []).forEach(function (g) {
      (g.sections || []).forEach(function (s) {
        (s.settings || []).forEach(function (def) { server[def.key] = def.value; });
      });
    });
    // An edit that now equals the device's value is not an edit.
    Object.keys(edits).forEach(function (k) {
      if (!(k in server) || edits[k] === server[k]) delete edits[k];
    });
  }

  function load() {
    return request("api/settings").then(function (r) {
      if (r.status === 401) return window.helixAuthRefused(r);
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (j) {
      if (!j) return;
      adopt(j);
      loaded = true;
      render();
    }).catch(function () {
      clearMsgs();
      msg("Could not load the settings from the printer. Check that Screen Sharing is on, then reload.", "err");
    });
  }

  // Only the revert flag: unsent edits stay as they are.
  function refreshRevertFlag() {
    return request("api/settings").then(function (r) { return r.ok ? r.json() : null; }).then(function (j) {
      if (j && data) { data.can_revert = j.can_revert; renderTools(); }
    }).catch(function () {});
  }

  // --- apply / discard / revert --------------------------------------------------------
  function setBusy(on) { busy = on; renderTools(); }

  function errorText(j) {
    if (!j) return "";
    return String(j.error || j.message || j.reason || "");
  }

  // Statuses every route shares. Returns true when the status was handled.
  function commonStatus(r) {
    if (r.status === 401) { window.helixAuthRefused(r); return true; }
    if (r.status === 403) { msg("The printer refused this request. Reload the page and pair again.", "err"); return true; }
    if (r.status === 413) { msg("This change is too large for the printer to accept.", "err"); return true; }
    if (r.status === 503) { msg("The screen did not answer in time, so nothing was changed. Try again.", "err"); return true; }
    return false;
  }

  // Sends the settings rows' edits; a promise of true when they were applied.
  function applyRows() {
    var sent = {};
    Object.keys(edits).forEach(function (k) { sent[k] = edits[k]; });
    return request("api/settings", { values: sent }).then(function (r) {
      if (commonStatus(r)) return false;
      if (r.status === 400) {
        return r.json().catch(function () { return {}; }).then(function (j) {
          var t = errorText(j);
          msg("The printer did not accept these changes" + (t ? ": " + t.replace(/[.\s]+$/, "") : "") + ". Nothing was applied.", "err");
          var bad = j && typeof j.key === "string" ? [j.key] : Object.keys(sent).filter(function (k) { return t.indexOf(k) >= 0; });
          bad.forEach(function (k) { if (rows[k]) rows[k].el.classList.add("bad"); });
          return false;
        });
      }
      if (r.status === 409) {
        // A bound list (macros, sound themes, savers) changed since this page read it:
        // an index would name another entry now.
        return r.json().catch(function () { return {}; }).then(function (j) {
          msg("A list on the printer changed since this page loaded, so nothing was applied. Reload the page and pick again.", "err");
          if (j && typeof j.key === "string" && rows[j.key]) rows[j.key].el.classList.add("bad");
          return false;
        });
      }
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
      return r.json().then(function (j) {
        var back = (j && j.values) || {};
        var adjusted = [];
        Object.keys(sent).forEach(function (k) {
          delete edits[k];
          if (k in back) {
            if (back[k] !== sent[k]) adjusted.push(rows[k] ? rows[k].def.label : k);
            server[k] = back[k];
          } else {
            server[k] = sent[k];
          }
          if (rows[k]) { rows[k].el.classList.remove("changed"); rows[k].setValue(server[k]); }
        });
        if (adjusted.length) {
          msg("Saved. The screen adjusted: " + adjusted.join(", ") + ".", "warn");
        } else {
          msg("Saved", "ok");
        }
        refreshRevertFlag();
        return true;
      });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  // Runs @p steps ({ name, run }) in order, each run returning a promise of true on
  // success. With @p stopOnFailure, a failed step leaves the rest unsent, and says which.
  function runSteps(steps, stopOnFailure) {
    var unsent = [];
    return steps.reduce(function (prev, step) {
      return prev.then(function (ok) {
        if (!ok && stopOnFailure) { unsent.push(step.name); return false; }
        return step.run().then(function (r) { return ok && r !== false; });
      });
    }, Promise.resolve(true)).then(function (ok) {
      if (unsent.length) msg("Not sent: " + unsent.join(", ") + ".", "warn");
      return ok;
    });
  }

  function apply() {
    if (!anyDirty() || busy) return;
    clearMsgs();
    // A part that cannot apply now holds back the whole Apply, before anything is sent.
    var held = parts.filter(function (p) { return p.dirty() && p.blocked && p.blocked(); });
    if (held.length) {
      held.forEach(function (p) { msg(p.blocked() + " Nothing was sent.", "err"); });
      return;
    }
    setBusy(true);
    var steps = [];
    if (dirty()) steps.push({ name: "Settings", run: applyRows });
    parts.forEach(function (p) { if (p.dirty()) steps.push({ name: p.name, run: p.apply }); });
    runSteps(steps, true).then(function () { setBusy(false); });
  }

  function discard() {
    edits = {};
    parts.forEach(function (p) { p.discard(); });
    clearMsgs();
    if (data) render();
    renderTools();
  }

  function revertRows() {
    return request("api/settings/revert", {}).then(function (r) {
      if (r.status === 404) { msg("There is nothing to revert.", "warn"); return refreshRevertFlag().then(function () { return false; }); }
      if (commonStatus(r)) return false;
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
      edits = {};
      return load().then(function () { msg("Reverted.", "ok"); return true; });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  // Each part puts back its own last apply; one failing does not hold back the others.
  function revert() {
    if (busy) return;
    if (anyDirty() && !window.confirm("Reverting also drops the changes you have not sent. Continue?")) return;
    setBusy(true);
    clearMsgs();
    var steps = [];
    if (data && data.can_revert) steps.push({ name: "Settings", run: revertRows });
    parts.forEach(function (p) { if (p.canRevert()) steps.push({ name: p.name, run: p.revert }); });
    runSteps(steps, false).then(function () { setBusy(false); });
  }

  // --- tabs ----------------------------------------------------------------------------
  function showTab(name) {
    var s = name === "settings";
    $("tabLayout").hidden = s;
    $("tabSettings").hidden = !s;
    $("layoutTools").hidden = s;
    $("settingsTools").hidden = !s;
    $("tabBtnLayout").classList.toggle("active", !s);
    $("tabBtnSettings").classList.toggle("active", s);
    $("tabBtnLayout").setAttribute("aria-selected", String(!s));
    $("tabBtnSettings").setAttribute("aria-selected", String(s));
    try { localStorage.setItem(kTabKey, s ? "settings" : "layout"); } catch (e) {}
    // The layout tab sizes its preview from the stage, which has no size while hidden.
    if (!s) window.dispatchEvent(new Event("resize"));
    // Unsent edits stay in the page across tab switches; a clean view is refreshed on entry.
    if (s && !dirty()) load();
  }

  $("tabBtnLayout").onclick = function () { showTab("layout"); };
  $("tabBtnSettings").onclick = function () { showTab("settings"); };
  $("btnSApply").onclick = apply;
  $("btnSDiscard").onclick = discard;
  $("btnSRevert").onclick = revert;

  window.addEventListener("beforeunload", function (e) {
    if (anyDirty()) { e.preventDefault(); e.returnValue = ""; }
  });

  // The pairing and PIN overlays belong to the layout tab's code; when they close on this
  // tab, reload.
  var authObserver = new MutationObserver(function () {
    if (!$("pair").hidden || !$("pin").hidden || $("tabSettings").hidden) return;
    if (!loaded || !dirty()) load();
  });
  authObserver.observe($("pair"), { attributes: true, attributeFilter: ["hidden"] });
  authObserver.observe($("pin"), { attributes: true, attributeFilter: ["hidden"] });

  var saved = "layout";
  try { saved = localStorage.getItem(kTabKey) || "layout"; } catch (e) {}
  if (saved === "settings") showTab("settings");
})();
