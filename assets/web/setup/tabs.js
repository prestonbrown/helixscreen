// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: the tab bar. Each tab is a button #tabBtn<Name> in #tabs, its
// body #tab<Name> and, when it has one, a toolbar #<name>Tools in the header. Showing a
// tab hides the others and fires "helix-setup-tab" on window with the tab's lowercase
// name in event.detail; each tab's module loads itself from that event.
(function () {
  "use strict";

  var kTabKey = "helix_setup_tab";

  function tabs() {
    return Array.prototype.map.call(document.querySelectorAll("#tabs .tab"), function (b) {
      var name = b.id.replace(/^tabBtn/, "");
      return { button: b, name: name.toLowerCase(),
               body: document.getElementById("tab" + name),
               tools: document.getElementById(name.charAt(0).toLowerCase() + name.slice(1) + "Tools") };
    });
  }

  function showTab(name) {
    var all = tabs();
    if (!all.some(function (t) { return t.name === name; })) name = all[0].name;
    all.forEach(function (t) {
      var on = t.name === name;
      t.button.classList.toggle("active", on);
      t.button.setAttribute("aria-selected", String(on));
      if (t.body) t.body.hidden = !on;
      if (t.tools) t.tools.hidden = !on;
    });
    try { localStorage.setItem(kTabKey, name); } catch (e) {}
    // A tab that sizes itself from its body has no size while hidden.
    window.dispatchEvent(new Event("resize"));
    window.dispatchEvent(new CustomEvent("helix-setup-tab", { detail: name }));
  }
  window.helixShowTab = showTab;

  tabs().forEach(function (t) {
    t.button.addEventListener("click", function () { showTab(t.name); });
  });

  // After every module's script has run and registered for the event.
  document.addEventListener("DOMContentLoaded", function () {
    var saved = "";
    try { saved = localStorage.getItem(kTabKey) || ""; } catch (e) {}
    showTab(saved || "layout");
  });
})();
