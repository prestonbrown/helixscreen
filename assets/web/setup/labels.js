// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: label printer and barcode scanner, a card on the Settings tab.
//
// GET api/labels gives what Label Printer and Barcode Scanner settings store, with the
// choices those pages offer for it (the connection types, the sizes the printer takes,
// QR Only for a small label, labels per sheet for an IPP sheet printer, the keyboard
// layouts) and the pages' own words. Picking a USB or Bluetooth device stays on the screen.
// Edits stay here until the tab's Apply (settings.js). Every string from the device is set
// as text, never as markup; inputs out of range are refused, never clamped.
(function () {
  "use strict";

  function $(id) { return document.getElementById(id); }
  function el(tag, cls, text) {
    var e = document.createElement(tag);
    if (cls) e.className = cls;
    if (text !== undefined) e.textContent = text;
    return e;
  }
  function same(a, b) { return JSON.stringify(a) === JSON.stringify(b); }
  var request = window.helixSetupRequest;

  var data = null;
  var draft = null;

  function snapshot(j) {
    var p = j.printer;
    return { type: p.type, address: p.address, port: p.port, size: p.size,
             preset: p.preset, label_count: p.label_count, keymap: j.scanner.keymap };
  }
  function dirty() { return !!data && !same(draft, snapshot(data)); }

  function msg(text, kind) {
    var box = $("bmsgs");
    box.textContent = "";
    if (text) box.appendChild(el("div", "msg " + (kind || ""), text));
  }
  function changed() { window.helixSettingsChanged(); }

  function row(label) {
    var r = el("div", "srow");
    var t = el("div", "txt");
    t.appendChild(el("div", "lbl", label || ""));
    var c = el("div", "ctl");
    r.appendChild(t); r.appendChild(c);
    return { row: r, ctl: c };
  }
  function select(label, options, value, onChange) {
    var s = document.createElement("select");
    s.setAttribute("aria-label", label || "");
    options.forEach(function (o) {
      var op = el("option", "", o[1]); op.value = String(o[0]); s.appendChild(op);
    });
    s.value = String(value);
    s.onchange = function () { onChange(s.value); };
    return s;
  }

  function render() {
    var body = $("bbody");
    body.textContent = "";
    if (data.title) $("btitle").textContent = data.title;
    var L = data.labels, p = data.printer;
    var typeChanged = draft.type !== p.type;

    var r = row(L.type);
    r.ctl.appendChild(select(L.type, p.types.map(function (t) { return [t.key, t.label]; }),
      draft.type, function (v) { draft.type = v; changed(); render(); }));
    body.appendChild(r.row);

    if (draft.type === "network") {
      r = row(L.address);
      var a = document.createElement("input");
      a.type = "text"; a.maxLength = p.max_address; a.value = draft.address;
      a.setAttribute("aria-label", L.address);
      a.onchange = function () { draft.address = a.value.trim(); changed(); };
      r.ctl.appendChild(a);
      body.appendChild(r.row);
      if (p.address_invalid && draft.address === p.address) {
        r.row.classList.add("bad");
        body.appendChild(el("div", "msg warn", L.address_invalid));
      }

      r = row(L.port);
      var n = document.createElement("input");
      n.type = "number"; n.min = 1; n.max = 65535; n.step = 1; n.value = draft.port;
      n.setAttribute("aria-label", L.port);
      var portRow = r.row;
      n.onchange = function () {
        var v = +n.value;
        if (n.value === "" || v !== Math.round(v) || v < 1 || v > 65535) {
          portRow.classList.add("bad");
          msg(L.port + ": " + n.value + " is outside 1 to 65535. Not changed.", "err");
          n.value = draft.port;
          return;
        }
        portRow.classList.remove("bad");
        draft.port = v; changed();
      };
      r.ctl.appendChild(n);
      body.appendChild(r.row);
    } else if (!typeChanged) {
      r = row(L.printer);
      r.ctl.appendChild(el("span", "dim", (p.device || "-") + " (chosen on the printer's screen)"));
      body.appendChild(r.row);
    }

    // The sizes, presets and sheet belong to the stored printer: a new type offers its own
    // once applied.
    if (typeChanged) {
      body.appendChild(el("div", "dim", "Apply to see the label sizes this type takes."));
    } else {
      r = row(L.size);
      if (!p.sizes.length) {
        r.ctl.appendChild(el("span", "dim", L.detected));
      } else {
        r.ctl.appendChild(select(L.size, p.sizes.map(function (s, i) { return [i, s]; }), draft.size,
          function (v) { draft.size = +v; changed(); }));
      }
      body.appendChild(r.row);

      r = row(L.preset);
      var presets = p.presets.map(function (s, i) { return [i, s]; });
      if (p.qr_only) presets = [presets[presets.length - 1]];
      r.ctl.appendChild(select(L.preset, presets, p.qr_only ? presets[0][0] : draft.preset,
        function (v) { draft.preset = +v; changed(); }));
      body.appendChild(r.row);

      if (p.label_count_max > 0) {
        r = row(L.label_count);
        var counts = [];
        for (var i = 1; i <= p.label_count_max; i++) counts.push([i, String(i)]);
        r.ctl.appendChild(select(L.label_count, counts, draft.label_count,
          function (v) { draft.label_count = +v; changed(); }));
        body.appendChild(r.row);
      }
    }

    if (data.scanner_title) body.appendChild(el("h4", "dsub", data.scanner_title));
    r = row(L.keymap);
    r.ctl.appendChild(select(L.keymap, data.scanner.keymaps.map(function (k, i) { return [i, k]; }),
      draft.keymap, function (v) { draft.keymap = +v; changed(); }));
    body.appendChild(r.row);
  }

  function load() {
    return request("api/labels").then(function (r) {
      if (r.status === 401) return window.helixAuthRefused(r);
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (j) {
      if (!j) return;
      data = j;
      draft = snapshot(j);
      render();
    }).catch(function () {
      msg("Could not load the label printer settings from the printer.", "err");
    });
  }

  function send(path, body) {
    return request(path, body).then(function (r) {
      if (r.status === 401) { window.helixAuthRefused(r); return false; }
      return r.json().catch(function () { return {}; }).then(function (j) {
        if (r.status === 400) { msg("The printer did not accept the label printer settings" + (j.error ? ": " + j.error : "") + ". Nothing was changed.", "err"); return false; }
        if (r.status === 409) { msg("Another printer is active now, so nothing was reverted.", "err"); return load().then(function () { return false; }); }
        if (r.status === 404) return load().then(function () { return false; });
        if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
        var changedOnDevice = (j && j.changed_on_device) || [];
        msg(changedOnDevice.length ? "Done. Changed on the screen since, so left as the screen set it: " + changedOnDevice.join(", ") + "." : "Label printer settings saved", changedOnDevice.length ? "warn" : "ok");
        return load().then(function () { return true; });
      });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  // Only what changed is sent. A new type resets the size, so its old size is not sent.
  function apply() {
    var base = snapshot(data);
    var body = {};
    ["type", "address", "port", "keymap"].forEach(function (k) {
      if (draft[k] !== base[k]) body[k] = draft[k];
    });
    if (draft.type === base.type) {
      ["size", "preset", "label_count"].forEach(function (k) {
        if (draft[k] !== base[k]) body[k] = draft[k];
      });
    }
    if (draft.type !== "network") { delete body.address; delete body.port; }
    return send("api/labels", body);
  }

  window.helixSettingsRegister({
    name: "Label printer",
    dirty: dirty,
    canRevert: function () { return !!(data && data.can_revert); },
    apply: apply,
    revert: function () { return send("api/labels/revert", {}); },
    discard: function () { if (data) draft = snapshot(data); msg(""); render(); }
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
