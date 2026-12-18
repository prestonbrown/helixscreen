// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: fans and sensors, a card on the Settings tab.
//
// GET api/devices lists the fans with their names, and each Sensors section with its role
// labels, rows and switch, as Settings > Devices shows them; the page keeps no list of its
// own. Edits stay here until the tab's Apply (settings.js). Every string from the device
// is set as text, never as markup.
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

  var data = null;
  var fans = {};     // object -> name not yet sent ("" restores its own name)
  var roles = {};    // sensor -> role option
  var toggles = {};  // sensor -> bool
  var switches = {}; // "monitoring" | "door_check" -> bool

  function count(o) { return Object.keys(o).length; }
  function dirty() { return count(fans) + count(roles) + count(toggles) + count(switches) > 0; }

  function msg(text, kind) {
    var box = $("dmsgs");
    box.textContent = "";
    if (text) box.appendChild(el("div", "msg " + (kind || ""), text));
  }

  function mark(row, on) { row.classList.toggle("changed", on); window.helixSettingsChanged(); }

  function switchCtl(label, value, onChange) {
    var wrap = el("label", "sw");
    var cb = document.createElement("input");
    cb.type = "checkbox";
    cb.checked = value;
    cb.setAttribute("aria-label", label);
    cb.onchange = function () { onChange(cb.checked); };
    wrap.appendChild(cb);
    wrap.appendChild(document.createElement("span"));
    return wrap;
  }

  function render() {
    var body = $("dbody");
    body.textContent = "";
    window.helixSettingsChanged();
    if (!data) return;

    // Fans: each one's name, empty for the name it gets from its role or type.
    body.appendChild(el("h4", "dsub", data.fans.title));
    (data.fans.rows || []).forEach(function (f) {
      var row = el("div", "srow");
      var txt = el("div", "txt");
      txt.appendChild(el("div", "lbl", f.name));
      txt.appendChild(el("div", "desc", f.type + " · " + f.object));
      var ctl = el("div", "ctl");
      var input = document.createElement("input");
      input.type = "text";
      input.maxLength = data.fans.max_name;
      input.placeholder = f.custom ? "" : f.name;
      input.value = f.object in fans ? fans[f.object] : f.custom;
      input.setAttribute("aria-label", f.name);
      input.onchange = function () {
        var v = input.value.trim();
        if (v === f.custom) delete fans[f.object]; else fans[f.object] = v;
        mark(row, f.object in fans);
      };
      if (f.object in fans) row.classList.add("changed");
      ctl.appendChild(input);
      row.appendChild(txt);
      row.appendChild(ctl);
      body.appendChild(row);
    });

    // Sensors, section by section, with the section's own switch first.
    body.appendChild(el("h4", "dsub", data.sensors.title));
    (data.sensors.sections || []).forEach(function (s) {
      body.appendChild(el("div", "dsec", s.title));
      if (s.switch) {
        var srow = el("div", "srow");
        var stxt = el("div", "txt");
        stxt.appendChild(el("div", "lbl", s.switch.label));
        var sctl = el("div", "ctl");
        var sval = s.switch.key in switches ? switches[s.switch.key] : s.switch.value;
        sctl.appendChild(switchCtl(s.switch.label, sval, function (on) {
          if (on === s.switch.value) delete switches[s.switch.key]; else switches[s.switch.key] = on;
          mark(srow, s.switch.key in switches);
        }));
        if (s.switch.key in switches) srow.classList.add("changed");
        srow.appendChild(stxt);
        srow.appendChild(sctl);
        body.appendChild(srow);
      }
      (s.rows || []).forEach(function (r) {
        var row = el("div", "srow");
        var txt = el("div", "txt");
        txt.appendChild(el("div", "lbl", r.name));
        if (r.detail) txt.appendChild(el("div", "desc", r.detail));
        var ctl = el("div", "ctl");
        if (r.role !== null && s.roles.length) {
          var sel = document.createElement("select");
          sel.setAttribute("aria-label", r.name);
          s.roles.forEach(function (label, i) {
            var op = el("option", "", label);
            op.value = String(i);
            sel.appendChild(op);
          });
          if (r.role < 0) {
            // A role the page does not offer: shown, never chosen.
            var held = el("option", "", r.held_role || "-");
            held.value = "-1";
            held.disabled = true;
            sel.appendChild(held);
          }
          sel.value = String(r.sensor in roles ? roles[r.sensor] : r.role);
          sel.onchange = function () {
            var v = +sel.value;
            if (v === r.role) delete roles[r.sensor]; else roles[r.sensor] = v;
            mark(row, r.sensor in roles || r.sensor in toggles);
          };
          ctl.appendChild(sel);
        }
        if (r.toggle) {
          var tval = r.sensor in toggles ? toggles[r.sensor] : r.toggle_value;
          ctl.appendChild(el("span", "unit", r.toggle === "invert" ? "Invert" : "Enabled"));
          ctl.appendChild(switchCtl(r.name, tval, function (on) {
            if (on === r.toggle_value) delete toggles[r.sensor]; else toggles[r.sensor] = on;
            mark(row, r.sensor in roles || r.sensor in toggles);
          }));
        }
        if (r.sensor in roles || r.sensor in toggles) row.classList.add("changed");
        row.appendChild(txt);
        row.appendChild(ctl);
        body.appendChild(row);
      });
    });
  }

  function load() {
    return request("api/devices").then(function (r) {
      if (r.status === 401) return window.helixAuthRefused(r);
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (j) {
      if (!j) return;
      data = j;
      render();
    }).catch(function () {
      msg("Could not load the fans and sensors from the printer.", "err");
    });
  }

  function send(path, body) {
    return request(path, body).then(function (r) {
      if (r.status === 401) { window.helixAuthRefused(r); return false; }
      return r.json().catch(function () { return {}; }).then(function (j) {
        if (r.status === 400) { msg("The printer did not accept " + (j.item || "these changes") + (j.error ? ": " + j.error : "") + ". Nothing was changed.", "err"); return false; }
        if (r.status === 409) { msg("Another printer is active now, so nothing was reverted.", "err"); return load().then(function () { return false; }); }
        if (r.status === 404) return load().then(function () { return false; });
        if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return false; }
        fans = {}; roles = {}; toggles = {}; switches = {};
        var skipped = (j && j.skipped) || [];
        var changed = (j && j.changed_on_device) || [];
        var notes = [];
        if (skipped.length) notes.push("Not found any more, so left alone: " + skipped.join(", ") + ".");
        if (changed.length) notes.push("Changed on the screen since, so left as the screen set it: " + changed.join(", ") + ".");
        msg(notes.length ? "Done. " + notes.join(" ") : "Fans and sensors saved", notes.length ? "warn" : "ok");
        return load().then(function () { return true; });
      });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
      return false;
    });
  }

  function apply() {
    var body = {};
    if (count(fans)) body.fans = fans;
    var sensors = {};
    if (count(roles)) sensors.roles = roles;
    if (count(toggles)) sensors.toggles = toggles;
    Object.keys(switches).forEach(function (k) { sensors[k] = switches[k]; });
    if (count(sensors)) body.sensors = sensors;
    return send("api/devices", body);
  }

  window.helixSettingsRegister({
    name: "Fans and sensors",
    dirty: dirty,
    canRevert: function () { return !!(data && data.can_revert); },
    apply: apply,
    revert: function () { return send("api/devices/revert", {}); },
    discard: function () { fans = {}; roles = {}; toggles = {}; switches = {}; msg(""); render(); }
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
