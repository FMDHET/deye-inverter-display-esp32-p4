
/* ---------------- Farbschema-Umschalter ---------------- */
(function () {
  var btns = document.querySelectorAll(".theme button");

  /* ?theme=light|dark ueberstimmt die gespeicherte Wahl (Skript im <head>).
   * Die Markierung las aber nur localStorage -- die Seite stand dann dunkel
   * da, waehrend "Hell" hervorgehoben war. Sie zeigt jetzt, was wirklich
   * gilt, und sagt im Tooltip dazu, dass es aus der URL kommt. */
  function urlOverride() {
    try {
      var q = new URLSearchParams(location.search).get("theme");
      return (q === "light" || q === "dark") ? q : null;
    } catch (e) { return null; }
  }

  function mark() {
    var forced = urlOverride(), cur = forced;
    if (!cur) { try { cur = localStorage.getItem("theme") || "auto"; } catch (e) { cur = "auto"; } }
    btns.forEach(function (b) {
      var on = b.dataset.themeSet === cur;
      b.classList.toggle("on", on);
      if (on && forced) b.title = "Durch ?theme=" + forced + " in der URL erzwungen";
      else b.removeAttribute("title");
    });
  }

  btns.forEach(function (b) {
    b.addEventListener("click", function () {
      var v = b.dataset.themeSet;
      try { v === "auto" ? localStorage.removeItem("theme") : localStorage.setItem("theme", v); } catch (e) {}
      if (v === "auto") document.documentElement.removeAttribute("data-theme");
      else document.documentElement.setAttribute("data-theme", v);
      /* Den URL-Parameter dabei entfernen, sonst ueberstimmt er die gerade
       * getroffene Wahl beim naechsten Laden wieder -- und der Nutzer klickt
       * ein zweites Mal auf denselben Knopf. */
      try {
        if (urlOverride()) {
          var u = new URL(location.href);
          u.searchParams.delete("theme");
          history.replaceState(null, "", u);
        }
      } catch (e) {}
      mark();
    });
  });
  mark();
})();

/* ---------------- Fronius-Zaehler (Deye als Erzeuger) ----------------
 * Pollt /api/frm nur, solange der Tab sichtbar ist (vier Sockets am :80-Server).
 * Leistung im Vorzeichen des Zaehlers: + = der Deye bezieht, - = er liefert. */
(function () {
  var timer = null, loaded = false;
  function $(id) { return document.getElementById(id); }
  function num(x, d) { return Number(x).toLocaleString("de-DE", { minimumFractionDigits: d, maximumFractionDigits: d }); }
  function tile(id, val, foot, cls) {
    var t = $(id);
    t.querySelector(".val").textContent = val;
    t.querySelector(".val").className = "val" + (cls ? " " + cls : "");
    t.querySelector(".foot").textContent = foot || "";
  }
  function render(d) {
    var st = $("frmState"), txt, cls;
    if (!d.en)              { txt = "aus"; cls = ""; }
    else if (!d.listening)  { txt = "Port " + d.port + " nicht belegt"; cls = "bad"; }
    else if (!d.fresh)      { txt = "schweigt \u2014 keine aktuellen Deye-Werte"; cls = "bad"; }
    else if (!d.req || d.age > 30000) { txt = "wartet auf den Fronius"; cls = "hot"; }
    else                    { txt = "Fronius fragt ab"; cls = "ok"; }
    st.textContent = txt; st.className = "pill" + (cls ? " " + cls : "");

    var on = d.en && d.fresh;
    tile("frmTP", on ? num(d.total, 0) + " W" : "\u2013",
         on ? "L1 " + num(d.p[0], 0) + " \u00b7 L2 " + num(d.p[1], 0) + " \u00b7 L3 " + num(d.p[2], 0) : "",
         on ? (d.total < 0 ? "neg" : (d.total > 0 ? "pos" : "")) : "");
    tile("frmTI", num(d.imp_kwh, 2) + " kWh", "");
    tile("frmTE", num(d.exp_kwh, 2) + " kWh", "");
    tile("frmTR", num(d.req, 0),
         d.req ? "vor " + Math.round(d.age / 1000) + " s" + (d.client ? " \u00b7 " + d.client : "") +
                 (d.ex ? " \u00b7 " + d.ex + " Exc." : "") + (d.silent ? " \u00b7 " + d.silent + " stumm" : "") : "");

    $("frmPort").textContent = "Port " + d.port + " (TCP-Bridge)";
    $("frmPort2").textContent = d.port;
    $("frmUnit2").textContent = d.unit;
    $("frmIp").textContent = location.hostname;
    if (!loaded) {            /* Formular nur einmal fuellen, sonst ueberschreibt das Polling die Eingabe */
      loaded = true;
      $("frmEn").checked = !!d.en;
      $("frmUnit").value = String(d.unit);
      $("frmSn").value = d.sn;
      $("frmSnt").value = d.snt;
      if ($("frmUnit").value !== String(d.unit)) {
        var o = document.createElement("option"); o.textContent = d.unit; $("frmUnit").appendChild(o);
        $("frmUnit").value = String(d.unit);
      }
    }
  }
  function poll() {
    fetch("/api/frm", { cache: "no-store" }).then(function (r) { return r.json(); })
      .then(render).catch(function () {
        var st = $("frmState"); st.textContent = "keine Verbindung zum Display"; st.className = "pill bad";
      });
  }
  $("frmSave").addEventListener("click", function () {
    var m = $("frmMsg");
    m.textContent = "speichert\u2026";
    fetch("/api/frm/set?en=" + ($("frmEn").checked ? 1 : 0) + "&unit=" + encodeURIComponent($("frmUnit").value) +
          "&sn=" + encodeURIComponent($("frmSn").value.trim()) + "&snt=" + encodeURIComponent($("frmSnt").value.trim()),
          { method: "POST", cache: "no-store" })
      .then(function (r) {
        if (r.status === 401) throw new Error("Anmeldung n\u00f6tig");
        return r.json();
      })
      .then(function (j) {
        if (!j.ok) throw new Error(j.err || "abgelehnt");
        m.textContent = "gespeichert"; render(j.st);
      })
      .catch(function (e) { m.textContent = "Fehler: " + e.message; });
  });
  window.frmSubVisible = function (visible) {
    if (visible && !timer) { poll(); timer = setInterval(poll, 2000); }
    if (!visible && timer) { clearInterval(timer); timer = null; }
  };
  if (window.matchMedia && matchMedia("(max-width:640px)").matches) $("frmHow").open = false;
  else $("frmHow").open = true;
})();

/* ---------------- Deye-Bridge (Modbus TCP -> RS485) ----------------
 * Pollt /api/gw nur, solange die Unterkarte sichtbar ist. */
(function () {
  var timer = null, loaded = false, last = null;
  function $(id) { return document.getElementById(id); }
  function num(x) { return Number(x).toLocaleString("de-DE"); }
  function tile(id, val, foot, cls) {
    var t = $(id);
    t.querySelector(".val").textContent = val;
    t.querySelector(".val").className = "val" + (cls ? " " + cls : "");
    t.querySelector(".foot").textContent = foot || "";
  }
  var BUS = ["A", "B"];
  function busOk(b) { return b.en && b.role === 0; }
  function bridged(d) {
    var out = [];
    d.bus.forEach(function (b, i) { if (b.gw) out.push(i); });
    return out;
  }
  function buildBuses(d) {
    var box = $("gwBuses");
    box.textContent = "";
    d.bus.forEach(function (b, i) {
      var sp = document.createElement("span"); sp.className = "sw";
      var cb = document.createElement("input"); cb.type = "checkbox"; cb.id = "gwBus" + i;
      cb.checked = !!(d.mask & (1 << i));
      var lb = document.createElement("label"); lb.htmlFor = cb.id;
      lb.style.fontSize = "13px"; lb.style.color = "var(--fg)";
      lb.textContent = "Bus " + BUS[i] + " — " +
        (!b.en ? "aus" : (b.role === 0 ? "Master, Slave-ID " + b.id + ", " + b.baud + " Bd"
                                       : "Slave (Zähler für den Deye), nicht brückbar"));
      if (!busOk(b)) { cb.disabled = true; lb.style.color = "var(--mut)"; }
      sp.appendChild(cb); sp.appendChild(lb); box.appendChild(sp);
    });
  }
  function render(d) {
    last = d;
    var on = bridged(d);
    var st = $("gwState"), txt, cls;
    if (!d.en)              { txt = "aus"; cls = ""; }
    else if (!d.listening)  { txt = "Port " + d.port + " nicht belegt"; cls = "bad"; }
    else if (!on.length)    { txt = "kein Bus gebrückt (Master nötig)"; cls = "bad"; }
    else if (d.clients)     { txt = "aktiv · Bus " + on.map(function (i) { return BUS[i]; }).join("+"); cls = "ok"; }
    else                    { txt = "bereit · Bus " + on.map(function (i) { return BUS[i]; }).join("+"); cls = "hot"; }
    st.textContent = txt; st.className = "pill" + (cls ? " " + cls : "");

    tile("gwTC", d.clients + " / " + d.maxcl, "Port " + d.port);
    tile("gwTO", num(d.ok), "Anfragen an den Deye");
    tile("gwTE", num(d.err), d.err ? "Ausnahme 0x0A/0x0B" : "", d.err ? "pos" : "");
    tile("gwTR", num(d.rej),
         d.rej ? (d.errno === 23 ? "Socket-Vorrat leer" : (d.errno ? "errno " + d.errno : "Client-Limit")) : "",
         d.rej ? "pos" : "");

    var unit = on.length ? d.bus[on[0]].id : (d.bus[0] ? d.bus[0].id : 1);
    $("gwIp").textContent = location.hostname;
    $("gwPort2").textContent = d.port;
    $("gwUnit2").textContent = on.length > 1
      ? on.map(function (i) { return d.bus[i].id + " (Bus " + BUS[i] + ")"; }).join(" oder ") : unit;
    $("gwMax").textContent = d.maxcl;
    $("gwFrmNote").hidden = !d.frm_en;
    $("gwFrmUnit").textContent = d.frm_unit;
    if (!loaded) {            /* Formular nur einmal fuellen, sonst ueberschreibt das Polling die Eingabe */
      loaded = true;
      $("gwEn").checked = !!d.en;
      $("gwPort").value = String(d.port);
      $("gwTmo").value = String(d.tmo);
      if ($("gwTmo").value !== String(d.tmo)) {
        var o = document.createElement("option"); o.value = d.tmo; o.textContent = d.tmo + " ms";
        $("gwTmo").appendChild(o); $("gwTmo").value = String(d.tmo);
      }
      $("gwTU").value = unit;
      buildBuses(d);
    }
  }
  function poll() {
    fetch("/api/gw", { cache: "no-store" }).then(function (r) { return r.json(); })
      .then(render).catch(function () {
        var st = $("gwState"); st.textContent = "keine Verbindung zum Display"; st.className = "pill bad";
      });
  }
  /* method "POST" for what changes something (/api/gw/set); reads stay GET. */
  function jget(url, method) {
    return fetch(url, { method: method || "GET", cache: "no-store" }).then(function (r) {
      if (r.status === 401) throw new Error("Anmeldung nötig");
      return r.json();
    });
  }
  $("gwSave").addEventListener("click", function () {
    var m = $("gwMsg"), mask = 0;
    if (!last) { m.textContent = "noch keine Daten vom Display"; return; }
    last.bus.forEach(function (b, i) { var cb = $("gwBus" + i); if (cb && cb.checked) mask |= (1 << i); });
    m.textContent = "speichert…";
    jget("/api/gw/set?en=" + ($("gwEn").checked ? 1 : 0) + "&port=" + $("gwPort").value +
         "&tmo=" + $("gwTmo").value + "&mask=" + mask, "POST")
      .then(function (j) {
        if (!j.ok) throw new Error(j.err || "abgelehnt");
        m.textContent = "gespeichert"; loaded = false; render(j.st);
      })
      .catch(function (e) { m.textContent = "Fehler: " + e.message; });
  });
  function txt2(v) {
    var a = v >> 8, b = v & 255;
    function c(x) { return x >= 32 && x < 127 ? String.fromCharCode(x) : "·"; }
    return c(a) + c(b);
  }
  $("gwTGo").addEventListener("click", function () {
    var m = $("gwTMsg"), tb = $("gwTTbl"), body = tb.querySelector("tbody");
    var reg = parseInt($("gwTA").value, 10);
    m.textContent = "fragt ab…";
    jget("/api/gw/test?unit=" + encodeURIComponent($("gwTU").value) + "&fc=" + $("gwTF").value +
         "&reg=" + encodeURIComponent($("gwTA").value) + "&n=" + encodeURIComponent($("gwTN").value))
      .then(function (j) {
        if (!j.ok) throw new Error(j.err || "abgelehnt");
        body.textContent = "";
        var all = "";
        j.regs.forEach(function (v, i) {
          var tr = document.createElement("tr");
          [reg + i, v, "0x" + v.toString(16).toUpperCase().padStart(4, "0"),
           v > 32767 ? v - 65536 : v, txt2(v)].forEach(function (x) {
            var td = document.createElement("td"); td.textContent = x; tr.appendChild(td);
          });
          body.appendChild(tr);
          all += txt2(v);
        });
        tb.hidden = false;
        m.textContent = "Antwort von Bus " + BUS[j.bus] + " in " + j.ms + " ms" +
          (/^[\x20-\x7e]+$/.test(all) && /[A-Za-z0-9]{3}/.test(all) ? " · Text: " + all.trim() : "");
      })
      .catch(function (e) { tb.hidden = true; m.textContent = "Fehler: " + e.message; });
  });
  window.gwSubVisible = function (visible) {
    if (visible && !timer) { poll(); timer = setInterval(poll, 2000); }
    if (!visible && timer) { clearInterval(timer); timer = null; }
  };
  if (window.matchMedia && matchMedia("(max-width:640px)").matches) $("gwHow").open = false;
  else $("gwHow").open = true;
})();

/* ---------------- Energie-Status: Kachelraster ----------------
 * Eine Kachel am Titel ziehen; beim Loslassen rastet sie in einen Platz ein.
 * Rand eines Platzes = davor/dahinter einreihen, Mitte einer kleinen Kachel =
 * mit ihr stapeln (obere/untere Haelfte = oben/unten). Akkus stapeln nicht.
 * Anordnung als Text: "price+mix,pv,deye,..." ("+" = Stapel). Es gilt die
 * dieses Browsers, sonst der Standard vom Geraet (/api/ui/order?tab=emtiles),
 * sonst die Werksanordnung -- wie bei der Reihenfolge der Karten. */
(function () {
  const grid = document.getElementById("emGrid");
  if (!grid) return;
  const bar = document.getElementById("emGridBar"), msgEl = document.getElementById("emGridMsg");
  const KEY = "deyeEmTiles", TAB = "emtiles";
  const BIG = { deye: 1, byd: 1 };
  const tiles = {};
  grid.querySelectorAll(".tile[data-k]").forEach(t => { tiles[t.dataset.k] = t; });
  const FACTORY = Object.keys(tiles).map(k => [k]);
  let layout = FACTORY.map(s => s.slice());

  function sig(ms) { try { return AbortSignal.timeout(ms); } catch (e) { return undefined; } }
  const enc = L => L.map(s => s.join("+")).join(",");
  function dec(str) {
    if (typeof str !== "string" || !str) return null;
    const seen = {}, out = [];
    str.split(",").forEach(part => {
      const ks = part.split("+").filter(k => tiles[k] && !seen[k] && (seen[k] = 1));
      if (ks.length === 2 && !BIG[ks[0]] && !BIG[ks[1]]) out.push(ks);
      else ks.forEach(k => out.push([k]));
    });
    FACTORY.forEach(s => { if (!seen[s[0]]) out.push([s[0]]); });   /* neue Kacheln hinten an */
    return out;
  }
  function loadLocal() { try { return dec(localStorage.getItem(KEY)); } catch (e) { return null; } }
  function saveLocal() { try { localStorage.setItem(KEY, enc(layout)); } catch (e) {} }
  function hasLocal() { try { return localStorage.getItem(KEY) !== null; } catch (e) { return false; } }
  function msg(t) {
    msgEl.textContent = t;
    clearTimeout(msg.t);
    msg.t = setTimeout(() => { msgEl.textContent = ""; updBar(); }, 4000);
    bar.hidden = false;
  }
  function updBar() { bar.hidden = !hasLocal() && enc(layout) === enc(FACTORY) && !msgEl.textContent; }

  /* Plaetze neu aufbauen; die Kacheln selbst wandern nur (Inhalt, Eingaben und
   * Listener bleiben). Mit animate gleiten sie von der alten an die neue Stelle. */
  function render(animate) {
    const before = {};
    if (animate) for (const k in tiles) before[k] = tiles[k].getBoundingClientRect();
    grid.querySelectorAll(":scope > .em-slot").forEach(s => s.remove());
    layout.forEach((s, i) => {
      const slot = document.createElement("div");
      slot.className = "em-slot" + (BIG[s[0]] ? " em-big" : "");
      slot._i = i;
      s.forEach(k => slot.appendChild(tiles[k]));
      grid.appendChild(slot);
    });
    updBar();
    if (!animate) return;
    const moved = [];
    for (const k in tiles) {
      const a = before[k], b = tiles[k].getBoundingClientRect(), t = tiles[k];
      const dx = a.left - b.left, dy = a.top - b.top;
      if (!dx && !dy) continue;
      t.style.transition = "none";
      t.style.transform = "translate(" + dx + "px," + dy + "px)";
      moved.push(t);
    }
    requestAnimationFrame(() => requestAnimationFrame(() => moved.forEach(t => {
      t.style.transition = "transform .2s cubic-bezier(.2,.8,.3,1)";
      t.style.transform = "";
      setTimeout(() => { t.style.transition = ""; }, 260);
    })));
  }

  /* ---- Ziehen ---- */
  let drag = null;
  const ind = document.createElement("div");
  ind.className = "em-drop";
  ind.hidden = true;
  grid.appendChild(ind);

  function target(x, y) {
    const slots = Array.from(grid.querySelectorAll(":scope > .em-slot")).filter(s => s.offsetParent !== null);
    let best = null, bd = Infinity;
    for (const s of slots) {
      const r = s.getBoundingClientRect();
      const dx = x < r.left ? r.left - x : (x > r.right ? x - r.right : 0);
      const dy = y < r.top ? r.top - y : (y > r.bottom ? y - r.bottom : 0);
      const d = dx * dx + dy * dy;
      if (d < bd) { bd = d; best = { s: s, r: r }; }
    }
    if (!best) return null;
    const s = best.s, r = best.r, i = s._i, ks = layout[i];
    const fx = (x - r.left) / r.width, fy = (y - r.top) / r.height;
    const mid = bd === 0 && fx > 0.25 && fx < 0.75 && !BIG[drag.k];
    /* Mitte einer einzelnen kleinen Kachel, oder des eigenen Stapels (umdrehen) */
    if (mid && ((ks.length === 1 && !BIG[ks[0]] && ks[0] !== drag.k) ||
                (ks.length === 2 && ks.indexOf(drag.k) >= 0)))
      return { type: "stack", i: i, pos: fy < 0.5 ? 0 : 1, r: r };
    return { type: "ins", i: i, after: fx >= 0.5, r: r };
  }
  function showInd(t) {
    if (!t) { ind.hidden = true; return; }
    const g = grid.getBoundingClientRect(), r = t.r;
    ind.hidden = false;
    if (t.type === "stack") {
      const h = (r.height - 10) / 2;
      ind.className = "em-drop half";
      ind.style.left = (r.left - g.left) + "px";
      ind.style.width = r.width + "px";
      ind.style.top = (r.top - g.top + (t.pos ? r.height - h : 0)) + "px";
      ind.style.height = h + "px";
    } else {
      ind.className = "em-drop bar";
      ind.style.left = ((t.after ? r.right + 5 : r.left - 5) - g.left - 2) + "px";
      ind.style.width = "";
      ind.style.top = (r.top - g.top) + "px";
      ind.style.height = r.height + "px";
    }
  }
  function drop(t) {
    const k = drag.k, L = layout.map(s => s.slice());
    const src = L.findIndex(s => s.indexOf(k) >= 0);
    const others = L[t.i].filter(x => x !== k);
    L[src] = L[src].filter(x => x !== k);
    if (t.type === "stack") L[t.i] = t.pos === 0 ? [k].concat(others) : others.concat([k]);
    else L.splice(t.i + (t.after ? 1 : 0), 0, [k]);
    const next = L.filter(s => s.length);
    if (enc(next) === enc(layout)) return;
    layout = next;
    render(true);
    saveLocal();
    updBar();
  }
  function start() {
    const t = drag.tile, r = t.getBoundingClientRect();
    const gh = t.cloneNode(true);
    gh.removeAttribute("id");
    gh.querySelectorAll("[id]").forEach(n => n.removeAttribute("id"));
    gh.classList.add("em-ghost");
    gh.style.width = r.width + "px";
    gh.style.height = r.height + "px";
    drag.ox = drag.x0 - r.left; drag.oy = drag.y0 - r.top;
    drag.ghost = gh;
    document.body.appendChild(gh);
    t.classList.add("em-src-drag");
    document.body.classList.add("em-dragging");
    drag.on = true;
    /* Am Fensterrand weiterscrollen, solange der Zeiger dort steht */
    drag.timer = setInterval(() => {
      if (!drag) return;
      const h = window.innerHeight, y = drag.y;
      const d = y < 70 ? -Math.ceil((70 - y) / 5) : (y > h - 70 ? Math.ceil((y - h + 70) / 5) : 0);
      if (d) { window.scrollBy(0, d); move(drag.x, drag.y); }
    }, 16);
  }
  function move(x, y) {
    drag.x = x; drag.y = y;
    drag.ghost.style.left = (x - drag.ox) + "px";
    drag.ghost.style.top = (y - drag.oy) + "px";
    drag.t = target(x, y);
    showInd(drag.t);
  }
  function finish(commit) {
    if (!drag) return;
    const d = drag;
    drag = null;
    if (!d.on) return;
    clearInterval(d.timer);
    d.ghost.remove();
    d.tile.classList.remove("em-src-drag");
    document.body.classList.remove("em-dragging");
    ind.hidden = true;
    if (commit && d.t) { drag = d; drop(d.t); drag = null; }
  }
  grid.addEventListener("pointerdown", e => {
    if (e.button !== 0 || drag) return;
    const lbl = e.target.closest(".lbl");
    const tile = lbl && lbl.closest(".tile[data-k]");
    if (!tile || !grid.contains(tile)) return;
    e.preventDefault();
    lbl.setPointerCapture(e.pointerId);
    drag = { k: tile.dataset.k, tile: tile, id: e.pointerId, x0: e.clientX, y0: e.clientY, on: false, t: null };
  });
  grid.addEventListener("pointermove", e => {
    if (!drag || e.pointerId !== drag.id) return;
    if (!drag.on) {
      if (Math.hypot(e.clientX - drag.x0, e.clientY - drag.y0) < 6) return;
      start();
    }
    move(e.clientX, e.clientY);
  });
  grid.addEventListener("pointerup", e => { if (drag && e.pointerId === drag.id) finish(true); });
  grid.addEventListener("pointercancel", () => finish(false));
  grid.addEventListener("lostpointercapture", () => finish(true));
  document.addEventListener("keydown", e => { if (e.key === "Escape" && drag) finish(false); });

  /* ---- Standard auf dem Geraet ---- */
  async function deviceLayout() {
    try {
      const r = await fetch("/api/ui/order?tab=" + TAB, { cache: "no-store", signal: sig(4000) });
      const d = await r.json();
      return d.order ? dec(d.order) : null;
    } catch (e) { return undefined; }   /* undefined = Geraet nicht erreicht */
  }
  bar.querySelector('[data-act="save"]').addEventListener("click", async () => {
    try {
      const r = await fetch("/api/ui/order?o=" + encodeURIComponent(enc(layout)) + "&tab=" + TAB,
                            { method: "POST", signal: sig(4000) });
      const d = await r.json();
      if (!d.ok) throw new Error(d.err || "abgelehnt");
      try { localStorage.removeItem(KEY); } catch (e) {}
      msg("als Standard gespeichert");
    } catch (e) { msg("nicht gespeichert: " + (e.message || "keine Verbindung")); }
  });
  bar.querySelector('[data-act="reset"]').addEventListener("click", async () => {
    try { localStorage.removeItem(KEY); } catch (e) {}
    const o = await deviceLayout();
    if (o === undefined) { msg("Gerät nicht erreicht"); return; }
    layout = o || FACTORY.map(s => s.slice());
    render(true);
    msg(o ? "Standardanordnung" : "kein Standard gespeichert – Werksanordnung");
  });
  bar.querySelector('[data-act="factory"]').addEventListener("click", () => {
    layout = FACTORY.map(s => s.slice());
    render(true);
    saveLocal();          /* bleibt die eigene Anordnung dieses Browsers */
    msg("Werksanordnung");
  });

  const loc = loadLocal();
  if (loc) layout = loc;
  render(false);
  if (!loc) deviceLayout().then(o => { if (o && !hasLocal()) { layout = o; render(false); } });
})();

/* ---------------- Modbus-TCP-Reiter: Unterkarten ----------------
 * Die Karten bleiben direkte Kinder des Reiters (sonst greift das Sortieren
 * nicht); der Umschalter blendet sie ueber data-sub ein und aus. Welche
 * Unterkarte offen ist, merkt sich der Browser. */
(function () {
  var KEY = "deyeMbSub", sub = "frm", tabOn = false;
  try { var s = localStorage.getItem(KEY); if (s === "frm" || s === "gw") sub = s; } catch (e) {}
  var btns = document.querySelectorAll("#mbSub button");
  function apply() {
    btns.forEach(function (b) {
      var on = b.dataset.sub === sub;
      b.classList.toggle("on", on); b.setAttribute("aria-selected", String(on));
    });
    document.querySelectorAll("#tab-frm > .card[data-sub]").forEach(function (c) {
      c.hidden = c.dataset.sub !== sub;
    });
    if (window.frmSubVisible) window.frmSubVisible(tabOn && sub === "frm");
    if (window.gwSubVisible)  window.gwSubVisible(tabOn && sub === "gw");
  }
  btns.forEach(function (b) {
    b.addEventListener("click", function () {
      sub = b.dataset.sub;
      try { localStorage.setItem(KEY, sub); } catch (e) {}
      apply();
    });
  });
  window.frmTabVisible = function (visible) { tabOn = visible; apply(); };
  apply();
})();

/* ---------------- Tabs ----------------
 * Die Zaehlerseite pollt im Sekundentakt; der :80-Server hat nur vier Sockets.
 * Deshalb meldet der Tabwechsel dem Zaehler-Modul, ob es sichtbar ist, und das
 * Polling laeuft nur im aktiven Tab (siehe meterTabVisible). */
(function () {
  var buttons = document.querySelectorAll("nav.tabs button");
  function show(name, push) {
    buttons.forEach(function (b) { b.classList.toggle("on", b.dataset.tab === name); });
    ["meter", "em", "cfg", "regs", "frm", "sys"].forEach(function (t) {
      document.getElementById("tab-" + t).hidden = (t !== name);
    });
    if (window.meterTabVisible) window.meterTabVisible(name === "meter");
    /* Die Einstellungen gehoeren zum Energie-Modul: es laedt sie auch dort */
    if (window.emTabVisible) window.emTabVisible(name === "em" || name === "cfg");
    if (window.frmTabVisible) window.frmTabVisible(name === "frm");
    if (name === "sys" && window.sysLoadInfo) window.sysLoadInfo();
    if (push && location.hash !== "#" + name) history.replaceState(null, "", "#" + name);
  }
  buttons.forEach(function (b) {
    b.addEventListener("click", function () { show(b.dataset.tab, true); });
  });
  var initial = (location.hash || "#meter").slice(1);
  if (!document.getElementById("tab-" + initial)) initial = "meter";
  show(initial, false);
  window.addEventListener("hashchange", function () {
    var n = location.hash.slice(1);
    if (document.getElementById("tab-" + n)) show(n, false);
  });
})();

/* Telefon: die Manipulation ist Bedienung, nicht Anzeige -- eingeklappt
 * starten, die Pille "Manipulation aus/aktiv" oben sagt den Zustand. */
if (window.matchMedia && matchMedia("(max-width:640px)").matches) {
  const f = document.getElementById("manipFold");
  if (f) f.open = false;
}
