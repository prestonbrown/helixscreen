// SPDX-License-Identifier: GPL-3.0-or-later
// HelixScreen Web Setup: home layout editor.
// Layout editor design based on DIEHARDave's helixscreen-layout-editor
// (https://github.com/DIEHARDave/helixscreen-layout-editor, GPL-3.0).
//
// The page holds no widget catalog, grid table or size rules of its own: everything comes from
// GET api/layout. Positions and spans are tracks (half cells) throughout.
(function () {
  "use strict";

  var kLiveMs = 2500;
  var kBurstMs = 500;
  var kBurstSpanMs = 4000;
  var kPollMs = 1500;
  var kPollMaxMs = 45000;
  var kHistoryMax = 100;
  var kTokenKey = "helix_screen_token"; // shared with the screen-sharing page on this origin

  function $(id) { return document.getElementById(id); }
  function esc(s) {
    return String(s).replace(/[&<>"]/g, function (c) {
      return { "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;" }[c];
    });
  }

  // --- state ---------------------------------------------------------------------------
  var meta = null;          // last GET response
  var defs = {};            // widget id -> definition
  var S = { pages: [], main: 0, page: 0, sel: null, history: [], redo: [], baseline: "" };
  var geo = null;
  var busy = false;

  // --- auth and requests ---------------------------------------------------------------
  function loadToken() { try { return localStorage.getItem(kTokenKey) || ""; } catch (e) { return ""; } }
  function saveToken(t) { try { localStorage.setItem(kTokenKey, t); } catch (e) {} }
  var token = loadToken();

  function authHeaders(h) {
    h = h || {};
    if (token) h["X-Helix-Pair"] = token;
    return h;
  }
  function request(path, body) {
    if (body === undefined) {
      return fetch(path, { cache: "no-store", headers: authHeaders() });
    }
    return fetch(path, {
      method: "POST",
      headers: authHeaders({ "Content-Type": "application/json", "X-Helix-Touch": "1" }),
      body: JSON.stringify(body)
    });
  }
  function showPair(on) { $("pair").hidden = !on; }
  function showPin(on) {
    $("pin").hidden = !on;
    if (on) $("pin-code").focus();
  }
  // A 401 is an unpaired browser, or, with a screen lock PIN set on the printer, a paired
  // one that has not entered it lately. Resolves to null, so a caller's chain stops.
  function authRefused(r) {
    return r.json().catch(function () { return {}; }).then(function (j) {
      var pin = !!(j && j.reason === "pin_required");
      showPair(!pin);
      showPin(pin);
      return null;
    });
  }
  window.helixAuthRefused = authRefused;
  function fatal(text) {
    var f = $("fatal");
    f.hidden = !text;
    f.textContent = text || "";
  }

  $("pair-form").addEventListener("submit", function (ev) {
    ev.preventDefault();
    var code = $("pair-code").value.trim();
    request("../pair", { code: code }).then(function (r) {
      if (r.ok) {
        return r.json().then(function (j) {
          token = j.token || "";
          saveToken(token);
          $("pair-error").textContent = "";
          showPair(false);
          load();
        });
      }
      if (r.status === 429) {
        $("pair-error").textContent = "Too many tries. Wait a minute and try again.";
        return;
      }
      return r.json().catch(function () { return {}; }).then(function (j) {
        $("pair-error").textContent = j && j.reason === "code_not_shown"
          ? "Open Screen Sharing on the printer so the code is on its screen, then try again."
          : "That code did not match.";
      });
    }).catch(function () { $("pair-error").textContent = "Could not reach the printer."; });
  });

  $("pin-form").addEventListener("submit", function (ev) {
    ev.preventDefault();
    var pin = $("pin-code").value.trim();
    request("api/unlock", { pin: pin }).then(function (r) {
      $("pin-code").value = "";
      if (r.ok) {
        $("pin-error").textContent = "";
        showPin(false);
        load();
        return;
      }
      return r.json().catch(function () { return {}; }).then(function (j) {
        j = j || {};
        if (r.status === 429) {
          $("pin-error").textContent = "Too many wrong PINs. Wait " + (j.retry_after || 60) +
            " seconds and try again.";
        } else if (r.status === 401 && j.reason === "wrong_pin") {
          $("pin-error").textContent = "That PIN is not right.";
        } else if (r.status === 401) {
          showPin(false);
          showPair(true);
        } else {
          $("pin-error").textContent = "Enter the PIN as digits.";
        }
      });
    }).catch(function () { $("pin-error").textContent = "Could not reach the printer."; });
  });

  // --- messages ------------------------------------------------------------------------
  function msg(text, kind) {
    var d = document.createElement("div");
    d.className = "msg " + (kind || "");
    d.textContent = text;
    $("msgs").appendChild(d);
    return d;
  }
  function clearMsgs() { $("msgs").innerHTML = ""; }

  // --- widget catalog helpers ----------------------------------------------------------
  function baseId(id) { var i = String(id).indexOf(":"); return i < 0 ? id : id.slice(0, i); }
  function def(id) {
    return defs[id] || defs[baseId(id)] || {
      id: id, name: id, description: "", category: "", codepoint: "", colspan: 2, rowspan: 2,
      min_colspan: 1, min_rowspan: 1, max_colspan: 99, max_rowspan: 99, col_step: 1, row_step: 1,
      multi_instance: false, available: true, unavailable_hint: "", unknown: true
    };
  }
  function displayName(id) {
    var d = def(id);
    var inst = String(id).indexOf(":") >= 0 ? " " + String(id).slice(String(id).indexOf(":") + 1) : "";
    return d.name + inst;
  }
  // The codepoint arrives as hex text; a value that is not hex is shown as the character itself.
  function glyph(cp) {
    if (!cp) return "";
    if (/^[0-9a-fA-F]{3,6}$/.test(cp)) {
      var n = parseInt(cp, 16);
      if (n <= 0x10ffff) return String.fromCodePoint(n);
    }
    return cp;
  }

  // --- layout model --------------------------------------------------------------------
  function clone(o) { return JSON.parse(JSON.stringify(o)); }
  function num(v, d) { return typeof v === "number" && isFinite(v) ? Math.round(v) : d; }
  function normPages(pages) {
    return (pages || []).map(function (p) {
      var out = clone(p);
      out.widgets = (p.widgets || []).map(function (w) {
        var e = clone(w);
        e.enabled = w.enabled !== false;
        e.col = num(w.col, -1);
        e.row = num(w.row, -1);
        var d = def(w.id);
        e.colspan = num(w.colspan, d.colspan);
        e.rowspan = num(w.rowspan, d.rowspan);
        return e;
      });
      return out;
    });
  }
  function isPlaced(w) { return w.enabled && w.col >= 0 && w.row >= 0; }
  function curPage() { return S.pages[S.page]; }
  function overlaps(a, b) {
    return a.col < b.col + b.colspan && b.col < a.col + a.colspan &&
           a.row < b.row + b.rowspan && b.row < a.row + a.rowspan;
  }
  function gridDims() { return meta.grid; }

  // Reasons the device would move or shrink this tile, from the catalog's own limits.
  function problems(w, page) {
    var d = def(w.id), g = gridDims(), out = [];
    if (!isPlaced(w)) return out;
    if (w.col % d.col_step || w.row % d.row_step) out.push("position is not on its snap step");
    if (w.colspan % d.col_step || w.rowspan % d.row_step) out.push("size is not on its snap step");
    if (w.colspan < d.min_colspan || w.rowspan < d.min_rowspan)
      out.push("smaller than the minimum " + d.min_colspan + "x" + d.min_rowspan);
    if (w.colspan > d.max_colspan || w.rowspan > d.max_rowspan)
      out.push("larger than the maximum " + d.max_colspan + "x" + d.max_rowspan);
    if (w.col + w.colspan > g.cols || w.row + w.rowspan > g.rows) out.push("outside the grid");
    page.widgets.forEach(function (o) {
      if (o !== w && isPlaced(o) && overlaps(o, w)) out.push("overlaps " + displayName(o.id));
    });
    return out;
  }
  function countProblems() {
    var n = 0;
    S.pages.forEach(function (p) { p.widgets.forEach(function (w) { if (problems(w, p).length) n++; }); });
    return n;
  }

  function stateBody() {
    return { grid: { cols: meta.grid.cols, rows: meta.grid.rows }, main_page_index: S.main, pages: S.pages };
  }
  function signature(pages, main) {
    return main + "#" + pages.map(function (p) {
      return p.widgets.filter(isPlaced).map(function (w) {
        return [w.id, w.col, w.row, w.colspan, w.rowspan].join(",");
      }).sort().join("|");
    }).join("||");
  }
  function dirty() { return JSON.stringify(stateBody()) !== S.baseline; }

  // --- history -------------------------------------------------------------------------
  function snapshot() { return JSON.stringify({ pages: S.pages, main: S.main, page: S.page }); }
  // Every edit (tiles, pages, the main page, import) records the state before it.
  function pushHistory() {
    S.history.push(snapshot());
    if (S.history.length > kHistoryMax) S.history.shift();
    S.redo = [];
  }
  function restore(h) {
    S.pages = h.pages; S.main = h.main; S.page = Math.min(h.page, h.pages.length - 1);
    S.sel = null;
    render();
  }
  function undo() {
    if (!S.history.length) return;
    S.redo.push(snapshot());
    restore(JSON.parse(S.history.pop()));
  }
  function redo() {
    if (!S.redo.length) return;
    S.history.push(snapshot());
    restore(JSON.parse(S.redo.pop()));
  }

  // --- loading -------------------------------------------------------------------------
  function adoptLayout(layout) {
    S.pages = normPages(layout.pages);
    if (!S.pages.length) S.pages = [{ widgets: [] }];
    S.main = Math.max(0, Math.min(num(layout.main_page_index, 0), S.pages.length - 1));
    S.page = Math.min(S.page, S.pages.length - 1);
    S.sel = null;
    S.history = [];
    S.redo = [];
    S.baseline = JSON.stringify(stateBody());
  }
  function adoptMeta(j) {
    meta = j;
    defs = {};
    (j.widgets || []).forEach(function (w) { defs[w.id] = w; });
  }

  function load() {
    return request("api/layout").then(function (r) {
      if (r.status === 401) return authRefused(r);
      showPair(false);
      showPin(false);
      if (!r.ok) throw new Error("HTTP " + r.status);
      return r.json();
    }).then(function (j) {
      if (!j) return;
      fatal("");
      adoptMeta(j);
      adoptLayout(j.layout || { pages: [] });
      $("version").textContent = j.app_version ? "HelixScreen " + j.app_version : "";
      render();
      liveNow();
    }).catch(function () {
      fatal("Could not load the layout from the printer. Check that Screen Sharing is on, then reload.");
    });
  }

  // Refresh only the flags that change without the layout changing.
  function refreshFlags() {
    return request("api/layout").then(function (r) { return r.ok ? r.json() : null; }).then(function (j) {
      if (!j) return null;
      meta.can_revert = j.can_revert;
      meta.printing = j.printing;
      meta.edit_session_open = j.edit_session_open;
      renderToolbar();
      return j;
    }).catch(function () { return null; });
  }

  // --- apply / revert ------------------------------------------------------------------
  function setBusy(on) { busy = on; renderToolbar(); }

  function describeIds(ids) { return ids.map(displayName).join(", "); }

  function showResult(j, what) {
    clearMsgs();
    var any = false;
    [["moved", "Moved by the screen"], ["resized", "Resized by the screen"], ["dropped", "Dropped (no room)"]].forEach(function (k) {
      var ids = j[k[0]] || [];
      if (ids.length) { any = true; msg(k[1] + ": " + describeIds(ids) + ".", "warn"); }
    });
    msg(what + (any ? " Some widgets did not fit as placed." : " Every widget went where you put it."), any ? "warn" : "ok");
    flushWarn();
  }

  // A note that must survive the result message replacing the old ones.
  var pendingWarn = "";
  function flushWarn() { if (pendingWarn) msg(pendingWarn, "warn"); pendingWarn = ""; }

  function handleApplied(j, what) {
    if (j.layout) adoptLayout(j.layout);
    showResult(j, what);
    render();
    refreshFlags();
    liveBurst();
  }

  // Polls while the device reports apply_pending. Without that field it waits for the layout to
  // differ from what the screen had when the request was made.
  function pollUntil(preSig, started) {
    return new Promise(function (resolve) {
      (function tick() {
        request("api/layout").then(function (r) { return r.ok ? r.json() : null; }).then(function (j) {
          var timedOut = Date.now() - started > kPollMaxMs;
          if (j && j.layout) {
            var sig = signature(normPages(j.layout.pages), num(j.layout.main_page_index, 0));
            var settled = typeof j.apply_pending === "boolean" ? !j.apply_pending : sig !== preSig;
            if (settled || timedOut) { adoptMeta(j); return resolve({ settled: settled, changed: sig !== preSig, j: j }); }
          } else if (timedOut) {
            return resolve({ settled: false, changed: false, j: null });
          }
          setTimeout(tick, kPollMs);
        }).catch(function () { setTimeout(tick, kPollMs); });
      })();
    });
  }

  function post(path, body, what) {
    setBusy(true);
    clearMsgs();
    // What the screen had before this request: a held request that settled with this layout
    // unchanged did not run.
    var preSig = signature(normPages(JSON.parse(S.baseline).pages), JSON.parse(S.baseline).main_page_index);
    var sentSig = body && body.pages ? signature(normPages(body.pages), num(body.main_page_index, 0)) : "";
    return request(path, body).then(function (r) {
      if (r.status === 401) return authRefused(r);
      if (r.status === 409) { msg("Close the editor on the printer's screen first.", "err"); return null; }
      if (r.status === 404 && path.indexOf("revert") >= 0) { msg("There is nothing to revert.", "warn"); return null; }
      if (r.status === 403) { msg("The printer refused this request. Reload the page and pair again.", "err"); return null; }
      if (r.status === 413) { msg("This layout is too large for the printer to accept.", "err"); return null; }
      if (r.status === 503) { msg("The screen did not answer in time, so nothing was changed. Try again.", "err"); return null; }
      if (r.status === 400) {
        return r.json().catch(function () { return {}; }).then(function (j) {
          msg("The printer could not use this layout" + (j && j.error ? ": " + j.error : ".") , "err");
          return null;
        });
      }
      if (r.status === 202) {
        var note = msg("Waiting for the screen. A window on the printer is open; the change applies when it closes.", "warn");
        return pollUntil(preSig, Date.now()).then(function (res) {
          note.remove();
          if (res.j && res.j.layout) {
            adoptLayout(res.j.layout);
            render();
            var after = signature(normPages(res.j.layout.pages), num(res.j.layout.main_page_index, 0));
            if (!res.settled) {
              msg("The screen is still waiting. Showing the layout it has now.", "warn");
            } else if (!res.changed && sentSig !== preSig) {
              msg("The change was not applied (the screen's editor opened first). Showing the layout the screen has.", "warn");
            } else {
              msg(what + (sentSig && after !== sentSig ? " The screen adjusted some widgets; what you see is what it has." : ""),
                  sentSig && after !== sentSig ? "warn" : "ok");
            }
            flushWarn();
            refreshFlags();
            liveBurst();
          } else {
            msg("The screen did not answer. Try again.", "err");
          }
          return null;
        });
      }
      if (!r.ok) { msg("The printer answered " + r.status + ".", "err"); return null; }
      return r.json().then(function (j) { handleApplied(j, what); return j; });
    }).catch(function () {
      msg("Could not reach the printer.", "err");
    }).then(function (v) { setBusy(false); return v; });
  }

  function apply() {
    var bad = countProblems();
    pendingWarn = bad ? bad + " widget(s) were marked red; the screen decides where they end up." : "";
    post("api/layout", stateBody(), "Applied.");
  }
  function revert() { pendingWarn = ""; post("api/layout/revert", {}, "Reverted."); }

  // --- export / import -----------------------------------------------------------------
  function exportFile() {
    var doc = { schema: 1, grid: { cols: meta.grid.cols, rows: meta.grid.rows },
                main_page_index: S.main, pages: S.pages };
    var blob = new Blob([JSON.stringify(doc, null, 2)], { type: "application/json" });
    var a = document.createElement("a");
    a.href = URL.createObjectURL(blob);
    a.download = "helixscreen-layout-" + meta.grid.cols + "x" + meta.grid.rows + ".json";
    document.body.appendChild(a);
    a.click();
    a.remove();
    setTimeout(function () { URL.revokeObjectURL(a.href); }, 1000);
  }

  function gridKey(g) { return g && g.cols && g.rows ? g.cols + "x" + g.rows : ""; }

  function importFile(file) {
    var rd = new FileReader();
    rd.onload = function () {
      var doc;
      try { doc = JSON.parse(String(rd.result)); } catch (e) { doc = null; }
      clearMsgs();
      if (!doc || !Array.isArray(doc.pages)) { msg("That file is not a HelixScreen layout.", "err"); return; }
      if (doc.grid && typeof doc.grid === "string") {
        var m = /^(\d+)x(\d+)$/.exec(doc.grid);
        doc.grid = m ? { cols: +m[1], rows: +m[2] } : null;
      }
      if (doc.grid && gridKey(doc.grid) !== gridKey(meta.grid)) {
        // A layout for another grid cannot be drawn here. The screen ports it on apply.
        if (!window.confirm("This layout was made for a " + gridKey(doc.grid) + " grid and this screen is " +
            gridKey(meta.grid) + ". The screen will fit it to its own grid. Apply it now?")) return;
        post("api/layout", { grid: doc.grid, main_page_index: num(doc.main_page_index, 0), pages: doc.pages },
             "Imported and fitted to this screen.");
        return;
      }
      pushHistory();
      S.pages = normPages(doc.pages);
      if (!S.pages.length) S.pages = [{ widgets: [] }];
      S.main = Math.max(0, Math.min(num(doc.main_page_index, 0), S.pages.length - 1));
      S.page = 0;
      S.sel = null;
      render();
      msg("Layout loaded from the file. Press Apply to send it to the screen.", "ok");
      var n = countProblems();
      if (n) msg(n + " widget(s) are marked red; the screen would move or shrink them.", "warn");
    };
    rd.readAsText(file);
  }

  // --- geometry ------------------------------------------------------------------------
  // The screen size comes from the device. The navigation bar and the grid's content box are
  // drawn from optional screen.nav and screen.content fields when the device sends them, and
  // from proportions otherwise.
  function computeGeo() {
    var sc = meta.screen, g = meta.grid;
    var stage = $("stage");
    var availW = Math.max(200, stage.clientWidth - 8);
    var availH = Math.max(150, stage.clientHeight - 8);
    var zoom = Math.min(availW / sc.w, availH / sc.h);
    var portrait = sc.w / sc.h < 0.8;
    var c = sc.content;
    // A missing or zero nav_w falls back to the room the content box leaves, then to proportion.
    var nav = num(sc.nav_w, 0) > 0 ? num(sc.nav_w, 0) : num(sc.nav, 0);
    if (nav <= 0 && c && c.w && c.h) nav = portrait ? sc.h - (c.y + c.h) : c.x;
    if (nav <= 0) nav = Math.round(Math.min(sc.w, sc.h) * 0.22);
    if (!c || !c.w || !c.h) {
      var padX = Math.round(sc.w * 0.02), padY = Math.round(sc.h * 0.03);
      c = portrait
        ? { x: padX, y: padY, w: sc.w - 2 * padX, h: sc.h - nav - 2 * padY }
        : { x: nav + padX, y: padY, w: sc.w - nav - 2 * padX, h: sc.h - 2 * padY };
    }
    geo = { zoom: zoom, portrait: portrait, nav: nav, c: c,
            tw: c.w * zoom / g.cols, th: c.h * zoom / g.rows };
  }

  // --- rendering -----------------------------------------------------------------------
  function render() {
    if (!meta) return;
    renderToolbar();
    renderPages();
    renderPalette();
    renderGrid();
    renderInspector();
    $("live").style.aspectRatio = meta.screen.w + " / " + meta.screen.h;
  }

  function renderToolbar() {
    if (!meta) return;
    $("btnApply").disabled = busy || !dirty() || !!meta.edit_session_open;
    $("btnUndo").disabled = busy || !S.history.length;
    $("btnRedo").disabled = busy || !S.redo.length;
    $("btnRevert").disabled = busy || !meta.can_revert;
    $("printing").hidden = !meta.printing;
    $("editing").hidden = !meta.edit_session_open;
  }

  function renderPages() {
    var el = $("pages");
    el.innerHTML = "";
    S.pages.forEach(function (p, i) {
      var b = document.createElement("button");
      b.className = "pagebtn" + (i === S.page ? " active" : "");
      b.innerHTML = "Page " + (i + 1) + (i === S.main ? ' <span class="star" title="Main page">&#9733;</span>' : "");
      b.onclick = function () { S.page = i; S.sel = null; render(); };
      el.appendChild(b);
    });
    var tools = document.createElement("span");
    tools.className = "pagetools";
    function tool(label, title, enabled, fn) {
      var b = document.createElement("button");
      b.textContent = label; b.title = title; b.disabled = !enabled; b.onclick = fn;
      tools.appendChild(b);
    }
    tool("+", "Add a page", true, function () {
      pushHistory(); S.pages.push({ widgets: [] }); S.page = S.pages.length - 1; S.sel = null; render();
    });
    tool("Main", "Make this the main page", S.page !== S.main, function () {
      pushHistory(); S.main = S.page; render();
    });
    tool("←", "Move this page earlier", S.page > 0, function () { movePage(-1); });
    tool("→", "Move this page later", S.page < S.pages.length - 1, function () { movePage(1); });
    tool("Remove", "Remove this page", S.pages.length > 1, function () {
      var n = S.pages[S.page].widgets.filter(isPlaced).length;
      if (n && !window.confirm("Remove this page and its " + n + " widget(s)?")) return;
      pushHistory();
      S.pages.splice(S.page, 1);
      if (S.main === S.page) S.main = 0; else if (S.main > S.page) S.main--;
      S.page = Math.min(S.page, S.pages.length - 1);
      S.sel = null;
      render();
    });
    el.appendChild(tools);
  }

  function movePage(d) {
    var a = S.page, b = a + d;
    pushHistory();
    var t = S.pages[a]; S.pages[a] = S.pages[b]; S.pages[b] = t;
    if (S.main === a) S.main = b; else if (S.main === b) S.main = a;
    S.page = b;
    render();
  }

  function renderPalette() {
    var el = $("paletteList");
    el.innerHTML = "";
    var placedIds = {};
    S.pages.forEach(function (p) { p.widgets.forEach(function (w) { if (isPlaced(w)) placedIds[w.id] = true; }); });
    var cats = meta.categories || [];
    var byCat = {};
    (meta.widgets || []).forEach(function (w) { (byCat[w.category] = byCat[w.category] || []).push(w); });
    var order = cats.map(function (c) { return c.id; });
    Object.keys(byCat).forEach(function (k) { if (order.indexOf(k) < 0) order.push(k); });
    order.forEach(function (cid) {
      var list = byCat[cid];
      if (!list || !list.length) return;
      var cat = cats.filter(function (c) { return c.id === cid; })[0];
      var h = document.createElement("div");
      h.className = "pal-cat";
      h.textContent = cat ? cat.name : cid;
      el.appendChild(h);
      list.forEach(function (w) {
        var used = !w.multi_instance && placedIds[w.id];
        var b = document.createElement("button");
        b.className = "pal-item" + (w.available ? "" : " gated") + (used ? " used" : "");
        b.disabled = !!used;
        b.title = [w.description, w.available ? "" : w.unavailable_hint, used ? "Already on a page." : ""]
          .filter(Boolean).join("\n");
        b.innerHTML = '<span class="ic">' + esc(glyph(w.codepoint)) + '</span><span class="nm">' + esc(w.name) +
          '</span><span class="tag">' + (w.available ? "" : "n/a") + "</span>";
        b.onclick = function () { addWidget(w.id); };
        el.appendChild(b);
      });
    });
  }

  function renderGrid() {
    computeGeo();
    var sc = meta.screen, g = meta.grid, z = geo.zoom;
    var panel = $("panel"), grid = $("grid"), nav = $("navbar");
    panel.style.width = sc.w * z + "px";
    panel.style.height = sc.h * z + "px";

    var navPx = geo.nav * z;
    nav.style.cssText = "";
    if (geo.portrait) {
      Object.assign(nav.style, { left: "0", right: "0", bottom: "0", height: navPx + "px", flexDirection: "row" });
    } else {
      Object.assign(nav.style, { left: "0", top: "0", bottom: "0", width: navPx + "px", flexDirection: "column" });
    }
    nav.innerHTML = "";
    var dot = Math.max(8, Math.min(navPx * 0.5, 22));
    for (var i = 0; i < 5; i++) {
      var d = document.createElement("div");
      d.className = "navdot" + (i === 0 ? " active" : "");
      d.style.width = d.style.height = dot + "px";
      nav.appendChild(d);
    }

    grid.style.left = geo.c.x * z + "px";
    grid.style.top = geo.c.y * z + "px";
    grid.style.width = geo.c.w * z + "px";
    grid.style.height = geo.c.h * z + "px";
    grid.innerHTML = "";
    for (var c = 1; c < g.cols; c++) {
      var lv = document.createElement("div");
      lv.className = "track-line" + (c % 2 ? "" : " cell");
      Object.assign(lv.style, { left: c * geo.tw + "px", top: "0", width: "1px", height: "100%" });
      grid.appendChild(lv);
    }
    for (var r = 1; r < g.rows; r++) {
      var lh = document.createElement("div");
      lh.className = "track-line" + (r % 2 ? "" : " cell");
      Object.assign(lh.style, { top: r * geo.th + "px", left: "0", height: "1px", width: "100%" });
      grid.appendChild(lh);
    }
    var page = curPage();
    var placed = 0;
    page.widgets.forEach(function (w) { if (isPlaced(w)) { placed++; grid.appendChild(makeTile(w, page)); } });
    $("gridInfo").textContent = sc.w + "x" + sc.h + ", grid " + g.cols + "x" + g.rows + " tracks (" +
      g.cols / 2 + "x" + g.rows / 2 + " cells), " + placed + " widget" + (placed === 1 ? "" : "s") +
      " on this page. Red tiles are ones the screen would move or shrink.";
  }

  var kGap = 3;
  function tileStyle(el, w) {
    Object.assign(el.style, {
      left: w.col * geo.tw + kGap / 2 + "px", top: w.row * geo.th + kGap / 2 + "px",
      width: w.colspan * geo.tw - kGap + "px", height: w.rowspan * geo.th - kGap + "px"
    });
  }

  function makeTile(w, page) {
    var d = def(w.id), el = document.createElement("div");
    var pr = problems(w, page);
    el.className = "tile" + (S.sel === w.id ? " sel" : "") + (d.available ? "" : " gated") + (pr.length ? " invalid" : "");
    el.dataset.id = w.id;
    var fs = Math.max(9, Math.min(13, geo.th * 0.9));
    el.style.fontSize = fs + "px";
    var icSize = Math.max(12, Math.min(geo.tw * w.colspan, geo.th * w.rowspan) * 0.4);
    var showName = geo.th * w.rowspan > icSize + fs * 1.6;
    el.innerHTML = '<div class="ic" style="font-size:' + icSize + 'px">' + esc(glyph(d.codepoint)) + "</div>" +
      (showName ? '<div class="nm">' + esc(displayName(w.id)) + "</div>" : "") +
      '<div class="sz">' + w.colspan + "x" + w.rowspan + '</div><div class="handle"></div>';
    el.title = [displayName(w.id), d.available ? "" : d.unavailable_hint || "Not available on this printer.", pr.join("; ")]
      .filter(Boolean).join("\n");
    tileStyle(el, w);
    el.addEventListener("pointerdown", function (e) {
      startDrag(e, w, el, e.target.classList.contains("handle"));
    });
    return el;
  }

  function renderInspector() {
    var el = $("inspector");
    var w = S.sel && curPage().widgets.filter(function (x) { return x.id === S.sel && isPlaced(x); })[0];
    if (!w) {
      el.innerHTML = '<h2>Selected widget</h2><div class="dim">Click a tile to edit it. Drag to move, drag the corner to resize, ' +
        "click a widget in the list to add it.</div>";
      return;
    }
    var d = def(w.id), pr = problems(w, curPage());
    el.innerHTML = '<h2>Selected widget</h2><div class="name">' + esc(displayName(w.id)) + "</div>" +
      '<div class="dim">' + esc(d.description || "") + "</div>" +
      '<div class="row"><label>Position</label><input id="inCol" type="number" step="' + d.col_step + '" min="0"> ' +
      '<input id="inRow" type="number" step="' + d.row_step + '" min="0"></div>' +
      '<div class="row"><label>Size</label><input id="inCs" type="number" step="' + d.col_step + '"> ' +
      '<input id="inRs" type="number" step="' + d.row_step + '"></div>' +
      '<div class="dim">Tracks: min ' + d.min_colspan + "x" + d.min_rowspan + ", max " +
      Math.min(d.max_colspan, meta.grid.cols) + "x" + Math.min(d.max_rowspan, meta.grid.rows) + "</div>" +
      (d.available ? "" : '<div class="why">' + esc(d.unavailable_hint || "Not available on this printer.") + "</div>") +
      (pr.length ? '<div class="why">The screen would change this: ' + esc(pr.join("; ")) + ".</div>" : "") +
      '<div class="row"><button id="btnRemove">Remove</button></div>';
    $("inCol").value = w.col; $("inRow").value = w.row; $("inCs").value = w.colspan; $("inRs").value = w.rowspan;
    function fromInputs() {
      var cand = { col: +$("inCol").value, row: +$("inRow").value, colspan: +$("inCs").value, rowspan: +$("inRs").value };
      cand = fitCandidate(w, cand);
      if (!cand) { renderInspector(); return; }
      if (cand.col !== w.col || cand.row !== w.row || cand.colspan !== w.colspan || cand.rowspan !== w.rowspan) {
        pushHistory();
        Object.assign(w, cand);
      }
      render();
    }
    ["inCol", "inRow", "inCs", "inRs"].forEach(function (id) { $(id).onchange = fromInputs; });
    $("btnRemove").onclick = function () { removeWidget(w); };
  }

  // --- editing -------------------------------------------------------------------------
  function snapTo(v, step) { return Math.round(v / step) * step; }

  // Snaps and clamps a candidate box for w; null when it would overlap another widget.
  function fitCandidate(w, c) {
    var d = def(w.id), g = gridDims();
    var cs = Math.max(Math.max(d.min_colspan, d.col_step), Math.min(snapTo(c.colspan, d.col_step), d.max_colspan, g.cols));
    var rs = Math.max(Math.max(d.min_rowspan, d.row_step), Math.min(snapTo(c.rowspan, d.row_step), d.max_rowspan, g.rows));
    var col = Math.max(0, Math.min(snapTo(c.col, d.col_step), g.cols - cs));
    var row = Math.max(0, Math.min(snapTo(c.row, d.row_step), g.rows - rs));
    var out = { col: col, row: row, colspan: cs, rowspan: rs };
    var clash = curPage().widgets.some(function (o) { return o !== w && isPlaced(o) && overlaps(o, out); });
    return clash ? null : out;
  }

  var drag = null;
  function startDrag(e, w, el, resize) {
    e.preventDefault();
    el.setPointerCapture(e.pointerId);
    if (S.sel !== w.id) {
      S.sel = w.id;
      document.querySelectorAll(".tile.sel").forEach(function (t) { t.classList.remove("sel"); });
      el.classList.add("sel");
      renderInspector();
    }
    drag = { w: w, el: el, resize: resize, x0: e.clientX, y0: e.clientY,
             orig: { col: w.col, row: w.row, colspan: w.colspan, rowspan: w.rowspan }, cand: null };
    el.onpointermove = onDrag;
    el.onpointerup = endDrag;
    el.onpointercancel = endDrag;
  }
  function dragCandidate(e) {
    var dc = Math.round((e.clientX - drag.x0) / geo.tw), dr = Math.round((e.clientY - drag.y0) / geo.th);
    var o = drag.orig;
    var raw = drag.resize
      ? { col: o.col, row: o.row, colspan: o.colspan + dc, rowspan: o.rowspan + dr }
      : { col: o.col + dc, row: o.row + dr, colspan: o.colspan, rowspan: o.rowspan };
    if (drag.resize) {
      var g = gridDims();
      raw.colspan = Math.min(raw.colspan, g.cols - o.col);
      raw.rowspan = Math.min(raw.rowspan, g.rows - o.row);
    }
    return raw;
  }
  function onDrag(e) {
    if (!drag) return;
    var cand = fitCandidate(drag.w, dragCandidate(e));
    var show = cand || dragCandidate(e);
    tileStyle(drag.el, { col: Math.max(0, show.col), row: Math.max(0, show.row), colspan: show.colspan, rowspan: show.rowspan });
    drag.el.classList.toggle("invalid", !cand);
    if (cand) drag.el.querySelector(".sz").textContent = cand.colspan + "x" + cand.rowspan;
    drag.cand = cand;
  }
  function endDrag() {
    if (!drag) return;
    var w = drag.w, c = drag.cand, o = drag.orig;
    if (c && (c.col !== o.col || c.row !== o.row || c.colspan !== o.colspan || c.rowspan !== o.rowspan)) {
      pushHistory();
      Object.assign(w, c);
    }
    drag = null;
    render();
  }

  function findSpot(page, cs, rs, d) {
    var g = gridDims();
    for (var r = 0; r + rs <= g.rows; r += d.row_step) {
      for (var c = 0; c + cs <= g.cols; c += d.col_step) {
        var t = { col: c, row: r, colspan: cs, rowspan: rs };
        if (!page.widgets.some(function (o) { return isPlaced(o) && overlaps(o, t); })) return t;
      }
    }
    return null;
  }

  function nextInstanceId(base) {
    var used = {};
    S.pages.forEach(function (p) { p.widgets.forEach(function (w) { used[w.id] = true; }); });
    if (!used[base]) return base;
    for (var n = 2; ; n++) if (!used[base + ":" + n]) return base + ":" + n;
  }

  function addWidget(id) {
    var d = def(id), page = curPage();
    var spot = findSpot(page, d.colspan, d.rowspan, d) ||
               findSpot(page, Math.max(d.min_colspan, d.col_step), Math.max(d.min_rowspan, d.row_step), d);
    if (!spot) { msg("There is no free space for " + d.name + " on this page.", "warn"); return; }
    pushHistory();
    var newId = d.multi_instance ? nextInstanceId(id) : id;
    // A switched-off entry for this widget is re-enabled in its new place, keeping its config.
    var config;
    S.pages.forEach(function (p) {
      p.widgets = p.widgets.filter(function (w) {
        var old = w.id === newId && !isPlaced(w);
        if (old && w.config !== undefined && config === undefined) config = w.config;
        return !old;
      });
    });
    var entry = { id: newId, enabled: true, col: spot.col, row: spot.row, colspan: spot.colspan, rowspan: spot.rowspan };
    if (config !== undefined) entry.config = config;
    page.widgets.push(entry);
    S.sel = newId;
    render();
  }

  function removeWidget(w) {
    pushHistory();
    var page = curPage();
    // The device appends any registry widget a page does not mention, so a known widget is
    // switched off in place rather than omitted. A numbered instance is simply dropped.
    if (!def(w.id).unknown && String(w.id).indexOf(":") < 0) {
      w.enabled = false; w.col = -1; w.row = -1;
    } else {
      page.widgets = page.widgets.filter(function (x) { return x !== w; });
    }
    S.sel = null;
    render();
  }

  // --- live view -----------------------------------------------------------------------
  // One snapshot request at a time, one timer, so replies arrive in order. The server numbers
  // frames in X-Frame-Generation; the page only asks whether the number differs from the last one
  // (it restarts with the app), to know when an apply has reached the picture.
  var liveTimer = null, liveBusy = false, liveFast = false, liveUrl = "";
  var liveGen = -1, burstUntil = 0, burstGen = -1;

  function liveSchedule(ms) {
    clearTimeout(liveTimer);
    liveTimer = setTimeout(liveTick, ms);
  }
  function liveDelay() {
    if (Date.now() < burstUntil && liveGen === burstGen) return kBurstMs;
    burstUntil = 0;
    return kLiveMs;
  }
  function liveNow() { if (liveBusy) liveFast = true; else liveSchedule(0); }
  // After an apply the screen needs a moment to repaint: poll quickly until the frame changes.
  function liveBurst() {
    burstUntil = Date.now() + kBurstSpanMs;
    burstGen = liveGen;
    liveNow();
  }

  function showFrame(blob, gen) {
    if (liveUrl) URL.revokeObjectURL(liveUrl);
    liveUrl = URL.createObjectURL(blob);
    $("liveImg").src = liveUrl;
    if (!$("zoom").hidden) $("zoomImg").src = liveUrl;
    $("liveImg").style.display = "block";
    $("liveNote").style.display = "none";
    liveGen = gen;
  }

  function liveTick() {
    if (liveBusy) return;
    if (document.hidden || !meta) { liveSchedule(kLiveMs); return; }
    liveBusy = true;
    // viewer=1 marks a person watching, which keeps the printer's screen awake.
    fetch("../snapshot.jpg?viewer=1&t=" + Date.now(), { cache: "no-store", headers: authHeaders() }).then(function (r) {
      if (!r.ok) throw new Error("HTTP " + r.status);
      var h = r.headers.get("X-Frame-Generation");
      var gen = h === null || isNaN(+h) ? -1 : +h;
      return r.blob().then(function (b) { return { b: b, gen: gen }; });
    }).then(function (f) {
      showFrame(f.b, f.gen);
    }).catch(function () {
      $("liveImg").style.display = "none";
      $("liveNote").style.display = "block";
    }).then(function () {
      liveBusy = false;
      var fast = liveFast;
      liveFast = false;
      liveSchedule(fast ? 0 : liveDelay());
    });
  }
  document.addEventListener("visibilitychange", function () { if (!document.hidden) liveNow(); });

  // --- wiring --------------------------------------------------------------------------
  $("liveImg").onclick = function () { if (!$("liveImg").src) return; $("zoomImg").src = $("liveImg").src; $("zoom").hidden = false; };
  $("zoom").onclick = function () { $("zoom").hidden = true; };
  $("btnApply").onclick = apply;
  $("btnRevert").onclick = revert;
  $("btnUndo").onclick = undo;
  $("btnRedo").onclick = redo;
  $("btnExport").onclick = function () { if (meta) exportFile(); };
  $("btnImport").onclick = function () { if (meta) $("fileIn").click(); };
  $("fileIn").onchange = function () {
    if (this.files && this.files[0]) importFile(this.files[0]);
    this.value = "";
  };

  document.addEventListener("keydown", function (e) {
    var t = e.target && e.target.tagName;
    if (t === "INPUT" || t === "SELECT" || t === "TEXTAREA") return;
    if ((e.ctrlKey || e.metaKey) && (e.key === "z" || e.key === "Z") && !e.shiftKey) {
      e.preventDefault();
      undo();
    } else if ((e.ctrlKey || e.metaKey) && (e.key === "y" || e.key === "Y" || ((e.key === "z" || e.key === "Z") && e.shiftKey))) {
      e.preventDefault();
      redo();
    } else if (e.key === "Escape" && !$("zoom").hidden) {
      $("zoom").hidden = true;
    } else if ((e.key === "Delete" || e.key === "Backspace") && S.sel && meta) {
      var w = curPage().widgets.filter(function (x) { return x.id === S.sel && isPlaced(x); })[0];
      if (w) { e.preventDefault(); removeWidget(w); }
    }
  });

  window.addEventListener("resize", function () { if (meta) renderGrid(); });
  window.addEventListener("beforeunload", function (e) {
    if (meta && dirty()) { e.preventDefault(); e.returnValue = ""; }
  });

  load();
})();
