
/* ---------------- Energie-Manager (Tab "Energie") ----------------
 * Liest Plan, Preise, PV-Prognose und Lastprofil von /api/em/... und zeigt sie
 * als Kacheln und Diagramme; die Einstellungen gehen als JSON an /api/em/cfg.
 *
 * Abgefragt wird nur bei sichtbarem Tab und strikt nacheinander (der
 * :80-Server hat vier Sockets): Plan alle 15 s, Preise, Prognose und
 * Lastprofil alle 60 s oder gleich nach einem der Knoepfe. Fronius/BYD nur,
 * solange die Karte offen ist.
 *
 * Zeiten kommen als Unix-Sekunden, Reihen als Viertelstunden ab t0, gezeigt
 * wird in Ortszeit des Browsers. null in einer Reihe heisst "unbekannt" und
 * wird als Luecke gezeichnet, nie als 0.
 *
 * Ortssuche und "Prognose testen" fragen open-meteo.com direkt aus dem
 * Browser -- das Geraet ist daran nicht beteiligt. */
(function () {
"use strict";
const $ = (id) => document.getElementById(id);
const NS = "http://www.w3.org/2000/svg";
const STEP = 900;
const ACT = [
  { name: "Normal", col: "var(--bdi)" },
  { name: "Halten", col: "var(--s2)" },
  { name: "Laden",  col: "var(--s1)" },
];
/* PV-Felder: aqua, gelb, magenta, violett, dann blau, orange -- feste Reihenfolge */
const PCOL = ["var(--s3)", "var(--s4)", "var(--s5)", "var(--s6)", "var(--s1)", "var(--s2)"];
const SOC_COL = "var(--s3)", REN_COL = "var(--mut)";
/* Gemessen = Tinte: hebt sich von allen Feldfarben ab. In der kumulierten
 * Ansicht gibt es keine Felder: dort Ist orange, Prognose blau. */
const DWD_COL = "var(--s6)";   /* zweite Prognose, immer gestrichelt */
const MEAS_COL = "var(--fg)", IST_COL = "var(--s2)", PROG_COL = "var(--s1)";   /* Netzmix ist Kontext: neutral, nicht gruen wie ein PV-Feld */
const WD = ["So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"];
const PHONE = !!(window.matchMedia && matchMedia("(max-width:640px)").matches);
const METER_DEYE = 99;

function sig(ms) { try { return AbortSignal.timeout(ms); } catch (e) { return undefined; } }
/* Servertext (Feldnamen, Fehlermeldungen) nur escaped in innerHTML */
function esc(s) {
  return String(s == null ? "" : s).replace(/[&<>"']/g,
    c => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}
function ok(v) { return v !== null && v !== undefined && v !== "" && isFinite(v); }
function num(x, d) {
  if (!ok(x)) return "–";
  d = d || 0;
  const s = Number(x).toLocaleString("de-DE", { minimumFractionDigits: d, maximumFractionDigits: d });
  return /^-0(,0+)?$/.test(s) ? s.slice(1) : s;
}
const pad = (n) => String(n).padStart(2, "0");
function hm(t) { const d = new Date(t * 1000); return pad(d.getHours()) + ":" + pad(d.getMinutes()); }
function dayTxt(t) { const d = new Date(t * 1000); return WD[d.getDay()] + " " + d.getDate() + "." + (d.getMonth() + 1) + "."; }
/* Ortszeit-Mitternacht des Tages von t, plus add Tage (DST-fest ueber Date) */
function midnight(t, add) {
  const d = new Date(t * 1000);
  d.setHours(0, 0, 0, 0);
  d.setDate(d.getDate() + (add || 0));
  return Math.round(d.getTime() / 1000);
}
const nowS = () => Date.now() / 1000;
/* Wert einer Reihe zum Zeitpunkt t; null ausserhalb oder unbekannt */
function at(arr, t0, step, t) {
  if (!arr || !ok(t0)) return null;
  const i = Math.floor((t - t0) / (step || STEP));
  return i >= 0 && i < arr.length && ok(arr[i]) ? +arr[i] : null;
}
function slotTxt(t) { return dayTxt(t) + " " + hm(t) + "–" + hm(t + STEP); }
function niceStep(span, n) {
  const raw = span / n, p = Math.pow(10, Math.floor(Math.log10(raw))), f = raw / p;
  return (f <= 1 ? 1 : f <= 2 ? 2 : f <= 2.5 ? 2.5 : f <= 5 ? 5 : 10) * p;
}

/* ---------- Zeitdiagramm ----------
 * Ein oder mehrere Felder uebereinander mit gemeinsamer x-Achse, jedes mit
 * eigener y-Achse -- nie zwei Skalen in einem Feld. Ein Fadenkreuz und ein
 * Tooltip fuer alle Felder.
 *   o.n       Anzahl Slots
 *   o.xt(i, narrow) -> { lab, day } | null   Achsenmarke an der Slotgrenze i
 *   o.now     (gebrochener) Slot-Index fuer "jetzt", oder null
 *   o.tip(i)  -> HTML des Tooltips fuer Slot i, oder null
 *   o.note    { from, text }: Hinweis in der leeren Flaeche ab Slot from
 *   o.snap    Slots je Rastschritt des Fadenkreuzes (4 = volle Stunde)
 *   o.aligned Raender wie mit rechter Achse, auch ohne -- Diagramme
 *             untereinander stehen dann Strich auf Strich
 *   panel     { title, h, hn (Hoehe am Telefon), min, max, step, draw(c), dots(i),
 *               right (Achse rechts), invert (0 oben, waechst nach unten),
 *               unit (an der aeussersten Marke, nur am Rechner), bare (ohne
 *               Gitter und Achse), gap (Abstand zum Feld darueber) } */
function svgEl(tag, attrs, parent) {
  const e = document.createElementNS(NS, tag);
  for (const k in attrs) if (attrs[k] !== null && attrs[k] !== undefined) e.setAttribute(k, attrs[k]);
  if (parent) parent.appendChild(e);
  return e;
}
function chart(box, o) {
  const W = Math.max(280, box.clientWidth || 600), narrow = W < 500;
  const anyR = o.panels.some(p => p.right);
  const L = narrow ? 26 : 40, R = (anyR || o.aligned) ? (narrow ? 24 : 46) : 8, TT = 18, GAP = 10, B = 34;
  const pw = W - L - R, sw = pw / o.n, snap = o.snap || 1;
  const x = (i) => L + i * sw;
  let yc = 0;
  const P = o.panels.map((p, k) => {
    /* Feld ohne Titel: nur Platz fuer "jetzt" ueber dem ersten Feld */
    const head = p.title ? TT : (k === 0 ? 16 : 0);
    const top = yc + (k ? (p.gap !== undefined ? p.gap : GAP) : 0) + head, h = narrow && p.hn ? p.hn : p.h;
    yc = top + h;
    let lo = p.min, hi = p.max;
    if (!(hi > lo)) hi = lo + 1;
    const st = p.step || niceStep(hi - lo, h < 90 ? 2 : 4);
    lo = Math.floor(lo / st + 1e-9) * st; hi = Math.ceil(hi / st - 1e-9) * st;
    const y = p.invert ? (v) => top + (v - lo) / (hi - lo) * h
                       : (v) => top + (1 - (v - lo) / (hi - lo)) * h;
    return Object.assign({}, p, { top: top, h: h, lo: lo, hi: hi, st: st, y: y });
  });
  const last = P[P.length - 1], bottom = last.top + last.h, H = bottom + B;
  box.innerHTML = "";
  const svg = svgEl("svg", { viewBox: "0 0 " + W + " " + H, height: H }, box);
  const grid = svgEl("g", {}, svg);

  /* Achsenmarken unten, Tagesgrenzen als Haarlinie durch alle Felder */
  for (let i = 0; i <= o.n; i++) {
    const m = o.xt(i, narrow);
    if (!m) continue;
    const X = x(i);
    if (m.day) svgEl("line", { x1: X, x2: X, y1: P[0].top, y2: bottom, stroke: "var(--bd)", "stroke-width": 1 }, grid);
    svgEl("line", { x1: X, x2: X, y1: bottom, y2: bottom + 4, stroke: "var(--bdi)", "stroke-width": 1 }, grid);
    const anc = i === 0 ? "start" : (i === o.n ? "end" : "middle");
    svgEl("text", { x: X, y: bottom + 15, "text-anchor": anc }, grid).textContent = m.lab;
    if (m.day && i < o.n - 8)
      svgEl("text", { x: X + 2, y: bottom + 29, class: "lab" }, grid).textContent = m.day;
  }
  P.forEach(p => {
    p.titleEnd = L;
    if (p.title) {
      const t = svgEl("text", { x: L, y: p.top - 6 }, grid);
      t.textContent = p.title;
      p.titleEnd = L + (t.getComputedTextLength ? t.getComputedTextLength() : 100);
    }
    if (p.bare) return;
    const dec = p.st < 1 ? 1 : 0;
    for (let k = 0; k < 50; k++) {
      const v = p.lo + k * p.st;
      if (v > p.hi + 1e-9) break;
      const Y = p.y(v), outer = v + p.st > p.hi + 1e-9;
      const base = Math.abs(v) < 1e-9 || k === 0;
      svgEl("line", { x1: L, x2: L + pw, y1: Y, y2: Y, stroke: base ? "var(--bdi)" : "var(--bd)", "stroke-width": 1 }, grid);
      svgEl("text", { x: p.right ? L + pw + 5 : L - 5, y: Y + 4, "text-anchor": p.right ? "start" : "end" }, grid)
        .textContent = num(v, dec) + (outer && p.unit && !narrow ? " " + p.unit : "");
    }
  });

  if (o.note && o.note.from < o.n) {
    const X0 = x(o.note.from), X1 = L + pw, p = P[0];
    svgEl("rect", { x: X0, y: p.top, width: X1 - X0, height: p.h, fill: "var(--bg)" }, svg);
    if (X1 - X0 > 90) {
      const t = svgEl("text", { x: (X0 + X1) / 2, y: p.top + p.h / 2, "text-anchor": "middle" }, svg);
      t.textContent = o.note.text;
    }
  }

  P.forEach(p => {
    const c = { g: svgEl("g", {}, svg), x: x, sw: sw, y: p.y, lo: p.lo, hi: p.hi, top: p.top, h: p.h, n: o.n };
    p.draw(c);
  });

  if (ok(o.now) && o.now >= 0 && o.now <= o.n) {
    const X = x(o.now);
    const right = X + 40 < L + pw;
    const lx = right ? X + 4 : X - 4;
    /* Beschriftung nur, wenn sie den Feldtitel nicht trifft -- die Legende
     * erklaert den Strich ohnehin. Der Strich selbst laeuft nur durch die
     * Zeichenflaechen, nicht durch die Titelzeilen. */
    const label = !right || lx > P[0].titleEnd + 6;
    P.forEach((p, k) => {
      svgEl("line", { x1: X, x2: X, y1: p.top - (k === 0 && label ? 14 : 0), y2: p.top + p.h, stroke: "var(--fg)",
                      "stroke-width": 1, "stroke-dasharray": "3 3" }, svg);
    });
    if (label)
      svgEl("text", { x: lx, y: P[0].top - 6, "text-anchor": right ? "start" : "end", class: "lab" }, svg).textContent = "jetzt";
  }

  /* Fadenkreuz: rastet auf den Slot unter dem Zeiger ein */
  const tip = document.createElement("div");
  tip.className = "cv-tip";
  box.appendChild(tip);
  const hit = svgEl("rect", { x: L, y: P[0].top - TT, width: pw, height: bottom - P[0].top + TT,
                              fill: "transparent" }, svg);
  const cross = svgEl("g", { "pointer-events": "none", style: "display:none" }, svg);
  const cl = svgEl("line", { y1: P[0].top, y2: bottom, stroke: "var(--fg)", "stroke-width": 1, opacity: 0.45 }, cross);
  const dots = svgEl("g", {}, cross);
  const hide = () => { tip.style.display = "none"; cross.style.display = "none"; };
  const show = (ev) => {
    const r = svg.getBoundingClientRect();
    if (!r.width) return;
    const px = (ev.clientX - r.left) * W / r.width;
    let i = Math.max(0, Math.min(o.n - 1, Math.floor((px - L) / sw)));
    i -= i % snap;
    const html = o.tip(i);
    if (!html) { hide(); return; }
    const X = x(i) + sw * Math.min(snap, o.n - i) / 2;
    cl.setAttribute("x1", X); cl.setAttribute("x2", X);
    dots.innerHTML = "";
    P.forEach(p => (p.dots ? p.dots(i) : []).forEach(d => {
      if (ok(d.v)) svgEl("circle", { cx: X, cy: p.y(Math.max(p.lo, Math.min(p.hi, d.v))), r: 4, fill: d.col,
                                     stroke: "var(--tbg)", "stroke-width": 2 }, dots);
    }));
    cross.style.display = "";
    tip.innerHTML = html;
    tip.style.display = "block";
    const bw = box.clientWidth, tw = tip.offsetWidth, sx = X * r.width / W;
    let left = sx + 14;
    if (left + tw > bw) left = sx - tw - 14;
    if (left < 0) left = Math.max(0, Math.min(bw - tw, sx - tw / 2));
    tip.style.left = left + "px";
    tip.style.top = (P[0].top * r.height / H) + "px";
  };
  hit.addEventListener("pointermove", show);
  hit.addEventListener("pointerdown", show);
  /* Am Finger bleibt der Tooltip nach dem Loslassen stehen; ein Tipp
   * ausserhalb des Diagramms schliesst ihn (siehe unten). */
  hit.addEventListener("pointerleave", (ev) => { if (ev.pointerType !== "touch") hide(); });
  box._hide = hide;
}
document.addEventListener("pointerdown", (ev) => {
  document.querySelectorAll("#tab-em .cv-chart").forEach(b => {
    if (b._hide && !b.contains(ev.target)) b._hide();
  });
});

/* Pfad durch die Slotmitten, Luecke bei null */
function pathOf(c, vals) {
  let d = "", pen = false;
  for (let i = 0; i < vals.length; i++) {
    const v = vals[i];
    if (!ok(v)) { pen = false; continue; }
    d += (pen ? "L" : "M") + (c.x(i) + c.sw / 2).toFixed(1) + "," + c.y(Math.max(c.lo, Math.min(c.hi, v))).toFixed(1);
    pen = true;
  }
  return d;
}
function line(c, vals, col, dash) {
  const d = pathOf(c, vals);
  if (d) svgEl("path", { d: d, fill: "none", stroke: col, "stroke-width": 2, "stroke-linejoin": "round",
                         "stroke-linecap": dash ? "butt" : "round", "stroke-dasharray": dash || null }, c.g);
}
/* Saeulen ab der Nulllinie, 2 px Luft dazwischen, wo die Breite es hergibt */
function bars(c, vals, colOf, opOf) {
  const gap = c.sw >= 6 ? 2 : (c.sw >= 3 ? 1 : 0);
  const base = c.y(Math.max(c.lo, Math.min(c.hi, 0)));
  vals.forEach((v, i) => {
    if (!ok(v)) return;
    const Y = c.y(Math.max(c.lo, Math.min(c.hi, v)));
    svgEl("rect", { x: c.x(i) + gap / 2, width: Math.max(0.6, c.sw - gap), y: Math.min(Y, base),
                    height: Math.max(0.6, Math.abs(base - Y)), fill: colOf(i), opacity: opOf ? opOf(i) : null }, c.g);
  });
}
/* Gestapelte Flaechen: Hauch der Reihenfarbe, 2-px-Linie an der Oberkante.
 * Ein Slot zaehlt nur, wenn alle Reihen dort einen Wert haben. */
function stack(c, series, cols) {
  const n = c.n;
  let lower = new Array(n).fill(0);
  series.forEach((vals, j) => {
    const upper = lower.map((b, i) => (ok(b) && ok(vals[i])) ? b + Math.max(0, +vals[i]) : null);
    for (let i = 0; i < n;) {
      if (!ok(upper[i])) { i++; continue; }
      let k = i;
      while (k + 1 < n && ok(upper[k + 1])) k++;
      let d = "";
      for (let m = i; m <= k; m++) d += (m === i ? "M" : "L") + (c.x(m) + c.sw / 2).toFixed(1) + "," + c.y(upper[m]).toFixed(1);
      for (let m = k; m >= i; m--) d += "L" + (c.x(m) + c.sw / 2).toFixed(1) + "," + c.y(lower[m]).toFixed(1);
      svgEl("path", { d: d + "Z", fill: cols[j], "fill-opacity": 0.16, stroke: "none" }, c.g);
      i = k + 1;
    }
    /* Linie nur, wo die Reihe etwas beitraegt (plus ein Slot Anlauf) --
     * sonst liegt nachts die oberste Reihe auf der Nulllinie und verdeckt alle. */
    const pos = (i) => ok(vals[i]) && +vals[i] > 0;
    line(c, upper.map((u, i) => (pos(i - 1) || pos(i) || pos(i + 1)) ? u : null), cols[j]);
    lower = upper;
  });
}
function area(c, vals, col) {
  for (let i = 0; i < vals.length;) {
    if (!ok(vals[i])) { i++; continue; }
    let k = i;
    while (k + 1 < vals.length && ok(vals[k + 1])) k++;
    let d = "";
    for (let m = i; m <= k; m++) d += (m === i ? "M" : "L") + (c.x(m) + c.sw / 2).toFixed(1) + "," + c.y(vals[m]).toFixed(1);
    d += "L" + (c.x(k) + c.sw / 2).toFixed(1) + "," + c.y(c.lo) + "L" + (c.x(i) + c.sw / 2).toFixed(1) + "," + c.y(c.lo) + "Z";
    svgEl("path", { d: d, fill: col, "fill-opacity": 0.12, stroke: "none" }, c.g);
    i = k + 1;
  }
  line(c, vals, col);
}
/* Achsenmarken fuer Zeitreihen ab d0: Stunden, an Mitternacht der Tag */
function timeTicks(d0) {
  return (i, narrow) => {
    const t = d0 + i * STEP, d = new Date(t * 1000);
    if (d.getMinutes() !== 0) return null;
    const h = d.getHours(), every = narrow ? 12 : 6;
    if (h % every) return null;
    return { lab: pad(h), day: h === 0 ? dayTxt(t) : null };
  };
}
const lk = (col) => '<span class="lk" style="background:' + col + '"></span>';
const DWD_KEY = '<span class="cv-key"><i style="background:repeating-linear-gradient(90deg,' + DWD_COL + ' 0 5px,transparent 5px 8px)"></i>';
const sk = (col) => '<span class="sk" style="background:' + col + '"></span>';

/* ---------- Daten ---------- */
const D = { cfg: null, plan: null, prices: null, fc: null, load: null, meters: null, fr: null, hist: null, bc: null, sav: null };
const ERR = {};
let modeNow = null;

function priceNow(t) {
  const pr = D.prices, pl = D.plan;
  let v = pr ? at(pr.total, pr.t0, pr.step, t) : null;
  if (v === null && pl) v = at(pl.price, pl.t0, pl.step, t);
  return v;
}
function mixAt(t) {
  const m = D.prices && D.prices.mix;
  if (!m) return null;
  const st = m.step || STEP;
  const ren = at(m.ren, m.t0, st, t);
  if (ren === null) return null;
  const wo = at(m.wind_on, m.t0, st, t), wf = at(m.wind_off, m.t0, st, t);
  return { ren: ren, solar: at(m.solar, m.t0, st, t),
           wind: (wo === null && wf === null) ? null : (wo || 0) + (wf || 0) };
}

/* ---------- Status ---------- */
/* Akku als Symbol: Fuellung nach Ladestand (rot < 20 %, gelb < 50 %, sonst
 * gruen), darin der Preis einer kWh daraus (Karte "Strompreis im Akku"),
 * daneben der Ladestand als Zahl. */
function bcCt(key) {
  const x = D.bc && D.bc.on && D.bc[key];
  return x && x.ok && ok(x.ct) ? x.ct : null;
}
function batIcon(soc, ct) {
  const s = ok(soc) ? Math.max(0, Math.min(100, +soc)) : null;
  const col = s === null ? "var(--mut)" : s < 20 ? "var(--err)" : s < 50 ? "var(--s4)" : "var(--s3)";
  const h = s === null ? 0 : Math.round(80 * s / 100);
  const txt = ct === null ? "" : num(ct, 1) + "\u00a0ct";
  /* Hochkant am rechten Rand der Kachel (.em-battile), so hoch wie die
   * Kachel; der Ladestand steht als normale Zahl wie in den anderen Kacheln. */
  return (s === null ? "–" : num(s) + "\u00a0%")
    + '<svg class="em-bat" viewBox="0 0 40 96" role="img" aria-label="Ladestand '
    + (s === null ? "unbekannt" : num(s) + " %") + (txt ? ", " + txt + " pro kWh" : "") + '">'
    + '<rect x="13" y="1.5" width="14" height="5" rx="2" fill="var(--bdi)"/>'
    + '<rect x="1.5" y="7.5" width="37" height="87" rx="6" fill="none" stroke="var(--bdi)" stroke-width="2"/>'
    + (h ? '<rect x="5" y="' + (91 - h) + '" width="30" height="' + h + '" rx="3.5" fill="' + col + '"/>' : "")
    + (txt ? '<text transform="rotate(-90 20 51)" x="20" y="56" text-anchor="middle">' + txt + "</text>" : "")
    + "</svg>";
}
function tile(id, val, foot) {
  const e = $(id);
  e.querySelector(".val").innerHTML = val;
  /* Zahl und Einheit nicht trennen ("0 / %" am Zeilenende) */
  e.querySelector(".foot").innerHTML = (foot || "").replace(/(\d) (?=%|kWh|kW|ct|€)/g, "$1\u00a0");
}
function renderMode() {
  document.querySelectorAll("#emMode button").forEach(b => {
    b.classList.toggle("on", modeNow !== null && +b.dataset.m === modeNow);
  });
}
function renderStatus() {
  const pl = D.plan, now = nowS();
  renderMode();
  const st = $("emState");
  if (ERR.plan) { st.textContent = "Plan nicht verfügbar: " + ERR.plan; st.className = "pill bad"; }
  else if (!pl) { st.textContent = "…"; st.className = "pill"; }
  else if (pl.err) { st.textContent = "Planer: " + pl.err; st.className = "pill bad"; }
  else if (modeNow === 0) { st.textContent = "Energie-Manager aus – der Deye regelt selbst"; st.className = "pill"; }
  else {
    st.textContent = (modeNow === 2 ? "Automatik aktiv" : "plant nur, steuert nicht")
      + (pl.updated ? " · Plan von " + hm(pl.updated) : "");
    st.className = "pill " + (modeNow === 2 ? "ok" : "hot");
  }

  const a = pl && pl.now && ok(pl.now.act) ? pl.now.act : null;
  if (a !== null && ACT[a]) {
    tile("emTNow", '<span class="em-dot" style="background:' + ACT[a].col + '"></span>' + ACT[a].name
         + (modeNow === 1 ? ' <span class="hint">(nur geplant)</span>' : ""),
         esc(pl.now.why || ""));
  } else tile("emTNow", "–", pl && modeNow === 0 ? "Betriebsart „Aus“" : "");

  const p = priceNow(now), pr = D.prices;
  const en = pr ? at(pr.energy, pr.t0, pr.step, now) : null;
  tile("emTPrice", p === null ? "–" : num(p, 1) + " ct/kWh",
       (en !== null ? "davon Energie " + num(en, 1) + " ct" : "")
       + (pr && pr.src ? (en !== null ? " · " : "") + srcName(pr.src) : "")
       + (pr && pr.err ? '<br><span class="pos">' + esc(pr.err) + "</span>" : ""));

  const mx = mixAt(now);
  tile("emTMix", mx ? num(mx.ren) + " %" : "–",
       mx ? "erneuerbar, davon Sonne " + num(mx.solar) + " % · Wind " + num(mx.wind) + " %" : "");

  const fc = D.fc;
  if (fc && fc.planes && fc.planes.length) {
    const sum = (k) => fc.planes.reduce((s, q) => s + (ok(q[k]) ? +q[k] : 0), 0);
    tile("emTPv", num(sum("kwh_today"), 1) + " kWh",
         "morgen " + num(sum("kwh_tomorrow"), 1) + " kWh · bisher gemessen " + num(sum("meas_kwh_today"), 1) + " kWh"
         + (fc.err ? '<br><span class="pos">' + esc(fc.err) + "</span>" : ""));
  } else tile("emTPv", "–", fc && fc.err ? esc(fc.err) : "keine PV-Felder eingerichtet");

  if (pl && ok(pl.cost_base) && ok(pl.cost_plan) && pl.act && pl.act.length) {
    const end = pl.t0 + pl.act.length * (pl.step || STEP);
    tile("emTSave", num((pl.cost_base - pl.cost_plan) / 100, 2) + " €",
         "Plan " + num(pl.cost_plan / 100, 2) + " € statt " + num(pl.cost_base / 100, 2) + " € bis " + dayTxt(end - 1) + " " + hm(end).replace("00:00", "24:00")
         + '<span class="nomob"> · Verluste ' + (pl.loss_meas ? "gemessen" : "geschätzt") + "</span>");
  } else tile("emTSave", "–", "");

  const lk_ = pl && pl.lock, ld_ = lk_ && lk_.deye;
  tile("emTDeye", batIcon(pl && ok(pl.deye_soc) ? pl.deye_soc : null, bcCt("deye")),
       ld_ && ld_.on ? "<b>Entladen gesperrt</b>" + (ld_.until ? " bis " + hm(ld_.until) : "") : "Ladestand jetzt");
  renderLock(lk_);
  renderForce(pl);
  renderThr(pl);
  renderCap(pl);

  const b = pl && pl.byd;
  if (!b) tile("emTByd", batIcon(null, bcCt("byd")), "");
  /* Kurz nach dem Start sucht das Geraet den Fronius noch: kein Fehler */
  /* Der Ladestand kommt aus der normalen Abfrage, auch solange die
   * Speichersteuerung des Fronius noch nicht gelesen ist */
  else if (!b.ok) tile("emTByd", batIcon(ok(b.soc) && b.soc > 0 ? b.soc : null, bcCt("byd")), b.err ? '<span class="pos">' + esc(b.err) + "</span>" : "wird gelesen …");
  else if (b.force) tile("emTByd", batIcon(b.soc, bcCt("byd")), "<b>" + (b.force === 1 ? "Zwangsladen" : "Zwangsentladen") + "</b>"
                                         + (b.forcing ? "" : " · wird angewendet …") + (b.err ? " · " + esc(b.err) : ""));
  else tile("emTByd", batIcon(b.soc, bcCt("byd")), (pl.byd_plan && pl.byd_plan.on
                                         ? (pl.byd_plan.hold ? "<b>aufgespart</b>" + (ok(pl.byd_plan.thr) ? " für Stunden ab " + num(pl.byd_plan.thr, 1) + " ct" : "") + " · "
                                                             : "aufsparen an · ") : "")
                                         + "Entladung " + (b.blocked ? "<b>gesperrt</b>" : "frei")
                                         /* dieser Fronius hebt eine Sperre nicht selbst auf */
                                         + (b.blocked && b.no_revert ? ' · <span class="pos">ohne Rückfallzeit</span>' : "")
                                         + (b.err ? " · " + esc(b.err) : ""));
}

/* ---------- Kacheln im Reiter Live-Werte ----------
 * Nur Anzeige: Plan, beide Akkus mit Leistung und Richtung, PV-Prognose. Die
 * Leistungen kommen jede Sekunde vom Zaehler-Modul (emLiveTiles), Plan und
 * Prognose aus dem langsamen Takt (cycle). */
let LV = null, LVM = null;
function flowTxt(w) {
  if (!ok(w)) return "Leistung unbekannt";
  if (Math.abs(w) < 50) return "Ruhe";
  return "<b>" + (w > 0 ? "entlädt" : "lädt") + "</b> mit " + num(Math.abs(w) / 1000, 2) + " kW";
}
function lockTxt(l) { return l && l.on ? "Entladen gesperrt" + (l.until ? " bis " + hm(l.until) : "") : ""; }
function renderLiveTiles() {
  const pl = D.plan, now = nowS(), bc = LV && LV.bc && LV.bc.on ? LV.bc : null;
  const ct = (k) => bc && bc[k] && bc[k].ok && ok(bc[k].ct) ? bc[k].ct : null;
  const lines = (a) => a.filter(Boolean).join("<br>");

  /* Plan: was jetzt gilt und wann er das naechste Mal laedt */
  const a = pl && pl.now && ok(pl.now.act) ? ACT[pl.now.act] : null;
  const st = pl && pl.step || STEP, nc = pl && pl.next_charge;
  let next = "";
  if (pl && !pl.err && pl.mode) {
    if (nc && nc[0] > now) next = "nächstes Laden aus dem Netz: " + (midnight(nc[0]) === midnight(now) ? "heute " : dayTxt(nc[0]) + " ") + hm(nc[0]) + "–" + hm(nc[1]);
    else if (pl.act && pl.act.indexOf(2) < 0) next = "kein Laden aus dem Netz geplant";
    const h = pl.act ? pl.act.findIndex((x, i) => x === 1 && pl.t0 + i * st > now) : -1;
    if (h >= 0) next += (next ? " · " : "") + "nächstes Halten: " + dayTxt(pl.t0 + h * st) + " " + hm(pl.t0 + h * st);
  }
  if (ERR.plan) tile("lvNow", "–", '<span class="pos">Plan nicht verfügbar: ' + esc(ERR.plan) + "</span>");
  else if (pl && pl.err) tile("lvNow", "–", '<span class="pos">' + esc(pl.err) + "</span>");
  else if (pl && !pl.mode) tile("lvNow", "aus", "Der Energie-Manager ist aus, der Deye regelt selbst");
  else if (a) tile("lvNow", '<span class="em-dot" style="background:' + a.col + '"></span>' + a.name
                   + (pl.mode === 1 ? ' <span class="hint">(nur geplant, wird nicht gesteuert)</span>' : ""), lines([esc(pl.now.why || ""), next]));

  /* Deye: Messung, solange der Wechselrichter antwortet */
  const live = LV && LV.valid && LV.online && (LV.blocks & 1), run = pl && pl.run || {};
  const f = pl && pl.deye_force || {};
  tile("lvDeye", batIcon(live ? LV.bat.soc : null, ct("deye")), lines([
    live ? flowTxt(LV.bat.p) : "Wechselrichter antwortet nicht",
    f.mode ? (f.mode === 1 ? "Zwangsladen" : "Zwangsentladen") + " bis " + hm(f.until)
           : run.deye && run.deye.by ? "Netzladen " + (run.deye.by === 1 ? "nach Plan" : "nach Preisschwelle") : "",
    lockTxt(pl && pl.lock && pl.lock.deye)]));

  /* BYD: Leistung vom Wechselrichter, an dem er haengt */
  const g = (LVM || []).find(x => x.bat_has), b = pl && pl.byd, gOk = g && g.conn;
  const soc = gOk && g.soc_ok ? g.soc : b && b.ok && b.soc_valid !== 0 ? b.soc : null;
  tile("lvByd", batIcon(soc, ct("byd")), lines([
    gOk && g.bat_ok ? flowTxt(g.w) : soc === null ? "nicht erreichbar" : "Leistung unbekannt",
    b && b.force ? (b.force === 1 ? "Zwangsladen" : "Zwangsentladen") + " bis " + hm(b.force_until) : "",
    pl && pl.byd_plan && pl.byd_plan.on && pl.byd_plan.hold ? "aufgespart für teure Stunden" : "",
    lockTxt(pl && pl.lock && pl.lock.byd)]));

  const fc = D.fc, ps = fc && fc.planes || [], ds = fc && fc.dwd && fc.dwd.planes || [];
  const sum = (l, k) => l.length ? l.reduce((s, q) => s + (ok(q[k]) ? +q[k] : NaN), 0) : NaN;
  if (ps.length) {
    const me = ps.filter(q => ok(q.meas_kwh_today));
    tile("lvPv", num(sum(ps, "kwh_today"), 1) + " kWh", lines([
      "gemessen " + num(sum(me, "meas_kwh_today"), 1) + " kWh",
      ok(sum(ds, "kwh_today")) ? "DWD " + num(sum(ds, "kwh_today"), 1) + " kWh" : "",
      "morgen " + num(sum(ps, "kwh_tomorrow"), 1) + " kWh" + (ok(sum(ds, "kwh_tomorrow")) ? ", DWD " + num(sum(ds, "kwh_tomorrow"), 1) + " kWh" : "")]));
  } else tile("lvPv", "–", ERR.fc ? esc(ERR.fc) : fc ? esc(fc.err || "keine PV-Felder eingerichtet") : "lädt …");
}
window.emLiveTiles = function (live, meters) { LV = live; LVM = meters; renderLiveTiles(); };

/* ---------- Akkus sperren (Deye, BYD) ---------- */
const LOCK_DUR = [[0, "unbefristet"], [60, "1 Stunde"], [120, "2 Stunden"], [240, "4 Stunden"],
                  [480, "8 Stunden"], [720, "12 Stunden"]];
document.querySelectorAll(".em-lock select").forEach(sel => {
  sel.innerHTML = LOCK_DUR.map(d => '<option value="' + d[0] + '">' + d[1] + "</option>").join("");
});
function renderLock(l) {
  document.querySelectorAll(".em-lock").forEach(row => {
    const bat = row.dataset.bat, x = l && l[bat], st = row.querySelector(".em-lock-state");
    const on = row.querySelector('[data-on="1"]'), off = row.querySelector('[data-on="0"]');
    if (!x) { st.textContent = "–"; return; }
    const until = x.until ? " bis " + dayTxt(x.until) + " " + hm(x.until) : " bis aufgehoben";
    st.innerHTML = x.on ? '<span class="pos">gesperrt' + until + "</span>" + (x.held ? "" : " (wird gesetzt …)") : "frei";
    off.disabled = !x.on;
    /* Der BYD braucht die Freigabe in den Einstellungen */
    const blocked = bat === "byd" && !x.allowed;
    on.disabled = blocked;
    on.title = blocked ? "Erst in den Einstellungen „BYD-Entladung sperren erlaubt“ setzen" : "";
  });
}
document.querySelectorAll(".em-lock").forEach(row => {
  row.addEventListener("click", async (ev) => {
    const b = ev.target.closest("button");
    if (!b) return;
    const on = b.dataset.on === "1", bat = row.dataset.bat, m = row.querySelector(".em-lock-msg");
    m.textContent = "…";
    try {
      const q = "bat=" + bat + "&on=" + (on ? 1 : 0) + (on ? "&min=" + row.querySelector("select").value : "");
      const r = await fetch("/api/em/lock?" + q, { method: "POST", signal: sig(8000) });
      const d = await r.json();
      m.textContent = d.ok ? (on ? "gesperrt" : "freigegeben") : "Fehler: " + (d.err || "?");
    } catch (e) { m.textContent = "Fehler: keine Verbindung"; }
    kick(false);
  });
});

/* ---------- Ladegrenze BYD ---------- */
let capBusy = false;
{
  const sel = document.querySelector("#emCapRow select");
  sel.innerHTML = '<option value="100">aus (100 %)</option>'
    + [95, 90, 85, 80, 75, 70, 65, 60, 55, 50].map(v => '<option value="' + v + '">bis ' + v + " %</option>").join("");
  sel.addEventListener("change", async () => {
    const m = document.querySelector("#emCapRow .em-lock-msg"), v = +sel.value;
    m.textContent = "…";
    capBusy = true;
    try {
      const r = await fetch("/api/em/cfg", { method: "POST", headers: { "Content-Type": "application/json" },
                                             body: JSON.stringify({ byd_max: v }), signal: sig(8000) });
      const d = await r.json();
      if (d.ok !== false && D.cfg) D.cfg.byd_max = v;
      m.textContent = d.ok === false ? "Fehler: " + (d.err || "?") : "übernommen";
    } catch (e) { m.textContent = "Fehler: keine Verbindung"; }
    capBusy = false;
    kick(false);
  });
}
function renderCap(pl) {
  const row = $("emCapRow"), st = row.querySelector(".em-lock-state"), sel = row.querySelector("select");
  const b = pl && pl.byd, allowed = !!(pl && pl.lock && pl.lock.byd && pl.lock.byd.allowed);
  sel.disabled = !allowed;
  sel.title = allowed ? "" : "Erst in den Einstellungen „BYD-Entladung sperren erlaubt“ setzen";
  if (!b || !ok(b.cap)) { st.textContent = "–"; return; }
  const cap = +b.cap;
  if (!capBusy && document.activeElement !== sel) {
    /* Zwischenwerte (per HA gesetzt) als eigene Option zeigen */
    if (![...sel.options].some(o => +o.value === cap))
      sel.insertAdjacentHTML("beforeend", '<option value="' + cap + '">bis ' + cap + " %</option>");
    sel.value = String(cap);
  }
  st.innerHTML = cap >= 100 ? "aus"
    : "bis " + num(cap) + " %" + (b.cap_on ? ' · <span class="pos">Laden gesperrt</span>' : "");
}

/* ---------- Zwangsbetrieb (Deye, BYD) ---------- */
function forceTxt(mode, w, until, soc, active, end) {
  if (!mode) return "aus" + (end ? " – zuletzt: " + esc(end) : "");
  return "<b>" + (mode === 1 ? "Laden " : "Entladen ") + num(w) + " W bis " + hm(until) + " oder "
       + (mode === 1 ? "≥ " : "≤ ") + num(soc) + " %</b>"
       + (active ? " · übernommen" : ' · <span class="pos">wird angewendet …</span>');
}
function renderForce(pl) {
  document.querySelectorAll(".em-force").forEach(row => {
    const st = row.querySelector(".em-force-state");
    if (!pl) { st.textContent = "–"; return; }
    let html;
    /* Wer laedt: von Hand (Zwangsbetrieb), die Preisschwelle oder der Plan --
     * in beiden Karten gleich angezeigt. */
    const run = pl.run || {}, BY = { 1: "nach Plan", 2: "Preisschwelle" };
    if (row.dataset.bat === "deye") {
      const d = pl.deye_force || {}, r = run.deye || {};
      if (d.mode) html = forceTxt(d.mode, d.w, d.until, d.soc, d.active, d.end) + " · von Hand";
      else if (r.by) html = forceTxt(1, r.w, r.until, r.soc, true, "") + " · " + BY[r.by];
      else html = forceTxt(0, 0, 0, 0, false, d.end);
    } else {
      const b = pl.byd || {}, r = run.byd || {};
      /* Die Ladegrenze gilt auch hier: das Ziel ist die kleinere Zahl. */
      const top = b.force === 1 && ok(b.cap) && b.cap < 100 && b.cap < b.force_soc ? b.cap : b.force_soc;
      html = forceTxt(b.force, b.force_w, b.force_until, top, b.forcing, b.force_end)
           + (top !== b.force_soc ? " (Ladegrenze)" : "")
           + (b.force ? " · " + (BY[r.by] || "von Hand") : "")
           + (b.force_soc_lost && b.force_note ? ' · <span class="neg">' + esc(b.force_note) + "</span>" : "");
      const allowed = !!(pl.lock && pl.lock.byd && pl.lock.byd.allowed);
      row.querySelector('[data-go="1"]').disabled = !allowed;
      row.querySelector('[data-go="1"]').title = allowed ? "" : "Erst in den Einstellungen „BYD-Entladung sperren erlaubt“ setzen";
    }
    st.innerHTML = html;
  });
}
document.querySelectorAll(".em-force").forEach(row => {
  const q = (f) => row.querySelector('[data-f="' + f + '"]');
  /* Sinnvolle Vorgabe je Richtung: laden bis 80 %, entladen bis 20 %. */
  q("dir").addEventListener("change", e => { q("soc").value = e.target.value === "charge" ? 80 : 20; });
  row.addEventListener("click", async (ev) => {
    const b = ev.target.closest("button");
    if (!b) return;
    const go = b.dataset.go === "1", bat = row.dataset.bat, st = row.querySelector(".em-force-state");
    const name = bat === "deye" ? "Deye" : "BYD";
    let qs = "cmd=stop";
    if (go) {
      const dir = q("dir").value, w = +q("w").value, mi = +q("min").value, soc = +q("soc").value;
      if (!confirm(name + "-Akku mit " + w + " W " + (dir === "charge" ? "zwangsladen (auch aus dem Netz)" : "zwangsentladen")
                   + "?\n\nEnde nach " + mi + " min oder bei " + (dir === "charge" ? "≥ " : "≤ ") + soc + " % Ladestand.")) return;
      qs = "cmd=" + dir + "&w=" + w + "&min=" + mi + "&soc=" + soc;
    }
    st.textContent = "…";
    try {
      const r = await fetch((bat === "deye" ? "/api/em/deye?" : "/api/em/fronius?") + qs, { method: "POST", signal: sig(10000) });
      const d = await r.json();
      st.textContent = d.ok ? (go ? "angefordert" : "beendet") : "Fehler: " + (d.err || "?");
    } catch (e) { st.textContent = "Fehler: keine Verbindung"; }
    kick(false);
  });
});

/* ---------- Laden unter Preis (je Akku) ----------
 * Die eigene Regel des Betreibers: solange der Endpreis der laufenden
 * Viertelstunde unter der Schwelle liegt, laedt der Akku mit seiner Leistung
 * bis zu seinem Ziel -- in jeder Betriebsart, egal was der Plan sagt. */
const thrEdit = { deye: false, byd: false };
function renderThr(pl) {
  const c = D.cfg;
  document.querySelectorAll(".em-thr").forEach(row => {
    const bat = row.dataset.bat, st = row.querySelector(".em-thr-state");
    const q = (f) => row.querySelector('[data-f="' + f + '"]');
    const t = c && c.thr && c.thr[bat];
    if (!t) { st.textContent = "–"; return; }
    /* Felder nur fuellen, solange niemand darin tippt */
    if (!thrEdit[bat] && !row.contains(document.activeElement)) {
      q("ct").value = t.on || t.ct ? String(t.ct) : "";
      q("w").value = t.w;
      q("soc").value = t.soc;
    }
    const s = pl && pl.thr && pl.thr[bat], p = priceNow(nowS());
    let html = t.on ? "unter " + num(t.ct, 1) + " ct bis " + num(t.soc) + " %" : "aus";
    if (t.on) {
      if (s && s.active) html = "<b>lädt</b> · " + html;
      else if (s && s.full) html += " · Ziel erreicht";
      else if (p !== null) html += " · jetzt " + num(p, 1) + " ct";
    }
    st.innerHTML = html;
    if (bat === "byd") {
      const allowed = !!(pl && pl.lock && pl.lock.byd && pl.lock.byd.allowed);
      row.querySelector('[data-on="1"]').disabled = !allowed;
      row.querySelector('[data-on="1"]').title = allowed ? "" : "Erst in den Einstellungen „BYD-Entladung sperren erlaubt“ setzen";
    }
  });
}
document.querySelectorAll(".em-thr").forEach(row => {
  const bat = row.dataset.bat, m = row.querySelector(".em-thr-msg");
  const q = (f) => row.querySelector('[data-f="' + f + '"]');
  row.addEventListener("input", () => { thrEdit[bat] = true; });
  row.addEventListener("click", async (ev) => {
    const b = ev.target.closest("button");
    if (!b) return;
    const on = b.dataset.on === "1", name = bat === "deye" ? "Deye" : "BYD";
    let qs = "bat=" + bat + "&on=" + (on ? 1 : 0);
    if (on) {
      const ct = q("ct").value.trim().replace(",", "."), w = +q("w").value, soc = +q("soc").value;
      if (ct === "" || isNaN(+ct)) { q("ct").focus(); m.textContent = "Preisschwelle eintragen (Endpreis in ct/kWh, darf negativ sein)"; return; }
      if (!confirm(name + "-Akku automatisch aus dem Netz laden, solange der Endpreis unter " + num(+ct, 2) + " ct/kWh liegt?\n\n"
                   + w + " W bis " + soc + " % Ladestand – in jeder Betriebsart, auch wenn der Plan nicht laden würde.")) return;
      qs += "&ct=" + encodeURIComponent(ct) + "&w=" + w + "&soc=" + soc;
    }
    m.textContent = "…";
    try {
      const r = await fetch("/api/em/thr?" + qs, { method: "POST", signal: sig(8000) });
      const d = await r.json();
      m.textContent = d.ok ? (on ? "übernommen" : "ausgeschaltet") : "Fehler: " + (d.err || "?");
      if (d.ok) { thrEdit[bat] = false; D.cfg = null; }
    } catch (e) { m.textContent = "Fehler: keine Verbindung"; }
    kick(true);
    setTimeout(() => { if (m.textContent === "übernommen" || m.textContent === "ausgeschaltet") m.textContent = ""; }, 5000);
  });
});

/* ---------- Preise & Plan ----------
 * Ein Tag (Heute/Morgen), je Stunde der Mittelwert der vier Viertelstunden:
 * oben die Erzeugungsprognose im Netz, von der Oberkante herabhaengend
 * (Wind zuerst, Sonne darunter weiter), darunter die Preissaeulen mit Wert,
 * darunter ein Streifen je Viertelstunde mit dem Plan (Laden/Halten) und
 * ganz unten der erwartete SoC. Jedes Feld hat seine eigene Achse. */
let planDay = 0;   /* 0 = heute, 1 = morgen, 2 = beide Tage (48 h), 3 = sechs Tage; nur fuer diese Seite */
let basis = "energy";
try { if (localStorage.getItem("emPriceBasis") === "total") basis = "total"; } catch (e) {}
const BASIS_TXT = { energy: "Börsenpreis", total: "Endpreis" };

/* Rechteck mit gerundeten Ecken nur oben (rt) oder nur unten (rb) */
function rbar(x, y, w, h, rt, rb) {
  rt = Math.max(0, Math.min(rt, w / 2, h)); rb = Math.max(0, Math.min(rb, w / 2, h - rt));
  const f = (v) => v.toFixed(1);
  return "M" + f(x) + "," + f(y + rt)
    + (rt ? "A" + rt + "," + rt + " 0 0 1 " + f(x + rt) + "," + f(y) : "")
    + "L" + f(x + w - rt) + "," + f(y)
    + (rt ? "A" + rt + "," + rt + " 0 0 1 " + f(x + w) + "," + f(y + rt) : "")
    + "L" + f(x + w) + "," + f(y + h - rb)
    + (rb ? "A" + rb + "," + rb + " 0 0 1 " + f(x + w - rb) + "," + f(y + h) : "")
    + "L" + f(x + rb) + "," + f(y + h)
    + (rb ? "A" + rb + "," + rb + " 0 0 1 " + f(x) + "," + f(y + h - rb) : "") + "Z";
}
/* Kleines Windrad in Weiss, Nabe bei (cx, cy), Hoehe s */
function turbine(g, cx, cy, s) {
  const t = svgEl("g", { transform: "translate(" + cx.toFixed(1) + "," + cy.toFixed(1) + ")", fill: "#fff" }, g);
  svgEl("path", { d: "M-0.8,0L-0.5," + (s * 0.55).toFixed(1) + "L0.5," + (s * 0.55).toFixed(1) + "L0.8,0Z" }, t);
  const bl = (s * 0.42).toFixed(1);
  [0, 120, 240].forEach(a => svgEl("path", { d: "M-1,0L0,-" + bl + "L1,0Z", transform: "rotate(" + (a + 15) + ")" }, t));
  svgEl("circle", { r: 1.4 }, t);
}
function sunIcon(g, cx, cy) {
  svgEl("circle", { cx: cx, cy: cy, r: 6, fill: "#ffd84a", opacity: 0.35 }, g);
  svgEl("circle", { cx: cx, cy: cy, r: 3.4, fill: "#ffd84a" }, g);
}
function mean(vals) {
  const v = vals.filter(ok);
  return v.length ? v.reduce((a, b) => a + b, 0) / v.length : null;
}

function renderPlanCtl() {
  const pr = D.prices, tom = !!(pr && pr.tomorrow);
  /* Morgen ist immer waehlbar: ohne Preise zeigt das Diagramm den Tag leer
   * (Achsen, Raster, gleiche Skala wie heute) statt die Schaltflaeche zu sperren. */
  document.querySelectorAll("#emDay button").forEach(b => {
    b.classList.toggle("on", +b.dataset.d === planDay);
    b.disabled = false;
  });
  $("emDayHint").textContent = tom ? "" : "Preise für morgen ab ~13 Uhr";
  document.querySelectorAll("#emBasis button").forEach(b => b.classList.toggle("on", b.dataset.b === basis));
  $("emLegPrice").textContent = BASIS_TXT[basis] + " (Cent/kWh)";
}

/* Gemeinsames Zeitfenster der drei Energie-Diagramme (Preise & Plan,
 * PV-Prognose, Verbrauchsprofil): folgt Heute | Morgen | 48 h, damit
 * "jetzt"-Strich und Stundenmarken untereinander auf einer Linie liegen. */
function emWindow(now) {
  const d0 = midnight(now, planDay >= 2 ? 0 : planDay),
        d1 = midnight(now, planDay === 3 ? 6 : planDay === 2 ? 2 : planDay + 1);
  return { d0: d0, n: Math.round((d1 - d0) / STEP), now: planDay !== 1 ? (now - d0) / STEP : null };
}
function emXt(d0, n) {
  return (i, narrow) => {
    if (i % 4) return null;
    const hr = new Date((d0 + i * STEP) * 1000).getHours();
    if (planDay === 3) {
      /* sechs Tage: alle 12 h (Telefon nur Mitternacht), Mitternacht mit dem Wochentag */
      if (hr % (narrow ? 24 : 12)) return null;
      return { lab: i === n ? "24" : pad(hr), day: hr === 0 && i < n ? dayTxt(d0 + i * STEP) : null };
    }
    if (planDay === 2) {
      /* 48 h: alle 6 h (Telefon 12 h), um Mitternacht mit dem Wochentag */
      if (hr % (narrow ? 12 : 6)) return null;
      return { lab: i === n ? "24" : pad(hr), day: hr === 0 && i < n ? dayTxt(d0 + i * STEP) : null };
    }
    return hr % (narrow ? 6 : 3) && i !== n ? null : { lab: i === n ? "24" : pad(hr), day: null };
  };
}

function drawPlan() {
  renderPlanCtl();
  const box = $("emPlanChart");
  const pl = D.plan, pr = D.prices, hs = D.hist, now = nowS();
  if (!pl && !pr) { box.innerHTML = '<div class="cv-empty">' + (ERR.prices || ERR.plan ? "keine Daten vom Gerät" : "lädt …") + "</div>"; return; }
  const win = emWindow(now), d0 = win.d0, n = win.n, T = (i) => d0 + i * STEP;
  const mx = pr && pr.mix, mst = mx && (mx.step || STEP);
  /* Wind/Sonne in GW kommen getrennt von den Anteilen und haben eigenes t0;
   * nach einem Neustart fehlen sie ein paar Minuten -- dann bleibt das Feld leer. */
  const gt0 = mx && (mx.gen_t0 || mx.t0);
  /* Vergangenheit aus dem Verlauf des Geraets (/api/em/hist): gemessener
   * SoC und was fuer die Viertelstunde geplant war. Der Plan selbst beginnt
   * immer bei der laufenden Viertelstunde. hflag: Bit 0 = Plan aktiv (nicht: vom Wechselrichter bestaetigt). */
  const q = { energy: [], total: [], act: [], soc: [], hsoc: [], hflag: [], wind: [], sun: [], byd: [] };
  /* Ab hier sind die Preise Prognose (EPEX Predictor), nicht Boersenergebnis */
  const fcT = pr && ok(pr.known) && pr.known < (pr.total || []).length ? pr.t0 + pr.known * (pr.step || STEP) : null;
  const isFc = (t) => fcT !== null && t >= fcT;
  for (let i = 0; i < n; i++) {
    const t = T(i);
    const past = !pl || t < pl.t0;
    let tot = pr ? at(pr.total, pr.t0, pr.step, t) : null;
    if (tot === null && pl) tot = at(pl.price, pl.t0, pl.step, t);
    if (tot === null && hs) tot = at(hs.price, hs.t0, hs.step, t);
    q.total.push(tot);
    q.energy.push(pr ? at(pr.energy, pr.t0, pr.step, t) : null);
    q.act.push(past ? (hs ? at(hs.act, hs.t0, hs.step, t) : null) : at(pl.act, pl.t0, pl.step, t));
    q.hflag.push(past && hs ? at(hs.flags, hs.t0, hs.step, t) : null);
    q.soc.push(pl ? at(pl.soc, pl.t0, pl.step, t) : null);
    q.byd.push(pl && pl.bydc ? at(pl.bydc, pl.t0, pl.step, t) : null);
    q.hsoc.push(hs && t + STEP <= now ? at(hs.soc, hs.t0, hs.step, t) : null);
    q.wind.push(mx ? at(mx.wind_gw, gt0, mst, t) : null);
    q.sun.push(mx ? at(mx.solar_gw, gt0, mst, t) : null);
  }
  /* Die erwartete Linie setzt am letzten gemessenen Punkt an, sonst
   * klafft zwischen gemessen und erwartet eine Viertelstunde Luecke. */
  const socExp = q.soc.slice();
  for (let i = 1; i < n; i++)
    if (ok(socExp[i]) && !ok(socExp[i - 1]) && ok(q.hsoc[i - 1])) { socExp[i - 1] = q.hsoc[i - 1]; break; }
  /* Ein Balken je Viertelstunde (G = 1); G = 4 gaebe Stundenbalken aus dem
   * Mittel der Viertelstunden -- so war es zuerst, der Betreiber will den
   * 15-min-Takt. Alles darunter rechnet mit G statt mit einer festen 4. */
  const G = 1;
  const hours = [];
  for (let i = 0; i < n; i += G) {
    const sl = (a) => a.slice(i, Math.min(n, i + G));
    hours.push({ i: i, k: Math.min(G, n - i), p: mean(sl(q[basis])), wind: mean(sl(q.wind)), sun: mean(sl(q.sun)), fc: isFc(T(i)) });
  }
  /* Skalen ueber BEIDE Tage: Heute und Morgen sollen beim Umschalten
   * vergleichbar bleiben, also dieselbe ct- und GW-Achse haben. */
  const ps = [], gen = [];
  {
    const dA = midnight(now, 0), nA = Math.round((midnight(now, planDay === 3 ? 6 : 2) - dA) / STEP);
    for (let i = 0; i < nA; i++) {
      const t = dA + i * STEP;
      let v = basis === "energy" ? (pr ? at(pr.energy, pr.t0, pr.step, t) : null)
                                 : (pr ? at(pr.total, pr.t0, pr.step, t) : null);
      if (v === null && basis !== "energy" && pl) v = at(pl.price, pl.t0, pl.step, t);
      if (ok(v)) ps.push(v);
      const w = mx ? at(mx.wind_gw, gt0, mst, t) : null, s = mx ? at(mx.solar_gw, gt0, mst, t) : null;
      if (ok(w) || ok(s)) gen.push((ok(w) ? w : 0) + (ok(s) ? s : 0));
    }
    if (!gen.length) gen.push(0);
  }
  const dayHasPrice = hours.some(h => ok(h.p));
  const pastH = (h) => T(h.i + h.k) <= now;
  const cfg = D.cfg;
  const hasGen = hours.some(h => ok(h.wind) || ok(h.sun));
  /* Energy-Charts veroeffentlicht Wind/Sonne fuer morgen erst im Laufe des
   * Nachmittags/Abends -- das Geraet fragt ab 12 Uhr alle 45 min nach. */
  const tmrw0 = midnight(now, 1);
  const genTmrw = hours.some(h => T(h.i) >= tmrw0 && (ok(h.wind) || ok(h.sun)));
  const GEN_LATER = "Wind/Sonne für morgen: Energy-Charts veröffentlicht sie meist am Abend";

  chart(box, {
    n: n, snap: G, now: win.now, aligned: true, xt: emXt(d0, n),
    panels: [
      { h: 140, hn: 80, min: 0, max: Math.max(5, Math.max.apply(null, gen)), step: Math.max(5, niceStep(Math.max(5, Math.max.apply(null, gen)), 3)),
        invert: true, right: true, unit: "GW",   /* Achse auch am leeren Tag: gleiche Skala */
        draw: (c) => {
          const note = (x, txt) => {
            const t = svgEl("text", { x: x, y: c.top + c.h / 2 + 4, "text-anchor": "middle" }, c.g);
            t.textContent = txt;
            if (box.clientWidth < 500) t.setAttribute("font-size", "10");
          };
          if (!hasGen) {
            note(c.x(c.n / 2), planDay === 1 ? GEN_LATER : "Wind- und Sonnenprognose folgt");
            return;
          }
          if (planDay === 2 && !genTmrw) note(c.x(c.n * 0.75), box.clientWidth < 500 ? "morgen: folgt am Abend" : GEN_LATER);
          const bw = c.sw * G, gap = bw >= 8 ? 2 : bw >= 3 ? 1 : 0, w = bw - gap;
          hours.forEach(h => {
            const wv = ok(h.wind) ? h.wind : 0, sv = ok(h.sun) ? h.sun : 0;
            if (!ok(h.wind) && !ok(h.sun)) return;
            const x0 = c.x(h.i) + gap / 2, yW = c.y(wv), yS = c.y(wv + sv);
            const g = svgEl("g", { opacity: pastH(h) ? 0.45 : null }, c.g);
            const sunH = yS - yW - gap;      /* Luft zwischen Wind und Sonne */
            const sunOn = sv > 0 && sunH >= 1, r = w >= 8 ? 4 : 1;
            if (wv > 0) svgEl("path", { d: rbar(x0, c.top, w, yW - c.top, 0, sunOn ? 0 : r), fill: "var(--wind)" }, g);
            if (sunOn) svgEl("path", { d: rbar(x0, yW + gap, w, sunH, 0, r), fill: "var(--sun)" }, g);
            const s = Math.min(14, w - 2);
            if (wv > 0 && w >= 9 && yW - c.top >= s + 6) turbine(g, x0 + w / 2, yW - 3 - s * 0.55, s);
            if (sunOn && w >= 10 && sunH >= 15) sunIcon(g, x0 + w / 2, yW + gap + sunH / 2);
          });
        } },
      { h: 170, hn: 150, min: Math.min(0, ps.length ? Math.min.apply(null, ps) : 0), max: Math.max(10, ps.length ? Math.max.apply(null, ps) : 10),
        unit: "ct", gap: 12, step: niceStep(Math.max(10, ps.length ? Math.max.apply(null, ps) : 10), 5),
        draw: (c) => {
          const bw = c.sw * G, gap = bw >= 8 ? 2 : bw >= 3 ? 1 : 0, w = bw - gap, base = c.y(Math.max(c.lo, 0)), r = w >= 8 ? 4 : w >= 3 ? 1 : 0;
          if (!dayHasPrice) {
            svgEl("text", { x: c.x(c.n / 2), y: c.top + c.h / 2 + 4, "text-anchor": "middle" }, c.g)
              .textContent = planDay === 1 ? "Preise für morgen ab ~13 Uhr" : "keine Preise";
          } else if (planDay === 2 && !(pr && pr.tomorrow) && fcT === null) {
            /* 48 h ohne Preise fuer morgen: die rechte Haelfte bleibt leer */
            svgEl("text", { x: c.x(c.n * 0.75), y: c.top + c.h / 2 + 4, "text-anchor": "middle" }, c.g)
              .textContent = "Preise für morgen ab ~13 Uhr";
          }
          hours.forEach(h => {
            if (!ok(h.p)) return;
            const x0 = c.x(h.i) + gap / 2, Y = c.y(Math.max(c.lo, Math.min(c.hi, h.p)));
            /* Prognose blass: geplant wird damit, sicher ist sie nicht */
            const g = svgEl("g", { opacity: pastH(h) ? 0.45 : h.fc ? 0.45 : null }, c.g);
            const up = h.p >= 0, bh = Math.abs(base - Y);
            if (bh >= 0.5) svgEl("path", { d: up ? rbar(x0, Y, w, bh, r, 0) : rbar(x0, base, w, bh, 0, r), fill: "var(--price)" }, g);
            if (!up) return;
            /* Wert in der Saeule: waagrecht, wenn Platz ist, sonst senkrecht,
             * sonst gar nicht -- dann bleibt der Tooltip. */
            const txt = num(h.p, 2), cx = x0 + w / 2;
            if (w >= 26) {
              if (bh >= 18) svgEl("text", { x: cx, y: Y + 14, "text-anchor": "middle", class: "em-pl" }, g).textContent = txt;
            } else if (w >= 9) {
              /* schmale Viertelstundenbalken: kleinere Schrift, damit der
               * senkrechte Wert nicht in den Nachbarbalken laeuft */
              const fs = w >= 13 ? 12 : 10, dx = fs * 0.35;
              const t = svgEl("text", { x: cx + dx, y: Y + 4, "text-anchor": "end", class: "em-pl",
                                         style: "font-size:" + fs + "px",
                                         transform: "rotate(-90 " + (cx + dx).toFixed(1) + " " + (Y + 4).toFixed(1) + ")" }, g);
              t.textContent = txt;
              const len = t.getComputedTextLength ? t.getComputedTextLength() : 32;
              if (bh < len + 7) t.remove();
            }
          });
          /* Grenze Boersenergebnis | Prognose */
          if (fcT !== null && fcT > T(0) && fcT < T(n)) {
            const xf = c.x((fcT - T(0)) / STEP);
            svgEl("line", { x1: xf, x2: xf, y1: c.top, y2: c.top + c.h, stroke: "var(--mut)", "stroke-width": 1,
                            "stroke-dasharray": "3 3" }, c.g);
            svgEl("text", { x: xf + 4, y: c.top + 11, class: "em-pl", style: "fill:var(--mut);font-size:11px" }, c.g)
              .textContent = "Prognose";
          }
        } },
      { h: 7, bare: true, min: 0, max: 1, gap: 2,
        draw: (c) => q.act.forEach((a, i) => {
          if (a !== 1 && a !== 2) return;
          /* Vergangen und nicht ausgefuehrt (Schattenbetrieb, Handbedienung): blass */
          const done = q.hflag[i] === null || (q.hflag[i] & 1);
          svgEl("rect", { x: c.x(i), y: c.top, width: c.sw + 0.3, height: c.h, fill: ACT[a].col,
                          opacity: done ? null : 0.35 }, c.g);
        }) },
      { h: 4, bare: true, min: 0, max: 1, gap: 1,
        draw: (c) => q.byd.forEach((a, i) => {
          if (a !== 1) return;
          svgEl("rect", { x: c.x(i), y: c.top, width: c.sw + 0.3, height: c.h, fill: "var(--s5)" }, c.g);
        }) },
      { title: "Deye-SoC [%]", h: 90, hn: 70, min: 0, max: 100, step: 50,
        draw: (c) => {
          if (cfg) [cfg.soc_min, cfg.soc_max].forEach((v, k) => {
            if (!ok(v)) return;
            svgEl("line", { x1: c.x(0), x2: c.x(c.n), y1: c.y(v), y2: c.y(v), stroke: "var(--bdi)", "stroke-width": 1,
                            "stroke-dasharray": "2 3" }, c.g);
            svgEl("text", { x: c.x(c.n) - 2, y: c.y(v) - 4, "text-anchor": "end" }, c.g)
              .textContent = (k ? "max " : "min ") + num(v) + " %";
          });
          line(c, socExp, SOC_COL);
          line(c, q.hsoc, MEAS_COL);
        },
        dots: (i) => {
          const k = Math.min(n - 1, i + Math.floor(G / 2));
          return [{ v: q.hsoc[k], col: MEAS_COL }, { v: q.soc[k], col: SOC_COL }];
        } },
    ],
    tip: (i) => {
      const h = hours[Math.floor(i / G)];
      if (!h) return null;
      const rows = [];
      let any = false;
      for (let k = h.i; k < h.i + h.k; k++) {
        if (ok(q.energy[k]) || ok(q.total[k])) any = true;
        const a = q.act[k];
        const shadow = q.hflag[k] !== null && !(q.hflag[k] & 1) && (a === 1 || a === 2) ? ' <span class="m">nur geplant</span>' : "";
        rows.push("<tr><td>" + hm(T(k)) + "</td><td>" + num(q.energy[k], 2) + "</td><td>" + num(q.total[k], 2)
          + (isFc(T(k)) ? ' <span class="m">Prognose</span>' : "") + "</td><td>"
          + (a === 1 || a === 2 ? sk(ACT[a].col) + ACT[a].name + shadow : (a === 0 ? '<span class="m">Normal</span>' : ""))
          + (q.byd[k] === 1 ? " " + sk("var(--s5)") + "BYD lädt" : "") + "</td></tr>");
      }
      if (!any && !ok(h.wind) && !ok(h.sun)) return null;
      let s = "<b>" + dayTxt(T(h.i)) + " " + hm(T(h.i)) + "–" + hm(T(h.i + h.k)).replace(/^00:00$/, "24:00") + "</b>";
      s += '<table class="em-tt"><tr><th></th><th>Börse</th><th>Endpreis</th><th></th></tr>' + rows.join("") + "</table>";
      s += '<span class="m">ct/kWh</span>';
      if (ok(h.wind)) s += "<br>" + sk("var(--wind)") + "<b>" + num(h.wind, 1) + ' GW</b> <span class="m">Wind</span>';
      if (ok(h.sun)) s += "<br>" + sk("var(--sun)") + "<b>" + num(h.sun, 1) + ' GW</b> <span class="m">Sonne</span>';
      const ren = mean([0, 1, 2, 3].slice(0, h.k).map(k => { const m = mixAt(T(h.i + k)); return m ? m.ren : null; }));
      if (ok(ren)) s += "<br><b>" + num(ren) + ' %</b> <span class="m">erneuerbar im Netz</span>';
      const hsoc = q.hsoc[h.i + h.k - 1], soc = q.soc[h.i + h.k - 1];
      if (ok(hsoc)) s += "<br>" + lk(MEAS_COL) + "<b>" + num(hsoc) + ' %</b> <span class="m">Deye-SoC am Ende (gemessen)</span>';
      else if (ok(soc)) s += "<br>" + lk(SOC_COL) + "<b>" + num(soc) + ' %</b> <span class="m">Deye-SoC am Ende (erwartet)</span>';
      return s;
    },
  });

  /* Kopfzeile und Infozeile -- ueber den ganzen Plan, nicht nur den Tag */
  let nl = 0, nh = 0, first = null;
  if (pl && pl.act) pl.act.forEach((a, k) => {
    const t = pl.t0 + k * (pl.step || STEP);
    if (t + STEP <= now) return;
    if (a === 2) { nl++; if (first === null) first = t; }
    if (a === 1) nh++;
  });
  const p = priceNow(now);
  $("emPlanSum").textContent = (p !== null ? "jetzt " + num(p, 1) + " ct" : "")
    + (first !== null ? " · Laden ab " + (first > midnight(now, 1) - 1 ? dayTxt(first) + " " : "") + hm(first) : "");
  const parts = [planDay >= 2 ? dayTxt(d0) + "–" + dayTxt(midnight(now, planDay === 3 ? 5 : 1)) : dayTxt(d0)];
  if (pr) parts.push("Preise " + srcName(pr.src)
                     + (pr.fetched ? ", geholt " + hm(pr.fetched) : "") + (pr.err ? ' – <span class="pos">' + esc(pr.err) + "</span>" : ""));
  if (fcT !== null) parts.push("Prognose ab " + dayTxt(fcT) + " " + hm(fcT)
                               + (pr.fc_fetched ? " (EPEX Predictor, " + hm(pr.fc_fetched) + ")" : ""));
  if (pl && pl.byd_grid && pl.byd_grid.on)
    parts.push(pl.byd_grid.from ? "BYD lädt " + (pl.byd_grid.from > midnight(now, 1) - 1 ? dayTxt(pl.byd_grid.from) + " " : "")
                                  + hm(pl.byd_grid.from) + "–" + hm(pl.byd_grid.to) + (ok(pl.byd_grid.need) ? " (" + num(pl.byd_grid.need, 1) + " kWh fehlen)" : "")
                                : "BYD: kein Netzladen nötig");
  if (pl && pl.cut) parts.push('<span class="pos">Planer: Rechenbudget erreicht, Plan vereinfacht</span>');
  else if (ERR.prices) parts.push('<span class="pos">Preise: ' + esc(ERR.prices) + "</span>");
  if (pl && pl.act) parts.push("geplant: " + num(nl / 4, 2) + " h Laden, " + num(nh / 4, 2) + " h Halten");
  $("emPlanInfo").innerHTML = parts.join(" · ");
}
document.querySelectorAll("#emDay button").forEach(b => b.addEventListener("click", () => {
  planDay = +b.dataset.d;
  redraw(true);
}));
document.querySelectorAll("#emBasis button").forEach(b => b.addEventListener("click", () => {
  basis = b.dataset.b;
  try { localStorage.setItem("emPriceBasis", basis); } catch (e) {}
  redraw(true);
}));

/* ---------- PV-Prognose ---------- */
/* Gemessene Energie [kWh] und Abdeckung [%] von Feld j in der Viertelstunde
 * ab t; null, wenn dort nichts gemessen wurde (Zukunft, Display aus). */
function measAt(fc, j, t) {
  const q = fc && fc.planes && fc.planes[j];
  if (!q || !q.mkwh || !ok(fc.meas_t0)) return null;
  const k = Math.floor((t - fc.meas_t0) / STEP);
  if (k < 0 || k >= q.mkwh.length || !ok(q.mkwh[k]) || !(q.mcov[k] > 0)) return null;
  return { kwh: +q.mkwh[k], cov: q.mcov[k] };
}
/* Mittlere gemessene Leistung [kW] in der Viertelstunde ab t, Summe der
 * Felder mit Messung; null ohne jede Messung. */
function measKw(fc, t) {
  let s = null;
  (fc.planes || []).forEach((q, j) => {
    const m = measAt(fc, j, t);
    if (m) s = (s || 0) + m.kwh / (STEP / 3600 * m.cov / 100);
  });
  return s;
}
function drawPv() {
  const box = $("emPvChart"), fc = D.fc, now = nowS();
  const planes = (fc && fc.planes) || [], dwd = fc && fc.dwd;
  $("emPvLegend").innerHTML = planes.map((q, j) => '<span class="cv-key"><i class="sq" style="background:' + PCOL[j % 6] + '"></i>'
    + esc(q.name) + "</span>").join("") + '<span class="cv-key"><i style="background:' + REN_COL + '"></i>Netz: Anteil erneuerbar</span>'
    + (dwd ? DWD_KEY + "Prognose DWD (Summe)</span>" : "")
    + '<span class="cv-key"><i style="background:' + MEAS_COL + '"></i>gemessen (Summe)</span>'
    + '<span class="cv-key"><i class="dash"></i>jetzt</span>';
  if (!fc) { box.innerHTML = '<div class="cv-empty">' + (ERR.fc ? "Prognose nicht verfügbar: " + esc(ERR.fc) : "lädt …") + "</div>"; }
  else if (!planes.length) { box.innerHTML = '<div class="cv-empty">Keine PV-Felder eingerichtet – siehe Einstellungen.</div>'; }
  else {
    const win = emWindow(now), d0 = win.d0, n = win.n, T = (i) => d0 + i * STEP;
    const ser = planes.map(q => { const a = []; for (let i = 0; i < n; i++) a.push(at(q.kw, fc.t0, fc.step, T(i))); return a; });
    const ren = [], meas = [], dw = [];
    let mx = 1;
    for (let i = 0; i < n; i++) {
      const m = mixAt(T(i));
      ren.push(m ? m.ren : null);
      meas.push(measKw(fc, T(i)));
      dw.push(dwd ? at(dwd.total, dwd.t0, fc.step, T(i)) : null);
      let s = 0;
      ser.forEach(a => { if (ok(a[i])) s += a[i]; });
      mx = Math.max(mx, s, ok(meas[i]) ? meas[i] : 0, ok(dw[i]) ? dw[i] : 0);
    }
    chart(box, {
      n: n, now: win.now, aligned: true, xt: emXt(d0, n),
      panels: [
        { title: "PV-Leistung [kW]", h: 170, hn: 130, min: 0, max: mx,
          draw: (c) => { stack(c, ser, planes.map((q, j) => PCOL[j % 6])); line(c, dw, DWD_COL, "5 3"); line(c, meas, MEAS_COL); },
          dots: (i) => { let s = 0; return ser.map((a, j) => { if (!ok(a[i])) return { v: null }; s += a[i]; return { v: s, col: PCOL[j % 6] }; })
                           .concat([{ v: dw[i], col: DWD_COL }, { v: meas[i], col: MEAS_COL }]); } },
        { title: "Netz: Anteil erneuerbar [%]", h: 64, hn: 54, min: 0, max: 100, step: 50,
          draw: (c) => area(c, ren, REN_COL), dots: (i) => [{ v: ren[i], col: REN_COL }] },
      ],
      tip: (i) => {
        let h = slotTxt(T(i)), s = 0, any = false;
        ser.forEach((a, j) => {
          if (!ok(a[i])) return;
          any = true; s += a[i];
          const me = measAt(fc, j, T(i));
          h += "<br>" + sk(PCOL[j % 6]) + "<b>" + num(a[i], 2) + " kW</b> " + '<span class="m">' + esc(planes[j].name)
             + (me ? " · gemessen " + num(me.kwh / (STEP / 3600 * me.cov / 100), 2) + " kW" : "") + "</span>";
        });
        if (any && ser.length > 1) h += '<br><b>' + num(s, 2) + ' kW</b> <span class="m">Summe Open-Meteo</span>';
        if (ok(dw[i])) h += "<br>" + lk(DWD_COL) + "<b>" + num(dw[i], 2) + ' kW</b> <span class="m">Summe DWD</span>';
        if (ok(meas[i])) h += "<br>" + lk(MEAS_COL) + "<b>" + num(meas[i], 2) + ' kW</b> <span class="m">gemessen</span>';
        const m = mixAt(T(i));
        if (m) h += "<br>" + lk(REN_COL) + "<b>" + num(m.ren) + ' %</b> <span class="m">erneuerbar · Sonne '
                  + num(m.solar) + " % · Wind " + num(m.wind) + " %</span>";
        return any || m || ok(dw[i]) ? h : null;
      },
    });
  }
  /* Tabelle je Feld */
  let h = "", t = [0, 0, 0], w = [0, 0];
  /* NaN statt einer Teilsumme, sobald ein Feld unbekannt ist */
  const dq = (j, k) => { const q = dwd && dwd.planes && dwd.planes[j]; return q && ok(q[k]) ? +q[k] : NaN; };
  planes.forEach((q, j) => {
    h += '<tr><td><span class="em-dot" style="background:' + PCOL[j % 6] + ';width:10px;height:10px;margin-right:6px;"></span>'
      + esc(q.name) + "</td><td>" + num(q.kwh_today, 1) + "</td><td>" + num(dq(j, "kwh_today"), 1) + "</td><td>" + num(q.meas_kwh_today, 1) + "</td><td>"
      + num(q.kwh_tomorrow, 1) + "</td><td>" + num(dq(j, "kwh_tomorrow"), 1) + "</td><td>" + num(q.cal, 2) + "</td></tr>";
    ["kwh_today", "meas_kwh_today", "kwh_tomorrow"].forEach((k, m) => { if (ok(q[k])) t[m] += +q[k]; });
    w[0] += dq(j, "kwh_today"); w[1] += dq(j, "kwh_tomorrow");
  });
  if (planes.length > 1)
    h += '<tr class="sum"><td>Summe</td><td>' + num(t[0], 1) + "</td><td>" + num(w[0], 1) + "</td><td>" + num(t[1], 1) + "</td><td>" + num(t[2], 1)
      + "</td><td>" + num(w[1], 1) + "</td><td></td></tr>";
  $("emPvBody").innerHTML = h || '<tr><td colspan="7" class="hint">–</td></tr>';
  $("emPvSum").textContent = planes.length ? "heute " + num(t[0], 1) + " kWh · morgen " + num(t[2], 1) + " kWh" : "";
  $("emPvInfo").innerHTML = fc ? ("Open-Meteo" + (fc.fetched ? ", geholt " + hm(fc.fetched) : "")
    + " · Korrekturfaktor = gemessen/vorhergesagt, gelernt je Feld"
    + (fc.err ? ' – <span class="pos">' + esc(fc.err) + "</span>" : "")
    + (dwd ? "<br>DWD MOSMIX" + (dwd.station ? ", Station " + esc(dwd.station) + (ok(dwd.dist_km) ? " (" + num(dwd.dist_km, 0) + " km)" : "") : "")
             + (dwd.fetched ? ", geholt " + hm(dwd.fetched) : "") + " · nur zum Vergleich, der Plan rechnet mit Open-Meteo"
             + (dwd.err ? ' – <span class="pos">' + esc(dwd.err) + "</span>" : "") : "")) : "";
}

/* ---------- PV-Tagesenergie kumuliert ----------
 * Ist (gemessen) gegen Prognose, je Tag ab Mitternacht aufsummiert -- im
 * 48-h-Fenster beginnt der zweite Tag wieder bei 0. Verglichen werden nur
 * Felder mit eigener Messung, sonst stuende Ist gegen eine zu grosse Prognose. */
function drawPvE() {
  const box = $("emPvEChart"), fc = D.fc, now = nowS();
  const cp = (D.cfg && D.cfg.planes) || [];
  const planes = (fc && fc.planes) || [], dwd = fc && fc.dwd;
  const use = planes.map((q, j) => !cp[j] || cp[j].meter !== -1);
  const names = planes.filter((q, j) => use[j]).map(q => q.name).join("+");
  const nUse = use.filter(Boolean).length;
  $("emPvELegend").innerHTML = '<span class="cv-key"><i class="sq" style="background:' + IST_COL + '"></i>Ist kumuliert</span>'
    + '<span class="cv-key"><i style="background:' + PROG_COL + '"></i>Open-Meteo kumuliert</span>'
    + (dwd ? DWD_KEY + "DWD kumuliert</span>" : "")
    + '<span class="cv-key"><i class="dash"></i>jetzt</span>';
  if (!fc) { box.innerHTML = '<div class="cv-empty">' + (ERR.fc ? "Prognose nicht verfügbar: " + esc(ERR.fc) : "lädt …") + "</div>"; return; }
  if (!names) { box.innerHTML = '<div class="cv-empty">Kein PV-Feld mit Messung – siehe Einstellungen.</div>'; return; }
  const win = emWindow(now), d0 = win.d0, n = win.n, T = (i) => d0 + i * STEP;
  const ist = [], prog = [], dw = [];
  let day = null, ci = 0, cp0 = 0, mx = 0.5, dw0 = 0, dwNow = null, istNow = null, progNow = null, progDay = {}, cov = 0, slots = 0;
  for (let i = 0; i < n; i++) {
    const t = T(i), dd = midnight(t);
    if (dd !== day) { day = dd; ci = 0; cp0 = 0; dw0 = 0; }
    let pk = null, dk = dwd ? 0 : NaN;
    planes.forEach((q, j) => {
      if (!use[j]) return;
      const dq = dwd && dwd.planes && dwd.planes[j], dv = dq ? at(dq.kw, dwd.t0, fc.step, t) : null;
      dk += ok(dv) ? dv : NaN;
      const v = at(q.kw, fc.t0, fc.step, t);
      if (ok(v)) pk = (pk || 0) + v;
    });
    if (ok(pk)) cp0 += pk * STEP / 3600;
    prog.push(ok(pk) || cp0 > 0 ? cp0 : null);
    progDay[dd] = cp0;
    /* fehlt eine Stunde, ist die Tagessumme ab dort unbekannt (NaN bleibt) */
    dw0 += dk * STEP / 3600;
    dw.push(ok(dw0) ? dw0 : null);
    /* Ist nur bis zur laufenden Viertelstunde, und nur am gemessenen Tag */
    const measured = ok(fc.meas_t0) && dd === fc.meas_t0 && t <= now;
    if (measured) {
      let c = 0;
      planes.forEach((q, j) => {
        if (!use[j]) return;
        const m = measAt(fc, j, t);
        if (m) { ci += m.kwh; c += m.cov; }
      });
      cov += c / nUse; slots++;
      ist.push(ci);
      istNow = ci;
      if (t + STEP > now) {
        progNow = cp0 - (ok(pk) ? pk * (t + STEP - now) / 3600 : 0);
        dwNow = dw0 - dk * (t + STEP - now) / 3600;
      }
    } else ist.push(null);
    mx = Math.max(mx, cp0, ok(ist[i]) ? ist[i] : 0, ok(dw[i]) ? dw[i] : 0);
  }
  const covPct = slots ? cov / slots : 0;
  chart(box, {
    n: n, now: win.now, aligned: true, xt: emXt(d0, n),
    panels: [
      { title: box.clientWidth < 500 ? "Tagesenergie [kWh]" : "Tagesenergie kumuliert (" + esc(names) + ") [kWh]", h: 190, hn: 150, min: 0, max: mx * 1.05,
        draw: (c) => { area(c, ist, IST_COL); line(c, prog, PROG_COL); line(c, dw, DWD_COL, "5 3"); },
        dots: (i) => [{ v: ist[i], col: IST_COL }, { v: prog[i], col: PROG_COL }, { v: dw[i], col: DWD_COL }] },
    ],
    tip: (i) => {
      if (!ok(ist[i]) && !ok(prog[i])) return null;
      let h = "bis " + dayTxt(T(i)) + " " + hm(T(i) + STEP);
      if (ok(ist[i])) h += "<br>" + sk(IST_COL) + "<b>" + num(ist[i], 2) + ' kWh</b> <span class="m">Ist</span>';
      if (ok(prog[i])) h += "<br>" + lk(PROG_COL) + "<b>" + num(prog[i], 2) + ' kWh</b> <span class="m">Open-Meteo</span>';
      if (ok(dw[i])) h += "<br>" + lk(DWD_COL) + "<b>" + num(dw[i], 2) + ' kWh</b> <span class="m">DWD</span>';
      if (ok(ist[i]) && ok(prog[i]) && prog[i] > 0.05)
        h += '<br><span class="m">Ist/Open-Meteo ' + num(ist[i] / prog[i] * 100) + " %</span>";
      return h;
    },
  });
  const today = midnight(now), pd = progDay[today];
  $("emPvESum").textContent = ok(istNow) ? "Ist " + num(istNow, 1) + " kWh · Prognose bis jetzt " + num(progNow, 1) + " kWh" : "";
  $("emPvEInfo").innerHTML = (ok(istNow)
      ? "Bis jetzt: Ist <b>" + num(istNow, 2) + " kWh</b>, Open-Meteo <b>" + num(progNow, 2) + " kWh</b>"
        + (progNow > 0.05 ? " (" + num(istNow / progNow * 100) + " %)" : "")
        + (ok(dwNow) ? ", DWD <b>" + num(dwNow, 2) + " kWh</b>" + (dwNow > 0.05 ? " (" + num(istNow / dwNow * 100) + " %)" : "")
                     : dwd ? ", DWD heute unvollständig" : "") + " · "
      : "")
    + (ok(pd) ? "Prognose ganzer Tag " + num(pd, 1) + " kWh" : "")
    + (ok(istNow) && covPct < 97
       ? ' · <span class="pos">Messung lückenhaft (' + num(covPct) + " % des Tages bis jetzt erfasst, z. B. Display aus): Ist zu niedrig</span>" : "")
    + '<span class="nomob"><br>Prognose = aktuelle, kalibrierte Prognose (wird stündlich neu geholt), nicht die vom Morgen.</span>';
}

/* ---------- Verbrauchsprofil ---------- */
/* Last nach Temperatur (load_weather): nur bei klarem Zusammenhang */
function wxTxt(wx, long) {
  if (!wx) return "";
  if (!wx.ok) return long ? " · Temperatur: kein klarer Zusammenhang mit dem Verbrauch"
                            + (wx.n ? " (" + num(wx.n) + " Tage, r² " + num(wx.r2, 2) + ")" : "") + (wx.err ? " – " + wx.err : "") : "";
  const d = (wx.days || []).slice(0, 2).map((e, k) => (k ? "morgen " : "heute ") + num(e.t, 1) + " °C ×" + num(e.f, 2)).join(", ");
  return long ? " · Temperatur: +" + num(wx.kwh_per_k, 2) + " kWh je Tag und Grad unter 15 °C (" + num(wx.n) + " Tage, r² "
                + num(wx.r2, 2) + ") – " + d
              : " · " + d;
}
function drawLoad() {
  const box = $("emLoadChart"), ld = D.load, now = nowS();
  if (!ld) { box.innerHTML = '<div class="cv-empty">' + (ERR.load ? "Profil nicht verfügbar: " + esc(ERR.load) : "lädt …") + "</div>"; return; }
  const wd = (ld.wd || []).slice(0, 96), we = (ld.we || []).slice(0, 96);
  while (wd.length < 96) wd.push(null);
  while (we.length < 96) we.push(null);
  const all = wd.concat(we).filter(ok);
  const day = new Date().getDay(), isWe = day === 0 || day === 6;
  /* Woher das Profil kommt: Durchschnitt der gespeicherten Tage (Langzeit-
   * speicher, ab 3 Tagen je Typ) oder noch das gleitende Mittel. */
  const src = ld.src || [0, 0], ad = ld.avg_days || [0, 0];
  const kind = (k, name, pl) => src[k]
    ? "Durchschnitt von " + num(ad[k]) + " " + (ad[k] === 1 ? name : pl)
    : "gleitendes Mittel (" + name + "-Durchschnitt ab 3 gespeicherten Tagen)";
  const df = (s) => { const p = String(s || "").split("-"); return p.length === 3 ? p[2] + "." + p[1] + "." + p[0] : ""; };
  const longTxt = "Werktag: " + kind(0, "Werktag", "Werktagen") + " · Wochenende: " + kind(1, "Wochenendtag", "Wochenendtagen")
    + " (je die letzten ~6 Wochen, Ausreißer gekappt)"
    + (ld.hist_ok ? " · Langzeitspeicher: " + num(ld.hist_days) + " Tage" + (ld.hist_from ? " seit " + df(ld.hist_from) : "")
                  : " · kein Langzeitspeicher")
    + " · heute gilt das " + (isWe ? "Wochenend" : "Werktags") + "profil"
    + wxTxt(ld.wx, true);
  /* Am Telefon nur das Wesentliche */
  const shortTxt = (src[0] ? "Werktag Ø " + num(ad[0]) + " Tage" : "Werktag: gleitend") + " · "
    + (src[1] ? "Wochenende Ø " + num(ad[1]) + " Tage" : "Wochenende: gleitend")
    + (ld.hist_ok ? " · " + num(ld.hist_days) + " Tage gespeichert" : "") + wxTxt(ld.wx, false);
  $("emLoadInfo").innerHTML = '<span class="nomob">' + esc(longTxt) + '</span><span class="mobonly">' + esc(shortTxt) + "</span>";
  $("emLoadSum").textContent = ld.hist_ok ? num(ld.hist_days) + " Tage gespeichert" : "";
  if (!all.length) { box.innerHTML = '<div class="cv-empty">Noch kein Tag gelernt – das Profil füllt sich mit jedem vollen Tag.</div>'; return; }
  /* Gelernt wird ein TAGESprofil je Viertelstunde, getrennt nach Werktag und
   * Wochenende. Im gemeinsamen Fenster (Heute | Morgen | 48 h) bekommt jeder
   * Tag das Profil seines Typs -- genau die Kurve, mit der der Planer
   * rechnet. Das jeweils andere Profil steht nur blass zum Vergleich daneben;
   * zwei gleichwertige Linien ueber 48 h sahen aus wie doppelte Daten. */
  const win = emWindow(now), d0 = win.d0, n = win.n, T = (i) => d0 + i * STEP;
  const qix = (t) => { const d = new Date(t * 1000); return d.getHours() * 4 + Math.floor(d.getMinutes() / 15); };
  const weekendAt = (t) => { const g = new Date(t * 1000).getDay(); return g === 0 || g === 6; };
  const exp = [], alt = [], meas = [], today = midnight(now);
  /* Wetter: der Planer nimmt das Profil mal dem Temperaturfaktor des Tages */
  const wxd = (ld.wx && ld.wx.days) || [];
  const dkey = (t) => { const d = new Date(t * 1000); return Math.round(Date.UTC(d.getFullYear(), d.getMonth(), d.getDate()) / 86400000); };
  const wxf = (t) => { const e = wxd.find(x => x.day === dkey(t)); return e && ok(e.f) ? e.f : 1; };
  for (let i = 0; i < n; i++) {
    const k = qix(T(i)), w = weekendAt(T(i)), pv0 = w ? we[k] : wd[k];
    exp.push(ok(pv0) ? pv0 * wxf(T(i)) : pv0);
    alt.push(w ? wd[k] : we[k]);
    meas.push(midnight(T(i)) === today && ld.today && ok(ld.today[k]) ? ld.today[k] : null);
  }
  const mxm = meas.filter(ok);
  chart(box, {
    n: n, now: win.now, aligned: true, xt: emXt(d0, n),
    panels: [{ title: "Hausverbrauch [kW]", h: 170, hn: 130, min: 0, max: Math.max(0.5, Math.max.apply(null, all.concat(mxm))),
               draw: (c) => {
                 const d = pathOf(c, alt);
                 if (d) svgEl("path", { d: d, fill: "none", stroke: "var(--bdi)", "stroke-width": 1.5,
                                        "stroke-dasharray": "3 3", opacity: 0.8 }, c.g);
                 line(c, exp, "var(--s1)");
                 line(c, meas, "var(--fg)");
               },
               dots: (i) => [{ v: exp[i], col: "var(--s1)" }, { v: meas[i], col: "var(--fg)" }] }],
    tip: (i) => {
      const w = weekendAt(T(i));
      return slotTxt(T(i))
               + "<br>" + lk("var(--s1)") + "<b>" + num(exp[i], 2) + ' kW</b> <span class="m">erwartet ('
               + (w ? "Wochenendprofil" : "Werktagsprofil") + ")</span>"
               + (ok(meas[i]) ? "<br>" + lk("var(--fg)") + "<b>" + num(meas[i], 2) + ' kW</b> <span class="m">gemessen</span>' : "")
               + '<br><span class="m">zum Vergleich ' + (w ? "Werktag" : "Wochenende") + ": " + num(alt[i], 2) + " kW</span>";
    },
  });
}

/* ---------- Fronius / BYD ---------- */
const CHA_ST = { 1: "aus", 2: "leer", 3: "entlädt", 4: "lädt", 5: "voll", 6: "hält", 7: "Test" };
function renderFr() {
  const f = D.fr, allow = !!(D.cfg && D.cfg.byd_ctrl);
  if (!f) { $("emFrKv").innerHTML = '<p class="hint">' + (ERR.fr ? "nicht verfügbar: " + esc(ERR.fr) : "lädt …") + "</p>"; return; }
  const ctl = [];
  if (f.ctl_mod & 1) ctl.push("Laden begrenzt");
  if (f.ctl_mod & 2) ctl.push("Entladen begrenzt");
  const rows = [
    ["Verbindung", f.ok ? "ok · " + esc(f.ip) : f.err ? '<span class="pos">keine: ' + esc(f.err) + "</span>" : "wird gelesen …"],
    ["SunSpec-Speichermodell ab Register", esc(f.addr)],
    ["Ladestand BYD", num(f.soc, 1) + " %"],
    frSl("reserve", "Reserve (MinRsvPct)", f.ok ? f.reserve : null, 0, 100, 1, allow && f.ok, (v) => num(v) + " %"),
    ["Zustand (ChaSt)", esc(CHA_ST[f.cha_st] || f.cha_st)],
    ["Steuerung (StorCtl_Mod)", esc(f.ctl_mod) + (ctl.length ? " – " + ctl.join(", ") : " – keine Begrenzung")],
    /* Waehrend einer Sperre/Ladegrenze des ESP stellt der Regler den Grundwert
     * des Betreibers ein (kommt nach dem Ende zurueck); live steht der Wert des ESP. */
    frSl("out", "Entladen (OutWRte)", f.ok ? frBase(f, "out") : null, 0, 100, 0.5, allow && f.ok,
         (v) => frRate(v, f) + (f.owed && f.base_known && Math.abs(f.out_rte - v) > 0.01 ? " · jetzt " + num(f.out_rte, 2) + " % (" + frWhy(f) + ")" : "")),
    frSl("in", "Laden (InWRte)", f.ok ? frBase(f, "in") : null, 0, 100, 0.5, allow && f.ok,
         (v) => frRate(v, f) + (f.owed && f.base_known && ok(f.base_in) && Math.abs(f.in_rte - v) > 0.01 ? " · jetzt " + num(f.in_rte, 2) + " % (" + frWhy(f) + ")" : "")),
    frSl("cap", "Obere Ladegrenze (vom ESP gehalten)", ok(f.cap) ? f.cap : 100, 50, 100, 1, allow,
         (v) => v >= 100 ? "aus" : num(v) + " %" + (f.cap_on ? " · Laden gerade gesperrt" : "")),
    ["WChaMax", num(f.wchamax) + " W"],
    ["Rückfallzeit (RvrtTms)", f.no_revert ? '<span class="pos">vom Fronius nicht unterstützt</span>'
                                : (f.rvrt === 65535 ? "nicht gesetzt (65535)" : num(f.rvrt) + " s")],
    ["Laden aus dem Netz (ChaGriSet)", f.grid_charge ? "erlaubt" : "nur PV"],
    ["Entladung gesperrt", f.blocked ? "<b>ja</b>" + (f.lock_req ? " – von Hand" : " – Energiemanager") : "nein"],
    ["Zwangsbetrieb", frForceTxt(f)],
  ];
  const fr = frRestoreRow(f);
  if (fr) rows.push(fr);
  else if (f.owed && !f.blocked) rows.push(["Aufhebung", "ausstehend – wird beim nächsten Zugriff nachgeholt"]);
  if (f.ok && f.err) rows.push(["Letzter Fehler", '<span class="pos">' + esc(f.err) + "</span>"]);
  /* Noch nichts gelesen (kurz nach dem Start sucht das Geraet den Fronius):
   * keine Nullen zeigen, die wie Messwerte aussehen. */
  if (!f.ok) {
    const READ = ["SunSpec-Speichermodell ab Register", "Ladestand BYD", "Zustand (ChaSt)", "Steuerung (StorCtl_Mod)",
                  "WChaMax", "Rückfallzeit (RvrtTms)", "Laden aus dem Netz (ChaGriSet)"];
    rows.forEach(r => { if (READ.includes(r[0])) r[1] = "–"; });
  }
  /* Waehrend ein Regler gezogen oder geschrieben wird, nicht neu aufbauen --
   * sonst springt er beim naechsten Abruf unter dem Finger zurueck. */
  if (frBusy) return;
  $("emFrKv").innerHTML = rows.map(r => r.sl
      ? '<div class="kv sl"><span>' + r[0] + '</span><b id="frv-' + r.sl.reg + '">' + r[1] + "</b>" + r.sl.html + "</div>"
      : '<div class="kv"><span>' + r[0] + "</span><b>" + r[1] + "</b></div>").join("");
  $("emFrSum").textContent = !f.ok ? "keine Verbindung"
    : "BYD " + num(f.soc) + " % · " + (f.force ? (f.force === 1 ? "Zwangsladen" : "Zwangsentladen") + " " + num(f.force_w) + " W"
                                         : "Entladung " + (f.blocked ? "gesperrt" : "frei"));
}
/* Schieberegler je Wert. fmt(v) ist der Text daneben, waehrend des Ziehens
 * live nachgefuehrt; geschrieben wird beim Loslassen. */
let frBusy = false, frWriting = false;
const FR_FMT = {};
function frSl(reg, label, v, min, max, step, allow, fmt) {
  FR_FMT[reg] = fmt;
  const val = ok(v) ? v : min;
  const row = [label, ok(v) ? fmt(+v) : "–"];
  const p = Math.max(0, Math.min(1, (val - min) / (max - min)));
  row.sl = { reg: reg, html: '<input type="range" data-reg="' + reg + '" min="' + min + '" max="' + max + '" step="' + step
    + '" value="' + val + '" style="--p:' + p.toFixed(4) + '"' + (allow ? "" : " disabled") + ' aria-label="' + esc(label) + '">' };
  return row;
}
/* Der Wert, den der Regler zeigt: der Grundwert, solange der ESP das Register haelt. */
function frBase(f, k) {
  if (f.owed && f.base_known && ok(f["base_" + k])) return +f["base_" + k];
  return k === "out" ? f.out_rte : f.in_rte;
}
function frRate(v, f) { return num(v, 2) + " %" + (ok(f.wchamax) ? " (" + num(v * f.wchamax / 100) + " W)" : ""); }
function frWhy(f) { return f.blocked ? "Sperre" : f.cap_on ? "Ladegrenze" : f.forcing ? "Zwangsbetrieb" : "ESP"; }
$("emFrKv").addEventListener("pointerdown", (ev) => { if (ev.target.type === "range") frBusy = true; });
/* Nur angetippt, nicht verschoben: kein change -- die Sperre fuer den Neuaufbau
 * trotzdem wieder loesen. */
$("emFrKv").addEventListener("pointerup", () => setTimeout(() => { if (!frWriting) frBusy = false; }, 400));
$("emFrKv").addEventListener("input", (ev) => {
  const el = ev.target, reg = el.dataset.reg;
  if (!reg) return;
  frBusy = true;
  el.style.setProperty("--p", ((+el.value - +el.min) / (+el.max - +el.min)).toFixed(4));
  $("frv-" + reg).textContent = FR_FMT[reg](+el.value);
});
$("emFrKv").addEventListener("change", async (ev) => {
  const el = ev.target, reg = el.dataset.reg;
  if (!reg) return;
  const m = $("emFrMsg"), v = +el.value;
  m.textContent = "schreibt …";
  frWriting = true;
  try {
    let d;
    if (reg === "cap") {
      const r = await fetch("/api/em/cfg", { method: "POST", headers: { "Content-Type": "application/json" },
                                             body: JSON.stringify({ byd_max: v }), signal: sig(8000) });
      d = await r.json();
      if (d.ok !== false && D.cfg) D.cfg.byd_max = v;
    } else {
      const r = await fetch("/api/em/fronius?cmd=set&reg=" + reg + "&v=" + v, { method: "POST", signal: sig(15000) });
      d = await r.json();
    }
    m.textContent = d.ok === false ? "Fehler: " + (d.err || "?") : "übernommen" + (d.msg ? " – " + d.msg : " und zurückgelesen");
  } catch (e) { m.textContent = "Fehler: keine Verbindung"; }
  frWriting = false;
  frBusy = false;
  kick(false);
});

/* Laufender Zwangsbetrieb in Worten, sonst wie der letzte endete. "uebernommen"
 * nur, wenn GENAU dieser Auftrag (force_seq) zurueckgelesen wurde; solange das
 * Geraet noch den vorigen haelt, steht dieser als "noch aktiv" daneben. */
function frForceTxt(f) {
  if (!f.force) return "aus" + (f.force_end ? " – zuletzt: " + esc(f.force_end) : "");
  const what = (f.force === 1 ? "Laden " : "Entladen ") + num(f.force_w) + " W bis " + hm(f.force_until)
             + " oder " + (f.force === 1 ? "≥ " : "≤ ") + num(f.force_soc) + " %";
  const tried = f.force_try === f.force_seq;      /* schon an das Geraet gegangen */
  const st = f.forcing ? " · übernommen"
    : tried && f.err ? ' · <span class="pos">nicht übernommen: ' + esc(f.err) + " – neuer Versuch</span>"
    : ' · <span class="pos">angefordert, noch nicht bestätigt</span>';
  const prev = !f.forcing && f.force_conf_seq && f.force_conf_seq !== f.force_seq
    ? " · am Gerät noch: " + (f.force_conf === 1 ? "Laden " : "Entladen ") + num(f.force_conf_w) + " W" : "";
  return "<b>" + what + "</b>" + st + prev
       + (f.force_soc_lost && f.force_note ? ' · <span class="neg">' + esc(f.force_note) + "</span>" : "");
}

/* Offene Ruecknahme und Geraeteidentitaet (Seriennummer bei der Sicherung
 * gegen die, die jetzt an der Adresse antwortet), mit der Entscheidung des
 * Betreibers, wo das Geraet sie nicht selbst aufloesen kann. */
function frRestoreRow(f) {
  if (!f.owed) return null;
  const btn = (act, txt) => ' <button type="button" data-frrst="' + act + '">' + txt + "</button>";
  let t;
  if (f.dev_swapped) {
    t = '<span class="pos">Rücknahme für Gerät ' + esc(f.restore_sn) + " offen – an dieser Adresse antwortet jetzt ein anderes Gerät ("
      + esc(f.dev_sn) + ")</span>. Es wird nichts geschrieben, bis entschieden ist.";
  } else if (f.restore_failed) {
    t = '<span class="pos">ausstehend – ' + num(f.restore_tries) + " Versuch(e) fehlgeschlagen"
      + (f.restore_err ? ": " + esc(f.restore_err) : "") + "</span>";
  } else if (f.blocked) {
    t = null;
  } else {
    t = "ausstehend – wird beim nächsten Zugriff nachgeholt";
  }
  const id = f.ident === 2 ? " · Gerät nicht über die Seriennummer bestätigt (nur Adresse)" : "";
  let b = "";
  if (f.can_adopt) b += btn("adopt", "Ausgangswerte von " + esc(f.restore_sn) + " auf dieses Gerät schreiben");
  if (f.can_discard) b += btn("discard", "Rücknahme verwerfen");
  if (!t && !id && !b) return null;
  return ["Rücknahme", (t || "Sperre aktiv") + id + b];
}
$("emFrKv").addEventListener("click", async (ev) => {
  const act = ev.target && ev.target.dataset ? ev.target.dataset.frrst : null;
  const f = D.fr;
  if (!act || !f) return;
  const q = act === "adopt"
    ? "Die gesicherten Ausgangswerte von Gerät " + f.restore_sn + " jetzt auf Gerät " + f.dev_sn + " (" + f.ip
      + ") schreiben?\n\nDieses Gerät bekommt dann die Grenzen des alten Geräts."
    : "Offene Rücknahme für Gerät " + (f.restore_sn || "(ohne Seriennummer)") + " verwerfen?\n\n"
      + "Es wird nichts geschrieben; was das alte Gerät noch eingestellt hat, bleibt dort stehen.";
  if (!confirm(q)) return;
  const m = $("emFrMsg");
  m.textContent = "…";
  try {
    const r = await fetch("/api/em/fronius?cmd=" + act + "&confirm=1"
                          + (act === "adopt" ? "&sn=" + encodeURIComponent(f.dev_sn) : ""),
                          { method: "POST", signal: sig(20000) });
    const d = await r.json();
    m.textContent = d.ok === false ? "Fehler: " + (d.err || "?") : (d.msg || "erledigt");
  } catch (e) { m.textContent = "Fehler: keine Verbindung"; }
  kick(false);
});



/* ---------- Einstellungen ---------- */
let formDirty = false, planes = [], maxPlanes = 6, cfgSeen = false;
const F = { lat: "emLat", lon: "emLon", deye_kwh: "emDeyeKwh", byd_kwh: "emBydKwh", byd_res: "emBydRes",
            feedin: "emFeedin", byd_eff: "emBydEff", win_h: "emWinH",
            charge_kw: "emChargeKw", spread: "emSpread", cycle: "emCycle", soc_min: "emSocMin", soc_max: "emSocMax",
            fc_margin: "emFcMargin", max_chg: "emMaxChg", byd_grid_w: "emBydGridW" };
/* Leer erlaubt (= nicht gesetzt, 0): Preis und Zyklen der Akkus */
const FOPT = { inv_deye: "emInvDeye", cyc_deye: "emCycDeye", inv_byd: "emInvByd", cyc_byd: "emCycByd" };
const FNAME = { lat: "Breite", lon: "Länge", deye_kwh: "Deye-Akku", byd_kwh: "BYD-Akku", byd_res: "BYD-Reserve",
                feedin: "Einspeisevergütung", byd_eff: "Wirkungsgrad BYD", win_h: "Günstiges Fenster",
                charge_kw: "Ladeleistung", spread: "Mindestvorteil", cycle: "Verschleiß", soc_min: "SoC min", soc_max: "SoC max",
                fc_margin: "Aufschlag für Prognosepreise", max_chg: "Höchstpreis Netzladen", byd_grid_w: "Ladeleistung BYD" };

function meterOpts(sel) {
  const opts = [[-1, "—"]];
  (D.meters || []).forEach((g, k) => opts.push([g.id, g.name || g.mfr || ("Gerät " + k)]));
  opts.push([METER_DEYE, "Deye (eigene PV-Strings)"]);
  if (!opts.some(o => String(o[0]) === String(sel))) opts.splice(1, 0, [sel, D.meters ? "fehlt in der Geräteliste" : "…"]);
  return opts.map(o => '<option value="' + o[0] + '"' + (String(sel) === String(o[0]) ? " selected" : "") + ">" + esc(o[1]) + "</option>").join("");
}
function planeHtml(p, k) {
  return '<div class="em-plane" data-k="' + k + '">'
    + '<div class="hd"><span class="em-dot" style="background:' + PCOL[k % 6] + '"></span><span>Feld ' + (k + 1) + "</span>"
    + '<span class="spacer"></span><button type="button" class="danger" data-rm="1">Entfernen</button></div>'
    + '<div class="em-grid">'
    + '<label>Name<input type="text" data-f="name" maxlength="15" value="' + esc(p.name) + '"></label>'
    + '<label>Leistung [kWp]<input type="number" data-f="kwp" min="0.1" max="100" step="0.01" value="' + esc(p.kwp) + '"></label>'
    + '<label>Neigung [°]<input type="number" data-f="tilt" min="0" max="90" step="1" value="' + esc(p.tilt) + '"></label>'
    + '<div><label>Ausrichtung [°, Nord = 0]<input type="number" data-f="az" min="0" max="359" step="1" value="' + esc(p.az) + '"></label>'
    + '<span class="em-az"><button type="button" data-az="90">Ost</button><button type="button" data-az="180">Süd</button>'
    + '<button type="button" data-az="270">West</button></span></div>'
    + '<label>AC-Grenze [kW, 0 = keine]<input type="number" data-f="ac" min="0" max="60" step="0.1" value="' + esc(p.ac || 0) + '"></label>'
    + '<label>Messung<select data-f="meter">' + meterOpts(p.meter) + "</select></label>"
    + "</div></div>";
}
function renderPlanes() {
  $("emPlanes").innerHTML = planes.length ? planes.map(planeHtml).join("")
    : '<p class="hint" style="margin:0 0 8px;">Noch kein PV-Feld. Ohne Felder plant der Manager ohne PV-Prognose.</p>';
  $("emPlaneAdd").disabled = planes.length >= maxPlanes;
  $("emPlaneMsg").textContent = planes.length >= maxPlanes ? "höchstens " + maxPlanes + " Felder" : "";
}
/* Neues Feld: ein Messgeraet gleichen Namens vorbelegen, solange der Nutzer
 * die Auswahl nicht selbst angefasst hat. */
function autoMeter(p) {
  if (!p.fresh || p.meterTouched || !D.meters) return;
  const nm = String(p.name || "").trim().toLowerCase();
  const k = D.meters.findIndex(g => nm && String(g.name || "").trim().toLowerCase() === nm);
  p.meter = k >= 0 ? D.meters[k].id : -1;
}
$("emPlanes").addEventListener("input", (ev) => {
  const box = ev.target.closest(".em-plane"), f = ev.target.dataset.f;
  if (!box || !f) return;
  const p = planes[+box.dataset.k];
  p[f] = ev.target.value;
  if (f === "meter") p.meterTouched = true;
  if (f === "name" && p.fresh && !p.meterTouched) {
    autoMeter(p);
    box.querySelector('select[data-f="meter"]').value = String(p.meter);
  }
});
$("emPlanes").addEventListener("click", (ev) => {
  const b = ev.target.closest("button"), box = ev.target.closest(".em-plane");
  if (!b || !box) return;
  const k = +box.dataset.k;
  if (b.dataset.az) {
    planes[k].az = b.dataset.az;
    box.querySelector('input[data-f="az"]').value = b.dataset.az;
    formDirty = true;
  } else if (b.dataset.rm) {
    if (!confirm("Feld „" + (planes[k].name || k + 1) + "“ entfernen? (wirksam erst mit Speichern)")) return;
    planes.splice(k, 1);
    formDirty = true;
    renderPlanes();
  }
});
$("emPlaneAdd").addEventListener("click", () => {
  if (planes.length >= maxPlanes) return;
  planes.push({ name: "", kwp: "", tilt: 30, az: 180, meter: -1, fresh: true });
  formDirty = true;
  renderPlanes();
  const ins = $("emPlanes").querySelectorAll('input[data-f="name"]');
  if (ins.length) ins[ins.length - 1].focus();
});
$("emFoldCfg").addEventListener("input", (ev) => { if (ev.target.id !== "emGeoQ") formDirty = true; });
$("emFoldCfg").addEventListener("change", (ev) => { if (ev.target.id !== "emGeoQ") formDirty = true; });

function fillForm() {
  const c = D.cfg;
  if (!c || formDirty) return;
  for (const k in F) $(F[k]).value = ok(c[k]) ? c[k] : "";
  for (const k in FOPT) $(FOPT[k]).value = ok(c[k]) && c[k] > 0 ? c[k] : "";
  delete $("emCycle").dataset.hand;          /* der Wert von Hand kam eben neu */
  $("emCycle").disabled = false;
  renderWear();
  $("emBydCtrl").checked = !!c.byd_ctrl;
  $("emNeg0").checked = !!c.neg0;
  $("emBydPlan").checked = !!c.byd_plan;
  $("emEpex").checked = c.epex !== 0;
  $("emBydGrid").checked = !!c.byd_grid;
  maxPlanes = ok(c.max) ? +c.max : 6;
  planes = (c.planes || []).map(p => ({ name: p.name, kwp: p.kwp, tilt: p.tilt, az: p.az, ac: p.ac,
    meter: p.mid || (ok(p.meter) ? +p.meter : -1) }));
  renderPlanes();
  renderTok();
  /* Noch nichts eingerichtet: am Rechner gleich die Einstellungen zeigen */
  if (!PHONE && !planes.length && !cfgSeen) $("emFoldCfg").open = true;
  cfgSeen = true;
  const kwp = planes.reduce((s, p) => s + (ok(p.kwp) ? +p.kwp : 0), 0);
  $("emCfgSum").textContent = num(c.lat, 3) + " / " + num(c.lon, 3) + " · " + planes.length + " Feld" + (planes.length === 1 ? "" : "er")
    + (planes.length ? ", " + num(kwp, 1) + " kWp" : "") + " · Tibber " + (c.tok ? "gesetzt" : "nicht gesetzt")
    + " · Prognose " + (c.epex !== 0 ? "an" : "aus");
}
/* Verschleiss aus Preis und Zyklen, live beim Tippen; beim Deye sperrt er
 * das Feld "Verschleiss" im Planer (der berechnete Wert gilt). */
function renderWear() {
  const v = (id) => { const x = $(id).value.trim(); return x === "" ? 0 : +x; };
  const one = (name, inv, cyc, kwh) => {
    if (!(inv > 0 && cyc > 0 && kwh > 0)) return null;
    return { name: name, ct: inv * 100 / (kwh * cyc), mwh: kwh * cyc / 1000 };
  };
  const d = one("Deye", v("emInvDeye"), v("emCycDeye"), v("emDeyeKwh")),
        b = one("BYD", v("emInvByd"), v("emCycByd"), v("emBydKwh"));
  $("emWearInfo").innerHTML = [d, b].filter(Boolean).map(w => w.name + ": <b>" + num(w.ct, 2) + " ct/kWh</b> Verschleiß ("
    + num(w.mwh, 1) + " MWh über die Lebensdauer)").join(" · ") || "Preis und Zyklen eintragen, dann rechnet das Gerät den Verschleiß je kWh aus.";
  const cyc = $("emCycle");
  if (d) {
    if (cyc.dataset.hand === undefined) cyc.dataset.hand = cyc.value;
    cyc.value = (Math.round(d.ct * 100) / 100).toString();
    cyc.disabled = true;
    cyc.title = "Aus Preis und Zyklen des Deye-Akkus berechnet (Speicher)";
  } else {
    if (cyc.disabled && cyc.dataset.hand !== undefined) cyc.value = cyc.dataset.hand;
    delete cyc.dataset.hand;
    cyc.disabled = false;
    cyc.title = "";
  }
}
["emInvDeye", "emCycDeye", "emInvByd", "emCycByd", "emDeyeKwh", "emBydKwh"].forEach(id => $(id).addEventListener("input", renderWear));
function renderTok() {
  const t = D.cfg && D.cfg.tok;
  $("emTokState").textContent = t ? "Token gesetzt" : "Token nicht gesetzt";
  $("emTokState").className = "pill " + (t ? "ok" : "");
  $("emTokDel").disabled = !t;
  const e = D.cfg && D.cfg.en;
  $("emEnState").textContent = e ? "Schlüssel gesetzt" : "Schlüssel nicht gesetzt";
  $("emEnState").className = "pill " + (e ? "ok" : "");
  $("emEnDel").disabled = !e;
}
/* Quelle der Preise, wie die Firmware sie nennt, als Name fuer die Seite */
function srcName(s) {
  return s === "tibber" ? "Tibber" : s === "epex" ? "EPEX Predictor" : s === "entsoe" ? "ENTSO-E"
       : s === "energy-charts" ? "Energy-Charts" : esc(s || "?");
}
/* Pruefen wie im Zaehler-Tab: leer, unlesbar oder ausserhalb min/max wird
 * nicht gesendet; die Meldung nennt das Feld, der Fokus springt hin. */
function numOf(el, name) {
  const v = el.validity;
  if (el.value.trim() === "" || v.badInput || v.rangeOverflow || v.rangeUnderflow) {
    el.focus();
    throw new Error(name + " prüfen (" + el.min.replace(".", ",") + " bis " + el.max.replace(".", ",") + ")");
  }
  return +el.value;
}
function formBody() {
  const b = {};
  for (const k in F) b[k] = numOf($(F[k]), FNAME[k]);
  b.lat = Math.round(b.lat * 1e5) / 1e5;
  b.lon = Math.round(b.lon * 1e5) / 1e5;
  /* wie die Firmware (em_cfg.c): mindestens 10 Punkte Abstand */
  if (b.soc_min + 10 > b.soc_max) { $("emSocMin").focus(); throw new Error("SoC max muss mindestens 10 % über SoC min liegen"); }
  b.mode = modeNow !== null ? modeNow : (D.cfg ? D.cfg.mode : 0);
  b.byd_ctrl = $("emBydCtrl").checked ? 1 : 0;
  b.neg0 = $("emNeg0").checked ? 1 : 0;
  b.byd_plan = $("emBydPlan").checked ? 1 : 0;
  b.epex = $("emEpex").checked ? 1 : 0;
  for (const k in FOPT) {
    const el = $(FOPT[k]);
    b[k] = el.value.trim() === "" ? 0 : numOf(el, { inv_deye: "Preis Deye", cyc_deye: "Zyklen Deye", inv_byd: "Preis BYD", cyc_byd: "Zyklen BYD" }[k]);
  }
  if ($("emCycle").disabled && $("emCycle").dataset.hand !== undefined) b.cycle = +$("emCycle").dataset.hand;
  b.byd_grid = $("emBydGrid").checked ? 1 : 0;
  const boxes = $("emPlanes").querySelectorAll(".em-plane");
  b.planes = planes.map((p, k) => {
    const q = (f) => boxes[k].querySelector('[data-f="' + f + '"]');
    const name = q("name").value.trim();
    if (!name) { q("name").focus(); throw new Error("Feld " + (k + 1) + ": Name fehlt"); }
    if (planes.some((o, j) => j !== k && String(o.name).trim().toLowerCase() === name.toLowerCase())) {
      q("name").focus(); throw new Error("Feldname „" + name + "“ doppelt");
    }
    return { name: name, kwp: numOf(q("kwp"), name + ": kWp"), tilt: numOf(q("tilt"), name + ": Neigung"),
             az: numOf(q("az"), name + ": Ausrichtung"), ac: numOf(q("ac"), name + ": AC-Grenze"),
             ...(/^[0-9a-f]{8}$/.test(q("meter").value) ? { mid: q("meter").value } : { meter: +q("meter").value }) };
  });
  if (b.planes.length > maxPlanes) throw new Error("höchstens " + maxPlanes + " Felder");
  return b;
}
async function postCfg(body, msgEl) {
  msgEl.textContent = "speichert …";
  try {
    const r = await fetch("/api/em/cfg", { method: "POST", headers: { "Content-Type": "application/json" },
                                           body: JSON.stringify(body), signal: sig(8000) });
    let d = null;
    try { d = await r.json(); } catch (e) { throw new Error("HTTP " + r.status); }
    if (!d.ok) { msgEl.textContent = "Fehler: " + (d.err || "abgelehnt"); return false; }
    msgEl.textContent = "gespeichert";
    formDirty = false;
    $("emTok").value = "";
    $("emEnKey").value = "";
    D.cfg = null;           /* frisch laden: der naechste Durchlauf fuellt das Formular */
    kick(true);
    setTimeout(() => { if (msgEl.textContent === "gespeichert") msgEl.textContent = ""; }, 5000);
    return true;
  } catch (e) {
    msgEl.textContent = "Fehler: " + (e.message || "keine Verbindung");
    return false;
  }
}
$("emSave").addEventListener("click", () => {
  const m = $("emSaveMsg");
  if (!D.cfg && !formDirty) { m.textContent = "Einstellungen noch nicht vom Gerät geladen"; return; }
  let b;
  try { b = formBody(); } catch (e) { m.textContent = e.message; return; }
  const tok = $("emTok").value.trim();
  if (tok) b.token = tok;
  const enKey = $("emEnKey").value.trim();
  if (enKey) b.entsoe = enKey;
  postCfg(b, m);
});
/* Token loeschen schickt die zuletzt GELADENEN Werte mit, nicht das
 * Formular -- sonst wuerden halb getippte Aenderungen nebenbei gespeichert. */
function delKey(field, question) {
  const c = D.cfg;
  if (!c || !confirm(question)) return;
  const b = {};
  ["lat", "lon", "deye_kwh", "byd_kwh", "byd_res", "feedin", "byd_eff", "win_h", "neg0", "byd_plan", "charge_kw", "spread", "cycle", "soc_min", "soc_max", "mode", "byd_ctrl",
   "epex", "fc_margin", "max_chg", "byd_grid", "byd_grid_w", "inv_deye", "cyc_deye", "inv_byd", "cyc_byd", "planes"]
    .forEach(k => { b[k] = c[k]; });
  b[field] = "";
  const keep = formDirty;
  postCfg(b, $("emSaveMsg")).then(okd => { if (okd && keep) formDirty = true; });
}
$("emTokDel").addEventListener("click", () => delKey("token", "Tibber-Token löschen? Ohne Token holt der Manager keine Preise mehr."));
$("emEnDel").addEventListener("click", () => delKey("entsoe", "ENTSO-E-Schlüssel löschen? Preise und Strommix kommen dann wieder von Energy-Charts."));

/* Ortssuche: Open-Meteo Geocoding, CORS ist dort offen */
async function geoSearch() {
  const q = $("emGeoQ").value.trim(), list = $("emGeoList");
  if (!q) return;
  list.innerHTML = '<span class="hint">sucht …</span>';
  try {
    const r = await fetch("https://geocoding-api.open-meteo.com/v1/search?name=" + encodeURIComponent(q) + "&count=5&language=de",
                          { signal: sig(8000) });
    const d = await r.json();
    const res = d.results || [];
    list.innerHTML = res.length ? "" : '<span class="hint">nichts gefunden</span>';
    res.forEach(g => {
      const b = document.createElement("button");
      b.type = "button";
      b.textContent = [g.name, g.admin1, g.country].filter(Boolean).join(", ")
        + " (" + num(g.latitude, 3) + " / " + num(g.longitude, 3) + ")";
      b.addEventListener("click", () => {
        $("emLat").value = Math.round(g.latitude * 1e5) / 1e5;
        $("emLon").value = Math.round(g.longitude * 1e5) / 1e5;
        formDirty = true;
        list.innerHTML = '<span class="hint">übernommen: ' + esc(g.name) + " – noch speichern</span>";
      });
      list.appendChild(b);
    });
  } catch (e) { list.innerHTML = '<span class="pos">Suche fehlgeschlagen (Internet?)</span>'; }
}
$("emGeoBtn").addEventListener("click", geoSearch);
$("emGeoQ").addEventListener("keydown", (ev) => { if (ev.key === "Enter") { ev.preventDefault(); geoSearch(); } });

/* Das PV-Modell des Betreibers, wie in pv_forecast.c (Spencer-Sonnenstand,
 * HDKR, Martin-Ruiz-IAM, Faiman, Huld, 8 % Verluste, Schneeabschlag) --
 * fuer die Vorschau mit noch nicht gespeicherten Feldern. Die Firmware ist
 * die Referenz; die Host-Tests pruefen sie gegen eine Python-Fassung. */
function pvSun(t, lat, lon) {
  const u = new Date(t * 1000), y0 = Date.UTC(u.getUTCFullYear(), 0, 1);
  const doy = Math.floor((t * 1000 - y0) / 86400000) + 1;
  const hr = u.getUTCHours() + u.getUTCMinutes() / 60 + u.getUTCSeconds() / 3600;
  const B = 2 * Math.PI * (doy - 1 + (hr - 12) / 24) / 365, c = Math.cos, s = Math.sin;
  const dec = 0.006918 - 0.399912 * c(B) + 0.070257 * s(B) - 0.006758 * c(2 * B) + 0.000907 * s(2 * B)
            - 0.002697 * c(3 * B) + 0.00148 * s(3 * B);
  const eot = 229.18 * (0.000075 + 0.001868 * c(B) - 0.032077 * s(B) - 0.014615 * c(2 * B) - 0.040849 * s(2 * B));
  const hra = (hr * 60 + eot + 4 * lon) / 4 - 180, la = lat * Math.PI / 180;
  const cz = Math.max(-1, Math.min(1, s(la) * s(dec) + c(la) * c(dec) * c(hra * Math.PI / 180)));
  const sz = Math.sqrt(1 - cz * cz);
  let az = 180;
  if (sz > 1e-6) {
    az = Math.acos(Math.max(-1, Math.min(1, (s(dec) - s(la) * cz) / (c(la) * sz)))) * 180 / Math.PI;
    if (hra > 0) az = 360 - az;
  }
  return { cz: cz, az: az, doy: doy };
}
function pvKw(p, w, t, lat, lon) {
  if (!ok(w.ghi) || !ok(w.dhi)) return null;
  if (w.ghi <= 0) return 0;
  const S = pvSun(t, lat, lon), tb = p.tilt * Math.PI / 180, sz = Math.sqrt(Math.max(0, 1 - S.cz * S.cz));
  const caoi = S.cz * Math.cos(tb) + sz * Math.sin(tb) * Math.cos((S.az - p.az) * Math.PI / 180);
  const cp = S.cz > 0 && caoi > 0 ? caoi : 0, dni = ok(w.dni) ? Math.max(0, w.dni) : 0, dhi = Math.max(0, w.dhi);
  const e0 = 1367 * (1 + 0.033 * Math.cos(2 * Math.PI * S.doy / 365)), ai = Math.min(1, dni / e0);
  const rb = cp / Math.max(S.cz, 0.087), f = Math.sqrt(Math.max(0, (w.ghi - dhi) / w.ghi));
  const iso = (1 + Math.cos(tb)) / 2 * (1 + f * Math.pow(Math.sin(tb / 2), 3));
  const snow = ok(w.snow) ? w.snow : 0, gnd = w.ghi * (snow > 1 ? 0.65 : 0.2) * (1 - Math.cos(tb)) / 2;
  const iam = cp > 0 ? (1 - Math.exp(-cp / 0.16)) / (1 - Math.exp(-1 / 0.16)) : 0;
  const poa = dni * cp * iam + dhi * (ai * rb + (1 - ai) * iso) + gnd;
  if (!(poa > 0)) return 0;
  const tc = (ok(w.tair) ? w.tair : 15) + poa / (25 + 6.84 * (ok(w.wind) ? Math.max(0, w.wind) : 1));
  const g = poa / 1000, lg = Math.log(g), tp = tc - 25;
  const eta = 1 - 0.017237 * lg - 0.040465 * lg * lg + tp * (-0.004702 + 0.000149 * lg + 0.00017 * lg * lg) + 0.000005 * tp * tp;
  let kw = p.kwp * g * Math.max(0, eta) * 0.92;
  if (p.tilt < 60) kw *= snow > 5 ? 0.05 : snow > 2 ? 0.3 : snow > 0.5 ? 0.7 : 1;
  return p.ac > 0 ? Math.min(kw, p.ac) : kw;
}

/* Prognose testen: direkt bei Open-Meteo, mit den Werten aus dem Formular,
 * dasselbe Modell wie das Geraet -- ohne den gelernten Korrekturfaktor. */
$("emTestBtn").addEventListener("click", async () => {
  const out = $("emTestOut");
  let lat, lon, list;
  try {
    lat = numOf($("emLat"), "Breite"); lon = numOf($("emLon"), "Länge");
    const boxes = $("emPlanes").querySelectorAll(".em-plane");
    list = planes.map((p, k) => {
      const q = (f) => boxes[k].querySelector('[data-f="' + f + '"]');
      const nm = q("name").value.trim() || "Feld " + (k + 1);
      return { name: nm, kwp: numOf(q("kwp"), nm + ": kWp"), tilt: numOf(q("tilt"), nm + ": Neigung"),
               az: numOf(q("az"), nm + ": Ausrichtung"), ac: numOf(q("ac"), nm + ": AC-Grenze") };
    });
  } catch (e) { out.innerHTML = '<p class="hint">' + esc(e.message) + "</p>"; return; }
  if (!list.length) { out.innerHTML = '<p class="hint">Erst ein Feld anlegen.</p>'; return; }
  out.innerHTML = '<p class="hint">fragt Open-Meteo …</p>';
  const now = nowS(), d0 = midnight(now), d1 = midnight(now, 1), d2 = midnight(now, 2);
  let rows;
  try {
    const url = "https://api.open-meteo.com/v1/forecast?latitude=" + lat + "&longitude=" + lon
      + "&minutely_15=shortwave_radiation,diffuse_radiation,direct_normal_irradiance,temperature_2m,wind_speed_10m"
      + "&hourly=snow_depth&wind_speed_unit=ms&forecast_days=3&timezone=UTC";
    const r = await fetch(url, { signal: sig(10000) });
    const d = await r.json();
    if (d.error) throw new Error(d.reason || "Fehler");
    const m = d.minutely_15, snowAt = {};
    (d.hourly.time || []).forEach((h, i) => { snowAt[h] = (d.hourly.snow_depth[i] || 0) * 100; });
    rows = list.map((p) => {
      let a = 0, b = 0, peak = 0;
      m.time.forEach((s, i) => {
        const t = Date.parse(s + "Z") / 1000 - STEP / 2;        /* Mitte der Viertelstunde davor */
        if (t < d0 || t >= d2) return;
        const hs = new Date((t - STEP / 2) * 1000).toISOString().slice(0, 13) + ":00";
        const kw = pvKw(p, { ghi: m.shortwave_radiation[i], dhi: m.diffuse_radiation[i], dni: m.direct_normal_irradiance[i],
                             tair: m.temperature_2m[i], wind: m.wind_speed_10m[i], snow: snowAt[hs] || 0 }, t, lat, lon);
        if (!ok(kw)) return;
        peak = Math.max(peak, kw);
        if (t < d1) a += kw / 4; else b += kw / 4;
      });
      return "<tr><td>" + esc(p.name) + "</td><td>" + num(a, 1) + " kWh</td><td>" + num(b, 1) + " kWh</td><td>" + num(peak, 2) + " kW</td></tr>";
    });
  } catch (e) {
    rows = ['<tr><td colspan="4" class="pos">' + esc(e.message || "keine Verbindung") + "</td></tr>"];
  }
  out.innerHTML = '<table><thead><tr><th>Feld</th><th>heute</th><th>morgen</th><th>Spitze</th></tr></thead><tbody>'
    + rows.join("") + "</tbody></table>"
    + '<p class="hint" style="margin:0 0 10px;">Vorschau mit demselben Modell wie das Gerät (Sonnenstand, HDKR, '
    + "Modultemperatur, Huld-Wirkungsgrad, 8 % Verluste, AC-Grenze), noch ohne Korrekturfaktor.</p>";
});

/* ---------- Bedienung oben ---------- */
document.querySelectorAll("#emMode button").forEach(b => b.addEventListener("click", async () => {
  const m = +b.dataset.m, msg = $("emModeMsg");
  if (m === modeNow) return;
  if (m === 2 && !confirm("Automatik einschalten? Der Energie-Manager steuert dann Laden und Halten des Deye-Akkus nach Plan.")) return;
  msg.textContent = "…";
  try {
    const r = await fetch("/api/em/mode?m=" + m, { method: "POST", signal: sig(5000) });
    const d = await r.json();
    if (d.ok) { modeNow = m; msg.textContent = ""; } else msg.textContent = "Fehler: " + (d.err || "?");
  } catch (e) { msg.textContent = "Fehler: keine Verbindung"; }
  renderStatus();
  kick(false);
}));
document.querySelectorAll("#emCardStatus button[data-what]").forEach(b => b.addEventListener("click", async () => {
  const msg = $("emRefMsg");
  msg.textContent = "…";
  try {
    const r = await fetch("/api/em/refresh?what=" + b.dataset.what, { method: "POST", signal: sig(5000) });
    const d = await r.json();
    msg.textContent = d.ok ? "angestoßen – kommt in ein paar Sekunden" : "Fehler: " + (d.err || "?");
  } catch (e) { msg.textContent = "Fehler: keine Verbindung"; }
  /* Das Geraet holt im Hintergrund; kurz warten, dann alles neu lesen. */
  setTimeout(() => { kick(true); setTimeout(() => { if (/angesto/.test(msg.textContent)) msg.textContent = ""; }, 3000); }, 4000);
}));

/* ---------- Abfrage ---------- */
async function get(url) {
  const r = await fetch(url, { cache: "no-store", signal: sig(6000) });
  if (!r.ok) throw new Error(r.status === 404 ? "Firmware ohne " + url : "HTTP " + r.status);
  return r.json();
}
async function grab(key, url) {
  try { D[key] = await get(url); ERR[key] = ""; }
  catch (e) { ERR[key] = e.name === "TimeoutError" || e.name === "AbortError" ? "Zeitüberschreitung" : (e.message || "keine Verbindung"); }
}
let lastSlow = 0;
/* Reiter Live-Werte: nur Plan (alle 15 s) und Prognose (jede Minute) */
let lastFc = 0;
async function cycleLive() {
  await grab("plan", "/api/em/plan");
  if (Date.now() - lastFc >= 60000) { lastFc = Date.now(); await grab("fc", "/api/em/forecast"); }
  renderLiveTiles();
}
async function cycle(slow) {
  if (!D.cfg) { await grab("cfg", "/api/em/cfg"); fillForm(); }
  await grab("plan", "/api/em/plan");
  if (D.plan && ok(D.plan.mode)) modeNow = +D.plan.mode;
  else if (modeNow === null && D.cfg && ok(D.cfg.mode)) modeNow = +D.cfg.mode;
  if (slow || Date.now() - lastSlow >= 60000) {
    lastSlow = Date.now();
    await grab("prices", "/api/em/prices");
    await grab("fc", "/api/em/forecast");
    await grab("load", "/api/em/load");
    /* Was seit Mitternacht wirklich war (SoC, Plan je Viertelstunde) */
    await grab("hist", "/api/em/hist?from=" + midnight(nowS(), 0));
    await grab("sav", "/api/em/savings");
  }
  /* Geraeteliste fuer die Auswahl "Messung" -- beim Aufklappen und nach Aenderungen neu */
  if (!D.meters) {
    try { const d = await get("/api/meter"); D.meters = d.meters || []; } catch (e) { /* naechster Durchlauf */ }
    if (D.meters && !$("emPlanes").contains(document.activeElement)) {
      planes.forEach(autoMeter);
      renderPlanes();
    }
  }
  if ($("emFoldFr").open) await grab("fr", "/api/em/fronius");
  await grab("bc", "/api/em/bcost");
  render();
}
/* ---------- Datenquellen ---------- */
function srcState(q, now) {
  if (!q.used) return ["src-off", "– nicht genutzt"];
  if (q.fails && q.r429) return ["src-wait", "⏸ gebremst (zu viele Anfragen)"];
  if (q.fails) return ["src-bad", "✕ nicht erreichbar"];
  if (q.stage) return ["src-wait", "… wird geholt (" + q.stage + "/6)"];
  if (q.last_ok) return ["src-ok", "✓ erreichbar"];
  if (q.last_try) return ["src-wait", "… wartet auf Antwort"];
  return ["src-off", "– noch nicht abgefragt"];
}
function renderSrc() {
  const pr = D.prices, body = $("emSrcBody");
  if (!pr || !pr.sources) { body.innerHTML = '<tr><td colspan="5" class="hint">' + (ERR.prices ? esc(ERR.prices) : "lädt …") + "</td></tr>"; return; }
  const now = pr.now || nowS();
  const when = (t) => !t ? "–" : (midnight(t) === midnight(now) ? "" : dayTxt(t) + " ") + hm(t);
  let bad = 0, used = 0;
  body.innerHTML = pr.sources.map((q, i) => {
    const st = srcState(q, now);
    if (q.used) { used++; if (q.fails) bad++; }
    /* Was die letzte gute Antwort abdeckte; Open-Meteo: immer zwei Tage */
    const cov = !q.used || !q.last_ok ? "–" : i === 4 ? "heute + morgen" : q.tomorrow ? "heute + morgen"
              : "nur heute" + (i === 0 || q.name === "ENTSO-E Preise" ? " (morgen ab ~13 Uhr)" : i >= 2 ? " (morgen kommt meist abends)" : "");
    const next = q.next ? (q.next <= now + 15 ? "jetzt" : when(q.next)) : "–";
    return "<tr><td>" + esc(q.name) + '<span class="host">' + esc(q.host) + "</span></td>"
      + '<td><span class="' + st[0] + '">' + st[1] + "</span>"
      + (q.err ? '<span class="err">' + esc(q.err) + (q.fails > 1 ? " (" + q.fails + "× in Folge)" : "") + "</span>" : "") + "</td>"
      + "<td>" + when(q.last_ok) + "</td>"
      + '<td class="nomob">' + next + "</td>"
      + '<td class="nomob">' + cov + "</td></tr>";
  }).join("");
  $("emSrcSum").className = bad ? "src-bad" : "hint";
  $("emSrcSum").textContent = bad ? "· " + bad + (bad === 1 ? " Quelle gestört" : " Quellen gestört")
                                  : "· alle " + used + " erreichbar";
}
/* ---------- Strompreis im Akku ---------- */
function renderBcCard() {
  const bc = D.bc, body = $("emBcBody");
  if (!bc) { body.innerHTML = '<tr><td colspan="10" class="hint">' + (ERR.bc ? esc(ERR.bc) : "lädt …") + "</td></tr>"; return; }
  const ct = (x) => ok(x) ? num(x, 1) + " ct" : "–";
  const kwh = (x) => ok(x) ? num(x, 1) + " kWh" : "–";
  const eur = (x) => ok(x) ? num(x, 2) + " €" : "–";
  const row = (name, x) => {
    if (!x.ok) return "<tr><td>" + name + '</td><td colspan="9" class="hint">'
      + (bc.on ? "noch kein Wert (Kapazität eingetragen, Akku erreichbar?)" : "–") + "</td></tr>";
    return "<tr><td>" + name + "</td><td><b>" + ct(x.ct) + "</b></td><td>" + num(x.grid, 0) + " %</td>"
      + '<td class="nomob">' + kwh(x.kwh) + "</td><td>" + eur(x.eur) + "</td>"
      + '<td class="nomob">' + kwh(x.pv_kwh) + '</td><td class="nomob">' + kwh(x.grid_kwh) + "</td>"
      + '<td class="nomob">' + kwh(x.other_kwh) + '</td><td class="nomob">' + eur(x.cost_eur) + "</td>"
      + '<td class="nomob">' + num(x.eta_c * 100, 1) + " / " + num(x.eta_d * 100, 1) + " %"
      + (name === "Deye" ? (x.eta_meas ? " (gemessen)" : " (angenommen)") : "") + "</td></tr>";
  };
  body.innerHTML = row("Deye", bc.deye) + row("BYD", bc.byd);
  $("emBcSum").textContent = !bc.on ? "· aus – Einspeisevergütung in den Einstellungen eintragen"
    : "· Einspeisung " + num(bc.feedin, 1) + " ct · Netz jetzt " + num(bc.grid_ct, 1) + " ct"
      + (bc.grid_live ? "" : " (letzter bekannter Preis)")
      + (bc.since ? " · seit " + new Date(bc.since * 1000).toLocaleDateString("de-DE") : "");
  $("emBcReset").disabled = !bc.on;
}
$("emBcReset").addEventListener("click", async () => {
  const m = $("emBcMsg");
  if (!confirm("Preis im Akku neu beginnen? Beide Akkus gelten danach wieder als mit Sonnenstrom gefüllt.")) return;
  m.textContent = "…";
  try {
    const r = await fetch("/api/em/bcost?cmd=reset", { method: "POST", signal: sig(8000) });
    const d = await r.json();
    m.textContent = d.ok ? (d.msg || "ok") : "Fehler: " + (d.err || "?");
  } catch (e) { m.textContent = "Fehler: keine Verbindung"; }
  setTimeout(() => { kick(false); m.textContent = ""; }, 11000);
});

/* ---------- Ersparnis (je Tag, aus dem Verlauf) ---------- */
function renderSav() {
  const sv = D.sav, body = $("emSavBody");
  if (!sv || !sv.days) { body.innerHTML = '<tr><td colspan="9" class="hint">' + (ERR.sav ? esc(ERR.sav) : "lädt …") + "</td></tr>"; return; }
  const eur = (ct) => num(ct / 100, 2) + " €", kwh = (x) => num(x, 1) + " kWh";
  const saved = (d) => d.base - (d.cost - d.stored);
  const days = sv.days.filter(d => d.slots > 0 || d.slots_skip > 0 || d.slots_noprice > 0);
  if (!days.length) { body.innerHTML = '<tr><td colspan="9" class="hint">Noch kein Tag im Verlauf.</td></tr>'; return; }
  const today = midnight(nowS());
  const wdn = ["So", "Mo", "Di", "Mi", "Do", "Fr", "Sa"];
  const rows = days.slice().reverse().map(d => {
    /* Datenabdeckung: erwartet sind 92, 96 oder 100 Viertelstunden (Zeitumstellung),
       heute die bereits abgelaufenen; beides rechnet die Firmware aus den Tagesgrenzen. */
    const t = new Date(d.t0 * 1000), want = d.t0 === today ? (d.slots_due || 0) : (d.slots_exp || 96), note = [];
    if (d.slots < want) note.push(d.slots + "/" + want);
    /* Messabdeckung: Sekunden, die wirklich in die Summen eingingen, gegen die
       abgelaufene Zeit. Aeltere Eintraege ohne diese Angabe zaehlen voll. */
    let tip = "unvollständig: aufgezeichnete / erwartete Viertelstunden; SoC-Lücke = Ladestand an der Tagesgrenze fehlt";
    if (d.cov_s != null && want > 0) {
      const pct = Math.min(100, d.cov_s / (want * 900) * 100);
      if (pct < 99.5) note.push("gemessen " + (pct < 10 ? num(pct, 1) : Math.floor(pct)) + " %");
      tip += "; gemessen = Anteil der Zeit, in der Netz, PV und Verbrauch gleichzeitig gemessen wurden"
        + (d.slots_skip ? " · " + d.slots_skip + " Viertelstunde(n) mit zu wenig Messzeit ausgelassen" : "")
        + (d.slots_part ? " · " + d.slots_part + " nur mit der gemessenen Zeit gerechnet" : "")
        + (d.slots_nocov ? " · " + d.slots_nocov + " ältere ohne Angabe (voll gezählt)" : "");
    }
    if (d.soc_gap) note.push("SoC-Lücke");
    /* Viertelstunden ohne bekannten Preis: nicht bewertet (kein Preis einer
       Nachbar-Viertelstunde), deshalb auch in keiner Summe. */
    if (d.slots_noprice) note.push(d.slots_noprice + " ohne Preis");
    /* Abgeschlossener Tag mit gespeichertem Ergebnis: bewertet mit den Werten
       von damals; daneben, womit und was die Werte von jetzt ergaeben. */
    if (d.fest && d.mit) {
      const c1 = (x) => x == null ? "nicht bewertet" : num(x, 1) + " ct/kWh";
      note.push("fest");
      tip = "fest: Ergebnis beim Tagesabschluss gespeichert, bewertet mit Akkustrom Deye " + c1(d.mit.deye_ct) + ", BYD " + c1(d.mit.byd_ct)
        + ", Vergütung " + c1(d.mit.feedin_ct) + (d.mit.feedin_neg0 ? " (0 bei negativem Preis)" : "")
        + (d.neu ? " · mit den Werten von jetzt wären es " + eur(d.neu.base - (d.neu.cost - d.neu.stored)) + " gespart" : "")
        + " · " + tip;
    }
    if (d.slots_noprice) tip += " · ohne Preis = Viertelstunden ohne bekannten Strompreis, nicht bewertet und in keiner Summe";
    return "<tr><td>" + (d.t0 === today ? "heute" : wdn[t.getDay()] + " " + t.getDate() + "." + (t.getMonth() + 1) + ".")
      + (note.length ? ' <span class="hint" title="' + tip + '">('
        + note.join(", ") + ")</span>" : "") + "</td>"
      + "<td>" + eur(d.cost) + '</td><td class="nomob">' + eur(d.base) + '</td><td class="nomob">' + eur(d.stored) + "</td>"
      + "<td><b>" + eur(saved(d)) + "</b></td>"
      + '<td class="nomob">' + kwh(d.imp) + '</td><td class="nomob">' + kwh(d.exp) + '</td><td class="nomob">' + kwh(d.pv)
      + '</td><td class="nomob">' + kwh(d.house) + "</td></tr>";
  });
  body.innerHTML = rows.join("");
  /* Womit bewertet wurde: Tage mit "fest" mit den Werten ihres Abschlusses,
     alle anderen (heute, aeltere Aufzeichnungen) mit den Werten von jetzt. */
  const bs = sv.basis;
  if (bs) {
    const ct = (x) => x == null ? "nicht bewertet" : num(x, 1) + " ct/kWh";
    const nf = days.filter(d => d.fest).length;
    $("emSavEst").textContent = "Schätzung: " + (nf ? nf + " abgeschlossene Tage (»fest«) behalten das Ergebnis und die Bewertung ihres Abschlusses. Alle anderen"
        : "Alle Tage, auch vergangene,") + " sind mit den Werten von jetzt bewertet – Akkustrom Deye "
      + ct(bs.deye_ct) + ", BYD " + ct(bs.byd_ct) + ", Vergütung " + ct(bs.feedin_ct)
      + (bs.feedin_neg0 ? " (0 bei negativem Preis)" : "") + ". Ändern sich diese, ändern sich nur die Werte der Tage ohne »fest«.";
  }
  const m0 = new Date(), mon = days.filter(d => { const t = new Date(d.t0 * 1000); return t.getMonth() === m0.getMonth() && t.getFullYear() === m0.getFullYear(); });
  const sum = (a) => a.reduce((s, d) => s + saved(d), 0);
  const td = days.find(d => d.t0 === today);
  $("emSavSum").textContent = "· heute " + (td ? eur(saved(td)) : "–") + " · " + m0.toLocaleDateString("de-DE", { month: "long" })
    + " " + eur(sum(mon)) + " · " + days.length + " Tage " + eur(sum(days));
}

/* ---------- Verbraucher-Signale, BYD-Plan, Probleme ---------- */
function renderSig() {
  const pl = D.plan, sg = pl && pl.sig;
  if (!sg) { tile("emTSig", "–", ""); return; }
  const w = sg.win && sg.win[0] ? hm(sg.win[0]) + "–" + hm(sg.win[1]) + (midnight(sg.win[0]) !== midnight(nowS()) ? " (morgen)" : "") : "–";
  tile("emTSig", sg.cheap ? "Strom günstig" : (sg.surplus ? "PV-Überschuss" : "abwarten"),
       "günstigste " + num(sg.win_h) + " h: " + w + (ok(sg.win_ct) ? " · Ø " + num(sg.win_ct, 1) + " ct" : "")
       + "<br>PV-Überschuss " + (ok(sg.surplus_kw) ? num(Math.max(0, sg.surplus_kw), 1) + " kW" : "–") + (sg.surplus ? " (an)" : ""));
  const pr = $("emProb");
  pr.hidden = !pl.problem;
  pr.textContent = pl.problem ? "⚠ " + pl.problems : "";
}

function render() {
  renderBcCard();
  renderSav();
  renderSig();
  renderStatus();
  renderSrc();
  renderFr();
  renderTok();
  redraw(false);
}
/* Diagramme nur neu zeichnen, wenn sich Daten, Breite oder die Minute
 * (Strich "jetzt") geaendert haben -- sonst verschwindet ein offener Tooltip
 * bei jedem Poll. Zugeklappt hat ein Diagramm keine Breite: dann spaeter. */
const drawn = {};
function redraw(force) {
  const t5 = Math.floor(Date.now() / 300000);
  [["emFoldPlan", "emPlanChart", drawPlan, () => [D.plan, D.prices, D.cfg && [D.cfg.soc_min, D.cfg.soc_max], ERR.plan, ERR.prices, planDay, basis]],
   ["emFoldPv", "emPvChart", drawPv, () => [D.fc, D.prices && D.prices.mix, ERR.fc, planDay]],
   ["emFoldPvE", "emPvEChart", drawPvE, () => [D.fc, D.cfg && D.cfg.planes, ERR.fc, planDay]],
   ["emFoldLoad", "emLoadChart", drawLoad, () => [D.load, ERR.load, planDay]]].forEach(([fold, box, fn, keyOf]) => {
    if (!$(fold).open || $("tab-em").hidden) return;
    const key = JSON.stringify(keyOf()) + "|" + $(box).clientWidth + "|" + t5;
    if (!force && drawn[box] === key) return;
    drawn[box] = key;
    fn();
  });
}

let vis = false, lite = false, timer = null, busy = false, again = false;
async function loop() {
  if (!vis) return;
  if (busy) { again = true; return; }
  busy = true;
  again = false;
  clearTimeout(timer);
  try { if (!document.hidden) await (lite ? cycleLive() : cycle(false)); } finally { busy = false; }
  if (vis) timer = setTimeout(loop, again ? 0 : 15000);
}
/* Sofort einen Durchlauf; slow = Preise/Prognose/Lastprofil mitnehmen */
function kick(slow) {
  if (slow) lastSlow = 0;
  if (!vis) return;
  if (busy) { again = true; return; }
  clearTimeout(timer);
  loop();
}
/* full = Energie oder Einstellungen, live = Live-Werte (kleine Abfrage) */
window.emTabVisible = function (full, live) {
  const was = vis, wasLite = lite;
  vis = full || !!live;
  lite = !full;
  if (vis && (!was || wasLite !== lite)) { clearTimeout(timer); loop(); }
  if (!vis) { clearTimeout(timer); timer = null; }
};
document.addEventListener("visibilitychange", () => { if (!document.hidden && vis) kick(false); });

["emFoldPlan", "emFoldPv", "emFoldPvE", "emFoldLoad"].forEach(id => $(id).addEventListener("toggle", () => redraw(true)));
$("emFoldFr").addEventListener("toggle", () => { if ($("emFoldFr").open) kick(false); });
$("emFoldCfg").addEventListener("toggle", () => { if ($("emFoldCfg").open) { D.meters = null; kick(false); } });
let rz = null;
window.addEventListener("resize", () => { clearTimeout(rz); rz = setTimeout(() => redraw(false), 200); });

/* Telefon: Status und Preis/Plan offen, der Rest zu. */
if (PHONE) { $("emFoldPv").open = false; $("emFoldLoad").open = false; }
renderPlanes();
})();
