// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: LED settings, a card on the Settings tab.
//
// GET api/leds gives startup, Automatic LED Control (its devices, the actions each state
// may take now, effects, macros, the sliders' bounds) and the macro devices, as LED
// Settings shows them. Edits stay here until the tab's Apply (settings.js). Every string
// from the device is set as text, never as markup; inputs out of range are refused, never
// clamped.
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

  var data = null;
  var draft = null;   // { startup, auto: {enabled, strips, states}, devices }

  function snapshot(j) {
    var states = {};
    j.auto.states.forEach(function (s) { states[s.key] = s.action; });
    return { startup: { on: j.startup.on, brightness: j.startup.brightness },
             auto: { enabled: j.auto.enabled, strips: j.auto.strips.slice(), states: states },
             devices: clone(j.macro_devices.devices) };
  }
  function dirty() { return !!data && !same(draft, snapshot(data)); }

  function msg(text, kind) {
    var box = $("lmsgs");
    box.textContent = "";
    if (text) box.appendChild(el("div", "msg " + (kind || ""), text));
  }
  function changed() { window.helixSettingsChanged(); }

  function row(label, desc) {
    var r = el("div", "srow");
    var t = el("div", "txt");
    t.appendChild(el("div", "lbl", label));
    if (desc) t.appendChild(el("div", "desc", desc));
    var c = el("div", "ctl");
    r.appendChild(t); r.appendChild(c);
    return { row: r, ctl: c };
  }
  function sw(label, value, onChange) {
    var wrap = el("label", "sw");
    var cb = document.createElement("input");
    cb.type = "checkbox"; cb.checked = value;
    cb.setAttribute("aria-label", label);
    cb.onchange = function () { onChange(cb.checked); };
    wrap.appendChild(cb); wrap.appendChild(document.createElement("span"));
    return wrap;
  }
  function intInput(label, value, min, max, onChange, r) {
    var nb = document.createElement("input");
    nb.type = "number"; nb.min = min; nb.max = max; nb.step = 1; nb.value = value;
    nb.setAttribute("aria-label", label);
    nb.onchange = function () {
      var n = +nb.value;
      if (nb.value === "" || !isFinite(n) || n !== Math.round(n) || n < min || n > max) {
        r.classList.add("bad");
        msg(label + ": " + nb.value + " is outside " + min + " to " + max + ". Not changed.", "err");
        nb.value = value;
        return;
      }
      r.classList.remove("bad");
      value = n;
      onChange(n);
    };
    return nb;
  }
  function textInput(label, value, max, onChange) {
    var t = document.createElement("input");
    t.type = "text"; t.maxLength = max; t.value = value || "";
    t.setAttribute("aria-label", label);
    t.onchange = function () { onChange(t.value); };
    return t;
  }
  // A control with the screen editor's label shown beside it.
  function labeled(text, control) {
    var l = el("label", "lfield");
    l.appendChild(el("span", "", text || ""));
    control.removeAttribute("aria-label");
    l.appendChild(control);
    return l;
  }
  function labelOf(row) {
    for (var i = 0; i < (data.rows || []).length; i++) if (data.rows[i].row === row) return data.rows[i];
    return null;
  }

  function render() {
    var body = $("lbody");
    body.textContent = "";
    changed();
    if (!data) return;
    $("ltitle").textContent = data.title;

    // Startup.
    var on = labelOf("row_led_on_at_start");
    var r1 = row(on ? on.label : "LED on at Start", on && on.description);
    r1.ctl.appendChild(sw(r1.row.textContent, draft.startup.on, function (v) { draft.startup.on = v; changed(); }));
    body.appendChild(r1.row);
    var br = labelOf("row_startup_brightness");
    var r2 = row(br ? br.label : "Startup Brightness", br && br.description);
    r2.ctl.appendChild(intInput("Startup brightness", draft.startup.brightness, data.startup.min, data.startup.max,
      function (v) { draft.startup.brightness = v; changed(); }, r2.row));
    r2.ctl.appendChild(el("span", "unit", "%"));
    body.appendChild(r2.row);

    // Automatic LED Control.
    var au = labelOf("row_auto_state_enabled");
    var r3 = row(au ? au.label : "Automatic LED Control", au && au.description);
    r3.ctl.appendChild(sw("Automatic LED Control", draft.auto.enabled, function (v) { draft.auto.enabled = v; changed(); }));
    body.appendChild(r3.row);
    var strips = el("div", "srow lchips");
    strips.appendChild(el("div", "lbl", "Applies to"));
    data.auto.devices.forEach(function (d) {
      var lab = el("label", "chk");
      var cb = document.createElement("input");
      cb.type = "checkbox";
      cb.checked = draft.auto.strips.indexOf(d.id) >= 0;
      cb.onchange = function () {
        var i = draft.auto.strips.indexOf(d.id);
        if (cb.checked && i < 0) draft.auto.strips.push(d.id);
        if (!cb.checked && i >= 0) draft.auto.strips.splice(i, 1);
        changed();
      };
      lab.appendChild(cb);
      lab.appendChild(document.createTextNode(" " + d.name));
      strips.appendChild(lab);
    });
    body.appendChild(strips);
    data.auto.states.forEach(function (s) {
      var a = draft.auto.states[s.key];
      var r = row(s.label);
      var sel = document.createElement("select");
      sel.setAttribute("aria-label", s.label);
      var offered = data.auto.actions.map(function (x) { return x.key; });
      data.auto.actions.forEach(function (x) {
        var op = el("option", "", x.label); op.value = x.key; sel.appendChild(op);
      });
      if (offered.indexOf(a.type) < 0) {
        var held = el("option", "", a.type); held.value = a.type; held.disabled = true; sel.appendChild(held);
      }
      sel.value = a.type;
      sel.onchange = function () { a.type = sel.value; changed(); render(); };
      r.ctl.appendChild(sel);
      if (a.type === "brightness" || a.type === "color") {
        r.ctl.appendChild(intInput(s.label + " brightness", a.brightness, data.auto.brightness[0], data.auto.brightness[1],
          function (v) { a.brightness = v; changed(); }, r.row));
      }
      if (a.type === "color") {
        var c = document.createElement("input");
        c.type = "color"; c.value = a.color.toLowerCase();
        c.setAttribute("aria-label", s.label + " color");
        c.oninput = function () { a.color = c.value.toUpperCase(); changed(); };
        r.ctl.appendChild(c);
      }
      if (a.type === "effect") {
        var es = document.createElement("select");
        data.auto.effects.forEach(function (e) { var op = el("option", "", e.label); op.value = e.name; es.appendChild(op); });
        if (!a.effect && data.auto.effects.length) a.effect = data.auto.effects[0].name;
        es.value = a.effect;
        es.onchange = function () { a.effect = es.value; changed(); };
        r.ctl.appendChild(es);
      }
      if (a.type === "wled_preset") {
        r.ctl.appendChild(intInput(s.label + " WLED preset", a.wled_preset || data.auto.wled_preset[0],
          data.auto.wled_preset[0], data.auto.wled_preset[1], function (v) { a.wled_preset = v; changed(); }, r.row));
      }
      if (a.type === "macro") {
        var ms = document.createElement("select");
        data.auto.macros.forEach(function (m) { var op = el("option", "", m.label); op.value = m.gcode; ms.appendChild(op); });
        if (!a.macro && data.auto.macros.length) a.macro = data.auto.macros[0].gcode;
        ms.value = a.macro;
        ms.onchange = function () { a.macro = ms.value; changed(); };
        r.ctl.appendChild(ms);
      }
      body.appendChild(r.row);
    });

    // Macro devices: each the editor's fields, the G-code a user writes included.
    body.appendChild(el("h4", "dsub", "Macro devices"));
    var max = data.macro_devices.max_chars;
    var words = data.macro_devices.words || {};
    var types = words.types || [];
    draft.devices.forEach(function (d, i) {
      var r = el("div", "srow lmacro");
      var line = el("div", "lline");
      line.appendChild(labeled(words.macro_name_input,
        textInput("", d.name, max, function (v) { d.name = v; changed(); })));
      var ty = document.createElement("select");
      ["on_off", "toggle", "preset"].forEach(function (key, k) {
        var op = el("option", "", types[k] || key); op.value = key; ty.appendChild(op);
      });
      ty.value = d.type;
      ty.onchange = function () { d.type = ty.value; changed(); render(); };
      line.appendChild(labeled(words.macro_type_dropdown, ty));
      var del = el("button", "", "Remove");
      del.onclick = function () { draft.devices.splice(i, 1); changed(); render(); };
      line.appendChild(del);
      r.appendChild(line);
      var fields = el("div", "lline");
      if (d.type === "on_off") {
        fields.appendChild(labeled(words.macro_on_text, textInput("", d.on, max, function (v) { d.on = v; changed(); })));
        fields.appendChild(labeled(words.macro_off_text, textInput("", d.off, max, function (v) { d.off = v; changed(); })));
      } else if (d.type === "toggle") {
        fields.appendChild(labeled(words.macro_toggle_text, textInput("", d.toggle, max, function (v) { d.toggle = v; changed(); })));
      } else {
        (d.presets || (d.presets = [])).forEach(function (p, k) {
          fields.appendChild(labeled((types[2] || "") + " " + (k + 1),
            textInput("", p, max, function (v) { d.presets[k] = v; changed(); })));
        });
        var add = el("button", "", words.add_preset || "+");
        add.disabled = d.presets.length >= data.macro_devices.max_presets;
        add.onclick = function () { d.presets.push(""); changed(); render(); };
        fields.appendChild(add);
      }
      r.appendChild(fields);
      body.appendChild(r);
    });
    var addDev = el("button", "", "Add macro device");
    addDev.onclick = function () {
      draft.devices.push({ name: "", type: "on_off", on: "", off: "", toggle: "", presets: [] });
      changed(); render();
    };
    var foot = el("div", "srow");
    foot.appendChild(addDev);
    body.appendChild(foot);
  }

  function load() {
    return request("api/leds").then(function (r) {
      if (r.status === 401) return window.helixAuthRefused(r);
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (j) {
      if (!j) return;
      data = j;
      draft = snapshot(j);
      render();
    }).catch(function () {
      msg("Could not load the LED settings from the printer.", "err");
    });
  }

  function send(path, body) {
    return request(path, body).then(function (r) {
      if (r.status === 401) { window.helixAuthRefused(r); return false; }
      return r.json().catch(function () { return {}; }).then(function (j) {
        if (r.status === 400) { msg("The printer did not accept the LED settings" + (j.error ? ": " + j.error : "") + ". Nothing was changed.", "err"); return false; }
        if (r.status === 202) { msg("Waiting for someone to tap Save on the printer's screen. It lists the G-code lines this saves; nothing changes until then.", "warn"); watchConfirm(); return true; }
        if (r.status === 409 && j.reason === "editing_on_device") { msg("A macro device is open for editing on the printer's screen. Save or close it there, then try again.", "err"); return false; }
        if (r.status === 409 && j.reason === "confirm_pending") { msg("The printer's screen is still asking about earlier G-code lines. Answer it there first.", "err"); return false; }
        if (r.status === 409) { msg("Another printer is active now, so nothing was reverted.", "err"); return load().then(function () { return false; }); }
        if (r.status === 404) return load().then(function () { return false; });
        if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
        var changed = (j && j.changed_on_device) || [];
        msg(changed.length ? "Done. Some LED settings were changed on the screen since, so they were left as the screen set them." : "LED settings saved", changed.length ? "warn" : "ok");
        return load().then(function () { return true; });
      });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  // A held change: read the printer's answer until there is one.
  var confirmTimer = null;
  function watchConfirm() {
    if (confirmTimer) return;
    confirmTimer = setInterval(function () {
      request("api/leds").then(function (r) { return r.ok ? r.json() : null; }).then(function (j) {
        if (!j || j.confirm === "waiting") return;
        clearInterval(confirmTimer); confirmTimer = null;
        var outcome = {
          confirmed: ["Saved: Save was tapped on the printer.", "ok"],
          declined: ["Not saved: the printer's screen declined it.", "err"],
          refused: ["Not saved: the printer's settings changed before Save was tapped.", "err"]
        }[j.confirm] || ["", ""];
        data = j; draft = snapshot(j); render();
        msg(outcome[0], outcome[1]);
      }).catch(function () {});
    }, 2000);
  }

  // Only what changed is sent; the device list goes whole, as the editor saves it.
  function apply() {
    var base = snapshot(data);
    var body = {};
    if (!same(draft.startup, base.startup)) body.startup = draft.startup;
    var auto = {};
    if (draft.auto.enabled !== base.auto.enabled) auto.enabled = draft.auto.enabled;
    if (!same(draft.auto.strips, base.auto.strips)) auto.strips = draft.auto.strips;
    var states = {};
    Object.keys(draft.auto.states).forEach(function (k) {
      if (!same(draft.auto.states[k], base.auto.states[k])) states[k] = draft.auto.states[k];
    });
    if (Object.keys(states).length) auto.states = states;
    if (Object.keys(auto).length) body.auto = auto;
    if (!same(draft.devices, base.devices)) body.macro_devices = draft.devices;
    return send("api/leds", body);
  }

  window.helixSettingsRegister({
    name: "LED settings",
    dirty: dirty,
    canRevert: function () { return !!(data && data.can_revert); },
    apply: apply,
    revert: function () { return send("api/leds/revert", {}); },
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
