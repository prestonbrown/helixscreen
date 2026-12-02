// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: the theme editor, a card on the Settings tab.
//
// GET api/themes gives every theme as a theme file, the color roles with their names, and
// the editor's property sliders with their bounds; the page keeps no list of its own. A
// theme is edited as the file it is, so Export saves exactly that and Import loads any
// theme file. The tab's Apply (settings.js) saves it: over the theme it came from, or as a
// new theme. Every string from the device or a file is set as text, never as markup.
(function () {
  "use strict";

  function $(id) { return document.getElementById(id); }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
  }
  function clone(o) { return JSON.parse(JSON.stringify(o)); }
  function same(a, b) { return JSON.stringify(a) === JSON.stringify(b); }
  var request = window.helixSetupRequest;

  var data = null;      // last GET response
  var source = "";      // the theme being edited, by filename; "" for an imported file
  var original = null;  // that theme as the device has it
  var edited = null;    // the theme as edited here
  var asNew = false;    // save as a new theme instead of over `source`

  function byFilename(f) {
    var ts = (data && data.themes) || [];
    for (var i = 0; i < ts.length; i++) if (ts[i].filename === f) return ts[i];
    return null;
  }
  function dirty() { return !!edited && (asNew || !source || !same(edited, original)); }

  function msg(text, kind) {
    var box = $("tmsgs");
    box.textContent = "";
    if (text) box.appendChild(el("div", "msg " + (kind || ""), text));
  }

  function pick(filename) {
    var t = byFilename(filename);
    if (!t) return;
    source = filename;
    original = t.theme;
    edited = clone(t.theme);
    asNew = false;
    render();
  }

  function colorCell(mode, token) {
    var td = el("td");
    var pal = edited[mode];
    if (!pal) { td.appendChild(el("span", "dim", "-")); return td; }
    var c = document.createElement("input");
    c.type = "color";
    c.value = (pal[token] || "#000000").toLowerCase();
    c.setAttribute("aria-label", mode + " " + token);
    var hex = document.createElement("input");
    hex.type = "text";
    hex.className = "hex";
    hex.maxLength = 7;
    hex.value = pal[token] || "";
    hex.setAttribute("aria-label", mode + " " + token + " hex");
    function set(v) {
      pal[token] = v.toUpperCase();
      hex.value = pal[token];
      c.value = v.toLowerCase();
      window.helixSettingsChanged();
    }
    c.oninput = function () { set(c.value); };
    hex.onchange = function () {
      var v = hex.value.trim();
      if (v[0] !== "#") v = "#" + v;
      if (/^#[0-9a-fA-F]{6}$/.test(v)) set(v); else hex.value = pal[token];
    };
    td.appendChild(c);
    td.appendChild(hex);
    return td;
  }

  function render() {
    var body = $("thbody");
    body.textContent = "";
    window.helixSettingsChanged();
    if (!data) return;
    $("ttitle").textContent = data.title || "Theme";

    // Which theme, and its name.
    var top = el("div", "trow");
    var sel = document.createElement("select");
    sel.setAttribute("aria-label", "Theme");
    (data.themes || []).forEach(function (t) {
      var op = el("option", "", t.theme.name + (t.filename === data.active ? " (active)" : ""));
      op.value = t.filename;
      sel.appendChild(op);
    });
    if (!source) {
      var imp = el("option", "", "Imported file");
      imp.value = "";
      sel.appendChild(imp);
    }
    sel.value = source;
    sel.onchange = function () {
      if (dirty() && !window.confirm("Drop the changes to this theme?")) { sel.value = source; return; }
      pick(sel.value);
    };
    top.appendChild(sel);
    var name = document.createElement("input");
    name.type = "text";
    name.maxLength = data.max_name || 48;
    name.value = edited.name;
    name.setAttribute("aria-label", "Theme name");
    name.onchange = function () { edited.name = name.value; window.helixSettingsChanged(); };
    top.appendChild(name);
    var newBox = el("label", "chk");
    var cb = document.createElement("input");
    cb.type = "checkbox";
    cb.checked = asNew || !source;
    cb.disabled = !source;
    cb.onchange = function () { asNew = cb.checked; window.helixSettingsChanged(); };
    newBox.appendChild(cb);
    newBox.appendChild(document.createTextNode(" Save as a new theme"));
    top.appendChild(newBox);
    var spacer = el("span", "spacer");
    top.appendChild(spacer);
    var exp = el("button", "", "Export");
    exp.title = "Save this theme as a file";
    exp.onclick = exportTheme;
    top.appendChild(exp);
    var impBtn = el("button", "", "Import");
    impBtn.title = "Load a theme file";
    impBtn.onclick = function () { $("themeFile").click(); };
    top.appendChild(impBtn);
    body.appendChild(top);

    // The colors: each role in dark and light.
    var table = el("table", "ttable");
    var head = el("tr");
    head.appendChild(el("th", "", ""));
    head.appendChild(el("th", "", "Dark"));
    head.appendChild(el("th", "", "Light"));
    var thead = el("thead");
    thead.appendChild(head);
    table.appendChild(thead);
    var tb = el("tbody");
    (data.tokens || []).forEach(function (t) {
      var tr = el("tr");
      tr.appendChild(el("td", "role", t.label));
      tr.appendChild(colorCell("dark", t.key));
      tr.appendChild(colorCell("light", t.key));
      tb.appendChild(tr);
    });
    table.appendChild(tb);
    var scroller = el("div", "mscroll");
    scroller.appendChild(table);
    body.appendChild(scroller);

    // The editor's property sliders.
    (data.properties || []).forEach(function (p) {
      var row = el("div", "srow");
      var txt = el("div", "txt");
      txt.appendChild(el("div", "lbl", p.label));
      if (p.description) txt.appendChild(el("div", "desc", p.description));
      var ctl = el("div", "ctl");
      var sl = document.createElement("input");
      sl.type = "range";
      sl.min = p.min; sl.max = p.max; sl.step = 1;
      sl.setAttribute("aria-label", p.label);
      var v = typeof edited[p.key] === "number" ? edited[p.key] : p.min;
      sl.value = v;
      var out = el("span", "unit", String(v));
      sl.oninput = function () {
        edited[p.key] = +sl.value;
        out.textContent = sl.value;
        window.helixSettingsChanged();
      };
      ctl.appendChild(sl);
      ctl.appendChild(out);
      row.appendChild(txt);
      row.appendChild(ctl);
      body.appendChild(row);
    });
  }

  function exportTheme() {
    if (!edited) return;
    var blob = new Blob([JSON.stringify(edited, null, 2) + "\n"], { type: "application/json" });
    var a = document.createElement("a");
    var base = (edited.name || "theme").toLowerCase().replace(/[^a-z0-9]+/g, "-").replace(/^-+|-+$/g, "");
    a.href = URL.createObjectURL(blob);
    a.download = (base || "theme") + ".json";
    document.body.appendChild(a);
    a.click();
    setTimeout(function () { URL.revokeObjectURL(a.href); a.remove(); }, 0);
  }

  // An imported file becomes a new theme once applied; the device checks it then.
  $("themeFile").onchange = function () {
    var f = this.files && this.files[0];
    this.value = "";
    if (!f) return;
    if (f.size > 16384) { msg("That file is too large to be a theme.", "err"); return; }
    f.text().then(function (text) {
      var t;
      try { t = JSON.parse(text); } catch (e) { msg("That file is not a theme: it is not JSON.", "err"); return; }
      if (!t || typeof t !== "object" || (!t.dark && !t.light)) { msg("That file is not a theme: it has no palette.", "err"); return; }
      source = "";
      original = null;
      edited = t;
      asNew = true;
      msg("Loaded " + f.name + ". Apply saves it as a new theme.", "ok");
      render();
    });
  };

  function load() {
    return request("api/themes").then(function (r) {
      if (r.status === 401) return window.helixAuthRefused(r);
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (j) {
      if (!j) return;
      data = j;
      var keep = source && byFilename(source) ? source : data.active;
      if (!dirty() || !byFilename(keep)) pick(keep);
      else render();
    }).catch(function () {
      msg("Could not load the themes from the printer.", "err");
    });
  }

  function apply() {
    msg("");
    var body = { theme: edited };
    if (!asNew && source) body.filename = source;
    // What the edit started from: a pair the user left alone is never refused.
    if (source) body.base = source;
    return request("api/themes", body).then(function (r) {
      if (r.status === 401) { window.helixAuthRefused(r); return false; }
      if (r.status === 409) { msg("The theme editor is open on the printer's screen. Close it there, then apply.", "err"); return false; }
      if (r.status === 400) {
        return r.json().catch(function () { return {}; }).then(function (j) {
          msg("The printer did not accept this theme" + (j && j.error ? ": " + j.error : "") + ".", "err");
          return false;
        });
      }
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
      return r.json().then(function (j) {
        source = j.filename;
        edited = null;
        msg("Theme saved and in use on the screen", "ok");
        return load().then(function () { return true; });
      });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  function revert() {
    return request("api/themes/revert", {}).then(function (r) {
      if (r.status === 401) { window.helixAuthRefused(r); return false; }
      if (r.status === 409) {
        return r.json().catch(function () { return {}; }).then(function (j) {
          msg(j && j.reason === "changed_on_screen"
            ? "The theme changed on the printer's screen since, so it was left as it is."
            : "The theme editor is open on the printer's screen. Close it there, then revert.", "err");
          return load().then(function () { return false; });
        });
      }
      if (r.status === 404) return load().then(function () { return false; });
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
      edited = null;
      source = "";
      msg("Theme reverted", "ok");
      return load().then(function () { return true; });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  window.helixSettingsRegister({
    name: "Theme",
    blocked: function () {
      return data && data.editing ? "The theme editor is open on the printer's screen: close it there to save the theme." : "";
    },
    dirty: dirty,
    canRevert: function () { return !!(data && data.can_revert); },
    apply: apply,
    revert: revert,
    discard: function () { msg(""); if (source) pick(source); else if (data) pick(data.active); }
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
