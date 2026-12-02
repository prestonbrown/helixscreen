// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: the material table, a card at the end of the Settings tab.
//
// GET api/materials describes every material, the limits, the printer's macros and the
// column labels; the page holds no material list or bounds of its own. Edits stay in this
// page until the tab's Apply (settings.js), which sends the changed materials whole; Reset
// sends null for one.
// Every string from the device is set as text, never as markup.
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

  var data = null;    // last GET response
  var edits = {};     // name -> record to send, or null to reset

  function byName(name) {
    var ms = (data && data.materials) || [];
    for (var i = 0; i < ms.length; i++) if (ms[i].name === name) return ms[i];
    return null;
  }
  function dirty() { return Object.keys(edits).length > 0; }
  function same(a, b) { return JSON.stringify(a) === JSON.stringify(b); }

  function msg(text, kind) {
    var box = $("mmsgs");
    box.textContent = "";
    if (text) box.appendChild(el("div", "msg " + (kind || ""), text));
  }

  // The record a row shows: its edit, else what the device has.
  function shown(m) {
    if (Object.prototype.hasOwnProperty.call(edits, m.name)) {
      return edits[m.name] === null ? Object.assign({}, m.value, m["default"], { macro: "", macro_heats: true, max_flow: null })
                                    : edits[m.name];
    }
    return m.value;
  }

  // Only the row changes, so focus stays where the user moved it.
  function setField(m, field, v) {
    var hadColumn = heatsColumn();
    var rec = Object.assign({}, shown(m));
    rec[field] = v;
    if (same(rec, m.value)) delete edits[m.name]; else edits[m.name] = rec;
    if (heatsColumn() !== hadColumn) render(); else redrawRow(m);
  }

  // "Macro handles heating" means something only for a material with a macro, as the
  // screen shows its switch only then: the column exists while some row has one.
  function heatsColumn() {
    return ((data && data.materials) || []).some(function (m) { return !!shown(m).macro; });
  }

  function redrawRow(m) {
    var old = rowEls[m.name];
    var tr = buildRow(m);
    if (old && old.parentNode) old.parentNode.replaceChild(tr, old);
    window.helixSettingsChanged();
  }

  function numberInput(m, field, lim, rec) {
    var nb = document.createElement("input");
    nb.type = "number";
    nb.min = lim[0]; nb.max = lim[1];
    nb.step = field === "max_flow" ? 0.1 : 1;
    nb.setAttribute("aria-label", m.name + " " + data.labels[field]);
    var v = rec[field];
    nb.value = v === null || v === undefined ? "" : v;
    if (field === "max_flow" && m["default"].max_flow !== null) nb.placeholder = m["default"].max_flow;
    nb.onchange = function () {
      if (field === "max_flow" && nb.value === "") { setField(m, field, null); return; }
      var n = +nb.value;
      if (nb.value === "" || !isFinite(n)) { redrawRow(m); return; }
      setField(m, field, field === "max_flow" ? Math.round(n * 10) / 10 : Math.round(n));
    };
    return nb;
  }

  function macroSelect(m, rec) {
    var sel = document.createElement("select");
    sel.setAttribute("aria-label", m.name + " " + data.labels.macro);
    var names = [""].concat(data.macros || []);
    // The material's own macro stays offered while the printer does not list it.
    if (rec.macro && names.indexOf(rec.macro) < 0) names.push(rec.macro);
    names.forEach(function (n) {
      var op = el("option", "", n === "" ? data.labels.none : n);
      op.value = n;
      sel.appendChild(op);
    });
    sel.value = rec.macro;
    sel.onchange = function () { setField(m, "macro", sel.value); };
    return sel;
  }

  function heatsSwitch(m, rec) {
    var wrap = el("label", "sw");
    var cb = document.createElement("input");
    cb.type = "checkbox";
    cb.checked = rec.macro_heats;
    cb.setAttribute("aria-label", m.name + " " + data.labels.macro_heats);
    cb.onchange = function () { setField(m, "macro_heats", cb.checked); };
    wrap.appendChild(cb);
    wrap.appendChild(document.createElement("span"));
    return wrap;
  }

  function render() {
    var body = $("mbody");
    body.textContent = "";
    window.helixSettingsChanged();
    if (!data) return;
    var L = data.labels;
    var table = el("table", "mtable");
    var head = el("tr");
    columns().forEach(function (c) {
      var unit = c === "max_flow" ? " (mm³/s)" : (c === "nozzle_min" || c === "nozzle_max" || c === "bed" || c === "chamber") ? " (°C)" : "";
      head.appendChild(el("th", "", L[c] + unit));
    });
    head.appendChild(el("th"));
    var thead = el("thead");
    thead.appendChild(head);
    table.appendChild(thead);
    var tbody = el("tbody");
    rowEls = {};
    (data.materials || []).forEach(function (m) { tbody.appendChild(buildRow(m)); });
    table.appendChild(tbody);
    var scroller = el("div", "mscroll");
    scroller.appendChild(table);
    body.appendChild(scroller);
    $("mtitle").textContent = L.title;
  }

  function columns() {
    var cols = ["material", "nozzle_min", "nozzle_max", "bed"];
    if (data.chamber) cols.push("chamber");
    cols.push("max_flow", "macro");
    if (heatsColumn()) cols.push("macro_heats");
    return cols;
  }

  function buildRow(m) {
      var L = data.labels;
      var cols = columns();
      var rec = shown(m);
      var tr = el("tr");
      if (Object.prototype.hasOwnProperty.call(edits, m.name)) tr.className = "changed";
      if (m.name === badMaterial) tr.className = "bad";
      var name = el("td", "mname", m.name);
      if (m.overridden) name.appendChild(el("span", "dim", " *"));
      tr.appendChild(name);
      cols.slice(1).forEach(function (c) {
        var td = el("td");
        if (c === "macro") td.appendChild(macroSelect(m, rec));
        else if (c === "macro_heats") { if (rec.macro) td.appendChild(heatsSwitch(m, rec)); }
        else {
          var lim = c === "nozzle_min" || c === "nozzle_max" ? data.limits.nozzle : data.limits[c];
          td.appendChild(numberInput(m, c, lim, rec));
        }
        tr.appendChild(td);
      });
      var act = el("td");
      if (m.shipped && (m.overridden || Object.prototype.hasOwnProperty.call(edits, m.name))) {
        var b = el("button", "", L.reset);
        b.onclick = function () {
          var hadColumn = heatsColumn();
          if (m.overridden) edits[m.name] = null; else delete edits[m.name];
          if (heatsColumn() !== hadColumn) render(); else redrawRow(m);
        };
        act.appendChild(b);
      }
      tr.appendChild(act);
      rowEls[m.name] = tr;
      return tr;
  }

  var badMaterial = "";
  var rowEls = {};    // name -> its table row

  function load() {
    return request("api/materials").then(function (r) {
      if (r.status === 401) return window.helixAuthRefused(r);
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (j) {
      if (!j) return;
      data = j;
      // An edit that now equals the device's record is not an edit.
      Object.keys(edits).forEach(function (k) {
        var m = byName(k);
        if (!m || (edits[k] !== null && same(edits[k], m.value))) delete edits[k];
      });
      render();
    }).catch(function () {
      msg("Could not load the materials from the printer.", "err");
    });
  }

  // Sends the changed materials; a promise of true when they were saved.
  function apply() {
    badMaterial = "";
    msg("");
    return request("api/materials", { materials: edits }).then(function (r) {
      if (r.status === 401) { window.helixAuthRefused(r); return false; }
      if (r.status === 400) {
        return r.json().catch(function () { return {}; }).then(function (j) {
          badMaterial = (j && j.material) || "";
          msg("The printer did not accept " + (badMaterial || "these changes") + (j && j.error ? ": " + j.error : "") + ". No material was changed.", "err");
          render();
          return false;
        });
      }
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
      edits = {};
      msg("Materials saved", "ok");
      return load().then(function () { return true; });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  function revert() {
    return request("api/materials/revert", {}).then(function (r) {
      if (r.status === 401) { window.helixAuthRefused(r); return false; }
      if (r.status === 404) { return load().then(function () { return false; }); }
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
      edits = {};
      msg("Materials reverted", "ok");
      return load().then(function () { return true; });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  window.helixSettingsRegister({
    name: "Materials",
    dirty: dirty,
    canRevert: function () { return !!(data && data.can_revert); },
    apply: apply,
    revert: revert,
    discard: function () { edits = {}; badMaterial = ""; msg(""); render(); }
  });

  // The pairing and PIN overlays close over this tab too: load then.
  var authObserver = new MutationObserver(function () {
    if (!$("pair").hidden || !$("pin").hidden || $("tabSettings").hidden) return;
    if (!dirty()) load();
  });
  authObserver.observe($("pair"), { attributes: true, attributeFilter: ["hidden"] });
  authObserver.observe($("pin"), { attributes: true, attributeFilter: ["hidden"] });

  // Loaded with the Settings tab; unsent edits survive a switch away and back.
  // A clean card is refreshed whenever the Settings tab is shown; tabs.js may show it
  // before this script runs, so a visible tab loads now too.
  window.addEventListener("helix-setup-tab", function (e) {
    if (e.detail === "settings" && !dirty()) load();
  });
  if (!$("tabSettings").hidden) load();
})();
